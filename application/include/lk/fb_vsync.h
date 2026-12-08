/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

/* Preserve the absolute notification cadence after late work. A deadline
 * still in the future is usable even if less than one blanking window away.
 * Zero period means that the display clock has not been initialized. */
static inline uint64_t
lk_fb_next_vsync(uint64_t now, uint64_t previous, uint64_t period,
                 uint64_t *skipped)
{
    *skipped = 0;
    if (!period) return 0;
    if (!previous) return now + period;
    uint64_t target = previous + period;
    if (target <= now) {
        *skipped = (now - target) / period + 1;
        target += *skipped * period;
    }
    return target;
}
