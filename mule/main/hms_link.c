/**
 * @file hms_link.c
 * @brief The AirSense 11 stream to your own hms-cpap. See hms_link.h.
 */

#include "hms_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_websocket_client.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "as11_block.h"
#include "backoff.h"
#include "config.h"
#include "log_ring.h"
#include "miner_link.h"
#include "nvs_config.h"
#include "uart_handler.h"

static const char *TAG = "hms_link";

#define TASK_STACK          6144
#define TASK_PRIORITY       4
#define PUMP_MS             50
#define RX_RING_BYTES       (8 * 1024)    /* the miner's as11_* lines; two 3.9 KB data lines fit */
#define DOWN_RING_BYTES     (2 * 1024)    /* hms-cpap's text frames, waiting for this task */
#define DOWN_FRAME_MAX      768
#define STATE_EVERY_MS      60000
#define STATE_ASK_EVERY_MS  10000         /* no state from the miner yet: ask again, later each time */
/* Both retries back off from their first delay to this ceiling and keep
 * going there: hms-cpap that is down, or a miner that does not answer, is
 * tried every 5 min for as long as it takes. */
#define RETRY_MAX_MS        (5 * 60 * 1000)
#define WS_RETRY_FIRST_MS   10000
#define FRAME_HDR           12
/* Blocks not acked yet, in RAM. A 10 s block is ~1.2 KB, so the
 * byte cap holds about five minutes; past it the oldest goes. */
#define HOLD_MAX_BLOCKS     48
#define HOLD_MAX_BYTES      (40 * 1024)
/* The socket opens only once the heap can hold it, waiting at
 * most 30 s, then opening anyway. */
#define OPEN_LARGEST_MIN    6144
#define OPEN_FREE_MIN       (18 * 1024)
#define OPEN_WAIT_MAX_MS    30000
/* How long a command waits for the miner's answer before it is answered as
 * lost (no progress for that long, for a pull). */
#define CMD_TIMEOUT_MS      120000

#define KIND_BLOCK          1
#define KIND_DOWNLOAD       6

/* ── state shared with the WebSocket task ── */
static RingbufHandle_t s_rx;      /* miner lines, from whichever task read the UART */
static RingbufHandle_t s_down;    /* hms-cpap text frames, from the WebSocket task */
static esp_websocket_client_handle_t s_ws;
static volatile bool s_ws_up;     /* the TCP/WebSocket connection is open */
static volatile bool s_ws_fresh;  /* it just opened: the hello is due */
static volatile bool s_session;   /* hms-cpap acked our hello on this connection */
static volatile bool s_retarget;
static uint32_t      s_rx_dropped;

/* ── what the miner last said ── */
static bool    s_have_state;      /* an as11_state came since boot */
static volatile uint32_t s_ws_fails;  /* connects to hms-cpap failed in a row */
static bool    s_as11_mode;
static bool    s_streaming;
static cJSON  *s_as11;            /* the miner's last as11_state, as sent */

/* ── the stream ── */
static as11_block_t s_block;
static uint8_t      s_block_out[AS11_BLOCK_MAX];

typedef struct {
    int64_t  start_ms;
    uint16_t len;       /* the whole frame: header + CDS1 */
    uint16_t seconds;
    bool     sent;
    uint8_t *frame;
} held_t;
static held_t   s_held[HOLD_MAX_BLOCKS];
static int      s_held_n;
static size_t   s_held_bytes;
static uint32_t s_blocks_sent, s_blocks_acked, s_seconds_dropped;

/* ── the machine's scored events, held until a state carries them ── */
#define EVENTS_MAX 8
static char *s_events[EVENTS_MAX];
static int   s_events_n;

/* ── the command in flight (one at a time, as hms-cpap sends them) ── */
typedef struct {
    bool     active;
    uint32_t req_id;
    char     cmd[24];
    bool     keys;          /* as11_forget */
    bool     corrupt;       /* as11_download: a piece failed its CRC */
    uint32_t pieces;
    int64_t  last_progress_us;
} cmd_t;
static cmd_t s_cmd;

/* ── frames to hms-cpap ── */

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static void frame_header(uint8_t *h, uint32_t req_id, uint32_t seq, uint16_t flags, uint16_t kind)
{
    wr32(h, req_id);
    wr32(h + 4, seq);
    wr16(h + 8, flags);
    wr16(h + 10, kind);
}

static bool ws_send_text(const char *s)
{
    if (!s_ws || !s_ws_up) return false;
    return esp_websocket_client_send_text(s_ws, s, strlen(s), pdMS_TO_TICKS(5000)) >= 0;
}

static bool ws_send_bin(const uint8_t *b, size_t n)
{
    if (!s_ws || !s_ws_up) return false;
    return esp_websocket_client_send_bin(s_ws, (const char *)b, n, pdMS_TO_TICKS(5000)) >= 0;
}

static bool send_json(cJSON *m)
{
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    if (!s) return false;
    const bool ok = ws_send_text(s);
    cJSON_free(s);
    return ok;
}

static void send_result(uint32_t req_id, bool ok, const char *error, cJSON *result)
{
    cJSON *m = cJSON_CreateObject();
    if (!m) { if (result) cJSON_Delete(result); return; }
    cJSON_AddStringToObject(m, "t", "result");
    cJSON_AddNumberToObject(m, "req_id", req_id);
    cJSON_AddBoolToObject(m, "ok", ok);
    if (error && error[0]) cJSON_AddStringToObject(m, "error", error);
    if (result) cJSON_AddItemToObject(m, "result", result);
    send_json(m);
}

/* The state object, hello and state alike. Events ride it until sent. */
static cJSON *state_object(bool with_events)
{
    cJSON *st = cJSON_CreateObject();
    if (!st) return NULL;
    cJSON *a = s_as11 ? cJSON_Duplicate(s_as11, true) : cJSON_CreateObject();
    if (a) {
        cJSON_DeleteItemFromObject(a, "type");
        cJSON_DeleteItemFromObject(a, "streaming");
        cJSON_AddBoolToObject(a, "streaming", s_streaming);
        cJSON_AddNumberToObject(a, "stream_buffered", s_held_n + (as11_block_seconds(&s_block) ? 1 : 0));
        cJSON_AddItemToObject(st, "as11", a);
    }
    cJSON_AddBoolToObject(st, "o2_enabled", miner_link_cached_o2_enabled());
    cJSON_AddStringToObject(st, "miner_fw_version", miner_link_cached_version());
    if (with_events && s_events_n) {
        cJSON *arr = cJSON_AddArrayToObject(st, "resp_events");
        for (int i = 0; i < s_events_n; i++) {
            cJSON *e = cJSON_Parse(s_events[i]);
            if (e) cJSON_AddItemToArray(arr, e);
        }
    }
    return st;
}

static void events_clear(void)
{
    for (int i = 0; i < s_events_n; i++) free(s_events[i]);
    s_events_n = 0;
}

static int64_t s_last_state_us;

static void send_state(void)
{
    if (!s_session) return;
    cJSON *m = cJSON_CreateObject();
    if (!m) return;
    cJSON_AddStringToObject(m, "t", "state");
    cJSON *st = state_object(true);
    if (st) cJSON_AddItemToObject(m, "state", st);
    if (send_json(m)) events_clear();
    s_last_state_us = esp_timer_get_time();
}

static const char *boot_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power_on";
    case ESP_RST_SW:       return "software";
    case ESP_RST_PANIC:    return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    default:               return "other";
    }
}

static void send_hello(void)
{
    cJSON *m = cJSON_CreateObject();
    if (!m) return;
    cJSON_AddStringToObject(m, "t", "hello");
    cJSON_AddStringToObject(m, "fw", FW_VERSION);
    cJSON_AddStringToObject(m, "miner_fw", miner_link_cached_version());
    cJSON_AddStringToObject(m, "boot_reason", boot_reason());
    cJSON_AddStringToObject(m, "mode", "as11");
    cJSON *st = state_object(false);
    if (st) cJSON_AddItemToObject(m, "state", st);
    send_json(m);
}

/* ── the hold ── */

static void hold_drop_oldest(const char *why)
{
    if (!s_held_n) return;
    held_t *h = &s_held[0];
    ESP_LOGW(TAG, "block %lld (%u s) dropped: %s", (long long)h->start_ms, h->seconds, why);
    s_seconds_dropped += h->seconds;
    s_held_bytes -= h->len;
    free(h->frame);
    memmove(&s_held[0], &s_held[1], sizeof(held_t) * (size_t)(s_held_n - 1));
    s_held_n--;
}

static void hold_send(held_t *h)
{
    if (!s_session || h->sent) return;
    if (ws_send_bin(h->frame, h->len)) { h->sent = true; s_blocks_sent++; }
}

static void hold_add(const uint8_t *cds1, size_t n, int64_t start_ms, uint16_t seconds)
{
    while (s_held_n >= HOLD_MAX_BLOCKS || (s_held_n && s_held_bytes + FRAME_HDR + n > HOLD_MAX_BYTES))
        hold_drop_oldest("the hold is full");
    uint8_t *f = malloc(FRAME_HDR + n);
    if (!f && s_held_n) { hold_drop_oldest("no heap for a new block"); f = malloc(FRAME_HDR + n); }
    if (!f) {
        ESP_LOGW(TAG, "block %lld (%u s) lost: no heap", (long long)start_ms, seconds);
        s_seconds_dropped += seconds;
        return;
    }
    frame_header(f, 0, 0, 1, KIND_BLOCK);
    memcpy(f + FRAME_HDR, cds1, n);
    held_t *h = &s_held[s_held_n++];
    h->start_ms = start_ms;
    h->len = (uint16_t)(FRAME_HDR + n);
    h->seconds = seconds;
    h->sent = false;
    h->frame = f;
    s_held_bytes += h->len;
    hold_send(h);
}

static void hold_ack(int64_t start_ms)
{
    for (int i = 0; i < s_held_n; i++) {
        if (s_held[i].start_ms != start_ms) continue;
        s_held_bytes -= s_held[i].len;
        free(s_held[i].frame);
        memmove(&s_held[i], &s_held[i + 1], sizeof(held_t) * (size_t)(s_held_n - i - 1));
        s_held_n--;
        s_blocks_acked++;
        return;
    }
}

/* A new session: everything not acked goes again, oldest first. */
static void hold_resend_all(void)
{
    for (int i = 0; i < s_held_n; i++) s_held[i].sent = false;
    for (int i = 0; i < s_held_n && s_session; i++) hold_send(&s_held[i]);
}

static void block_close(void)
{
    size_t len = 0;
    int64_t start = 0;
    uint16_t secs = 0;
    if (as11_block_flush(&s_block, s_block_out, sizeof(s_block_out), &len, &start, &secs) && len)
        hold_add(s_block_out, len, start, secs);
}

/* ── the miner's lines ── */

/* The base64 value of "key":"..." in line into out; its decoded length, or -1. */
static int b64_field(const char *line, const char *key, uint8_t *out, size_t cap)
{
    char pat[16];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(line, pat);
    if (!p) return -1;
    p += strlen(pat);
    const char *e = strchr(p, '"');
    if (!e) return -1;
    size_t n = 0;
    if (e > p && mbedtls_base64_decode(out, cap, &n, (const unsigned char *)p, (size_t)(e - p)) != 0) return -1;
    return (int)n;
}

static void on_second(const char *line)
{
    static uint8_t sec[256];
    const int n = b64_field(line, "d", sec, sizeof(sec));
    if (n <= 0) return;
    if (!s_streaming) { s_streaming = true; send_state(); }
    size_t len = 0;
    int64_t start = 0;
    uint16_t secs = 0;
    if (as11_block_feed(&s_block, sec, (size_t)n, s_block_out, sizeof(s_block_out), &len, &start, &secs) && len)
        hold_add(s_block_out, len, start, secs);
}

static void on_event(cJSON *m)
{
    cJSON *ev = cJSON_GetObjectItem(m, "event");
    if (!ev) return;
    char *s = cJSON_PrintUnformatted(ev);
    if (!s) return;
    if (s_events_n >= EVENTS_MAX) {   /* oldest first out: a burst no night comes near */
        free(s_events[0]);
        memmove(&s_events[0], &s_events[1], sizeof(char *) * (EVENTS_MAX - 1));
        s_events_n--;
    }
    s_events[s_events_n++] = s;
    send_state();
}

static void on_state(cJSON *m)
{
    s_have_state = true;
    cJSON *en = cJSON_GetObjectItem(m, "enabled");
    cJSON *st = cJSON_GetObjectItem(m, "streaming");
    const bool was_mode = s_as11_mode;
    s_as11_mode = cJSON_IsTrue(en);
    if (s_as11) cJSON_Delete(s_as11);
    s_as11 = cJSON_Duplicate(m, true);
    const bool streaming = cJSON_IsTrue(st);
    if (s_streaming && !streaming) {
        /* The machine left therapy: the block in hand goes now, then the state
         * that says the stream ended. */
        block_close();
        ESP_LOGI(TAG, "stream ended: %d block(s) still to be acked", s_held_n);
    }
    s_streaming = streaming;
    if (s_as11_mode != was_mode)
        ESP_LOGI(TAG, "the miner is %s AirSense 11 mode", s_as11_mode ? "in" : "not in");
    send_state();
}

static void cmd_done(void) { memset(&s_cmd, 0, sizeof(s_cmd)); }

static void on_resp(cJSON *m)
{
    cJSON *id = cJSON_GetObjectItem(m, "req_id");
    if (!s_cmd.active || !cJSON_IsNumber(id) || (uint32_t)id->valuedouble != s_cmd.req_id) return;
    const bool ok = cJSON_IsTrue(cJSON_GetObjectItem(m, "ok"));
    cJSON *err = cJSON_GetObjectItem(m, "error");
    const char *error = cJSON_IsString(err) ? err->valuestring : "";
    if (strcmp(s_cmd.cmd, "as11_download") == 0) {
        if (ok && s_cmd.corrupt) send_result(s_cmd.req_id, false, "a piece was damaged on the board link", NULL);
        else send_result(s_cmd.req_id, ok, ok ? NULL : error, NULL);
    } else if (strcmp(s_cmd.cmd, "as11_forget") == 0) {
        cJSON *r = cJSON_CreateObject();
        cJSON *f = cJSON_AddObjectToObject(r, "as11_forget");
        cJSON_AddBoolToObject(f, "ok", ok);
        cJSON_AddBoolToObject(f, "keys", s_cmd.keys);
        send_result(s_cmd.req_id, ok, ok ? NULL : error, r);
    } else {   /* as11_pair */
        cJSON *r = cJSON_CreateObject();
        cJSON *p = cJSON_AddObjectToObject(r, "as11_pair");
        cJSON *res = cJSON_GetObjectItem(m, "result");
        cJSON *cid = cJSON_GetObjectItem(m, "client_id");
        cJSON_AddBoolToObject(p, "ok", ok);
        if (cJSON_IsString(res)) cJSON_AddStringToObject(p, "result", res->valuestring);
        if (cJSON_IsString(cid)) cJSON_AddStringToObject(p, "client_id", cid->valuestring);
        send_result(s_cmd.req_id, ok, ok ? NULL : error, r);
    }
    cmd_done();
}

static void on_data(cJSON *m, const char *line)
{
    static uint8_t frame[FRAME_HDR + 2808 + 4];
    cJSON *id = cJSON_GetObjectItem(m, "req_id");
    if (!s_cmd.active || strcmp(s_cmd.cmd, "as11_download") != 0 || !cJSON_IsNumber(id) ||
        (uint32_t)id->valuedouble != s_cmd.req_id || s_cmd.corrupt)
        return;
    cJSON *seq = cJSON_GetObjectItem(m, "seq");
    cJSON *c   = cJSON_GetObjectItem(m, "c");
    const bool last = cJSON_IsTrue(cJSON_GetObjectItem(m, "last"));
    const int n = b64_field(line, "d", frame + FRAME_HDR, sizeof(frame) - FRAME_HDR);
    if (n < 0 || !cJSON_IsNumber(seq)) { s_cmd.corrupt = true; return; }
    if (n > 0 && cJSON_IsNumber(c) &&
        esp_rom_crc32_le(0, frame + FRAME_HDR, (size_t)n) != (uint32_t)c->valuedouble) {
        ESP_LOGE(TAG, "download %lu: piece %lu failed its CRC", (unsigned long)s_cmd.req_id,
                 (unsigned long)seq->valuedouble);
        s_cmd.corrupt = true;
        return;
    }
    frame_header(frame, s_cmd.req_id, (uint32_t)seq->valuedouble, last ? 1 : 0, KIND_DOWNLOAD);
    ws_send_bin(frame, FRAME_HDR + (size_t)n);
    s_cmd.pieces++;
    s_cmd.last_progress_us = esp_timer_get_time();
}

static void on_miner_line(char *line)
{
    if (strncmp(line, "{\"type\":\"as11_second\"", 21) == 0) { on_second(line); return; }
    cJSON *m = cJSON_Parse(line);
    if (!m) return;
    cJSON *t = cJSON_GetObjectItem(m, "type");
    if (cJSON_IsString(t)) {
        if (strcmp(t->valuestring, "as11_state") == 0)      on_state(m);
        else if (strcmp(t->valuestring, "as11_event") == 0) on_event(m);
        else if (strcmp(t->valuestring, "as11_resp") == 0)  on_resp(m);
        else if (strcmp(t->valuestring, "as11_data") == 0)  on_data(m, line);
    }
    cJSON_Delete(m);
}

/* The UART route: copy and return (this runs on whichever task reads). */
static void as11_sink(const char *line, size_t len)
{
    if (!s_rx || xRingbufferSend(s_rx, line, len, 0) != pdTRUE) s_rx_dropped++;
}

/* ── commands from hms-cpap ── */

static bool send_as11_req(uint32_t req_id, const char *op, cJSON *extra)
{
    cJSON *m = cJSON_CreateObject();
    if (!m) { if (extra) cJSON_Delete(extra); return false; }
    cJSON_AddStringToObject(m, "type", "as11_req");
    cJSON_AddNumberToObject(m, "req_id", req_id);
    cJSON_AddStringToObject(m, "op", op);
    if (extra) {
        cJSON *it = extra->child;
        while (it) {
            cJSON *next = it->next;
            cJSON_AddItemToObject(m, it->string, cJSON_DetachItemViaPointer(extra, it));
            it = next;
        }
        cJSON_Delete(extra);
    }
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    if (!s) return false;
    const bool ok = uart_send_json(s) == ESP_OK;
    cJSON_free(s);
    return ok;
}

static void restart_soon(void)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static void cmd_config(uint32_t req_id, cJSON *cfg)
{
    cJSON *url  = cJSON_GetObjectItem(cfg, "hms_url");
    cJSON *port = cJSON_GetObjectItem(cfg, "hms_port");
    cJSON *as11 = cJSON_GetObjectItem(cfg, "as11_enabled");
    cJSON *o2   = cJSON_GetObjectItem(cfg, "o2_enabled");
    cJSON *bm   = cJSON_GetObjectItem(cfg, "ble_machine");
    if (cJSON_IsString(bm)) {
        if (strcmp(bm->valuestring, "ds2") == 0) {
            send_result(req_id, false, "this firmware reads no DreamStation 2 yet", NULL);
            return;
        }
        as11 = strcmp(bm->valuestring, "as11") == 0 ? cJSON_CreateTrue() : cJSON_CreateFalse();
        cJSON_AddItemToObject(cfg, "as11_enabled", as11);
    }
    if (cJSON_IsString(url) || cJSON_IsNumber(port)) {
        if (cJSON_IsString(url)) nvs_config_set_hms_url(url->valuestring);
        if (cJSON_IsNumber(port) && port->valueint >= 1 && port->valueint <= 65535)
            nvs_config_set_hms_port((uint16_t)port->valueint);
        cJSON *r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "switched", true);
        send_result(req_id, true, NULL, r);
        s_retarget = true;
        return;
    }
    if (cJSON_IsBool(as11)) {
        bool changed = false;
        const bool ok = miner_link_set_as11_enabled(cJSON_IsTrue(as11), &changed);
        cJSON *r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "changed", changed);
        send_result(req_id, ok, ok ? NULL : "the miner did not take it", r);
        return;
    }
    if (cJSON_IsBool(o2)) {
        const bool ok = miner_link_set_o2_enabled(cJSON_IsTrue(o2));
        send_result(req_id, ok, ok ? NULL : "the miner did not take it", NULL);
        return;
    }
    send_result(req_id, false, "config takes hms_url, hms_port, as11_enabled or o2_enabled", NULL);
}

static void cmd_logs(uint32_t req_id, int n)
{
    if (n < 1) n = 200;
    size_t cap = 16 * 1024;
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);
    if (cap > largest / 2) cap = largest / 2;
    char *buf = cap > 256 ? malloc(cap) : NULL;
    if (!buf) { send_result(req_id, false, "no heap for the logs", NULL); return; }
    log_ring_snapshot(buf, cap, n);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "logs", buf);
    free(buf);
    send_result(req_id, true, NULL, r);
}

static void on_cmd(cJSON *m)
{
    cJSON *id  = cJSON_GetObjectItem(m, "req_id");
    cJSON *cmd = cJSON_GetObjectItem(m, "cmd");
    if (!cJSON_IsNumber(id) || !cJSON_IsString(cmd)) return;
    const uint32_t req_id = (uint32_t)id->valuedouble;
    const char *c = cmd->valuestring;
    ESP_LOGI(TAG, "cmd %s (req_id %lu)", c, (unsigned long)req_id);

    if (strcmp(c, "restate") == 0) { send_state(); send_result(req_id, true, NULL, NULL); return; }
    if (strcmp(c, "logs") == 0) {
        cJSON *n = cJSON_GetObjectItem(m, "n");
        cmd_logs(req_id, cJSON_IsNumber(n) ? n->valueint : 200);
        return;
    }
    if (strcmp(c, "config") == 0) {
        cJSON *cfg = cJSON_GetObjectItem(m, "config");
        if (!cJSON_IsObject(cfg)) { send_result(req_id, false, "config without a config object", NULL); return; }
        cmd_config(req_id, cfg);
        return;
    }
    if (strcmp(c, "reboot") == 0) {   /* never answered: the unit restarts */
        cJSON *t = cJSON_GetObjectItem(m, "target");
        const char *target = cJSON_IsString(t) ? t->valuestring : "mule";
        if (strcmp(target, "miner") == 0 || strcmp(target, "both") == 0) miner_link_reboot();
        if (strcmp(target, "mule") == 0 || strcmp(target, "both") == 0) restart_soon();
        return;
    }
    if (strcmp(c, "as11_pair") != 0 && strcmp(c, "as11_forget") != 0 && strcmp(c, "as11_download") != 0) {
        send_result(req_id, false, "not taken by this firmware", NULL);
        return;
    }
    if (s_cmd.active) { send_result(req_id, false, "another command is running", NULL); return; }

    cJSON *extra = cJSON_CreateObject();
    const char *op;
    if (strcmp(c, "as11_pair") == 0) {
        cJSON *code = cJSON_GetObjectItem(m, "code");
        if (cJSON_IsString(code)) {
            op = "pair_confirm";
            cJSON_AddStringToObject(extra, "code", code->valuestring);
        } else {
            op = cJSON_IsTrue(cJSON_GetObjectItem(m, "cancel")) ? "pair_cancel" : "pair_start";
        }
    } else if (strcmp(c, "as11_forget") == 0) {
        op = "forget";
        cJSON *k = cJSON_GetObjectItem(m, "keys");
        s_cmd.keys = !cJSON_IsBool(k) || cJSON_IsTrue(k);
        cJSON_AddBoolToObject(extra, "keys", s_cmd.keys);
    } else {
        op = "download";
        cJSON *from  = cJSON_GetObjectItem(m, "from");
        cJSON *spool = cJSON_GetObjectItem(m, "spool");
        cJSON_AddStringToObject(extra, "from", cJSON_IsString(from) ? from->valuestring : "");
        cJSON_AddStringToObject(extra, "spool", cJSON_IsString(spool) ? spool->valuestring : "Summary");
    }
    s_cmd.active = true;
    s_cmd.req_id = req_id;
    snprintf(s_cmd.cmd, sizeof(s_cmd.cmd), "%s", c);
    s_cmd.last_progress_us = esp_timer_get_time();
    if (!send_as11_req(req_id, op, extra)) {
        send_result(req_id, false, "the miner link refused the request", NULL);
        cmd_done();
    }
}

static void on_down(char *text)
{
    cJSON *m = cJSON_Parse(text);
    if (!m) return;
    cJSON *t = cJSON_GetObjectItem(m, "t");
    if (cJSON_IsString(t)) {
        if (strcmp(t->valuestring, "ack") == 0) {
            if (!s_session) ESP_LOGI(TAG, "hms-cpap took the hello: %d block(s) to send", s_held_n);
            s_session = true;
            hold_resend_all();
            send_state();
        } else if (strcmp(t->valuestring, "block_ack") == 0) {
            cJSON *s = cJSON_GetObjectItem(m, "start_ms");
            if (cJSON_IsNumber(s)) hold_ack((int64_t)s->valuedouble);
        } else if (strcmp(t->valuestring, "cmd") == 0) {
            on_cmd(m);
        } else if (strcmp(t->valuestring, "error") == 0) {
            cJSON *e = cJSON_GetObjectItem(m, "error");
            ESP_LOGW(TAG, "hms-cpap: %s", cJSON_IsString(e) ? e->valuestring : "error");
        }
    }
    cJSON_Delete(m);
}

/* ── the connection ── */

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;
    esp_websocket_event_data_t *d = (esp_websocket_event_data_t *)data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_ws_up = true;
        s_ws_fresh = true;
        s_ws_fails = 0;
        esp_websocket_client_set_reconnect_timeout(d->client, WS_RETRY_FIRST_MS);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED: {
        /* Sent once per lost connection and per failed connect, with the
         * client's reconnect wait already running: the new delay applies to
         * that wait. */
        s_ws_up = false;
        s_session = false;
        s_ws_fails++;
        const uint32_t ms = backoff_delay_ms(s_ws_fails, WS_RETRY_FIRST_MS, RETRY_MAX_MS);
        esp_websocket_client_set_reconnect_timeout(d->client, (int)ms);
        ESP_LOGI(TAG, "hms-cpap not reached, next try in %lu s (try %lu)", (unsigned long)(ms / 1000),
                 (unsigned long)s_ws_fails);
        break;
    }
    case WEBSOCKET_EVENT_CLOSED:
    case WEBSOCKET_EVENT_ERROR:
        s_ws_up = false;
        s_session = false;
        break;
    case WEBSOCKET_EVENT_DATA:
        /* Text frames only, whole: hms-cpap's are small. */
        if (d->op_code == 0x1 && d->payload_offset == 0 && d->data_len == d->payload_len &&
            d->data_len > 0 && d->data_len < DOWN_FRAME_MAX && s_down)
            xRingbufferSend(s_down, d->data_ptr, (size_t)d->data_len, 0);
        break;
    default:
        break;
    }
}

static void ws_stop(void)
{
    if (!s_ws) return;
    esp_websocket_client_stop(s_ws);
    esp_websocket_client_destroy(s_ws);
    s_ws = NULL;
    s_ws_up = false;
    s_session = false;
    ESP_LOGI(TAG, "connection closed (free=%lu largest=%u min=%lu)", (unsigned long)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT),
             (unsigned long)esp_get_minimum_free_heap_size());
}

static void ws_start(const char *host, uint16_t port)
{
    static char uri[96], headers[96];
    char serial[48] = "";
    if (!nvs_config_get_serial(serial, sizeof(serial)) || !serial[0]) snprintf(serial, sizeof(serial), "hms-mm");
    snprintf(uri, sizeof(uri), "ws://%s:%u/mule/v1/device", host, port);
    snprintf(headers, sizeof(headers), "X-Device-Serial: %s\r\n", serial);
    esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = headers,
        .buffer_size = 2048,
        .task_stack = 4096,
        .reconnect_timeout_ms = 10000,
        .network_timeout_ms = 10000,
    };
    s_ws_fails = 0;   /* a new target or mode starts the backoff again */
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) { ESP_LOGE(TAG, "no heap for the connection"); return; }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    if (esp_websocket_client_start(s_ws) != ESP_OK) {
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
        return;
    }
    ESP_LOGI(TAG, "connecting to %s as %s (free=%lu largest=%u)", uri, serial,
             (unsigned long)esp_get_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
}

/* Keep the connection matching the target and the mode. */
static void look_after_connection(void)
{
    static int64_t s_heap_wait_since;
    char host[64] = "";
    const bool want = s_as11_mode && nvs_config_get_hms_url(host, sizeof(host));
    if (s_retarget) { s_retarget = false; ws_stop(); }
    if (!want) { if (s_ws) ws_stop(); s_heap_wait_since = 0; return; }
    if (s_ws) return;
    const int64_t now = esp_timer_get_time();
    const bool room = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT) >= OPEN_LARGEST_MIN &&
                      esp_get_free_heap_size() >= OPEN_FREE_MIN;
    if (!room) {
        if (!s_heap_wait_since) s_heap_wait_since = now;
        if (now - s_heap_wait_since < (int64_t)OPEN_WAIT_MAX_MS * 1000) return;
        ESP_LOGW(TAG, "opening without the heap it wants (free=%lu)", (unsigned long)esp_get_free_heap_size());
    }
    s_heap_wait_since = 0;
    ws_start(host, nvs_config_get_hms_port());
}

/* ── the task ── */

static void hms_link_task(void *arg)
{
    (void)arg;
    /* The longest as11_* line is a pull's piece: 2808 bytes as ~3.8 KB of
     * base64 plus its fields. */
    static char line[4352];
    int64_t next_ask = 0;
    uint32_t asks = 0;
    for (;;) {
        /* The UART: whoever reads it routes the as11_* lines; with the link
         * free, this task is that reader. A non-as11 frame read here is an
         * orphan reply nobody waits for. */
        if (uart_link_lock(1)) {
            char tmp[64];
            uart_receive_json(tmp, sizeof(tmp), 20);
            uart_link_unlock();
        }
        size_t n;
        char *item;
        while (s_rx && (item = xRingbufferReceive(s_rx, &n, 0)) != NULL) {
            const size_t k = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
            memcpy(line, item, k);
            line[k] = '\0';
            vRingbufferReturnItem(s_rx, item);
            on_miner_line(line);
        }
        while (s_down && (item = xRingbufferReceive(s_down, &n, 0)) != NULL) {
            const size_t k = n < sizeof(line) - 1 ? n : sizeof(line) - 1;
            memcpy(line, item, k);
            line[k] = '\0';
            vRingbufferReturnItem(s_down, item);
            on_down(line);
        }

        const int64_t now = esp_timer_get_time();
        if (!s_have_state && now >= next_ask) {
            next_ask = now + (int64_t)backoff_delay_ms(++asks, STATE_ASK_EVERY_MS, RETRY_MAX_MS) * 1000;
            send_as11_req(0, "state", NULL);
        }
        look_after_connection();
        if (s_ws_fresh && s_ws_up) { s_ws_fresh = false; send_hello(); }
        if (s_session && now - s_last_state_us > (int64_t)STATE_EVERY_MS * 1000) send_state();
        if (s_cmd.active && now - s_cmd.last_progress_us > (int64_t)CMD_TIMEOUT_MS * 1000) {
            ESP_LOGW(TAG, "%s (req_id %lu): the miner never answered", s_cmd.cmd, (unsigned long)s_cmd.req_id);
            send_result(s_cmd.req_id, false, "the miner never answered", NULL);
            cmd_done();
        }
        vTaskDelay(pdMS_TO_TICKS(PUMP_MS));
    }
}

void hms_link_start(void)
{
    static bool started;
    if (started) return;
    as11_block_init(&s_block);
    s_rx = xRingbufferCreate(RX_RING_BYTES, RINGBUF_TYPE_NOSPLIT);
    s_down = xRingbufferCreate(DOWN_RING_BYTES, RINGBUF_TYPE_NOSPLIT);
    if (!s_rx || !s_down) { ESP_LOGE(TAG, "no heap for the AirSense 11 link"); return; }
    uart_set_as11_sink(as11_sink);
    if (xTaskCreate(hms_link_task, "hms_link", TASK_STACK, NULL, TASK_PRIORITY, NULL) != pdPASS) {
        uart_set_as11_sink(NULL);
        ESP_LOGE(TAG, "the AirSense 11 link task did not start");
        return;
    }
    started = true;
}

void hms_link_target_changed(void) { s_retarget = true; }

void hms_link_status(hms_link_status_t *out)
{
    out->as11_mode = s_as11_mode;
    out->streaming = s_streaming;
    out->connected = s_session;
    out->blocks_sent = s_blocks_sent;
    out->blocks_acked = s_blocks_acked;
    out->blocks_held = (uint32_t)s_held_n;
    out->seconds_dropped = s_seconds_dropped;
}
