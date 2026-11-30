// BLE on the ESP32: drv/drv.h over NimBLE (ESP-IDF v6), BLE only.
//
// The host of NimBLE runs in a task of its own: its callbacks (the GAP
// events, and the access to the characteristics) run there, never in the
// main task of the program. They queue events, as the other drivers, only
// while `s_running`, under `s_lock`: drv_ble_stop clears it before it
// queues what the stop ends, so nothing comes after (as drv/esp32/espnow.c).
//
// The values of the characteristics live here, under `s_lock`: a read of
// a client is answered at once, in the task of the host, from the value
// that the program set (drv_ble_set), and a write updates it.
//
// BLE has its own controller, apart from the Wi-Fi radio of radio.c; with
// both, ESP-IDF time-shares the antenna (coexistence).

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "esp_bt.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "drv.h"

#define QUEUE_LEN   16
#define HCI_LOCAL   0x16            // connection terminated by the local host

// A program that includes env/ble.atm links this file: drv/esp32/main.c
// then keeps the memory of the controller, which it releases otherwise.
bool drv_ble_linked (void) {
    return true;
}

///////////////////////////////////////////////////////////////////////////////
// STATE
///////////////////////////////////////////////////////////////////////////////

typedef struct {
    ble_uuid_any_t uuid;
    char     str[DRV_BLE_UUID_MAX];     // as declared
    int      flags;
    uint16_t handle;                    // of the value, set by NimBLE
    uint8_t  val[DRV_BLE_VAL_MAX];      // under s_lock
    int      len;
} chr_t;

typedef struct {
    ble_uuid_any_t uuid;
    int first, n;                       // its characteristics in s_chr
} svc_t;

static chr_t s_chr[DRV_BLE_CHR_MAX];
static int   s_nchr = 0;
static svc_t s_svc[DRV_BLE_SVC_MAX];
static int   s_nsvc = 0;
static struct ble_gatt_svc_def s_defs[DRV_BLE_SVC_MAX + 1];
static struct ble_gatt_chr_def s_cdefs[DRV_BLE_CHR_MAX + DRV_BLE_SVC_MAX];

typedef struct {
    bool     used;
    uint16_t handle;
    char     addr[18];
} conn_t;

static conn_t s_conns[DRV_BLE_CONN_MAX];       // under s_lock

static QueueHandle_t     s_queue = NULL;
static SemaphoreHandle_t s_lock  = NULL;
static SemaphoreHandle_t s_sync  = NULL;        // the host is ready
static bool     s_started  = false;             // the main task only
static bool     s_released = false;             // the memory of Classic BT
static bool     s_running  = false;             // under s_lock
static bool     s_scanning = false;             // under s_lock
static uint8_t  s_own = BLE_OWN_ADDR_PUBLIC;
static uint32_t s_dropped = 0;                  // under s_lock

static void lock (void)   { (void) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock (void) { (void) xSemaphoreGive(s_lock); }

static const char* fail (const char* fn, const char* what, int rc) {
    return drv_errf("%s : %s (%d)", fn, what, rc);
}

// From the task of the host.
static void queue_if_running (const drv_ble_evt_t* e) {
    lock();
    bool queued = false;
    if (s_running) {
        queued = xQueueSend(s_queue, e, 0) == pdTRUE;
        if (!queued) {
            s_dropped++;
        }
    }
    unlock();
    if (queued) {
        drv_clock_wake();
    }
}

// From the main task, in drv_ble_stop: the oldest gives place.
static void queue_force (const drv_ble_evt_t* e) {
    if (xQueueSend(s_queue, e, 0) != pdTRUE) {
        static drv_ble_evt_t old;
        (void) xQueueReceive(s_queue, &old, 0);
        (void) xQueueSend(s_queue, e, 0);
    }
}

///////////////////////////////////////////////////////////////////////////////
// UUIDS AND ADDRESSES
///////////////////////////////////////////////////////////////////////////////

static int hex (char c) {
    if (c>='0' && c<='9') return c - '0';
    if (c>='a' && c<='f') return c - 'a' + 10;
    if (c>='A' && c<='F') return c - 'A' + 10;
    return -1;
}

// "180f", "0000180f", or "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
static bool parse_uuid (const char* s, ble_uuid_any_t* u) {
    size_t n = strlen(s);
    if (n==4 || n==8) {
        uint32_t v = 0;
        for (size_t i=0; i<n; i++) {
            int h = hex(s[i]);
            if (h < 0) return false;
            v = (v << 4) | h;
        }
        if (n == 4) {
            u->u16.u.type = BLE_UUID_TYPE_16;
            u->u16.value  = (uint16_t) v;
        } else {
            u->u32.u.type = BLE_UUID_TYPE_32;
            u->u32.value  = v;
        }
        return true;
    }
    if (n != 36) {
        return false;
    }
    uint8_t b[16];
    int k = 0;
    for (size_t i=0; i<n; i++) {
        if (i==8 || i==13 || i==18 || i==23) {
            if (s[i] != '-') return false;
            continue;
        }
        int h1 = hex(s[i]), h2 = hex(s[i+1]);
        if (h1<0 || h2<0) return false;
        b[k++] = (uint8_t) ((h1 << 4) | h2);
        i++;
    }
    u->u128.u.type = BLE_UUID_TYPE_128;
    for (int i=0; i<16; i++) {
        u->u128.value[i] = b[15-i];     // little endian
    }
    return true;
}

static void fmt_uuid (const ble_uuid_t* u, char out[DRV_BLE_UUID_MAX]) {
    switch (u->type) {
        case BLE_UUID_TYPE_16:
            snprintf(out, DRV_BLE_UUID_MAX, "%04x", BLE_UUID16(u)->value);
            break;
        case BLE_UUID_TYPE_32:
            snprintf(out, DRV_BLE_UUID_MAX, "%08lx", (unsigned long) BLE_UUID32(u)->value);
            break;
        default: {
            const uint8_t* v = BLE_UUID128(u)->value;
            snprintf(out, DRV_BLE_UUID_MAX,
                "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                v[15],v[14],v[13],v[12], v[11],v[10], v[9],v[8], v[7],v[6],
                v[5],v[4],v[3],v[2],v[1],v[0]);
        }
    }
}

// NimBLE keeps addresses little endian
static void fmt_addr (const uint8_t a[6], char out[18]) {
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             a[5], a[4], a[3], a[2], a[1], a[0]);
}

static chr_t* find_chr (const char* uuid) {
    for (int i=0; i<s_nchr; i++) {
        if (!strcasecmp(s_chr[i].str, uuid)) {
            return &s_chr[i];
        }
    }
    return NULL;
}

///////////////////////////////////////////////////////////////////////////////
// CALLBACKS (the task of the host)
///////////////////////////////////////////////////////////////////////////////

static int access_cb (uint16_t conn, uint16_t attr,
                      struct ble_gatt_access_ctxt* ctxt, void* arg) {
    int i = (int) (intptr_t) arg;
    chr_t* c = &s_chr[i];
    switch (ctxt->op) {
        case BLE_GATT_ACCESS_OP_READ_CHR: {
            lock();
            int rc = os_mbuf_append(ctxt->om, c->val, c->len);
            unlock();
            return (rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        case BLE_GATT_ACCESS_OP_WRITE_CHR: {
            static drv_ble_evt_t e;     // only the task of the host writes here
            if (OS_MBUF_PKTLEN(ctxt->om) > DRV_BLE_VAL_MAX) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            memset(&e, 0, sizeof(e));
            e.kind = DRV_BLE_WRITE;
            e.time_us = esp_timer_get_time();
            e.conn = conn;
            e.chr = i;
            uint16_t n = 0;
            if (ble_hs_mbuf_to_flat(ctxt->om, e.data, sizeof(e.data), &n) != 0) {
                return BLE_ATT_ERR_UNLIKELY;
            }
            e.len = n;
            lock();
            memcpy(c->val, e.data, n);
            c->len = n;
            unlock();
            queue_if_running(&e);
            return 0;
        }
        default:
            return BLE_ATT_ERR_UNLIKELY;
    }
}

static void on_adv (const struct ble_gap_disc_desc* d) {
    static drv_ble_evt_t e;             // only the task of the host writes here
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) != 0) {
        return;
    }
    memset(&e, 0, sizeof(e));
    e.kind = DRV_BLE_ADV;
    e.time_us = esp_timer_get_time();
    fmt_addr(d->addr.val, e.addr);
    e.rssi = d->rssi;
    e.connectable = (d->event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
                     d->event_type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND);
    if (f.name != NULL) {
        int n = (f.name_len < DRV_BLE_NAME_MAX) ? f.name_len : DRV_BLE_NAME_MAX;
        memcpy(e.name, f.name, n);
        e.name[n] = '\0';
    }
    for (int i=0; i<f.num_uuids16 && e.nuuids<DRV_BLE_ADV_UUIDS; i++) {
        fmt_uuid(&f.uuids16[i].u, e.uuids[e.nuuids++]);
    }
    for (int i=0; i<f.num_uuids32 && e.nuuids<DRV_BLE_ADV_UUIDS; i++) {
        fmt_uuid(&f.uuids32[i].u, e.uuids[e.nuuids++]);
    }
    for (int i=0; i<f.num_uuids128 && e.nuuids<DRV_BLE_ADV_UUIDS; i++) {
        fmt_uuid(&f.uuids128[i].u, e.uuids[e.nuuids++]);
    }
    if (f.mfg_data != NULL) {
        e.len = (f.mfg_data_len < DRV_BLE_VAL_MAX) ? f.mfg_data_len : DRV_BLE_VAL_MAX;
        memcpy(e.data, f.mfg_data, e.len);
    }
    queue_if_running(&e);
}

static int gap_cb (struct ble_gap_event* ev, void* arg) {
    drv_ble_evt_t* e;
    static drv_ble_evt_t s_e;           // only the task of the host writes here
    e = &s_e;
    memset(e, 0, sizeof(*e));
    e->time_us = esp_timer_get_time();
    switch (ev->type) {
        case BLE_GAP_EVENT_CONNECT: {
            struct ble_gap_conn_desc desc;
            if (ev->connect.status!=0 || ble_gap_conn_find(ev->connect.conn_handle, &desc)!=0) {
                return 0;               // a failed attempt: the advertising ended
            }
            e->kind = DRV_BLE_CONNECTED;
            e->conn = ev->connect.conn_handle;
            fmt_addr(desc.peer_id_addr.val, e->addr);
            lock();
            for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
                if (!s_conns[i].used) {
                    s_conns[i].used = true;
                    s_conns[i].handle = e->conn;
                    strcpy(s_conns[i].addr, e->addr);
                    break;
                }
            }
            unlock();
            queue_if_running(e);
            return 0;
        }
        case BLE_GAP_EVENT_DISCONNECT: {
            e->kind = DRV_BLE_DISCONNECTED;
            e->conn = ev->disconnect.conn.conn_handle;
            fmt_addr(ev->disconnect.conn.peer_id_addr.val, e->addr);
            int r = ev->disconnect.reason;
            e->reason = (r >= BLE_HS_ERR_HCI_BASE) ? r - BLE_HS_ERR_HCI_BASE : r;
            bool known = false;
            lock();
            for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
                if (s_conns[i].used && s_conns[i].handle==e->conn) {
                    s_conns[i].used = false;
                    known = true;
                }
            }
            unlock();
            if (known) {                // else drv_ble_stop already told it
                queue_if_running(e);
            }
            return 0;
        }
        case BLE_GAP_EVENT_SUBSCRIBE:
            for (int i=0; i<s_nchr; i++) {
                if (s_chr[i].handle == ev->subscribe.attr_handle) {
                    e->kind = DRV_BLE_SUBSCRIBE;
                    e->conn = ev->subscribe.conn_handle;
                    e->chr = i;
                    e->notify = ev->subscribe.cur_notify;
                    e->indicate = ev->subscribe.cur_indicate;
                    queue_if_running(e);
                }
            }
            return 0;
        case BLE_GAP_EVENT_MTU:
            e->kind = DRV_BLE_MTU;
            e->conn = ev->mtu.conn_handle;
            e->mtu = ev->mtu.value;
            queue_if_running(e);
            return 0;
        case BLE_GAP_EVENT_DISC:
            on_adv(&ev->disc);
            return 0;
        case BLE_GAP_EVENT_DISC_COMPLETE: {
            lock();
            bool was = s_scanning;
            s_scanning = false;
            unlock();
            if (was) {                  // else drv_ble_stop_scan already told it
                e->kind = DRV_BLE_SCAN_DONE;
                e->status = (ev->disc_complete.reason == 0) ? "done" : "fail";
                queue_if_running(e);
            }
            return 0;
        }
        default:
            return 0;
    }
}

static void on_sync (void) {
    (void) ble_hs_util_ensure_addr(0);
    (void) ble_hs_id_infer_auto(0, &s_own);
    (void) xSemaphoreGive(s_sync);
}

static void on_reset (int reason) {
    (void) reason;
}

static void host_task (void* param) {
    nimble_port_run();                  // returns at nimble_port_stop
    nimble_port_freertos_deinit();
}

static bool peek (int64_t* time_us) {
    static drv_ble_evt_t e;
    if (s_queue==NULL || xQueuePeek(s_queue, &e, 0)!=pdTRUE) {
        return false;
    }
    *time_us = e.time_us;
    return true;
}

///////////////////////////////////////////////////////////////////////////////
// THE PROGRAM (the main task)
///////////////////////////////////////////////////////////////////////////////

const char* drv_ble_service (const char* uuid) {
    if (s_started) {
        return drv_errf("ble.start : BLE is already started");
    }
    if (s_nsvc == DRV_BLE_SVC_MAX) {
        return drv_errf("ble.start : too many services (max %d)", DRV_BLE_SVC_MAX);
    }
    svc_t* s = &s_svc[s_nsvc];
    if (!parse_uuid(uuid, &s->uuid)) {
        return drv_errf("ble.start : invalid UUID '%s'", uuid);
    }
    s->first = s_nchr;
    s->n = 0;
    s_nsvc++;
    return NULL;
}

const char* drv_ble_char (const char* uuid, int flags, const uint8_t* v, int len) {
    if (s_nsvc == 0) {
        return drv_errf("ble.start : a characteristic with no service");
    }
    if (s_nchr == DRV_BLE_CHR_MAX) {
        return drv_errf("ble.start : too many characteristics (max %d)", DRV_BLE_CHR_MAX);
    }
    if (find_chr(uuid) != NULL) {
        return drv_errf("ble.start : duplicated characteristic '%s'", uuid);
    }
    if (len > DRV_BLE_VAL_MAX) {
        return drv_errf("ble.start : value of '%s' longer than %d bytes", uuid, DRV_BLE_VAL_MAX);
    }
    chr_t* c = &s_chr[s_nchr];
    memset(c, 0, sizeof(*c));
    if (!parse_uuid(uuid, &c->uuid) || strlen(uuid) >= DRV_BLE_UUID_MAX) {
        return drv_errf("ble.start : invalid UUID '%s'", uuid);
    }
    strcpy(c->str, uuid);
    c->flags = flags;
    if (len > 0) {
        memcpy(c->val, v, len);
    }
    c->len = len;
    s_nchr++;
    s_svc[s_nsvc-1].n++;
    return NULL;
}

void drv_ble_clear (void) {
    if (!s_started) {
        s_nsvc = s_nchr = 0;
    }
}

static void build_defs (void) {
    memset(s_defs, 0, sizeof(s_defs));
    memset(s_cdefs, 0, sizeof(s_cdefs));
    int k = 0;
    for (int i=0; i<s_nsvc; i++) {
        svc_t* s = &s_svc[i];
        s_defs[i].type = BLE_GATT_SVC_TYPE_PRIMARY;
        s_defs[i].uuid = &s->uuid.u;
        s_defs[i].characteristics = &s_cdefs[k];
        for (int j=0; j<s->n; j++) {
            int ci = s->first + j;
            chr_t* c = &s_chr[ci];
            struct ble_gatt_chr_def* d = &s_cdefs[k++];
            d->uuid = &c->uuid.u;
            d->access_cb = access_cb;
            d->arg = (void*) (intptr_t) ci;
            d->val_handle = &c->handle;
            d->flags = ((c->flags & DRV_BLE_F_READ)     ? BLE_GATT_CHR_F_READ     : 0)
                     | ((c->flags & DRV_BLE_F_WRITE)    ? BLE_GATT_CHR_F_WRITE    : 0)
                     | ((c->flags & DRV_BLE_F_NOTIFY)   ? BLE_GATT_CHR_F_NOTIFY   : 0)
                     | ((c->flags & DRV_BLE_F_INDICATE) ? BLE_GATT_CHR_F_INDICATE : 0);
        }
        k++;                            // the end of its characteristics: {0}
    }
}

const char* drv_ble_start (const char* name) {
    if (s_started) {
        return drv_errf("ble.start : BLE is already started");
    }
    if (strlen(name) > DRV_BLE_NAME_MAX) {
        return drv_errf("ble.start : name longer than %d characters", DRV_BLE_NAME_MAX);
    }
    if (s_queue == NULL) {
        s_queue = xQueueCreate(QUEUE_LEN, sizeof(drv_ble_evt_t));
        s_lock  = xSemaphoreCreateMutex();
        s_sync  = xSemaphoreCreateBinary();
        if (s_queue==NULL || s_lock==NULL || s_sync==NULL) {
            return drv_errf("ble.start : out of memory");
        }
    }
    if (!s_released) {                  // once per boot, before the controller
        (void) esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
        s_released = true;
    }
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        return drv_errf("ble.start : nimble_port_init failed: %s", esp_err_to_name(err));
    }
    ble_hs_cfg.sync_cb  = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    build_defs();
    int rc = ble_gatts_count_cfg(s_defs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_defs);
    }
    if (rc != 0) {
        (void) nimble_port_deinit();
        return fail("ble.start", "failed to register the services", rc);
    }
    (void) ble_svc_gap_device_name_set(name);
    lock();
    memset(s_conns, 0, sizeof(s_conns));
    s_scanning = false;
    s_running  = true;
    unlock();
    (void) xSemaphoreTake(s_sync, 0);
    nimble_port_freertos_init(host_task);
    if (xSemaphoreTake(s_sync, pdMS_TO_TICKS(3000)) != pdTRUE) {
        lock();
        s_running = false;
        unlock();
        (void) nimble_port_stop();
        (void) nimble_port_deinit();
        return drv_errf("ble.start : the stack did not start");
    }
    drv_source_add(DRV_SRC_BLE, peek);
    s_started = true;
    return NULL;
}

const char* drv_ble_stop (void) {
    if (!s_started) {
        return NULL;
    }
    conn_t conns[DRV_BLE_CONN_MAX];
    lock();
    s_running = false;                  // from now, the callbacks drop
    bool scanning = s_scanning;
    s_scanning = false;
    memcpy(conns, s_conns, sizeof(conns));
    memset(s_conns, 0, sizeof(s_conns));
    unlock();
    (void) ble_gap_adv_stop();
    (void) ble_gap_disc_cancel();
    for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
        if (conns[i].used) {
            (void) ble_gap_terminate(conns[i].handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    int rc = nimble_port_stop();
    if (rc == 0) {
        (void) nimble_port_deinit();
    }
    s_started = false;
    s_nsvc = s_nchr = 0;

    // the program must learn what ended
    static drv_ble_evt_t e;
    for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
        if (conns[i].used) {
            memset(&e, 0, sizeof(e));
            e.kind = DRV_BLE_DISCONNECTED;
            e.time_us = esp_timer_get_time();
            e.conn = conns[i].handle;
            strcpy(e.addr, conns[i].addr);
            e.reason = HCI_LOCAL;
            queue_force(&e);
        }
    }
    if (scanning) {
        memset(&e, 0, sizeof(e));
        e.kind = DRV_BLE_SCAN_DONE;
        e.time_us = esp_timer_get_time();
        e.status = "stopped";
        queue_force(&e);
    }
    drv_clock_wake();
    return (rc == 0) ? NULL : fail("ble.stop", "nimble_port_stop failed", rc);
}

static const char* not_started (const char* fn) {
    return drv_errf("%s : BLE is not started (ble.start)", fn);
}

// The space of a field of advertising data: its length and type, then it.
static int adv_size (const ble_uuid_any_t* u, int n, int t) {
    int each = (t == BLE_UUID_TYPE_16) ? 2 : (t == BLE_UUID_TYPE_32) ? 4 : 16;
    int k = 0;
    for (int i=0; i<n; i++) {
        k += (u[i].u.type == t);
    }
    return (k == 0) ? 0 : 2 + each*k;
}

const char* drv_ble_advertise (const drv_ble_adv_opts_t* o) {
    if (!s_started) {
        return not_started("ble.advertise");
    }
    ble_uuid_any_t u[DRV_BLE_ADV_UUIDS];
    ble_uuid16_t  u16[DRV_BLE_ADV_UUIDS];
    ble_uuid32_t  u32[DRV_BLE_ADV_UUIDS];
    ble_uuid128_t u128[DRV_BLE_ADV_UUIDS];
    int n16 = 0, n32 = 0, n128 = 0;
    for (int i=0; i<o->nuuids; i++) {
        if (!parse_uuid(o->uuids[i], &u[i])) {
            return drv_errf("ble.advertise : invalid UUID '%s'", o->uuids[i]);
        }
        switch (u[i].u.type) {
            case BLE_UUID_TYPE_16: u16[n16++]   = u[i].u16;  break;
            case BLE_UUID_TYPE_32: u32[n32++]   = u[i].u32;  break;
            default:               u128[n128++] = u[i].u128; break;
        }
    }
    const char* name = (o->name != NULL) ? o->name : ble_svc_gap_device_name();
    int nlen = (int) strlen(name);
    if (nlen > DRV_BLE_NAME_MAX) {
        return drv_errf("ble.advertise : name longer than %d characters", DRV_BLE_NAME_MAX);
    }

    struct ble_hs_adv_fields f, r;
    memset(&f, 0, sizeof(f));
    memset(&r, 0, sizeof(r));
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids16 = u16;   f.num_uuids16  = n16;  f.uuids16_is_complete  = (n16 > 0);
    f.uuids32 = u32;   f.num_uuids32  = n32;  f.uuids32_is_complete  = (n32 > 0);
    f.uuids128 = u128; f.num_uuids128 = n128; f.uuids128_is_complete = (n128 > 0);
    if (o->data != NULL && o->len > 0) {
        f.mfg_data = o->data;
        f.mfg_data_len = (uint8_t) o->len;
    }
    int used = 3 + adv_size(u, o->nuuids, BLE_UUID_TYPE_16)
                 + adv_size(u, o->nuuids, BLE_UUID_TYPE_32)
                 + adv_size(u, o->nuuids, BLE_UUID_TYPE_128)
                 + ((f.mfg_data != NULL) ? 2 + o->len : 0);
    if (used > BLE_HS_ADV_MAX_SZ) {
        return drv_errf("ble.advertise : advertising data of %d bytes (max %d)",
                        used, BLE_HS_ADV_MAX_SZ);
    }
    struct ble_hs_adv_fields* where = (used + 2 + nlen <= BLE_HS_ADV_MAX_SZ) ? &f : &r;
    where->name = (const uint8_t*) name;
    where->name_len = (uint8_t) nlen;
    where->name_is_complete = 1;

    if (ble_gap_adv_active()) {
        (void) ble_gap_adv_stop();
    }
    int rc = ble_gap_adv_set_fields(&f);
    if (rc != 0) {
        return fail("ble.advertise", "failed to set the advertising data", rc);
    }
    rc = ble_gap_adv_rsp_set_fields(&r);
    if (rc != 0) {
        return fail("ble.advertise", "failed to set the scan response", rc);
    }
    struct ble_gap_adv_params p;
    memset(&p, 0, sizeof(p));
    p.conn_mode = o->connectable ? BLE_GAP_CONN_MODE_UND : BLE_GAP_CONN_MODE_NON;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    if (o->interval_us > 0) {
        int64_t itvl = o->interval_us / 625;            // units of 0.625 ms
        if (itvl < 32 || itvl > 16384) {
            return drv_errf("ble.advertise : interval out of 20 ms to 10.24 s");
        }
        p.itvl_min = p.itvl_max = (uint16_t) itvl;
    }
    rc = ble_gap_adv_start(s_own, NULL, BLE_HS_FOREVER, &p, gap_cb, NULL);
    return (rc == 0) ? NULL : fail("ble.advertise", "failed to start advertising", rc);
}

const char* drv_ble_stop_advertise (void) {
    if (!s_started) {
        return not_started("ble.stop_advertise");
    }
    (void) ble_gap_adv_stop();
    return NULL;
}

const char* drv_ble_set (const char* uuid, const uint8_t* v, int len) {
    chr_t* c = find_chr(uuid);
    if (c == NULL) {
        return drv_errf("ble.set : unknown characteristic '%s'", uuid);
    }
    if (len > DRV_BLE_VAL_MAX) {
        return drv_errf("ble.set : value longer than %d bytes", DRV_BLE_VAL_MAX);
    }
    lock();
    memcpy(c->val, v, len);
    c->len = len;
    unlock();
    if (s_started && (c->flags & (DRV_BLE_F_NOTIFY|DRV_BLE_F_INDICATE))) {
        ble_gatts_chr_updated(c->handle);       // to the clients that subscribed
    }
    return NULL;
}

const char* drv_ble_get (const char* uuid, const uint8_t** v, int* len) {
    static uint8_t buf[DRV_BLE_VAL_MAX];
    chr_t* c = find_chr(uuid);
    if (c == NULL) {
        return drv_errf("ble.get : unknown characteristic '%s'", uuid);
    }
    lock();
    memcpy(buf, c->val, c->len);
    *len = c->len;
    unlock();
    *v = buf;
    return NULL;
}

const char* drv_ble_disconnect (int conn) {
    if (!s_started) {
        return not_started("ble.disconnect");
    }
    int rc = ble_gap_terminate((uint16_t) conn, BLE_ERR_REM_USER_CONN_TERM);
    return (rc == 0) ? NULL : fail("ble.disconnect", "no such connection", rc);
}

const char* drv_ble_get_mac (char mac[18]) {
    uint8_t a[6];
    esp_err_t err = esp_read_mac(a, ESP_MAC_BT);
    if (err != ESP_OK) {
        return drv_errf("ble.get_mac : %s", esp_err_to_name(err));
    }
    snprintf(mac, 18, "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
    return NULL;
}

const char* drv_ble_scan (const drv_ble_scan_opts_t* o) {
    if (!s_started) {
        return not_started("ble.scan");
    }
    lock();
    bool busy = s_scanning;
    unlock();
    if (busy) {
        return drv_errf("ble.scan : a scan is in progress");
    }
    struct ble_gap_disc_params p;
    memset(&p, 0, sizeof(p));
    p.passive = !o->active;
    p.filter_duplicates = !o->duplicates;
    int32_t ms = (o->duration_us > 0) ? (int32_t) (o->duration_us / 1000) : BLE_HS_FOREVER;
    if (ms == 0) {
        ms = 1;
    }
    lock();
    s_scanning = true;
    unlock();
    int rc = ble_gap_disc(s_own, ms, &p, gap_cb, NULL);
    if (rc != 0) {
        lock();
        s_scanning = false;
        unlock();
        return fail("ble.scan", "failed to start the scan", rc);
    }
    return NULL;
}

const char* drv_ble_stop_scan (void) {
    if (!s_started) {
        return not_started("ble.stop_scan");
    }
    lock();
    bool was = s_scanning;
    s_scanning = false;
    unlock();
    if (!was) {
        return NULL;
    }
    (void) ble_gap_disc_cancel();
    static drv_ble_evt_t e;
    memset(&e, 0, sizeof(e));
    e.kind = DRV_BLE_SCAN_DONE;
    e.time_us = esp_timer_get_time();
    e.status = "stopped";
    queue_force(&e);
    drv_clock_wake();
    return NULL;
}

const char* drv_ble_chr_uuid (int chr) {
    return (chr>=0 && chr<s_nchr) ? s_chr[chr].str : "";
}

void drv_ble_stats (drv_ble_stats_t* st) {
    if (s_lock == NULL) {
        st->dropped = 0;
        return;
    }
    lock();
    st->dropped = s_dropped;
    unlock();
}

bool drv_ble_next (drv_ble_evt_t* evt) {
    return s_queue!=NULL && xQueueReceive(s_queue, evt, 0)==pdTRUE;
}
