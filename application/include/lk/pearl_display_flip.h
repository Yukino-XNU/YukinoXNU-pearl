/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* CPU MMIO diagnostic backend for the inherited MT6895 video-mode pipe.
 * All entry points are serialized by the framebuffer workloop. One poll
 * performs bounded reads/writes; it never waits for the next frame. */
#define PEARL_SCANOUT_PLANES 16U
#define PEARL_SCANOUT_WIDTH 1080U
#define PEARL_SCANOUT_HEIGHT 2460U
#define PEARL_SCANOUT_DSI_BASE 0x14017000ULL
#define PEARL_SCANOUT_DSI_INTSTA 0x0cU
#define PEARL_SCANOUT_FRAME_DONE (1U << 4)

enum pearl_scanout_phase {
    PEARL_SCANOUT_IDLE,
    PEARL_SCANOUT_PENDING,
    PEARL_SCANOUT_SUBMITTED,
    PEARL_SCANOUT_OBSERVED,
    PEARL_SCANOUT_RETIRED,
    PEARL_SCANOUT_RESTORE_PENDING,
    PEARL_SCANOUT_RESTORE_SUBMITTED,
    PEARL_SCANOUT_RESTORE_OBSERVED,
    PEARL_SCANOUT_RESTORED,
    PEARL_SCANOUT_FAILED
};
enum pearl_scanout_result {
    PEARL_SCANOUT_WAITING = 0,
    PEARL_SCANOUT_PRESENTED = 1,
    PEARL_SCANOUT_RECOVERED = 2,
    /* No address write occurred. The confirmed current front is still valid. */
    PEARL_SCANOUT_REFUSED = -1,
    /* A buffer may still be fetched: retain both allocations, stop CPU writes. */
    PEARL_SCANOUT_UNSAFE = -2
};
enum pearl_scanout_error {
    PEARL_SCANOUT_ERROR_NONE,
    PEARL_SCANOUT_ERROR_ARGUMENT,
    PEARL_SCANOUT_ERROR_IO,
    PEARL_SCANOUT_ERROR_ACK,
    PEARL_SCANOUT_ERROR_LAYOUT,
    PEARL_SCANOUT_ERROR_TIMEOUT,
    PEARL_SCANOUT_ERROR_CANCELLED
};
struct pearl_scanout_plane {
    lk_u64 base;
    unsigned layer;
    lk_u64 source, orig_source;
    lk_u32 offset, pitch;
    lk_u32 orig_offset, orig_pitch;
    lk_u32 x, width, height;
};
struct pearl_scanout_report {
    lk_u64 generation, events, submitted_event, observed_event;
    lk_u64 from, to, started_ns, submitted_ns, observed_ns, retired_ns;
    lk_u32 phase, error, period_us, touched;
    lk_u32 ack_before, ack_after, observed_active;
};
struct pearl_scanout_transaction {
    lk_u64 physical, original_physical;
    unsigned count;
    struct pearl_scanout_plane plane[PEARL_SCANOUT_PLANES];
    struct pearl_scanout_report report;
    lk_u64 deadline_ns, edge_ns;
    lk_u32 target_pitch;
    lk_u32 paused;
    lk_u32 shadow_latch;
    lk_u32 shadow_submitted;
    lk_u32 fast_vfp;
    lk_u64 vfp_eof_ns;
    int result;
};
struct pearl_scanout_ops {
    int (*read)(void *, lk_u64, lk_u32, lk_u32 *);
    int (*write)(void *, lk_u64, lk_u32, lk_u32);
    lk_u64 (*now_ns)(void *);
    int (*blank)(void *);
    void *context;
    /* Optional observation of both pipes scanning active lines after blank. */
    int (*active)(void *);
    /* Optional short (<3 us) local IRQ disable around dual-pipe OVL writes. */
    int (*irq_disable)(void *);
    void (*irq_restore)(void *, int);
};

/* Period for the verified inherited line clock (60 Hz at 3810 lines).
 * Unknown horizontal/vertical timing is rejected instead of guessed. */
lk_u32 pearl_scanout_period_us(lk_u32 con, lk_u32 mode, lk_u32 vsa,
    lk_u32 vbp, lk_u32 vfp, lk_u32 vact, lk_u32 hfp);
int pearl_scanout_begin(struct pearl_scanout_transaction *,
    const struct pearl_scanout_ops *, lk_u64 from, lk_u64 to,
    lk_u32 pitch, lk_u32 period_us);
int pearl_scanout_poll(struct pearl_scanout_transaction *,
    const struct pearl_scanout_ops *);
/* A submitted cancellation follows the same fresh-EOF restoration protocol.
 * PEARL_SCANOUT_RECOVERED is the only permission to release/reset both fronts. */
int pearl_scanout_restore(struct pearl_scanout_transaction *,
    const struct pearl_scanout_ops *);
/* Display sleep retains both buffers. Cancel an unwritten generation while
 * keeping the confirmed current front, even if it is the allocated buffer.
 * REFUSED/CANCELLED with touched=0 permits discarding only the queued flip;
 * teardown must still use restore before releasing either allocation.
 * Already-written generations remain pinned and paused until poll resumes
 * after wake; time spent asleep does not consume their active deadline. */
int pearl_scanout_cancel(struct pearl_scanout_transaction *,
    const struct pearl_scanout_ops *);

#ifdef __cplusplus
}
#endif
