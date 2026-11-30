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
    DRV_SRC_IR,
    DRV_SRC_ESPNOW,
    DRV_SRC_WIFI,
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
