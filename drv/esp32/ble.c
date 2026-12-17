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
// As a central (drv_ble_connect), the board discovers the services of the
// peer before it tells the program of the connection: the MTU exchange,
// then the services, their characteristics, and the CCCD of each one that
// notifies, one request after the other (the callbacks chain them, in the
// task of the host). The requests of the program (read, write, subscribe)
// go to a queue of the connection, run one at a time, as ATT allows: the
// callback of one starts the next.
//
// BLE has its own controller, apart from the Wi-Fi radio of radio.c; with
// both, ESP-IDF time-shares the antenna (coexistence).

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "esp_bt.h"
#include "esp_log.h"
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
#define HCI_FAILED  0x3e            // connection failed to be established
#define CENTRAL     ((void*) 1)     // the argument of gap_cb for drv_ble_connect
#define ADDR_CACHE  16              // the types of the addresses heard in scans
#define TAG         "ble"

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

// a characteristic and a service of a peer (central)
typedef struct {
    ble_uuid_any_t uuid;
    uint16_t def_handle, val_handle;
    uint16_t cccd;                      // 0 if none
    uint8_t  props;                     // BLE_GATT_CHR_PROP_*
    uint8_t  svc;
} pchr_t;

typedef struct {
    ble_uuid_any_t uuid;
    uint16_t start, end;
} psvc_t;

// a request of the program to a peer
typedef enum { OP_READ, OP_WRITE, OP_SUB } op_kind_t;
typedef struct {
    op_kind_t kind;
    int       chr;
    bool      on;                       // OP_SUB
    int       len;                      // OP_WRITE
    uint8_t   data[DRV_BLE_VAL_MAX];
} op_t;

typedef struct {
    bool     used;
    uint16_t handle;
    char     addr[18];
    bool     central;                   // the role of the board
    bool     announced;                 // CONNECTED queued (a central: after discovery)
    // central: the discovery (by the task of the host, before `announced`)
    int      nsvcs, nchrs;
    psvc_t   svcs[DRV_BLE_PEER_SVC_MAX];
    pchr_t   chrs[DRV_BLE_PEER_CHR_MAX];
    int      disc;                      // the service, then the characteristic, in course
    // central: the requests, in order (under s_lock)
    op_t     ops[DRV_BLE_OPS_MAX];
    int      ops_head, ops_n;
    bool     busy;                      // the request at the head is in course
    // peripheral: subscriptions per local characteristic (bit 0: notify, bit 1: indicate)
    uint8_t  sub[DRV_BLE_CHR_MAX];
} conn_t;

static conn_t s_conns[DRV_BLE_CONN_MAX];       // the slots, under s_lock
static bool   s_connecting = false;            // under s_lock: drv_ble_connect in course
static char   s_connect_addr[18];
// Bounds an attempt of drv_ble_connect, the discovery included, by its
// timeout: NimBLE only bounds the connection, and a peer that does not
// answer the discovery would hold it for the ATT timeout (30 s).
static esp_timer_handle_t s_connect_timer = NULL;
static ble_addr_t s_addrs[ADDR_CACHE];         // under s_lock
static int    s_naddrs = 0;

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
    lock();
    bool known = false;
    for (int i=0; i<s_naddrs; i++) {
        known = known || !memcmp(s_addrs[i].val, d->addr.val, 6);
    }
    if (!known) {
        s_addrs[s_naddrs % ADDR_CACHE] = d->addr;     // the oldest gives place
        s_naddrs = (s_naddrs < ADDR_CACHE) ? s_naddrs + 1 : ADDR_CACHE;
    }
    unlock();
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

///////////////////////////////////////////////////////////////////////////////
// CENTRAL (the task of the host, but op_add and op_run)
///////////////////////////////////////////////////////////////////////////////

// The slot of a connection, or NULL; under s_lock.
static conn_t* conn_slot (uint16_t h) {
    for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
        if (s_conns[i].used && s_conns[i].handle==h) {
            return &s_conns[i];
        }
    }
    return NULL;
}

// The slot of a connection being discovered: only the task of the host
// touches what it discovers, before `announced`.
static conn_t* conn_disc (uint16_t h) {
    lock();
    conn_t* c = conn_slot(h);
    unlock();
    return c;
}

static int peer_flags (uint8_t props) {
    return ((props & BLE_GATT_CHR_PROP_READ) ? DRV_BLE_F_READ : 0)
         | ((props & (BLE_GATT_CHR_PROP_WRITE|BLE_GATT_CHR_PROP_WRITE_NO_RSP)) ? DRV_BLE_F_WRITE : 0)
         | ((props & BLE_GATT_CHR_PROP_NOTIFY)   ? DRV_BLE_F_NOTIFY   : 0)
         | ((props & BLE_GATT_CHR_PROP_INDICATE) ? DRV_BLE_F_INDICATE : 0);
}

// The discovery failed: the disconnection tells the program (conn -1,
// reason HCI_FAILED). `step` and `status` (of NimBLE) go to the log.
static void disc_fail (uint16_t h, const char* step, int status) {
    if (status == BLE_HS_ENOTCONN) {
        return;                         // it ended already (a timeout, the peer)
    }
    ESP_LOGW(TAG, "ble.connect: discovery failed (%s, status %d): disconnecting", step, status);
    (void) ble_gap_terminate(h, BLE_ERR_REM_USER_CONN_TERM);
}

// The timeout of drv_ble_connect passed: a central connection not yet
// announced (its discovery in course) ends; the program learns it as a
// failed attempt. (A connection not yet made, NimBLE ends by itself.)
static void connect_timeout (void* arg) {
    (void) arg;
    int h = -1;
    lock();
    for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
        conn_t* c = &s_conns[i];
        if (c->used && c->central && !c->announced) {
            h = c->handle;
        }
    }
    unlock();
    if (h >= 0) {
        ESP_LOGW(TAG, "ble.connect: discovery timed out: disconnecting");
        (void) ble_gap_terminate((uint16_t) h, BLE_ERR_REM_USER_CONN_TERM);
    }
}

static void announce (conn_t* c) {
    drv_ble_evt_t e;
    memset(&e, 0, sizeof(e));
    e.kind = DRV_BLE_CONNECTED;
    e.time_us = esp_timer_get_time();
    e.conn = c->handle;
    e.central = true;
    lock();
    c->announced = true;
    strcpy(e.addr, c->addr);
    unlock();
    queue_if_running(&e);
}

static int disc_dsc_cb (uint16_t h, const struct ble_gatt_error* err,
                        uint16_t chr_val, const struct ble_gatt_dsc* dsc, void* arg);
static int disc_chr_cb (uint16_t h, const struct ble_gatt_error* err,
                        const struct ble_gatt_chr* chr, void* arg);

// The CCCD of each characteristic that notifies, from c->disc, then done.
static void disc_dscs (conn_t* c) {
    for (; c->disc < c->nchrs; c->disc++) {
        pchr_t* ch = &c->chrs[c->disc];
        if (!(ch->props & (BLE_GATT_CHR_PROP_NOTIFY|BLE_GATT_CHR_PROP_INDICATE))) {
            continue;
        }
        bool next = (c->disc+1 < c->nchrs) && (c->chrs[c->disc+1].svc == ch->svc);
        uint16_t end = next ? c->chrs[c->disc+1].def_handle - 1 : c->svcs[ch->svc].end;
        if (end <= ch->val_handle) {
            continue;
        }
        int rc = ble_gattc_disc_all_dscs(c->handle, ch->val_handle, end, disc_dsc_cb, NULL);
        if (rc != 0) {
            disc_fail(c->handle, "descriptors", rc);
        }
        return;                         // disc_dsc_cb goes on
    }
    announce(c);
}

// The characteristics of the service c->disc, then the descriptors.
static void disc_chrs (conn_t* c) {
    if (c->disc < c->nsvcs) {
        psvc_t* sv = &c->svcs[c->disc];
        int rc = ble_gattc_disc_all_chrs(c->handle, sv->start, sv->end, disc_chr_cb, NULL);
        if (rc != 0) {
            disc_fail(c->handle, "characteristics", rc);
        }
        return;                         // disc_chr_cb goes on
    }
    c->disc = 0;
    disc_dscs(c);
}

static int disc_dsc_cb (uint16_t h, const struct ble_gatt_error* err,
                        uint16_t chr_val, const struct ble_gatt_dsc* dsc, void* arg) {
    conn_t* c = conn_disc(h);
    if (c == NULL) {
        return 0;
    }
    if (err->status == 0) {
        if (ble_uuid_cmp(&dsc->uuid.u, BLE_UUID16_DECLARE(BLE_GATT_DSC_CLT_CFG_UUID16)) == 0) {
            c->chrs[c->disc].cccd = dsc->handle;
        }
    } else if (err->status == BLE_HS_EDONE) {
        c->disc++;
        disc_dscs(c);
    } else {
        disc_fail(h, "descriptors", err->status);
    }
    return 0;
}

static int disc_chr_cb (uint16_t h, const struct ble_gatt_error* err,
                        const struct ble_gatt_chr* chr, void* arg) {
    conn_t* c = conn_disc(h);
    if (c == NULL) {
        return 0;
    }
    if (err->status == 0) {
        if (c->nchrs < DRV_BLE_PEER_CHR_MAX) {  // the others are not reachable
            pchr_t* ch = &c->chrs[c->nchrs++];
            ch->uuid = chr->uuid;
            ch->def_handle = chr->def_handle;
            ch->val_handle = chr->val_handle;
            ch->props = chr->properties;
            ch->cccd = 0;
            ch->svc = (uint8_t) c->disc;
        }
    } else if (err->status == BLE_HS_EDONE) {
        c->disc++;
        disc_chrs(c);
    } else {
        disc_fail(h, "characteristics", err->status);
    }
    return 0;
}

static int disc_svc_cb (uint16_t h, const struct ble_gatt_error* err,
                        const struct ble_gatt_svc* sv, void* arg) {
    conn_t* c = conn_disc(h);
    if (c == NULL) {
        return 0;
    }
    if (err->status == 0) {
        if (c->nsvcs < DRV_BLE_PEER_SVC_MAX) {
            psvc_t* p = &c->svcs[c->nsvcs++];
            p->uuid = sv->uuid;
            p->start = sv->start_handle;
            p->end = sv->end_handle;
        }
    } else if (err->status == BLE_HS_EDONE) {
        c->disc = 0;
        disc_chrs(c);
    } else {
        disc_fail(h, "services", err->status);
    }
    return 0;
}

static void disc_start (uint16_t h) {
    int rc = ble_gattc_disc_all_svcs(h, disc_svc_cb, NULL);
    if (rc != 0) {
        disc_fail(h, "services", rc);
    }
}

static int mtu_cb (uint16_t h, const struct ble_gatt_error* err, uint16_t mtu, void* arg) {
    if (err->status != 0) {
        ESP_LOGW(TAG, "ble.connect: MTU exchange failed (status %d)", err->status);
    }
    disc_start(h);                      // with the MTU negotiated or not
    return 0;
}

// The request at the head of the queue of `h` ended: queues its result.
static void op_done (uint16_t h, bool ok, struct os_mbuf* om) {
    drv_ble_evt_t e;
    memset(&e, 0, sizeof(e));
    lock();
    conn_t* c = conn_slot(h);
    if (c==NULL || c->ops_n==0) {
        unlock();
        return;
    }
    op_t* op = &c->ops[c->ops_head];
    e.kind = (op->kind == OP_READ)  ? DRV_BLE_CLIENT_READ
           : (op->kind == OP_WRITE) ? DRV_BLE_CLIENT_WRITE : DRV_BLE_CLIENT_SUBSCRIBE;
    e.notify = op->on;
    fmt_uuid(&c->chrs[op->chr].uuid.u, e.uuid);
    c->ops_head = (c->ops_head + 1) % DRV_BLE_OPS_MAX;
    c->ops_n--;
    unlock();
    e.time_us = esp_timer_get_time();
    e.conn = h;
    e.status = ok ? "success" : "fail";
    if (ok && om != NULL) {
        uint16_t n = 0;
        (void) ble_hs_mbuf_to_flat(om, e.data, sizeof(e.data), &n);
        e.len = n;
    }
    queue_if_running(&e);
}

static int read_cb (uint16_t h, const struct ble_gatt_error* err,
                    struct ble_gatt_attr* attr, void* arg);
static int write_cb (uint16_t h, const struct ble_gatt_error* err,
                     struct ble_gatt_attr* attr, void* arg);

// Starts the request at the head of the queue of `h`, if any (from either
// task: `busy` keeps it to one at a time).
static void op_run (uint16_t h) {
    static op_t op;                     // under `busy`: one runner at a time
    while (1) {
        lock();
        conn_t* c = conn_slot(h);
        if (c==NULL || c->ops_n==0) {
            if (c != NULL) {
                c->busy = false;
            }
            unlock();
            return;
        }
        op = c->ops[c->ops_head];
        pchr_t ch = c->chrs[op.chr];
        unlock();
        int rc;
        switch (op.kind) {
            case OP_READ:
                rc = ble_gattc_read(h, ch.val_handle, read_cb, NULL);
                break;
            case OP_WRITE:
                rc = ble_gattc_write_flat(h, ch.val_handle, op.data, op.len, write_cb, NULL);
                break;
            default: {
                uint8_t v[2] = { 0, 0 };
                if (op.on) {
                    v[0] = (ch.props & BLE_GATT_CHR_PROP_NOTIFY) ? 1 : 2;
                }
                rc = ble_gattc_write_flat(h, ch.cccd, v, sizeof(v), write_cb, NULL);
            }
        }
        if (rc == 0) {
            return;                     // its callback goes on
        }
        op_done(h, false, NULL);
    }
}

static int read_cb (uint16_t h, const struct ble_gatt_error* err,
                    struct ble_gatt_attr* attr, void* arg) {
    op_done(h, err->status==0, (attr != NULL) ? attr->om : NULL);
    op_run(h);
    return 0;
}

static int write_cb (uint16_t h, const struct ble_gatt_error* err,
                     struct ble_gatt_attr* attr, void* arg) {
    op_done(h, err->status==0, NULL);
    op_run(h);
    return 0;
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
                if (arg == CENTRAL) {   // drv_ble_connect failed
                    lock();
                    bool was = s_connecting;
                    s_connecting = false;
                    strcpy(e->addr, s_connect_addr);
                    unlock();
                    if (was) {          // else drv_ble_stop already told it
                        e->kind = DRV_BLE_DISCONNECTED;
                        e->conn = -1;
                        e->central = true;
                        e->reason = HCI_FAILED;
                        queue_if_running(e);
                    }
                }
                return 0;               // as a peripheral: the advertising ended
            }
            bool central = (desc.role == BLE_GAP_ROLE_MASTER);
            uint16_t h = ev->connect.conn_handle;
            conn_t* c = NULL;
            lock();
            if (central) {
                s_connecting = false;
            }
            for (int i=0; i<DRV_BLE_CONN_MAX && c==NULL; i++) {
                if (!s_conns[i].used) {
                    c = &s_conns[i];
                    memset(c, 0, sizeof(*c));
                    c->used = true;
                    c->handle = h;
                    c->central = central;
                    c->announced = !central;
                    fmt_addr(desc.peer_id_addr.val, c->addr);
                }
            }
            unlock();
            if (c == NULL) {
                (void) ble_gap_terminate(h, BLE_ERR_REM_USER_CONN_TERM);
                return 0;
            }
            if (central) {              // discovers, then announces
                if (ble_gattc_exchange_mtu(h, mtu_cb, NULL) != 0) {
                    disc_start(h);
                }
                return 0;
            }
            e->kind = DRV_BLE_CONNECTED;
            e->conn = h;
            strcpy(e->addr, c->addr);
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
            conn_t* c = conn_slot((uint16_t) e->conn);
            if (c != NULL) {
                known = true;
                e->central = c->central;
                if (!c->announced) {
                    e->conn = -1;       // the program never saw it
                    if (c->central) {
                        e->reason = HCI_FAILED;     // a failed drv_ble_connect
                    }
                }
                c->used = false;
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
                    lock();
                    conn_t* c = conn_slot(ev->subscribe.conn_handle);
                    if (c != NULL) {
                        c->sub[i] = (ev->subscribe.cur_notify   ? 1 : 0)
                                  | (ev->subscribe.cur_indicate ? 2 : 0);
                    }
                    unlock();
                    e->kind = DRV_BLE_SUBSCRIBE;
                    e->conn = ev->subscribe.conn_handle;
                    e->chr = i;
                    e->notify = ev->subscribe.cur_notify;
                    e->indicate = ev->subscribe.cur_indicate;
                    queue_if_running(e);
                }
            }
            return 0;
        case BLE_GAP_EVENT_MTU: {
            lock();
            conn_t* c = conn_slot(ev->mtu.conn_handle);
            bool seen = (c != NULL) && c->announced;
            unlock();
            if (seen) {                 // a central: before its CONNECTED, none
                e->kind = DRV_BLE_MTU;
                e->conn = ev->mtu.conn_handle;
                e->mtu = ev->mtu.value;
                queue_if_running(e);
            }
            return 0;
        }
        case BLE_GAP_EVENT_NOTIFY_RX: {
            bool found = false;
            lock();
            conn_t* c = conn_slot(ev->notify_rx.conn_handle);
            for (int i=0; c!=NULL && c->central && c->announced && i<c->nchrs; i++) {
                if (c->chrs[i].val_handle == ev->notify_rx.attr_handle) {
                    fmt_uuid(&c->chrs[i].uuid.u, e->uuid);
                    found = true;
                    break;
                }
            }
            unlock();
            if (found) {
                uint16_t n = 0;
                e->kind = DRV_BLE_CLIENT_NOTIFY;
                e->conn = ev->notify_rx.conn_handle;
                e->indicate = ev->notify_rx.indication;
                (void) ble_hs_mbuf_to_flat(ev->notify_rx.om, e->data, sizeof(e->data), &n);
                e->len = n;
                queue_if_running(e);
            }
            return 0;
        }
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
                     | ((c->flags & DRV_BLE_F_WRITE)    ? (BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP) : 0)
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
    s_connecting = false;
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
    struct { bool used, central; int conn; uint16_t handle; char addr[18]; } conns[DRV_BLE_CONN_MAX];
    lock();
    s_running = false;                  // from now, the callbacks drop
    bool scanning = s_scanning;
    s_scanning = false;
    bool connecting = s_connecting;
    s_connecting = false;
    for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
        conn_t* c = &s_conns[i];
        conns[i].used = c->used;
        conns[i].central = c->central;
        conns[i].handle = c->handle;
        conns[i].conn = c->announced ? c->handle : -1;
        strcpy(conns[i].addr, c->addr);
        c->used = false;
    }
    unlock();
    (void) ble_gap_adv_stop();
    (void) ble_gap_disc_cancel();
    if (connecting) {
        (void) ble_gap_conn_cancel();
    }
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
            e.conn = conns[i].conn;
            e.central = conns[i].central;
            strcpy(e.addr, conns[i].addr);
            e.reason = HCI_LOCAL;
            queue_force(&e);
        }
    }
    if (connecting) {                   // the attempt of drv_ble_connect
        memset(&e, 0, sizeof(e));
        e.kind = DRV_BLE_DISCONNECTED;
        e.time_us = esp_timer_get_time();
        e.conn = -1;
        e.central = true;
        strcpy(e.addr, s_connect_addr);
        e.reason = HCI_LOCAL;
        queue_force(&e);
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

const char* drv_ble_set (const char* uuid, const uint8_t* v, int len, bool* ok) {
    if (ok != NULL) {
        *ok = false;
    }
    chr_t* c = find_chr(uuid);
    if (c == NULL) {
        return drv_errf("ble.set : unknown characteristic '%s'", uuid);
    }
    if (len > DRV_BLE_VAL_MAX) {
        return drv_errf("ble.set : value longer than %d bytes", DRV_BLE_VAL_MAX);
    }
    int ci = (int) (c - s_chr);
    struct { uint16_t handle; uint8_t sub; } targets[DRV_BLE_CONN_MAX];
    int nt = 0;

    lock();
    memcpy(c->val, v, len);
    c->len = len;
    if (s_running && (c->flags & (DRV_BLE_F_NOTIFY|DRV_BLE_F_INDICATE))) {
        for (int i=0; i<DRV_BLE_CONN_MAX; i++) {
            if (s_conns[i].used && !s_conns[i].central && s_conns[i].sub[ci]) {
                targets[nt].handle = s_conns[i].handle;
                targets[nt].sub    = s_conns[i].sub[ci];
                nt++;
            }
        }
    }
    unlock();

    bool all_ok = true;
    for (int i=0; i<nt; i++) {
        if ((targets[i].sub & 1) && (c->flags & DRV_BLE_F_NOTIFY)) {
            struct os_mbuf* om = ble_hs_mbuf_from_flat(v, (uint16_t) len);
            if (om == NULL || ble_gatts_notify_custom(targets[i].handle, c->handle, om) != 0) {
                all_ok = false;
            }
        } else if ((targets[i].sub & 2) && (c->flags & DRV_BLE_F_INDICATE)) {
            struct os_mbuf* om = ble_hs_mbuf_from_flat(v, (uint16_t) len);
            if (om == NULL || ble_gatts_indicate_custom(targets[i].handle, c->handle, om) != 0) {
                all_ok = false;
            }
        }
    }
    if (ok != NULL) {
        *ok = all_ok;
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

///////////////////////////////////////////////////////////////////////////////
// CENTRAL (the main task)
///////////////////////////////////////////////////////////////////////////////

// "aa:bb:cc:dd:ee:ff" to NimBLE, little endian
static bool parse_addr (const char* s, uint8_t val[6]) {
    unsigned v[6];
    char end;
    if (sscanf(s, "%x:%x:%x:%x:%x:%x%c", &v[0],&v[1],&v[2],&v[3],&v[4],&v[5],&end) != 6) {
        return false;
    }
    for (int i=0; i<6; i++) {
        if (v[i] > 0xFF) {
            return false;
        }
        val[5-i] = (uint8_t) v[i];
    }
    return true;
}

const char* drv_ble_connect (const char* addr, const drv_ble_connect_opts_t* o) {
    if (!s_started) {
        return not_started("ble.connect");
    }
    ble_addr_t peer = { .type = BLE_ADDR_PUBLIC };
    if (!parse_addr(addr, peer.val)) {
        return drv_errf("ble.connect : invalid address '%s'", addr);
    }
    lock();
    bool busy = s_connecting;
    bool scanning = s_scanning;
    if (o->random) {
        peer.type = BLE_ADDR_RANDOM;
    } else {
        for (int i=0; i<s_naddrs; i++) {        // as heard in a scan
            if (!memcmp(s_addrs[i].val, peer.val, 6)) {
                peer.type = s_addrs[i].type;
            }
        }
    }
    unlock();
    if (busy) {
        return drv_errf("ble.connect : a connection is in progress");
    }
    if (scanning) {
        (void) drv_ble_stop_scan();             // NimBLE cannot connect while it scans
    }
    int32_t ms = (o->timeout_us > 0) ? (int32_t) (o->timeout_us / 1000) : 5000;
    lock();
    s_connecting = true;
    snprintf(s_connect_addr, sizeof(s_connect_addr), "%s", addr);
    unlock();
    if (s_connect_timer == NULL) {
        esp_timer_create_args_t args = { .callback=connect_timeout, .name="ble_connect" };
        (void) esp_timer_create(&args, &s_connect_timer);
    }
    if (s_connect_timer != NULL) {
        (void) esp_timer_stop(s_connect_timer);     // of an earlier attempt
        (void) esp_timer_start_once(s_connect_timer, (uint64_t) ms * 1000);
    }
    int rc = ble_gap_connect(s_own, &peer, ms, NULL, gap_cb, CENTRAL);
    if (rc != 0) {
        lock();
        s_connecting = false;
        unlock();
        return fail("ble.connect", "failed to start the connection", rc);
    }
    return NULL;
}

// The characteristic `uuid` of a connection as a central, announced; under s_lock.
static const char* peer_chr (const char* fn, int conn, const char* uuid,
                             conn_t** out, int* k) {
    ble_uuid_any_t u;
    if (!parse_uuid(uuid, &u)) {
        return drv_errf("%s : invalid UUID '%s'", fn, uuid);
    }
    conn_t* c = (conn >= 0) ? conn_slot((uint16_t) conn) : NULL;
    if (c==NULL || !c->central || !c->announced) {
        return drv_errf("%s : no connection %d to a peripheral", fn, conn);
    }
    for (int i=0; i<c->nchrs; i++) {
        if (ble_uuid_cmp(&c->chrs[i].uuid.u, &u.u) == 0) {
            *out = c;
            *k = i;
            return NULL;
        }
    }
    return drv_errf("%s : the peer has no characteristic '%s'", fn, uuid);
}

// Queues a request; runs it if none is in course.
static const char* op_add (const char* fn, int conn, const char* uuid, op_t* op) {
    if (!s_started) {
        return not_started(fn);
    }
    conn_t* c = NULL;
    int k = -1;
    lock();
    const char* err = peer_chr(fn, conn, uuid, &c, &k);
    if (err == NULL) {
        uint8_t p = c->chrs[k].props;
        if (op->kind==OP_READ && !(p & BLE_GATT_CHR_PROP_READ)) {
            err = drv_errf("%s : '%s' is not readable", fn, uuid);
        } else if (op->kind==OP_WRITE && !(p & BLE_GATT_CHR_PROP_WRITE)) {
            err = drv_errf("%s : '%s' is not writable (with response)", fn, uuid);
        } else if (op->kind==OP_SUB && (c->chrs[k].cccd==0 ||
                   !(p & (BLE_GATT_CHR_PROP_NOTIFY|BLE_GATT_CHR_PROP_INDICATE)))) {
            err = drv_errf("%s : '%s' does not notify", fn, uuid);
        } else if (c->ops_n == DRV_BLE_OPS_MAX) {
            err = drv_errf("%s : %d requests in course on connection %d", fn, DRV_BLE_OPS_MAX, conn);
        }
    }
    bool start = false;
    if (err == NULL) {
        op->chr = k;
        c->ops[(c->ops_head + c->ops_n) % DRV_BLE_OPS_MAX] = *op;
        c->ops_n++;
        start = !c->busy;
        c->busy = true;
    }
    unlock();
    if (start) {
        op_run((uint16_t) conn);
    }
    return err;
}

const char* drv_ble_read (int conn, const char* uuid) {
    static op_t op;
    memset(&op, 0, sizeof(op));
    op.kind = OP_READ;
    return op_add("ble.read", conn, uuid, &op);
}

const char* drv_ble_write (int conn, const char* uuid, const uint8_t* v, int len, bool response) {
    if (len > DRV_BLE_VAL_MAX) {
        return drv_errf("ble.write : value longer than %d bytes", DRV_BLE_VAL_MAX);
    }
    if (response) {
        static op_t op;
        memset(&op, 0, sizeof(op));
        op.kind = OP_WRITE;
        op.len = len;
        memcpy(op.data, v, len);
        return op_add("ble.write", conn, uuid, &op);
    }
    // no response: sent at once, out of the queue
    if (!s_started) {
        return not_started("ble.write");
    }
    conn_t* c = NULL;
    int k = -1;
    lock();
    const char* err = peer_chr("ble.write", conn, uuid, &c, &k);
    uint16_t handle = 0;
    if (err == NULL) {
        if (!(c->chrs[k].props & BLE_GATT_CHR_PROP_WRITE_NO_RSP)) {
            err = drv_errf("ble.write : '%s' is not writable with no response", uuid);
        }
        handle = c->chrs[k].val_handle;
    }
    unlock();
    if (err != NULL) {
        return err;
    }
    int rc = ble_gattc_write_no_rsp_flat((uint16_t) conn, handle, v, (uint16_t) len);
    static drv_ble_evt_t e;
    memset(&e, 0, sizeof(e));
    e.kind = DRV_BLE_CLIENT_WRITE;
    e.time_us = esp_timer_get_time();
    e.conn = conn;
    lock();
    fmt_uuid(&c->chrs[k].uuid.u, e.uuid);
    unlock();
    e.status = (rc == 0) ? "success" : "fail";
    queue_force(&e);
    drv_clock_wake();
    return NULL;
}

const char* drv_ble_subscribe (int conn, const char* uuid, bool on) {
    static op_t op;
    memset(&op, 0, sizeof(op));
    op.kind = OP_SUB;
    op.on = on;
    return op_add(on ? "ble.subscribe" : "ble.unsubscribe", conn, uuid, &op);
}

const char* drv_ble_services (int conn, drv_ble_peer_t* out) {
    if (!s_started) {
        return not_started("ble.services");
    }
    lock();
    conn_t* c = (conn >= 0) ? conn_slot((uint16_t) conn) : NULL;
    if (c==NULL || !c->central || !c->announced) {
        unlock();
        return drv_errf("ble.services : no connection %d to a peripheral", conn);
    }
    out->nsvcs = c->nsvcs;
    for (int i=0; i<c->nsvcs; i++) {
        fmt_uuid(&c->svcs[i].uuid.u, out->svcs[i]);
    }
    out->nchrs = c->nchrs;
    for (int i=0; i<c->nchrs; i++) {
        fmt_uuid(&c->chrs[i].uuid.u, out->chrs[i].uuid);
        out->chrs[i].flags = peer_flags(c->chrs[i].props);
        out->chrs[i].svc = c->chrs[i].svc;
    }
    unlock();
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
