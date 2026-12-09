// The clock on the ESP32: drv/drv.h over esp_timer and FreeRTOS.
//
// A wait blocks on a binary semaphore, which the drivers give when they
// queue an event (also from an interrupt), and which a one-shot
// esp_timer gives when the time to the nearest timer of the program
// passes. There is no busy waiting, and waits are not snapped to
// FreeRTOS ticks: while blocked, the idle task runs and feeds the
// watchdog.

#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "drv.h"

static SemaphoreHandle_t  s_wake  = NULL;
static esp_timer_handle_t s_timer = NULL;

static void IRAM_ATTR timer_cb (void* arg) {
    (void) arg;
    if (s_wake == NULL) {
        return;
    }
#ifdef CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_wake, &woken);
    if (woken == pdTRUE) {
        esp_timer_isr_dispatch_need_yield();
    }
#else
    xSemaphoreGive(s_wake);
#endif
}

void drv_clock_init (void) {
    if (s_wake == NULL) {
        s_wake = xSemaphoreCreateBinary();
    }
    if (s_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback        = timer_cb,
            .arg             = NULL,
#ifdef CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD
            .dispatch_method = ESP_TIMER_ISR,
#else
            .dispatch_method = ESP_TIMER_TASK,
#endif
            .name            = "atmos_clk",
        };
        ESP_ERROR_CHECK(esp_timer_create(&args, &s_timer));
    }
}

int64_t drv_clock_now (void) {
    return esp_timer_get_time();
}

void IRAM_ATTR drv_clock_wake (void) {
    if (s_wake == NULL) {
        return;
    }
    if (xPortInIsrContext()) {
        BaseType_t woken = pdFALSE;
        xSemaphoreGiveFromISR(s_wake, &woken);
        if (woken == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    } else {
        xSemaphoreGive(s_wake);
    }
}

// The end of the previous wait: the time that the program spends
// between two waits passes too, and is discounted from the next wait.
static int64_t s_last = -1;

void drv_clock_sync (void) {
    s_last = esp_timer_get_time();
}

int64_t drv_clock_wait (int64_t max_us) {
    int64_t t0 = esp_timer_get_time();
    if (s_last < 0) {
        s_last = t0;
    }
    if (max_us >= 0) {
        max_us -= t0 - s_last;
        if (max_us < 0) {
            max_us = 0;
        }
    }
#ifdef ESP32_FPS
    // Never blocks: the steps run as fast as possible (`:fps`). Once a
    // second, yields a tick, so that the idle task feeds the watchdog.
    (void) max_us;
    static int64_t s_yield = 0;
    if (t0 - s_yield >= 1000000) {
        vTaskDelay(1);
        s_yield = esp_timer_get_time();
    }
#else
    if (max_us < 0) {
        xSemaphoreTake(s_wake, portMAX_DELAY);
    } else if (max_us > 0) {
        if (s_timer == NULL) {
            drv_clock_init();
        }
        if (xSemaphoreTake(s_wake, 0) != pdTRUE) {
            if (esp_timer_start_once(s_timer, (uint64_t) max_us) == ESP_OK) {
                xSemaphoreTake(s_wake, portMAX_DELAY);
                (void) esp_timer_stop(s_timer);
            }
        }
    }
#endif
    int64_t now = esp_timer_get_time();
    int64_t dt = now - s_last;
    s_last = now;
    return dt;
}
