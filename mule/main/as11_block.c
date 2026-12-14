/* See as11_block.h. */
#include "as11_block.h"

#include <string.h>

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static int64_t  rd64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return (int64_t)v;
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }
static void wr64(uint8_t *p, int64_t v)
{
    uint64_t u = (uint64_t)v;
    for (int i = 0; i < 8; i++) { p[i] = (uint8_t)(u & 0xFF); u >>= 8; }
}

static void reset(as11_block_t *b)
{
    b->start_ms = 0;
    b->interval_ms = 40;
    b->serial[0] = '\0';
    b->seconds = 0;
    b->fast_n = 0;
    memset(b->slow_present, 0, sizeof(b->slow_present));
    memset(b->slow_n, 0, sizeof(b->slow_n));
}

void as11_block_init(as11_block_t *b)
{
    memset(b, 0, sizeof(*b));
    reset(b);
}

int as11_block_seconds(const as11_block_t *b) { return b->seconds; }

/* The exact wire size of the block, then the block. 0 when it does not fit. */
static size_t encode(const as11_block_t *b, uint8_t *out, size_t cap)
{
    const size_t slen = strlen(b->serial);
    const bool fast = b->fast_n > 0;   /* an empty fast channel is malformed to hms-cpap */
    size_t need = 17 + slen + (fast ? 2 * (4 + 2 * (size_t)b->fast_n) : 0);
    int nchan = fast ? 2 : 0;
    for (int id = 3; id < AS11_BLOCK_NCHAN; id++) {
        if (!b->slow_present[id]) continue;
        nchan++;
        need += 4 + 2 * (size_t)b->slow_n[id];
    }
    if (need > cap) return 0;
    uint8_t *p = out;
    memcpy(p, "CDS1", 4); p += 4;
    *p++ = 1;
    *p++ = (uint8_t)nchan;
    wr16(p, b->interval_ms); p += 2;
    wr64(p, b->start_ms); p += 8;
    *p++ = (uint8_t)slen;
    memcpy(p, b->serial, slen); p += slen;
    if (fast) {
        *p++ = 1; *p++ = 0; wr16(p, (uint16_t)b->fast_n); p += 2;
        for (int i = 0; i < b->fast_n; i++) { wr16(p, (uint16_t)b->flow[i]); p += 2; }
        *p++ = 2; *p++ = 0; wr16(p, (uint16_t)b->fast_n); p += 2;
        for (int i = 0; i < b->fast_n; i++) { wr16(p, (uint16_t)b->press[i]); p += 2; }
    }
    for (int id = 3; id < AS11_BLOCK_NCHAN; id++) {
        if (!b->slow_present[id]) continue;
        *p++ = (uint8_t)id; *p++ = 1; wr16(p, (uint16_t)b->slow_n[id]); p += 2;
        for (int i = 0; i < b->slow_n[id]; i++) { wr16(p, (uint16_t)b->slow[id][i]); p += 2; }
    }
    return (size_t)(p - out);
}

/* Encode the block in hand into out and empty it. */
static bool emit(as11_block_t *b, uint8_t *out, size_t cap, size_t *out_len, int64_t *start_ms,
                 uint16_t *seconds)
{
    if (b->seconds == 0) return false;
    const size_t n = encode(b, out, cap);
    if (out_len) *out_len = n;
    if (start_ms) *start_ms = b->start_ms;
    if (seconds) *seconds = (uint16_t)b->seconds;
    reset(b);
    return n > 0;
}

bool as11_block_feed(as11_block_t *b, const uint8_t *f, size_t n,
                     uint8_t *out, size_t cap, size_t *out_len, int64_t *start_ms, uint16_t *seconds)
{
    if (n < 17 || memcmp(f, "CDS1", 4) != 0 || f[4] != 1) return false;
    const int      nchan    = f[5];
    const uint16_t interval = rd16(f + 6);
    const int64_t  start    = rd64(f + 8);
    const size_t   slen     = f[16];
    size_t at = 17 + slen;
    if (at > n) return false;

    /* A second that does not follow the last one closes the block in hand. */
    bool done = false;
    if (b->seconds > 0 && (start - b->expect_ms > 500 || b->expect_ms - start > 500))
        done = emit(b, out, cap, out_len, start_ms, seconds);
    if (b->seconds == 0) {
        b->start_ms    = start;
        b->interval_ms = interval ? interval : 40;
        const size_t k = slen < 32 ? slen : 32;
        memcpy(b->serial, f + 17, k);
        b->serial[k] = '\0';
    }
    const int sec_idx = b->seconds;
    for (int c = 0; c < nchan && at + 4 <= n; c++) {
        const uint8_t id      = f[at];
        const uint8_t cadence = f[at + 1];
        const size_t  count   = rd16(f + at + 2);
        at += 4;
        if (at + count * 2 > n) break;
        if (cadence == 0 && (id == 1 || id == 2)) {
            int16_t *dst = id == 1 ? b->flow : b->press;
            for (size_t i = 0; i < count && b->fast_n + (int)i < AS11_BLOCK_FAST; i++)
                dst[b->fast_n + i] = (int16_t)rd16(f + at + i * 2);
            if (id == 2) {   /* both channels carry `count` */
                b->fast_n += (int)count;
                if (b->fast_n > AS11_BLOCK_FAST) b->fast_n = AS11_BLOCK_FAST;
            }
        } else if (cadence == 1 && id < AS11_BLOCK_NCHAN && count >= 1) {
            /* one per 2 s: the even seconds' value */
            if ((sec_idx & 1) == 0 && b->slow_n[id] < AS11_BLOCK_SLOW) {
                b->slow[id][b->slow_n[id]++] = (int16_t)rd16(f + at);
                b->slow_present[id] = true;
            }
        }
        at += count * 2;
    }
    b->seconds++;
    b->expect_ms = start + 1000;
    if (!done && b->seconds >= AS11_BLOCK_S) done = emit(b, out, cap, out_len, start_ms, seconds);
    return done;
}

bool as11_block_flush(as11_block_t *b, uint8_t *out, size_t cap, size_t *out_len,
                      int64_t *start_ms, uint16_t *seconds)
{
    return emit(b, out, cap, out_len, start_ms, seconds);
}
