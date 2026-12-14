/**
 * @file as11_task.c
 * @brief The miner's AirSense 11 task. See as11_task.h.
 */

#include "as11_task.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_rom_crc.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "as11_ble.h"
#include "as11_stream.h"
#include "backoff.h"
#include "o2ring_ble.h"
#include "nvs_config.h"
#include "uart_handler.h"

static const char *TAG = "as11_task";

#define EVT_PAIR    (1 << 0)
#define EVT_PULL    (1 << 1)
#define EVT_FORGET  (1 << 2)
#define EVT_ANY     (EVT_PAIR | EVT_PULL | EVT_FORGET)

#define AS11_TASK_STACK       8192   /* the SRP exponentiation runs here */
#define AS11_TASK_PRIORITY    4      /* under the scanner task: the UART first */
#define AS11_SCAN_MS          20000
#define AS11_STREAM_RETRY_MS  (30 * 1000)
/* A machine that is not there is looked for again after 30 s, 60, 120, 240,
 * then every 5 min for as long as the mode is on: it never stops looking.
 * Any stream that hands over a second starts the count again. */
#define AS11_STREAM_RETRY_MAX_MS  (5 * 60 * 1000)
/* The mule asks for a spool the moment a therapy's stream ends, so the pull
 * can land while the machine is still letting go of that link: the connect
 * then fails at once. Connect again while nothing has gone out; each attempt
 * scans first, so it waits for the machine to advertise again. */
#define AS11_PULL_CONNECTS         3
#define AS11_PULL_RETRY_WITHIN_MS  (20 * 1000)
/* The ring is read every 30 s in therapy: at 2 s the reads emptied the
 * ring's battery in one night. */
#define AS11_RING_READ_MS     30000
#define AS11_STREAM_Q_LEN     16

static EventGroupHandle_t s_evt;
static SemaphoreHandle_t  s_mu;          /* the request fields below */
static TaskHandle_t       s_task;

static volatile bool    s_stream_stop;
static int64_t          s_stream_next;   /* esp_timer us of the next stream attempt, 0 = now */
static volatile bool    s_busy;
static volatile uint8_t s_last_result = 0xFF;
static int64_t          s_hold_until;    /* a pairing's key exchange held open until (us), 0 = none */
static uint32_t         s_stream_dropped;
static uint32_t         s_stream_misses; /* streams in a row with no second handed over */

static int  s_pair_req_id;
static char s_pair_op[16];
static char s_pair_code[17];
static int  s_pull_req_id;
static int  s_pull_kind;
static char s_pull_from[11];
static int  s_forget_req_id;
static bool s_forget_keys;

typedef struct { uint16_t len; uint8_t block[AS11_STREAM_BLOCK_MAX]; } stream_item_t;
static QueueHandle_t s_stream_q;

/* ── what goes up the UART ── */

/* Hot paths print into static buffers: a second every second all
 * night, and a pull's 2808-byte fragments. The second goes from this task's
 * tick, the data from the NimBLE host task during a pull; a pull and a stream
 * never run at once (both are this task's), so the two never share a buffer. */
#define SEC_B64_MAX   (((AS11_STREAM_BLOCK_MAX + 2) / 3) * 4)
static char s_sec_line[64 + SEC_B64_MAX];
#define DATA_PIECE    2808
#define DATA_B64_MAX  (((DATA_PIECE + 2) / 3) * 4)
static char s_data_line[160 + DATA_B64_MAX];

/* Writes `{prefix}<base64>"}` into line; false when it does not fit. */
static bool line_b64(char *line, size_t cap, int head, const uint8_t *data, size_t len)
{
    if (head <= 0 || (size_t)head >= cap) return false;
    size_t out = 0;
    if (len && mbedtls_base64_encode((unsigned char *)line + head, cap - head - 3, &out, data, len) != 0)
        return false;
    if ((size_t)head + out + 3 > cap) return false;
    memcpy(line + head + out, "\"}", 3);
    return true;
}

static void send_second(const uint8_t *block, size_t len)
{
    const int head = snprintf(s_sec_line, sizeof(s_sec_line), "{\"type\":\"as11_second\",\"d\":\"");
    if (line_b64(s_sec_line, sizeof(s_sec_line), head, block, len)) uart_send_json(s_sec_line);
}

static bool send_data(int req_id, uint32_t seq, const uint8_t *data, size_t len, bool last)
{
    const int head = snprintf(s_data_line, sizeof(s_data_line),
                              "{\"type\":\"as11_data\",\"req_id\":%d,\"seq\":%lu,\"last\":%s,\"c\":%lu,\"d\":\"",
                              req_id, (unsigned long)seq, last ? "true" : "false",
                              (unsigned long)(len ? esp_rom_crc32_le(0, data, len) : 0));
    if (!line_b64(s_data_line, sizeof(s_data_line), head, data, len)) return false;
    return uart_send_json(s_data_line) == ESP_OK;
}

static void send_event(const char *json)
{
    char line[256];
    const int n = snprintf(line, sizeof(line), "{\"type\":\"as11_event\",\"event\":%s}", json);
    if (n > 0 && (size_t)n < sizeof(line)) uart_send_json(line);
}

static void send_resp(int req_id, const char *op, bool ok, int rc, const char *result,
                      const char *error, const char *client_id)
{
    cJSON *m = cJSON_CreateObject();
    if (!m) return;
    cJSON_AddStringToObject(m, "type", "as11_resp");
    cJSON_AddNumberToObject(m, "req_id", req_id);
    cJSON_AddStringToObject(m, "op", op);
    cJSON_AddBoolToObject(m, "ok", ok);
    cJSON_AddNumberToObject(m, "rc", rc);
    if (result) cJSON_AddStringToObject(m, "result", result);
    cJSON_AddStringToObject(m, "error", error ? error : "");
    if (client_id && client_id[0]) cJSON_AddStringToObject(m, "client_id", client_id);
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    if (s) { uart_send_json(s); cJSON_free(s); }
}

/* ── the state ── */

typedef struct {
    bool    enabled, paired, streaming, busy, lost, holding;
    uint8_t last_result;
    char    machine_addr[18];
} state_sig_t;

static state_sig_t s_sent_sig;
static bool        s_sig_valid;

static void state_sig(state_sig_t *s)
{
    memset(s, 0, sizeof(*s));
    s->enabled = as11_enabled_load();
    as11_creds_t c;
    s->paired = as11_creds_load(&c);
    memset(&c, 0, sizeof(c));
    s->streaming = as11_ble_is_streaming();
    s->busy = s_busy;
    s->lost = as11_ble_pairing_lost();
    s->holding = s_hold_until != 0;
    s->last_result = s_last_result;
    as11_machine_load(NULL, 0, s->machine_addr, sizeof(s->machine_addr));
}

void as11_task_send_state(void)
{
    state_sig_t sig;
    state_sig(&sig);
    char name[24] = "";
    as11_machine_load(name, sizeof(name), NULL, 0);

    cJSON *m = cJSON_CreateObject();
    if (!m) return;
    cJSON_AddStringToObject(m, "type", "as11_state");
    cJSON_AddBoolToObject(m, "enabled", sig.enabled);
    cJSON_AddBoolToObject(m, "paired", sig.paired);
    cJSON_AddBoolToObject(m, "streaming", sig.streaming);
    cJSON_AddBoolToObject(m, "busy", sig.busy);
    cJSON_AddBoolToObject(m, "pairing_open", sig.holding);
    cJSON_AddBoolToObject(m, "pairing_lost", sig.lost);
    cJSON_AddNumberToObject(m, "others_seen", as11_ble_others_seen());
    if (sig.last_result == 0xFF) {
        cJSON_AddNullToObject(m, "last_result");
    } else {
        cJSON_AddStringToObject(m, "last_result", as11_result_str((as11_result_t)sig.last_result));
    }
    cJSON_AddStringToObject(m, "error", as11_ble_last_error());
    cJSON_AddStringToObject(m, "machine", name);
    cJSON_AddStringToObject(m, "machine_addr", sig.machine_addr);
    cJSON_AddStringToObject(m, "serial", as11_ble_machine_serial());
    cJSON_AddNumberToObject(m, "rssi", as11_ble_link_rssi());
    cJSON_AddNumberToObject(m, "stream_dropped", s_stream_dropped);
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    if (s) { uart_send_json(s); cJSON_free(s); }
    s_sent_sig = sig;
    s_sig_valid = true;
}

/* Sends the state when anything in it changed since the last one. */
static void state_check(void)
{
    state_sig_t sig;
    state_sig(&sig);
    if (!s_sig_valid || memcmp(&sig, &s_sent_sig, sizeof(sig)) != 0) as11_task_send_state();
}

/* ── the stream ── */

/* One second of the stream, on the NimBLE host task: queued for the tick. */
static void on_stream_second(const uint8_t *block, size_t len, void *ctx)
{
    (void)ctx;
    if (!s_stream_q || len > AS11_STREAM_BLOCK_MAX) return;
    stream_item_t it;
    it.len = (uint16_t)len;
    memcpy(it.block, block, len);
    if (xQueueSend(s_stream_q, &it, 0) != pdTRUE) s_stream_dropped++;
}

static void drain(void)
{
    static stream_item_t it;
    while (s_stream_q && xQueueReceive(s_stream_q, &it, 0) == pdTRUE) send_second(it.block, it.len);
    char ev[200];
    size_t el = 0;
    while (as11_ble_resp_event_take(ev, sizeof(ev), &el)) send_event(ev);
}

static bool    s_ring_resumed;     /* the ring's search resumed since the machine connected */
static bool    s_ring_in_stream;   /* channels 12/13 are being written */
static int64_t s_ring_next_read_us;

static void ring_out_of_stream(void)
{
    if (s_ring_in_stream) { s_ring_in_stream = false; as11_stream_clear_ring(); }
}

/* The ring rides the stream. The scanner task owns the ring's stack and
 * link; this only reads a connected ring (the ring's commands take its own
 * mutex), every AS11_RING_READ_MS in therapy. */
static void ring_tick(bool therapy)
{
    if (!s_ring_resumed) { s_ring_resumed = true; o2ring_ble_search_resume(); }
    if (!nvs_config_ble_active() || !therapy || !o2ring_ble_is_connected()) {
        ring_out_of_stream();
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now < s_ring_next_read_us) return;
    s_ring_next_read_us = now + (int64_t)AS11_RING_READ_MS * 1000;
    if (o2ring_ble_read_sensors() != ESP_OK) { ring_out_of_stream(); return; }
    const o2ring_live_t *live = o2ring_ble_get_live();
    as11_stream_set_ring(live->valid, live->spo2, live->hr, now / 1000);
    if (!s_ring_in_stream && live->valid) {
        s_ring_in_stream = true;
        ESP_LOGI(TAG, "ring in the stream: SpO2=%u HR=%u", live->spo2, live->hr);
    }
}

/* Called by as11_ble_stream about once a second while the machine is
 * connected. A request from the mule ends a stream or its wait: it is served,
 * then the stream comes back. */
static void stream_tick(bool therapy, void *ctx)
{
    (void)ctx;
    drain();
    if (xEventGroupGetBits(s_evt) & EVT_ANY) s_stream_stop = true;
    ring_tick(therapy);
    static int64_t s_next_heap_us;
    const int64_t now = esp_timer_get_time();
    if (now >= s_next_heap_us) {
        s_next_heap_us = now + 60LL * 1000 * 1000;
        ESP_LOGI(TAG, "machine %s, ring %s; heap free=%lu min=%lu", therapy ? "therapy" : "standby",
                 o2ring_ble_is_connected() ? "connected" : "not connected",
                 (unsigned long)esp_get_free_heap_size(), (unsigned long)esp_get_minimum_free_heap_size());
    }
    state_check();
}

static void do_stream(void)
{
    s_stream_stop = false;
    as11_creds_t creds;
    const bool paired = as11_creds_load(&creds);
    memset(&creds, 0, sizeof(creds));
    if (!paired) { s_stream_next = esp_timer_get_time() + (int64_t)AS11_STREAM_RETRY_MS * 1000; return; }
    /* The paired machine said it no longer knows the pairing: not asked again
     * until the cool-down ends or a pairing succeeds. */
    const int64_t lost_ms = as11_ble_lost_wait_ms();
    if (lost_ms > 0) {
        s_last_result = AS11_ERR_VERIFY;
        s_stream_next = esp_timer_get_time() + lost_ms * 1000;
        ESP_LOGW(TAG, "stream: the pairing is lost, next try in %lld min", (long long)(lost_ms / 60000));
        return;
    }
    o2ring_ble_search_pause();
    s_ring_resumed = false;
    s_busy = true;
    ESP_LOGI(TAG, "stream: looking for the machine (heap=%lu)", (unsigned long)esp_get_free_heap_size());
    uint32_t seconds = 0;
    const as11_result_t r = as11_ble_stream(AS11_SCAN_MS, on_stream_second, stream_tick, NULL,
                                            &s_stream_stop, &seconds);
    s_busy = false;
    s_last_result = (uint8_t)r;
    ring_out_of_stream();
    o2ring_ble_search_resume();
    drain();
    ESP_LOGI(TAG, "stream: %s, %lu s handed over, %lu dropped%s%s", as11_result_str(r),
             (unsigned long)seconds, (unsigned long)s_stream_dropped,
             r == AS11_OK ? "" : " - ", r == AS11_OK ? "" : as11_ble_last_error());
    /* A therapy that just ended, or a stop for a request: again soon; a
     * machine that was not there or refused: later, and later each time. */
    int64_t delay_ms;
    if (r == AS11_OK && seconds > 0) {
        s_stream_misses = 0;
        delay_ms = 2000;
    } else if (s_stream_stop) {
        delay_ms = 2000;
    } else {
        s_stream_misses++;
        delay_ms = backoff_delay_ms(s_stream_misses, AS11_STREAM_RETRY_MS, AS11_STREAM_RETRY_MAX_MS);
        ESP_LOGI(TAG, "stream: next look in %lld s (miss %lu)", (long long)(delay_ms / 1000),
                 (unsigned long)s_stream_misses);
    }
    const int64_t cool_ms = as11_ble_lost_wait_ms();
    if (cool_ms > delay_ms) delay_ms = cool_ms;
    s_stream_next = esp_timer_get_time() + delay_ms * 1000;
}

/* ── pairing ── */

static void pair_drop(const char *why)
{
    if (!s_hold_until) return;
    ESP_LOGW(TAG, "pairing dropped: %s", why);
    as11_ble_pair_cancel();
    s_hold_until = 0;
    s_busy = false;
}

static void do_pair(void)
{
    char op[16], code[17];
    int req_id;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    memcpy(op, s_pair_op, sizeof(op));
    memcpy(code, s_pair_code, sizeof(code));
    req_id = s_pair_req_id;
    memset(s_pair_code, 0, sizeof(s_pair_code));
    xSemaphoreGive(s_mu);

    as11_creds_t creds;
    memset(&creds, 0, sizeof(creds));
    as11_result_t r;

    if (strcmp(op, "pair_cancel") == 0) {
        /* The person's "start over": the exchange held open is abandoned now
         * rather than when its hold runs out. */
        pair_drop("cancelled");
        s_last_result = AS11_ERR_ABORTED;
        send_resp(req_id, op, true, AS11_ERR_ABORTED, "cancelled", "", NULL);
        return;
    }

    if (strcmp(op, "pair_start") == 0) {
        /* Step one: open the exchange and hold the radio. The machine's screen
         * shows the code from the moment it answers. */
        pair_drop("starting over");
        s_busy = true;
        o2ring_ble_search_pause();
        ESP_LOGI(TAG, "pairing: opening the key exchange (heap=%lu)", (unsigned long)esp_get_free_heap_size());
        r = as11_ble_pair_start(AS11_SCAN_MS);
        o2ring_ble_search_resume();
        if (r == AS11_WAIT_CODE) {
            s_hold_until = esp_timer_get_time() + (int64_t)AS11_PAIR_HOLD_MS * 1000;
        } else {
            s_busy = false;
        }
        s_last_result = (uint8_t)r;
        send_resp(req_id, op, r == AS11_WAIT_CODE, r, r == AS11_WAIT_CODE ? "waiting" : NULL,
                  r == AS11_WAIT_CODE ? "" : as11_ble_last_error(), NULL);
        return;
    }

    /* pair_confirm: the code, against the exchange held open; or one shot,
     * for a machine whose screen shows the code before the exchange starts. */
    s_busy = true;
    if (s_hold_until) {
        r = as11_ble_pair_confirm(code, &creds);
        s_hold_until = 0;
    } else {
        o2ring_ble_search_pause();
        r = as11_ble_pair(code, AS11_SCAN_MS, &creds);
        o2ring_ble_search_resume();
    }
    s_busy = false;
    memset(code, 0, sizeof(code));
    s_last_result = (uint8_t)r;
    if (r == AS11_OK) {                    /* a new pairing ends any cool-down: stream at once */
        s_stream_next = 0;
        s_stream_misses = 0;
    }
    ESP_LOGI(TAG, "pairing: %s%s%s", as11_result_str(r), r == AS11_OK ? "" : " - ",
             r == AS11_OK ? "" : as11_ble_last_error());
    send_resp(req_id, op, r == AS11_OK, r, r == AS11_OK ? "paired" : NULL,
              r == AS11_OK ? "" : as11_ble_last_error(), r == AS11_OK ? creds.client_id : NULL);
    memset(&creds, 0, sizeof(creds));
}

/* ── a pull ── */

typedef struct {
    int      req_id;
    uint32_t seq;
    bool     sent;      /* data went up: a failure now is a broken pull */
    bool     failed;
} pull_ctx_t;

static void pull_open_cb(void *ctx) { (void)ctx; }

/* One decoded fragment (or the identity's text) on the NimBLE host task, in
 * pieces of at most DATA_PIECE bytes. */
static bool pull_chunk_cb(const uint8_t *data, size_t len, void *ctx)
{
    pull_ctx_t *p = (pull_ctx_t *)ctx;
    for (size_t at = 0; at < len; at += DATA_PIECE) {
        const size_t n = len - at < DATA_PIECE ? len - at : DATA_PIECE;
        if (!send_data(p->req_id, p->seq, data + at, n, false)) { p->failed = true; return false; }
        p->seq++;
        p->sent = true;
    }
    return true;
}

static void do_pull(void)
{
    int req_id, kind;
    char from[11];
    xSemaphoreTake(s_mu, portMAX_DELAY);
    req_id = s_pull_req_id;
    kind = s_pull_kind;
    memcpy(from, s_pull_from, sizeof(from));
    xSemaphoreGive(s_mu);

    pair_drop("a pull came first");
    ESP_LOGI(TAG, "pull kind %d from %s (heap=%lu)", kind, from, (unsigned long)esp_get_free_heap_size());
    s_busy = true;
    pull_ctx_t p = { .req_id = req_id };
    as11_result_t r;
    size_t got = 0;
    const int64_t t0 = esp_timer_get_time();
    for (int attempt = 1;; attempt++) {
        o2ring_ble_search_pause();
        r = as11_ble_pull((uint8_t)kind, from, AS11_SCAN_MS, pull_open_cb, pull_chunk_cb, &p, &got);
        o2ring_ble_search_resume();
        if (r != AS11_ERR_CONNECT || p.sent || attempt >= AS11_PULL_CONNECTS ||
            esp_timer_get_time() - t0 > (int64_t)AS11_PULL_RETRY_WITHIN_MS * 1000)
            break;
        ESP_LOGW(TAG, "pull: %s, connect %d of %d", as11_ble_last_error(), attempt, AS11_PULL_CONNECTS);
    }
    s_busy = false;
    s_last_result = (uint8_t)r;

    if (r == AS11_OK && !p.failed) {
        /* The end marker, then the answer: the mule closes the download. */
        send_data(req_id, p.seq, NULL, 0, true);
        ESP_LOGI(TAG, "pull: %u bytes in %lu piece(s)", (unsigned)got, (unsigned long)p.seq);
        send_resp(req_id, "download", true, r, "done", "", NULL);
    } else {
        /* No end marker: the mule never completes a short spool. */
        char why[96];
        snprintf(why, sizeof(why), "%s%s", p.sent ? "broke mid-pull: " : "",
                 p.failed ? "the UART refused a piece" : as11_ble_last_error());
        ESP_LOGW(TAG, "pull: %s - %s", as11_result_str(r), why);
        send_resp(req_id, "download", false, r, NULL, why, NULL);
    }
}

static void do_forget(void)
{
    int req_id;
    bool keys;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    req_id = s_forget_req_id;
    keys = s_forget_keys;
    xSemaphoreGive(s_mu);
    pair_drop("the machine is forgotten");
    as11_ble_forget_machine(keys);
    s_stream_next = 0;
    s_stream_misses = 0;
    send_resp(req_id, "forget", true, 0, keys ? "forgotten, keys cleared" : "forgotten, keys kept", "", NULL);
}

/* ── the task ── */

static void as11_task_loop(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "AirSense 11 mode: the machine task is up");
    as11_task_send_state();
    for (;;) {
        const int64_t now = esp_timer_get_time();
        int64_t wait_us;
        if (s_hold_until) wait_us = s_hold_until - now;
        else wait_us = s_stream_next - now;
        if (wait_us < 0) wait_us = 0;
        if (wait_us > 60LL * 1000 * 1000) wait_us = 60LL * 1000 * 1000;
        const EventBits_t bits = xEventGroupWaitBits(s_evt, EVT_ANY, pdTRUE, pdFALSE,
                                                     pdMS_TO_TICKS(wait_us / 1000));
        if (bits & EVT_FORGET) do_forget();
        if (bits & EVT_PAIR)   do_pair();
        if (bits & EVT_PULL)   do_pull();
        if (s_hold_until && esp_timer_get_time() >= s_hold_until) pair_drop("no code within the hold");
        /* A key exchange held open keeps the radio: no stream meanwhile. */
        if (!s_hold_until && esp_timer_get_time() >= s_stream_next &&
            !(xEventGroupGetBits(s_evt) & EVT_ANY))
            do_stream();
        state_check();
    }
}

void as11_task_start(void)
{
    if (s_task) return;
    s_evt = xEventGroupCreate();
    s_mu = xSemaphoreCreateMutex();
    s_stream_q = xQueueCreate(AS11_STREAM_Q_LEN, sizeof(stream_item_t));
    if (!s_evt || !s_mu || !s_stream_q) {
        ESP_LOGE(TAG, "no memory for the machine task");
        return;
    }
    if (xTaskCreate(as11_task_loop, "as11_task", AS11_TASK_STACK, NULL, AS11_TASK_PRIORITY, &s_task) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "the machine task did not start");
    }
}

bool as11_task_streaming(void) { return s_task && as11_ble_is_streaming(); }

bool as11_task_request(int req_id, const char *op, const char *code, int kind, const char *from, bool keys)
{
    if (!op) return false;
    if (strcmp(op, "state") == 0) {
        as11_task_send_state();
        send_resp(req_id, op, true, 0, NULL, "", NULL);
        return true;
    }
    if (!s_task) {
        send_resp(req_id, op, false, AS11_ERR_DISABLED, NULL, "AirSense 11 mode is off", NULL);
        return false;
    }
    EventBits_t bit = 0;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (strcmp(op, "pair_start") == 0 || strcmp(op, "pair_confirm") == 0 || strcmp(op, "pair_cancel") == 0) {
        s_pair_req_id = req_id;
        snprintf(s_pair_op, sizeof(s_pair_op), "%s", op);
        snprintf(s_pair_code, sizeof(s_pair_code), "%s", code ? code : "");
        bit = EVT_PAIR;
    } else if (strcmp(op, "download") == 0) {
        if (!from || strlen(from) < 10) from = "2000-01-01";
        s_pull_req_id = req_id;
        s_pull_kind = kind;
        snprintf(s_pull_from, sizeof(s_pull_from), "%.10s", from);
        bit = EVT_PULL;
    } else if (strcmp(op, "forget") == 0) {
        s_forget_req_id = req_id;
        s_forget_keys = keys;
        bit = EVT_FORGET;
    }
    xSemaphoreGive(s_mu);
    if (!bit) {
        send_resp(req_id, op, false, 0, NULL, "unknown op", NULL);
        return false;
    }
    if (strcmp(op, "pair_confirm") == 0 && (!code || !code[0])) {
        send_resp(req_id, op, false, AS11_ERR_PROTOCOL, NULL, "no code", NULL);
        return false;
    }
    s_stream_stop = true;   /* a stream or its wait gives way, then comes back */
    xEventGroupSetBits(s_evt, bit);
    return true;
}
