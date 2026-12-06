/* SPDX-License-Identifier: MIT */
#include <lk/pearl_display_flip.h>

#define OVL_SRC_CON 0x2cU
#define OVL_SIZE(l) (0x38U + 0x20U * (l))
#define OVL_OFFSET(l) (0x3cU + 0x20U * (l))
#define OVL_PITCH_HIGH(l) (0x40U + 0x20U * (l))
#define OVL_PITCH(l) (0x44U + 0x20U * (l))
#define OVL_ADDR(l) (0xf40U + 0x20U * (l))
#define OVL_ADDR_HIGH(l) (0xf4cU + 0x20U * (l))
#define ADDRESS_LIMIT (1ULL << 36)

lk_u32 pearl_scanout_period_us(lk_u32 con, lk_u32 mode, lk_u32 vsa,
    lk_u32 vbp, lk_u32 vfp, lk_u32 vact, lk_u32 hfp)
{
    /* The inherited controller reads the saved shadow control 0x01000000,
     * despite the live video stream. Do not infer readiness from EN alone;
     * active fetch/blank and independently acknowledged EOFs gate writes. */
    if (((con & 7U) != 2U && con != 0x01000000U) || con == 0xffffffffU ||
        mode != 1U || vsa != 8U || vbp != 12U ||
        vact != PEARL_SCANOUT_HEIGHT) return 0;

    /* Stock 120 Hz uses its own horizontal timing and clock. This is the
     * nominal period of an inherited mode, not an EOF interval measurement. */
    if (hfp == 380U && vfp == 60U) return 8334U;
    if (hfp != 972U || vfp > 5160U) return 0;
    lk_u32 lines = vsa + vbp + vfp + vact;
    return (lk_u32)(((lk_u64)lines * 1000000ULL + 228599U) / 228600ULL);
}

static int valid_ops(const struct pearl_scanout_ops *ops)
{
    return ops && ops->read && ops->write && ops->now_ns && ops->blank;
}

static lk_u64 frame_limit(const struct pearl_scanout_transaction *t)
{
    /* Allow at least 50 ms (3 frames at 60 Hz, 4.5 at 90 Hz, 6 at 120 Hz)
     * so high-refresh narrow VFP blanking windows during wake/load do not
     * spuriously time out and quarantine scanout. Bounded to 100 ms. */
    lk_u64 ns = (lk_u64)t->report.period_us * 3000ULL;
    if (ns < 50000000ULL) ns = 50000000ULL;
    return ns > 100000000ULL ? 100000000ULL : ns;
}

static int fail(struct pearl_scanout_transaction *t, unsigned error)
{
    t->report.error = error;
    t->report.phase = PEARL_SCANOUT_FAILED;
    t->result = t->report.touched ? PEARL_SCANOUT_UNSAFE : PEARL_SCANOUT_REFUSED;
    return t->result;
}

/* INTSTA is W0C. Ones preserve every bit except our FRAME_DONE ownership.
 * A readback must see zero before this edge can arm another generation.
 * A sticky bit (or an event racing the ACK) never completes a transaction. */
static int take_eof(struct pearl_scanout_transaction *t, const struct pearl_scanout_ops *ops)
{
    lk_u32 before, after;
    if (ops->read(ops->context, PEARL_SCANOUT_DSI_BASE, PEARL_SCANOUT_DSI_INTSTA, &before))
        return -PEARL_SCANOUT_ERROR_IO;
    if (!(before & PEARL_SCANOUT_FRAME_DONE)) return 0;
    if (ops->write(ops->context, PEARL_SCANOUT_DSI_BASE, PEARL_SCANOUT_DSI_INTSTA,
            (lk_u32)~PEARL_SCANOUT_FRAME_DONE) ||
        ops->read(ops->context, PEARL_SCANOUT_DSI_BASE, PEARL_SCANOUT_DSI_INTSTA, &after))
        return -PEARL_SCANOUT_ERROR_IO;
    t->report.ack_before = before;
    t->report.ack_after = after;
    if (after & PEARL_SCANOUT_FRAME_DONE) return -PEARL_SCANOUT_ERROR_ACK;
    ++t->report.events;
    return 1;
}

static int check_planes(const struct pearl_scanout_transaction *t,
    const struct pearl_scanout_ops *ops, int target, int restoring)
{
    for (unsigned i = 0; i < t->count; ++i) {
        const struct pearl_scanout_plane *p = &t->plane[i];
        lk_u32 enabled, size, offset, pitch_hi, pitch_lo, high, low;
        if (p->layer >= 4U || !p->width || p->width > PEARL_SCANOUT_WIDTH ||
            p->height != PEARL_SCANOUT_HEIGHT || p->x + p->width > PEARL_SCANOUT_WIDTH)
            return -PEARL_SCANOUT_ERROR_LAYOUT;
        if (ops->read(ops->context, p->base, OVL_SRC_CON, &enabled) ||
            ops->read(ops->context, p->base, OVL_SIZE(p->layer), &size) ||
            ops->read(ops->context, p->base, OVL_OFFSET(p->layer), &offset) ||
            ops->read(ops->context, p->base, OVL_PITCH_HIGH(p->layer), &pitch_hi) ||
            ops->read(ops->context, p->base, OVL_PITCH(p->layer), &pitch_lo) ||
            ops->read(ops->context, p->base, OVL_ADDR(p->layer), &low) ||
            ops->read(ops->context, p->base, OVL_ADDR_HIGH(p->layer), &high))
            return -PEARL_SCANOUT_ERROR_IO;
        lk_u64 source = ((lk_u64)(high & 0xfU) << 32) | low;
        lk_u32 pitch = ((pitch_hi & 0xfU) << 16) | (pitch_lo & 0xffffU);
        if (!(enabled & (1U << p->layer)) || (size & 0x1fffU) != p->width ||
            ((size >> 16) & 0x1fffU) != p->height || offset != p->orig_offset)
            return -PEARL_SCANOUT_ERROR_LAYOUT;
        /* Restoration may follow a partial write: geometry must match,
         * but the source/pitch can be a mixture of both retained buffers. */
        if (!target && restoring) continue;
        lk_u64 expected = target ? (restoring ? p->orig_source : t->report.to + p->x * 4U) : p->source;
        lk_u32 expected_pitch = target ? (restoring ? p->orig_pitch : t->target_pitch) : p->pitch;
        if (source != expected || pitch != expected_pitch) return -PEARL_SCANOUT_ERROR_LAYOUT;
    }
    return 0;
}

static int request_restore(struct pearl_scanout_transaction *t,
    const struct pearl_scanout_ops *ops, unsigned error);
static int program_planes(struct pearl_scanout_transaction *t,
    const struct pearl_scanout_ops *ops, int restoring, int require_blank);

static int request_restore(struct pearl_scanout_transaction *t,
    const struct pearl_scanout_ops *ops, unsigned error)
{
    t->report.error = error;
    t->report.phase = PEARL_SCANOUT_RESTORE_PENDING;
    t->paused = 0;
    t->deadline_ns = ops->now_ns(ops->context) + frame_limit(t);
    t->result = PEARL_SCANOUT_WAITING;
    /* Discard everything that could predate restoration. */
    int edge = take_eof(t, ops);
    if (edge < 0) return fail(t, (unsigned)-edge);
    return t->result;
}

int pearl_scanout_begin(struct pearl_scanout_transaction *t,
    const struct pearl_scanout_ops *ops, lk_u64 from, lk_u64 to,
    lk_u32 pitch, lk_u32 period_us)
{
    if (!t || !valid_ops(ops)) return PEARL_SCANOUT_REFUSED;
    if (t->result == PEARL_SCANOUT_UNSAFE ||
        (t->report.phase != PEARL_SCANOUT_IDLE && t->report.phase != PEARL_SCANOUT_RETIRED &&
         t->report.phase != PEARL_SCANOUT_RESTORED && t->report.phase != PEARL_SCANOUT_FAILED))
        return PEARL_SCANOUT_REFUSED;
    lk_u64 generation = t->report.generation + 1, events = t->report.events;
    struct pearl_scanout_report report = {0};
    report.generation = generation;
    report.events = events;
    report.from = from;
    report.to = to;
    report.started_ns = ops->now_ns(ops->context);
    report.period_us = period_us;
    t->report = report;
    t->paused = 0;
    t->shadow_submitted = 0;
    t->result = PEARL_SCANOUT_WAITING;
    if (!t->count || t->count > PEARL_SCANOUT_PLANES || from != t->physical ||
        !to || from == to || (to & 0xfU) || pitch < PEARL_SCANOUT_WIDTH * 4U ||
        pitch > 0xfffffU || (pitch & 0xfU) || to >= ADDRESS_LIMIT ||
        (lk_u64)pitch * PEARL_SCANOUT_HEIGHT > ADDRESS_LIMIT - to ||
        period_us < 5000U || period_us > 33334U)
        return fail(t, PEARL_SCANOUT_ERROR_ARGUMENT);
    int checked = check_planes(t, ops, 0, 0);
    if (checked < 0) return fail(t, (unsigned)-checked);
    t->target_pitch = pitch;
    t->report.phase = PEARL_SCANOUT_PENDING;
    t->deadline_ns = t->report.started_ns + frame_limit(t);
    /* The request never consumes an inherited old status as its submission
     * boundary. New EOFs are serviced by subsequent timer polls, except when
     * fast_vfp chains a pre-staged flip within the same fresh VFP blanking
     * window that just retired the previous front (<= 120 us after its EOF). */
    int edge = take_eof(t, ops);
    if (edge < 0) return fail(t, (unsigned)-edge);
    if (t->fast_vfp && t->vfp_eof_ns != 0 &&
        t->report.started_ns >= t->vfp_eof_ns &&
        (t->report.started_ns - t->vfp_eof_ns) <= 120000ULL &&
        ops->blank(ops->context) == 1) {
        int programmed = program_planes(t, ops, 0, 1);
        if (programmed == 0) {
            int drained = take_eof(t, ops);
            if (drained < 0) return request_restore(t, ops, (unsigned)-drained);
            t->vfp_eof_ns = 0;
            t->report.submitted_event = t->report.events;
            t->report.submitted_ns = ops->now_ns(ops->context);
            t->deadline_ns = t->report.submitted_ns + frame_limit(t);
            t->report.phase = PEARL_SCANOUT_SUBMITTED;
            return PEARL_SCANOUT_WAITING;
        }
        if (programmed < 0) {
            t->vfp_eof_ns = 0;
            if (t->report.touched) return request_restore(t, ops, (unsigned)-programmed);
            return fail(t, (unsigned)-programmed);
        }
    }
    t->vfp_eof_ns = 0;
    return PEARL_SCANOUT_WAITING;
}

/* Return 1 if blank closed before any stores, or a negative error if the
 * operation failed. Readback may continue into active scanout. When
 * require_blank is 0, target OVL address registers are hardware shadow-buffered
 * and latch cleanly at the next VSync without waiting for the narrow VFP window. */
static int program_planes(struct pearl_scanout_transaction *t,
    const struct pearl_scanout_ops *ops, int restoring, int require_blank)
{
    lk_u32 high[PEARL_SCANOUT_PLANES], pitch_high[PEARL_SCANOUT_PLANES];
    lk_u32 pitch_low[PEARL_SCANOUT_PLANES];
    /* Resolve all RMW values before the first write, preserving unowned bits. */
    for (unsigned i = 0; i < t->count; ++i) {
        const struct pearl_scanout_plane *p = &t->plane[i];
        if (ops->read(ops->context, p->base, OVL_ADDR_HIGH(p->layer), &high[i]) ||
            ops->read(ops->context, p->base, OVL_PITCH_HIGH(p->layer), &pitch_high[i]) ||
            ops->read(ops->context, p->base, OVL_PITCH(p->layer), &pitch_low[i]))
            return -PEARL_SCANOUT_ERROR_IO;
    }
    int irq_state = 0;
    if (ops->irq_disable) irq_state = ops->irq_disable(ops->context);
    if (require_blank && ops->blank(ops->context) != 1) {
        if (ops->irq_restore) ops->irq_restore(ops->context, irq_state);
        return 1;
    }
    for (unsigned i = 0; i < t->count; ++i) {
        const struct pearl_scanout_plane *p = &t->plane[i];
        lk_u64 address = restoring ? p->orig_source : t->report.to + p->x * 4U;
        lk_u32 pitch = restoring ? p->orig_pitch : t->target_pitch;
        lk_u32 addr_hi = (high[i] & ~0xfU) | (lk_u32)((address >> 32) & 0xfU);
        lk_u32 pitch_hi = (pitch_high[i] & ~0xfU) | ((pitch >> 16) & 0xfU);
        lk_u32 pitch_lo = (pitch_low[i] & ~0xffffU) | (pitch & 0xffffU);
        t->report.touched = 1;
        if (ops->write(ops->context, p->base, OVL_ADDR(p->layer), (lk_u32)address) ||
            (addr_hi != high[i] && ops->write(ops->context, p->base, OVL_ADDR_HIGH(p->layer), addr_hi)) ||
            (pitch_hi != pitch_high[i] && ops->write(ops->context, p->base, OVL_PITCH_HIGH(p->layer), pitch_hi)) ||
            (pitch_lo != pitch_low[i] && ops->write(ops->context, p->base, OVL_PITCH(p->layer), pitch_lo))) {
            if (ops->irq_restore) ops->irq_restore(ops->context, irq_state);
            return -PEARL_SCANOUT_ERROR_IO;
        }
    }
    int still_blank = require_blank ? ops->blank(ops->context) : 1;
    if (ops->irq_restore) ops->irq_restore(ops->context, irq_state);
    if (require_blank && still_blank != 1) return -PEARL_SCANOUT_ERROR_TIMEOUT;
    return check_planes(t, ops, 1, restoring);
}

int pearl_scanout_restore(struct pearl_scanout_transaction *t, const struct pearl_scanout_ops *ops)
{
    if (!t || !valid_ops(ops) || !t->count) return PEARL_SCANOUT_UNSAFE;
    if (t->result == PEARL_SCANOUT_UNSAFE) return t->result;
    if (t->report.phase >= PEARL_SCANOUT_RESTORE_PENDING &&
        t->report.phase <= PEARL_SCANOUT_RESTORE_OBSERVED) return PEARL_SCANOUT_WAITING;
    if (!t->report.touched && t->physical == t->original_physical) {
        t->report.phase = PEARL_SCANOUT_RESTORED;
        t->report.error = PEARL_SCANOUT_ERROR_CANCELLED;
        t->report.retired_ns = ops->now_ns(ops->context);
        t->result = PEARL_SCANOUT_RECOVERED;
        return t->result;
    }
    /* Even a retired frame can still be the active allocated front. */
    t->report.touched = 1;
    return request_restore(t, ops, PEARL_SCANOUT_ERROR_CANCELLED);
}

int pearl_scanout_cancel(struct pearl_scanout_transaction *t, const struct pearl_scanout_ops *ops)
{
    if (!t || !valid_ops(ops) || !t->count) return PEARL_SCANOUT_UNSAFE;
    if (t->result == PEARL_SCANOUT_UNSAFE) return t->result;
    if (t->report.phase == PEARL_SCANOUT_PENDING && !t->report.touched) {
        /* No address write belongs to this generation. Rewinding a previous,
         * already-confirmed allocated front would add a needless EOF-dependent
         * transaction just as the screen goes off. Keep both buffers retained. */
        int checked = check_planes(t, ops, 0, 0);
        if (checked < 0) {
            t->report.touched = 1; /* uncertain external ownership: pin both */
            return fail(t, (unsigned)-checked);
        }
        return fail(t, PEARL_SCANOUT_ERROR_CANCELLED);
    }
    if (t->result == PEARL_SCANOUT_WAITING) {
        /* Both allocations stay retained. The controller can stop producing
         * EOFs during sleep; do not write restore addresses or age an active
         * frame deadline while it is off. poll() resumes the same transaction. */
        t->paused = 1;
    }
    return t->result;
}

int pearl_scanout_poll(struct pearl_scanout_transaction *t, const struct pearl_scanout_ops *ops)
{
    if (!t || !valid_ops(ops)) return PEARL_SCANOUT_UNSAFE;
    if (t->result != PEARL_SCANOUT_WAITING) return t->result;
    unsigned phase = t->report.phase;
    if (phase == PEARL_SCANOUT_IDLE) return PEARL_SCANOUT_REFUSED;
    int restoring = phase >= PEARL_SCANOUT_RESTORE_PENDING && phase <= PEARL_SCANOUT_RESTORE_OBSERVED;
    lk_u64 now = ops->now_ns(ops->context);
    if (t->paused) {
        t->paused = 0;
        t->deadline_ns = now + frame_limit(t);
    }
    if (now > t->deadline_ns) {
        if (t->report.touched && !restoring)
            return request_restore(t, ops, PEARL_SCANOUT_ERROR_TIMEOUT);
        return fail(t, PEARL_SCANOUT_ERROR_TIMEOUT);
    }
    if (phase == PEARL_SCANOUT_OBSERVED || phase == PEARL_SCANOUT_RESTORE_OBSERVED) {
        int checked = check_planes(t, ops, 1, restoring);
        if (checked < 0) {
            if (!restoring) return request_restore(t, ops, (unsigned)-checked);
            return fail(t, (unsigned)-checked);
        }
        for (unsigned i = 0; i < t->count; ++i) {
            struct pearl_scanout_plane *p = &t->plane[i];
            p->source = restoring ? p->orig_source : t->report.to + p->x * 4U;
            p->pitch = restoring ? p->orig_pitch : t->target_pitch;
        }
        t->physical = restoring ? t->original_physical : t->report.to;
        t->report.retired_ns = now;
        t->report.phase = restoring ? PEARL_SCANOUT_RESTORED : PEARL_SCANOUT_RETIRED;
        t->report.touched = 0;
        t->result = restoring ? PEARL_SCANOUT_RECOVERED : PEARL_SCANOUT_PRESENTED;
        return t->result;
    }
    /* On MT6895 OVL4/OVL6, layer address registers are hardware shadow-buffered
     * and latch cleanly at the next VSync. After flip #1 establishes EOF health
     * (events > 0), submit shadow writes immediately without waiting for the
     * narrow 197 us VFP blanking window, then retire on the next real post-write EOF. */
    if (phase == PEARL_SCANOUT_PENDING && t->shadow_latch && t->report.events > 0) {
        int checked = check_planes(t, ops, 0, 0);
        if (!checked) checked = program_planes(t, ops, 0, 0);
        if (checked < 0) {
            if (t->report.touched) return request_restore(t, ops, (unsigned)-checked);
            return fail(t, (unsigned)-checked);
        }
        int drained = take_eof(t, ops);
        if (drained < 0) return request_restore(t, ops, (unsigned)-drained);
        t->shadow_submitted = 1;
        t->report.submitted_event = t->report.events;
        t->report.submitted_ns = ops->now_ns(ops->context);
        t->deadline_ns = t->report.submitted_ns + frame_limit(t);
        t->report.phase = PEARL_SCANOUT_SUBMITTED;
        return PEARL_SCANOUT_WAITING;
    }
    int edge = take_eof(t, ops);
    if (edge < 0) {
        if (t->report.touched && !restoring) return request_restore(t, ops, (unsigned)-edge);
        return fail(t, (unsigned)-edge);
    }
    if (!edge) {
        /* The post-write sample was still in blank. Once both pipelines have
         * advanced into active scanout, the old front can be retired without
         * waiting a whole frame. Applies to blank-submitted flips and restores
         * only; shadow-submitted flips must wait for a genuine post-write EOF. */
        if (((phase == PEARL_SCANOUT_SUBMITTED && !t->shadow_submitted) ||
             phase == PEARL_SCANOUT_RESTORE_SUBMITTED) &&
            ops->active && ops->active(ops->context) == 1) {
            t->report.observed_active = 1;
            t->report.observed_event = t->report.events;
            t->report.observed_ns = ops->now_ns(ops->context);
            t->report.phase = restoring ? PEARL_SCANOUT_RESTORE_OBSERVED : PEARL_SCANOUT_OBSERVED;
        }
        return PEARL_SCANOUT_WAITING;
    }
    t->edge_ns = ops->now_ns(ops->context);
    if (phase == PEARL_SCANOUT_PENDING || phase == PEARL_SCANOUT_RESTORE_PENDING) {
        /* Polling can observe a latched EOF late. Both pipes must still be
         * in the blank interval before direct writes are allowed. */
        if (ops->blank(ops->context) != 1) return PEARL_SCANOUT_WAITING;
        int checked = check_planes(t, ops, 0, restoring);
        if (!checked) checked = program_planes(t, ops, restoring, 1);
        if (checked > 0) return PEARL_SCANOUT_WAITING;
        if (checked < 0) {
            if (t->report.touched && !restoring) return request_restore(t, ops, (unsigned)-checked);
            return fail(t, (unsigned)-checked);
        }
        /* Drain any edge that raced address writes/readback. Only a later,
         * independently cleared event can retire the previous front. */
        edge = take_eof(t, ops);
        if (edge < 0) {
            if (!restoring) return request_restore(t, ops, (unsigned)-edge);
            return fail(t, (unsigned)-edge);
        }
        t->report.submitted_event = t->report.events;
        t->report.submitted_ns = ops->now_ns(ops->context);
        t->deadline_ns = t->report.submitted_ns + frame_limit(t);
        t->report.phase = restoring ? PEARL_SCANOUT_RESTORE_SUBMITTED : PEARL_SCANOUT_SUBMITTED;
        return PEARL_SCANOUT_WAITING;
    }
    if (phase == PEARL_SCANOUT_SUBMITTED || phase == PEARL_SCANOUT_RESTORE_SUBMITTED) {
        int checked = check_planes(t, ops, 1, restoring);
        if (checked < 0) {
            if (!restoring) return request_restore(t, ops, (unsigned)-checked);
            return fail(t, (unsigned)-checked);
        }
        t->report.observed_event = t->report.events;
        t->report.observed_ns = t->edge_ns;
        if (t->fast_vfp && !restoring) {
            for (unsigned i = 0; i < t->count; ++i) {
                struct pearl_scanout_plane *p = &t->plane[i];
                p->source = t->report.to + p->x * 4U;
                p->pitch = t->target_pitch;
            }
            t->physical = t->report.to;
            t->report.retired_ns = t->edge_ns;
            t->report.phase = PEARL_SCANOUT_RETIRED;
            t->report.touched = 0;
            t->vfp_eof_ns = t->edge_ns;
            t->result = PEARL_SCANOUT_PRESENTED;
            return t->result;
        }
        t->report.phase = restoring ? PEARL_SCANOUT_RESTORE_OBSERVED : PEARL_SCANOUT_OBSERVED;
        return PEARL_SCANOUT_WAITING;
    }
    return fail(t, PEARL_SCANOUT_ERROR_ARGUMENT);
}
