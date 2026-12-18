// The drivers simulated on the host, for tests with no board.
//
// The clock is virtual: a wait jumps to the next thing that can happen
// (a timer of the program, the end of a fade, a line of the script),
// so a test runs at once and gives the same output every time. With
// ESP32_HOST_REALTIME set, a wait also sleeps for real.
//
// Input comes from the script in ESP32_HOST_SCRIPT, one line each:
//
//      <ms> pin <pin> <level>                      a pin goes to a level
//      0 hold <pin> <level>        a pin is at a level from boot (as a
//                  button held at reset): a pull-up or pull-down of the
//                  program does not change it
//      <ms> ir <protocol> <address> <command> [repeat]
//                  (a repeat repeats the last frame, as on the board, and
//                  with no frame before it counts as invalid)
//      <ms> espnow <mac> <data>                    a message arrives
//      <ms> wifi ap_add <ssid> <bssid> <rssi> <ch> <auth>   a visible AP
//      <ms> wifi scan_fail                         the scan in progress fails
//      <ms> wifi connected <ssid> <bssid> <ch>     STA associated
//      <ms> wifi got_ip <ip> <mask> <gw> [changed] STA obtained IP
//      <ms> wifi disconnected <reason> [ssid] [bssid]
//      <ms> wifi lost_ip                           STA lost IP
//      <ms> wifi ap_connected <mac> <aid>          client joined SoftAP
//      <ms> wifi ap_sta_ip <mac> <ip>              SoftAP client got IP
//      <ms> wifi ap_disconnected <mac> <aid> <reason>
//      <ms> ble connect <conn> <addr>              a central connects (if the
//                  board advertises, connectable: the advertising stops)
//      <ms> ble disconnect <conn> <reason>         it leaves (HCI reason)
//      <ms> ble write <conn> <uuid> <data>         it writes a characteristic
//      <ms> ble subscribe <conn> <uuid> <notify> <indicate>    (0 or 1 each)
//      <ms> ble mtu <conn> <mtu>                   the MTU was negotiated
//      <ms> ble read <conn> <uuid>                 it reads (traced, with the value)
//      <ms> ble adv <addr> <rssi> <connectable> [name=<n>] [uuid=<u>]... [data=<d>]
//                  an advertisement, heard while scanning (`data=` takes
//                  the rest of the line)
//      0 ble peer <addr> <service> <char> <props> [value]
//                  a peripheral that ble.connect reaches, one line for each
//                  characteristic; props: letters of r(ead), w(rite),
//                  n(otify), i(ndicate); a connect to another address fails
//                  after its timeout
//      <ms> ble notify <addr> <uuid> <data>       a peer notifies (if subscribed)
//      0 sleep cause <name>                        simulated boot wakeup cause
//      0 sleep reset <reason>                      simulated reset reason
//      0 sleep wakeup_pin <pin>                    simulated ext1 wakeup pin
//      0 sleep rtc_int <key> <val>                 pre-populated RTC int
//      0 sleep rtc_bool <key> <true|false>         pre-populated RTC bool
//      0 sleep rtc_str <key> <val>                 pre-populated RTC string
//      <ms> pcnt <unit> <delta>                    pulse counter moves by <delta>
//      <ms> uart <port> <data>                     bytes arrive on UART (\r, \n escapes)
//      <ms> quit                                   nothing more happens
//      # a comment
//
// <ms> is the time since boot. After the last line, or after `quit`,
// only the timers of the program are left: when none is left either,
// `drv_clock_wait` gives -1 and the program ends.
//
// With ESP32_HOST_TRACE set, each action of the program on a driver is
// printed as `[drv <ms>] ...`.
//
// A send of ESP-NOW succeeds at once; the preferences live in memory. A
// ble.set to a characteristic that a client subscribed is traced as
// `ble.notify <conn> <uuid> <value>`.
//
// Wi-Fi and ESP-NOW share the radio, as on the board: it turns off
// (traced as `radio off`) only when neither uses it.
//
// The validation follows the ESP32 (the original): pins 0-39, of which
// 34-39 are input only, 8 PWM channels, resolutions of 1-20 bits.

#define _DEFAULT_SOURCE

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>

#include "../drv.h"

#define PIN_COUNT     40
#define PWM_CHANNELS  8
#define QUEUE_LEN     32
#define PENDING_MAX   256

///////////////////////////////////////////////////////////////////////////////
// TRACE
///////////////////////////////////////////////////////////////////////////////

static int64_t NOW = 0;     // virtual microseconds since boot
static int TRACE = -1;

static void trace (const char* fmt, ...) {
    if (TRACE < 0) {
        TRACE = (getenv("ESP32_HOST_TRACE") != NULL);
    }
    if (!TRACE) {
        return;
    }
    printf("[drv %lldms] ", (long long)(NOW / 1000));
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

///////////////////////////////////////////////////////////////////////////////
// QUEUES OF EVENTS
///////////////////////////////////////////////////////////////////////////////

typedef struct {
    drv_evt_t evts[QUEUE_LEN];
    int head;
    int n;
} queue_t;

static queue_t Q_GPIO;
static queue_t Q_IR;

static bool queue_put (queue_t* q, drv_evt_t evt) {
    if (q->n == QUEUE_LEN) {
        return false;
    }
    q->evts[(q->head + q->n) % QUEUE_LEN] = evt;
    q->n++;
    return true;
}

static bool queue_peek (queue_t* q, int64_t* t) {
    if (q->n == 0) {
        return false;
    }
    *t = q->evts[q->head].time_us;
    return true;
}

static bool peek_gpio (int64_t* t) { return queue_peek(&Q_GPIO, t); }
static bool peek_ir   (int64_t* t) { return queue_peek(&Q_IR,   t); }

static bool queue_get (queue_t* q, drv_evt_t* evt) {
    if (q->n == 0) {
        return false;
    }
    *evt = q->evts[q->head];
    q->head = (q->head + 1) % QUEUE_LEN;
    q->n--;
    return true;
}

///////////////////////////////////////////////////////////////////////////////
// STATE
///////////////////////////////////////////////////////////////////////////////

typedef enum { PIN_OFF, PIN_IN, PIN_OUT } pin_mode_t;

static struct {
    pin_mode_t mode;
    int level;
    int watch;      // 0: no; 1: rising; 2: falling; 3: both
    int pwm;        // channel, or -1
    bool held;      // the level comes from the script: pulls do not change it
} PINS[PIN_COUNT];

static struct {
    bool configured;
    int resolution;
    int duty;
} PWM[PWM_CHANNELS];

static bool PINS_INIT = false;
static void script_read (void);

// Simulated ADC values and periodic background ADC scanner
static int  ADC_PIN_VAL[PIN_COUNT];
static bool ADC_PIN_SET[PIN_COUNT];
static int  ADC_MUX_VAL[PIN_COUNT][DRV_ADC_MAX_SAMPLES];
static bool ADC_MUX_SET[PIN_COUNT][DRV_ADC_MAX_SAMPLES];

static drv_adc_entry_t ADC_WATCH[DRV_ADC_MAX_SAMPLES];
static int             ADC_WATCH_N = 0;
static int64_t         ADC_PERIOD_US = 10000;
static int             ADC_GEN = 0;
static drv_adc_evt_t   ADC_LATEST;
static bool            ADC_READY = false;
static bool            ADC_SRC_ADDED = false;

static bool peek_adc (int64_t* t) {
    if (!ADC_READY) {
        return false;
    }
    *t = ADC_LATEST.time_us;
    return true;
}

bool drv_gpio_adc_next (drv_adc_evt_t* evt) {
    if (!ADC_READY) {
        return false;
    }
    *evt = ADC_LATEST;
    ADC_READY = false;
    return true;
}

static bool valid_adc_pin (int pin) {
    static const int adc[] = { 0,2,4,12,13,14,15,25,26,27,32,33,34,35,36,39 };
    for (size_t i = 0; i < sizeof(adc) / sizeof(adc[0]); i++) {
        if (adc[i] == pin) {
            return true;
        }
    }
    return false;
}

static void adc_cancel_pending (void) {
    int out = 0;
    for (int i = 0; i < NPEND; i++) {
        if (PEND[i].kind != P_ADC_SCAN) {
            PEND[out++] = PEND[i];
        }
    }
    NPEND = out;
}

static void adc_schedule_next (void) {
    if (ADC_WATCH_N <= 0) {
        return;
    }
    pending_t p = {
        .at   = NOW + ADC_PERIOD_US,
        .kind = P_ADC_SCAN,
        .a    = ADC_GEN,
    };
    pending_add(p);
}

static void adc_scan_fire (int gen) {
    if (gen != ADC_GEN || ADC_WATCH_N <= 0) {
        return;
    }
    drv_adc_evt_t evt = { .time_us = NOW, .count = 0 };
    for (int i = 0; i < ADC_WATCH_N; i++) {
        const drv_adc_entry_t* e = &ADC_WATCH[i];
        if (e->mux_n == 0) {
            int v = ADC_PIN_SET[e->pin] ? ADC_PIN_VAL[e->pin]
                                        : (PINS[e->pin].level ? 4095 : 0);
            evt.pins[evt.count]   = (int8_t) e->pin;
            evt.mux_ch[evt.count] = -1;
            evt.values[evt.count] = (uint16_t) v;
            evt.count++;
        } else {
            for (int j = 0; j < e->ch_n; j++) {
                int ch = e->channels[j];
                // Mirror mux select pin output levels in simulator state
                for (int b = 0; b < e->mux_n; b++) {
                    PINS[e->mux_pins[b]].level = (ch >> b) & 1;
                }
                int v;
                if (ADC_MUX_SET[e->pin][ch]) {
                    v = ADC_MUX_VAL[e->pin][ch];
                } else if (ADC_PIN_SET[e->pin]) {
                    v = ADC_PIN_VAL[e->pin];
                } else {
                    v = PINS[e->pin].level ? 4095 : 0;
                }
                evt.pins[evt.count]   = (int8_t) e->pin;
                evt.mux_ch[evt.count] = (int8_t) ch;
                evt.values[evt.count] = (uint16_t) v;
                evt.count++;
            }
        }
    }
    ADC_LATEST = evt;
    ADC_READY  = true;
    adc_schedule_next();
}

static void pins_init (void) {
    if (PINS_INIT) {
        return;
    }
    drv_source_add(DRV_SRC_GPIO, peek_gpio);
    for (int i=0; i<PIN_COUNT; i++) {
        PINS[i].pwm = -1;
    }
    PINS_INIT = true;
    script_read();      // for its `hold` lines
}

static bool valid_pin (int pin) {
    return pin>=0 && pin<PIN_COUNT;
}

static bool valid_output_pin (int pin) {
    return pin>=0 && pin<34;
}

static const char* bad_pin (const char* fn, int pin) {
    return drv_errf("%s : invalid GPIO pin %d", fn, pin);
}

static const char* bad_output (const char* fn, int pin) {
    return drv_errf("%s : GPIO pin %d cannot be used as output", fn, pin);
}

static const char* bad_channel (const char* fn, int ch) {
    if (ch<0 || ch>=PWM_CHANNELS) {
        return drv_errf("%s : invalid LEDC channel %d", fn, ch);
    }
    if (!PWM[ch].configured) {
        return drv_errf("%s : PWM channel %d has not been configured "
                        "(call setup_pwm first)", fn, ch);
    }
    return NULL;
}

///////////////////////////////////////////////////////////////////////////////
// PENDING: what happens at a future time
///////////////////////////////////////////////////////////////////////////////

typedef enum { P_FADE, P_PIN, P_ADC_VAL, P_ADC_SCAN, P_IR, P_ESPNOW, P_WIFI,
               P_WIFI_SCAN, P_WIFI_SCAN_FAIL, P_BLE, P_PCNT, P_UART, P_QUIT } pending_kind_t;

typedef struct {
    int64_t at;
    long seq;           // keeps the order of what happens at the same time
    pending_kind_t kind;
    int a, b, c;        // fade: channel; pin: pin, level; adc_val: pin, ch(-1), val; ble: -, scan gen
    drv_evt_t ir;
    drv_espnow_evt_t now;
    drv_wifi_evt_t wifi;
    drv_ble_evt_t ble;  // what the script says: the uuid in uuids[0]; NONE: a read
    drv_uart_evt_t uart;
} pending_t;

static pending_t PEND[PENDING_MAX];
static int  NPEND = 0;
static long SEQ = 0;
static bool QUIT = false;

static void pending_add (pending_t p) {
    if (NPEND == PENDING_MAX) {
        fprintf(stderr, "drv/host : too many pending events\n");
        exit(1);
    }
    p.seq = SEQ++;
    PEND[NPEND++] = p;
}

static int pending_next (void) {
    int k = -1;
    for (int i=0; i<NPEND; i++) {
        if (k==-1 || PEND[i].at<PEND[k].at ||
            (PEND[i].at==PEND[k].at && PEND[i].seq<PEND[k].seq)) {
            k = i;
        }
    }
    return k;
}

static void pin_change (int pin, int level) {
    int old = PINS[pin].level;
    PINS[pin].level = level;
    int w = PINS[pin].watch;
    if (old == level || w == 0) {
        return;
    }
    if ((level && (w & 1)) || (!level && (w & 2))) {
        drv_evt_t e = { .kind=DRV_EVT_GPIO, .time_us=NOW };
        e.u.gpio.pin   = pin;
        e.u.gpio.value = level;
        queue_put(&Q_GPIO, e);
    }
}

static bool IR_ON = false;
static drv_ir_stats_t IR_STATS;
static drv_evt_t IR_LAST;
static bool IR_HAVE_LAST = false;

#define ESPNOW_QUEUE_LEN 16
static bool ESPNOW_ON = false;
static drv_espnow_evt_t Q_NOW[ESPNOW_QUEUE_LEN];
static int Q_NOW_HEAD = 0, Q_NOW_N = 0;

#define WIFI_QUEUE_LEN 16
typedef enum {
    WST_STOPPED = 0,
    WST_DISCONNECTED,
    WST_CONNECTING,
    WST_CONNECTED,
    WST_GOT_IP,
} host_wifi_st_t;

static bool WIFI_INITED = false;
static bool WIFI_STA_ON = false;
static bool WIFI_AP_ON  = false;
static bool WIFI_SCANNING = false;
static host_wifi_st_t WIFI_ST = WST_STOPPED;
static char WIFI_SSID[33];
static char WIFI_BSSID[18];
static char WIFI_IP[16];
static char WIFI_MASK[16];
static char WIFI_GW[16];
static int  WIFI_CH = 0;
static int  WIFI_RSSI = -55;
static char WIFI_AP_SSID[33];
static char WIFI_AP_IP[16];
static int  WIFI_AP_CH = 0;
static int  CHANNEL = 1;            // shared radio channel (Wi-Fi + ESP-NOW)
static drv_wifi_evt_t Q_WIFI[WIFI_QUEUE_LEN];
static int Q_WIFI_HEAD = 0, Q_WIFI_N = 0;

static bool RADIO_ON = false;      // the Wi-Fi radio, shared with ESP-NOW

// The SoftAP clients that the program saw connect, as on the board: a
// stop disconnects them (drv/esp32/wifi.c).
#define AP_CLIENTS_MAX 10
static struct { char mac[18]; int aid; } AP_CLIENTS[AP_CLIENTS_MAX];
static int AP_CLIENTS_N = 0;

static drv_wifi_ap_t HOST_APS[DRV_WIFI_SCAN_MAX];
static int           HOST_APS_N = 0;
static drv_wifi_ap_t SCAN_APS[DRV_WIFI_SCAN_MAX];
static int           SCAN_APS_N = 0;
static char          SCAN_FILTER_SSID[33];
static int           SCAN_FILTER_CH = 0;
static int           SCAN_MAX_APS = 20;

// Sleep & RTC retention memory host state (declared before script_read)
static drv_sleep_wake_t SLEEP_WAKE = { .cause = "none" };
static const char*      SLEEP_RESET = "poweron";

#define HOST_RTC_SLOTS 32
typedef enum { HRTC_NONE = 0, HRTC_INT, HRTC_BOOL, HRTC_STR } host_rtc_type_t;
typedef struct {
    bool used;
    host_rtc_type_t type;
    char key[16];
    int64_t i;
    char s[DRV_RTC_STR_MAX];
} host_rtc_slot_t;
static host_rtc_slot_t HOST_RTC[HOST_RTC_SLOTS];

static const char* host_rtc_put_raw (const char* key, host_rtc_type_t type,
                                     int64_t i, const char* s) {
    for (int k = 0; k < HOST_RTC_SLOTS; k++) {
        if (HOST_RTC[k].used && !strcmp(HOST_RTC[k].key, key)) {
            HOST_RTC[k].type = type;
            HOST_RTC[k].i = i;
            if (s != NULL) {
                snprintf(HOST_RTC[k].s, sizeof(HOST_RTC[k].s), "%s", s);
            } else {
                HOST_RTC[k].s[0] = '\0';
            }
            return NULL;
        }
    }
    for (int k = 0; k < HOST_RTC_SLOTS; k++) {
        if (!HOST_RTC[k].used) {
            HOST_RTC[k].used = true;
            HOST_RTC[k].type = type;
            snprintf(HOST_RTC[k].key, sizeof(HOST_RTC[k].key), "%s", key);
            HOST_RTC[k].i = i;
            if (s != NULL) {
                snprintf(HOST_RTC[k].s, sizeof(HOST_RTC[k].s), "%s", s);
            } else {
                HOST_RTC[k].s[0] = '\0';
            }
            return NULL;
        }
    }
    return "full";
}

static void wifi_q_put (drv_wifi_evt_t e) {
    if (Q_WIFI_N < WIFI_QUEUE_LEN) {
        Q_WIFI[(Q_WIFI_HEAD + Q_WIFI_N++) % WIFI_QUEUE_LEN] = e;
    }
}

static void ap_clients_remove (const char* mac) {
    for (int i = 0; i < AP_CLIENTS_N; i++) {
        if (!strcasecmp(AP_CLIENTS[i].mac, mac)) {
            AP_CLIENTS[i] = AP_CLIENTS[--AP_CLIENTS_N];
            return;
        }
    }
}

// A stop of the SoftAP: each client that the program saw disconnects.
static void ap_clients_gone (void) {
    for (int i = 0; i < AP_CLIENTS_N; i++) {
        drv_wifi_evt_t e = { .kind = DRV_WIFI_AP_DISCONNECTED, .time_us = NOW,
                             .aid = AP_CLIENTS[i].aid, .reason = 8 };
        strcpy(e.bssid, AP_CLIENTS[i].mac);
        wifi_q_put(e);
    }
    AP_CLIENTS_N = 0;
}

static void wifi_scan_finish (void) {
    if (!WIFI_SCANNING) {
        return;
    }
    WIFI_SCANNING = false;
    SCAN_APS_N = 0;
    for (int i = 0; i < HOST_APS_N; i++) {
        if (SCAN_FILTER_SSID[0] != '\0' && strcmp(HOST_APS[i].ssid, SCAN_FILTER_SSID)) {
            continue;
        }
        if (SCAN_FILTER_CH > 0 && HOST_APS[i].channel != SCAN_FILTER_CH) {
            continue;
        }
        SCAN_APS[SCAN_APS_N++] = HOST_APS[i];
    }
    // sort by RSSI descending (matches ESP-IDF)
    for (int i = 0; i < SCAN_APS_N; i++) {
        for (int j = i + 1; j < SCAN_APS_N; j++) {
            if (SCAN_APS[j].rssi > SCAN_APS[i].rssi) {
                drv_wifi_ap_t tmp = SCAN_APS[i];
                SCAN_APS[i] = SCAN_APS[j];
                SCAN_APS[j] = tmp;
            }
        }
    }
    if (SCAN_APS_N > SCAN_MAX_APS) {
        SCAN_APS_N = SCAN_MAX_APS;
    }
    drv_wifi_evt_t e = {
        .kind = DRV_WIFI_SCAN_DONE,
        .time_us = NOW,
        .scan_count = SCAN_APS_N,
        .scan_status = "success",
    };
    wifi_q_put(e);
}

// A scan that does not finish: "stopped" (wifi.stop) or "fail" (script).
static void wifi_scan_end (const char* status) {
    if (!WIFI_SCANNING) {
        return;
    }
    WIFI_SCANNING = false;
    SCAN_APS_N = 0;
    drv_wifi_evt_t e = { .kind = DRV_WIFI_SCAN_DONE, .time_us = NOW,
                         .scan_count = 0, .scan_status = status };
    wifi_q_put(e);
}

#define BLE_QUEUE_LEN 16
static drv_ble_evt_t Q_BLE[BLE_QUEUE_LEN];
static int Q_BLE_HEAD = 0, Q_BLE_N = 0;
static void ble_fire (const pending_t* p);
static bool ble_peer_add (const char* addr, const char* svc, const char* chr,
                          const char* props, const char* value);

#define PCNT_QUEUE_LEN 32
static drv_pcnt_evt_t Q_PCNT[PCNT_QUEUE_LEN];
static int Q_PCNT_HEAD = 0, Q_PCNT_N = 0;
static void pcnt_fire (int unit, int32_t delta);

#define UART_QUEUE_LEN 16
static drv_uart_evt_t Q_UART[UART_QUEUE_LEN];
static int Q_UART_HEAD = 0, Q_UART_N = 0;
static void uart_fire (int port, const uint8_t* data, int len);

static void pending_fire (pending_t p) {
    switch (p.kind) {
        case P_FADE: {
            drv_evt_t e = { .kind=DRV_EVT_PWM_FADE, .time_us=NOW };
            e.u.fade.channel = p.a;
            queue_put(&Q_GPIO, e);
            break;
        }
        case P_PIN:
            pins_init();
            PINS[p.a].held = true;
            pin_change(p.a, p.b);
            break;
        case P_ADC_VAL:
            if (p.b < 0) {
                ADC_PIN_VAL[p.a] = p.c;
                ADC_PIN_SET[p.a] = true;
            } else {
                ADC_MUX_VAL[p.a][p.b] = p.c;
                ADC_MUX_SET[p.a][p.b] = true;
            }
            break;
        case P_ADC_SCAN:
            adc_scan_fire(p.a);
            break;
        case P_IR:
            // as the board (drv/esp32/ir.c): a repeat code repeats the
            // last frame of the same protocol, and with none it is invalid
            if (IR_ON) {
                IR_STATS.captured++;
                if (p.ir.u.ir.repeat) {
                    if (!IR_HAVE_LAST ||
                        strcmp(IR_LAST.u.ir.protocol, p.ir.u.ir.protocol)) {
                        IR_STATS.invalid++;
                        break;
                    }
                    p.ir = IR_LAST;
                    p.ir.u.ir.repeat = true;
                } else {
                    IR_LAST = p.ir;
                    IR_HAVE_LAST = true;
                }
                p.ir.time_us = NOW;
                if (queue_put(&Q_IR, p.ir)) {
                    IR_STATS.decoded++;
                } else {
                    IR_STATS.dropped++;
                }
            }
            break;
        case P_ESPNOW:
            if (ESPNOW_ON && Q_NOW_N<ESPNOW_QUEUE_LEN) {
                p.now.time_us = NOW;
                Q_NOW[(Q_NOW_HEAD + Q_NOW_N++) % ESPNOW_QUEUE_LEN] = p.now;
            }
            break;
        case P_WIFI:
            if (!WIFI_INITED) {
                break;
            }
            p.wifi.time_us = NOW;
            switch (p.wifi.kind) {
                case DRV_WIFI_CONNECTED:
                    WIFI_ST = WST_CONNECTED;
                    strcpy(WIFI_SSID, p.wifi.ssid);
                    strcpy(WIFI_BSSID, p.wifi.bssid);
                    WIFI_CH = p.wifi.channel;
                    CHANNEL = p.wifi.channel;
                    break;
                case DRV_WIFI_DISCONNECTED:
                    if (p.wifi.ssid[0] == '\0') {
                        strcpy(p.wifi.ssid, WIFI_SSID);
                    }
                    if (p.wifi.bssid[0] == '\0') {
                        strcpy(p.wifi.bssid, WIFI_BSSID);
                    }
                    if (WIFI_ST != WST_STOPPED) {
                        WIFI_ST = WST_DISCONNECTED;
                    }
                    WIFI_SSID[0] = WIFI_BSSID[0] = '\0';
                    WIFI_IP[0] = WIFI_MASK[0] = WIFI_GW[0] = '\0';
                    WIFI_CH = 0;
                    break;
                case DRV_WIFI_GOT_IP:
                    WIFI_ST = WST_GOT_IP;
                    strcpy(WIFI_IP, p.wifi.ip);
                    strcpy(WIFI_MASK, p.wifi.netmask);
                    strcpy(WIFI_GW, p.wifi.gateway);
                    break;
                case DRV_WIFI_LOST_IP:
                    if (WIFI_ST == WST_GOT_IP) {
                        WIFI_ST = WST_CONNECTED;
                    }
                    WIFI_IP[0] = WIFI_MASK[0] = WIFI_GW[0] = '\0';
                    break;
                case DRV_WIFI_AP_CONNECTED:
                    if (!WIFI_AP_ON) {
                        return;         // no SoftAP: as the board, dropped
                    }
                    if (AP_CLIENTS_N < AP_CLIENTS_MAX) {
                        strcpy(AP_CLIENTS[AP_CLIENTS_N].mac, p.wifi.bssid);
                        AP_CLIENTS[AP_CLIENTS_N].aid = p.wifi.aid;
                        AP_CLIENTS_N++;
                    }
                    break;
                case DRV_WIFI_AP_DISCONNECTED:
                    if (!WIFI_AP_ON) {
                        return;         // the stop already disconnected it
                    }
                    ap_clients_remove(p.wifi.bssid);
                    break;
                case DRV_WIFI_AP_STA_IP:
                    if (!WIFI_AP_ON) {
                        return;
                    }
                    break;
                default:
                    break;
            }
            wifi_q_put(p.wifi);
            break;
        case P_WIFI_SCAN:
            wifi_scan_finish();
            break;
        case P_WIFI_SCAN_FAIL:
            wifi_scan_end("fail");
            break;
        case P_BLE:
            ble_fire(&p);
            break;
        case P_PCNT:
            pcnt_fire(p.a, (int32_t) p.b);
            break;
        case P_UART:
            uart_fire(p.uart.port, p.uart.data, p.uart.len);
            break;
        case P_QUIT:
            QUIT = true;
            break;
    }
}

///////////////////////////////////////////////////////////////////////////////
// SCRIPT
///////////////////////////////////////////////////////////////////////////////

static bool SCRIPT_READ = false;

static void script_fail (const char* path, int n, const char* line) {
    fprintf(stderr, "drv/host : %s:%d : invalid line : %s\n", path, n, line);
    exit(1);
}

static void script_read (void) {
    if (SCRIPT_READ) {
        return;
    }
    SCRIPT_READ = true;
    const char* path = getenv("ESP32_HOST_SCRIPT");
    if (path == NULL) {
        return;
    }
    FILE* f = fopen(path, "r");
    if (f == NULL) {
        fprintf(stderr, "drv/host : cannot open %s\n", path);
        exit(1);
    }
    char line[256];
    int n = 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        n++;
        line[strcspn(line, "\n")] = '\0';
        char* s = line + strspn(line, " \t");
        if (*s=='\0' || *s=='#') {
            continue;
        }
        long ms;
        char what[16];
        int off;
        if (sscanf(s, "%ld %15s %n", &ms, what, &off) < 2) {
            script_fail(path, n, line);
        }
        pending_t p = { .at = (int64_t)ms * 1000 };
        const char* rest = s + off;
        if (!strcmp(what, "hold")) {
            int pin, level;
            if (ms!=0 || sscanf(rest, "%d %d", &pin, &level)!=2 || !valid_pin(pin)) {
                script_fail(path, n, line);
            }
            PINS[pin].level = !!level;
            PINS[pin].held  = true;
            continue;
        } else if (!strcmp(what, "pin")) {
            p.kind = P_PIN;
            if (sscanf(rest, "%d %d", &p.a, &p.b)!=2 || !valid_pin(p.a)) {
                script_fail(path, n, line);
            }
            p.b = !!p.b;
        } else if (!strcmp(what, "adc")) {
            int pin = 0, a = 0, b = 0;
            int cnt = sscanf(rest, "%d %d %d", &pin, &a, &b);
            if (!valid_pin(pin)) {
                script_fail(path, n, line);
            }
            p.kind = P_ADC_VAL;
            p.a    = pin;
            if (cnt == 3) {
                if (a < 0 || a >= DRV_ADC_MAX_SAMPLES || b < 0 || b > 4095) {
                    script_fail(path, n, line);
                }
                p.b = a;
                p.c = b;
            } else if (cnt == 2) {
                if (a < 0 || a > 4095) {
                    script_fail(path, n, line);
                }
                p.b = -1;
                p.c = a;
            } else {
                script_fail(path, n, line);
            }
        } else if (!strcmp(what, "ir")) {
            static const char* protos[] = { "nec", "samsung", "sony", "lg" };
            char proto[16], rep[16] = "";
            long addr, cmd;
            if (sscanf(rest, "%15s %li %li %15s", proto, &addr, &cmd, rep) < 3
                || addr < 0 || cmd < 0) {
                script_fail(path, n, line);
            }
            p.kind = P_IR;
            p.ir.kind = DRV_EVT_IR;
            p.ir.u.ir.protocol = NULL;
            for (int i=0; i<4; i++) {
                if (!strcmp(proto, protos[i])) {
                    p.ir.u.ir.protocol = protos[i];
                }
            }
            if (p.ir.u.ir.protocol == NULL) {
                script_fail(path, n, line);
            }
            p.ir.u.ir.address = (uint32_t)addr;
            p.ir.u.ir.command = (uint32_t)cmd;
            p.ir.u.ir.bits    = 32;
            p.ir.u.ir.raw     = ((uint64_t)addr << 16) | (cmd & 0xFFFF);
            p.ir.u.ir.repeat  = !strcmp(rep, "repeat");
        } else if (!strcmp(what, "espnow")) {
            int len = 0;
            p.kind = P_ESPNOW;
            p.now.kind = DRV_ESPNOW_RECV;
            p.now.ok = true;
            if (sscanf(rest, "%17s %n", p.now.mac, &len) < 1) {
                script_fail(path, n, line);
            }
            const char* data = rest + len;
            p.now.len = (int) strlen(data);
            if (p.now.len > DRV_ESPNOW_MAX_DATA) {
                script_fail(path, n, line);
            }
            memcpy(p.now.data, data, p.now.len);
        } else if (!strcmp(what, "wifi")) {
            char sub[24];
            int len = 0;
            if (sscanf(rest, "%23s %n", sub, &len) < 1) {
                script_fail(path, n, line);
            }
            const char* args = rest + len;
            if (!strcmp(sub, "ap_add")) {
                static const char* auths[] = {
                    "open", "wep", "wpa", "wpa2", "wpa_wpa2",
                    "enterprise", "wpa3", "wpa2_wpa3", "wapi", "owe", "unknown"
                };
                char ssid[33], bssid[18], auth[16];
                int rssi, ch;
                if (sscanf(args, "%32s %17s %d %d %15s", ssid, bssid, &rssi, &ch, auth) != 5 ||
                    HOST_APS_N >= DRV_WIFI_SCAN_MAX) {
                    script_fail(path, n, line);
                }
                const char* aname = NULL;
                for (size_t i = 0; i < sizeof(auths)/sizeof(auths[0]); i++) {
                    if (!strcmp(auth, auths[i])) {
                        aname = auths[i];
                    }
                }
                if (aname == NULL) {
                    script_fail(path, n, line);
                }
                drv_wifi_ap_t* a = &HOST_APS[HOST_APS_N++];
                strcpy(a->ssid, ssid);
                strcpy(a->bssid, bssid);
                a->rssi = rssi;
                a->channel = ch;
                a->auth = aname;
                continue;
            }
            if (!strcmp(sub, "scan_fail")) {
                p.kind = P_WIFI_SCAN_FAIL;
                pending_add(p);
                continue;
            }
            p.kind = P_WIFI;
            if (!strcmp(sub, "connected")) {
                p.wifi.kind = DRV_WIFI_CONNECTED;
                if (sscanf(args, "%32s %17s %d", p.wifi.ssid, p.wifi.bssid, &p.wifi.channel) != 3) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "got_ip")) {
                char chg[16] = "";
                p.wifi.kind = DRV_WIFI_GOT_IP;
                if (sscanf(args, "%15s %15s %15s %15s",
                           p.wifi.ip, p.wifi.netmask, p.wifi.gateway, chg) < 3) {
                    script_fail(path, n, line);
                }
                p.wifi.changed = !strcmp(chg, "changed");
            } else if (!strcmp(sub, "disconnected")) {
                p.wifi.kind = DRV_WIFI_DISCONNECTED;
                if (sscanf(args, "%d %32s %17s",
                           &p.wifi.reason, p.wifi.ssid, p.wifi.bssid) < 1) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "lost_ip")) {
                p.wifi.kind = DRV_WIFI_LOST_IP;
            } else if (!strcmp(sub, "ap_connected")) {
                p.wifi.kind = DRV_WIFI_AP_CONNECTED;
                if (sscanf(args, "%17s %d", p.wifi.bssid, &p.wifi.aid) != 2) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "ap_sta_ip")) {
                p.wifi.kind = DRV_WIFI_AP_STA_IP;
                if (sscanf(args, "%17s %15s", p.wifi.bssid, p.wifi.ip) != 2) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "ap_disconnected")) {
                p.wifi.kind = DRV_WIFI_AP_DISCONNECTED;
                if (sscanf(args, "%17s %d %d", p.wifi.bssid, &p.wifi.aid, &p.wifi.reason) != 3) {
                    script_fail(path, n, line);
                }
            } else {
                script_fail(path, n, line);
            }
        } else if (!strcmp(what, "sleep")) {
            char sub[24];
            int len = 0;
            if (ms != 0 || sscanf(rest, "%23s %n", sub, &len) < 1) {
                script_fail(path, n, line);
            }
            const char* args = rest + len;
            if (!strcmp(sub, "cause")) {
                static const char* causes[] = {
                    "none", "timer", "ext0", "ext1", "gpio",
                    "touch", "ulp", "uart", "wifi", "bt", "other"
                };
                char name[16];
                if (sscanf(args, "%15s", name) != 1) {
                    script_fail(path, n, line);
                }
                const char* found = NULL;
                for (size_t i = 0; i < sizeof(causes)/sizeof(causes[0]); i++) {
                    if (!strcmp(name, causes[i])) {
                        found = causes[i];
                    }
                }
                if (found == NULL) {
                    script_fail(path, n, line);
                }
                if (strcmp(found, "none") && SLEEP_WAKE.causes_n < DRV_SLEEP_MAX_CAUSES) {
                    SLEEP_WAKE.causes[SLEEP_WAKE.causes_n++] = found;
                    SLEEP_WAKE.cause = SLEEP_WAKE.causes[0];
                }
            } else if (!strcmp(sub, "reset")) {
                static const char* reasons[] = {
                    "poweron", "ext", "sw", "panic", "int_wdt", "task_wdt",
                    "wdt", "deepsleep", "brownout", "sdio", "usb", "jtag",
                    "efuse", "pwr_glitch", "cpu_lockup", "unknown"
                };
                char name[16];
                if (sscanf(args, "%15s", name) != 1) {
                    script_fail(path, n, line);
                }
                const char* found = NULL;
                for (size_t i = 0; i < sizeof(reasons)/sizeof(reasons[0]); i++) {
                    if (!strcmp(name, reasons[i])) {
                        found = reasons[i];
                    }
                }
                if (found == NULL) {
                    script_fail(path, n, line);
                }
                SLEEP_RESET = found;
            } else if (!strcmp(sub, "wakeup_pin")) {
                int p = -1;
                if (sscanf(args, "%d", &p) != 1 || !valid_pin(p) ||
                    SLEEP_WAKE.pins_n >= DRV_SLEEP_MAX_PINS) {
                    script_fail(path, n, line);
                }
                SLEEP_WAKE.pins[SLEEP_WAKE.pins_n++] = p;
            } else if (!strcmp(sub, "rtc_int")) {
                char key[16];
                long long v = 0;
                if (sscanf(args, "%15s %lld", key, &v) != 2 ||
                    host_rtc_put_raw(key, HRTC_INT, (int64_t)v, NULL) != NULL) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "rtc_bool")) {
                char key[16], b[16];
                if (sscanf(args, "%15s %15s", key, b) != 2 ||
                    (strcmp(b, "true") && strcmp(b, "false")) ||
                    host_rtc_put_raw(key, HRTC_BOOL, !strcmp(b, "true") ? 1 : 0, NULL) != NULL) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "rtc_str")) {
                char key[16];
                int koff = 0;
                if (sscanf(args, "%15s %n", key, &koff) < 1 ||
                    host_rtc_put_raw(key, HRTC_STR, 0, args + koff) != NULL) {
                    script_fail(path, n, line);
                }
            } else {
                script_fail(path, n, line);
            }
            continue;
        } else if (!strcmp(what, "ble")) {
            char sub[16];
            int len = 0;
            if (sscanf(rest, "%15s %n", sub, &len) < 1) {
                script_fail(path, n, line);
            }
            const char* args = rest + len;
            drv_ble_evt_t* e = &p.ble;
            char* u = e->uuids[0];
            p.kind = P_BLE;
            if (!strcmp(sub, "connect")) {
                e->kind = DRV_BLE_CONNECTED;
                if (sscanf(args, "%d %17s", &e->conn, e->addr) != 2) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "disconnect")) {
                e->kind = DRV_BLE_DISCONNECTED;
                if (sscanf(args, "%d %i", &e->conn, &e->reason) != 2) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "write")) {
                int off = 0;
                e->kind = DRV_BLE_WRITE;
                if (sscanf(args, "%d %36s %n", &e->conn, u, &off) < 2) {
                    script_fail(path, n, line);
                }
                e->len = (int) strlen(args + off);
                if (e->len > DRV_BLE_VAL_MAX) {
                    script_fail(path, n, line);
                }
                memcpy(e->data, args + off, e->len);
            } else if (!strcmp(sub, "subscribe")) {
                int nt, in;
                e->kind = DRV_BLE_SUBSCRIBE;
                if (sscanf(args, "%d %36s %d %d", &e->conn, u, &nt, &in) != 4) {
                    script_fail(path, n, line);
                }
                e->notify = nt;
                e->indicate = in;
            } else if (!strcmp(sub, "mtu")) {
                e->kind = DRV_BLE_MTU;
                if (sscanf(args, "%d %d", &e->conn, &e->mtu) != 2) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "read")) {
                e->kind = DRV_BLE_NONE;
                if (sscanf(args, "%d %36s", &e->conn, u) != 2) {
                    script_fail(path, n, line);
                }
            } else if (!strcmp(sub, "peer")) {
                char addr[18], svc[DRV_BLE_UUID_MAX], chr[DRV_BLE_UUID_MAX], props[8];
                int off = 0;
                if (ms != 0 || sscanf(args, "%17s %36s %36s %7s %n", addr, svc, chr, props, &off) < 4
                    || !ble_peer_add(addr, svc, chr, props, args + off)) {
                    script_fail(path, n, line);
                }
                continue;
            } else if (!strcmp(sub, "notify")) {
                int off = 0;
                e->kind = DRV_BLE_CLIENT_NOTIFY;
                if (sscanf(args, "%17s %36s %n", e->addr, e->uuid, &off) < 2) {
                    script_fail(path, n, line);
                }
                e->len = (int) strlen(args + off);
                if (e->len > DRV_BLE_VAL_MAX) {
                    script_fail(path, n, line);
                }
                memcpy(e->data, args + off, e->len);
            } else if (!strcmp(sub, "adv")) {
                int cn, off = 0;
                e->kind = DRV_BLE_ADV;
                if (sscanf(args, "%17s %d %d %n", e->addr, &e->rssi, &cn, &off) < 3) {
                    script_fail(path, n, line);
                }
                e->connectable = cn;
                const char* t = args + off;
                while (*t != '\0') {
                    t += strspn(t, " ");
                    if (!strncmp(t, "data=", 5)) {
                        e->len = (int) strlen(t + 5);
                        if (e->len > DRV_BLE_VAL_MAX) {
                            script_fail(path, n, line);
                        }
                        memcpy(e->data, t + 5, e->len);
                        break;
                    }
                    char tok[64];
                    int k = 0;
                    if (sscanf(t, "%63s%n", tok, &k) != 1) {
                        break;
                    }
                    t += k;
                    if (!strncmp(tok, "name=", 5) && strlen(tok+5) <= DRV_BLE_NAME_MAX) {
                        strcpy(e->name, tok + 5);
                    } else if (!strncmp(tok, "uuid=", 5) && strlen(tok+5) < DRV_BLE_UUID_MAX
                               && e->nuuids < DRV_BLE_ADV_UUIDS) {
                        strcpy(e->uuids[e->nuuids++], tok + 5);
                    } else {
                        script_fail(path, n, line);
                    }
                }
            } else {
                script_fail(path, n, line);
            }
        } else if (!strcmp(what, "pcnt")) {
            int unit, delta;
            if (sscanf(rest, "%d %d", &unit, &delta) != 2 ||
                unit < 0 || unit >= DRV_PCNT_UNITS) {
                script_fail(path, n, line);
            }
            p.kind = P_PCNT;
            p.a    = unit;
            p.b    = delta;
        } else if (!strcmp(what, "uart")) {
            int port = 0, k = 0;
            if (sscanf(rest, "%d%n", &port, &k) != 1 ||
                port < 0 || port >= DRV_UART_PORTS) {
                script_fail(path, n, line);
            }
            const char* s = rest + k;
            if (*s == ' ') {
                s++;
            }
            p.kind      = P_UART;
            p.uart.port = port;
            int len = 0;
            while (*s != '\0' && len < DRV_UART_MAX_DATA) {
                if (s[0] == '\\' && s[1] == 'n') {
                    p.uart.data[len++] = '\n';
                    s += 2;
                } else if (s[0] == '\\' && s[1] == 'r') {
                    p.uart.data[len++] = '\r';
                    s += 2;
                } else if (s[0] == '\\' && s[1] == '\\') {
                    p.uart.data[len++] = '\\';
                    s += 2;
                } else {
                    p.uart.data[len++] = (uint8_t) *s++;
                }
            }
            p.uart.len = len;
        } else if (!strcmp(what, "quit")) {
            p.kind = P_QUIT;
        } else {
            script_fail(path, n, line);
        }
        pending_add(p);
    }
    fclose(f);
}

///////////////////////////////////////////////////////////////////////////////
// CLOCK
///////////////////////////////////////////////////////////////////////////////

int64_t drv_clock_now (void) {
    return NOW;
}

void drv_clock_wake (void) {
}

void drv_clock_sync (void) {
}

static void sleep_us (int64_t us) {
    if (us <= 0 || getenv("ESP32_HOST_REALTIME") == NULL) {
        return;
    }
    struct timespec ts;
    ts.tv_sec  = (time_t) (us / 1000000);
    ts.tv_nsec = (long) ((us % 1000000) * 1000);
    nanosleep(&ts, NULL);
}

int64_t drv_clock_wait (int64_t max_us) {
    script_read();
    if (QUIT) {
        return -1;
    }
    if (Q_GPIO.n>0 || ADC_READY || Q_IR.n>0 || Q_NOW_N>0 || Q_WIFI_N>0 || Q_BLE_N>0 || Q_PCNT_N>0 || Q_UART_N>0) {
        return 0;           // the secondaries have events to emit
    }
    int k = pending_next();
    int64_t to;
    if (k == -1) {
        if (max_us < 0) {
            return -1;      // nothing can happen anymore
        }
        to = NOW + max_us;
    } else {
        to = PEND[k].at;
        if (max_us>=0 && NOW+max_us<to) {
            to = NOW + max_us;
        }
    }
    if (to < NOW) {
        to = NOW;
    }
    int64_t dt = to - NOW;
    sleep_us(dt);
    NOW = to;

    // what happens until now, in order
    while (1) {
        k = pending_next();
        if (k==-1 || PEND[k].at>NOW) {
            break;
        }
        pending_t p = PEND[k];
        PEND[k] = PEND[--NPEND];
        pending_fire(p);
    }
    return dt;
}

///////////////////////////////////////////////////////////////////////////////
// GPIO
///////////////////////////////////////////////////////////////////////////////

const char* drv_gpio_setup (int pin, const char* mode) {
    pins_init();
    if (!valid_pin(pin)) {
        return bad_pin("gpio.setup", pin);
    }
    pin_mode_t m;
    if (!strcmp(mode,"input") || !strcmp(mode,"input_pullup") ||
        !strcmp(mode,"input_pulldown")) {
        m = PIN_IN;
    } else if (!strcmp(mode,"output") || !strcmp(mode,"open_drain")) {
        if (!valid_output_pin(pin)) {
            return bad_output("gpio.setup", pin);
        }
        m = PIN_OUT;
    } else if (!strcmp(mode, "pwm")) {
        return drv_errf("gpio.setup : invalid gpio mode 'pwm'; "
                        "use gpio.setup_pwm and gpio.attach_pwm instead");
    } else {
        return drv_errf("gpio.setup : invalid gpio mode '%s'", mode);
    }
    PINS[pin].mode = m;
    PINS[pin].pwm  = -1;
    if (PINS[pin].held) {
        // the level comes from the script
    } else if (!strcmp(mode, "input_pullup")) {
        PINS[pin].level = 1;
    } else if (!strcmp(mode, "input_pulldown")) {
        PINS[pin].level = 0;
    }
    trace("gpio.setup %d %s", pin, mode);
    return NULL;
}

const char* drv_gpio_read (int pin, int* level) {
    pins_init();
    if (!valid_pin(pin)) {
        return bad_pin("gpio.read", pin);
    }
    *level = PINS[pin].level;
    return NULL;
}

const char* drv_gpio_write (int pin, int level) {
    pins_init();
    if (!valid_output_pin(pin)) {
        return bad_output("gpio.write", pin);
    }
    PINS[pin].level = !!level;
    trace("gpio.write %d %d", pin, !!level);
    return NULL;
}

const char* drv_gpio_watch (int pin, const char* edge) {
    pins_init();
    if (!valid_pin(pin)) {
        return bad_pin("gpio.watch", pin);
    }
    int w;
    if (!strcmp(edge, "rising")) {
        w = 1;
    } else if (!strcmp(edge, "falling")) {
        w = 2;
    } else if (!strcmp(edge, "both") || !strcmp(edge, "change")) {
        w = 3;
    } else {
        return drv_errf("gpio.watch : invalid edge '%s'", edge);
    }
    PINS[pin].watch = w;
    trace("gpio.watch %d %s", pin, edge);
    return NULL;
}

const char* drv_gpio_unwatch (int pin) {
    pins_init();
    if (!valid_pin(pin)) {
        return bad_pin("gpio.unwatch", pin);
    }
    PINS[pin].watch = 0;
    trace("gpio.unwatch %d", pin);
    return NULL;
}

const char* drv_gpio_read_adc (int pin, const char* atten, int* raw) {
    if (!valid_adc_pin(pin)) {
        return drv_errf("gpio.read_adc : GPIO pin %d is not supported by ADC", pin);
    }
    if (atten!=NULL && strcmp(atten,"0db") && strcmp(atten,"2.5db") &&
        strcmp(atten,"6db") && strcmp(atten,"11db") && strcmp(atten,"12db")) {
        return drv_errf("gpio.read_adc : invalid attenuation "
                        "(expected 0db, 2.5db, 6db, 11db, 12db)");
    }
    pins_init();
    *raw = ADC_PIN_SET[pin] ? ADC_PIN_VAL[pin] : (PINS[pin].level ? 4095 : 0);
    return NULL;
}

const char* drv_gpio_watch_adc (const drv_adc_entry_t* entries, int count,
                                int64_t period_us) {
    pins_init();
    if (entries == NULL || count <= 0) {
        return drv_errf("gpio.watch_adc : expected at least one ADC pin");
    }
    if (period_us > 0 && period_us < 100) {
        return drv_errf("gpio.watch_adc : period must be at least 100 us");
    }

    drv_adc_entry_t cand[DRV_ADC_MAX_SAMPLES];
    int cand_n = ADC_WATCH_N;
    memcpy(cand, ADC_WATCH, sizeof(drv_adc_entry_t) * cand_n);

    for (int i = 0; i < count; i++) {
        const drv_adc_entry_t* in = &entries[i];
        if (in->atten!=NULL && strcmp(in->atten,"0db") && strcmp(in->atten,"2.5db") &&
            strcmp(in->atten,"6db") && strcmp(in->atten,"11db") && strcmp(in->atten,"12db")) {
            return drv_errf("gpio.watch_adc : invalid attenuation "
                            "(expected 0db, 2.5db, 6db, 11db, 12db)");
        }
        if (!valid_adc_pin(in->pin)) {
            return drv_errf("gpio.watch_adc : GPIO pin %d is not supported by ADC", in->pin);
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

        int pos = -1;
        for (int k = 0; k < cand_n; k++) {
            if (cand[k].pin == in->pin) {
                pos = k;
                break;
            }
        }
        drv_adc_entry_t copy = *in;
        copy.atten = NULL;
        if (pos >= 0) {
            cand[pos] = copy;
        } else {
            if (cand_n >= DRV_ADC_MAX_SAMPLES) {
                return drv_errf("gpio.watch_adc : at most %d ADC samples per scan",
                                DRV_ADC_MAX_SAMPLES);
            }
            cand[cand_n++] = copy;
        }
    }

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

    for (int i = 0; i < count; i++) {
        for (int b = 0; b < entries[i].mux_n; b++) {
            const char* e = drv_gpio_setup(entries[i].mux_pins[b], "output");
            if (e != NULL) {
                return e;
            }
        }
    }

    memcpy(ADC_WATCH, cand, sizeof(drv_adc_entry_t) * cand_n);
    ADC_WATCH_N = cand_n;
    if (period_us > 0) {
        ADC_PERIOD_US = period_us;
    }
    if (!ADC_SRC_ADDED) {
        drv_source_add(DRV_SRC_ADC, peek_adc);
        ADC_SRC_ADDED = true;
    }
    ADC_GEN++;
    ADC_READY = false;
    adc_cancel_pending();
    adc_schedule_next();
    trace("gpio.watch_adc count=%d period=%lld", ADC_WATCH_N, (long long)ADC_PERIOD_US);
    return NULL;
}

const char* drv_gpio_unwatch_adc (int pin) {
    if (pin < 0) {
        if (ADC_WATCH_N == 0) {
            return NULL;
        }
        ADC_GEN++;
        ADC_WATCH_N = 0;
        ADC_PERIOD_US = 10000;
        ADC_READY = false;
        adc_cancel_pending();
        trace("gpio.unwatch_adc all");
        return NULL;
    }
    if (!valid_pin(pin)) {
        return bad_pin("gpio.unwatch_adc", pin);
    }
    int pos = -1;
    for (int i = 0; i < ADC_WATCH_N; i++) {
        if (ADC_WATCH[i].pin == pin) {
            pos = i;
            break;
        }
    }
    if (pos < 0) {
        return NULL;
    }
    for (int i = pos; i + 1 < ADC_WATCH_N; i++) {
        ADC_WATCH[i] = ADC_WATCH[i + 1];
    }
    ADC_WATCH_N--;
    ADC_GEN++;
    ADC_READY = false;
    adc_cancel_pending();
    if (ADC_WATCH_N == 0) {
        ADC_PERIOD_US = 10000;
    } else {
        adc_schedule_next();
    }
    trace("gpio.unwatch_adc %d", pin);
    return NULL;
}

const char* drv_pwm_setup (int ch, int freq, int res) {
    pins_init();
    if (ch<0 || ch>=PWM_CHANNELS) {
        return drv_errf("gpio.setup_pwm : invalid LEDC channel %d", ch);
    }
    if (freq <= 0) {
        return drv_errf("gpio.setup_pwm : frequency must be positive");
    }
    if (res<1 || res>20) {
        return drv_errf("gpio.setup_pwm : resolution must be between 1 and 20");
    }
    PWM[ch].configured = true;
    PWM[ch].resolution = res;
    trace("gpio.setup_pwm %d %d %d", ch, freq, res);
    return NULL;
}

const char* drv_pwm_attach (int pin, int ch) {
    pins_init();
    if (!valid_output_pin(pin)) {
        return bad_output("gpio.attach_pwm", pin);
    }
    const char* e = bad_channel("gpio.attach_pwm", ch);
    if (e != NULL) {
        return e;
    }
    PINS[pin].mode = PIN_OUT;
    PINS[pin].pwm  = ch;
    trace("gpio.attach_pwm %d %d", pin, ch);
    return NULL;
}

const char* drv_pwm_detach (int pin) {
    pins_init();
    if (!valid_pin(pin)) {
        return bad_pin("gpio.detach_pwm", pin);
    }
    PINS[pin].mode = PIN_OFF;
    PINS[pin].pwm  = -1;
    trace("gpio.detach_pwm %d", pin);
    return NULL;
}

const char* drv_pwm_stop (int ch) {
    if (ch<0 || ch>=PWM_CHANNELS) {
        return drv_errf("gpio.stop_pwm : invalid LEDC channel %d", ch);
    }
    PWM[ch].duty = 0;
    trace("gpio.stop_pwm %d", ch);
    return NULL;
}

const char* drv_pwm_write (int ch, int duty) {
    const char* e = bad_channel("gpio.write_pwm", ch);
    if (e != NULL) {
        return e;
    }
    if (duty<0 || duty>(1<<PWM[ch].resolution)-1) {
        return drv_errf("gpio.write_pwm : duty out of range for channel resolution");
    }
    PWM[ch].duty = duty;
    trace("gpio.write_pwm %d %d", ch, duty);
    return NULL;
}

const char* drv_pwm_fade (int ch, int duty, int ms) {
    const char* e = bad_channel("gpio.fade_pwm", ch);
    if (e != NULL) {
        return e;
    }
    if (duty<0 || duty>(1<<PWM[ch].resolution)-1) {
        return drv_errf("gpio.fade_pwm : target_duty out of range for channel resolution");
    }
    if (ms < 0) {
        return drv_errf("gpio.fade_pwm : duration must be non-negative");
    }
    PWM[ch].duty = duty;
    trace("gpio.fade_pwm %d %d %d", ch, duty, ms);
    pending_t p = { .at=NOW+(int64_t)ms*1000, .kind=P_FADE, .a=ch };
    pending_add(p);
    return NULL;
}

bool drv_gpio_next (drv_evt_t* evt) {
    return queue_get(&Q_GPIO, evt);
}

///////////////////////////////////////////////////////////////////////////////
// IR
///////////////////////////////////////////////////////////////////////////////

const char* drv_ir_start (int pin, int64_t glitch_ns, int64_t idle_ns) {
    if (!valid_pin(pin)) {
        return bad_pin("ir.start", pin);
    }
    if (IR_ON) {
        return drv_errf("ir.start : IR receiver is already running");
    }
    if (glitch_ns < 0) {
        glitch_ns = 1250;
    }
    if (idle_ns < 0) {
        idle_ns = 15000000;
    }
    if (glitch_ns > 3187) {
        return drv_errf("ir.start : glitch_ns must be <= 3187 ns "
                        "(ESP32 hardware filter limit)");
    }
    if (glitch_ns >= idle_ns) {
        return drv_errf("ir.start : expected glitch_ns < idle_ns");
    }
    memset(&IR_STATS, 0, sizeof(IR_STATS));
    drv_source_add(DRV_SRC_IR, peek_ir);
    IR_HAVE_LAST = false;
    IR_ON = true;
    trace("ir.start %d", pin);
    return NULL;
}

const char* drv_ir_stop (void) {
    if (IR_ON) {
        trace("ir.stop");
    }
    IR_ON = false;
    Q_IR.n = 0;
    return NULL;
}

void drv_ir_stats (drv_ir_stats_t* stats) {
    *stats = IR_STATS;
}

bool drv_ir_next (drv_evt_t* evt) {
    return queue_get(&Q_IR, evt);
}

///////////////////////////////////////////////////////////////////////////////
// ESP-NOW
///////////////////////////////////////////////////////////////////////////////

#define HOST_MAC "24:0a:c4:00:00:01"

static char PEERS[20][18];
static int NPEERS = 0;

static bool valid_mac (const char* mac) {
    unsigned v[6];
    char end;
    return sscanf(mac, "%x:%x:%x:%x:%x:%x%c",
                  &v[0],&v[1],&v[2],&v[3],&v[4],&v[5],&end) == 6;
}

static bool peek_espnow (int64_t* t) {
    if (Q_NOW_N == 0) {
        return false;
    }
    *t = Q_NOW[Q_NOW_HEAD].time_us;
    return true;
}

static void radio_on (void) {
    RADIO_ON = true;
}

// Turns the radio off if neither Wi-Fi nor ESP-NOW uses it anymore.
static void radio_check (void) {
    bool wifi = WIFI_STA_ON || WIFI_AP_ON || WIFI_SCANNING || WIFI_ST != WST_STOPPED;
    if (RADIO_ON && !ESPNOW_ON && !wifi) {
        RADIO_ON = false;
        trace("radio off");
    }
}

const char* drv_espnow_init (void) {
    if (!ESPNOW_ON) {
        drv_source_add(DRV_SRC_ESPNOW, peek_espnow);
        trace("espnow.init");
        ESPNOW_ON = true;
        radio_on();
        NPEERS = 0;
        strcpy(PEERS[NPEERS++], "ff:ff:ff:ff:ff:ff");
    }
    return NULL;
}

const char* drv_espnow_stop (const char* reason) {
    if (!ESPNOW_ON) {
        return NULL;
    }
    trace("espnow.stop %s", reason);
    ESPNOW_ON = false;
    NPEERS = 0;
    drv_espnow_evt_t e = { .kind=DRV_ESPNOW_STOP, .time_us=NOW, .reason=reason };
    if (Q_NOW_N == ESPNOW_QUEUE_LEN) {      // as the board: the oldest gives place
        Q_NOW_HEAD = (Q_NOW_HEAD + 1) % ESPNOW_QUEUE_LEN;
        Q_NOW_N--;
    }
    Q_NOW[(Q_NOW_HEAD + Q_NOW_N++) % ESPNOW_QUEUE_LEN] = e;
    radio_check();
    return NULL;
}

const char* drv_espnow_add_peer (const char* mac) {
    if (!ESPNOW_ON) {
        return drv_errf("espnow.add_peer : esp-now is not initialized");
    }
    if (!valid_mac(mac)) {
        return drv_errf("espnow.add_peer : invalid MAC address format '%s'", mac);
    }
    for (int i=0; i<NPEERS; i++) {
        if (!strcasecmp(PEERS[i], mac)) {
            return NULL;
        }
    }
    if (NPEERS == 20) {
        return drv_errf("espnow.add_peer : failed to add esp-now peer: ESP_ERR_ESPNOW_FULL");
    }
    snprintf(PEERS[NPEERS++], 18, "%s", mac);
    trace("espnow.add_peer %s", mac);
    return NULL;
}

const char* drv_espnow_send (const char* mac, const uint8_t* data, int len) {
    if (!ESPNOW_ON) {
        return drv_errf("espnow.send : esp-now is not initialized");
    }
    if (!valid_mac(mac)) {
        return drv_errf("espnow.send : invalid MAC address format '%s'", mac);
    }
    if (len > DRV_ESPNOW_MAX_DATA) {
        return drv_errf("espnow.send : data length %d exceeds max ESP-NOW "
                        "payload of %d bytes", len, DRV_ESPNOW_MAX_DATA);
    }
    bool peer = false;
    for (int i=0; i<NPEERS; i++) {
        peer = peer || !strcasecmp(PEERS[i], mac);
    }
    if (!peer) {
        return drv_errf("espnow.send : esp_now_send failed: ESP_ERR_ESPNOW_NOT_FOUND");
    }
    trace("espnow.send %s %.*s", mac, len, (const char*)data);
    pending_t p = { .at=NOW, .kind=P_ESPNOW };
    p.now.kind = DRV_ESPNOW_SEND;
    p.now.ok   = true;
    snprintf(p.now.mac, sizeof(p.now.mac), "%s", mac);
    pending_add(p);
    return NULL;
}

const char* drv_espnow_get_mac (char mac[18]) {
    strcpy(mac, HOST_MAC);
    return NULL;
}

const char* drv_espnow_get_channel (int* channel) {
    *channel = CHANNEL;
    return NULL;
}

const char* drv_espnow_set_channel (int channel) {
    if (channel<1 || channel>14) {
        return drv_errf("espnow.set_channel : invalid Wi-Fi channel (1-14)");
    }
    CHANNEL = channel;
    trace("espnow.set_channel %d", channel);
    return NULL;
}

bool drv_espnow_next (drv_espnow_evt_t* evt) {
    if (Q_NOW_N == 0) {
        return false;
    }
    *evt = Q_NOW[Q_NOW_HEAD];
    Q_NOW_HEAD = (Q_NOW_HEAD + 1) % ESPNOW_QUEUE_LEN;
    Q_NOW_N--;
    return true;
}

///////////////////////////////////////////////////////////////////////////////
// WI-FI
///////////////////////////////////////////////////////////////////////////////

#define HOST_AP_MAC "24:0a:c4:00:00:02"

static const char* host_wifi_state (void) {
    switch (WIFI_ST) {
        case WST_STOPPED:      return "stopped";
        case WST_DISCONNECTED: return "disconnected";
        case WST_CONNECTING:   return "connecting";
        case WST_CONNECTED:    return "connected";
        case WST_GOT_IP:       return "got_ip";
    }
    return "stopped";
}

static bool peek_wifi (int64_t* t) {
    if (Q_WIFI_N == 0) {
        return false;
    }
    *t = Q_WIFI[Q_WIFI_HEAD].time_us;
    return true;
}

static void host_wifi_init (void) {
    if (!WIFI_INITED) {
        drv_source_add(DRV_SRC_WIFI, peek_wifi);
        WIFI_INITED = true;
        script_read();
    }
}

const char* drv_wifi_connect (const char* ssid, const char* password,
                              const drv_wifi_connect_opts_t* opts) {
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32) {
        return drv_errf("wifi.connect : ssid must be 1 to 32 characters");
    }
    if (password != NULL && strlen(password) > 64) {
        return drv_errf("wifi.connect : password must be at most 64 characters");
    }
    if (opts != NULL) {
        if (opts->bssid != NULL && !valid_mac(opts->bssid)) {
            return drv_errf("wifi.connect : invalid BSSID format '%s'", opts->bssid);
        }
        if (opts->channel < 0 || opts->channel > 14) {
            return drv_errf("wifi.connect : invalid Wi-Fi channel (1-14)");
        }
        if (opts->power_save != NULL &&
            strcmp(opts->power_save, "none") &&
            strcmp(opts->power_save, "min") &&
            strcmp(opts->power_save, "max")) {
            return drv_errf("wifi.connect : invalid power_save '%s' "
                            "(expected none, min, max)", opts->power_save);
        }
    }
    host_wifi_init();
    radio_on();
    WIFI_STA_ON = true;
    WIFI_ST = WST_CONNECTING;
    strcpy(WIFI_SSID, ssid);
    trace("wifi.connect %s", ssid);
    return NULL;
}

const char* drv_wifi_disconnect (void) {
    if (!WIFI_STA_ON || WIFI_ST == WST_STOPPED || WIFI_ST == WST_DISCONNECTED) {
        return NULL;
    }
    trace("wifi.disconnect");
    pending_t p = { .at = NOW, .kind = P_WIFI };
    p.wifi.kind = DRV_WIFI_DISCONNECTED;
    p.wifi.reason = 8;      // WIFI_REASON_ASSOC_LEAVE
    strcpy(p.wifi.ssid, WIFI_SSID);
    strcpy(p.wifi.bssid, WIFI_BSSID);
    pending_add(p);
    return NULL;
}

const char* drv_wifi_stop (void) {
    if (WIFI_ST != WST_STOPPED || WIFI_AP_ON) {
        trace("wifi.stop");
    }
    // as the board: a scan in progress ends with no AP, each SoftAP client
    // disconnects, and the STA that was connecting or connected disconnects
    wifi_scan_end("stopped");
    ap_clients_gone();
    if (WIFI_ST == WST_CONNECTING || WIFI_ST == WST_CONNECTED || WIFI_ST == WST_GOT_IP) {
        drv_wifi_evt_t e = { .kind = DRV_WIFI_DISCONNECTED, .time_us = NOW, .reason = 8 };
        strcpy(e.ssid, WIFI_SSID);
        strcpy(e.bssid, WIFI_BSSID);
        wifi_q_put(e);
    }
    WIFI_STA_ON = false;
    WIFI_AP_ON = false;
    WIFI_SCANNING = false;
    WIFI_ST = WST_STOPPED;
    WIFI_SSID[0] = WIFI_BSSID[0] = '\0';
    WIFI_IP[0] = WIFI_MASK[0] = WIFI_GW[0] = '\0';
    WIFI_AP_SSID[0] = WIFI_AP_IP[0] = '\0';
    WIFI_CH = 0;
    radio_check();
    return NULL;
}

const char* drv_wifi_scan (const drv_wifi_scan_opts_t* opts) {
    if (WIFI_SCANNING) {
        return drv_errf("wifi.scan : scan already in progress");
    }
    SCAN_FILTER_SSID[0] = '\0';
    SCAN_FILTER_CH = 0;
    SCAN_MAX_APS = 20;
    if (opts != NULL) {
        if (opts->ssid != NULL) {
            if (strlen(opts->ssid) > 32) {
                return drv_errf("wifi.scan : ssid must be at most 32 characters");
            }
            strcpy(SCAN_FILTER_SSID, opts->ssid);
        }
        if (opts->channel < 0 || opts->channel > 14) {
            return drv_errf("wifi.scan : invalid Wi-Fi channel (1-14)");
        }
        SCAN_FILTER_CH = opts->channel;
        if (opts->max_aps > 0) {
            SCAN_MAX_APS = (opts->max_aps > DRV_WIFI_SCAN_MAX) ? DRV_WIFI_SCAN_MAX : opts->max_aps;
        }
    }
    host_wifi_init();
    radio_on();
    if (WIFI_ST == WST_STOPPED) {
        WIFI_ST = WST_DISCONNECTED;
    }
    WIFI_SCANNING = true;
    trace("wifi.scan");
    pending_t p = { .at = NOW + 100000, .kind = P_WIFI_SCAN };
    pending_add(p);
    return NULL;
}

int drv_wifi_scan_result (int index, drv_wifi_ap_t* ap) {
    if (index < 0 || index >= SCAN_APS_N) {
        return 0;
    }
    *ap = SCAN_APS[index];
    return 1;
}

const char* drv_wifi_start_ap (const char* ssid, const char* password,
                               const drv_wifi_ap_opts_t* opts) {
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32) {
        return drv_errf("wifi.start_ap : ssid must be 1 to 32 characters");
    }
    size_t plen = (password != NULL) ? strlen(password) : 0;
    if (plen > 0 && (plen < 8 || plen > 64)) {
        return drv_errf("wifi.start_ap : password must be 8 to 64 characters "
                        "(or empty for open AP)");
    }
    int ch = 1;
    if (opts != NULL) {
        if (opts->channel != 0) {
            if (opts->channel < 1 || opts->channel > 13) {
                return drv_errf("wifi.start_ap : invalid AP channel (1-13)");
            }
            ch = opts->channel;
        }
        if (opts->max_conn != 0 && (opts->max_conn < 1 || opts->max_conn > 10)) {
            return drv_errf("wifi.start_ap : max_conn must be between 1 and 10");
        }
    }
    host_wifi_init();
    radio_on();
    WIFI_AP_ON = true;
    strcpy(WIFI_AP_SSID, ssid);
    strcpy(WIFI_AP_IP, "192.168.4.1");
    WIFI_AP_CH = ch;
    if (WIFI_ST != WST_CONNECTED && WIFI_ST != WST_GOT_IP) {
        CHANNEL = ch;
    }
    if (WIFI_ST == WST_STOPPED) {
        WIFI_ST = WST_DISCONNECTED;
    }
    trace("wifi.start_ap %s %d", ssid, ch);
    return NULL;
}

const char* drv_wifi_stop_ap (void) {
    if (!WIFI_AP_ON) {
        return NULL;
    }
    ap_clients_gone();
    WIFI_AP_ON = false;
    WIFI_AP_SSID[0] = '\0';
    WIFI_AP_IP[0] = '\0';
    WIFI_AP_CH = 0;
    if (!WIFI_STA_ON && !ESPNOW_ON) {
        WIFI_ST = WST_STOPPED;
    }
    trace("wifi.stop_ap");
    radio_check();
    return NULL;
}

const char* drv_wifi_status (const char** state) {
    *state = host_wifi_state();
    return NULL;
}

const char* drv_wifi_get_mac (char mac[18]) {
    strcpy(mac, HOST_MAC);
    return NULL;
}

const char* drv_wifi_get_channel (int* channel) {
    if (!WIFI_INITED && !ESPNOW_ON) {
        return drv_errf("wifi.get_channel : failed to get wifi channel: ESP_ERR_WIFI_NOT_INIT");
    }
    *channel = CHANNEL;
    return NULL;
}

const char* drv_wifi_info (drv_wifi_info_t* info) {
    memset(info, 0, sizeof(*info));
    info->state = host_wifi_state();
    info->ap_active = WIFI_AP_ON;
    strcpy(info->mac, HOST_MAC);
    strcpy(info->ap_mac, HOST_AP_MAC);
    if (WIFI_ST == WST_CONNECTED || WIFI_ST == WST_GOT_IP) {
        strcpy(info->ssid, WIFI_SSID);
        strcpy(info->bssid, WIFI_BSSID);
        info->channel = WIFI_CH;
        info->rssi = WIFI_RSSI;
        info->has_rssi = true;
    }
    if (WIFI_ST == WST_GOT_IP) {
        strcpy(info->ip, WIFI_IP);
        strcpy(info->netmask, WIFI_MASK);
        strcpy(info->gateway, WIFI_GW);
    }
    if (WIFI_AP_ON) {
        strcpy(info->ap_ssid, WIFI_AP_SSID);
        strcpy(info->ap_ip, WIFI_AP_IP);
        if (info->channel == 0) {
            info->channel = (WIFI_AP_CH > 0) ? WIFI_AP_CH : CHANNEL;
        }
    } else if (info->channel == 0 && (WIFI_STA_ON || ESPNOW_ON)) {
        info->channel = CHANNEL;
    }
    return NULL;
}

bool drv_wifi_next (drv_wifi_evt_t* evt) {
    if (Q_WIFI_N == 0) {
        return false;
    }
    *evt = Q_WIFI[Q_WIFI_HEAD];
    Q_WIFI_HEAD = (Q_WIFI_HEAD + 1) % WIFI_QUEUE_LEN;
    Q_WIFI_N--;
    return true;
}

///////////////////////////////////////////////////////////////////////////////
// BLE
///////////////////////////////////////////////////////////////////////////////

#define HOST_BLE_MAC "24:0a:c4:00:00:03"
#define HCI_LOCAL    0x16           // connection terminated by the local host
#define HCI_FAILED   0x3e           // connection failed to be established
static char BLE_CONNECT_ADDR[18];

typedef struct {
    char    uuid[DRV_BLE_UUID_MAX];
    int     flags;
    uint8_t val[DRV_BLE_VAL_MAX];
    int     len;
} host_chr_t;

typedef struct {
    bool    used;
    int     conn;
    char    addr[18];
    uint8_t sub[DRV_BLE_CHR_MAX];   // 1: notify, 2: indicate
    bool    central;                // the role of the board
    int     peer;                   // central: in BLE_PEERS
    bool    psub[DRV_BLE_PEER_CHR_MAX];
} host_conn_t;

// a peripheral of the script, for ble.connect
#define HOST_PEERS 4
typedef struct {
    char addr[18];
    int  nsvcs;
    char svcs[DRV_BLE_PEER_SVC_MAX][DRV_BLE_UUID_MAX];
    int  nchrs;
    struct {
        char    uuid[DRV_BLE_UUID_MAX];
        int     flags;
        int     svc;
        uint8_t val[DRV_BLE_VAL_MAX];
        int     len;
    } chrs[DRV_BLE_PEER_CHR_MAX];
} host_peer_t;

static host_peer_t BLE_PEERS[HOST_PEERS];
static int  BLE_NPEERS = 0;
static bool BLE_CONNECTING = false;
static int  BLE_CONN_GEN = 0;       // of the attempts of ble.connect
static int  BLE_NEXT_CONN = 100;    // the handles of connections as a central

static bool BLE_ON = false;
static bool BLE_ADV = false, BLE_ADV_CONN = false;
static bool BLE_SCANNING = false;
static int  BLE_SCAN_GEN = 0;
static uint32_t BLE_DROPPED = 0;
static host_chr_t  BLE_CHR[DRV_BLE_CHR_MAX];
static int BLE_NCHR = 0, BLE_NSVC = 0;
static host_conn_t BLE_CONNS[DRV_BLE_CONN_MAX];

static void ble_q_put (const drv_ble_evt_t* e, bool force) {
    if (Q_BLE_N == BLE_QUEUE_LEN) {
        if (!force) {
            BLE_DROPPED++;
            return;
        }
        Q_BLE_HEAD = (Q_BLE_HEAD + 1) % BLE_QUEUE_LEN;     // the oldest gives place
        Q_BLE_N--;
    }
    Q_BLE[(Q_BLE_HEAD + Q_BLE_N++) % BLE_QUEUE_LEN] = *e;
}

static bool peek_ble (int64_t* t) {
    if (Q_BLE_N == 0) {
        return false;
    }
    *t = Q_BLE[Q_BLE_HEAD].time_us;
    return true;
}

// "180f", "0000180f", or "6e400001-b5a3-f393-e0a9-e50e24dcca9e": the
// bytes it takes in advertising data, or 0 if invalid
static int ble_uuid_size (const char* s) {
    size_t n = strlen(s);
    if (n==4 || n==8) {
        for (size_t i=0; i<n; i++) {
            if (!isxdigit((unsigned char) s[i])) return 0;
        }
        return (int) n / 2;
    }
    if (n != 36) {
        return 0;
    }
    for (size_t i=0; i<n; i++) {
        bool dash = (i==8 || i==13 || i==18 || i==23);
        if (dash ? s[i]!='-' : !isxdigit((unsigned char) s[i])) return 0;
    }
    return 16;
}

static int ble_chr_find (const char* uuid) {
    for (int i=0; i<BLE_NCHR; i++) {
        if (!strcasecmp(BLE_CHR[i].uuid, uuid)) {
            return i;
        }
    }
    return -1;
}

static int ble_peer_find (const char* addr) {
    for (int i=0; i<BLE_NPEERS; i++) {
        if (!strcasecmp(BLE_PEERS[i].addr, addr)) {
            return i;
        }
    }
    return -1;
}

static bool ble_peer_add (const char* addr, const char* svc, const char* chr,
                          const char* props, const char* value) {
    int k = ble_peer_find(addr);
    if (k < 0) {
        if (BLE_NPEERS == HOST_PEERS) {
            return false;
        }
        k = BLE_NPEERS++;
        memset(&BLE_PEERS[k], 0, sizeof(BLE_PEERS[k]));
        snprintf(BLE_PEERS[k].addr, 18, "%s", addr);
    }
    host_peer_t* pr = &BLE_PEERS[k];
    if (ble_uuid_size(svc)==0 || ble_uuid_size(chr)==0 || pr->nchrs==DRV_BLE_PEER_CHR_MAX
        || strlen(value) > DRV_BLE_VAL_MAX) {
        return false;
    }
    int sv = -1;
    for (int i=0; i<pr->nsvcs; i++) {
        if (!strcasecmp(pr->svcs[i], svc)) sv = i;
    }
    if (sv < 0) {
        if (pr->nsvcs == DRV_BLE_PEER_SVC_MAX) {
            return false;
        }
        sv = pr->nsvcs++;
        strcpy(pr->svcs[sv], svc);
    }
    int f = 0;
    for (const char* c=props; *c; c++) {
        switch (*c) {
            case 'r': f |= DRV_BLE_F_READ;     break;
            case 'w': f |= DRV_BLE_F_WRITE;    break;
            case 'n': f |= DRV_BLE_F_NOTIFY;   break;
            case 'i': f |= DRV_BLE_F_INDICATE; break;
            default:  return false;
        }
    }
    int c = pr->nchrs++;
    strcpy(pr->chrs[c].uuid, chr);
    pr->chrs[c].flags = f;
    pr->chrs[c].svc = sv;
    pr->chrs[c].len = (int) strlen(value);
    memcpy(pr->chrs[c].val, value, pr->chrs[c].len);
    return true;
}

static host_conn_t* ble_conn_find (int conn) {
    for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
        if (BLE_CONNS[i].used && BLE_CONNS[i].conn==conn) {
            return &BLE_CONNS[i];
        }
    }
    return NULL;
}

// What the script says happens, checked when it happens.
static void ble_fire (const pending_t* p) {
    drv_ble_evt_t e = p->ble;
    e.time_us = NOW;
    if (!BLE_ON) {
        return;
    }
    host_conn_t* c = ble_conn_find(e.conn);
    int k = (e.kind==DRV_BLE_WRITE || e.kind==DRV_BLE_SUBSCRIBE || e.kind==DRV_BLE_NONE)
          ? ble_chr_find(e.uuids[0]) : -1;
    switch (e.kind) {
        case DRV_BLE_CONNECTED:
            if (e.central) {            // the attempt of ble.connect succeeds
                if (!BLE_CONNECTING || p->b!=BLE_CONN_GEN) {
                    return;
                }
                BLE_CONNECTING = false;
                for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
                    if (!BLE_CONNS[i].used) {
                        memset(&BLE_CONNS[i], 0, sizeof(BLE_CONNS[i]));
                        BLE_CONNS[i].used = true;
                        BLE_CONNS[i].conn = e.conn;
                        BLE_CONNS[i].central = true;
                        BLE_CONNS[i].peer = ble_peer_find(e.addr);
                        strcpy(BLE_CONNS[i].addr, e.addr);
                        ble_q_put(&e, false);
                        return;
                    }
                }
                e.kind = DRV_BLE_DISCONNECTED;      // no slot left
                e.conn = -1;
                e.reason = HCI_FAILED;
                ble_q_put(&e, false);
                return;
            }
            if (!BLE_ADV || !BLE_ADV_CONN || c!=NULL) {
                return;                 // nothing to connect to
            }
            for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
                if (!BLE_CONNS[i].used) {
                    memset(&BLE_CONNS[i], 0, sizeof(BLE_CONNS[i]));
                    BLE_CONNS[i].used = true;
                    BLE_CONNS[i].conn = e.conn;
                    strcpy(BLE_CONNS[i].addr, e.addr);
                    BLE_ADV = false;    // as the board: a connection ends it
                    ble_q_put(&e, false);
                    return;
                }
            }
            return;
        case DRV_BLE_DISCONNECTED:
            if (e.conn == -1) {         // the attempt of ble.connect fails
                if (!BLE_CONNECTING || p->b!=BLE_CONN_GEN) {
                    return;
                }
                BLE_CONNECTING = false;
                break;
            }
            if (c == NULL) {
                return;
            }
            strcpy(e.addr, c->addr);
            e.central = c->central;
            c->used = false;
            break;
        case DRV_BLE_CLIENT_READ:       // the results of the requests, in order
        case DRV_BLE_CLIENT_WRITE:
        case DRV_BLE_CLIENT_SUBSCRIBE:
            if (c == NULL) {
                return;                 // disconnected before
            }
            break;
        case DRV_BLE_CLIENT_NOTIFY: {   // a peer of the script notifies
            int pk = ble_peer_find(e.addr);
            if (pk < 0) {
                return;
            }
            host_peer_t* pr = &BLE_PEERS[pk];
            for (int j=0; j<pr->nchrs; j++) {
                if (!strcasecmp(pr->chrs[j].uuid, e.uuid)) {
                    memcpy(pr->chrs[j].val, e.data, e.len);
                    pr->chrs[j].len = e.len;
                    for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
                        host_conn_t* hc = &BLE_CONNS[i];
                        if (hc->used && hc->central && hc->peer==pk && hc->psub[j]) {
                            e.conn = hc->conn;
                            e.indicate = !(pr->chrs[j].flags & DRV_BLE_F_NOTIFY);
                            ble_q_put(&e, false);
                        }
                    }
                }
            }
            return;
        }
        case DRV_BLE_WRITE:
            if (c==NULL || k<0 || !(BLE_CHR[k].flags & DRV_BLE_F_WRITE)) {
                return;                 // the stack rejects it
            }
            memcpy(BLE_CHR[k].val, e.data, e.len);
            BLE_CHR[k].len = e.len;
            e.chr = k;
            break;
        case DRV_BLE_SUBSCRIBE:
            if (c==NULL || k<0 ||
                !(BLE_CHR[k].flags & (DRV_BLE_F_NOTIFY|DRV_BLE_F_INDICATE))) {
                return;
            }
            c->sub[k] = (e.notify ? 1 : 0) | (e.indicate ? 2 : 0);
            e.chr = k;
            break;
        case DRV_BLE_MTU:
            if (c == NULL) {
                return;
            }
            break;
        case DRV_BLE_NONE:              // a read: the client gets the value
            if (c!=NULL && k>=0 && (BLE_CHR[k].flags & DRV_BLE_F_READ)) {
                trace("ble.read %d %s -> %.*s", e.conn, BLE_CHR[k].uuid,
                      BLE_CHR[k].len, (const char*) BLE_CHR[k].val);
            }
            return;
        case DRV_BLE_ADV:
            if (!BLE_SCANNING) {
                return;
            }
            break;
        case DRV_BLE_SCAN_DONE:
            if (!BLE_SCANNING || p->b!=BLE_SCAN_GEN) {
                return;                 // a scan before, already ended
            }
            BLE_SCANNING = false;
            e.status = "done";
            break;
    }
    ble_q_put(&e, false);
}

static const char* ble_not_started (const char* fn) {
    return drv_errf("%s : BLE is not started (ble.start)", fn);
}

const char* drv_ble_service (const char* uuid) {
    if (BLE_ON) {
        return drv_errf("ble.start : BLE is already started");
    }
    if (BLE_NSVC == DRV_BLE_SVC_MAX) {
        return drv_errf("ble.start : too many services (max %d)", DRV_BLE_SVC_MAX);
    }
    if (ble_uuid_size(uuid) == 0) {
        return drv_errf("ble.start : invalid UUID '%s'", uuid);
    }
    BLE_NSVC++;
    return NULL;
}

const char* drv_ble_char (const char* uuid, int flags, const uint8_t* v, int len) {
    if (BLE_NSVC == 0) {
        return drv_errf("ble.start : a characteristic with no service");
    }
    if (BLE_NCHR == DRV_BLE_CHR_MAX) {
        return drv_errf("ble.start : too many characteristics (max %d)", DRV_BLE_CHR_MAX);
    }
    if (ble_chr_find(uuid) >= 0) {
        return drv_errf("ble.start : duplicated characteristic '%s'", uuid);
    }
    if (len > DRV_BLE_VAL_MAX) {
        return drv_errf("ble.start : value of '%s' longer than %d bytes", uuid, DRV_BLE_VAL_MAX);
    }
    if (ble_uuid_size(uuid) == 0) {
        return drv_errf("ble.start : invalid UUID '%s'", uuid);
    }
    host_chr_t* c = &BLE_CHR[BLE_NCHR++];
    memset(c, 0, sizeof(*c));
    strcpy(c->uuid, uuid);
    c->flags = flags;
    if (len > 0) {
        memcpy(c->val, v, len);
    }
    c->len = len;
    return NULL;
}

void drv_ble_clear (void) {
    if (!BLE_ON) {
        BLE_NSVC = BLE_NCHR = 0;
    }
}

const char* drv_ble_start (const char* name) {
    if (BLE_ON) {
        return drv_errf("ble.start : BLE is already started");
    }
    if (strlen(name) > DRV_BLE_NAME_MAX) {
        return drv_errf("ble.start : name longer than %d characters", DRV_BLE_NAME_MAX);
    }
    drv_source_add(DRV_SRC_BLE, peek_ble);
    trace("ble.start %s (%d services, %d characteristics)", name, BLE_NSVC, BLE_NCHR);
    BLE_ON = true;
    BLE_ADV = BLE_SCANNING = false;
    memset(BLE_CONNS, 0, sizeof(BLE_CONNS));
    return NULL;
}

const char* drv_ble_stop (void) {
    if (!BLE_ON) {
        return NULL;
    }
    trace("ble.stop");
    for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
        if (BLE_CONNS[i].used) {
            drv_ble_evt_t e = { .kind=DRV_BLE_DISCONNECTED, .time_us=NOW,
                                .conn=BLE_CONNS[i].conn, .reason=HCI_LOCAL,
                                .central=BLE_CONNS[i].central };
            strcpy(e.addr, BLE_CONNS[i].addr);
            ble_q_put(&e, true);
            BLE_CONNS[i].used = false;
        }
    }
    if (BLE_CONNECTING) {
        drv_ble_evt_t e = { .kind=DRV_BLE_DISCONNECTED, .time_us=NOW, .conn=-1,
                            .reason=HCI_LOCAL, .central=true };
        strcpy(e.addr, BLE_CONNECT_ADDR);
        ble_q_put(&e, true);
        BLE_CONNECTING = false;
        BLE_CONN_GEN++;
    }
    if (BLE_SCANNING) {
        drv_ble_evt_t e = { .kind=DRV_BLE_SCAN_DONE, .time_us=NOW, .status="stopped" };
        ble_q_put(&e, true);
    }
    BLE_ON = BLE_ADV = BLE_SCANNING = false;
    BLE_SCAN_GEN++;
    BLE_NSVC = BLE_NCHR = 0;
    return NULL;
}

const char* drv_ble_advertise (const drv_ble_adv_opts_t* o) {
    if (!BLE_ON) {
        return ble_not_started("ble.advertise");
    }
    int u16 = 0, u32 = 0, u128 = 0;
    for (int i=0; i<o->nuuids; i++) {
        switch (ble_uuid_size(o->uuids[i])) {
            case 2:  u16++;  break;
            case 4:  u32++;  break;
            case 16: u128++; break;
            default: return drv_errf("ble.advertise : invalid UUID '%s'", o->uuids[i]);
        }
    }
    const char* name = (o->name != NULL) ? o->name : "";
    if (strlen(name) > DRV_BLE_NAME_MAX) {
        return drv_errf("ble.advertise : name longer than %d characters", DRV_BLE_NAME_MAX);
    }
    int used = 3 + (u16 ? 2+2*u16 : 0) + (u32 ? 2+4*u32 : 0) + (u128 ? 2+16*u128 : 0)
                 + ((o->data != NULL && o->len > 0) ? 2+o->len : 0);
    if (used > 31) {
        return drv_errf("ble.advertise : advertising data of %d bytes (max 31)", used);
    }
    if (o->interval_us > 0 && (o->interval_us < 20000 || o->interval_us > 10240000)) {
        return drv_errf("ble.advertise : interval out of 20 ms to 10.24 s");
    }
    trace("ble.advertise%s%s%s%.*s%s", (o->name != NULL) ? " " : "", name,
          (o->data != NULL && o->len > 0) ? " data=" : "",
          (o->data != NULL) ? o->len : 0, (o->data != NULL) ? (const char*) o->data : "",
          o->connectable ? "" : " (non-connectable)");
    BLE_ADV = true;
    BLE_ADV_CONN = o->connectable;
    return NULL;
}

const char* drv_ble_stop_advertise (void) {
    if (!BLE_ON) {
        return ble_not_started("ble.stop_advertise");
    }
    if (BLE_ADV) {
        trace("ble.stop_advertise");
    }
    BLE_ADV = false;
    return NULL;
}

const char* drv_ble_set (const char* uuid, const uint8_t* v, int len, bool* ok) {
    if (ok != NULL) {
        *ok = false;
    }
    int k = ble_chr_find(uuid);
    if (k < 0) {
        return drv_errf("ble.set : unknown characteristic '%s'", uuid);
    }
    if (len > DRV_BLE_VAL_MAX) {
        return drv_errf("ble.set : value longer than %d bytes", DRV_BLE_VAL_MAX);
    }
    memcpy(BLE_CHR[k].val, v, len);
    BLE_CHR[k].len = len;
    trace("ble.set %s %.*s", uuid, len, (const char*) v);
    for (int i=0; BLE_ON && i<DRV_BLE_CONN_MAX; i++) {
        if (BLE_CONNS[i].used && BLE_CONNS[i].sub[k]) {
            trace("ble.%s %d %s %.*s", (BLE_CONNS[i].sub[k] & 1) ? "notify" : "indicate",
                  BLE_CONNS[i].conn, uuid, len, (const char*) v);
        }
    }
    if (ok != NULL) {
        *ok = true;
    }
    return NULL;
}

const char* drv_ble_get (const char* uuid, const uint8_t** v, int* len) {
    int k = ble_chr_find(uuid);
    if (k < 0) {
        return drv_errf("ble.get : unknown characteristic '%s'", uuid);
    }
    *v = BLE_CHR[k].val;
    *len = BLE_CHR[k].len;
    return NULL;
}

const char* drv_ble_disconnect (int conn) {
    if (!BLE_ON) {
        return ble_not_started("ble.disconnect");
    }
    if (ble_conn_find(conn) == NULL) {
        return drv_errf("ble.disconnect : no such connection (%d)", conn);
    }
    trace("ble.disconnect %d", conn);
    pending_t p = { .at=NOW, .kind=P_BLE };    // as the board: the event comes after
    p.ble.kind = DRV_BLE_DISCONNECTED;
    p.ble.conn = conn;
    p.ble.reason = HCI_LOCAL;
    pending_add(p);
    return NULL;
}

const char* drv_ble_get_mac (char mac[18]) {
    strcpy(mac, HOST_BLE_MAC);
    return NULL;
}

const char* drv_ble_scan (const drv_ble_scan_opts_t* o) {
    if (!BLE_ON) {
        return ble_not_started("ble.scan");
    }
    if (BLE_SCANNING) {
        return drv_errf("ble.scan : a scan is in progress");
    }
    trace("ble.scan%s", o->active ? " active" : "");
    BLE_SCANNING = true;
    BLE_SCAN_GEN++;
    if (o->duration_us > 0) {
        pending_t p = { .at=NOW+o->duration_us, .kind=P_BLE, .b=BLE_SCAN_GEN };
        p.ble.kind = DRV_BLE_SCAN_DONE;
        pending_add(p);
    }
    return NULL;
}

const char* drv_ble_stop_scan (void) {
    if (!BLE_ON) {
        return ble_not_started("ble.stop_scan");
    }
    if (BLE_SCANNING) {
        trace("ble.stop_scan");
        drv_ble_evt_t e = { .kind=DRV_BLE_SCAN_DONE, .time_us=NOW, .status="stopped" };
        ble_q_put(&e, true);
        BLE_SCANNING = false;
        BLE_SCAN_GEN++;
    }
    return NULL;
}

const char* drv_ble_connect (const char* addr, const drv_ble_connect_opts_t* o) {
    if (!BLE_ON) {
        return ble_not_started("ble.connect");
    }
    if (!valid_mac(addr)) {
        return drv_errf("ble.connect : invalid address '%s'", addr);
    }
    if (BLE_CONNECTING) {
        return drv_errf("ble.connect : a connection is in progress");
    }
    if (BLE_SCANNING) {
        (void) drv_ble_stop_scan();
    }
    trace("ble.connect %s", addr);
    BLE_CONNECTING = true;
    BLE_CONN_GEN++;
    snprintf(BLE_CONNECT_ADDR, 18, "%s", addr);
    int64_t to = (o->timeout_us > 0) ? o->timeout_us : 5000000;
    bool known = ble_peer_find(addr) >= 0;
    pending_t p = { .at = NOW + (known ? 30000 : to), .kind=P_BLE, .b=BLE_CONN_GEN };
    p.ble.kind = known ? DRV_BLE_CONNECTED : DRV_BLE_DISCONNECTED;
    p.ble.conn = known ? BLE_NEXT_CONN++ : -1;
    p.ble.central = true;
    p.ble.reason = HCI_FAILED;
    snprintf(p.ble.addr, 18, "%s", addr);
    pending_add(p);
    return NULL;
}

// The characteristic `uuid` of the peer of a connection as a central.
static const char* ble_peer_chr (const char* fn, int conn, const char* uuid,
                                 host_conn_t** out, int* k) {
    if (!BLE_ON) {
        return ble_not_started(fn);
    }
    if (ble_uuid_size(uuid) == 0) {
        return drv_errf("%s : invalid UUID '%s'", fn, uuid);
    }
    host_conn_t* c = ble_conn_find(conn);
    if (c==NULL || !c->central) {
        return drv_errf("%s : no connection %d to a peripheral", fn, conn);
    }
    host_peer_t* pr = &BLE_PEERS[c->peer];
    for (int i=0; i<pr->nchrs; i++) {
        if (!strcasecmp(pr->chrs[i].uuid, uuid)) {
            *out = c;
            *k = i;
            return NULL;
        }
    }
    return drv_errf("%s : the peer has no characteristic '%s'", fn, uuid);
}

static void ble_result (int conn, drv_ble_kind_t kind, const char* uuid, bool on,
                        const uint8_t* v, int len) {
    pending_t p = { .at=NOW, .kind=P_BLE };     // as the board: the result comes after
    p.ble.kind = kind;
    p.ble.conn = conn;
    p.ble.status = "success";
    p.ble.notify = on;
    snprintf(p.ble.uuid, DRV_BLE_UUID_MAX, "%s", uuid);
    if (len > 0) {
        memcpy(p.ble.data, v, len);
    }
    p.ble.len = len;
    pending_add(p);
}

const char* drv_ble_read (int conn, const char* uuid) {
    host_conn_t* c;
    int k;
    const char* err = ble_peer_chr("ble.read", conn, uuid, &c, &k);
    if (err != NULL) {
        return err;
    }
    host_peer_t* pr = &BLE_PEERS[c->peer];
    if (!(pr->chrs[k].flags & DRV_BLE_F_READ)) {
        return drv_errf("ble.read : '%s' is not readable", uuid);
    }
    trace("ble.read %d %s", conn, uuid);
    ble_result(conn, DRV_BLE_CLIENT_READ, pr->chrs[k].uuid, false, pr->chrs[k].val, pr->chrs[k].len);
    return NULL;
}

const char* drv_ble_write (int conn, const char* uuid, const uint8_t* v, int len, bool response) {
    host_conn_t* c;
    int k;
    const char* err = ble_peer_chr("ble.write", conn, uuid, &c, &k);
    if (err != NULL) {
        return err;
    }
    if (len > DRV_BLE_VAL_MAX) {
        return drv_errf("ble.write : value longer than %d bytes", DRV_BLE_VAL_MAX);
    }
    host_peer_t* pr = &BLE_PEERS[c->peer];
    if (!(pr->chrs[k].flags & DRV_BLE_F_WRITE)) {
        return drv_errf("ble.write : '%s' is not writable", uuid);
    }
    trace("ble.write %d %s %.*s%s", conn, uuid, len, (const char*) v, response ? "" : " (no response)");
    memcpy(pr->chrs[k].val, v, len);
    pr->chrs[k].len = len;
    ble_result(conn, DRV_BLE_CLIENT_WRITE, pr->chrs[k].uuid, false, NULL, 0);
    return NULL;
}

const char* drv_ble_subscribe (int conn, const char* uuid, bool on) {
    const char* fn = on ? "ble.subscribe" : "ble.unsubscribe";
    host_conn_t* c;
    int k;
    const char* err = ble_peer_chr(fn, conn, uuid, &c, &k);
    if (err != NULL) {
        return err;
    }
    host_peer_t* pr = &BLE_PEERS[c->peer];
    if (!(pr->chrs[k].flags & (DRV_BLE_F_NOTIFY|DRV_BLE_F_INDICATE))) {
        return drv_errf("%s : '%s' does not notify", fn, uuid);
    }
    trace("%s %d %s", fn, conn, uuid);
    c->psub[k] = on;
    ble_result(conn, DRV_BLE_CLIENT_SUBSCRIBE, pr->chrs[k].uuid, on, NULL, 0);
    return NULL;
}

const char* drv_ble_services (int conn, drv_ble_peer_t* out) {
    if (!BLE_ON) {
        return ble_not_started("ble.services");
    }
    host_conn_t* c = ble_conn_find(conn);
    if (c==NULL || !c->central) {
        return drv_errf("ble.services : no connection %d to a peripheral", conn);
    }
    host_peer_t* pr = &BLE_PEERS[c->peer];
    out->nsvcs = pr->nsvcs;
    memcpy(out->svcs, pr->svcs, sizeof(pr->svcs));
    out->nchrs = pr->nchrs;
    for (int i=0; i<pr->nchrs; i++) {
        strcpy(out->chrs[i].uuid, pr->chrs[i].uuid);
        out->chrs[i].flags = pr->chrs[i].flags;
        out->chrs[i].svc = pr->chrs[i].svc;
    }
    return NULL;
}

const char* drv_ble_chr_uuid (int chr) {
    return (chr>=0 && chr<BLE_NCHR) ? BLE_CHR[chr].uuid : "";
}

void drv_ble_stats (drv_ble_stats_t* st) {
    st->dropped = BLE_DROPPED;
}

bool drv_ble_next (drv_ble_evt_t* evt) {
    if (Q_BLE_N == 0) {
        return false;
    }
    *evt = Q_BLE[Q_BLE_HEAD];
    Q_BLE_HEAD = (Q_BLE_HEAD + 1) % BLE_QUEUE_LEN;
    Q_BLE_N--;
    return true;
}

///////////////////////////////////////////////////////////////////////////////
// PREFERENCES: in memory
///////////////////////////////////////////////////////////////////////////////

typedef enum { NV_INT, NV_BOOL, NV_STR } nv_type_t;

typedef struct {
    bool used;
    char ns[16];
    char key[16];
    nv_type_t type;
    int32_t i;
    char* s;
} nv_t;

#define NV_MAX 64
static nv_t NV[NV_MAX];
static char NS[16] = "";        // the open namespace, or ""
static bool NS_RO = false;

static const char* nv_check (const char* fn, const char* key, bool write) {
    if (NS[0] == '\0') {
        return drv_errf("%s : no namespace is open (call preferences.open first)", fn);
    }
    size_t n = strlen(key);
    if (n<1 || n>15) {
        return drv_errf("%s : key length must be between 1 and 15 characters", fn);
    }
    if (write && NS_RO) {
        return drv_errf("%s : failed to write '%s': ESP_ERR_NVS_READ_ONLY", fn, key);
    }
    return NULL;
}

static nv_t* nv_find (const char* key) {
    for (int i=0; i<NV_MAX; i++) {
        if (NV[i].used && !strcmp(NV[i].ns,NS) && !strcmp(NV[i].key,key)) {
            return &NV[i];
        }
    }
    return NULL;
}

static nv_t* nv_new (const char* fn, const char* key, nv_type_t type, const char** err) {
    nv_t* v = nv_find(key);
    if (v == NULL) {
        for (int i=0; i<NV_MAX && v==NULL; i++) {
            if (!NV[i].used) {
                v = &NV[i];
            }
        }
        if (v == NULL) {
            *err = drv_errf("%s : failed to write '%s': ESP_ERR_NVS_NOT_ENOUGH_SPACE", fn, key);
            return NULL;
        }
        v->used = true;
        strcpy(v->ns, NS);
        strcpy(v->key, key);
    }
    free(v->s);
    v->s = NULL;
    v->type = type;
    return v;
}

const char* drv_prefs_open (const char* ns, bool readonly, const char* part) {
    size_t n = strlen(ns);
    if (n<1 || n>15) {
        return drv_errf("preferences.open : namespace length must be between 1 and 15 characters");
    }
    strcpy(NS, ns);
    NS_RO = readonly;
    trace("preferences.open %s%s%s%s", ns, readonly ? " readonly" : "",
          part ? " " : "", part ? part : "");
    return NULL;
}

const char* drv_prefs_close (void) {
    if (NS[0] != '\0') {
        trace("preferences.close %s", NS);
    }
    NS[0] = '\0';
    return NULL;
}

const char* drv_prefs_commit (void) {
    const char* e = (NS[0]=='\0') ? nv_check("preferences.commit", "", false) : NULL;
    return e;
}

const char* drv_prefs_put_int (const char* key, int32_t i, bool commit) {
    (void) commit;
    const char* e = nv_check("preferences.put_int", key, true);
    nv_t* v = (e == NULL) ? nv_new("preferences.put_int", key, NV_INT, &e) : NULL;
    if (v != NULL) {
        v->i = i;
        trace("preferences.put_int %s %d", key, (int)i);
    }
    return e;
}

const char* drv_prefs_get_int (const char* key, bool* found, int32_t* i) {
    const char* e = nv_check("preferences.get_int", key, false);
    nv_t* v = (e == NULL) ? nv_find(key) : NULL;
    *found = (v!=NULL && v->type==NV_INT);
    if (*found) {
        *i = v->i;
    } else if (v != NULL) {
        e = drv_errf("preferences.get_int : failed to read int '%s': "
                     "ESP_ERR_NVS_TYPE_MISMATCH", key);
    }
    return e;
}

const char* drv_prefs_put_bool (const char* key, bool b, bool commit) {
    (void) commit;
    const char* e = nv_check("preferences.put_bool", key, true);
    nv_t* v = (e == NULL) ? nv_new("preferences.put_bool", key, NV_BOOL, &e) : NULL;
    if (v != NULL) {
        v->i = b;
        trace("preferences.put_bool %s %s", key, b ? "true" : "false");
    }
    return e;
}

const char* drv_prefs_get_bool (const char* key, bool* found, bool* b) {
    const char* e = nv_check("preferences.get_bool", key, false);
    nv_t* v = (e == NULL) ? nv_find(key) : NULL;
    *found = (v!=NULL && v->type==NV_BOOL);
    if (*found) {
        *b = v->i;
    } else if (v != NULL) {
        e = drv_errf("preferences.get_bool : failed to read bool '%s': "
                     "ESP_ERR_NVS_TYPE_MISMATCH", key);
    }
    return e;
}

const char* drv_prefs_put_str (const char* key, const char* s, bool commit) {
    (void) commit;
    const char* e = nv_check("preferences.put_string", key, true);
    nv_t* v = (e == NULL) ? nv_new("preferences.put_string", key, NV_STR, &e) : NULL;
    if (v != NULL) {
        v->s = strdup(s);
        trace("preferences.put_string %s %s", key, s);
    }
    return e;
}

const char* drv_prefs_get_str (const char* key, bool* found, const char** s) {
    const char* e = nv_check("preferences.get_string", key, false);
    nv_t* v = (e == NULL) ? nv_find(key) : NULL;
    *found = (v!=NULL && v->type==NV_STR);
    if (*found) {
        *s = v->s;
    } else if (v != NULL) {
        e = drv_errf("preferences.get_string : failed to read string '%s': "
                     "ESP_ERR_NVS_TYPE_MISMATCH", key);
    }
    return e;
}

const char* drv_prefs_is_key (const char* key, bool* yes) {
    const char* e = nv_check("preferences.is_key", key, false);
    *yes = (e == NULL) && (nv_find(key) != NULL);
    return e;
}

const char* drv_prefs_remove (const char* key, bool commit) {
    (void) commit;
    const char* e = nv_check("preferences.remove", key, true);
    nv_t* v = (e == NULL) ? nv_find(key) : NULL;
    if (v != NULL) {
        free(v->s);
        memset(v, 0, sizeof(*v));
        trace("preferences.remove %s", key);
    }
    return e;
}

const char* drv_prefs_clear (bool commit) {
    (void) commit;
    const char* e = nv_check("preferences.clear", "x", true);
    if (e == NULL) {
        for (int i=0; i<NV_MAX; i++) {
            if (NV[i].used && !strcmp(NV[i].ns, NS)) {
                free(NV[i].s);
                memset(&NV[i], 0, sizeof(NV[i]));
            }
        }
        trace("preferences.clear %s", NS);
    }
    return e;
}

///////////////////////////////////////////////////////////////////////////////
// MEMORY: fixed numbers, close to an ESP32 with nothing running
///////////////////////////////////////////////////////////////////////////////

void drv_meminfo (drv_meminfo_t* m) {
    m->heap_total            = 320 * 1024;
    m->heap_free             = 280 * 1024;
    m->heap_min_free         = 270 * 1024;
    m->heap_largest_free     = 110 * 1024;
    m->internal_total        = 320 * 1024;
    m->internal_free         = 280 * 1024;
    m->internal_min_free     = 270 * 1024;
    m->internal_largest_free = 110 * 1024;
    m->stack_free            = 4096;
    m->stack_total           = 16 * 1024;
    m->stack_used            = 2 * 1024;
    m->stack_peak            = m->stack_total - m->stack_free;
    m->static_ram            = 18 * 1024;
    m->flash_app             = 357 * 1024;
    m->flash_partition       = 4032 * 1024;
    m->flash_chip            = 4096 * 1024;
}

///////////////////////////////////////////////////////////////////////////////
// SLEEP AND RTC RETENTION MEMORY
///////////////////////////////////////////////////////////////////////////////

static bool valid_rtc_pin (int p) {
    return p==0 || p==2 || p==4 || (p>=12 && p<=15) ||
           (p>=25 && p<=27) || (p>=32 && p<=39);
}

const char* drv_sleep_validate (bool is_deep, const drv_sleep_cfg_t* cfg) {
    const char* fn = is_deep ? "sleep.deep" : "sleep.light";
    if (cfg == NULL) {
        return drv_errf("%s : missing sleep configuration", fn);
    }
    if (cfg->duration_us < 0) {
        return drv_errf("%s : duration must be positive", fn);
    }
    if (cfg->has_ext0) {
        if (!valid_rtc_pin(cfg->ext0_pin)) {
            return drv_errf("%s : ext0 pin %d is not a valid RTC GPIO", fn, cfg->ext0_pin);
        }
        if (cfg->ext0_level != 0 && cfg->ext0_level != 1) {
            return drv_errf("%s : ext0 level must be 0 or 1", fn);
        }
        if (cfg->ext0_pull != NULL &&
            strcmp(cfg->ext0_pull, "none") &&
            strcmp(cfg->ext0_pull, "up") &&
            strcmp(cfg->ext0_pull, "down")) {
            return drv_errf("%s : invalid ext0 pull '%s' (expected none, up, down)",
                            fn, cfg->ext0_pull);
        }
    }
    if (cfg->ext1_n > 0) {
        for (int i = 0; i < cfg->ext1_n; i++) {
            if (!valid_rtc_pin(cfg->ext1_pins[i])) {
                return drv_errf("%s : ext1 pin %d is not a valid RTC GPIO", fn, cfg->ext1_pins[i]);
            }
        }
        if (cfg->ext1_mode != NULL &&
            strcmp(cfg->ext1_mode, "any_high") &&
            strcmp(cfg->ext1_mode, "all_low")) {
            return drv_errf("%s : invalid ext1 mode '%s' (expected any_high or all_low)",
                            fn, cfg->ext1_mode);
        }
    }
    if (cfg->gpio_n > 0) {
        if (is_deep) {
            return drv_errf("%s : digital gpio wakeup is only supported in sleep.light "
                            "(use ext0 or ext1 for deep sleep)", fn);
        }
        for (int i = 0; i < cfg->gpio_n; i++) {
            if (!valid_pin(cfg->gpio[i].pin)) {
                return drv_errf("%s : invalid GPIO pin %d", fn, cfg->gpio[i].pin);
            }
            if (cfg->gpio[i].level != 0 && cfg->gpio[i].level != 1) {
                return drv_errf("%s : gpio wakeup level must be 0 or 1", fn);
            }
        }
    }
    if (cfg->isolate_n > 0) {
        if (!is_deep) {
            return drv_errf("%s : isolate is only supported in sleep.deep", fn);
        }
        for (int i = 0; i < cfg->isolate_n; i++) {
            if (!valid_rtc_pin(cfg->isolate[i])) {
                return drv_errf("%s : isolate pin %d is not a valid RTC GPIO", fn, cfg->isolate[i]);
            }
        }
    }
    bool has_wake = (cfg->duration_us > 0) || cfg->has_ext0 ||
                    (cfg->ext1_n > 0) || (cfg->gpio_n > 0);
    if (!has_wake && !(is_deep && cfg->force)) {
        return drv_errf("%s : no wakeup source configured "
                        "(pass duration, ext0, ext1%s)",
                        fn, is_deep ? ", or force=true" : ", or gpio");
    }
    return NULL;
}

const char* drv_sleep_deep (const drv_sleep_cfg_t* cfg) {
    script_read();
    const char* err = drv_sleep_validate(true, cfg);
    if (err != NULL) {
        return err;
    }
    char buf[160];
    int n = snprintf(buf, sizeof(buf), "sleep.deep");
    if (cfg->duration_us > 0) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, " duration=%lldms",
                      (long long)(cfg->duration_us / 1000));
    }
    if (cfg->has_ext0) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, " ext0=%d:%d",
                      cfg->ext0_pin, cfg->ext0_level);
    }
    if (cfg->ext1_n > 0) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, " ext1=%d(%s)",
                      cfg->ext1_n, cfg->ext1_mode ? cfg->ext1_mode : "any_high");
    }
    if (cfg->isolate_n > 0) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, " isolate=%d", cfg->isolate_n);
    }
    if (cfg->force) {
        snprintf(buf + n, sizeof(buf) - (size_t)n, " force");
    }
    trace("%s", buf);
    QUIT = true;
    return NULL;
}

static bool pin_matches_light_wake (const drv_sleep_cfg_t* cfg, int pin, int level,
                                    const char** cause_out, int* ext1_pin_out) {
    for (int i = 0; i < cfg->gpio_n; i++) {
        if (cfg->gpio[i].pin == pin && cfg->gpio[i].level == level) {
            *cause_out = "gpio";
            return true;
        }
    }
    if (cfg->has_ext0 && cfg->ext0_pin == pin && cfg->ext0_level == level) {
        *cause_out = "ext0";
        return true;
    }
    if (cfg->ext1_n > 0) {
        bool all_low = (cfg->ext1_mode != NULL && !strcmp(cfg->ext1_mode, "all_low"));
        for (int i = 0; i < cfg->ext1_n; i++) {
            if (cfg->ext1_pins[i] == pin) {
                if (!all_low && level == 1) {
                    *cause_out = "ext1";
                    *ext1_pin_out = pin;
                    return true;
                }
                if (all_low && level == 0) {
                    bool ok = true;
                    for (int j = 0; j < cfg->ext1_n; j++) {
                        int lv = (cfg->ext1_pins[j] == pin) ? level : PINS[cfg->ext1_pins[j]].level;
                        if (lv != 0) ok = false;
                    }
                    if (ok) {
                        *cause_out = "ext1";
                        *ext1_pin_out = pin;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

const char* drv_sleep_light (const drv_sleep_cfg_t* cfg, drv_sleep_wake_t* wake) {
    script_read();
    const char* err = drv_sleep_validate(false, cfg);
    if (err != NULL) {
        return err;
    }
    trace("sleep.light duration=%lldms",
          (long long)(cfg->duration_us > 0 ? cfg->duration_us / 1000 : 0));

    int64_t t0 = NOW;
    int64_t deadline = (cfg->duration_us > 0) ? (t0 + cfg->duration_us) : -1;

    // Find the earliest pending pin event matching a configured wakeup source
    int best_idx = -1;
    const char* pin_cause = NULL;
    int ext1_pin = -1;
    for (int i = 0; i < NPEND; i++) {
        if (PEND[i].kind != P_PIN) continue;
        if (deadline >= 0 && PEND[i].at > deadline) continue;
        const char* c = NULL;
        int ep = -1;
        if (pin_matches_light_wake(cfg, PEND[i].a, PEND[i].b, &c, &ep)) {
            if (best_idx == -1 || PEND[i].at < PEND[best_idx].at ||
                (PEND[i].at == PEND[best_idx].at && PEND[i].seq < PEND[best_idx].seq)) {
                best_idx = i;
                pin_cause = c;
                ext1_pin = ep;
            }
        }
    }

    memset(wake, 0, sizeof(*wake));
    int64_t target = t0;
    if (best_idx != -1) {
        target = PEND[best_idx].at;
        wake->cause = pin_cause;
        wake->causes[0] = pin_cause;
        wake->causes_n = 1;
        if (ext1_pin >= 0) {
            wake->pins[0] = ext1_pin;
            wake->pins_n = 1;
        }
    } else if (deadline >= 0) {
        target = deadline;
        wake->cause = "timer";
        wake->causes[0] = "timer";
        wake->causes_n = 1;
    } else {
        wake->cause = "none";
    }

    if (target > NOW) {
        sleep_us(target - NOW);
        NOW = target;
    }
    // Fire any pending events up to wakeup time (updating pin levels)
    while (1) {
        int k = pending_next();
        if (k == -1 || PEND[k].at > NOW) break;
        pending_t p = PEND[k];
        PEND[k] = PEND[--NPEND];
        pending_fire(p);
    }
    wake->slept_us = NOW - t0;
    SLEEP_WAKE = *wake;
    return NULL;
}

void drv_sleep_info (drv_sleep_wake_t* wake) {
    script_read();
    *wake = SLEEP_WAKE;
}

const char* drv_sleep_reset_reason (void) {
    script_read();
    return SLEEP_RESET;
}

static const char* hrtc_check_key (const char* fn, const char* key) {
    size_t n = (key != NULL) ? strlen(key) : 0;
    if (n < 1 || n > 15) {
        return drv_errf("%s : key length must be between 1 and 15 characters", fn);
    }
    return NULL;
}

static host_rtc_slot_t* hrtc_find (const char* key) {
    script_read();
    for (int i = 0; i < HOST_RTC_SLOTS; i++) {
        if (HOST_RTC[i].used && !strcmp(HOST_RTC[i].key, key)) {
            return &HOST_RTC[i];
        }
    }
    return NULL;
}

const char* drv_rtc_put_int (const char* key, int64_t v) {
    script_read();
    const char* err = hrtc_check_key("sleep.rtc_put_int", key);
    if (err != NULL) return err;
    if (host_rtc_put_raw(key, HRTC_INT, v, NULL) != NULL) {
        return drv_errf("sleep.rtc_put_int : RTC memory store is full (max %d keys)", HOST_RTC_SLOTS);
    }
    trace("sleep.rtc_put_int %s %lld", key, (long long)v);
    return NULL;
}

const char* drv_rtc_get_int (const char* key, bool* found, int64_t* v) {
    const char* err = hrtc_check_key("sleep.rtc_get_int", key);
    if (err != NULL) return err;
    host_rtc_slot_t* sl = hrtc_find(key);
    if (sl == NULL) { *found = false; return NULL; }
    if (sl->type != HRTC_INT) {
        return drv_errf("sleep.rtc_get_int : key '%s' is not an int", key);
    }
    *found = true;
    *v = sl->i;
    return NULL;
}

const char* drv_rtc_put_bool (const char* key, bool v) {
    script_read();
    const char* err = hrtc_check_key("sleep.rtc_put_bool", key);
    if (err != NULL) return err;
    if (host_rtc_put_raw(key, HRTC_BOOL, v ? 1 : 0, NULL) != NULL) {
        return drv_errf("sleep.rtc_put_bool : RTC memory store is full (max %d keys)", HOST_RTC_SLOTS);
    }
    trace("sleep.rtc_put_bool %s %s", key, v ? "true" : "false");
    return NULL;
}

const char* drv_rtc_get_bool (const char* key, bool* found, bool* v) {
    const char* err = hrtc_check_key("sleep.rtc_get_bool", key);
    if (err != NULL) return err;
    host_rtc_slot_t* sl = hrtc_find(key);
    if (sl == NULL) { *found = false; return NULL; }
    if (sl->type != HRTC_BOOL) {
        return drv_errf("sleep.rtc_get_bool : key '%s' is not a bool", key);
    }
    *found = true;
    *v = (sl->i != 0);
    return NULL;
}

const char* drv_rtc_put_str (const char* key, const char* v) {
    script_read();
    const char* err = hrtc_check_key("sleep.rtc_put_string", key);
    if (err != NULL) return err;
    size_t len = (v != NULL) ? strlen(v) : 0;
    if (len >= DRV_RTC_STR_MAX) {
        return drv_errf("sleep.rtc_put_string : string length %d exceeds max %d",
                        (int)len, DRV_RTC_STR_MAX - 1);
    }
    if (host_rtc_put_raw(key, HRTC_STR, 0, v) != NULL) {
        return drv_errf("sleep.rtc_put_string : RTC memory store is full (max %d keys)", HOST_RTC_SLOTS);
    }
    trace("sleep.rtc_put_string %s %s", key, v);
    return NULL;
}

const char* drv_rtc_get_str (const char* key, bool* found, const char** v) {
    const char* err = hrtc_check_key("sleep.rtc_get_string", key);
    if (err != NULL) return err;
    host_rtc_slot_t* sl = hrtc_find(key);
    if (sl == NULL) { *found = false; return NULL; }
    if (sl->type != HRTC_STR) {
        return drv_errf("sleep.rtc_get_string : key '%s' is not a string", key);
    }
    *found = true;
    *v = sl->s;
    return NULL;
}

const char* drv_rtc_is_key (const char* key, bool* yes) {
    const char* err = hrtc_check_key("sleep.rtc_is_key", key);
    if (err != NULL) return err;
    *yes = (hrtc_find(key) != NULL);
    return NULL;
}

const char* drv_rtc_remove (const char* key) {
    const char* err = hrtc_check_key("sleep.rtc_remove", key);
    if (err != NULL) return err;
    host_rtc_slot_t* sl = hrtc_find(key);
    if (sl != NULL) {
        memset(sl, 0, sizeof(*sl));
        trace("sleep.rtc_remove %s", key);
    }
    return NULL;
}

void drv_rtc_clear (void) {
    script_read();
    memset(HOST_RTC, 0, sizeof(HOST_RTC));
    trace("sleep.rtc_clear");
}

///////////////////////////////////////////////////////////////////////////////
// PCNT (host simulation)
///////////////////////////////////////////////////////////////////////////////

static struct {
    bool    active;
    bool    invert;
    int32_t count;
    bool    watching;
    int32_t target;
} PCNT[DRV_PCNT_UNITS];

static bool PCNT_INITED = false;

static bool peek_pcnt (int64_t* t) {
    if (Q_PCNT_N == 0) {
        return false;
    }
    *t = Q_PCNT[Q_PCNT_HEAD].time_us;
    return true;
}

static void pcnt_init (void) {
    if (PCNT_INITED) {
        return;
    }
    drv_source_add(DRV_SRC_PCNT, peek_pcnt);
    PCNT_INITED = true;
}

static const char* pcnt_bad_unit (const char* fn, int unit, bool need_active) {
    if (unit < 0 || unit >= DRV_PCNT_UNITS) {
        return drv_errf("%s : invalid PCNT unit %d (expected 0..%d)",
                        fn, unit, DRV_PCNT_UNITS - 1);
    }
    if (need_active && !PCNT[unit].active) {
        return drv_errf("%s : PCNT unit %d is not set up (call pcnt.setup first)",
                        fn, unit);
    }
    return NULL;
}

static void pcnt_fire (int unit, int32_t delta) {
    if (unit < 0 || unit >= DRV_PCNT_UNITS || !PCNT[unit].active) {
        return;
    }
    int32_t eff  = PCNT[unit].invert ? -delta : delta;
    int32_t prev = PCNT[unit].count;
    PCNT[unit].count += eff;
    if (PCNT[unit].watching) {
        int32_t tgt = PCNT[unit].target;
        bool hit = (eff > 0 && prev < tgt && PCNT[unit].count >= tgt) ||
                   (eff < 0 && prev > tgt && PCNT[unit].count <= tgt);
        if (hit && Q_PCNT_N < PCNT_QUEUE_LEN) {
            drv_pcnt_evt_t e = { .time_us = NOW, .unit = unit, .count = tgt };
            Q_PCNT[(Q_PCNT_HEAD + Q_PCNT_N++) % PCNT_QUEUE_LEN] = e;
        }
    }
}

const char* drv_pcnt_setup (int unit, const drv_pcnt_cfg_t* cfg) {
    pcnt_init();
    const char* e = pcnt_bad_unit("pcnt.setup", unit, false);
    if (e != NULL) {
        return e;
    }
    if (!valid_pin(cfg->pin_a)) {
        return drv_errf("pcnt.setup : invalid GPIO pin %d for pin_a", cfg->pin_a);
    }
    bool quad = (cfg->pin_b >= 0);
    if (quad) {
        if (!valid_pin(cfg->pin_b)) {
            return drv_errf("pcnt.setup : invalid GPIO pin %d for options.pin_b", cfg->pin_b);
        }
        if (cfg->pin_b == cfg->pin_a) {
            return drv_errf("pcnt.setup : pin_a and options.pin_b must be different");
        }
    }

    const char* pull = (cfg->pull != NULL) ? cfg->pull : "none";
    if (strcmp(pull, "none") && strcmp(pull, "up") && strcmp(pull, "down")) {
        return drv_errf("pcnt.setup : invalid options.pull '%s' (expected none, up or down)", pull);
    }
    if (strcmp(pull, "none")) {
        if (!valid_output_pin(cfg->pin_a)) {
            return drv_errf("pcnt.setup : GPIO pin %d has no internal pull resistor", cfg->pin_a);
        }
        if (quad && !valid_output_pin(cfg->pin_b)) {
            return drv_errf("pcnt.setup : GPIO pin %d has no internal pull resistor", cfg->pin_b);
        }
    }

    const char* mode;
    if (quad) {
        mode = (cfg->mode != NULL) ? cfg->mode : "x2";
        if (strcmp(mode, "x1") && strcmp(mode, "x2") && strcmp(mode, "x4")) {
            return drv_errf("pcnt.setup : invalid quadrature options.mode '%s' "
                            "(expected x1, x2 or x4)", mode);
        }
    } else {
        mode = (cfg->mode != NULL) ? cfg->mode : "rising";
        if (strcmp(mode, "rising") && strcmp(mode, "falling") && strcmp(mode, "both")) {
            return drv_errf("pcnt.setup : invalid options.mode '%s' "
                            "(expected rising, falling or both)", mode);
        }
    }

    int64_t glitch = (cfg->glitch_ns < 0) ? 1000 : cfg->glitch_ns;
    if (glitch > DRV_PCNT_GLITCH_MAX) {
        return drv_errf("pcnt.setup : options.glitch_ns must be <= %d ns",
                        DRV_PCNT_GLITCH_MAX);
    }

    PCNT[unit].active   = true;
    PCNT[unit].invert   = cfg->invert;
    PCNT[unit].count    = 0;
    PCNT[unit].watching = false;
    PCNT[unit].target   = 0;
    if (quad) {
        trace("pcnt.setup %d a=%d b=%d mode=%s pull=%s invert=%d glitch=%lld",
              unit, cfg->pin_a, cfg->pin_b, mode, pull,
              cfg->invert ? 1 : 0, (long long) glitch);
    } else {
        trace("pcnt.setup %d a=%d mode=%s pull=%s invert=%d glitch=%lld",
              unit, cfg->pin_a, mode, pull,
              cfg->invert ? 1 : 0, (long long) glitch);
    }
    return NULL;
}

const char* drv_pcnt_stop (int unit) {
    pcnt_init();
    const char* e = pcnt_bad_unit("pcnt.stop", unit, false);
    if (e != NULL) {
        return e;
    }
    if (PCNT[unit].active) {
        PCNT[unit].active   = false;
        PCNT[unit].watching = false;
        PCNT[unit].count    = 0;
        trace("pcnt.stop %d", unit);
    }
    return NULL;
}

void drv_pcnt_stop_all (void) {
    if (!PCNT_INITED) {
        return;
    }
    for (int i = 0; i < DRV_PCNT_UNITS; i++) {
        (void) drv_pcnt_stop(i);
    }
}

const char* drv_pcnt_read (int unit, int32_t* count) {
    pcnt_init();
    const char* e = pcnt_bad_unit("pcnt.read", unit, true);
    if (e != NULL) {
        return e;
    }
    *count = PCNT[unit].count;
    return NULL;
}

const char* drv_pcnt_clear (int unit) {
    pcnt_init();
    const char* e = pcnt_bad_unit("pcnt.clear", unit, true);
    if (e != NULL) {
        return e;
    }
    PCNT[unit].count = 0;
    trace("pcnt.clear %d", unit);
    return NULL;
}

const char* drv_pcnt_watch (int unit, int32_t target) {
    pcnt_init();
    const char* e = pcnt_bad_unit("pcnt.watch", unit, true);
    if (e != NULL) {
        return e;
    }
    PCNT[unit].watching = true;
    PCNT[unit].target   = target;
    trace("pcnt.watch %d %d", unit, (int) target);
    return NULL;
}

const char* drv_pcnt_unwatch (int unit) {
    pcnt_init();
    const char* e = pcnt_bad_unit("pcnt.unwatch", unit, true);
    if (e != NULL) {
        return e;
    }
    PCNT[unit].watching = false;
    trace("pcnt.unwatch %d", unit);
    return NULL;
}

bool drv_pcnt_next (drv_pcnt_evt_t* evt) {
    if (Q_PCNT_N == 0) {
        return false;
    }
    *evt = Q_PCNT[Q_PCNT_HEAD];
    Q_PCNT_HEAD = (Q_PCNT_HEAD + 1) % PCNT_QUEUE_LEN;
    Q_PCNT_N--;
    return true;
}

///////////////////////////////////////////////////////////////////////////////
// UART (host simulation)
///////////////////////////////////////////////////////////////////////////////

static struct {
    bool             started;
    bool             lines;
    bool             has_tx;
    bool             has_rx;
    uint8_t          line_buf[DRV_UART_MAX_DATA];
    int              line_len;
    drv_uart_stats_t stats;
} UART[DRV_UART_PORTS];

static bool UART_INITED = false;

static bool peek_uart (int64_t* t) {
    if (Q_UART_N == 0) {
        return false;
    }
    *t = Q_UART[Q_UART_HEAD].time_us;
    return true;
}

static void uart_init (void) {
    if (UART_INITED) {
        return;
    }
    drv_source_add(DRV_SRC_UART, peek_uart);
    UART_INITED = true;
}

static void uart_q_put (int port, const drv_uart_evt_t* e, bool force) {
    if (Q_UART_N == UART_QUEUE_LEN) {
        if (!force) {
            UART[port].stats.dropped++;
            return;
        }
        Q_UART_HEAD = (Q_UART_HEAD + 1) % UART_QUEUE_LEN;
        Q_UART_N--;
    }
    Q_UART[(Q_UART_HEAD + Q_UART_N++) % UART_QUEUE_LEN] = *e;
}

static const char* uart_bad_port (const char* fn, int port, bool need_started) {
    if (port < 0 || port >= DRV_UART_PORTS) {
        return drv_errf("%s : invalid UART port %d (expected 0..%d)",
                        fn, port, DRV_UART_PORTS - 1);
    }
    if (need_started && !UART[port].started) {
        return drv_errf("%s : UART port %d is not started (call uart.start first)",
                        fn, port);
    }
    return NULL;
}

static void uart_emit_recv (int port, const uint8_t* data, int len) {
    drv_uart_evt_t e;
    memset(&e, 0, sizeof(e));
    e.kind    = DRV_UART_RECV;
    e.time_us = NOW;
    e.port    = port;
    e.len     = len;
    if (len > 0) {
        memcpy(e.data, data, (size_t) len);
    }
    uart_q_put(port, &e, false);
}

static void uart_fire (int port, const uint8_t* data, int len) {
    if (port < 0 || port >= DRV_UART_PORTS || !UART[port].started || !UART[port].has_rx) {
        return;
    }
    UART[port].stats.rx_bytes += (uint32_t) len;
    if (!UART[port].lines) {
        if (len > 0) {
            uart_emit_recv(port, data, len);
        }
        return;
    }
    for (int i = 0; i < len; i++) {
        uint8_t c = data[i];
        if (c == '\r' || c == '\n') {
            if (UART[port].line_len > 0) {
                uart_emit_recv(port, UART[port].line_buf, UART[port].line_len);
                UART[port].line_len = 0;
            }
        } else {
            UART[port].line_buf[UART[port].line_len++] = c;
            if (UART[port].line_len == DRV_UART_MAX_DATA) {
                uart_emit_recv(port, UART[port].line_buf, UART[port].line_len);
                UART[port].line_len = 0;
            }
        }
    }
}

const char* drv_uart_start (int port, const drv_uart_cfg_t* cfg) {
    uart_init();
    const char* e = uart_bad_port("uart.start", port, false);
    if (e != NULL) return e;
    if (UART[port].started) {
        return drv_errf("uart.start : UART port %d is already started", port);
    }

    int baud = (cfg->baud <= 0) ? 115200 : cfg->baud;
    if (baud < 300 || baud > 5000000) {
        return drv_errf("uart.start : options.baud must be between 300 and 5000000");
    }

    bool has_tx = (cfg->tx >= 0);
    bool has_rx = (cfg->rx >= 0);
    if (port != 0 && !has_tx && !has_rx) {
        return drv_errf("uart.start : UART port %d requires options.tx and/or options.rx",
                        port);
    }
    if (has_tx && !valid_output_pin(cfg->tx)) {
        return drv_errf("uart.start : GPIO pin %d cannot be used as TX", cfg->tx);
    }
    if (has_rx && !valid_pin(cfg->rx)) {
        return drv_errf("uart.start : invalid GPIO pin %d for options.rx", cfg->rx);
    }
    if (has_tx && has_rx && cfg->tx == cfg->rx) {
        return drv_errf("uart.start : options.tx and options.rx must be different pins");
    }

    int db = (cfg->data_bits <= 0) ? 8 : cfg->data_bits;
    if (db < 5 || db > 8) {
        return drv_errf("uart.start : invalid options.data_bits %d (expected 5, 6, 7 or 8)", db);
    }

    const char* par = (cfg->parity != NULL) ? cfg->parity : "none";
    if (strcmp(par, "none") && strcmp(par, "even") && strcmp(par, "odd")) {
        return drv_errf("uart.start : invalid options.parity '%s' (expected none, even or odd)", par);
    }

    int sb = (cfg->stop_bits <= 0) ? 1 : cfg->stop_bits;
    if (sb != 1 && sb != 2) {
        return drv_errf("uart.start : invalid options.stop_bits %d (expected 1 or 2)", sb);
    }

    memset(&UART[port], 0, sizeof(UART[port]));
    UART[port].started = true;
    UART[port].lines   = cfg->lines;
    UART[port].has_tx  = (port == 0) || has_tx;
    UART[port].has_rx  = (port == 0) || has_rx;
    trace("uart.start %d baud=%d lines=%d", port, baud, cfg->lines ? 1 : 0);
    return NULL;
}

const char* drv_uart_stop (int port, const char* reason) {
    uart_init();
    const char* e = uart_bad_port("uart.stop", port, false);
    if (e != NULL) return e;
    if (!UART[port].started) {
        return NULL;
    }
    UART[port].started  = false;
    UART[port].line_len = 0;
    trace("uart.stop %d %s", port, reason);
    drv_uart_evt_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind    = DRV_UART_STOP;
    ev.time_us = NOW;
    ev.port    = port;
    ev.reason  = reason;
    uart_q_put(port, &ev, true);
    return NULL;
}

void drv_uart_stop_all (const char* reason) {
    if (!UART_INITED) {
        return;
    }
    for (int i = 0; i < DRV_UART_PORTS; i++) {
        if (UART[i].started) {
            (void) drv_uart_stop(i, reason);
        }
    }
}

const char* drv_uart_write (int port, const uint8_t* data, int len, int* written) {
    uart_init();
    *written = 0;
    const char* e = uart_bad_port("uart.write", port, true);
    if (e != NULL) return e;
    if (!UART[port].has_tx) {
        return drv_errf("uart.write : UART port %d has no TX pin configured", port);
    }
    if (len <= 0) {
        return NULL;
    }
    *written = len;
    UART[port].stats.tx_bytes += (uint32_t) len;
    char shown[80];
    int pos = 0;
    for (int i = 0; i < len && pos < (int) sizeof(shown) - 4; i++) {
        uint8_t c = data[i];
        if (c == '\n') { shown[pos++] = '\\'; shown[pos++] = 'n'; }
        else if (c == '\r') { shown[pos++] = '\\'; shown[pos++] = 'r'; }
        else { shown[pos++] = (char) c; }
    }
    shown[pos] = '\0';
    trace("uart.write %d %s", port, shown);

    drv_uart_evt_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind    = DRV_UART_SEND;
    ev.time_us = NOW;
    ev.port    = port;
    ev.len     = len;
    uart_q_put(port, &ev, false);
    return NULL;
}

const char* drv_uart_stats (int port, drv_uart_stats_t* stats) {
    uart_init();
    const char* e = uart_bad_port("uart.stats", port, false);
    if (e != NULL) return e;
    *stats = UART[port].stats;
    return NULL;
}

bool drv_uart_next (drv_uart_evt_t* evt) {
    if (Q_UART_N == 0) {
        return false;
    }
    *evt = Q_UART[Q_UART_HEAD];
    Q_UART_HEAD = (Q_UART_HEAD + 1) % UART_QUEUE_LEN;
    Q_UART_N--;
    return true;
}
