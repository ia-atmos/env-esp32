// GPIO, ADC and PWM (LEDC) on the ESP32: drv/drv.h over ESP-IDF.
// From main/gpio.c of the Lua version (removed; pgvalle-research/atmos-esp32),
// with the Lua API taken out.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"

#include "drv.h"

#define EVENT_QUEUE_LEN 32
#ifndef SOC_GPIO_PIN_COUNT
#define SOC_GPIO_PIN_COUNT 48
#endif
#define GPIO_MAX_TRACKED SOC_GPIO_PIN_COUNT
#define MAX_ADC_CHANNELS 10

static QueueHandle_t s_queue = NULL;
static bool s_isr_attached[GPIO_MAX_TRACKED];
static bool s_fade_installed = false;

static adc_oneshot_unit_handle_t s_adc1 = NULL;
static adc_oneshot_unit_handle_t s_adc2 = NULL;
static int8_t s_adc1_atten[MAX_ADC_CHANNELS] = {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
static int8_t s_adc2_atten[MAX_ADC_CHANNELS] = {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
static SemaphoreHandle_t s_adc_mtx = NULL;

// Background ADC scanner state (pinned to core 1 on dual-core chips so Atmos
// and NimBLE on core 0 see ~0 us ADC latency).
typedef struct {
    int8_t                    pin;
    int8_t                    mux_ch;       // -1 if direct pin, else 0..15
    int8_t                    mux_n;
    int8_t                    mux_pins[DRV_ADC_MAX_MUX_PINS];
    adc_oneshot_unit_handle_t handle;
    adc_channel_t             adc_ch;
} adc_step_t;

typedef struct {
    int     pin;
    adc_atten_t atten;
    int     mux_n;
    int     mux_pins[DRV_ADC_MAX_MUX_PINS];
    int     ch_n;
    uint8_t channels[DRV_ADC_MAX_SAMPLES];
} adc_watch_entry_t;

static portMUX_TYPE       s_adc_spinlock = portMUX_INITIALIZER_UNLOCKED;
static drv_adc_evt_t      s_adc_latest;
static bool               s_adc_ready = false;
static bool               s_adc_source_added = false;
static adc_watch_entry_t  s_watch_entries[DRV_ADC_MAX_SAMPLES];
static int                s_watch_n = 0;
static adc_step_t         s_steps[DRV_ADC_MAX_SAMPLES];
static int                s_steps_n = 0;
static int64_t            s_period_us = 10000;
static TaskHandle_t       s_adc_task = NULL;
static esp_timer_handle_t s_adc_timer = NULL;
static SemaphoreHandle_t  s_adc_wake = NULL;
static SemaphoreHandle_t  s_adc_done = NULL;
static volatile bool      s_adc_stop = false;

typedef struct {
    bool configured;
    bool initialized;
    int freq;
    int resolution;
} pwm_channel_t;

static pwm_channel_t s_pwm[LEDC_CHANNEL_MAX];
static int  s_pin_pwm[GPIO_MAX_TRACKED];
static bool s_inited = false;

static bool peek (int64_t* time_us) {
    drv_evt_t e;
    if (s_queue==NULL || xQueuePeek(s_queue, &e, 0)!=pdTRUE) {
        return false;
    }
    *time_us = e.time_us;
    return true;
}

static void init (void) {
    if (s_inited) {
        return;
    }
    s_queue = xQueueCreate(EVENT_QUEUE_LEN, sizeof(drv_evt_t));
    s_adc_mtx = xSemaphoreCreateMutex();
    drv_source_add(DRV_SRC_GPIO, peek);
    for (int i=0; i<LEDC_CHANNEL_MAX; i++) {
        s_pwm[i] = (pwm_channel_t) { 0 };
    }
    for (int i=0; i<GPIO_MAX_TRACKED; i++) {
        s_pin_pwm[i] = -1;
    }
    s_inited = true;
}

static void detach (int pin) {
    if (pin<0 || pin>=GPIO_MAX_TRACKED || s_pin_pwm[pin]==-1) {
        return;
    }
    (void) gpio_output_disable((gpio_num_t)pin);
    (void) gpio_reset_pin((gpio_num_t)pin);
    s_pin_pwm[pin] = -1;
}

static bool valid_pin (int pin) {
    return GPIO_IS_VALID_GPIO(pin) && pin<GPIO_MAX_TRACKED;
}

static bool valid_output_pin (int pin) {
    return GPIO_IS_VALID_OUTPUT_GPIO(pin) && pin<GPIO_MAX_TRACKED;
}

static const char* fail (const char* fn, const char* what, esp_err_t err) {
    return drv_errf("%s : %s failed: %s", fn, what, esp_err_to_name(err));
}

static const char* bad_channel (const char* fn, int ch) {
    if (ch<0 || ch>=LEDC_CHANNEL_MAX) {
        return drv_errf("%s : invalid LEDC channel %d", fn, ch);
    }
    if (!s_pwm[ch].configured) {
        return drv_errf("%s : PWM channel %d has not been configured "
                        "(call setup_pwm first)", fn, ch);
    }
    return NULL;
}

///////////////////////////////////////////////////////////////////////////////
// INTERRUPTS: queue events and wake the clock
///////////////////////////////////////////////////////////////////////////////

static void IRAM_ATTR gpio_isr (void* arg) {
    int pin = (int)(intptr_t)arg;
    if (s_queue == NULL) {
        return;
    }
    drv_evt_t e = { .kind=DRV_EVT_GPIO, .time_us=esp_timer_get_time() };
    e.u.gpio.pin   = pin;
    e.u.gpio.value = gpio_get_level((gpio_num_t)pin);
    BaseType_t woken = pdFALSE;
    (void) xQueueSendFromISR(s_queue, &e, &woken);
    drv_clock_wake();
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static IRAM_ATTR bool fade_cb (const ledc_cb_param_t* param, void* arg) {
    (void) arg;
    if (s_queue == NULL) {
        return false;
    }
    drv_evt_t e = { .kind=DRV_EVT_PWM_FADE, .time_us=esp_timer_get_time() };
    e.u.fade.channel = param ? (int)param->channel : 0;
    BaseType_t woken = pdFALSE;
    (void) xQueueSendFromISR(s_queue, &e, &woken);
    drv_clock_wake();
    return woken == pdTRUE;
}

bool drv_gpio_next (drv_evt_t* evt) {
    return s_queue!=NULL && xQueueReceive(s_queue, evt, 0)==pdTRUE;
}

///////////////////////////////////////////////////////////////////////////////
// GPIO
///////////////////////////////////////////////////////////////////////////////

const char* drv_gpio_setup (int pin, const char* mode) {
    init();
    if (!valid_pin(pin)) {
        return drv_errf("gpio.setup : invalid GPIO pin %d", pin);
    }
    if (s_pin_pwm[pin] != -1) {
        detach(pin);
    }
    gpio_config_t conf = {
        .pin_bit_mask = 1ULL << pin,
        .mode         = GPIO_MODE_DISABLE,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    if (!strcmp(mode, "input")) {
        conf.mode = GPIO_MODE_INPUT;
    } else if (!strcmp(mode, "input_pullup")) {
        conf.mode = GPIO_MODE_INPUT;
        conf.pull_up_en = GPIO_PULLUP_ENABLE;
    } else if (!strcmp(mode, "input_pulldown")) {
        conf.mode = GPIO_MODE_INPUT;
        conf.pull_down_en = GPIO_PULLDOWN_ENABLE;
    } else if (!strcmp(mode, "output") || !strcmp(mode, "open_drain")) {
        if (!valid_output_pin(pin)) {
            return drv_errf("gpio.setup : GPIO pin %d cannot be used as output", pin);
        }
        conf.mode = !strcmp(mode,"output") ? GPIO_MODE_OUTPUT : GPIO_MODE_OUTPUT_OD;
    } else if (!strcmp(mode, "pwm")) {
        return drv_errf("gpio.setup : invalid gpio mode 'pwm'; "
                        "use gpio.setup_pwm and gpio.attach_pwm instead");
    } else {
        return drv_errf("gpio.setup : invalid gpio mode '%s'", mode);
    }
    esp_err_t err = gpio_config(&conf);
    return (err == ESP_OK) ? NULL : fail("gpio.setup", "gpio_config", err);
}

const char* drv_gpio_read (int pin, int* level) {
    if (!valid_pin(pin)) {
        return drv_errf("gpio.read : invalid GPIO pin %d", pin);
    }
    *level = gpio_get_level((gpio_num_t)pin);
    return NULL;
}

const char* drv_gpio_write (int pin, int level) {
    if (!valid_output_pin(pin)) {
        return drv_errf("gpio.write : GPIO pin %d cannot be used as output", pin);
    }
    esp_err_t err = gpio_set_level((gpio_num_t)pin, level ? 1 : 0);
    return (err == ESP_OK) ? NULL : fail("gpio.write", "gpio_set_level", err);
}

const char* drv_gpio_watch (int pin, const char* edge) {
    init();
    if (!valid_pin(pin)) {
        return drv_errf("gpio.watch : invalid GPIO pin %d", pin);
    }
    gpio_int_type_t t;
    if (!strcmp(edge, "rising")) {
        t = GPIO_INTR_POSEDGE;
    } else if (!strcmp(edge, "falling")) {
        t = GPIO_INTR_NEGEDGE;
    } else if (!strcmp(edge, "both") || !strcmp(edge, "change")) {
        t = GPIO_INTR_ANYEDGE;
    } else {
        return drv_errf("gpio.watch : invalid edge '%s'", edge);
    }
    if (s_queue == NULL) {
        return drv_errf("gpio.watch : failed to initialize the event queue");
    }
    esp_err_t err = gpio_install_isr_service(0);
    if (err!=ESP_OK && err!=ESP_ERR_INVALID_STATE) {
        return fail("gpio.watch", "gpio_install_isr_service", err);
    }
    err = gpio_set_intr_type((gpio_num_t)pin, t);
    if (err != ESP_OK) {
        return fail("gpio.watch", "gpio_set_intr_type", err);
    }
    if (!s_isr_attached[pin]) {
        err = gpio_isr_handler_add((gpio_num_t)pin, gpio_isr, (void*)(intptr_t)pin);
        if (err != ESP_OK) {
            return fail("gpio.watch", "gpio_isr_handler_add", err);
        }
        s_isr_attached[pin] = true;
    }
    err = gpio_intr_enable((gpio_num_t)pin);
    return (err == ESP_OK) ? NULL : fail("gpio.watch", "gpio_intr_enable", err);
}

const char* drv_gpio_unwatch (int pin) {
    if (!valid_pin(pin)) {
        return drv_errf("gpio.unwatch : invalid GPIO pin %d", pin);
    }
    esp_err_t err = gpio_intr_disable((gpio_num_t)pin);
    if (err != ESP_OK) {
        return fail("gpio.unwatch", "gpio_intr_disable", err);
    }
    if (s_isr_attached[pin]) {
        err = gpio_isr_handler_remove((gpio_num_t)pin);
        if (err != ESP_OK) {
            return fail("gpio.unwatch", "gpio_isr_handler_remove", err);
        }
        s_isr_attached[pin] = false;
    }
    err = gpio_set_intr_type((gpio_num_t)pin, GPIO_INTR_DISABLE);
    return (err == ESP_OK) ? NULL : fail("gpio.unwatch", "gpio_set_intr_type", err);
}

///////////////////////////////////////////////////////////////////////////////
// ADC
///////////////////////////////////////////////////////////////////////////////

static const char* adc_parse_atten (const char* fn, const char* atten,
                                    adc_atten_t* out) {
    if (atten==NULL || !strcmp(atten,"11db") || !strcmp(atten,"12db")) {
        *out = ADC_ATTEN_DB_12;
    } else if (!strcmp(atten, "0db")) {
        *out = ADC_ATTEN_DB_0;
    } else if (!strcmp(atten, "2.5db")) {
        *out = ADC_ATTEN_DB_2_5;
    } else if (!strcmp(atten, "6db")) {
        *out = ADC_ATTEN_DB_6;
    } else {
        return drv_errf("%s : invalid attenuation "
                        "(expected 0db, 2.5db, 6db, 11db, 12db)", fn);
    }
    return NULL;
}

// Caller must hold s_adc_mtx.
static const char* adc_prepare_locked (const char* fn, int pin, adc_atten_t a,
                                       adc_oneshot_unit_handle_t* out_h,
                                       adc_channel_t* out_ch) {
    adc_unit_t unit;
    adc_channel_t ch;
    esp_err_t err = adc_oneshot_io_to_channel(pin, &unit, &ch);
    if (err != ESP_OK) {
        return drv_errf("%s : GPIO pin %d is not supported by ADC: %s",
                        fn, pin, esp_err_to_name(err));
    }

    adc_oneshot_unit_handle_t* h;
    int8_t* cache;
    if (unit == ADC_UNIT_1) {
        h = &s_adc1;
        cache = s_adc1_atten;
    } else if (unit == ADC_UNIT_2) {
        h = &s_adc2;
        cache = s_adc2_atten;
    } else {
        return drv_errf("%s : unknown ADC unit %d", fn, unit);
    }
    if (*h == NULL) {
        adc_oneshot_unit_init_cfg_t cfg = {
            .unit_id  = unit,
            .clk_src  = 0,
            .ulp_mode = ADC_ULP_MODE_DISABLE,
        };
        err = adc_oneshot_new_unit(&cfg, h);
        if (err != ESP_OK) {
            return fail(fn, "adc_oneshot_new_unit", err);
        }
    }
    bool cached = (ch>=0 && ch<MAX_ADC_CHANNELS);
    if (!cached || cache[ch]!=(int8_t)a) {
        adc_oneshot_chan_cfg_t cfg = {
            .bitwidth = ADC_BITWIDTH_DEFAULT,
            .atten    = a,
        };
        err = adc_oneshot_config_channel(*h, ch, &cfg);
        if (err != ESP_OK) {
            return fail(fn, "adc_oneshot_config_channel", err);
        }
        if (cached) {
            cache[ch] = (int8_t)a;
        }
    }
    *out_h  = *h;
    *out_ch = ch;
    return NULL;
}

const char* drv_gpio_read_adc (int pin, const char* atten, int* raw) {
    init();
    adc_atten_t a;
    const char* e = adc_parse_atten("gpio.read_adc", atten, &a);
    if (e != NULL) {
        return e;
    }
    xSemaphoreTake(s_adc_mtx, portMAX_DELAY);
    adc_oneshot_unit_handle_t h = NULL;
    adc_channel_t ch = 0;
    e = adc_prepare_locked("gpio.read_adc", pin, a, &h, &ch);
    esp_err_t err = ESP_OK;
    if (e == NULL) {
        err = adc_oneshot_read(h, ch, raw);
    }
    xSemaphoreGive(s_adc_mtx);
    if (e != NULL) {
        return e;
    }
    return (err == ESP_OK) ? NULL : fail("gpio.read_adc", "adc_oneshot_read", err);
}

static bool adc_peek (int64_t* time_us) {
    bool ready;
    portENTER_CRITICAL(&s_adc_spinlock);
    ready = s_adc_ready;
    if (ready) {
        *time_us = s_adc_latest.time_us;
    }
    portEXIT_CRITICAL(&s_adc_spinlock);
    return ready;
}

bool drv_gpio_adc_next (drv_adc_evt_t* evt) {
    bool ready;
    portENTER_CRITICAL(&s_adc_spinlock);
    ready = s_adc_ready;
    if (ready) {
        *evt = s_adc_latest;
        s_adc_ready = false;
    }
    portEXIT_CRITICAL(&s_adc_spinlock);
    return ready;
}

static inline void adc_select_mux (const adc_step_t* s) {
    for (int b = 0; b < s->mux_n; b++) {
        gpio_set_level((gpio_num_t)s->mux_pins[b], (s->mux_ch >> b) & 1);
    }
}

static void IRAM_ATTR adc_timer_cb (void* arg) {
    (void) arg;
    if (s_adc_wake == NULL) {
        return;
    }
#ifdef CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_adc_wake, &woken);
    if (woken == pdTRUE) {
        esp_timer_isr_dispatch_need_yield();
    }
#else
    xSemaphoreGive(s_adc_wake);
#endif
}

static bool adc_wait_us (int64_t wait_us) {
    if (s_adc_stop) {
        return false;
    }
    if (wait_us <= 0) {
        return true;
    }
    (void) esp_timer_stop(s_adc_timer);
    (void) xSemaphoreTake(s_adc_wake, 0);
    if (s_adc_stop) {
        return false;
    }
    if (esp_timer_start_once(s_adc_timer, (uint64_t)wait_us) != ESP_OK) {
        return !s_adc_stop;
    }
    if (s_adc_stop) {
        (void) esp_timer_stop(s_adc_timer);
        return false;
    }
    while (!s_adc_stop) {
        if (xSemaphoreTake(s_adc_wake, pdMS_TO_TICKS(20)) == pdTRUE) {
            break;
        }
    }
    return !s_adc_stop;
}

static void adc_scan_task (void* arg) {
    (void) arg;
    int n = s_steps_n;
    int64_t period_us = s_period_us;
    int64_t step_us = (n > 1) ? (period_us / n) : period_us;
    if (step_us > 100) {
        step_us = 100;
    }
    if (step_us < 20) {
        step_us = 20;
    }

    // Pre-select step 0 if muxed and let it settle without busy-waiting
    if (n > 0 && s_steps[0].mux_n > 0) {
        adc_select_mux(&s_steps[0]);
        if (!adc_wait_us(step_us)) {
            goto exit_task;
        }
    }

    int64_t scan_start = esp_timer_get_time();
    while (!s_adc_stop) {
        drv_adc_evt_t evt;
        evt.count = n;

        for (int i = 0; i < n && !s_adc_stop; i++) {
            const adc_step_t* s = &s_steps[i];
            int raw = 0;
            xSemaphoreTake(s_adc_mtx, portMAX_DELAY);
            (void) adc_oneshot_read(s->handle, s->adc_ch, &raw);
            xSemaphoreGive(s_adc_mtx);

            if (raw < 0) {
                raw = 0;
            } else if (raw > 4095) {
                raw = 4095;
            }
            evt.pins[i]   = s->pin;
            evt.mux_ch[i] = s->mux_ch;
            evt.values[i] = (uint16_t) raw;

            // Switch mux right away for the next step so it settles while sleeping
            const adc_step_t* next = &s_steps[(i + 1) % n];
            if (next->mux_n > 0) {
                adc_select_mux(next);
            }

            if (i + 1 < n) {
                int64_t now = esp_timer_get_time();
                int64_t target = scan_start + (int64_t)(i + 1) * step_us;
                int64_t wait = target - now;
                if (wait < 15 && next->mux_n > 0) {
                    wait = 15;
                }
                if (wait > 0 && !adc_wait_us(wait)) {
                    goto exit_task;
                }
            }
        }
        if (s_adc_stop) {
            break;
        }

        int64_t finished = esp_timer_get_time();
        evt.time_us = finished;
        portENTER_CRITICAL(&s_adc_spinlock);
        s_adc_latest = evt;
        s_adc_ready  = true;
        portEXIT_CRITICAL(&s_adc_spinlock);
        drv_clock_wake();

        scan_start += period_us;
        int64_t wait = scan_start - finished;
        if (wait <= 0) {
            wait = (s_steps[0].mux_n > 0) ? 15 : 1;
            scan_start = finished + wait;
        }
        if (!adc_wait_us(wait)) {
            break;
        }
    }

exit_task:
    (void) esp_timer_stop(s_adc_timer);
    xSemaphoreGive(s_adc_done);
    vTaskDelete(NULL);
}

static void adc_stop_worker (void) {
    if (s_adc_task != NULL) {
        s_adc_stop = true;
        if (s_adc_timer != NULL) {
            (void) esp_timer_stop(s_adc_timer);
        }
        if (s_adc_wake != NULL) {
            xSemaphoreGive(s_adc_wake);
        }
        xSemaphoreTake(s_adc_done, portMAX_DELAY);
        s_adc_task = NULL;
    }
    portENTER_CRITICAL(&s_adc_spinlock);
    s_adc_ready = false;
    portEXIT_CRITICAL(&s_adc_spinlock);
}

static const char* adc_start_worker (void) {
    if (s_steps_n <= 0) {
        return NULL;
    }
    if (s_adc_wake == NULL) {
        s_adc_wake = xSemaphoreCreateBinary();
        if (s_adc_wake == NULL) {
            return drv_errf("gpio.watch_adc : out of memory");
        }
    }
    if (s_adc_done == NULL) {
        s_adc_done = xSemaphoreCreateBinary();
        if (s_adc_done == NULL) {
            return drv_errf("gpio.watch_adc : out of memory");
        }
    }
    if (s_adc_timer == NULL) {
        esp_timer_create_args_t args = {
            .callback        = adc_timer_cb,
            .arg             = NULL,
#ifdef CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD
            .dispatch_method = ESP_TIMER_ISR,
#else
            .dispatch_method = ESP_TIMER_TASK,
#endif
            .name            = "adc_scan",
        };
        esp_err_t err = esp_timer_create(&args, &s_adc_timer);
        if (err != ESP_OK) {
            return fail("gpio.watch_adc", "esp_timer_create", err);
        }
    }
    if (!s_adc_source_added) {
        drv_source_add(DRV_SRC_ADC, adc_peek);
        s_adc_source_added = true;
    }
    s_adc_stop = false;
    (void) xSemaphoreTake(s_adc_wake, 0);
    (void) xSemaphoreTake(s_adc_done, 0);
#if CONFIG_FREERTOS_UNICORE
    BaseType_t core = 0;
#else
    BaseType_t core = 1;
#endif
    BaseType_t ok = xTaskCreatePinnedToCore(
        adc_scan_task, "adc_scan", 3072, NULL, 5, &s_adc_task, core);
    if (ok != pdPASS) {
        s_adc_task = NULL;
        return drv_errf("gpio.watch_adc : failed to start scanner task");
    }
    return NULL;
}

static const char* adc_build_steps (const char* fn,
                                    const adc_watch_entry_t* list, int n,
                                    adc_step_t* out, int* out_n) {
    int total = 0;
    xSemaphoreTake(s_adc_mtx, portMAX_DELAY);
    for (int i = 0; i < n; i++) {
        adc_oneshot_unit_handle_t h = NULL;
        adc_channel_t ch = 0;
        const char* e = adc_prepare_locked(fn, list[i].pin, list[i].atten, &h, &ch);
        if (e != NULL) {
            xSemaphoreGive(s_adc_mtx);
            return e;
        }
        if (list[i].mux_n == 0) {
            if (total >= DRV_ADC_MAX_SAMPLES) {
                xSemaphoreGive(s_adc_mtx);
                return drv_errf("%s : at most %d ADC samples per scan",
                                fn, DRV_ADC_MAX_SAMPLES);
            }
            out[total++] = (adc_step_t) {
                .pin    = (int8_t) list[i].pin,
                .mux_ch = -1,
                .mux_n  = 0,
                .handle = h,
                .adc_ch = ch,
            };
        } else {
            for (int j = 0; j < list[i].ch_n; j++) {
                if (total >= DRV_ADC_MAX_SAMPLES) {
                    xSemaphoreGive(s_adc_mtx);
                    return drv_errf("%s : at most %d ADC samples per scan",
                                    fn, DRV_ADC_MAX_SAMPLES);
                }
                adc_step_t s = {
                    .pin    = (int8_t) list[i].pin,
                    .mux_ch = (int8_t) list[i].channels[j],
                    .mux_n  = (int8_t) list[i].mux_n,
                    .handle = h,
                    .adc_ch = ch,
                };
                for (int b = 0; b < list[i].mux_n; b++) {
                    s.mux_pins[b] = (int8_t) list[i].mux_pins[b];
                }
                out[total++] = s;
            }
        }
    }
    xSemaphoreGive(s_adc_mtx);
    *out_n = total;
    return NULL;
}

const char* drv_gpio_watch_adc (const drv_adc_entry_t* entries, int count,
                                int64_t period_us) {
    init();
    if (entries == NULL || count <= 0) {
        return drv_errf("gpio.watch_adc : expected at least one ADC pin");
    }
    if (period_us > 0 && period_us < 100) {
        return drv_errf("gpio.watch_adc : period must be at least 100 us");
    }

    // Merge into a candidate list so validation failures never corrupt active state
    adc_watch_entry_t cand[DRV_ADC_MAX_SAMPLES];
    int cand_n = s_watch_n;
    memcpy(cand, s_watch_entries, sizeof(adc_watch_entry_t) * cand_n);

    for (int i = 0; i < count; i++) {
        const drv_adc_entry_t* in = &entries[i];
        adc_atten_t a;
        const char* e = adc_parse_atten("gpio.watch_adc", in->atten, &a);
        if (e != NULL) {
            return e;
        }
        adc_unit_t unit;
        adc_channel_t ch;
        esp_err_t err = adc_oneshot_io_to_channel(in->pin, &unit, &ch);
        if (err != ESP_OK) {
            return drv_errf("gpio.watch_adc : GPIO pin %d is not supported by ADC: %s",
                            in->pin, esp_err_to_name(err));
        }
        if (in->mux_n < 0 || in->mux_n > DRV_ADC_MAX_MUX_PINS) {
            return drv_errf("gpio.watch_adc : mux expects 1 to %d select pins",
                            DRV_ADC_MAX_MUX_PINS);
        }
        if (in->mux_n > 0) {
            for (int b = 0; b < in->mux_n; b++) {
                int mp = in->mux_pins[b];
                if (!valid_output_pin(mp)) {
                    return drv_errf("gpio.watch_adc : mux pin %d cannot be used as output", mp);
                }
                if (mp == in->pin) {
                    return drv_errf("gpio.watch_adc : mux pin %d conflicts with ADC pin", mp);
                }
            }
            int max_ch = 1 << in->mux_n;
            if (in->ch_n <= 0 || in->ch_n > DRV_ADC_MAX_SAMPLES) {
                return drv_errf("gpio.watch_adc : mux expects 1 to %d channels",
                                DRV_ADC_MAX_SAMPLES);
            }
            for (int j = 0; j < in->ch_n; j++) {
                if (in->channels[j] >= max_ch) {
                    return drv_errf("gpio.watch_adc : mux channel %d out of range (0..%d)",
                                    (int)in->channels[j], max_ch - 1);
                }
            }
        }

        adc_watch_entry_t item = {
            .pin   = in->pin,
            .atten = a,
            .mux_n = in->mux_n,
            .ch_n  = in->ch_n,
        };
        for (int b = 0; b < in->mux_n; b++) {
            item.mux_pins[b] = in->mux_pins[b];
        }
        for (int j = 0; j < in->ch_n; j++) {
            item.channels[j] = in->channels[j];
        }

        int pos = -1;
        for (int k = 0; k < cand_n; k++) {
            if (cand[k].pin == item.pin) {
                pos = k;
                break;
            }
        }
        if (pos >= 0) {
            cand[pos] = item;
        } else {
            if (cand_n >= DRV_ADC_MAX_SAMPLES) {
                return drv_errf("gpio.watch_adc : at most %d ADC samples per scan",
                                DRV_ADC_MAX_SAMPLES);
            }
            cand[cand_n++] = item;
        }
    }

    // Check total sample count and cross-entry mux/ADC pin conflicts
    int total = 0;
    for (int i = 0; i < cand_n; i++) {
        total += (cand[i].mux_n > 0) ? cand[i].ch_n : 1;
        for (int b = 0; b < cand[i].mux_n; b++) {
            int mp = cand[i].mux_pins[b];
            for (int j = 0; j < cand_n; j++) {
                if (mp == cand[j].pin) {
                    return drv_errf("gpio.watch_adc : mux pin %d conflicts with ADC pin", mp);
                }
            }
        }
    }
    if (total > DRV_ADC_MAX_SAMPLES) {
        return drv_errf("gpio.watch_adc : at most %d ADC samples per scan",
                        DRV_ADC_MAX_SAMPLES);
    }

    // Configure mux select pins as outputs
    for (int i = 0; i < count; i++) {
        for (int b = 0; b < entries[i].mux_n; b++) {
            const char* e = drv_gpio_setup(entries[i].mux_pins[b], "output");
            if (e != NULL) {
                return e;
            }
        }
    }

    adc_step_t steps[DRV_ADC_MAX_SAMPLES];
    int steps_n = 0;
    const char* e = adc_build_steps("gpio.watch_adc", cand, cand_n, steps, &steps_n);
    if (e != NULL) {
        return e;
    }

    adc_stop_worker();
    memcpy(s_watch_entries, cand, sizeof(adc_watch_entry_t) * cand_n);
    s_watch_n = cand_n;
    memcpy(s_steps, steps, sizeof(adc_step_t) * steps_n);
    s_steps_n = steps_n;
    if (period_us > 0) {
        s_period_us = period_us;
    }
    return adc_start_worker();
}

const char* drv_gpio_unwatch_adc (int pin) {
    if (pin < 0) {
        adc_stop_worker();
        s_watch_n = 0;
        s_steps_n = 0;
        s_period_us = 10000;
        return NULL;
    }
    if (!valid_pin(pin)) {
        return drv_errf("gpio.unwatch_adc : invalid GPIO pin %d", pin);
    }
    int pos = -1;
    for (int i = 0; i < s_watch_n; i++) {
        if (s_watch_entries[i].pin == pin) {
            pos = i;
            break;
        }
    }
    if (pos < 0) {
        return NULL;
    }
    adc_stop_worker();
    for (int i = pos; i + 1 < s_watch_n; i++) {
        s_watch_entries[i] = s_watch_entries[i + 1];
    }
    s_watch_n--;
    if (s_watch_n == 0) {
        s_steps_n = 0;
        s_period_us = 10000;
        return NULL;
    }
    const char* e = adc_build_steps("gpio.unwatch_adc", s_watch_entries,
                                    s_watch_n, s_steps, &s_steps_n);
    if (e != NULL) {
        s_steps_n = 0;
        return e;
    }
    return adc_start_worker();
}

///////////////////////////////////////////////////////////////////////////////
// PWM (LEDC)
///////////////////////////////////////////////////////////////////////////////

const char* drv_pwm_setup (int ch, int freq, int res) {
    init();
    if (ch<0 || ch>=LEDC_CHANNEL_MAX) {
        return drv_errf("gpio.setup_pwm : invalid LEDC channel %d", ch);
    }
    if (freq <= 0) {
        return drv_errf("gpio.setup_pwm : frequency must be positive");
    }
    if (res<1 || res>20) {
        return drv_errf("gpio.setup_pwm : resolution must be between 1 and 20");
    }
    ledc_timer_config_t timer = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .timer_num       = (ledc_timer_t)(ch % 4),
        .duty_resolution = (ledc_timer_bit_t)res,
        .freq_hz         = freq,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) {
        return fail("gpio.setup_pwm", "ledc_timer_config", err);
    }
    if (!s_fade_installed) {
        err = ledc_fade_func_install(0);
        if (err!=ESP_OK && err!=ESP_ERR_INVALID_STATE) {
            return fail("gpio.setup_pwm", "ledc_fade_func_install", err);
        }
        s_fade_installed = true;
    }
    if (s_queue == NULL) {
        return drv_errf("gpio.setup_pwm : failed to initialize the event queue");
    }
    ledc_cbs_t cbs = { .fade_cb = fade_cb };
    err = ledc_cb_register(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch, &cbs, NULL);
    if (err != ESP_OK) {
        return fail("gpio.setup_pwm", "ledc_cb_register", err);
    }
    s_pwm[ch].configured = true;
    s_pwm[ch].freq       = freq;
    s_pwm[ch].resolution = res;
    return NULL;
}

const char* drv_pwm_attach (int pin, int ch) {
    init();
    if (!valid_output_pin(pin)) {
        return drv_errf("gpio.attach_pwm : GPIO pin %d cannot be used as output", pin);
    }
    const char* e = bad_channel("gpio.attach_pwm", ch);
    if (e != NULL) {
        return e;
    }
    if (s_pin_pwm[pin] == ch) {
        return NULL;
    }
    if (s_pin_pwm[pin] != -1) {
        detach(pin);
    }
    esp_err_t err;
    if (!s_pwm[ch].initialized) {
        ledc_channel_config_t conf = {
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel    = (ledc_channel_t)ch,
            .timer_sel  = (ledc_timer_t)(ch % 4),
            .intr_type  = LEDC_INTR_DISABLE,
            .gpio_num   = pin,
            .duty       = 0,
            .hpoint     = 0,
        };
        err = ledc_channel_config(&conf);
        if (err != ESP_OK) {
            return fail("gpio.attach_pwm", "ledc_channel_config", err);
        }
        s_pwm[ch].initialized = true;
    } else {
        err = ledc_set_pin(pin, LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch);
        if (err != ESP_OK) {
            return fail("gpio.attach_pwm", "ledc_set_pin", err);
        }
    }
    s_pin_pwm[pin] = ch;
    return NULL;
}

const char* drv_pwm_detach (int pin) {
    init();
    if (!valid_pin(pin)) {
        return drv_errf("gpio.detach_pwm : invalid GPIO pin %d", pin);
    }
    if (s_pin_pwm[pin] != -1) {
        detach(pin);
    } else {
        (void) gpio_reset_pin((gpio_num_t)pin);
    }
    return NULL;
}

const char* drv_pwm_stop (int ch) {
    if (ch<0 || ch>=LEDC_CHANNEL_MAX) {
        return drv_errf("gpio.stop_pwm : invalid LEDC channel %d", ch);
    }
    esp_err_t err = ledc_stop(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch, 0);
    return (err == ESP_OK) ? NULL : fail("gpio.stop_pwm", "ledc_stop", err);
}

const char* drv_pwm_write (int ch, int duty) {
    const char* e = bad_channel("gpio.write_pwm", ch);
    if (e != NULL) {
        return e;
    }
    if (duty<0 || duty>(1<<s_pwm[ch].resolution)-1) {
        return drv_errf("gpio.write_pwm : duty out of range for channel resolution");
    }
    esp_err_t err = ledc_set_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch, duty);
    if (err != ESP_OK) {
        return fail("gpio.write_pwm", "ledc_set_duty", err);
    }
    err = ledc_update_duty(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch);
    return (err == ESP_OK) ? NULL : fail("gpio.write_pwm", "ledc_update_duty", err);
}

const char* drv_pwm_fade (int ch, int duty, int ms) {
    const char* e = bad_channel("gpio.fade_pwm", ch);
    if (e != NULL) {
        return e;
    }
    if (duty<0 || duty>(1<<s_pwm[ch].resolution)-1) {
        return drv_errf("gpio.fade_pwm : target_duty out of range for channel resolution");
    }
    if (ms < 0) {
        return drv_errf("gpio.fade_pwm : duration must be non-negative");
    }
    esp_err_t err = ledc_set_fade_with_time(LEDC_LOW_SPEED_MODE,
                                            (ledc_channel_t)ch, duty, ms);
    if (err != ESP_OK) {
        return fail("gpio.fade_pwm", "ledc_set_fade_with_time", err);
    }
    err = ledc_fade_start(LEDC_LOW_SPEED_MODE, (ledc_channel_t)ch, LEDC_FADE_NO_WAIT);
    return (err == ESP_OK) ? NULL : fail("gpio.fade_pwm", "ledc_fade_start", err);
}
