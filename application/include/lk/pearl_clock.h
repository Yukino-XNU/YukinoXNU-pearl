/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>

/* MT6895 register facts from Pearl's captured gpufreq / dvfsrc DT nodes.
 * One 4 KiB page contains both advertised 0x400-byte PLL windows. */
#define PEARL_CLOCK_PLL_BASE 0x13fa0000UL
#define PEARL_CLOCK_PLL_BYTES 0x1000U
#define PEARL_CLOCK_GPU_CON0 0x000U
#define PEARL_CLOCK_GPU_CON1 0x00cU
#define PEARL_CLOCK_STACK_CON0 0xc00U
#define PEARL_CLOCK_STACK_CON1 0xc0cU
#define PEARL_CLOCK_DVFSRC_BASE 0x1c00f000UL
#define PEARL_CLOCK_DVFSRC_BYTES 0x1000U
/* MT6895 uses the mt6983 register layout, not the older 0xd44 layout. */
#define PEARL_CLOCK_DVFSRC_CURRENT 0x5f0U

/* Configured PLL output, not a frequency-meter reading. The caller must
 * retain raw control/mux words and check power before interpreting it. */
static inline lk_u32 pearl_clock_pll_khz(lk_u32 con1)
{
    lk_u32 pcw=con1&0x3fffffU;
    lk_u32 shift=(con1>>24)&7U;
    if(!pcw || con1==0xffffffffU)return 0;
    lk_u64 khz=((lk_u64)pcw*26000U)>>14;
    khz>>=shift;
    return khz>=100000U && khz<=1900000U ? (lk_u32)khz:0;
}
