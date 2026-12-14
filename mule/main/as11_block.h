/**
 * @file as11_block.h
 * @brief The AirSense 11's one-second CDS1 blocks merged into stream blocks.
 *
 * The miner hands over one second of the machine's stream at a time (an
 * as11_second, a CDS1 block of one second). hms-cpap takes blocks of up to
 * AS11_BLOCK_S seconds: flow and mask pressure sample by sample, the slow
 * channels one value per 2 s. A second that does not follow the last one
 * closes the block in hand, so a gap stays a gap.
 *
 * CDS1, as hms-cpap's docs/MULE_LOCAL_STREAM.md publishes it:
 *   magic "CDS1" 4, version 1, nchan 1, interval_ms 2 LE, start_ms 8 LE,
 *   serial_len 1, serial, then per channel: id 1, cadence 1 (0: one value per
 *   interval_ms, 1: one per 2 s), count 2 LE, count int16 LE values.
 *
 * Pure C with fixed buffers (no heap): host-tested in
 * mule/test/host/test_as11_block.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AS11_BLOCK_S        10    /* seconds per block */
#define AS11_BLOCK_NCHAN    14
#define AS11_BLOCK_FAST     (25 * AS11_BLOCK_S)
#define AS11_BLOCK_SLOW     (AS11_BLOCK_S / 2 + 1)
/* The largest encoded block: header and a 32-byte serial, two fast channels,
 * eleven slow ones. */
#define AS11_BLOCK_MAX      (17 + 32 + 2 * (4 + 2 * AS11_BLOCK_FAST) + 11 * (4 + 2 * AS11_BLOCK_SLOW))

typedef struct {
    int64_t  start_ms;
    uint16_t interval_ms;
    char     serial[33];
    int      seconds;                       /* one-second blocks merged so far */
    int      fast_n;
    int16_t  flow[AS11_BLOCK_FAST];
    int16_t  press[AS11_BLOCK_FAST];
    bool     slow_present[AS11_BLOCK_NCHAN];
    int      slow_n[AS11_BLOCK_NCHAN];
    int16_t  slow[AS11_BLOCK_NCHAN][AS11_BLOCK_SLOW];
    int64_t  expect_ms;                     /* the next second's start on the machine's clock */
} as11_block_t;

void as11_block_init(as11_block_t *b);

/* One second (a one-second CDS1 block of n bytes). When a block is finished
 * (full, or closed by a gap before this second) it is encoded into out and
 * true is returned with its length, start and seconds; the second is then in
 * the next block. A frame that is not CDS1 is ignored (false). */
bool as11_block_feed(as11_block_t *b, const uint8_t *f, size_t n,
                     uint8_t *out, size_t cap, size_t *out_len, int64_t *start_ms, uint16_t *seconds);

/* The block in hand, however short (the stream ended): encoded into out and
 * emptied. False when it holds nothing. */
bool as11_block_flush(as11_block_t *b, uint8_t *out, size_t cap, size_t *out_len,
                      int64_t *start_ms, uint16_t *seconds);

/* Seconds in the block in hand. */
int as11_block_seconds(const as11_block_t *b);
