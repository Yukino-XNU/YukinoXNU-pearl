/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <lk/types.h>

#define PEARL_CSF_POOL_BYTES 0x400000U
#define PEARL_CSF_FW_BYTES 258048U
#define PEARL_CSF_MAX_REGIONS 24U
#define PEARL_CSF_MAX_TABLES 32U
#define PEARL_CSF_PAGE 4096U

struct pearl_csf_region {
    lk_u32 start, end, flags, offset;
};
struct pearl_csf_plan {
    unsigned char *pool;
    lk_u64 pa, root;
    lk_u32 bytes, used, regions, tables, pages, traces;
    lk_u32 table_offsets[PEARL_CSF_MAX_TABLES];
    struct pearl_csf_region region[PEARL_CSF_MAX_REGIONS];
};

/* Bounded preparation only: no MMIO, allocation or physical address discovery.
 * The caller must validate exclusive ownership of pool/PA before calling. */
int pearl_csf_prepare(struct pearl_csf_plan *, const unsigned char *, unsigned,
                      void *, lk_u64, unsigned);
void *pearl_csf_address(const struct pearl_csf_plan *, lk_u32, unsigned, int);
int pearl_csf_private_init(struct pearl_csf_plan *, void *, lk_u64, unsigned);
int pearl_csf_add_region(struct pearl_csf_plan *, unsigned, unsigned, unsigned);
/* 1=all requested checks passed and cleanly stopped; 0=clean skip/failure;
 * -1=stop/detach/power state uncertain, retain the outer GPUEB reference. */
int pearl_csf_probe(unsigned, int (*)(void *), void (*)(void *), void *);
