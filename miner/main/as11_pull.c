/* The pure half of a spool pull (see as11_pull.h). */
#include "as11_pull.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

size_t as11_req_compose_pull(int id, int spool_id, int max_notifications, char *out, size_t cap)
{
    if (max_notifications < 0) max_notifications = 0;
    int n = snprintf(out, cap,
                     "{\"id\":%d,\"jsonrpc\":\"1.0\",\"method\":\"%s\",\"params\":{\"maxFragmentSize\":%d,"
                     "\"maxNotifications\":%d,\"spoolId\":%d}}",
                     id, AS11_REQ_METHOD_PULL, AS11_REQ_FRAG_SIZE, max_notifications, spool_id);
    if (n <= 0 || (size_t)n >= cap) { if (cap) out[0] = '\0'; return 0; }
    return (size_t)n;
}

void as11_pace_begin(as11_pace_t *p, int n)
{
    p->n = n > 0 ? n : 0;
    p->window_end = p->n;
}

bool as11_pace_due(as11_pace_t *p, int next_seq, bool terminal)
{
    if (!p->n || terminal || next_seq < p->window_end) return false;
    p->window_end = next_seq + p->n;
    return true;
}

/* The value after "key": at the reply's top level. A JSON-RPC reply is one
 * flat object of id, jsonrpc and result or error, so the first of "result"
 * and "error" found is the one; a string inside result never comes first. */
bool as11_req_reply_error(const char *reply, int32_t *code)
{
    if (code) *code = 0;
    if (!reply) return true;
    const char *res = strstr(reply, "\"result\":");
    const char *err = strstr(reply, "\"error\":");
    if (res && (!err || res < err)) return false;
    if (!err) return true;
    const char *c = strstr(err, "\"code\":");
    if (c && code) *code = (int32_t)strtol(c + 7, NULL, 10);
    return true;
}

int as11_req_reply_spool_id(const char *reply)
{
    int32_t code;
    if (as11_req_reply_error(reply, &code)) return -1;
    const char *s = strstr(reply, "\"spoolId\":");
    if (!s) return -1;
    s += 10;
    if (*s < '0' || *s > '9') return -1;
    long v = strtol(s, NULL, 10);
    return v >= 0 && v <= 0x7FFFFFFF ? (int)v : -1;
}
