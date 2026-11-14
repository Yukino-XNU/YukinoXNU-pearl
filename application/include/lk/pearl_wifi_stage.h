/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/pearl_wifi_firmware.h>
#include <lk/pearl_wifi_memory.h>
struct pearl_wifi_files { const unsigned char *rom,*ram; lk_u32 rom_bytes,ram_bytes; };
/* Two exact shipping firmware files, not the MT6639 five-file container.
 * verify must SHA256 the supplied bytes and compare the pinned digest. */
int pearl_wifi_files_open(const void *,lk_u64,
    int (*verify)(void *,const void *,lk_u32,const unsigned char[32]),void *,
    struct pearl_wifi_files *);
struct pearl_wifi_stage_io {
    void *context;
    int (*ready)(void *); /* CONN/WFSYS owned and powered, WM CPU held reset */
    int (*write)(void *,lk_u32,const unsigned char *,unsigned);
    int (*read)(void *,lk_u32,unsigned char *,unsigned);
};
struct pearl_wifi_stage_result { unsigned segments,bytes,failed_segment,failed_offset; };
/* Validate everything before the first write. Touch only the4 EMI spans,
 * verify every512B chunk, recheck reset/ownership before both write/read.
 * Never access SCP/DMA, initialize rings, remap EMI or release a CPU. */
int pearl_wifi_emi_stage(const struct pearl_wifi_emi_plan *,const struct pearl_wifi_memory *,
    const struct lk_memory_map *,const struct pearl_wifi_stage_io *,struct pearl_wifi_stage_result *);
/* Owned DMA reservation for the host WFDMA rings. Valid only after a
 * successful staging pass in the same CONN lifetime. */
int pearl_wifi_staged_dma(void *,lk_u64 *,lk_u32 *);
/* Pinned owner-image mapping plus the parsed non-EMI RAM regions. The
 * caller must remap [*source,*source+*source_size) before dereferencing
 * region data at *ram_offset+region.offset. */
int pearl_wifi_staged_ram(void *,lk_u64 *,lk_u32 *,struct lk_wifi_image *,lk_u32 *);
