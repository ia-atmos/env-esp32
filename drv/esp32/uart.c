// UART on the ESP32 (ports 0..2): drv/drv.h over ESP-IDF v6 (`driver/uart.h`).
//
// Port 0 is the USB-serial console: leaving tx/rx unset keeps its pins and
// calls `uart_vfs_dev_use_driver(0)` so built-in `print()` shares the TX
// ring buffer cleanly (restored on `uart.stop(0)`).
//
// RX runs in a background FreeRTOS task blocking on ESP-IDF's UART event
// queue (zero polling, zero busy waiting) and emits `:uart.recv` (raw chunks
// or assembled `\r`/`\n` lines). TX writes into the hardware ring buffer
// immediately; a tiny TX-drain task waits on `uart_wait_tx_done()` and emits
// `:uart.send` once all pending bytes have shifted out.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "drv.h"

#define EVENT_QUEUE_LEN   16
#define IDF_QUEUE_LEN     16
#define RX_BUF_SIZE       1024
#define TX_BUF_SIZE       1024
#define RX_STACK_WORDS    2048
#define TX_STACK_WORDS    1536
#define WORKER_PRIORITY   8
#define DEFAULT_BAUD      115200

typedef struct {
    int               port;
    bool              started;
    volatile bool     running;
    bool              lines;
    bool              has_tx;
    bool              has_rx;
    QueueHandle_t     idf_q;
    TaskHandle_t      rx_task;
    SemaphoreHandle_t rx_stopped;
    TaskHandle_t      tx_task;
    SemaphoreHandle_t tx_kick;
    SemaphoreHandle_t tx_stopped;
    int               tx_pending;       // under s_lock
    uint8_t           line_buf[DRV_UART_MAX_DATA];
    int               line_len;
    drv_uart_stats_t  stats;            // under s_lock
} uart_slot_t;

static uart_slot_t       s_ports[DRV_UART_PORTS];
static QueueHandle_t     s_queue  = NULL;
static SemaphoreHandle_t s_lock   = NULL;
static bool              s_inited = false;

static void lock   (void) { (void) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock (void) { (void) xSemaphoreGive(s_lock); }

static bool peek (int64_t* time_us) {
    static drv_uart_evt_t e;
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
    s_queue = xQueueCreate(EVENT_QUEUE_LEN, sizeof(drv_uart_evt_t));
    s_lock  = xSemaphoreCreateMutex();
    drv_source_add(DRV_SRC_UART, peek);
    for (int i = 0; i < DRV_UART_PORTS; i++) {
        memset(&s_ports[i], 0, sizeof(s_ports[i]));
        s_ports[i].port = i;
    }
    s_inited = true;
}

static const char* fail (const char* fn, const char* what, esp_err_t err) {
    return drv_errf("%s : %s failed: %s", fn, what, esp_err_to_name(err));
}

static const char* bad_port (const char* fn, int port, bool need_started) {
    if (port < 0 || port >= DRV_UART_PORTS) {
        return drv_errf("%s : invalid UART port %d (expected 0..%d)",
                        fn, port, DRV_UART_PORTS - 1);
    }
    if (need_started && !s_ports[port].started) {
        return drv_errf("%s : UART port %d is not started (call uart.start first)",
                        fn, port);
    }
    return NULL;
}

static void queue_if_running (uart_slot_t* u, const drv_uart_evt_t* e) {
    lock();
    bool queued = false;
    if (u->running) {
        queued = (xQueueSend(s_queue, e, 0) == pdTRUE);
        if (!queued) {
            u->stats.dropped++;
        }
    }
    unlock();
    if (queued) {
        drv_clock_wake();
    }
}

static void queue_force (const drv_uart_evt_t* e) {
    if (xQueueSend(s_queue, e, 0) != pdTRUE) {
        static drv_uart_evt_t old;
        (void) xQueueReceive(s_queue, &old, 0);
        (void) xQueueSend(s_queue, e, 0);
    }
    drv_clock_wake();
}

///////////////////////////////////////////////////////////////////////////////
// BACKGROUND WORKERS (RX event task + TX drain task)
///////////////////////////////////////////////////////////////////////////////

static void emit_recv (uart_slot_t* u, const uint8_t* data, int len, int64_t t) {
    drv_uart_evt_t e;
    memset(&e, 0, sizeof(e));
    e.kind    = DRV_UART_RECV;
    e.time_us = t;
    e.port    = u->port;
    e.len     = len;
    if (len > 0) {
        memcpy(e.data, data, (size_t) len);
    }
    queue_if_running(u, &e);
}

static void rx_worker (void* arg) {
    uart_slot_t* u = (uart_slot_t*) arg;
    uart_event_t ev;
    uint8_t buf[DRV_UART_MAX_DATA];

    while (xQueueReceive(u->idf_q, &ev, portMAX_DELAY) == pdTRUE) {
        if (!u->running) {
            break;
        }
        switch (ev.type) {
            case UART_DATA: {
                int64_t t = esp_timer_get_time();
                size_t rem = ev.size;
                while (rem > 0 && u->running) {
                    size_t want = (rem > sizeof(buf)) ? sizeof(buf) : rem;
                    int got = uart_read_bytes((uart_port_t) u->port, buf, want, 0);
                    if (got <= 0) {
                        break;
                    }
                    rem -= (size_t) got;
                    lock();
                    u->stats.rx_bytes += (uint32_t) got;
                    unlock();

                    if (!u->lines) {
                        emit_recv(u, buf, got, t);
                    } else {
                        for (int i = 0; i < got; i++) {
                            uint8_t c = buf[i];
                            if (c == '\r' || c == '\n') {
                                if (u->line_len > 0) {
                                    emit_recv(u, u->line_buf, u->line_len, t);
                                    u->line_len = 0;
                                }
                            } else {
                                u->line_buf[u->line_len++] = c;
                                if (u->line_len == DRV_UART_MAX_DATA) {
                                    emit_recv(u, u->line_buf, u->line_len, t);
                                    u->line_len = 0;
                                }
                            }
                        }
                    }
                }
                break;
            }
            case UART_FIFO_OVF:
            case UART_BUFFER_FULL:
                lock();
                u->stats.overflows++;
                unlock();
                (void) uart_flush_input((uart_port_t) u->port);
                xQueueReset(u->idf_q);
                u->line_len = 0;
                break;
            default:
                break;
        }
    }

    u->rx_task = NULL;
    xSemaphoreGive(u->rx_stopped);
    vTaskDelete(NULL);
}

static void tx_worker (void* arg) {
    uart_slot_t* u = (uart_slot_t*) arg;

    while (xSemaphoreTake(u->tx_kick, portMAX_DELAY) == pdTRUE) {
        if (!u->running) {
            break;
        }
        lock();
        int pending = u->tx_pending;
        unlock();
        if (pending <= 0) {
            continue;
        }

        // Wait in bounded slices so uart.stop() never blocks forever
        esp_err_t err = ESP_ERR_TIMEOUT;
        while (u->running) {
            err = uart_wait_tx_done((uart_port_t) u->port, pdMS_TO_TICKS(50));
            if (err != ESP_ERR_TIMEOUT) {
                break;
            }
        }
        if (!u->running) {
            break;
        }

        lock();
        int sent = u->tx_pending;
        u->tx_pending = 0;
        unlock();

        if (err == ESP_OK && sent > 0) {
            drv_uart_evt_t e;
            memset(&e, 0, sizeof(e));
            e.kind    = DRV_UART_SEND;
            e.time_us = esp_timer_get_time();
            e.port    = u->port;
            e.len     = sent;
            queue_if_running(u, &e);
        }
    }

    u->tx_task = NULL;
    xSemaphoreGive(u->tx_stopped);
    vTaskDelete(NULL);
}

static void cleanup_slot (uart_slot_t* u, bool delete_drv) {
    if (u->rx_task != NULL && u->idf_q != NULL) {
        uart_event_t wake = { .type = UART_EVENT_MAX };
        (void) xQueueSend(u->idf_q, &wake, 0);
        (void) xSemaphoreTake(u->rx_stopped, pdMS_TO_TICKS(500));
    }
    if (u->tx_task != NULL && u->tx_kick != NULL) {
        xSemaphoreGive(u->tx_kick);
        (void) xSemaphoreTake(u->tx_stopped, pdMS_TO_TICKS(500));
    }
    if (delete_drv) {
        if (u->port == 0) {
            uart_vfs_dev_use_nonblocking(0);
        }
        (void) uart_driver_delete((uart_port_t) u->port);
    }
    if (u->rx_stopped != NULL) { vSemaphoreDelete(u->rx_stopped); u->rx_stopped = NULL; }
    if (u->tx_kick    != NULL) { vSemaphoreDelete(u->tx_kick);    u->tx_kick    = NULL; }
    if (u->tx_stopped != NULL) { vSemaphoreDelete(u->tx_stopped); u->tx_stopped = NULL; }
    u->idf_q      = NULL;
    u->tx_pending = 0;
    u->line_len   = 0;
    u->started    = false;
}

///////////////////////////////////////////////////////////////////////////////
// PUBLIC API
///////////////////////////////////////////////////////////////////////////////

const char* drv_uart_start (int port, const drv_uart_cfg_t* cfg) {
    init();
    const char* e = bad_port("uart.start", port, false);
    if (e != NULL) return e;
    if (s_ports[port].started) {
        return drv_errf("uart.start : UART port %d is already started", port);
    }

    int baud = (cfg->baud <= 0) ? DEFAULT_BAUD : cfg->baud;
    if (baud < 300 || baud > 5000000) {
        return drv_errf("uart.start : options.baud must be between 300 and 5000000");
    }

    bool has_tx = (cfg->tx >= 0);
    bool has_rx = (cfg->rx >= 0);
    if (port != 0 && !has_tx && !has_rx) {
        return drv_errf("uart.start : UART port %d requires options.tx and/or options.rx",
                        port);
    }
    if (has_tx && !GPIO_IS_VALID_OUTPUT_GPIO(cfg->tx)) {
        return drv_errf("uart.start : GPIO pin %d cannot be used as TX", cfg->tx);
    }
    if (has_rx && !GPIO_IS_VALID_GPIO(cfg->rx)) {
        return drv_errf("uart.start : invalid GPIO pin %d for options.rx", cfg->rx);
    }
    if (has_tx && has_rx && cfg->tx == cfg->rx) {
        return drv_errf("uart.start : options.tx and options.rx must be different pins");
    }

    uart_word_length_t wl;
    int db = (cfg->data_bits <= 0) ? 8 : cfg->data_bits;
    switch (db) {
        case 5: wl = UART_DATA_5_BITS; break;
        case 6: wl = UART_DATA_6_BITS; break;
        case 7: wl = UART_DATA_7_BITS; break;
        case 8: wl = UART_DATA_8_BITS; break;
        default:
            return drv_errf("uart.start : invalid options.data_bits %d (expected 5, 6, 7 or 8)", db);
    }

    uart_parity_t par;
    if (cfg->parity == NULL || !strcmp(cfg->parity, "none")) {
        par = UART_PARITY_DISABLE;
    } else if (!strcmp(cfg->parity, "even")) {
        par = UART_PARITY_EVEN;
    } else if (!strcmp(cfg->parity, "odd")) {
        par = UART_PARITY_ODD;
    } else {
        return drv_errf("uart.start : invalid options.parity '%s' (expected none, even or odd)",
                        cfg->parity);
    }

    uart_stop_bits_t sb;
    int sbits = (cfg->stop_bits <= 0) ? 1 : cfg->stop_bits;
    switch (sbits) {
        case 1: sb = UART_STOP_BITS_1; break;
        case 2: sb = UART_STOP_BITS_2; break;
        default:
            return drv_errf("uart.start : invalid options.stop_bits %d (expected 1 or 2)", sbits);
    }

    if (s_queue == NULL || s_lock == NULL) {
        return drv_errf("uart.start : out of memory");
    }

    uart_config_t ucfg = {
        .baud_rate  = baud,
        .data_bits  = wl,
        .parity     = par,
        .stop_bits  = sb,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_param_config((uart_port_t) port, &ucfg);
    if (err != ESP_OK) {
        return fail("uart.start", "uart_param_config", err);
    }

    int tx_pin = has_tx ? cfg->tx : UART_PIN_NO_CHANGE;
    int rx_pin = has_rx ? cfg->rx : UART_PIN_NO_CHANGE;
    if (port != 0 || has_tx || has_rx) {
        err = uart_set_pin((uart_port_t) port, tx_pin, rx_pin,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
        if (err != ESP_OK) {
            return fail("uart.start", "uart_set_pin", err);
        }
    }

    uart_slot_t* u = &s_ports[port];
    err = uart_driver_install((uart_port_t) port, RX_BUF_SIZE, TX_BUF_SIZE,
                              IDF_QUEUE_LEN, &u->idf_q, 0);
    if (err != ESP_OK) {
        return fail("uart.start", "uart_driver_install", err);
    }
    if (port == 0) {
        uart_vfs_dev_use_driver(0);
    }

    u->lines      = cfg->lines;
    u->has_tx     = (port == 0) || has_tx;
    u->has_rx     = (port == 0) || has_rx;
    u->line_len   = 0;
    u->tx_pending = 0;
    memset(&u->stats, 0, sizeof(u->stats));
    u->rx_stopped = xSemaphoreCreateBinary();
    u->tx_kick    = xSemaphoreCreateBinary();
    u->tx_stopped = xSemaphoreCreateBinary();
    if (u->rx_stopped == NULL || u->tx_kick == NULL || u->tx_stopped == NULL) {
        cleanup_slot(u, true);
        return drv_errf("uart.start : out of memory");
    }

    u->running = true;
    if (u->has_rx) {
        if (xTaskCreate(rx_worker, "uart_rx", RX_STACK_WORDS, u,
                        WORKER_PRIORITY, &u->rx_task) != pdPASS) {
            u->running = false;
            cleanup_slot(u, true);
            return drv_errf("uart.start : failed to create UART RX task");
        }
    }
    if (u->has_tx) {
        if (xTaskCreate(tx_worker, "uart_tx", TX_STACK_WORDS, u,
                        WORKER_PRIORITY, &u->tx_task) != pdPASS) {
            u->running = false;
            cleanup_slot(u, true);
            return drv_errf("uart.start : failed to create UART TX task");
        }
    }

    u->started = true;
    return NULL;
}

const char* drv_uart_stop (int port, const char* reason) {
    init();
    const char* e = bad_port("uart.stop", port, false);
    if (e != NULL) return e;

    uart_slot_t* u = &s_ports[port];
    if (!u->started) {
        return NULL;
    }

    lock();
    u->running = false;
    unlock();

    cleanup_slot(u, true);

    drv_uart_evt_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind    = DRV_UART_STOP;
    ev.time_us = esp_timer_get_time();
    ev.port    = port;
    ev.reason  = reason;
    queue_force(&ev);
    return NULL;
}

void drv_uart_stop_all (const char* reason) {
    if (!s_inited) {
        return;
    }
    for (int i = 0; i < DRV_UART_PORTS; i++) {
        if (s_ports[i].started) {
            (void) drv_uart_stop(i, reason);
        }
    }
}

const char* drv_uart_write (int port, const uint8_t* data, int len, int* written) {
    init();
    *written = 0;
    const char* e = bad_port("uart.write", port, true);
    if (e != NULL) return e;

    uart_slot_t* u = &s_ports[port];
    if (!u->has_tx) {
        return drv_errf("uart.write : UART port %d has no TX pin configured", port);
    }
    if (len <= 0) {
        return NULL;
    }

    int w = uart_write_bytes((uart_port_t) port, (const char*) data, (size_t) len);
    if (w < 0) {
        return drv_errf("uart.write : uart_write_bytes failed on port %d", port);
    }
    *written = w;
    if (w > 0) {
        lock();
        u->stats.tx_bytes += (uint32_t) w;
        u->tx_pending     += w;
        unlock();
        if (u->tx_kick != NULL) {
            xSemaphoreGive(u->tx_kick);
        }
    }
    return NULL;
}

const char* drv_uart_stats (int port, drv_uart_stats_t* stats) {
    init();
    const char* e = bad_port("uart.stats", port, false);
    if (e != NULL) return e;

    lock();
    *stats = s_ports[port].stats;
    unlock();
    return NULL;
}

bool drv_uart_next (drv_uart_evt_t* evt) {
    return s_queue != NULL && xQueueReceive(s_queue, evt, 0) == pdTRUE;
}
