// Hardware Pulse Counter (PCNT) on the ESP32: drv/drv.h over ESP-IDF v6
// (`driver/pulse_cnt.h`).
//
// Each unit (0..7) counts quadrature (x1/x2/x4) or single-pin pulses in
// silicon with zero CPU interrupts per edge. Hardware wrap watchpoints at
// +/-HW_LIMIT extend the 16-bit counter to an overflow-free signed 32-bit
// count (`accum_count`), and optional user watchpoints emit `:pcnt.reach`
// when the 32-bit count reaches a target in either direction.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/pulse_cnt.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/queue.h"
#include "soc/soc_caps.h"

#include "drv.h"

#define EVENT_QUEUE_LEN  32
#define HW_LIMIT         30000
#define DEFAULT_GLITCH   1000

typedef struct {
    int                   id;
    bool                  active;
    pcnt_unit_handle_t    handle;
    pcnt_channel_handle_t ch0;
    pcnt_channel_handle_t ch1;
    portMUX_TYPE          mux;
    int32_t               accum;      // multiples of HW_LIMIT, updated in ISR
    bool                  watching;
    int32_t               target;
    bool                  has_wp0;
    int                   wp0;
    bool                  has_wp1;
    int                   wp1;
} pcnt_slot_t;

static pcnt_slot_t   s_slots[DRV_PCNT_UNITS];
static QueueHandle_t s_queue  = NULL;
static bool          s_inited = false;

static bool peek (int64_t* time_us) {
    drv_pcnt_evt_t e;
    if (s_queue == NULL || xQueuePeek(s_queue, &e, 0) != pdTRUE) {
        return false;
    }
    *time_us = e.time_us;
    return true;
}

static void init (void) {
    if (s_inited) {
        return;
    }
    s_queue = xQueueCreate(EVENT_QUEUE_LEN, sizeof(drv_pcnt_evt_t));
    drv_source_add(DRV_SRC_PCNT, peek);
    for (int i = 0; i < DRV_PCNT_UNITS; i++) {
        memset(&s_slots[i], 0, sizeof(s_slots[i]));
        s_slots[i].id  = i;
        s_slots[i].mux = (portMUX_TYPE) portMUX_INITIALIZER_UNLOCKED;
    }
    s_inited = true;
}

static const char* fail (const char* fn, const char* what, esp_err_t err) {
    return drv_errf("%s : %s failed: %s", fn, what, esp_err_to_name(err));
}

static const char* bad_unit (const char* fn, int unit, bool need_active) {
    if (unit < 0 || unit >= DRV_PCNT_UNITS) {
        return drv_errf("%s : invalid PCNT unit %d (expected 0..%d)",
                        fn, unit, DRV_PCNT_UNITS - 1);
    }
    if (need_active && !s_slots[unit].active) {
        return drv_errf("%s : PCNT unit %d is not set up (call pcnt.setup first)",
                        fn, unit);
    }
    return NULL;
}

///////////////////////////////////////////////////////////////////////////////
// INTERRUPT: track 32-bit overflow and emit watchpoint events
///////////////////////////////////////////////////////////////////////////////

static bool IRAM_ATTR on_reach (pcnt_unit_handle_t handle,
                                const pcnt_watch_event_data_t* edata,
                                void* arg) {
    (void) handle;
    pcnt_slot_t* u = (pcnt_slot_t*) arg;
    int wp = edata->watch_point_value;
    int32_t cur;

    portENTER_CRITICAL_ISR(&u->mux);
    if (wp == HW_LIMIT || wp == -HW_LIMIT) {
        u->accum += wp;
        cur = u->accum;
    } else {
        cur = u->accum + wp;
    }
    bool hit = u->watching && (cur == u->target);
    portEXIT_CRITICAL_ISR(&u->mux);

    if (!hit || s_queue == NULL) {
        return false;
    }
    drv_pcnt_evt_t e = {
        .time_us = esp_timer_get_time(),
        .unit    = u->id,
        .count   = cur,
    };
    BaseType_t woken = pdFALSE;
    (void) xQueueSendFromISR(s_queue, &e, &woken);
    drv_clock_wake();
    return woken == pdTRUE;
}

bool drv_pcnt_next (drv_pcnt_evt_t* evt) {
    return s_queue != NULL && xQueueReceive(s_queue, evt, 0) == pdTRUE;
}

///////////////////////////////////////////////////////////////////////////////
// HELPERS
///////////////////////////////////////////////////////////////////////////////

static void unwatch_slot (pcnt_slot_t* u) {
    portENTER_CRITICAL(&u->mux);
    u->watching = false;
    portEXIT_CRITICAL(&u->mux);
    if (u->has_wp0) {
        (void) pcnt_unit_remove_watch_point(u->handle, u->wp0);
        u->has_wp0 = false;
    }
    if (u->has_wp1) {
        (void) pcnt_unit_remove_watch_point(u->handle, u->wp1);
        u->has_wp1 = false;
    }
}

static void destroy_slot (pcnt_slot_t* u) {
    if (!u->active) {
        return;
    }
    portENTER_CRITICAL(&u->mux);
    u->watching = false;
    u->accum    = 0;
    portEXIT_CRITICAL(&u->mux);

    (void) pcnt_unit_stop(u->handle);
    (void) pcnt_unit_disable(u->handle);
    if (u->ch1 != NULL) {
        (void) pcnt_del_channel(u->ch1);
        u->ch1 = NULL;
    }
    if (u->ch0 != NULL) {
        (void) pcnt_del_channel(u->ch0);
        u->ch0 = NULL;
    }
    if (u->handle != NULL) {
        (void) pcnt_del_unit(u->handle);
        u->handle = NULL;
    }
    u->has_wp0 = false;
    u->has_wp1 = false;
    u->active  = false;
}

///////////////////////////////////////////////////////////////////////////////
// PUBLIC API
///////////////////////////////////////////////////////////////////////////////

const char* drv_pcnt_setup (int unit, const drv_pcnt_cfg_t* cfg) {
    init();
    const char* e = bad_unit("pcnt.setup", unit, false);
    if (e != NULL) {
        return e;
    }
    if (!GPIO_IS_VALID_GPIO(cfg->pin_a)) {
        return drv_errf("pcnt.setup : invalid GPIO pin %d for pin_a", cfg->pin_a);
    }
    bool quad = (cfg->pin_b >= 0);
    if (quad) {
        if (!GPIO_IS_VALID_GPIO(cfg->pin_b)) {
            return drv_errf("pcnt.setup : invalid GPIO pin %d for options.pin_b", cfg->pin_b);
        }
        if (cfg->pin_b == cfg->pin_a) {
            return drv_errf("pcnt.setup : pin_a and options.pin_b must be different");
        }
    }

    // Pull mode
    gpio_pull_mode_t pull = GPIO_FLOATING;
    if (cfg->pull == NULL || !strcmp(cfg->pull, "none")) {
        pull = GPIO_FLOATING;
    } else if (!strcmp(cfg->pull, "up")) {
        pull = GPIO_PULLUP_ONLY;
    } else if (!strcmp(cfg->pull, "down")) {
        pull = GPIO_PULLDOWN_ONLY;
    } else {
        return drv_errf("pcnt.setup : invalid options.pull '%s' (expected none, up or down)",
                        cfg->pull);
    }
    if (pull != GPIO_FLOATING) {
        if (!GPIO_IS_VALID_OUTPUT_GPIO(cfg->pin_a)) {
            return drv_errf("pcnt.setup : GPIO pin %d has no internal pull resistor", cfg->pin_a);
        }
        if (quad && !GPIO_IS_VALID_OUTPUT_GPIO(cfg->pin_b)) {
            return drv_errf("pcnt.setup : GPIO pin %d has no internal pull resistor", cfg->pin_b);
        }
    }

    // Mode
    enum { M_RISING, M_FALLING, M_BOTH, M_X1, M_X2, M_X4 } mode;
    if (quad) {
        const char* m = (cfg->mode != NULL) ? cfg->mode : "x2";
        if (!strcmp(m, "x1"))      mode = M_X1;
        else if (!strcmp(m, "x2")) mode = M_X2;
        else if (!strcmp(m, "x4")) mode = M_X4;
        else return drv_errf("pcnt.setup : invalid quadrature options.mode '%s' "
                             "(expected x1, x2 or x4)", m);
    } else {
        const char* m = (cfg->mode != NULL) ? cfg->mode : "rising";
        if (!strcmp(m, "rising"))       mode = M_RISING;
        else if (!strcmp(m, "falling")) mode = M_FALLING;
        else if (!strcmp(m, "both"))    mode = M_BOTH;
        else return drv_errf("pcnt.setup : invalid options.mode '%s' "
                             "(expected rising, falling or both)", m);
    }

    // Glitch filter
    int64_t glitch = (cfg->glitch_ns < 0) ? DEFAULT_GLITCH : cfg->glitch_ns;
    if (glitch > DRV_PCNT_GLITCH_MAX) {
        return drv_errf("pcnt.setup : options.glitch_ns must be <= %d ns",
                        DRV_PCNT_GLITCH_MAX);
    }

    if (s_queue == NULL) {
        return drv_errf("pcnt.setup : failed to initialize the event queue");
    }

    // Replace any existing configuration on this unit
    pcnt_slot_t* u = &s_slots[unit];
    if (u->active) {
        destroy_slot(u);
    }

    pcnt_unit_handle_t    handle = NULL;
    pcnt_channel_handle_t ch0    = NULL;
    pcnt_channel_handle_t ch1    = NULL;
    esp_err_t err;
    const char* step = NULL;

    pcnt_unit_config_t ucfg = {
        .low_limit  = -HW_LIMIT,
        .high_limit =  HW_LIMIT,
        .flags.accum_count = 1,
    };
    step = "pcnt_new_unit";
    err = pcnt_new_unit(&ucfg, &handle);
    if (err != ESP_OK) goto fail_cleanup;

    if (glitch > 0) {
        pcnt_glitch_filter_config_t gcfg = {
            .max_glitch_ns = (uint32_t) glitch,
        };
        step = "pcnt_unit_set_glitch_filter";
        err = pcnt_unit_set_glitch_filter(handle, &gcfg);
        if (err != ESP_OK) goto fail_cleanup;
    }

    pcnt_channel_edge_action_t inc = cfg->invert
        ? PCNT_CHANNEL_EDGE_ACTION_DECREASE
        : PCNT_CHANNEL_EDGE_ACTION_INCREASE;
    pcnt_channel_edge_action_t dec = cfg->invert
        ? PCNT_CHANNEL_EDGE_ACTION_INCREASE
        : PCNT_CHANNEL_EDGE_ACTION_DECREASE;

    pcnt_chan_config_t c0cfg = {
        .edge_gpio_num  = cfg->pin_a,
        .level_gpio_num = quad ? cfg->pin_b : -1,
    };
    step = "pcnt_new_channel";
    err = pcnt_new_channel(handle, &c0cfg, &ch0);
    if (err != ESP_OK) goto fail_cleanup;

    step = "pcnt_channel_set_edge_action";
    if (!quad) {
        pcnt_channel_edge_action_t pos = (mode == M_FALLING) ? PCNT_CHANNEL_EDGE_ACTION_HOLD : inc;
        pcnt_channel_edge_action_t neg = (mode == M_RISING)  ? PCNT_CHANNEL_EDGE_ACTION_HOLD : inc;
        err = pcnt_channel_set_edge_action(ch0, pos, neg);
        if (err != ESP_OK) goto fail_cleanup;
        step = "pcnt_channel_set_level_action";
        err = pcnt_channel_set_level_action(ch0, PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                                 PCNT_CHANNEL_LEVEL_ACTION_KEEP);
        if (err != ESP_OK) goto fail_cleanup;
    } else {
        pcnt_channel_edge_action_t neg = (mode == M_X1) ? PCNT_CHANNEL_EDGE_ACTION_HOLD : dec;
        err = pcnt_channel_set_edge_action(ch0, inc, neg);
        if (err != ESP_OK) goto fail_cleanup;
        step = "pcnt_channel_set_level_action";
        err = pcnt_channel_set_level_action(ch0, PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                                 PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
        if (err != ESP_OK) goto fail_cleanup;

        if (mode == M_X4) {
            pcnt_chan_config_t c1cfg = {
                .edge_gpio_num  = cfg->pin_b,
                .level_gpio_num = cfg->pin_a,
            };
            step = "pcnt_new_channel(ch1)";
            err = pcnt_new_channel(handle, &c1cfg, &ch1);
            if (err != ESP_OK) goto fail_cleanup;
            step = "pcnt_channel_set_edge_action(ch1)";
            err = pcnt_channel_set_edge_action(ch1, dec, inc);
            if (err != ESP_OK) goto fail_cleanup;
            step = "pcnt_channel_set_level_action(ch1)";
            err = pcnt_channel_set_level_action(ch1, PCNT_CHANNEL_LEVEL_ACTION_KEEP,
                                                     PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
            if (err != ESP_OK) goto fail_cleanup;
        }
    }

    // Apply requested internal pull resistors after channel pin setup
    // (input-only pins 34..39 have no internal pulls and are always floating)
    if (GPIO_IS_VALID_OUTPUT_GPIO(cfg->pin_a)) {
        (void) gpio_set_pull_mode((gpio_num_t) cfg->pin_a, pull);
    }
    if (quad && GPIO_IS_VALID_OUTPUT_GPIO(cfg->pin_b)) {
        (void) gpio_set_pull_mode((gpio_num_t) cfg->pin_b, pull);
    }

    step = "pcnt_unit_add_watch_point(high)";
    err = pcnt_unit_add_watch_point(handle, HW_LIMIT);
    if (err != ESP_OK) goto fail_cleanup;

    step = "pcnt_unit_add_watch_point(low)";
    err = pcnt_unit_add_watch_point(handle, -HW_LIMIT);
    if (err != ESP_OK) goto fail_cleanup;

    u->accum    = 0;
    u->watching = false;
    u->has_wp0  = false;
    u->has_wp1  = false;

    pcnt_event_callbacks_t cbs = { .on_reach = on_reach };
    step = "pcnt_unit_register_event_callbacks";
    err = pcnt_unit_register_event_callbacks(handle, &cbs, u);
    if (err != ESP_OK) goto fail_cleanup;

    step = "pcnt_unit_enable";
    err = pcnt_unit_enable(handle);
    if (err != ESP_OK) goto fail_cleanup;

    step = "pcnt_unit_clear_count";
    err = pcnt_unit_clear_count(handle);
    if (err != ESP_OK) goto fail_disable;

    step = "pcnt_unit_start";
    err = pcnt_unit_start(handle);
    if (err != ESP_OK) goto fail_disable;

    u->handle = handle;
    u->ch0    = ch0;
    u->ch1    = ch1;
    u->active = true;
    return NULL;

fail_disable:
    (void) pcnt_unit_disable(handle);
fail_cleanup:
    if (ch1 != NULL)    (void) pcnt_del_channel(ch1);
    if (ch0 != NULL)    (void) pcnt_del_channel(ch0);
    if (handle != NULL) (void) pcnt_del_unit(handle);
    return fail("pcnt.setup", step, err);
}

const char* drv_pcnt_stop (int unit) {
    init();
    const char* e = bad_unit("pcnt.stop", unit, false);
    if (e != NULL) {
        return e;
    }
    destroy_slot(&s_slots[unit]);
    return NULL;
}

void drv_pcnt_stop_all (void) {
    if (!s_inited) {
        return;
    }
    for (int i = 0; i < DRV_PCNT_UNITS; i++) {
        destroy_slot(&s_slots[i]);
    }
}

const char* drv_pcnt_read (int unit, int32_t* count) {
    init();
    const char* e = bad_unit("pcnt.read", unit, true);
    if (e != NULL) {
        return e;
    }
    int c = 0;
    esp_err_t err = pcnt_unit_get_count(s_slots[unit].handle, &c);
    if (err != ESP_OK) {
        return fail("pcnt.read", "pcnt_unit_get_count", err);
    }
    *count = (int32_t) c;
    return NULL;
}

const char* drv_pcnt_clear (int unit) {
    init();
    const char* e = bad_unit("pcnt.clear", unit, true);
    if (e != NULL) {
        return e;
    }
    pcnt_slot_t* u = &s_slots[unit];
    esp_err_t err = pcnt_unit_clear_count(u->handle);
    if (err != ESP_OK) {
        return fail("pcnt.clear", "pcnt_unit_clear_count", err);
    }
    portENTER_CRITICAL(&u->mux);
    u->accum = 0;
    portEXIT_CRITICAL(&u->mux);
    return NULL;
}

const char* drv_pcnt_watch (int unit, int32_t target) {
    init();
    const char* e = bad_unit("pcnt.watch", unit, true);
    if (e != NULL) {
        return e;
    }
    pcnt_slot_t* u = &s_slots[unit];
    unwatch_slot(u);

    int rem = target % HW_LIMIT;
    if (rem == 0) {
        esp_err_t err = pcnt_unit_add_watch_point(u->handle, 0);
        if (err != ESP_OK) {
            return fail("pcnt.watch", "pcnt_unit_add_watch_point", err);
        }
        u->wp0     = 0;
        u->has_wp0 = true;
    } else {
        int hp = (rem > 0) ? rem : (rem + HW_LIMIT);
        int hn = hp - HW_LIMIT;
        esp_err_t err = pcnt_unit_add_watch_point(u->handle, hp);
        if (err != ESP_OK) {
            return fail("pcnt.watch", "pcnt_unit_add_watch_point", err);
        }
        u->wp0     = hp;
        u->has_wp0 = true;

        err = pcnt_unit_add_watch_point(u->handle, hn);
        if (err != ESP_OK) {
            (void) pcnt_unit_remove_watch_point(u->handle, hp);
            u->has_wp0 = false;
            return fail("pcnt.watch", "pcnt_unit_add_watch_point", err);
        }
        u->wp1     = hn;
        u->has_wp1 = true;
    }

    portENTER_CRITICAL(&u->mux);
    u->target   = target;
    u->watching = true;
    portEXIT_CRITICAL(&u->mux);
    return NULL;
}

const char* drv_pcnt_unwatch (int unit) {
    init();
    const char* e = bad_unit("pcnt.unwatch", unit, true);
    if (e != NULL) {
        return e;
    }
    unwatch_slot(&s_slots[unit]);
    return NULL;
}
