#include "as11_ble.h"

#include "as11_fig.h"
#include "as11_pick.h"      /* hms-cpap#108: only the paired machine */
#include "as11_srp.h"
#include "as11_stream.h"
#include "as11_pull.h"      /* the spool's windows and reply scans */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_bt.h"
#include "nvs.h"
#include "cJSON.h"

#include "ble_stack.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/util/util.h"

static const char *TAG = "as11_ble";

/* ── GATT ── */
#define AS11_SVC_UUID16 0xFD56
/* 128-bit UUIDs in NimBLE's little-endian byte order. */
static const ble_uuid128_t WRITE_UUID = BLE_UUID128_INIT(
    0xaa, 0x44, 0x20, 0x9d, 0x08, 0xcb, 0xae, 0xaf,
    0x20, 0x4b, 0xf1, 0x35, 0x02, 0x00, 0x22, 0xa6);
static const ble_uuid128_t NOTIFY_UUID = BLE_UUID128_INIT(
    0xaa, 0x44, 0x20, 0x9d, 0x08, 0xcb, 0xae, 0xaf,
    0x20, 0x4b, 0xf1, 0x35, 0x03, 0x00, 0x22, 0xa6);

/* ── events ── */
/* bit 0 was the stack's sync; the owner (ble_stack.c) waits for that now. */
#define EVT_READY       (1 << 1)   /* connected, notifications on */
#define EVT_DISCONNECT  (1 << 2)
#define EVT_REPLY       (1 << 3)
#define EVT_WRITE_DONE  (1 << 4)
#define EVT_SPOOL_DONE  (1 << 5)
#define EVT_SPOOL_FAIL  (1 << 6)
#define EVT_FAIL        (1 << 7)   /* connect / discovery failed */
#define EVT_CONNECTED   (1 << 8)   /* the link is up, discovery not yet */
#define EVT_MTU_DONE    (1 << 9)   /* an MTU exchange ended, ours or the machine's */
#define EVT_FG_CHANGED  (1 << 10)  /* an FGState event arrived (s_fg_therapy says which way) */
#define EVT_SPOOL_MORE  (1 << 11)  /* a spool window is in, the next PullSpoolFragments is due */
#define EVT_ALL         0xFFF

#define CONNECT_MS   15000
#define GATT_MS      10000
#define MTU_WAIT_MS    800
/* BENCH ONLY (2026-10-17): log the pairing exchange's values. Must be 0 in a
 * release: the SRP secret goes to the console. */
#define AS11_BENCH_TRACE 0
#define CALL_MS      10000
#define FRAG_IDLE_MS  8000
#define WRITE_MS      3000
/* The machine's spool fragments: maxFragmentSize 2808 as the reference asks. */
#define FRAG_SIZE     2808
#define MAX_SPOOL     65535
/* How long a scan waits for the shared stack's master token (ble_stack.h). */
#define MASTER_WAIT_MS 3000

static EventGroupHandle_t s_evt;
static bool      s_stack_running, s_connected, s_scanning;
static uint16_t  s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t  s_svc_start, s_svc_end, s_write_handle, s_notify_handle, s_cccd_handle;
static bool      s_svc_found;
static bool      s_disc_started;   /* service discovery began on this connection */
static ble_addr_t s_peer;
static char      s_peer_name[32];

/* hms-cpap#108: which machine is ours (as11_pick.h). Loaded from NVS on the
 * first job, in the machine task; the scan's advert filter reads it on the
 * host task while the machine task waits for the scan. */
static as11_pick_t s_pick;
static bool        s_pick_loaded;
static bool        s_pairing_scan;        /* the scan is a pairing's: refusals do not hide a machine */
static ble_addr_t  s_fallback;            /* pairing scan: another machine, if the saved one never shows */
static char        s_fallback_name[32];
static bool        s_have_fallback;
/* At most this many machines refusing the keys in one job before it gives up
 * (each is passed over for the boot), as hms-cpap's kMaxRefusalsPerConnect. */
#define MAX_REFUSALS_PER_JOB 4

/* The session's working buffers, about 23 KB, on the heap and only in
 * Bluetooth mode: every way in (pair, pull, stream) refuses unless NVS
 * miner/as11_on is set, and stack_up() takes them on the first job. The flag
 * changes only across a reboot, so a card unit never allocates them. As
 * statics they would sit in every miner's RAM, and with the ezShare link up
 * that left NimBLE 3.7 KB short of coming up for the ring (measured on a
 * bench miner). Taken once, kept for the boot. */
#define JSON_CAP  (AS11_FIG_MAX_PAYLOAD + 1)
#define TX_CAP    (AS11_FIG_HDR_LEN + AS11_FIG_MAX_PAYLOAD)
#define REPLY_CAP (AS11_FIG_MAX_PAYLOAD + 1)
#define ENC_CAP   AS11_FIG_MAX_PAYLOAD

static as11_reasm_t *s_reasm;
static uint8_t      *s_json;    /* a decrypted or clear payload */
static uint8_t      *s_tx;
static uint8_t      *s_enc;     /* a request's ciphertext, before framing */
static as11_cipher_t s_cipher;
static bool          s_encrypted;

/* The pending request and its reply. */
static int           s_pending_id = -1;
static char         *s_reply;
static int           s_next_id = 2;

/* The spool in flight. */
static int             s_spool_id = -1;
static int             s_spool_seq;
static as11_chunk_cb_t s_chunk_cb;
static void           *s_chunk_ctx;
static size_t          s_spool_bytes;
static bool            s_spool_aborted;
#define FRAG_CAP       (FRAG_SIZE + 16)
static uint8_t        *s_frag;   /* heap, with the buffers above */

/* How the spool in flight ended, as the host task saw it (as11_pull.h). */
static volatile uint8_t  s_req_end;
static volatile uint16_t s_disc_reason;     /* the last disconnect's HCI reason */
static volatile uint32_t s_undecodable;     /* frames that did not decrypt, this boot */
static as11_pace_t       s_pace;            /* the spool's windows (host task updates it) */

static char s_last_error[64];

/* The stream in flight: the second being filled, where a full second goes,
 * and what the machine last said about its state. Written on the NimBLE host
 * task, read by the streaming operation in the machine task. */
static as11_second_t     s_sec;
static as11_second_cb_t  s_second_cb;
static void             *s_second_ctx;
static volatile bool     s_streaming;
static volatile bool     s_fg_therapy;      /* FGState == Therapy as last reported */
static uint32_t          s_stream_seconds;
static uint32_t          s_stream_reports;
static char              s_machine_serial[32];
static volatile int8_t   s_link_rssi;       /* the machine link's last RSSI, 0 = none */

const char *as11_result_str(as11_result_t r)
{
    switch (r) {
    case AS11_OK:             return "ok";
    case AS11_ERR_DISABLED:   return "disabled";
    case AS11_ERR_NO_STACK:   return "bluetooth stack failed";
    case AS11_ERR_NOT_FOUND:  return "machine not advertising";
    case AS11_ERR_CONNECT:    return "connect failed";
    case AS11_ERR_NOT_PAIRED: return "not paired";
    case AS11_ERR_VERIFY:     return "machine refused the code or the pairing";
    case AS11_ERR_PROTOCOL:   return "no answer or a bad one";
    case AS11_ERR_SPOOL:      return "fragment lost or stalled";
    case AS11_ERR_ABORTED:    return "aborted";
    case AS11_WAIT_CODE:      return "waiting for the code on the machine's screen";
    }
    return "?";
}

const char *as11_ble_last_error(void) { return s_last_error; }

static void note_error(const char *what)
{
    strncpy(s_last_error, what, sizeof(s_last_error) - 1);
    s_last_error[sizeof(s_last_error) - 1] = '\0';
}

/* ── NVS ── */

bool as11_creds_load(as11_creds_t *c)
{
    memset(c, 0, sizeof(*c));
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = sizeof(c->client_id);
    bool ok = nvs_get_str(h, "as11_cid", c->client_id, &n) == ESP_OK;
    n = sizeof(c->key);
    ok = ok && nvs_get_blob(h, "as11_key", c->key, &n) == ESP_OK && n == sizeof(c->key);
    nvs_close(h);
    c->valid = ok && c->client_id[0];
    return c->valid;
}

bool as11_creds_save(const as11_creds_t *c)
{
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, "as11_cid", c->client_id) == ESP_OK &&
              nvs_set_blob(h, "as11_key", c->key, sizeof(c->key)) == ESP_OK &&
              nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

void as11_creds_clear(void)
{
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, "as11_cid");
    nvs_erase_key(h, "as11_key");
    /* hms-cpap#108: the saved machine goes with the pairing, so a new
     * machine can be paired. */
    nvs_erase_key(h, "as11_addr");
    nvs_erase_key(h, "as11_name");
    nvs_erase_key(h, "as11_sn");
    nvs_commit(h);
    nvs_close(h);
    as11_pick_forget(&s_pick);
}

/* ── hms-cpap#108: the saved machine (NVS miner/as11_addr, as11_name, as11_sn) ── */

static as11_addr_t addr_of(const ble_addr_t *a)
{
    as11_addr_t out;
    out.type = a->type;
    memcpy(out.val, a->val, sizeof(out.val));
    return out;
}

bool as11_machine_load(char *name, size_t name_cap, char *addr, size_t addr_cap)
{
    if (name && name_cap) name[0] = '\0';
    if (addr && addr_cap) addr[0] = '\0';
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t blob[7];
    size_t n = sizeof(blob);
    const bool have = nvs_get_blob(h, "as11_addr", blob, &n) == ESP_OK && n == sizeof(blob);
    if (have && addr && addr_cap) {
        as11_addr_t a = { .type = blob[0] };
        memcpy(a.val, blob + 1, 6);
        as11_addr_str(&a, addr, addr_cap);
    }
    if (have && name && name_cap) {
        n = name_cap;
        if (nvs_get_str(h, "as11_name", name, &n) != ESP_OK) name[0] = '\0';
    }
    nvs_close(h);
    return have;
}

static void pick_load(void)
{
    if (s_pick_loaded) return;
    as11_pick_init(&s_pick);
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READONLY, &h) == ESP_OK) {
        uint8_t blob[7];
        size_t n = sizeof(blob);
        if (nvs_get_blob(h, "as11_addr", blob, &n) == ESP_OK && n == sizeof(blob)) {
            as11_addr_t a = { .type = blob[0] };
            memcpy(a.val, blob + 1, 6);
            char name[AS11_PICK_NAME_MAX] = "";
            n = sizeof(name);
            if (nvs_get_str(h, "as11_name", name, &n) != ESP_OK) name[0] = '\0';
            as11_pick_set_saved(&s_pick, &a, name);
            char txt[18];
            as11_addr_str(&a, txt, sizeof(txt));
            ESP_LOGI(TAG, "the saved machine: %s (%s, type %u): only it is used", name[0] ? name : "<no name>",
                     txt, a.type);
        }
        nvs_close(h);
    }
    s_pick_loaded = true;
}

/* The saved machine to NVS. A different machine than before drops its serial. */
static void machine_save(const as11_pick_t *p)
{
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t blob[7];
    size_t n = sizeof(blob);
    const bool had = nvs_get_blob(h, "as11_addr", blob, &n) == ESP_OK && n == sizeof(blob);
    if (!had || memcmp(blob + 1, p->saved.val, 6) != 0) nvs_erase_key(h, "as11_sn");
    blob[0] = p->saved.type;
    memcpy(blob + 1, p->saved.val, 6);
    bool ok = nvs_set_blob(h, "as11_addr", blob, sizeof(blob)) == ESP_OK;
    if (p->saved_name[0]) ok = ok && nvs_set_str(h, "as11_name", p->saved_name) == ESP_OK;
    else nvs_erase_key(h, "as11_name");
    ok = ok && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    char txt[18];
    as11_addr_str(&p->saved, txt, sizeof(txt));
    if (ok) ESP_LOGI(TAG, "saved machine stored: %s (%s, type %u)", p->saved_name[0] ? p->saved_name : "<no name>",
                     txt, p->saved.type);
    else ESP_LOGE(TAG, "could not store the saved machine %s", txt);
}

/* The machine's serial, as its session reports it, once it is known or changes. */
static void machine_serial_save(const char *sn)
{
    if (!sn || !sn[0]) return;
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READWRITE, &h) != ESP_OK) return;
    char have[32] = "";
    size_t n = sizeof(have);
    if (nvs_get_str(h, "as11_sn", have, &n) != ESP_OK || strcmp(have, sn) != 0) {
        if (nvs_set_str(h, "as11_sn", sn) == ESP_OK && nvs_commit(h) == ESP_OK)
            ESP_LOGI(TAG, "saved machine's serial stored: %s", sn);
    }
    nvs_close(h);
}

void as11_ble_forget_machine(bool keys)
{
    pick_load();   /* the machine to hold off is the one in NVS */
    const bool had = as11_pick_forget_machine(&s_pick);
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "as11_addr");
        nvs_erase_key(h, "as11_name");
        nvs_erase_key(h, "as11_sn");
        if (keys) {
            nvs_erase_key(h, "as11_cid");
            nvs_erase_key(h, "as11_key");
        }
        nvs_commit(h);
        nvs_close(h);
    }
    s_last_error[0] = '\0';
    if (had) {
        char txt[18];
        as11_addr_str(&s_pick.avoid, txt, sizeof(txt));
        ESP_LOGW(TAG, "the saved machine %s (%s) was forgotten, keys %s: held off until a pairing or a reboot, "
                 "the next pairing takes another machine first",
                 s_pick.avoid_name[0] ? s_pick.avoid_name : "<no name>", txt, keys ? "cleared" : "kept");
    } else {
        ESP_LOGW(TAG, "forget: no machine was saved, keys %s", keys ? "cleared" : "kept");
    }
}

bool as11_ble_pairing_lost(void) { return s_pick.lost; }

int64_t as11_ble_lost_wait_ms(void)
{
    int64_t left = 0;
    as11_pick_lost_wait(&s_pick, esp_timer_get_time() / 1000, &left);
    return left;
}

uint8_t as11_ble_others_seen(void) { return as11_pick_others(&s_pick); }

bool as11_enabled_load(void)
{
    uint8_t v = 0;
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "as11_on", &v);
        nvs_close(h);
    }
    return v != 0;
}

void as11_enabled_save(bool on)
{
    nvs_handle_t h;
    if (nvs_open("miner", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "as11_on", on ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

/* ── the stack ── */

/* The stack is shared with the ring (ble_stack.c). This
 * module acquires it for the length of a job and releases it after; the
 * owner brings NimBLE up on the first acquire and down on the last release,
 * so a ring link held meanwhile is not touched. */
/* Separate blocks of at most ~4 KB each, so no 23 KB run has to be free. */
static bool buffers_take(void)
{
    if (s_reasm && s_json && s_tx && s_enc && s_reply && s_frag) return true;
    if (!s_reasm) s_reasm = malloc(sizeof(*s_reasm));
    if (!s_json)  s_json  = malloc(JSON_CAP);
    if (!s_tx)    s_tx    = malloc(TX_CAP);
    if (!s_enc)   s_enc   = malloc(ENC_CAP);
    if (!s_reply) s_reply = malloc(REPLY_CAP);
    if (!s_frag)  s_frag  = malloc(FRAG_CAP);
    if (s_reasm && s_json && s_tx && s_enc && s_reply && s_frag) {
        ESP_LOGI(TAG, "session buffers taken (free=%lu)", (unsigned long)esp_get_free_heap_size());
        return true;
    }
    ESP_LOGE(TAG, "no memory for the session buffers (free=%lu)", (unsigned long)esp_get_free_heap_size());
    return false;
}

/* The machine's respiratory events, from the BLE host's notification to the
 * machine task's next tick, which sends them up the UART. Static: a night has
 * a few dozen at most, and a miner that cannot send them for a while keeps
 * eight. */
#define RESP_EVENT_MAX   8
#define RESP_EVENT_LEN 192
static StaticQueue_t s_resp_q_buf;
static uint8_t       s_resp_q_store[RESP_EVENT_MAX * RESP_EVENT_LEN];
static QueueHandle_t s_resp_q;
static uint32_t      s_resp_dropped;

static void resp_event_put(const char *json)
{
    if (!s_resp_q) return;
    char item[RESP_EVENT_LEN] = {0};
    strncpy(item, json, sizeof(item) - 1);
    if (xQueueSend(s_resp_q, item, 0) != pdTRUE) {
        ++s_resp_dropped;
        ESP_LOGW(TAG, "respiratory event dropped, queue full (%lu dropped)", (unsigned long)s_resp_dropped);
    }
}

bool as11_ble_resp_event_take(char *out, size_t cap, size_t *len)
{
    if (!s_resp_q || !out || cap == 0) return false;
    char item[RESP_EVENT_LEN];
    if (xQueueReceive(s_resp_q, item, 0) != pdTRUE) return false;
    item[RESP_EVENT_LEN - 1] = '\0';
    strncpy(out, item, cap - 1);
    out[cap - 1] = '\0';
    if (len) *len = strlen(out);
    return true;
}

static bool stack_up(void)
{
    if (!s_evt) s_evt = xEventGroupCreate();
    if (!s_evt) return false;
    if (!s_resp_q)
        s_resp_q = xQueueCreateStatic(RESP_EVENT_MAX, RESP_EVENT_LEN, s_resp_q_store, &s_resp_q_buf);
    if (!buffers_take()) return false;
    xEventGroupClearBits(s_evt, EVT_ALL);
    s_connected = s_scanning = s_svc_found = false;
    s_disc_started = false;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_write_handle = s_notify_handle = s_cccd_handle = 0;
    s_pending_id = -1;
    s_spool_id = -1;
    s_encrypted = false;
    as11_reasm_reset(s_reasm);

    if (!ble_stack_acquire(BLE_USER_AS11)) return false;
    s_stack_running = true;
    return true;
}

static void stack_down(void)
{
    if (!s_stack_running) return;
    if (s_scanning) { ble_gap_disc_cancel(); s_scanning = false; }
    for (int i = 0; i < 20 && (ble_gap_conn_active() || ble_gap_disc_active()); i++)
        vTaskDelay(pdMS_TO_TICKS(50));
    ble_stack_master_give(BLE_USER_AS11);
    if (s_connected && s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        xEventGroupClearBits(s_evt, EVT_DISCONNECT);
        if (ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM) == 0)
            xEventGroupWaitBits(s_evt, EVT_DISCONNECT, pdTRUE, pdTRUE, pdMS_TO_TICKS(1500));
    }
    s_stack_running = false;
    s_connected = false;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    ble_stack_release(BLE_USER_AS11);
}

/* ── GATT discovery ── */

static int gap_event(struct ble_gap_event *event, void *arg);

/* Service discovery starts ONCE per connection, from whichever comes first:
 * our MTU exchange ending, the machine's own MTU exchange ending, or the
 * short wait in connect_ready(). The AirSense 11 starts its own MTU exchange
 * right after the connect, so ours may never get an answer and a discovery
 * that waited for it never began: two connects of 45 s each with nothing
 * after "exchange mtu" (a bench AirSense 11, 2026-10-17; SomnoTrace notes the
 * same quirk). */
static int svc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *service, void *arg);

static void start_discovery(void)
{
    if (s_disc_started || !s_connected) return;
    s_disc_started = true;
    int rc = ble_gattc_disc_svc_by_uuid(s_conn_handle, BLE_UUID16_DECLARE(AS11_SVC_UUID16),
                                        svc_disc_cb, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "service discovery would not start: %d", rc);
        xEventGroupSetBits(s_evt, EVT_FAIL);
    }
}

static int mtu_cb(uint16_t conn_handle, const struct ble_gatt_error *error, uint16_t mtu, void *arg)
{
    (void)conn_handle; (void)arg;
    ESP_LOGI(TAG, "MTU exchange ended: status %u, mtu %u", error ? error->status : 0, mtu);
    xEventGroupSetBits(s_evt, EVT_MTU_DONE);
    start_discovery();
    return 0;
}

static int cccd_write_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle; (void)attr; (void)arg;
    if (error->status != 0) {
        ESP_LOGE(TAG, "CCCD write failed: %u", error->status);
        xEventGroupSetBits(s_evt, EVT_FAIL);
        return 0;
    }
    ESP_LOGI(TAG, "notifications on");
    xEventGroupSetBits(s_evt, EVT_READY);
    return 0;
}

static int dsc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    (void)chr_val_handle; (void)arg;
    switch (error->status) {
    case 0:
        if (ble_uuid_cmp(&dsc->uuid.u, BLE_UUID16_DECLARE(BLE_GATT_DSC_CLT_CFG_UUID16)) == 0)
            s_cccd_handle = dsc->handle;
        return 0;
    case BLE_HS_EDONE: {
        if (!s_cccd_handle) { xEventGroupSetBits(s_evt, EVT_FAIL); return 0; }
        uint16_t en = 0x0001;
        if (ble_gattc_write_flat(conn_handle, s_cccd_handle, &en, sizeof(en), cccd_write_cb, NULL) != 0)
            xEventGroupSetBits(s_evt, EVT_FAIL);
        return 0;
    }
    default:
        xEventGroupSetBits(s_evt, EVT_FAIL);
        return 0;
    }
}

static int chr_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;
    switch (error->status) {
    case 0:
        if (ble_uuid_cmp(&chr->uuid.u, &WRITE_UUID.u) == 0)  s_write_handle  = chr->val_handle;
        if (ble_uuid_cmp(&chr->uuid.u, &NOTIFY_UUID.u) == 0) s_notify_handle = chr->val_handle;
        return 0;
    case BLE_HS_EDONE:
        if (!s_write_handle || !s_notify_handle) {
            ESP_LOGE(TAG, "characteristics not found (write=%u notify=%u)", s_write_handle, s_notify_handle);
            xEventGroupSetBits(s_evt, EVT_FAIL);
            return 0;
        }
        return ble_gattc_disc_all_dscs(conn_handle, s_notify_handle, s_svc_end, dsc_disc_cb, NULL);
    default:
        xEventGroupSetBits(s_evt, EVT_FAIL);
        return 0;
    }
}

static int svc_disc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;
    switch (error->status) {
    case 0:
        if (service) {
            s_svc_start = service->start_handle;
            s_svc_end   = service->end_handle;
            s_svc_found = true;
        }
        return 0;
    case BLE_HS_EDONE:
        if (!s_svc_found) {
            ESP_LOGE(TAG, "service 0xFD56 not found");
            xEventGroupSetBits(s_evt, EVT_FAIL);
            return 0;
        }
        return ble_gattc_disc_all_chrs(conn_handle, s_svc_start, s_svc_end, chr_disc_cb, NULL);
    default:
        xEventGroupSetBits(s_evt, EVT_FAIL);
        return 0;
    }
}

/* ── scanning: an AirSense advertises "ResMed <serial tail>" and 0xFD56 ── */

static bool adv_is_airsense(const struct ble_hs_adv_fields *f, char *name_out, size_t cap)
{
    bool svc = false;
    for (int i = 0; i < f->num_uuids16; i++)
        if (ble_uuid_u16(&f->uuids16[i].u) == AS11_SVC_UUID16) svc = true;
    bool named = f->name && f->name_len >= 7 && memcmp(f->name, "ResMed ", 7) == 0;
    if (name_out && cap) {
        size_t n = f->name ? f->name_len : 0;
        if (n > cap - 1) n = cap - 1;
        if (n) memcpy(name_out, f->name, n);
        name_out[n] = '\0';
    }
    return svc || named;
}

/* ── notifications ── */

static void on_message(const char *json);

static void on_frame(uint16_t type, const uint8_t *payload, size_t plen)
{
    const char *json;
    if (type & AS11_T_ENCRYPTED_BIT) {
        if (!s_encrypted) { ESP_LOGW(TAG, "encrypted frame before a session"); return; }
        size_t n = as11_cipher_decrypt(&s_cipher, payload, plen, s_json, JSON_CAP);
        if (!n) {
            ESP_LOGW(TAG, "undecodable frame (%u bytes)", (unsigned)plen);
            s_undecodable++;   /* AS11_REQ_END_UNDECODABLE */
            return;
        }
        json = (const char *)s_json;
    } else {
        if (plen >= JSON_CAP) return;
        memcpy(s_json, payload, plen);
        s_json[plen] = '\0';
        json = (const char *)s_json;
    }
    on_message(json);
}

static void on_notify(const uint8_t *data, size_t len)
{
    as11_reasm_feed(s_reasm, data, len);
    uint16_t type; const uint8_t *p; size_t plen;
    while (as11_reasm_next(s_reasm, &type, &p, &plen)) on_frame(type, p, plen);
}

static void on_spool_fragment(cJSON *params)
{
    cJSON *jid = cJSON_GetObjectItem(params, "spoolId");
    cJSON *jseq = cJSON_GetObjectItem(params, "seq");
    cJSON *jdata = cJSON_GetObjectItem(params, "data");
    cJSON *jst = cJSON_GetObjectItem(params, "status");
    if (!cJSON_IsNumber(jid) || (int)jid->valuedouble != s_spool_id || s_spool_id < 0) return;
    int seq = cJSON_IsNumber(jseq) ? (int)jseq->valuedouble : 0;
    const char *status = cJSON_IsString(jst) ? jst->valuestring : "";
    if (seq != s_spool_seq) {
        ESP_LOGW(TAG, "spool: fragment %d arrived, %d expected: a notification was lost", seq, s_spool_seq);
        s_req_end = AS11_REQ_END_SEQ_GAP;
        xEventGroupSetBits(s_evt, EVT_SPOOL_FAIL);
        return;
    }
    s_spool_seq++;
    size_t n = 0;
    if (cJSON_IsString(jdata) && jdata->valuestring[0]) {
        n = as11_base64_decode(jdata->valuestring, strlen(jdata->valuestring), s_frag, FRAG_CAP);
        if (n == 0 && jdata->valuestring[0] != '=') {
            ESP_LOGW(TAG, "spool: fragment %d does not decode", seq);
            s_req_end = AS11_REQ_END_UNDECODABLE;
            xEventGroupSetBits(s_evt, EVT_SPOOL_FAIL);
            return;
        }
    }
    if (n && !s_spool_aborted && s_chunk_cb) {
        if (!s_chunk_cb(s_frag, n, s_chunk_ctx)) {
            s_spool_aborted = true;
            xEventGroupSetBits(s_evt, EVT_SPOOL_FAIL);
            return;
        }
        s_spool_bytes += n;
    }
    const bool terminal = strncmp(status, "SPOOL_COMPLETE", 14) == 0 ||
                          strcmp(status, "ERROR_DATA_UNAVAILABLE") == 0;
    if (as11_pace_due(&s_pace, s_spool_seq, terminal)) {
        /* A window is in; the machine task asks for the next. Its status is
         * logged once a window: what the machine says when it stops at N is
         * the bench's to learn (no client used maxNotifications before). */
        ESP_LOGI(TAG, "spool: window in at fragment %d (status \"%s\")", s_spool_seq, status);
        xEventGroupSetBits(s_evt, EVT_SPOOL_MORE);
    }
    if (terminal) {
        ESP_LOGI(TAG, "spool complete: %d fragment(s), %u bytes (%s)", s_spool_seq,
                 (unsigned)s_spool_bytes, status);
        xEventGroupSetBits(s_evt, EVT_SPOOL_DONE);
    }
}

/* "2026-10-17T14:02:33.656Z" on the machine's clock -> UTC milliseconds. */
static int64_t iso_ms(const char *s)
{
    int y, mo, d, h, mi, sec, ms = 0;
    if (!s || sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d.%3d", &y, &mo, &d, &h, &mi, &sec, &ms) < 6) return 0;
    /* days from civil (Howard Hinnant), no timegm on this libc */
    y -= mo <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = era * 146097 + doe - 719468;
    return ((days * 86400 + h * 3600 + mi * 60 + sec) * 1000) + ms;
}

/* The channel a StreamData key names, 0 for one we do not keep. */
static int stream_channel_of(const char *key)
{
    if (strcmp(key, "PatientFlow") == 0)                    return AS11_CH_FLOW;
    if (strcmp(key, "MaskPressure") == 0)                   return AS11_CH_MASK_PRESSURE;
    if (strcmp(key, "MaskPressure-TwoSecond") == 0)         return AS11_CH_MASK_PRESS_2S;
    if (strcmp(key, "InspiratoryPressure-TwoSecond") == 0)  return AS11_CH_INSP_PRESS_2S;
    if (strcmp(key, "ExpiratoryPressure-TwoSecond") == 0)   return AS11_CH_EXP_PRESS_2S;
    if (strcmp(key, "Leak") == 0)                           return AS11_CH_LEAK;
    if (strcmp(key, "_RR2") == 0 || strcmp(key, "RespiratoryRate") == 0)   return AS11_CH_RESP_RATE;
    if (strcmp(key, "_TD2") == 0 || strcmp(key, "TidalVolume") == 0)       return AS11_CH_TIDAL_VOLUME;
    if (strcmp(key, "_MV2") == 0 || strcmp(key, "MinuteVentilation") == 0) return AS11_CH_MINUTE_VENT;
    if (strcmp(key, "SnoreIndex") == 0)                     return AS11_CH_SNORE;
    if (strcmp(key, "FlowLimitation") == 0)                 return AS11_CH_FLOW_LIMITATION;
    if (strcmp(key, "SpO2") == 0)                           return AS11_CH_SPO2;
    if (strcmp(key, "HeartRate") == 0)                      return AS11_CH_HEART_RATE;
    return 0;
}

bool as11_ble_is_streaming(void) { return s_streaming; }

static void hand_second(void)
{
    static uint8_t block[AS11_STREAM_BLOCK_MAX];
    /* The ring's latest reading, if fresh, into channels 12 and 13. */
    as11_second_apply_ring(&s_sec, esp_timer_get_time() / 1000);
    const size_t n = as11_second_encode(&s_sec, s_machine_serial, block, sizeof(block));
    if (n && s_second_cb) { s_second_cb(block, n, s_second_ctx); s_stream_seconds++; }
    as11_second_reset(&s_sec);
    /* The machine link's signal, on each second it streamed (the state). */
    int8_t rssi = 0;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE && ble_gap_conn_rssi(s_conn_handle, &rssi) == 0)
        s_link_rssi = rssi;
}

int8_t as11_ble_link_rssi(void) { return s_link_rssi; }
const char *as11_ble_machine_serial(void) { return s_machine_serial; }

/* StreamData {"startTime","intervalMs","data":[{"<id>":[v,v,v,v,v]},...]}:
 * the fast channels' samples, the slow channels' last non-null. */
static void on_stream_data(cJSON *params)
{
    if (!s_streaming) return;
    const cJSON *st  = cJSON_GetObjectItem(params, "startTime");
    const cJSON *iv  = cJSON_GetObjectItem(params, "intervalMs");
    const cJSON *arr = cJSON_GetObjectItem(params, "data");
    if (!cJSON_IsString(st) || !cJSON_IsArray(arr)) return;
    const int64_t start = iso_ms(st->valuestring);
    const int interval  = cJSON_IsNumber(iv) ? (int)iv->valuedouble : AS11_STREAM_INTERVAL_MS;
    float flow[8], press[8], slow[14];
    int nflow = 0, npress = 0;
    for (int i = 0; i < 8; i++) { flow[i] = NAN; press[i] = NAN; }
    for (int i = 0; i < 14; i++) slow[i] = NAN;
    cJSON *obj;
    cJSON_ArrayForEach(obj, arr) {
        cJSON *entry;
        cJSON_ArrayForEach(entry, obj) {
            if (!entry->string || !cJSON_IsArray(entry)) continue;
            const int ch = stream_channel_of(entry->string);
            if (!ch) continue;
            int k = 0;
            cJSON *v;
            cJSON_ArrayForEach(v, entry) {
                const float f = cJSON_IsNumber(v) ? (float)v->valuedouble : NAN;
                if (ch == AS11_CH_FLOW && k < 8)              { flow[k] = f; nflow = k + 1; }
                else if (ch == AS11_CH_MASK_PRESSURE && k < 8) { press[k] = f; npress = k + 1; }
                else if (!isnan(f))                            slow[ch] = f;
                k++;
            }
        }
    }
    s_stream_reports++;
    const int n = nflow > npress ? nflow : npress;
    if (n == 0 || start == 0) return;
    bool closed = false;
    bool full = as11_second_feed(&s_sec, start, interval, n, flow, press, slow, &closed);
    if (closed) {
        hand_second();
        full = as11_second_feed(&s_sec, start, interval, n, flow, press, slow, &closed);
    }
    if (full) hand_second();
}

/* EventNotification {"dataId":"FGState","events":[{"value":"Therapy",...}]} */
static void on_event(cJSON *params)
{
    const cJSON *id = cJSON_GetObjectItem(params, "dataId");
#ifdef CONFIG_AS11_EVENT_PROBE
    {
        char *t = cJSON_PrintUnformatted(params);
        if (t) { ESP_LOGW(TAG, "probe event: %.400s", t); cJSON_free(t); }
    }
#endif
    /* The machine's own scoring, live. Each event goes up as it is, one per
     * frame; the mule and hms-cpap read the names. */
    if (cJSON_IsString(id) && strcmp(id->valuestring, "TherapyEvents-RespiratoryEvents") == 0) {
        const cJSON *revs = cJSON_GetObjectItem(params, "events");
        const cJSON *rev;
        cJSON_ArrayForEach(rev, revs) {
            const cJSON *name = cJSON_GetObjectItem(rev, "event");
            const cJSON *at   = cJSON_GetObjectItem(rev, "reportTime");
            const cJSON *dur  = cJSON_GetObjectItem(rev, "durationSeconds");
            const cJSON *back = cJSON_GetObjectItem(rev, "backdateSeconds");
            /* seq counts every event the machine sent since boot, dropped
             * ones too: a gap upstream of the mule shows as a missing seq. */
            static uint32_t s_resp_seq;
            char line[RESP_EVENT_LEN];
            snprintf(line, sizeof(line),
                     "{\"seq\":%lu,\"event\":\"%.40s\",\"reportTime\":\"%.32s\",\"durationSeconds\":%d,\"backdateSeconds\":%d}",
                     (unsigned long)++s_resp_seq,
                     cJSON_IsString(name) ? name->valuestring : "",
                     cJSON_IsString(at) ? at->valuestring : "",
                     cJSON_IsNumber(dur) ? dur->valueint : -1,
                     cJSON_IsNumber(back) ? back->valueint : -1);
            ESP_LOGI(TAG, "respiratory event %s", line);
            resp_event_put(line);
        }
        return;
    }
    if (!cJSON_IsString(id) || strcmp(id->valuestring, "FGState") != 0) return;
    const cJSON *evs = cJSON_GetObjectItem(params, "events");
    const cJSON *ev;
    cJSON_ArrayForEach(ev, evs) {
        const cJSON *v = cJSON_GetObjectItem(ev, "value");
        if (!cJSON_IsString(v)) continue;
        s_fg_therapy = strcmp(v->valuestring, "Therapy") == 0;
        ESP_LOGI(TAG, "FGState %s", v->valuestring);
        xEventGroupSetBits(s_evt, EVT_FG_CHANGED);
    }
}

static void on_message(const char *json)
{
    cJSON *m = cJSON_Parse(json);
    if (!m) { ESP_LOGW(TAG, "not JSON: %.60s", json); return; }
    cJSON *id = cJSON_GetObjectItem(m, "id");
    cJSON *method = cJSON_GetObjectItem(m, "method");
    if (cJSON_IsString(method) && !id) {
        cJSON *params = cJSON_GetObjectItem(m, "params");
        if (strcmp(method->valuestring, "SpoolFragment") == 0 && params) on_spool_fragment(params);
        else if (strcmp(method->valuestring, "StreamData") == 0 && params) on_stream_data(params);
        else if (strcmp(method->valuestring, "EventNotification") == 0 && params) on_event(params);
        else if (strcmp(method->valuestring, "HeartBeat") != 0)
            ESP_LOGD(TAG, "notification %s", method->valuestring);
    } else if (cJSON_IsNumber(id) && (int)id->valuedouble == s_pending_id && !cJSON_IsString(method)) {
        strncpy(s_reply, json, REPLY_CAP - 1);
        s_reply[REPLY_CAP - 1] = '\0';
        xEventGroupSetBits(s_evt, EVT_REPLY);
    }
    cJSON_Delete(m);
}

/* ── GAP ── */

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields f;
        memset(&f, 0, sizeof(f));
        if (event->disc.length_data == 0 ||
            ble_hs_adv_parse_fields(&f, event->disc.data, event->disc.length_data) != 0)
            return 0;
        char name[32];
        if (!adv_is_airsense(&f, name, sizeof(name))) return 0;
        /* hms-cpap#108: only the paired machine. */
        {
            const as11_addr_t a = addr_of(&event->disc.addr);
            char txt[18];
            as11_addr_str(&a, txt, sizeof(txt));
            bool first = false;
            const as11_pick_verdict_t v = as11_pick_advert(&s_pick, &a, name, s_pairing_scan, &first);
            if (v == AS11_PICK_OTHER || v == AS11_PICK_FALLBACK) {
                if (first)
                    ESP_LOGW(TAG, "another ResMed machine is in range, %s (%s): only the paired one is used",
                             name, txt);
                if (v == AS11_PICK_FALLBACK && !s_have_fallback) {
                    /* A pairing, and the saved machine has not shown yet:
                     * this one is taken if it never does (a replaced
                     * machine can still be paired). */
                    s_fallback = event->disc.addr;
                    strncpy(s_fallback_name, name, sizeof(s_fallback_name) - 1);
                    s_fallback_name[sizeof(s_fallback_name) - 1] = '\0';
                    s_have_fallback = true;
                }
                return 0;
            }
            if (v == AS11_PICK_REFUSED) return 0;   /* said when it refused */
            static bool s_said_new_addr;   /* once per boot */
            if (s_pick.have_saved && memcmp(s_pick.saved.val, a.val, 6) != 0 && !s_said_new_addr) {
                s_said_new_addr = true;
                char was[18];
                as11_addr_str(&s_pick.saved, was, sizeof(was));
                ESP_LOGW(TAG, "the saved machine %s advertises from %s (type %u), saved as %s", name, txt,
                         a.type, was);
            }
        }
        ESP_LOGI(TAG, "found %s RSSI=%d", name[0] ? name : "<no name>", event->disc.rssi);
        if (s_scanning) { ble_gap_disc_cancel(); s_scanning = false; }
        s_peer = event->disc.addr;
        strncpy(s_peer_name, name, sizeof(s_peer_name) - 1);
        /* The master token taken for the scan carries over to the connect. */
        int rc = ble_gap_connect(ble_stack_own_addr_type(), &s_peer, CONNECT_MS, NULL, gap_event, NULL);
        if (rc != 0) {
            ESP_LOGE(TAG, "connect start failed: %d", rc);
            ble_stack_master_give(BLE_USER_AS11);
            xEventGroupSetBits(s_evt, EVT_FAIL);
        }
        return 0;
    }
    case BLE_GAP_EVENT_DISC_COMPLETE:
        s_scanning = false;
        if (!s_connected && !ble_gap_conn_active() && s_have_fallback) {
            /* hms-cpap#108: a pairing scan that never saw the saved machine
             * pairs the other one it saw (the person's code decides). */
            s_have_fallback = false;
            s_peer = s_fallback;
            strncpy(s_peer_name, s_fallback_name, sizeof(s_peer_name) - 1);
            s_peer_name[sizeof(s_peer_name) - 1] = '\0';
            ESP_LOGW(TAG, "the saved machine did not advertise: pairing %s instead", s_peer_name);
            if (ble_gap_connect(ble_stack_own_addr_type(), &s_peer, CONNECT_MS, NULL, gap_event, NULL) == 0)
                return 0;
            ESP_LOGE(TAG, "connect start failed");
        }
        if (!s_connected && !ble_gap_conn_active()) {
            ble_stack_master_give(BLE_USER_AS11);
            xEventGroupSetBits(s_evt, EVT_FAIL);
        }
        return 0;
    case BLE_GAP_EVENT_CONNECT:
        ble_stack_master_give(BLE_USER_AS11);
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_connected = true;
            as11_reasm_reset(s_reasm);
            ESP_LOGI(TAG, "connected to %s", s_peer_name);
            s_disc_started = false;
            ble_att_set_preferred_mtu(BLE_ATT_MTU_MAX);
            int rc = ble_gattc_exchange_mtu(s_conn_handle, mtu_cb, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "MTU exchange not ours to start (%d): discovery now", rc);
                start_discovery();
            }
            xEventGroupSetBits(s_evt, EVT_CONNECTED);
        } else {
            ESP_LOGE(TAG, "connect failed: %d", event->connect.status);
            xEventGroupSetBits(s_evt, EVT_FAIL);
        }
        return 0;
    case BLE_GAP_EVENT_MTU:
        if (event->mtu.conn_handle == s_conn_handle) {
            ESP_LOGI(TAG, "MTU %u", event->mtu.value);
            xEventGroupSetBits(s_evt, EVT_MTU_DONE);
            start_discovery();
        }
        return 0;
    case BLE_GAP_EVENT_NOTIFY_RX:
        if (event->notify_rx.om) {
            static uint8_t flat[512];
            uint16_t n = OS_MBUF_PKTLEN(event->notify_rx.om);
            if (n > sizeof(flat)) n = sizeof(flat);
            if (ble_hs_mbuf_to_flat(event->notify_rx.om, flat, n, NULL) == 0) on_notify(flat, n);
        }
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGW(TAG, "disconnected (reason=%d)", event->disconnect.reason);
        s_disc_reason = (uint16_t)event->disconnect.reason;
        s_connected = false;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        xEventGroupSetBits(s_evt, EVT_DISCONNECT | EVT_FAIL);
        return 0;
    default:
        return 0;
    }
}

/* ── the connection, start to ready ── */

static as11_result_t connect_ready(uint32_t scan_ms)
{
    struct ble_gap_disc_params p = {0};
    p.itvl = 0x80; p.window = 0x40; p.passive = 0; p.filter_duplicates = 1;
    xEventGroupClearBits(s_evt, EVT_READY | EVT_FAIL | EVT_DISCONNECT | EVT_CONNECTED | EVT_MTU_DONE);
    s_have_fallback = false;   /* hms-cpap#108: a fallback is this scan's only */
    /* One scan-or-connect at a time on the shared stack. The machine task
     * pauses the ring's search before a machine job, so this is a short wait
     * for a cancel to settle, not a queue behind a scan that never ends. */
    if (!ble_stack_master_take(BLE_USER_AS11, MASTER_WAIT_MS)) {
        note_error("radio busy with the ring");
        return AS11_ERR_NO_STACK;
    }
    int rc = ble_gap_disc(ble_stack_own_addr_type(), (int32_t)scan_ms, &p, gap_event, NULL);
    if (rc != 0) { ble_stack_master_give(BLE_USER_AS11); note_error("scan start failed"); return AS11_ERR_NO_STACK; }
    s_scanning = true;
    ESP_LOGI(TAG, "scanning %lu ms for an AirSense", (unsigned long)scan_ms);
    /* The scan and the connect; then at most MTU_WAIT_MS for an MTU exchange
     * to end before discovery starts regardless (see start_discovery). */
    EventBits_t b = xEventGroupWaitBits(s_evt, EVT_CONNECTED | EVT_READY | EVT_FAIL, pdFALSE, pdFALSE,
                                        pdMS_TO_TICKS(scan_ms + CONNECT_MS));
    if ((b & EVT_CONNECTED) && !(b & (EVT_READY | EVT_FAIL))) {
        b = xEventGroupWaitBits(s_evt, EVT_MTU_DONE | EVT_READY | EVT_FAIL, pdFALSE, pdFALSE,
                                pdMS_TO_TICKS(MTU_WAIT_MS));
        if (!(b & (EVT_READY | EVT_FAIL))) {
            if (!(b & EVT_MTU_DONE)) ESP_LOGW(TAG, "no MTU exchange ended in %d ms: discovery now", MTU_WAIT_MS);
            start_discovery();
            b = xEventGroupWaitBits(s_evt, EVT_READY | EVT_FAIL, pdFALSE, pdFALSE, pdMS_TO_TICKS(GATT_MS));
        }
    }
    xEventGroupClearBits(s_evt, EVT_READY | EVT_FAIL | EVT_CONNECTED | EVT_MTU_DONE);
    if (b & EVT_READY) return AS11_OK;
    if (!s_peer_name[0] && !s_connected) { note_error("machine not advertising"); return AS11_ERR_NOT_FOUND; }
    note_error("connect or discovery failed");
    return AS11_ERR_CONNECT;
}

/* ── JSON-RPC ── */

static int write_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                    struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle; (void)attr; (void)arg;
    if (error->status != 0) ESP_LOGW(TAG, "write failed: %u", error->status);
    xEventGroupSetBits(s_evt, EVT_WRITE_DONE);
    return 0;
}

static bool send_frame(const uint8_t *frame, size_t len)
{
    uint16_t mtu = ble_att_mtu(s_conn_handle);
    size_t max = mtu > 3 ? (size_t)mtu - 3 : 20;
    for (size_t sent = 0; sent < len; ) {
        size_t chunk = len - sent;
        if (chunk > max) chunk = max;
        xEventGroupClearBits(s_evt, EVT_WRITE_DONE);
        if (ble_gattc_write_flat(s_conn_handle, s_write_handle, frame + sent, chunk, write_cb, NULL) != 0)
            return false;
        EventBits_t b = xEventGroupWaitBits(s_evt, EVT_WRITE_DONE | EVT_DISCONNECT, pdTRUE, pdFALSE,
                                            pdMS_TO_TICKS(WRITE_MS));
        if (!(b & EVT_WRITE_DONE)) return false;
        sent += chunk;
    }
    return true;
}

/* Sends {"id","jsonrpc","method","params"} and waits for the reply with that
 * id. Returns the parsed reply (caller deletes) or NULL. `params` is a JSON
 * text ("[...]" or "{...}") or NULL. */
/* Send one call's text as it is and wait for the reply with its id, which is
 * then in s_reply (at most 4096 bytes, the FIG payload limit). false: it could
 * not be sent, or no reply came (a disconnect, or timeout_ms). */
static bool rpc_send_text(int id, const char *method, const char *text, size_t tlen,
                          bool encrypted, uint32_t timeout_ms)
{
    size_t flen = 0;
    if (encrypted) {
        uint8_t iv[16];
        esp_fill_random(iv, sizeof(iv));
        size_t n = as11_cipher_encrypt(&s_cipher, iv, (const uint8_t *)text, tlen, s_enc, ENC_CAP);
        if (n) flen = as11_fig_build(AS11_T_APP_ENC, s_enc, n, s_tx, TX_CAP);
    } else {
        flen = as11_fig_build(AS11_T_APP_PLAIN, (const uint8_t *)text, tlen, s_tx, TX_CAP);
    }
    ESP_LOGD(TAG, "-> %s (%u bytes%s)", method, (unsigned)tlen, encrypted ? ", encrypted" : "");
    if (!flen) return false;

    s_pending_id = id;
    xEventGroupClearBits(s_evt, EVT_REPLY);
    if (!send_frame(s_tx, flen)) { s_pending_id = -1; return false; }
    EventBits_t b = xEventGroupWaitBits(s_evt, EVT_REPLY | EVT_DISCONNECT, pdTRUE, pdFALSE,
                                        pdMS_TO_TICKS(timeout_ms));
    s_pending_id = -1;
    if (!(b & EVT_REPLY)) {
        ESP_LOGW(TAG, "%s: no reply in %lu ms", method, (unsigned long)timeout_ms);
        return false;
    }
    return true;
}

static cJSON *rpc_call(int id, const char *method, const char *params_json, const char *version,
                       bool encrypted, uint32_t timeout_ms)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "id", id);
    cJSON_AddStringToObject(m, "jsonrpc", version);
    cJSON_AddStringToObject(m, "method", method);
    if (params_json) {
        cJSON *p = cJSON_Parse(params_json);
        if (p) cJSON_AddItemToObject(m, "params", p);
    }
    char *text = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    if (!text) return NULL;
    const bool got = rpc_send_text(id, method, text, strlen(text), encrypted, timeout_ms);
    cJSON_free(text);
    return got ? cJSON_Parse(s_reply) : NULL;
}

/* The reply's "result", or NULL with *err_code set from "error". */
static cJSON *rpc_result(cJSON *reply, int *err_code)
{
    *err_code = 0;
    if (!reply) return NULL;
    cJSON *err = cJSON_GetObjectItem(reply, "error");
    if (err) {
        cJSON *code = cJSON_GetObjectItem(err, "code");
        cJSON *msg  = cJSON_GetObjectItem(err, "message");
        *err_code = cJSON_IsNumber(code) ? (int)code->valuedouble : -1;
        ESP_LOGW(TAG, "rpc error %d %s", *err_code, cJSON_IsString(msg) ? msg->valuestring : "");
        return NULL;
    }
    return cJSON_GetObjectItem(reply, "result");
}

#ifdef CONFIG_AS11_EVENT_PROBE
/* BENCH ONLY (Kconfig AS11_EVENT_PROBE). Does the machine report apneas and
 * hypopneas over Bluetooth? The protocol's own list of event ids ends in an
 * ellipsis, and SubscribeEvent flags each id it is given as valid or not, so
 * the machine itself is asked. A spool by a name that does not exist shows
 * whether its error names the real ones. Read-only methods only; the raw
 * replies are logged whole, in slices, for a person to read. */
static void probe_log_reply(const char *what)
{
    const size_t n = strlen(s_reply);
    ESP_LOGW(TAG, "probe %s: %u bytes", what, (unsigned)n);
    for (size_t at = 0; at < n; at += 200)
        ESP_LOGW(TAG, "probe %s [%u] %.200s", what, (unsigned)at, s_reply + at);
}

/* The myAir app's own spool list (its SpoolAddress, 15 logs) names
 * `TherapyEvents`, addressed like `Summary`; the app never pulls it over
 * Bluetooth, and the published protocol does not list it. Pulled here from
 * 2026-10-17 and dumped as hex for decoding against a labelled night. */
static size_t s_probe_at;   /* bytes dumped so far of the current spool */

static bool probe_hex_chunk(const uint8_t *data, size_t len, void *ctx)
{
    (void)ctx;
    const size_t s_at = s_probe_at;
    for (size_t i = 0; i < len; i += 48) {
        char line[48 * 2 + 1];
        size_t n = len - i < 48 ? len - i : 48;
        for (size_t k = 0; k < n; k++) snprintf(line + k * 2, 3, "%02x", data[i + k]);
        ESP_LOGW(TAG, "probe TE %06u %s", (unsigned)(s_at + i), line);
    }
    s_probe_at += len;
    return true;
}

static void probe_therapy_events(void)
{
    char params[160];
    snprintf(params, sizeof(params),
             "{\"maxSpoolSize\":%d,\"spoolAddress\":{\"TherapyEvents\":"
             "{\"fromDateTime\":\"2026-10-17T00:00:00.000Z\"}}}", MAX_SPOOL);
    cJSON *rep = rpc_call(s_next_id++, "StartSpool", params, "1.0", true, CALL_MS);
    if (rep) probe_log_reply("StartSpool TherapyEvents");
    int ec = 0;
    cJSON *res = rpc_result(rep, &ec);
    cJSON *jid = res ? cJSON_GetObjectItem(res, "spoolId") : NULL;
    const int spool_id = cJSON_IsNumber(jid) ? (int)jid->valuedouble : -1;
    cJSON_Delete(rep);
    if (spool_id < 0) { ESP_LOGW(TAG, "probe TherapyEvents: no spool (%d)", ec); return; }

    s_spool_id = spool_id; s_spool_seq = 0; s_spool_bytes = 0; s_spool_aborted = false;
    s_probe_at = 0;
    s_chunk_cb = probe_hex_chunk; s_chunk_ctx = NULL;
    xEventGroupClearBits(s_evt, EVT_SPOOL_DONE | EVT_SPOOL_FAIL);
    snprintf(params, sizeof(params),
             "{\"maxFragmentSize\":%d,\"maxNotifications\":0,\"spoolId\":%d}", FRAG_SIZE, spool_id);
    rep = rpc_call(s_next_id++, "PullSpoolFragments", params, "1.0", true, CALL_MS);
    const bool accepted = rpc_result(rep, &ec) != NULL;
    cJSON_Delete(rep);
    if (accepted) {
        for (;;) {
            const int before = s_spool_seq;
            EventBits_t b = xEventGroupWaitBits(s_evt, EVT_SPOOL_DONE | EVT_SPOOL_FAIL | EVT_DISCONNECT,
                                                pdTRUE, pdFALSE, pdMS_TO_TICKS(FRAG_IDLE_MS));
            if (b & (EVT_SPOOL_DONE | EVT_SPOOL_FAIL | EVT_DISCONNECT)) break;
            if (s_spool_seq == before) break;
        }
    }
    ESP_LOGW(TAG, "probe TherapyEvents: spool %d, %s, %u bytes", spool_id,
             accepted ? "pulled" : "pull refused", (unsigned)s_spool_bytes);
    s_spool_id = -1;
    s_chunk_cb = NULL;
}

static void probe_events_and_logs(void)
{
    /* One call, FGState included: each SubscribeEvent REPLACES the set (unit
     * 94, 2026-10-18: after nine calls of 4 the machine sent no FGState in a
     * running session). The valid ids came from the 35-id sweep; more than ~4
     * in one call answers TooManySignalsRequested (-11002). */
    static const char *const kIds[] = {
        "FGState", "RespiratoryEvent", "FlowLimitation", "Leak",
    };
    const size_t total = sizeof(kIds) / sizeof(kIds[0]);
    for (size_t at = 0; at < total; at += 4) {
        char params[256];
        size_t used = (size_t)snprintf(params, sizeof(params), "{\"dataIds\":[");
        for (size_t i = at; i < at + 4 && i < total; i++)
            used += (size_t)snprintf(params + used, sizeof(params) - used, "%s\"%s\"",
                                     i > at ? "," : "", kIds[i]);
        snprintf(params + used, sizeof(params) - used, "]}");
        ESP_LOGW(TAG, "probe asking %s", params);
        cJSON *rep = rpc_call(s_next_id++, "SubscribeEvent", params, "1.0", true, CALL_MS);
        if (rep) probe_log_reply("SubscribeEvent");
        else ESP_LOGW(TAG, "probe SubscribeEvent: no reply");
        cJSON_Delete(rep);
    }
}
#endif

static const char *str_of(cJSON *obj, const char *key)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

#define VERIFICATION_FAILURE (-11005)

/* ── pairing ── */

/* The exchange held open between start and confirm: the SRP state, the
 * machine's public key and salt as it sent them, and the hex texts built from
 * them. One at a time, in the machine task. On the heap only while a pairing is open
 * (about 2.9 KB), wiped before it is freed: the SRP state holds the secret. */
typedef struct {
    as11_srp_t srp;
    char       server_pk[2 * AS11_SRP_N_BYTES + 1];
    char       salt[128];
    char       ahex[2 * AS11_SRP_N_BYTES + 1];
    char       params[2 * AS11_SRP_N_BYTES + 32];
} pair_state_t;

static pair_state_t *s_pair;
static bool          s_pair_pending;

static void pair_free(void)
{
    if (!s_pair) return;
    memset(s_pair, 0, sizeof(*s_pair));
    free(s_pair);
    s_pair = NULL;
}

bool as11_ble_pair_pending(void) { return s_pair_pending; }

void as11_ble_pair_cancel(void)
{
    if (!s_pair_pending) return;
    ESP_LOGW(TAG, "pairing cancelled with the exchange open");
    s_pair_pending = false;
    pair_free();
    stack_down();
}

as11_result_t as11_ble_pair_start(uint32_t scan_ms)
{
    s_last_error[0] = '\0';
    if (s_pair_pending) as11_ble_pair_cancel();
    if (!as11_enabled_load()) { note_error("Bluetooth mode is off"); return AS11_ERR_DISABLED; }
    if (!stack_up()) { stack_down(); note_error("bluetooth stack failed"); return AS11_ERR_NO_STACK; }
    /* hms-cpap#108: the saved machine first, another only if it never shows;
     * a machine that refused the old keys may be the one being paired. */
    pick_load();
    s_pairing_scan = true;
    as11_result_t r = connect_ready(scan_ms);
    s_pairing_scan = false;
    if (r != AS11_OK) { stack_down(); return r; }
    s_pair = calloc(1, sizeof(*s_pair));
    if (!s_pair) { stack_down(); note_error("no memory for the key exchange"); return AS11_ERR_PROTOCOL; }

    /* SRP: A from fresh randomness. The exponentiation runs here, in the machine task. */
    uint8_t a[32];
    esp_fill_random(a, sizeof(a));
    if (!as11_srp_start(&s_pair->srp, a)) { stack_down(); pair_free(); note_error("srp failed"); return AS11_ERR_PROTOCOL; }
    as11_hex_encode(s_pair->srp.A, AS11_SRP_N_BYTES, s_pair->ahex);
    snprintf(s_pair->params, sizeof(s_pair->params), "{\"clientPk\":\"%s\"}", s_pair->ahex);

    int ec = 0;
    cJSON *rep = rpc_call(1, "StartKeyExchange", s_pair->params, "2.0", false, CALL_MS);
    cJSON *res = rpc_result(rep, &ec);
    const char *server_pk = res ? str_of(res, "serverPk") : NULL;
    const char *salt      = res ? str_of(res, "salt") : NULL;
    bool ok = server_pk && salt && strlen(server_pk) < sizeof(s_pair->server_pk) &&
              strlen(salt) < sizeof(s_pair->salt);
    if (ok) {
        strcpy(s_pair->server_pk, server_pk);
        strcpy(s_pair->salt, salt);
    }
    cJSON_Delete(rep);
    if (!ok) {
        stack_down();
        pair_free();
        note_error(ec ? "machine refused the key exchange" : "key exchange failed");
        return ec ? AS11_ERR_VERIFY : AS11_ERR_PROTOCOL;
    }
    /* The machine's screen shows the code from here. The connection stays. */
    s_pair_pending = true;
#if AS11_BENCH_TRACE
    {   /* BENCH ONLY: the exchange's values, to replay them through the
         * reference client offline. Never in a release: a is the secret. */
        static char ahex2[2 * 32 + 1];
        as11_hex_encode(s_pair->srp.a, 32, ahex2);
        ESP_LOGW(TAG, "TRACE a=%s", ahex2);
        ESP_LOGW(TAG, "TRACE A=%s", s_pair->ahex);
        ESP_LOGW(TAG, "TRACE serverPk=%s", s_pair->server_pk);
        ESP_LOGW(TAG, "TRACE salt=%s", s_pair->salt);
    }
#endif
    ESP_LOGI(TAG, "key exchange open with %s: the machine shows the code now", s_peer_name);
    return AS11_WAIT_CODE;
}

as11_result_t as11_ble_pair_confirm(const char *code, as11_creds_t *out)
{
    s_last_error[0] = '\0';
    if (!s_pair_pending) { note_error("no key exchange open: start pairing first"); return AS11_ERR_PROTOCOL; }
    if (!code || !code[0]) { as11_ble_pair_cancel(); note_error("no code"); return AS11_ERR_PROTOCOL; }
    if (!s_connected) {
        as11_ble_pair_cancel();
        note_error("the machine disconnected before the code came");
        return AS11_ERR_CONNECT;
    }

    char m1[65];
    bool ok = as11_srp_challenge(&s_pair->srp, s_pair->server_pk, s_pair->salt, code, m1);
    as11_result_t r = AS11_OK;
    int ec = 0;
    cJSON *rep = NULL;
    cJSON *res = NULL;
    if (!ok) {
        note_error("key exchange failed");
        r = AS11_ERR_PROTOCOL;
    } else {
        snprintf(s_pair->params, sizeof(s_pair->params), "{\"clientConfirmation\":\"%s\"}", m1);
#if AS11_BENCH_TRACE
        ESP_LOGW(TAG, "TRACE code=%s M1=%s connected=%d", code, m1, (int)s_connected);
#endif
        rep = rpc_call(1, "ConfirmKeyExchange", s_pair->params, "2.0", false, CALL_MS);
        res = rpc_result(rep, &ec);
    }
    if (r != AS11_OK) {
        /* nothing to confirm */
    } else
    {
        const char *client_id = res ? str_of(res, "clientId") : NULL;
        const char *m2        = res ? str_of(res, "serverConfirmation") : NULL;
        const char *nonce     = res ? str_of(res, "nonce") : NULL;
        if (!res) {
            note_error(ec ? "machine refused the code" : "no answer to the confirmation");
            r = ec ? AS11_ERR_VERIFY : AS11_ERR_PROTOCOL;
        } else if (!client_id || !m2 || !nonce || strlen(client_id) >= sizeof(out->client_id)) {
            note_error("confirmation reply malformed");
            r = AS11_ERR_PROTOCOL;
        } else if (!as11_srp_verify(&s_pair->srp, m2)) {
            note_error("machine's proof did not verify");
            r = AS11_ERR_VERIFY;
        } else {
            memset(out, 0, sizeof(*out));
            strncpy(out->client_id, client_id, sizeof(out->client_id) - 1);
            memcpy(out->key, s_pair->srp.K, 32);
            out->valid = true;
            if (!as11_creds_save(out)) { note_error("could not save the pairing"); r = AS11_ERR_PROTOCOL; }
            else {
                ESP_LOGI(TAG, "paired with %s as %s", s_peer_name, out->client_id);
                /* hms-cpap#108: this machine is the saved one from now on. */
                const as11_addr_t a = addr_of(&s_peer);
                as11_pick_paired(&s_pick, &a, s_peer_name);
                machine_save(&s_pick);
            }
        }
    }
    cJSON_Delete(rep);
    s_pair_pending = false;
    pair_free();
    stack_down();
    return r;
}

as11_result_t as11_ble_pair(const char *code, uint32_t scan_ms, as11_creds_t *out)
{
    as11_result_t r = as11_ble_pair_start(scan_ms);
    if (r != AS11_WAIT_CODE) return r;
    return as11_ble_pair_confirm(code, out);
}

/* ── the session with saved credentials ── */

static as11_result_t open_session(const as11_creds_t *c)
{
    char params[96];
    snprintf(params, sizeof(params), "{\"clientId\":\"%s\"}", c->client_id);
    int ec = 0;
    cJSON *rep = rpc_call(1, "RequestSession", params, "2.0", false, CALL_MS);
    cJSON *res = rpc_result(rep, &ec);
    const char *challenge = res ? str_of(res, "challenge") : NULL;
    const char *nonce     = res ? str_of(res, "nonce") : NULL;
    char response[65];
    uint8_t nonce_b[64];
    size_t nonce_n = 0;
    bool ok = challenge && nonce && as11_challenge_response(c->key, challenge, response) &&
              as11_hex_decode(nonce, nonce_b, sizeof(nonce_b), &nonce_n);
    cJSON_Delete(rep);
    if (!ok) {
        if (ec == VERIFICATION_FAILURE) { note_error("machine no longer knows this pairing"); return AS11_ERR_VERIFY; }
        note_error(ec ? "machine refused the session" : "no answer to the session request");
        return ec ? AS11_ERR_VERIFY : AS11_ERR_PROTOCOL;
    }
    snprintf(params, sizeof(params), "{\"response\":\"%s\"}", response);
    rep = rpc_call(1, "CheckSessionIntegrity", params, "2.0", false, CALL_MS);
    res = rpc_result(rep, &ec);
    cJSON *conf = res ? cJSON_GetObjectItem(res, "confirmation") : NULL;
    ok = conf && cJSON_IsTrue(conf);
    cJSON_Delete(rep);
    if (!ok) {
        note_error(res ? "session integrity refused" : "no answer to the integrity check");
        return res ? AS11_ERR_VERIFY : AS11_ERR_PROTOCOL;
    }
    as11_cipher_init(&s_cipher, c->key, nonce_b, nonce_n);
    s_encrypted = true;
    s_next_id = 2;
    return AS11_OK;
}

/* hms-cpap#108: the link down with the stack kept up, for the next machine. */
static void link_drop(void)
{
    if (s_connected && s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        xEventGroupClearBits(s_evt, EVT_DISCONNECT);
        if (ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM) == 0)
            xEventGroupWaitBits(s_evt, EVT_DISCONNECT, pdTRUE, pdTRUE, pdMS_TO_TICKS(1500));
    }
    s_connected = false;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_encrypted = false;
    s_svc_found = false;
    s_disc_started = false;
    s_write_handle = s_notify_handle = s_cccd_handle = 0;
    as11_reasm_reset(s_reasm);
}

/* Short enough for any status line to carry whole. */
static const char *const LOST_TEXT = "paired machine lost the pairing: pair again";

/* hms-cpap#108: a lost pairing cooling down answers at once, without the radio. */
static bool lost_refuse(void)
{
    int64_t left = 0;
    if (!as11_pick_lost_wait(&s_pick, esp_timer_get_time() / 1000, &left)) return false;
    note_error(LOST_TEXT);
    static int64_t s_said_at;   /* said at most every 10 minutes, not on every 30 s turn */
    const int64_t now = esp_timer_get_time();
    if (!s_said_at || now - s_said_at > 10LL * 60 * 1000000) {
        s_said_at = now;
        ESP_LOGW(TAG, "%s; asked again in %lld min", LOST_TEXT, (long long)(left / 60000));
    }
    return true;
}

/* hms-cpap#108: connect and open the session with the saved keys, only with
 * the paired machine. With none saved yet (keys and no saved machine), a machine
 * that refuses the keys is passed over for the boot and the scan goes on; the
 * first one that opens a session is saved. The saved machine refusing is a
 * lost pairing (as11_pick.h). The stack is up on entry and on return. */
static as11_result_t connect_session(const as11_creds_t *creds, uint32_t scan_ms)
{
    for (int refusals = 0;;) {
        as11_result_t r = connect_ready(scan_ms);
        if (r != AS11_OK) return r;
        r = open_session(creds);
        const as11_addr_t a = addr_of(&s_peer);
        char txt[18];
        as11_addr_str(&a, txt, sizeof(txt));
        if (r == AS11_ERR_VERIFY) {
            if (as11_pick_refused(&s_pick, &a, s_peer_name, esp_timer_get_time() / 1000) == AS11_REFUSAL_LOST) {
                ESP_LOGE(TAG, "the paired machine %s (%s) refused the pairing (%s): reported, not asked again for %lld h",
                         s_peer_name, txt, s_last_error, (long long)(AS11_PICK_LOST_COOLDOWN_MS / 3600000));
                note_error(LOST_TEXT);
                return r;
            }
            ESP_LOGW(TAG, "%s (%s) refused the pairing (%s): another machine, passed over until reboot",
                     s_peer_name[0] ? s_peer_name : "<no name>", txt, s_last_error);
            link_drop();
            if (++refusals >= MAX_REFUSALS_PER_JOB) {
                note_error("other machines refused the pairing");
                return r;
            }
            continue;
        }
        if (r == AS11_OK && as11_pick_adopt(&s_pick, &a, s_peer_name)) {
            ESP_LOGW(TAG, "%s (%s, type %u) opened a session with this pairing: it is the saved machine now, "
                     "other ResMed machines are passed over", s_peer_name[0] ? s_peer_name : "<no name>", txt, a.type);
            machine_save(&s_pick);
        }
        return r;
    }
}

/* How a call that got no reply ended. */
static uint8_t req_end_no_reply(uint32_t undecodable_before)
{
    if (!s_connected) return AS11_REQ_END_DISCONNECTED;
    if (s_undecodable != undecodable_before) return AS11_REQ_END_UNDECODABLE;
    return AS11_REQ_END_NO_REPLY;
}

/* The fragments of spool s_spool_id, pulled in windows of AS11_SPOOL_WINDOW:
 * one PullSpoolFragments per window, the next once the window is in
 * (EVT_SPOOL_MORE from on_spool_fragment). The ends are the ones an unpaced
 * loop has, and no new bound: the per-call CALL_MS and the fragment silence
 * FRAG_IDLE_MS. *end is how it ended (as11_pull.h); *hci and *rpc the
 * disconnect's reason and the reply's error code. A pull after the first that
 * the machine refuses ends the pacing, not the page: the fragments it still
 * sends are taken unpaced. */
static as11_result_t spool_pump(int spool_id, uint8_t *end, uint16_t *hci, int32_t *rpc)
{
    char text[200];
    as11_pace_begin(&s_pace, AS11_SPOOL_WINDOW);   /* before the pull: fragments may follow its reply at once */
    s_req_end = AS11_REQ_END_SEQ_GAP;              /* what a FAIL means unless a fragment says otherwise */
    xEventGroupClearBits(s_evt, EVT_SPOOL_DONE | EVT_SPOOL_FAIL | EVT_SPOOL_MORE);
    unsigned pulls = 0;
    bool ask = true;
    for (;;) {
        if (ask) {
            ask = false;
            const int id = s_next_id++;
            const size_t tl = as11_req_compose_pull(id, spool_id, s_pace.n, text, sizeof(text));
            const uint32_t undec = s_undecodable;
            if (!rpc_send_text(id, AS11_REQ_METHOD_PULL, text, tl, true, CALL_MS)) {
                if (xEventGroupGetBits(s_evt) & EVT_SPOOL_DONE) { *end = AS11_REQ_END_DONE; break; }
                *end = req_end_no_reply(undec);
                if (*end == AS11_REQ_END_DISCONNECTED) *hci = s_disc_reason;
                note_error(*end == AS11_REQ_END_DISCONNECTED ? "machine disconnected mid-spool"
                           : pulls ? "no answer to the next pull" : "no answer to the pull");
                return pulls ? AS11_ERR_SPOOL : AS11_ERR_PROTOCOL;
            }
            int32_t code = 0;
            if (as11_req_reply_error(s_reply, &code)) {
                if (pulls == 0) {
                    *end = AS11_REQ_END_RPC_ERROR;
                    *rpc = code;
                    note_error("machine refused the pull");
                    return AS11_ERR_PROTOCOL;
                }
                ESP_LOGW(TAG, "spool: the machine refused pull %u (%ld): unpaced from fragment %d",
                         pulls + 1, (long)code, s_spool_seq);
                as11_pace_begin(&s_pace, 0);
            }
            pulls++;
        }
        const int before = s_spool_seq;
        const EventBits_t b = xEventGroupWaitBits(s_evt,
                                                  EVT_SPOOL_DONE | EVT_SPOOL_FAIL | EVT_DISCONNECT | EVT_SPOOL_MORE,
                                                  pdTRUE, pdFALSE, pdMS_TO_TICKS(FRAG_IDLE_MS));
        if (b & EVT_SPOOL_DONE) { *end = AS11_REQ_END_DONE; break; }
        if (b & (EVT_SPOOL_FAIL | EVT_DISCONNECT) || !s_connected) {
            if (s_spool_aborted) {
                note_error("stream aborted by the consumer");
                *end = AS11_REQ_END_DISCONNECTED;
                return AS11_ERR_ABORTED;
            }
            if ((b & EVT_DISCONNECT) || !s_connected) {
                note_error("machine disconnected mid-spool");
                *end = AS11_REQ_END_DISCONNECTED;
                *hci = s_disc_reason;
                return AS11_ERR_SPOOL;
            }
            *end = s_req_end;
            note_error(s_req_end == AS11_REQ_END_UNDECODABLE ? "a fragment did not decode" : "a fragment was lost");
            return AS11_ERR_SPOOL;
        }
        if (b & EVT_SPOOL_MORE) { ask = true; continue; }
        if (s_spool_seq == before) {
            note_error("spool stalled");
            *end = AS11_REQ_END_SPOOL_SILENT;
            return AS11_ERR_SPOOL;
        }
    }
    ESP_LOGI(TAG, "spool %d: %d fragment(s) in %u pull(s) of %d", spool_id, s_spool_seq, pulls, AS11_SPOOL_WINDOW);
    return AS11_OK;
}

as11_result_t as11_ble_pull(uint8_t kind, const char *from, uint32_t scan_ms,
                            as11_open_cb_t open_cb, as11_chunk_cb_t chunk_cb,
                            void *ctx, size_t *out_len)
{
    s_last_error[0] = '\0';
    if (out_len) *out_len = 0;
    if (!as11_enabled_load()) { note_error("Bluetooth mode is off"); return AS11_ERR_DISABLED; }
    as11_creds_t creds;
    if (!as11_creds_load(&creds)) { note_error("not paired with the machine yet"); return AS11_ERR_NOT_PAIRED; }
    pick_load();
    if (lost_refuse()) return AS11_ERR_VERIFY;
    if (!stack_up()) { stack_down(); note_error("bluetooth stack failed"); return AS11_ERR_NO_STACK; }
    as11_result_t r = connect_session(&creds, scan_ms);
    if (r != AS11_OK) { stack_down(); return r; }

    /* The machine's identity is one Get, answered with
     * its result object as the machine sent it (cJSON keeps the order), which
     * is what the card's Identification.json holds under "FlowGenerator". */
    if (kind == AS11_PULL_IDENTIFICATION) {
        int gec = 0;
        cJSON *grep = rpc_call(s_next_id++, "Get", "[\"IdentificationProfiles\"]", "1.0", true,
                               CALL_MS);
        cJSON *gres = rpc_result(grep, &gec);
        char *text = (gres && cJSON_GetObjectItem(gres, "IdentificationProfiles"))
                         ? cJSON_PrintUnformatted(gres) : NULL;
        cJSON_Delete(grep);
        r = AS11_ERR_PROTOCOL;
        if (text) {
            const size_t n = strlen(text);
            if (open_cb) open_cb(ctx);
            if (chunk_cb((const uint8_t *)text, n, ctx)) r = AS11_OK;
            if (out_len) *out_len = n;
            cJSON_free(text);
        } else {
            note_error(gec ? "machine refused the identity" : "no answer to Get");
        }
        stack_down();
        return r;
    }
    /* The settings history is a spool like the Summary, by another name. */
    const char *spool = kind == AS11_PULL_SETTINGS ? "SettingProfilesCollection" : "Summary";

    /* StartSpool: the Summary (or the settings history) from `from` at midnight UTC. */
    char params[160];
    snprintf(params, sizeof(params),
             "{\"maxSpoolSize\":%d,\"spoolAddress\":{\"%s\":{\"fromDateTime\":\"%.10sT00:00:00.000Z\"}}}",
             MAX_SPOOL, spool, from);
    int ec = 0;
    cJSON *rep = rpc_call(s_next_id++, "StartSpool", params, "1.0", true, CALL_MS);
    cJSON *res = rpc_result(rep, &ec);
    cJSON *jid = res ? cJSON_GetObjectItem(res, "spoolId") : NULL;
    int spool_id = cJSON_IsNumber(jid) ? (int)jid->valuedouble : -1;
    cJSON_Delete(rep);
    if (spool_id < 0) {
        stack_down();
        note_error(ec ? "machine refused the spool" : "no answer to StartSpool");
        return AS11_ERR_PROTOCOL;
    }

    s_spool_id = spool_id;
    s_spool_seq = 0;
    s_spool_bytes = 0;
    s_spool_aborted = false;
    s_chunk_cb = chunk_cb;
    s_chunk_ctx = ctx;
    if (open_cb) open_cb(ctx);

    /* In windows (spool_pump). */
    uint8_t end = 0;
    uint16_t hci = 0;
    int32_t rpc = 0;
    r = spool_pump(spool_id, &end, &hci, &rpc);
    if (out_len) *out_len = s_spool_bytes;
    s_spool_id = -1;
    s_chunk_cb = NULL;
    stack_down();
    return r;
}

/* ── the live stream ── */

#define STREAM_IDS "[\"_RFL\",\"_MKP\",\"_MKF\",\"_MKI\",\"_MKE\",\"_LKF\",\"_RR2\",\"_TD2\",\"_MV2\"," \
                   "\"_SNI\",\"_FFL\",\"_HRT\",\"_SAO\"]"

as11_result_t as11_ble_stream(uint32_t scan_ms, as11_second_cb_t second_cb, as11_tick_cb_t tick,
                              void *ctx, volatile bool *stop, uint32_t *out_seconds)
{
    s_last_error[0] = '\0';
    if (out_seconds) *out_seconds = 0;
    if (!as11_enabled_load()) { note_error("Bluetooth mode is off"); return AS11_ERR_DISABLED; }
    as11_creds_t creds;
    if (!as11_creds_load(&creds)) { note_error("not paired with the machine yet"); return AS11_ERR_NOT_PAIRED; }
    pick_load();
    if (lost_refuse()) return AS11_ERR_VERIFY;
    if (!stack_up()) { stack_down(); note_error("bluetooth stack failed"); return AS11_ERR_NO_STACK; }
    as11_result_t r = connect_session(&creds, scan_ms);
    if (r != AS11_OK) { stack_down(); return r; }

    /* The serial once per connection: it names the night's files (SRN=). */
    int ec = 0;
    cJSON *rep = rpc_call(s_next_id++, "Get", "[\"SerialNumber\",\"FGState\"]", "1.0", true, CALL_MS);
    cJSON *res = rpc_result(rep, &ec);
    const char *sn = res ? str_of(res, "SerialNumber") : NULL;
    const char *fg = res ? str_of(res, "FGState") : NULL;
    if (sn) strncpy(s_machine_serial, sn, sizeof(s_machine_serial) - 1);
    machine_serial_save(sn);   /* hms-cpap#108: the saved machine's serial */
    s_fg_therapy = fg && strcmp(fg, "Therapy") == 0;
    cJSON_Delete(rep);

    /* One call: a SubscribeEvent REPLACES the set. The compound
     * respiratory id is the one the machine fires live; the bare
     * "RespiratoryEvent" only repeats its last value. */
    rep = rpc_call(s_next_id++, "SubscribeEvent",
                   "{\"dataIds\":[\"FGState\",\"TherapyEvents-RespiratoryEvents\"]}", "1.0", true, CALL_MS);
    const bool subscribed = rpc_result(rep, &ec) != NULL;
    cJSON_Delete(rep);
    if (!subscribed) { stack_down(); note_error("machine refused the subscription"); return AS11_ERR_PROTOCOL; }
#ifdef CONFIG_AS11_EVENT_PROBE
    probe_events_and_logs();
#endif

    /* Not breathing yet: stay connected and wait for Therapy. A Standby
     * connection costs nothing and a night may start at any moment; letting
     * go on a timer opened a gap of up to half a minute at the start of a
     * night. The wait ends with therapy, a stop request (a pairing or a
     * summary pull wants the radio), or the machine disconnecting itself. */
    if (!s_fg_therapy) {
        ESP_LOGI(TAG, "machine awake, not in therapy: waiting");
        while (!s_fg_therapy && s_connected && !(stop && *stop)) {
            xEventGroupClearBits(s_evt, EVT_FG_CHANGED);
            xEventGroupWaitBits(s_evt, EVT_FG_CHANGED | EVT_DISCONNECT, pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
            if (tick) tick(false, ctx);
        }
        if (!s_fg_therapy) {
            const bool was_connected = s_connected;
            stack_down();
            if (!was_connected) { note_error("machine disconnected"); return AS11_ERR_CONNECT; }
            return AS11_OK;   /* stopped while waiting; the caller comes back */
        }
    }

    as11_second_reset(&s_sec);
    s_second_cb      = second_cb;
    s_second_ctx     = ctx;
    s_stream_seconds = 0;
    s_stream_reports = 0;
    s_streaming      = true;
    char params[256];
    snprintf(params, sizeof(params),
             "{\"dataIds\":%s,\"sampleIntervalMs\":%d,\"reportIntervalMs\":200}",
             STREAM_IDS, AS11_STREAM_INTERVAL_MS);
    rep = rpc_call(s_next_id++, "StartStream", params, "1.0", true, CALL_MS);
    const bool started = rpc_result(rep, &ec) != NULL;
    cJSON_Delete(rep);
    if (!started) {
        s_streaming = false;
        stack_down();
        note_error("machine refused the stream");
        return AS11_ERR_PROTOCOL;
    }
    ESP_LOGI(TAG, "streaming from %s (heap=%lu)", s_machine_serial, (unsigned long)esp_get_free_heap_size());

    /* Until the mask comes off, the link drops, or the caller says stop. */
    r = AS11_OK;
    uint32_t last_reports = 0;
    int64_t  last_progress = esp_timer_get_time();
    for (;;) {
        xEventGroupWaitBits(s_evt, EVT_FG_CHANGED | EVT_DISCONNECT, pdTRUE, pdFALSE, pdMS_TO_TICKS(1000));
        if (stop && *stop) break;
        if (!s_connected) { note_error("machine disconnected mid-stream"); r = AS11_ERR_CONNECT; break; }
        if (!s_fg_therapy) { ESP_LOGI(TAG, "machine left therapy: stream over"); break; }
        /* The ring is read here, on this task, while the
         * machine's reports keep landing on the host task. */
        if (tick) tick(true, ctx);
        if (s_stream_reports != last_reports) { last_reports = s_stream_reports; last_progress = esp_timer_get_time(); }
        else if (esp_timer_get_time() - last_progress > 30LL * 1000 * 1000) {
            note_error("stream stalled");
            r = AS11_ERR_SPOOL;
            break;
        }
    }
    /* The partial last second is queued BEFORE the flag drops: the machine
     * task tells the mule the stream ended on that edge, after the queue is
     * drained, so the last second must already be in it. */
    if (s_sec.fast_n > 0) hand_second();   /* the partial last second goes too */
    s_streaming = false;
    if (s_connected) {
        rep = rpc_call(s_next_id++, "StartStream", "{\"dataIds\":[],\"sampleIntervalMs\":40,\"reportIntervalMs\":200}",
                       "1.0", true, 3000);
        cJSON_Delete(rep);
    }
    if (out_seconds) *out_seconds = s_stream_seconds;
    s_second_cb = NULL;
    ESP_LOGI(TAG, "stream ended: %lu seconds, %lu reports, %s", (unsigned long)s_stream_seconds,
             (unsigned long)s_stream_reports, as11_result_str(r));
    stack_down();
    return r;
}
