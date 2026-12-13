/*
 * The mule's merge of one-second CDS1 blocks, fed with seconds
 * from the miner's own encoder (miner/main/as11_stream.c).
 *
 *   cc -Wall -Wextra -I mule/main -I miner/main mule/test/host/test_as11_block.c \
 *      mule/main/as11_block.c miner/main/as11_stream.c -lm -o /tmp/t && /tmp/t
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "as11_block.h"
#include "as11_stream.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static int64_t  rd64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return (int64_t)v;
}

/* One second from the miner's encoder: flow k + i, pressure 10.00 cmH2O,
 * leak k (a slow channel), starting at t ms. */
static size_t second(int64_t t, int k, uint8_t *out)
{
    as11_second_t s;
    as11_second_reset(&s);
    float flow[25], press[25], slow[14];
    for (int i = 0; i < 25; i++) { flow[i] = (float)(k * 100 + i) / 1000.0f; press[i] = 10.0f; }
    for (int i = 0; i < 14; i++) slow[i] = NAN;
    slow[AS11_CH_LEAK] = (float)k / 1000.0f;
    bool closed = false;
    as11_second_feed(&s, t, 40, 25, flow, press, slow, &closed);
    return as11_second_encode(&s, "23243570851", out, AS11_STREAM_BLOCK_MAX);
}

typedef struct {
    int64_t start;
    int     nchan, fast_n, leak_n;
    int16_t flow0, flow_last;
    char    serial[33];
} decoded_t;

static bool decode(const uint8_t *b, size_t n, decoded_t *d)
{
    memset(d, 0, sizeof(*d));
    if (n < 17 || memcmp(b, "CDS1", 4) != 0 || b[4] != 1) return false;
    d->nchan = b[5];
    d->start = rd64(b + 8);
    const size_t sl = b[16];
    memcpy(d->serial, b + 17, sl);
    size_t at = 17 + sl;
    for (int c = 0; c < d->nchan; c++) {
        if (at + 4 > n) return false;
        const int id = b[at], count = rd16(b + at + 2);
        at += 4;
        if (at + (size_t)count * 2 > n) return false;
        if (id == 1) { d->fast_n = count; d->flow0 = (int16_t)rd16(b + at); d->flow_last = (int16_t)rd16(b + at + (count - 1) * 2); }
        if (id == 6) d->leak_n = count;
        at += (size_t)count * 2;
    }
    return at == n;
}

static void test_contiguous(void)
{
    as11_block_t blk;
    as11_block_init(&blk);
    uint8_t sec[AS11_STREAM_BLOCK_MAX], out[AS11_BLOCK_MAX];
    size_t len; int64_t start; uint16_t secs;
    int blocks = 0;
    const int64_t t0 = 1797000000000LL;
    for (int k = 0; k < 25; k++) {
        const size_t n = second(t0 + k * 1000, k, sec);
        CHECK(n > 0);
        if (as11_block_feed(&blk, sec, n, out, sizeof(out), &len, &start, &secs)) {
            decoded_t d;
            CHECK(decode(out, len, &d));
            CHECK(secs == AS11_BLOCK_S);
            CHECK(start == t0 + blocks * AS11_BLOCK_S * 1000);
            CHECK(d.start == start);
            CHECK(d.fast_n == 25 * AS11_BLOCK_S);
            CHECK(d.leak_n == AS11_BLOCK_S / 2);           /* the even seconds' values */
            CHECK(strcmp(d.serial, "23243570851") == 0);
            CHECK(d.flow0 == blocks * AS11_BLOCK_S * 100);  /* flow mL/s: k*100 + i */
            blocks++;
        }
    }
    CHECK(blocks == 2);
    CHECK(as11_block_seconds(&blk) == 5);
    CHECK(as11_block_flush(&blk, out, sizeof(out), &len, &start, &secs));
    decoded_t d;
    CHECK(decode(out, len, &d) && secs == 5 && d.fast_n == 125 && start == t0 + 20000);
    CHECK(!as11_block_flush(&blk, out, sizeof(out), &len, &start, &secs));   /* nothing left */
}

static void test_gap_closes(void)
{
    as11_block_t blk;
    as11_block_init(&blk);
    uint8_t sec[AS11_STREAM_BLOCK_MAX], out[AS11_BLOCK_MAX];
    size_t len, n; int64_t start; uint16_t secs;
    const int64_t t0 = 1797000000000LL;
    for (int k = 0; k < 3; k++) {
        n = second(t0 + k * 1000, k, sec);
        CHECK(!as11_block_feed(&blk, sec, n, out, sizeof(out), &len, &start, &secs));
    }
    /* five seconds missing: the three in hand go out, the new one starts a block */
    n = second(t0 + 8000, 8, sec);
    CHECK(as11_block_feed(&blk, sec, n, out, sizeof(out), &len, &start, &secs));
    decoded_t d;
    CHECK(decode(out, len, &d) && secs == 3 && start == t0 && d.fast_n == 75);
    CHECK(as11_block_seconds(&blk) == 1);
    CHECK(as11_block_flush(&blk, out, sizeof(out), &len, &start, &secs) && start == t0 + 8000 && secs == 1);
}

static void test_garbage(void)
{
    as11_block_t blk;
    as11_block_init(&blk);
    uint8_t out[AS11_BLOCK_MAX];
    size_t len; int64_t start; uint16_t secs;
    const uint8_t junk[40] = "not a CDS1 block at all, no";
    CHECK(!as11_block_feed(&blk, junk, sizeof(junk), out, sizeof(out), &len, &start, &secs));
    CHECK(as11_block_seconds(&blk) == 0);
    /* a header that promises more than it carries stops at what is there */
    uint8_t sec[AS11_STREAM_BLOCK_MAX];
    const size_t n = second(1797000000000LL, 1, sec);
    CHECK(!as11_block_feed(&blk, sec, n - 30, out, sizeof(out), &len, &start, &secs));
    CHECK(as11_block_seconds(&blk) == 1);
    CHECK(AS11_BLOCK_MAX < 1400);   /* one block fits a single WebSocket frame buffer */
}

int main(void)
{
    test_contiguous();
    test_gap_closes();
    test_garbage();
    if (fails) { printf("test_as11_block: %d FAILED\n", fails); return 1; }
    printf("test_as11_block: all passed\n");
    return 0;
}
