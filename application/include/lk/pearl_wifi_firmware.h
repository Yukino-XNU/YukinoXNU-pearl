/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include <lk/wifi.h>
#define PEARL_WIFI_EMI_USABLE 0x7e0000U
#define PEARL_WIFI_EMI_SEGMENTS (LK_WIFI_MAX_REGIONS+2)
struct pearl_wifi_emi_segment {
    const unsigned char *data;
    lk_u32 offset, size;
};
struct pearl_wifi_emi_plan {
    unsigned count;
    struct pearl_wifi_emi_segment segment[PEARL_WIFI_EMI_SEGMENTS];
    struct lk_wifi_image ram;
};
/* SOC7_0 b_t/E1 ROM header + Connac RAM tailer, per the shipping driver.
 * Produces bounded, non-overlapping spans only; no MMIO, copying to physical
 * memory, CPU release or RF. The caller must verify pinned file hashes and
 * exclusive ownership of the real CONN EMI reservation before staging. */
int pearl_wifi_emi_prepare(const void *rom,lk_u32 rom_bytes,
                           const void *ram,lk_u32 ram_bytes,lk_u32 emi_bytes,
                           struct pearl_wifi_emi_plan *);
