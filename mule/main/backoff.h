/**
 * @file backoff.h
 * @brief Exponential retry delay with a ceiling, for retries that never stop.
 *
 * Pure (no ESP-IDF headers) so it can be tested on the host:
 *   cc -I miner/main miner/test/host/test_backoff.c miner/main/backoff.c -o /tmp/t && /tmp/t
 */

#ifndef BACKOFF_H
#define BACKOFF_H

#include <stdint.h>

/**
 * @brief Delay before the n-th retry in a row (n >= 1; n = 0 is treated as 1).
 *
 * first_ms for the first retry, doubling on each one after, then cap_ms for
 * every retry from there on. Never gives up: the caller keeps retrying at the
 * ceiling and resets n when a try succeeds.
 */
uint32_t backoff_delay_ms(uint32_t n, uint32_t first_ms, uint32_t cap_ms);

#endif /* BACKOFF_H */
