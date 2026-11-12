/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/fdt.h>
#include <lk/memory_map.h>
struct pearl_wifi_memory {
    struct lk_memory_range emi, scp, reservation, dma;
};
/* Immutable current-boot FDT only. No physical memory access or constants
 * for dynamically allocated bases. Output remains unchanged on failure. */
int pearl_wifi_memory_read(const struct lk_fdt *,struct pearl_wifi_memory *);
int pearl_wifi_memory_valid(const struct pearl_wifi_memory *);
/* Require RAM-backed exclusions and no overlap with any usable LK extent. */
int pearl_wifi_memory_owned(const struct lk_memory_map *,const struct pearl_wifi_memory *);
