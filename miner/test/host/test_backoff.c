/*
 * Host test for the exponential retry delay.
 *
 *   cc -I miner/main miner/test/host/test_backoff.c miner/main/backoff.c -o /tmp/t && /tmp/t
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "backoff.h"

static int failures = 0;

static void expect(uint32_t n, uint32_t first, uint32_t cap, uint32_t want)
{
    uint32_t got = backoff_delay_ms(n, first, cap);
    if (got != want) {
        printf("FAIL n=%u first=%u cap=%u: got %u, want %u\n", n, first, cap, got, want);
        failures++;
    }
}

int main(void)
{
    /* The machine scan: 30 s doubling to a 5 min ceiling. */
    expect(1, 30000, 300000, 30000);
    expect(2, 30000, 300000, 60000);
    expect(3, 30000, 300000, 120000);
    expect(4, 30000, 300000, 240000);
    expect(5, 30000, 300000, 300000);
    expect(6, 30000, 300000, 300000);

    /* The mule's reconnects: 10 s doubling to the same ceiling. */
    expect(1, 10000, 300000, 10000);
    expect(5, 10000, 300000, 160000);
    expect(6, 10000, 300000, 300000);

    /* Stays at the cap, and a huge n does not overflow into a short delay. */
    expect(100, 30000, 300000, 300000);
    expect(UINT32_MAX, 30000, 300000, 300000);

    /* n = 0 behaves as the first retry; a first delay past the cap is the cap. */
    expect(0, 30000, 300000, 30000);
    expect(1, 400000, 300000, 300000);

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("backoff: all passed\n");
    return 0;
}
