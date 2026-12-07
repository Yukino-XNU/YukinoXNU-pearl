/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>
#include <lk/pearl_display_flip.h>

#ifdef __cplusplus
extern "C" {
#endif

/* D0 is observation, not KMS ownership or a completed page flip. The DMA
 * addresses below remain in the display device's address space. */
#define PEARL_DISPLAY_BLOCKS 19U
#define PEARL_DISPLAY_REGS 48U
enum pearl_display_kind { PEARL_DISP_OVL, PEARL_DISP_RDMA,
    PEARL_DISP_MUTEX, PEARL_DISP_DSC, PEARL_DISP_DSI, PEARL_DISP_CONFIG, PEARL_DISP_LARB };
enum pearl_display_sample_state { PEARL_DISP_SKIPPED, PEARL_DISP_COMPLETE,
    PEARL_DISP_READ_FAILED };
struct pearl_display_register { lk_u32 offset, value; };
struct pearl_display_block {
    lk_u64 base;
    lk_u32 kind, pipe, layers, state, count;
    struct pearl_display_register regs[PEARL_DISPLAY_REGS];
};
struct pearl_display_snapshot {
    lk_u32 power[3], protect_enable[2], protect_ready[2];
    lk_u32 clocks[2][3], pipe_ready[2];
    lk_u32 prerequisites_valid, stable;
    struct pearl_display_block blocks[PEARL_DISPLAY_BLOCKS];
};
/* Only this callback can access hardware. There is deliberately no write
 * callback. A failed read leaves its block incomplete. */
typedef int (*pearl_display_read32)(void *, lk_u64, lk_u32, lk_u32 *);
int pearl_display_snapshot_capture(pearl_display_read32, void *,
    struct pearl_display_snapshot *);

/* Short, passive timing observations. Valid masks mean registers were read,
 * never that a surface is ready or that a new frame completed. */
#define PEARL_DISPLAY_TIMING_OVLS 4U
struct pearl_display_timing {
    lk_u32 prerequisites_valid, stable, pipe_readable[2];
    lk_u32 dsi_state, dsi_control, dsi_mode, dsi_vfp, dsi_vfp_valid;
    lk_u32 ovl_state[PEARL_DISPLAY_TIMING_OVLS];
    lk_u32 ovl_enable[PEARL_DISPLAY_TIMING_OVLS];
    lk_u32 ovl_roi[PEARL_DISPLAY_TIMING_OVLS], ovl_roi_valid_mask;
    lk_u32 rdma_state[2], rdma_global[2], rdma_in_line[2], rdma_out_line[2];
    lk_u32 rdma_line_valid_mask;
};
int pearl_display_timing_capture(pearl_display_read32, void *,
    struct pearl_display_timing *);

/* The query only observes OVL addresses and never changes layers/registers.
 * Matching an address does not prove its display-IOMMU translation or latch.
 * The opt-in FB uses a nonblocking CPU MMIO diagnostic transaction below;
 * GCE submission/completion is a separate, still-unimplemented backend. */
struct pearl_display_scanout {
    lk_u64 ovl_base;
    lk_u32 layers;
    lk_u32 addr;
    lk_u32 offset;
    lk_u32 pitch;
};
int pearl_display_prepare(lk_u64 physical);
int pearl_display_scanout_query(lk_u64 physical, struct pearl_display_scanout *);
int pearl_display_gce_init(void *buf_va, lk_u64 buf_pa, lk_u32 buf_bytes,
    void *pgd_va, lk_u64 pgd_pa, lk_u32 pgd_bytes);
int pearl_display_scanout_blank(void);
int pearl_display_scanout_begin(lk_u64 from, lk_u64 to, lk_u32 to_pitch,
    struct pearl_scanout_report *);
int pearl_display_scanout_poll(struct pearl_scanout_report *);
int pearl_display_scanout_restore(struct pearl_scanout_report *);
int pearl_display_scanout_cancel(struct pearl_scanout_report *);
int pearl_display_scanout_health(void);
int pearl_display_apply_boot_refresh(void);
void pearl_display_probe_present(void);

#ifdef __cplusplus
}
#endif
