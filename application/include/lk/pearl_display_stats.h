#pragma once

#include <stdint.h>

/* Snapshot of the Pearl display/page-flip counters.  The framebuffer keeps
 * the authoritative values under its IOLock; pearl_display_stats() copies
 * them without changing driver state. */
struct pearl_display_stats {
    uint64_t flips;
    uint64_t fails;
    uint64_t recoveries;
    uint64_t pending_ns;
    uint64_t confirm_ns;
    uint64_t max_wait_ns;
    uint64_t generation;
    uint64_t frames;
    uint64_t cpu_frames;
    uint64_t vblank_copies;
    uint64_t vblank_fallbacks;
    uint64_t vblank_drops;
    uint64_t vblank_overruns;
    uint64_t max_vblank_wait_ns;
    uint64_t vsync_count;
    uint64_t vsync_skipped;
    uint64_t vsync_max_gap_ns;
    uint64_t vsync_max_late_ns;
    uint64_t swaps;
    uint64_t gpu_waits;
    uint64_t blit_jobs;
    uint64_t blit_ns;
    uint64_t blit_max_ns;
    uint64_t blit_tail_ns;
    uint64_t blit_tail_max_ns;
    uint64_t flush_ns;
    uint64_t flush_max_ns;
    uint64_t blit_slice_max_ns;
};

#ifdef __cplusplus
extern "C" {
#endif

/* Returns 0 and fills *out when the display driver is up, -1 otherwise. */
int pearl_display_stats(struct pearl_display_stats *out);

#ifdef __cplusplus
}
#endif
