/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
#include <stddef.h>
/* Read-only signature of the finite test's 1024-word output. No repair or
 * cache maintenance: retain correct/poison/other counts as diagnostic facts. */
struct pearl_gpu_readback {
    unsigned correct, poison, other;
    uint32_t head[8], correct_mask[32];
};
static inline int pearl_gpu_readback_sample(const volatile uint32_t *words,
                                           size_t count,
                                           struct pearl_gpu_readback *report)
{
    if (!words || !report || count != 1024) return -1;
    report->correct = report->poison = report->other = 0;
    for (unsigned i = 0; i < 32; ++i) report->correct_mask[i] = 0;
    for (unsigned i = 0; i < 1024; ++i) {
        uint32_t value = words[i];
        if (i < 8) report->head[i] = value;
        if (value == i * i + 7U) {
            ++report->correct;
            report->correct_mask[i >> 5] |= 1U << (i & 31);
        } else if (value == 0xdeadbeefU) ++report->poison;
        else ++report->other;
    }
    return 0;
}
