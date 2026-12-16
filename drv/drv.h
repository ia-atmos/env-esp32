// The drivers of the board, in plain C: no Lua and no Atmos.
//
// Two implementations share this interface:
//   - drv/esp32/: ESP-IDF (GPIO, LEDC, ADC, RMT), for the board;
//   - drv/host/:  a simulation for the host, with a virtual clock and
//                 input from a script (see drv/host/host.c).
//
// The environments in env/*.atm call these functions from native
// literals. A function that can fail returns NULL on success, or a
// message (a static buffer, valid until the next call).
//
// Interrupts and driver tasks never call into Atmos: they queue events,
// which the environments drain in their `step`, as `drv_*_next`.

#ifndef DRV_H
#define DRV_H

#include <stdbool.h>
#include <stdint.h>

///////////////////////////////////////////////////////////////////////////////
// EVENTS
///////////////////////////////////////////////////////////////////////////////

typedef enum {
    DRV_EVT_NONE = 0,
    DRV_EVT_GPIO,           // a watched pin changed
    DRV_EVT_PWM_FADE,       // a fade of a PWM channel completed
    DRV_EVT_IR,             // an IR frame was decoded
} drv_evt_kind_t;

typedef struct {
    drv_evt_kind_t kind;
    int64_t time_us;        // since boot
    union {
        struct {
            int pin;
            int value;      // 0 or 1
        } gpio;
        struct {
            int channel;
        } fade;
        struct {
            const char* protocol;   // "nec", "samsung", "sony", "lg"
            uint32_t address;
            uint32_t command;
            uint64_t raw;
            int bits;
            bool repeat;
        } ir;
    } u;
} drv_evt_t;

///////////////////////////////////////////////////////////////////////////////
// SOURCES (drv/src.c)
///////////////////////////////////////////////////////////////////////////////

// The drivers that queue events. A driver adds its source when it
// starts, with a function that peeks at the time of its oldest event;
// `drv_next_source` gives the source whose oldest event is the oldest of
// all, so that the environment emits the events in the order they
// happened, whatever driver queued them. A driver that the program never
// starts is never added (and its code not linked, if never called).

typedef enum {
    DRV_SRC_NONE = 0,
    DRV_SRC_GPIO,
    DRV_SRC_ADC,
    DRV_SRC_IR,
    DRV_SRC_ESPNOW,
    DRV_SRC_WIFI,
    DRV_SRC_BLE,
    DRV_SRC_PCNT,
    DRV_SRC_UART,
    DRV_SRC_MAX
} drv_src_t;

typedef bool (*drv_peek_t) (int64_t* time_us);

void      drv_source_add  (drv_src_t src, drv_peek_t peek);
drv_src_t drv_next_source (void);

///////////////////////////////////////////////////////////////////////////////
// CLOCK
///////////////////////////////////////////////////////////////////////////////

// Microseconds since boot.
int64_t drv_clock_now (void);

// Waits until `max_us` microseconds pass, or until a driver queues an
// event, whichever comes first; `max_us < 0` waits only for an event.
// Gives the microseconds that passed, or -1 when nothing can happen
// anymore (only the host, at the end of its script).
int64_t drv_clock_wait (int64_t max_us);

// Ends a `drv_clock_wait` in course: called by the drivers when they
// queue an event (also from an interrupt).
void drv_clock_wake (void);

// Resynchronizes the clock wait baseline to "now" (called after light sleep
// so time spent sleeping does not prematurely expire subsequent timers).
void drv_clock_sync (void);

///////////////////////////////////////////////////////////////////////////////
// GPIO
///////////////////////////////////////////////////////////////////////////////

// mode: "input", "input_pullup", "input_pulldown", "output", "open_drain"
const char* drv_gpio_setup   (int pin, const char* mode);
const char* drv_gpio_read    (int pin, int* level);
const char* drv_gpio_write   (int pin, int level);

// edge: "rising", "falling", "both" or "change"
const char* drv_gpio_watch   (int pin, const char* edge);
const char* drv_gpio_unwatch (int pin);

// atten: "0db", "2.5db", "6db", "11db", "12db", or NULL (12db)
const char* drv_gpio_read_adc (int pin, const char* atten, int* raw);

// Periodic background ADC scanner (direct pins and/or external analog muxes).
#define DRV_ADC_MAX_SAMPLES  16     // max total samples per scan
#define DRV_ADC_MAX_MUX_PINS 4      // max select pins per mux (up to 16 ch)

typedef struct {
    int         pin;                                // ADC GPIO pin
    const char* atten;                              // NULL (12db) or "0db".."12db"
    int         mux_n;                              // 0 = direct pin; 1..4 = mux select pins
    int         mux_pins[DRV_ADC_MAX_MUX_PINS];     // LSB first: S0, S1, ...
    int         ch_n;                               // mux channel count (1..DRV_ADC_MAX_SAMPLES)
    uint8_t     channels[DRV_ADC_MAX_SAMPLES];      // mux channel numbers to scan
} drv_adc_entry_t;

typedef struct {
    int64_t  time_us;
    int      count;                                 // number of samples in this scan
    int8_t   pins[DRV_ADC_MAX_SAMPLES];             // ADC GPIO pin for sample i
    int8_t   mux_ch[DRV_ADC_MAX_SAMPLES];           // -1 if direct pin, else mux channel
    uint16_t values[DRV_ADC_MAX_SAMPLES];           // raw 12-bit reading (0..4095)
} drv_adc_evt_t;

// Adds or updates one or more ADC watch entries. period_us <= 0 keeps the
// current period (or defaults to 10000 us if the scanner is not running).
const char* drv_gpio_watch_adc   (const drv_adc_entry_t* entries, int count, int64_t period_us);
// Stops watching `pin`, or stops all watched ADC pins when pin < 0.
const char* drv_gpio_unwatch_adc (int pin);
// Next completed ADC scan (overwrite-oldest buffer, separate from pin/fade queue).
bool        drv_gpio_adc_next    (drv_adc_evt_t* evt);

// PWM (LEDC): a channel is set up, then pins attach to it.
const char* drv_pwm_setup  (int channel, int freq, int resolution);
const char* drv_pwm_attach (int pin, int channel);
const char* drv_pwm_detach (int pin);
const char* drv_pwm_stop   (int channel);
const char* drv_pwm_write  (int channel, int duty);
const char* drv_pwm_fade   (int channel, int duty, int duration_ms);

// Pin changes and completed fades, in order.
bool drv_gpio_next (drv_evt_t* evt);

///////////////////////////////////////////////////////////////////////////////
// PCNT (hardware pulse counter / quadrature decoder)
///////////////////////////////////////////////////////////////////////////////

#define DRV_PCNT_UNITS       8      // hardware units on ESP32 (0..7)
#define DRV_PCNT_GLITCH_MAX  12787  // max hardware glitch filter in ns (80 MHz APB)

typedef struct {
    int64_t time_us;
    int     unit;
    int32_t count;
} drv_pcnt_evt_t;

typedef struct {
    int         pin_a;
    int         pin_b;          // < 0 for single-pin pulse counter
    const char* mode;           // NULL for default ("x2" w/ pin_b, "rising" without)
    const char* pull;           // NULL or "none", "up", "down"
    bool        invert;         // negate count direction
    int64_t     glitch_ns;      // < 0 for default (1000 ns), 0 disables
} drv_pcnt_cfg_t;

const char* drv_pcnt_setup    (int unit, const drv_pcnt_cfg_t* cfg);
const char* drv_pcnt_stop     (int unit);
void        drv_pcnt_stop_all (void);
const char* drv_pcnt_read     (int unit, int32_t* count);
const char* drv_pcnt_clear    (int unit);
const char* drv_pcnt_watch    (int unit, int32_t target);
const char* drv_pcnt_unwatch  (int unit);
bool        drv_pcnt_next     (drv_pcnt_evt_t* evt);

///////////////////////////////////////////////////////////////////////////////
// UART (ports 0..2, interrupt-driven RX + non-blocking buffered TX)
///////////////////////////////////////////////////////////////////////////////

#define DRV_UART_PORTS      3       // UART_NUM_0..UART_NUM_2 on ESP32
#define DRV_UART_MAX_DATA   256     // max payload per :uart.recv event

typedef enum {
    DRV_UART_NONE = 0,
    DRV_UART_RECV,                  // chunk or line arrived
    DRV_UART_SEND,                  // pending TX bytes finished shifting out
    DRV_UART_STOP,                  // port stopped ("stopped" or "quit")
} drv_uart_kind_t;

typedef struct {
    drv_uart_kind_t kind;
    int64_t         time_us;
    int             port;
    int             len;            // RECV: bytes in data; SEND: bytes transmitted
    const char*     reason;         // STOP: "stopped" or "quit" (static)
    uint8_t         data[DRV_UART_MAX_DATA];
} drv_uart_evt_t;

typedef struct {
    int         baud;               // <= 0 for default 115200
    int         tx;                 // < 0 for unchanged (port 0) / unused
    int         rx;                 // < 0 for unchanged (port 0) / unused
    bool        lines;              // true: assemble \r/\n-terminated lines
    int         data_bits;          // 5, 6, 7, 8 (<= 0 for default 8)
    const char* parity;             // NULL or "none", "even", "odd"
    int         stop_bits;          // 1 or 2 (<= 0 for default 1)
} drv_uart_cfg_t;

typedef struct {
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t dropped;
    uint32_t overflows;
} drv_uart_stats_t;

const char* drv_uart_start    (int port, const drv_uart_cfg_t* cfg);
const char* drv_uart_stop     (int port, const char* reason);
void        drv_uart_stop_all (const char* reason);
const char* drv_uart_write    (int port, const uint8_t* data, int len, int* written);
const char* drv_uart_stats    (int port, drv_uart_stats_t* stats);
bool        drv_uart_next     (drv_uart_evt_t* evt);

///////////////////////////////////////////////////////////////////////////////
// IR RECEIVER
///////////////////////////////////////////////////////////////////////////////

typedef struct {
    uint32_t captured;
    uint32_t decoded;
    uint32_t invalid;
    uint32_t dropped;
} drv_ir_stats_t;

// glitch_ns, idle_ns: negative for the defaults (1250 ns, 15 ms)
const char* drv_ir_start (int pin, int64_t glitch_ns, int64_t idle_ns);
const char* drv_ir_stop  (void);
void        drv_ir_stats (drv_ir_stats_t* stats);
bool        drv_ir_next  (drv_evt_t* evt);

///////////////////////////////////////////////////////////////////////////////
// ESP-NOW
///////////////////////////////////////////////////////////////////////////////

#define DRV_ESPNOW_MAX_DATA 250     // ESP_NOW_MAX_DATA_LEN

typedef enum {
    DRV_ESPNOW_NONE = 0,
    DRV_ESPNOW_RECV,                // a message arrived
    DRV_ESPNOW_SEND,                // the result of a send
    DRV_ESPNOW_STOP,                // ESP-NOW stopped (drv_espnow_stop)
} drv_espnow_kind_t;

// Apart from drv_evt_t, which would grow by the payload.
typedef struct {
    drv_espnow_kind_t kind;
    int64_t time_us;
    char mac[18];                   // "24:0a:c4:05:06:07"
    bool ok;                        // SEND: delivered (unicast) or sent
    const char* reason;             // STOP: "stopped", "sleep" or "quit" (static)
    int len;                        // RECV
    uint8_t data[DRV_ESPNOW_MAX_DATA];
} drv_espnow_evt_t;

// Wi-Fi in station mode, channel 1, with the broadcast peer. Starts the
// radio if it is off (also after drv_espnow_stop or drv_wifi_stop).
const char* drv_espnow_init        (void);
// Ends ESP-NOW and forgets its peers; turns the radio off if Wi-Fi does
// not use it. Queues a STOP with `reason` (a static string) if ESP-NOW
// was running; does nothing otherwise.
const char* drv_espnow_stop        (const char* reason);
const char* drv_espnow_add_peer    (const char* mac);
const char* drv_espnow_send        (const char* mac, const uint8_t* data, int len);
const char* drv_espnow_get_mac     (char mac[18]);
const char* drv_espnow_get_channel (int* channel);
const char* drv_espnow_set_channel (int channel);
bool        drv_espnow_next        (drv_espnow_evt_t* evt);

///////////////////////////////////////////////////////////////////////////////
// WI-FI (STA, SoftAP, and AP scan)
///////////////////////////////////////////////////////////////////////////////

#define DRV_WIFI_SCAN_MAX 32

typedef enum {
    DRV_WIFI_NONE = 0,
    DRV_WIFI_CONNECTED,         // STA associated with AP
    DRV_WIFI_DISCONNECTED,      // STA lost association or connect failed
    DRV_WIFI_GOT_IP,            // STA obtained IPv4 address
    DRV_WIFI_LOST_IP,           // STA lost IPv4 address
    DRV_WIFI_SCAN_DONE,         // async AP scan completed
    DRV_WIFI_AP_CONNECTED,      // client joined SoftAP
    DRV_WIFI_AP_DISCONNECTED,   // client left SoftAP
    DRV_WIFI_AP_STA_IP,         // DHCP server assigned IP to a SoftAP client
} drv_wifi_kind_t;

typedef struct {
    char ssid[33];
    char bssid[18];             // "aa:bb:cc:dd:ee:ff"
    int  rssi;
    int  channel;
    const char* auth;           // "open", "wep", "wpa", "wpa2", ...
} drv_wifi_ap_t;

// Apart from drv_evt_t, which would grow by the strings.
typedef struct {
    drv_wifi_kind_t kind;
    int64_t time_us;
    char ssid[33];              // CONNECTED, DISCONNECTED
    char bssid[18];             // CONNECTED, DISCONNECTED, AP_* (client mac)
    char ip[16];                // GOT_IP, AP_STA_IP
    char netmask[16];           // GOT_IP
    char gateway[16];           // GOT_IP
    int  channel;               // CONNECTED
    int  reason;                // DISCONNECTED, AP_DISCONNECTED
    int  aid;                   // AP_CONNECTED, AP_DISCONNECTED
    bool changed;               // GOT_IP
    int  scan_count;            // SCAN_DONE (0 unless "success")
    const char* scan_status;    // SCAN_DONE: "success", "stopped" or "fail"
} drv_wifi_evt_t;

typedef struct {
    const char* bssid;          // optional "aa:bb:cc:dd:ee:ff", or NULL
    int         channel;        // 0 = any, 1..14
    const char* hostname;       // optional DHCP hostname, or NULL
    const char* power_save;     // NULL, "none", "min", "max"
} drv_wifi_connect_opts_t;

typedef struct {
    const char* ssid;           // optional SSID filter, or NULL
    int         channel;        // 0 = all, 1..14
    bool        show_hidden;
    int         max_aps;        // <= 0 for default (20), capped at DRV_WIFI_SCAN_MAX
} drv_wifi_scan_opts_t;

typedef struct {
    int  channel;               // 0 = default (1), 1..13
    int  max_conn;              // 0 = default (4), 1..10
    bool hidden;
} drv_wifi_ap_opts_t;

typedef struct {
    const char* state;          // "stopped", "disconnected", "connecting", "connected", "got_ip"
    bool ap_active;
    char mac[18];
    char ap_mac[18];
    char ssid[33];
    char bssid[18];
    char ip[16];
    char netmask[16];
    char gateway[16];
    char ap_ssid[33];
    char ap_ip[16];
    int  channel;
    int  rssi;
    bool has_rssi;
} drv_wifi_info_t;

const char* drv_wifi_connect     (const char* ssid, const char* password,
                                  const drv_wifi_connect_opts_t* opts);
const char* drv_wifi_disconnect  (void);
// Ends STA, SoftAP and scan. The radio turns off only if ESP-NOW does
// not use it. Queues a SCAN_DONE ("stopped") for a scan in progress, an
// AP_DISCONNECTED for each SoftAP client, and a DISCONNECTED if STA was
// connecting or connected (reason 8, ASSOC_LEAVE).
const char* drv_wifi_stop        (void);
const char* drv_wifi_scan        (const drv_wifi_scan_opts_t* opts);
int         drv_wifi_scan_result (int index, drv_wifi_ap_t* ap);
const char* drv_wifi_start_ap    (const char* ssid, const char* password,
                                  const drv_wifi_ap_opts_t* opts);
const char* drv_wifi_stop_ap     (void);
const char* drv_wifi_status      (const char** state);
const char* drv_wifi_info        (drv_wifi_info_t* info);
const char* drv_wifi_get_mac     (char mac[18]);
const char* drv_wifi_get_channel (int* channel);
bool        drv_wifi_next        (drv_wifi_evt_t* evt);

///////////////////////////////////////////////////////////////////////////////
// PREFERENCES (NVS): one namespace open at a time
///////////////////////////////////////////////////////////////////////////////

// The namespace and the keys have 1 to 15 characters.
const char* drv_prefs_open   (const char* ns, bool readonly, const char* partition);
const char* drv_prefs_close  (void);
const char* drv_prefs_commit (void);

// A put commits at once if `commit`. A get sets `*found` to false if
// the key is absent.
const char* drv_prefs_put_int  (const char* key, int32_t v, bool commit);
const char* drv_prefs_get_int  (const char* key, bool* found, int32_t* v);
const char* drv_prefs_put_bool (const char* key, bool v, bool commit);
const char* drv_prefs_get_bool (const char* key, bool* found, bool* v);
const char* drv_prefs_put_str  (const char* key, const char* v, bool commit);
// `*v` is valid until the next call
const char* drv_prefs_get_str  (const char* key, bool* found, const char** v);
const char* drv_prefs_is_key   (const char* key, bool* yes);
const char* drv_prefs_remove   (const char* key, bool commit);
const char* drv_prefs_clear    (bool commit);

///////////////////////////////////////////////////////////////////////////////
// SLEEP (deep sleep, light sleep, wakeup/reset info, and RTC retention memory)
///////////////////////////////////////////////////////////////////////////////

#define DRV_SLEEP_MAX_PINS    16
#define DRV_SLEEP_MAX_CAUSES  12
#define DRV_RTC_STR_MAX       64

typedef struct {
    int  pin;
    int  level;                 // 0 (LOW) or 1 (HIGH)
} drv_sleep_gpio_t;

typedef struct {
    int64_t duration_us;        // <= 0 if timer wakeup is disabled
    bool    has_ext0;
    int     ext0_pin;
    int     ext0_level;         // 0 or 1
    const char* ext0_pull;      // NULL/"none", "up", "down"

    int     ext1_pins[DRV_SLEEP_MAX_PINS];
    int     ext1_n;
    const char* ext1_mode;      // "any_high" (default) or "all_low"

    drv_sleep_gpio_t gpio[DRV_SLEEP_MAX_PINS]; // light sleep digital GPIO wakeup
    int     gpio_n;

    int     isolate[DRV_SLEEP_MAX_PINS];       // RTC GPIOs to isolate (deep sleep)
    int     isolate_n;

    bool    force;              // allow deep sleep with no wakeup source
} drv_sleep_cfg_t;

typedef struct {
    const char* cause;                          // primary cause string
    const char* causes[DRV_SLEEP_MAX_CAUSES];   // all active causes
    int         causes_n;
    int         pins[DRV_SLEEP_MAX_PINS];       // ext1 wakeup pins
    int         pins_n;
    int64_t     slept_us;                       // actual elapsed time (light sleep)
} drv_sleep_wake_t;

const char* drv_sleep_validate    (bool is_deep, const drv_sleep_cfg_t* cfg);
const char* drv_sleep_deep        (const drv_sleep_cfg_t* cfg);
const char* drv_sleep_light       (const drv_sleep_cfg_t* cfg, drv_sleep_wake_t* wake);
void        drv_sleep_info        (drv_sleep_wake_t* wake);
const char* drv_sleep_reset_reason (void);

// RTC slow-memory key-value store (survives deep sleep; keys 1..15 chars).
const char* drv_rtc_put_int  (const char* key, int64_t v);
const char* drv_rtc_get_int  (const char* key, bool* found, int64_t* v);
const char* drv_rtc_put_bool (const char* key, bool v);
const char* drv_rtc_get_bool (const char* key, bool* found, bool* v);
const char* drv_rtc_put_str  (const char* key, const char* v);
// `*v` is valid until the next call
const char* drv_rtc_get_str  (const char* key, bool* found, const char** v);
const char* drv_rtc_is_key   (const char* key, bool* yes);
const char* drv_rtc_remove   (const char* key);
void        drv_rtc_clear    (void);

///////////////////////////////////////////////////////////////////////////////
// BLE (NimBLE): a GATT server, advertising, and scanning
///////////////////////////////////////////////////////////////////////////////

#define DRV_BLE_SVC_MAX    4        // services of the server
#define DRV_BLE_CHR_MAX    16       // characteristics, of all its services
#define DRV_BLE_VAL_MAX    244      // bytes of a value, and of manufacturer data
#define DRV_BLE_UUID_MAX   37       // "6e400001-b5a3-f393-e0a9-e50e24dcca9e" + NUL
#define DRV_BLE_NAME_MAX   29       // the name of the device
#define DRV_BLE_ADV_UUIDS  4        // UUIDs advertised, and reported per advertisement
#define DRV_BLE_CONN_MAX   3        // connections at once, of both roles
#define DRV_BLE_PEER_SVC_MAX  8     // services discovered on a peer (central)
#define DRV_BLE_PEER_CHR_MAX  24    // characteristics discovered on a peer
#define DRV_BLE_OPS_MAX    4        // requests queued on a connection (central)

// the properties of a characteristic
#define DRV_BLE_F_READ      1
#define DRV_BLE_F_WRITE     2
#define DRV_BLE_F_NOTIFY    4
#define DRV_BLE_F_INDICATE  8

typedef enum {
    DRV_BLE_NONE = 0,
    DRV_BLE_CONNECTED,              // a central connected
    DRV_BLE_DISCONNECTED,           // a connection ended
    DRV_BLE_WRITE,                  // a client wrote a characteristic
    DRV_BLE_SUBSCRIBE,              // a client turned notifications on or off
    DRV_BLE_MTU,                    // the MTU of a connection was negotiated
    DRV_BLE_ADV,                    // an advertisement was heard (a scan)
    DRV_BLE_SCAN_DONE,              // a scan ended
    // the board as a central (a GATT client)
    DRV_BLE_CLIENT_READ,            // the result of drv_ble_read
    DRV_BLE_CLIENT_WRITE,           // the result of drv_ble_write
    DRV_BLE_CLIENT_SUBSCRIBE,       // the result of drv_ble_subscribe
    DRV_BLE_CLIENT_NOTIFY,          // a notification (or indication) of a peer
} drv_ble_kind_t;

// Apart from drv_evt_t, which would grow by the data.
typedef struct {
    drv_ble_kind_t kind;
    int64_t time_us;
    int  conn;                      // all but ADV, SCAN_DONE (DISCONNECTED: -1 if a
                                    // connection of drv_ble_connect never came to be)
    char addr[18];                  // CONNECTED, DISCONNECTED, ADV: "aa:bb:cc:dd:ee:ff"
    bool central;                   // CONNECTED, DISCONNECTED: the role of the board
    int  reason;                    // DISCONNECTED: the HCI code (0x16: by this board,
                                    // 0x3e: drv_ble_connect failed)
    char uuid[DRV_BLE_UUID_MAX];    // CLIENT_*: of the characteristic of the peer
    int  chr;                       // WRITE, SUBSCRIBE: see drv_ble_chr_uuid
    bool notify, indicate;          // SUBSCRIBE; CLIENT_SUBSCRIBE: on; CLIENT_NOTIFY: indicate
    int  mtu;                       // MTU
    int  rssi;                      // ADV
    bool connectable;               // ADV
    char name[DRV_BLE_NAME_MAX+1];  // ADV ("" if none)
    char uuids[DRV_BLE_ADV_UUIDS][DRV_BLE_UUID_MAX];    // ADV
    int  nuuids;                    // ADV
    const char* status;             // SCAN_DONE: "done", "stopped" or "fail";
                                    // CLIENT_READ, _WRITE, _SUBSCRIBE: "success" or "fail"
    int  len;                       // WRITE, CLIENT_READ, CLIENT_NOTIFY: the value;
                                    // ADV: the manufacturer data
    uint8_t data[DRV_BLE_VAL_MAX];
} drv_ble_evt_t;

typedef struct {
    const char* name;               // NULL: the name of the device
    const char* uuids[DRV_BLE_ADV_UUIDS];
    int         nuuids;
    const uint8_t* data;            // manufacturer data, or NULL
    int         len;
    int64_t     interval_us;        // 0: the default of the stack
    bool        connectable;
} drv_ble_adv_opts_t;

typedef struct {
    int64_t duration_us;            // 0: until drv_ble_stop_scan
    bool    active;                 // asks for the scan responses
    bool    duplicates;             // reports each advertisement, not each device once
} drv_ble_scan_opts_t;

typedef struct {
    uint32_t dropped;               // events lost because the queue was full
} drv_ble_stats_t;

// Before drv_ble_start: declares a service, then the characteristics of
// the last service declared (`v`: the initial value). UUIDs are 16-bit
// ("180f"), 32-bit, or 128-bit ("6e400001-b5a3-f393-e0a9-e50e24dcca9e").
const char* drv_ble_service (const char* uuid);
const char* drv_ble_char    (const char* uuid, int flags, const uint8_t* v, int len);
// Forgets what was declared (after an error of a declaration).
void        drv_ble_clear   (void);

// Starts BLE with the server declared, and waits until it is ready.
const char* drv_ble_start   (const char* name);
// Ends BLE: queues a DISCONNECTED (reason 0x16) for each connection and a
// SCAN_DONE ("stopped") for a scan in progress, and forgets the server
// (declare it again before the next drv_ble_start). Does nothing if BLE
// was not started.
const char* drv_ble_stop    (void);

// Advertises until a central connects, or drv_ble_stop_advertise (again:
// with the new options). The name goes in the advertisement if it fits,
// else in the scan response.
const char* drv_ble_advertise      (const drv_ble_adv_opts_t* opts);
const char* drv_ble_stop_advertise (void);

// The value of a characteristic: a set also notifies (or indicates) the
// clients that subscribed (with the first MTU-3 bytes), setting `*ok` to
// false if the BLE TX buffer was full so the caller can retry. `*v` of a
// get is valid until the next call.
const char* drv_ble_set (const char* uuid, const uint8_t* v, int len, bool* ok);
const char* drv_ble_get (const char* uuid, const uint8_t** v, int* len);

const char* drv_ble_disconnect (int conn);
const char* drv_ble_get_mac    (char mac[18]);

// Scans until `duration_us` passes (SCAN_DONE "done") or drv_ble_stop_scan
// (SCAN_DONE "stopped"). One scan at a time.
const char* drv_ble_scan      (const drv_ble_scan_opts_t* opts);
const char* drv_ble_stop_scan (void);

// The board as a central. drv_ble_connect connects to the peripheral at
// `addr` and discovers its services before it queues CONNECTED (central);
// if it fails, it queues DISCONNECTED (conn -1, reason 0x3e). It stops a
// scan in progress (SCAN_DONE "stopped"). One attempt at a time.
typedef struct {
    int64_t timeout_us;             // 0: 5 s
    bool    random;                 // a random address (else as heard in a scan,
                                    // or public)
} drv_ble_connect_opts_t;
const char* drv_ble_connect (const char* addr, const drv_ble_connect_opts_t* opts);

// Requests to a peer, by the UUID of its characteristic, queued on the
// connection and run in order; each queues its CLIENT_* result. A write
// with no response queues CLIENT_WRITE ("success") once it is sent.
const char* drv_ble_read      (int conn, const char* uuid);
const char* drv_ble_write     (int conn, const char* uuid, const uint8_t* v, int len,
                               bool response);
const char* drv_ble_subscribe (int conn, const char* uuid, bool on);

// What drv_ble_connect discovered on the peer of a connection.
typedef struct {
    char uuid[DRV_BLE_UUID_MAX];
    int  flags;                     // DRV_BLE_F_*
    int  svc;                       // the index of its service
} drv_ble_peer_chr_t;
typedef struct {
    int  nsvcs;
    char svcs[DRV_BLE_PEER_SVC_MAX][DRV_BLE_UUID_MAX];
    int  nchrs;
    drv_ble_peer_chr_t chrs[DRV_BLE_PEER_CHR_MAX];
} drv_ble_peer_t;
const char* drv_ble_services (int conn, drv_ble_peer_t* out);

// The UUID of the characteristic `chr`, as it was declared.
const char* drv_ble_chr_uuid (int chr);
void        drv_ble_stats    (drv_ble_stats_t* stats);
bool        drv_ble_next     (drv_ble_evt_t* evt);

///////////////////////////////////////////////////////////////////////////////
// MEMORY
///////////////////////////////////////////////////////////////////////////////

typedef struct {
    int64_t heap_total;
    int64_t heap_free;
    int64_t heap_min_free;
    int64_t heap_largest_free;
    int64_t internal_total;
    int64_t internal_free;
    int64_t internal_min_free;
    int64_t internal_largest_free;
    int64_t stack_free;         // the least free ever (high-water mark)
    // RAM: the stack of the task of the program (in the heap, at boot),
    // and the static data (.data + .bss)
    int64_t stack_total;
    int64_t stack_used;         // now (the stack pointer at this call)
    int64_t stack_peak;         // the most used ever (total - stack_free)
    int64_t static_ram;
    // flash: the image of the application, its partition, the chip
    int64_t flash_app;
    int64_t flash_partition;
    int64_t flash_chip;
} drv_meminfo_t;

void drv_meminfo (drv_meminfo_t* m);

///////////////////////////////////////////////////////////////////////////////
// ERRORS (drv/err.c)
///////////////////////////////////////////////////////////////////////////////

// A message in a static buffer, as `printf`.
const char* drv_errf (const char* fmt, ...);

#endif
