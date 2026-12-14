/**
 * @file backoff.c
 * @brief Exponential retry delay with a ceiling. See backoff.h.
 */

#include "backoff.h"

uint32_t backoff_delay_ms(uint32_t n, uint32_t first_ms, uint32_t cap_ms)
{
    if (first_ms >= cap_ms) return cap_ms;
    /* Stop doubling at the cap instead of shifting by n, which overflows. */
    uint32_t delay = first_ms;
    for (uint32_t i = 1; i < n; i++) {
        delay *= 2;
        if (delay >= cap_ms) return cap_ms;
    }
    return delay;
}
