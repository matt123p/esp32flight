#pragma once
#include <stdint.h>

/* Anchor at the start of each request. Skip elapsed slots without
 * issuing back-to-back requests to compensate for a slow provider. */
static inline int poll_wait_ms(int64_t start, int64_t now, int period)
{
    int64_t elapsed = now - start;
    int phase = (int)(elapsed % period);
    return elapsed && !phase ? 1 : period - phase;
}
