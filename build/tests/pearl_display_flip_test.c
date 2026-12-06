/* SPDX-License-Identifier: MIT */
#include <lk/pearl_display_flip.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define FRONT 0xfe14f000ULL
#define BACK 0x54e08000ULL
#define PITCH 4352U
#define UNOWNED 0x80000780U
struct fixture {
    lk_u32 regs[2][1024], status;
    lk_u64 ns;
    unsigned reads, writes, plane_writes, fail_write, race_write;
    unsigned end_blank_read, end_blank_write;
    int blank, active, sticky, end_blank_on_readback;
};

static unsigned pipe(lk_u64 base)
{
    assert(base == 0x14004000ULL || base == 0x14404000ULL);
    return base == 0x14404000ULL;
}
static int read32(void *context, lk_u64 base, lk_u32 offset, lk_u32 *out)
{
    struct fixture *f = context;
    ++f->reads;
    if (f->reads == f->end_blank_read ||
        (f->end_blank_on_readback && f->plane_writes && base != PEARL_SCANOUT_DSI_BASE))
        f->blank = 0;
    assert(!(offset & 3U) && offset < 4096U);
    if (base == PEARL_SCANOUT_DSI_BASE) {
        assert(offset == PEARL_SCANOUT_DSI_INTSTA);
        *out = f->status;
    } else *out = f->regs[pipe(base)][offset / 4];
    return 0;
}
static int write32(void *context, lk_u64 base, lk_u32 offset, lk_u32 value)
{
    struct fixture *f = context;
    ++f->writes;
    if (base == PEARL_SCANOUT_DSI_BASE) {
        assert(offset == PEARL_SCANOUT_DSI_INTSTA);
        assert(value == (lk_u32)~PEARL_SCANOUT_FRAME_DONE);
        if (!f->sticky) f->status &= value; /* actual W0C semantics */
        assert((f->status & UNOWNED) == UNOWNED);
        return 0;
    }
    ++f->plane_writes;
    if (f->plane_writes == f->fail_write) return -1;
    assert(offset == 0xf40U || offset == 0xf4cU || offset == 0x40U || offset == 0x44U);
    f->regs[pipe(base)][offset / 4] = value;
    if (f->plane_writes == f->end_blank_write) f->blank = 0;
    if (f->plane_writes == f->race_write) f->status |= PEARL_SCANOUT_FRAME_DONE;
    return 0;
}
static lk_u64 now_ns(void *context) { return ((struct fixture *)context)->ns++; }
static int blank(void *context) { return ((struct fixture *)context)->blank; }
static int active(void *context) { return ((struct fixture *)context)->active; }
static struct pearl_scanout_ops ops(struct fixture *f)
{
    struct pearl_scanout_ops o = {read32, write32, now_ns, blank, f, active, NULL, NULL};
    return o;
}
static struct pearl_scanout_transaction setup(struct fixture *f)
{
    memset(f, 0, sizeof(*f));
    f->blank = 1; f->status = UNOWNED;
    struct pearl_scanout_transaction t = {0};
    t.physical = t.original_physical = FRONT; t.count = 2;
    for (unsigned i = 0; i < 2; ++i) {
        struct pearl_scanout_plane *p = &t.plane[i];
        p->base = i ? 0x14404000ULL : 0x14004000ULL;
        p->source = p->orig_source = FRONT + i * 2160;
        p->pitch = p->orig_pitch = PITCH; p->x = i * 540;
        p->width = 540; p->height = PEARL_SCANOUT_HEIGHT;
        f->regs[i][0x2c / 4] = 1;
        f->regs[i][0x38 / 4] = (PEARL_SCANOUT_HEIGHT << 16) | 540;
        f->regs[i][0xf40 / 4] = (lk_u32)p->source;
        f->regs[i][0xf4c / 4] = 0xa0000000;
        f->regs[i][0x40 / 4] = 0xb0000000;
        f->regs[i][0x44 / 4] = 0xc0000000 | PITCH;
    }
    return t;
}
static int poll(struct pearl_scanout_transaction *t, struct fixture *f)
{
    unsigned reads = f->reads, writes = f->writes;
    struct pearl_scanout_ops o = ops(f);
    int result = pearl_scanout_poll(t, &o);
    /* A real frame is supplied externally: a poll never spins for it. */
    assert(f->reads - reads <= 60 && f->writes - writes <= 11);
    return result;
}
static void eof(struct fixture *f, unsigned usec)
{
    f->ns = (lk_u64)usec * 1000;
    f->status |= PEARL_SCANOUT_FRAME_DONE;
}
static void submit(struct pearl_scanout_transaction *t, struct fixture *f)
{
    struct pearl_scanout_ops o = ops(f);
    assert(pearl_scanout_begin(t, &o, FRONT, BACK, PITCH, 16667) == PEARL_SCANOUT_WAITING);
    eof(f, 1000);
    assert(poll(t, f) == PEARL_SCANOUT_WAITING);
    assert(t->report.phase == PEARL_SCANOUT_SUBMITTED && t->report.touched);
    assert(t->physical == FRONT && f->regs[0][0xf40 / 4] == (lk_u32)BACK);
}
static void recover(struct pearl_scanout_transaction *t, struct fixture *f, unsigned usec)
{
    eof(f, usec);
    assert(poll(t, f) == PEARL_SCANOUT_WAITING);
    assert(t->report.phase == PEARL_SCANOUT_RESTORE_SUBMITTED && t->report.touched);
    assert(f->regs[0][0xf40 / 4] == (lk_u32)FRONT);
    assert(poll(t, f) == PEARL_SCANOUT_WAITING); /* readback alone is not retirement */
    eof(f, usec + 17000);
    assert(poll(t, f) == PEARL_SCANOUT_WAITING);
    assert(t->report.phase == PEARL_SCANOUT_RESTORE_OBSERVED && t->report.touched);
    assert(poll(t, f) == PEARL_SCANOUT_RECOVERED);
    assert(t->physical == FRONT && !t->report.touched);
}

int main(void)
{
    assert(pearl_scanout_period_us(2,1,8,12,1330,2460,972) == 16667);
    assert(pearl_scanout_period_us(0x01000000,1,8,12,1330,2460,972) == 16667);
    assert(!pearl_scanout_period_us(0x01000001,1,8,12,1330,2460,972));
    assert(pearl_scanout_period_us(2,1,8,12,60,2460,972) == 11112);
    assert(pearl_scanout_period_us(2,1,8,12,60,2460,380) == 8334);
    assert(pearl_scanout_period_us(0x01000000,1,8,12,60,2460,380) == 8334);
    assert(!pearl_scanout_period_us(2,1,8,12,1330,2460,380));
    assert(!pearl_scanout_period_us(2,1,8,12,60,2460,80));
    assert(!pearl_scanout_period_us(0,1,8,12,1330,2460,972));
    assert(!pearl_scanout_period_us(2,0,8,12,1330,2460,972));
    assert(!pearl_scanout_period_us(2,1,8,12,1330,2460,973));
    struct fixture f;
    struct pearl_scanout_transaction t = setup(&f);
    struct pearl_scanout_ops o = ops(&f);
    f.status |= PEARL_SCANOUT_FRAME_DONE; /* inherited stale EOF */
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,16667));
    assert(!(f.status & PEARL_SCANOUT_FRAME_DONE) && !f.plane_writes);
    assert(!poll(&t,&f) && !f.plane_writes);
    struct pearl_scanout_report saved = t.report;
    assert(pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,16667) == PEARL_SCANOUT_REFUSED);
    assert(!memcmp(&saved,&t.report,sizeof(saved))); /* cannot replace a live transaction */
    eof(&f, 1000);f.blank=0;
    assert(!poll(&t,&f) && !f.plane_writes); /* late EOF outside blank */
    eof(&f, 18000);f.blank=1;
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_SUBMITTED);
    assert(!poll(&t,&f) && t.physical == FRONT);
    f.ns = 23000ULL * 1000; /* the old 3 ms wait would already have failed */
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_SUBMITTED);
    eof(&f, 35000);
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_OBSERVED && t.physical == FRONT);
    assert(poll(&t,&f) == PEARL_SCANOUT_PRESENTED && t.physical == BACK);
    assert(t.report.observed_event > t.report.submitted_event && !t.report.touched);
    for (unsigned i=0;i<2;++i) {
        assert(f.regs[i][0xf4c/4] == 0xa0000000);
        assert(f.regs[i][0x40/4] == 0xb0000000);
        assert(f.regs[i][0x44/4] == (0xc0000000 | PITCH));
    }
    /* An active allocated front still needs asynchronous restoration on teardown. */
    assert(!pearl_scanout_restore(&t,&o));
    recover(&t,&f,52000);

    t=setup(&f);o=ops(&f);f.sticky=1;f.status|=PEARL_SCANOUT_FRAME_DONE;
    assert(pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,16667) == PEARL_SCANOUT_REFUSED);
    assert(t.report.error == PEARL_SCANOUT_ERROR_ACK && !f.plane_writes);

    t=setup(&f);o=ops(&f);f.race_write=2;
    submit(&t,&f);
    assert(t.report.events == 2); /* submit edge plus edge racing the writes */
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_SUBMITTED);
    eof(&f,18000);assert(!poll(&t,&f));
    assert(poll(&t,&f) == PEARL_SCANOUT_PRESENTED);
    assert(t.report.observed_event == 3);

    t=setup(&f);o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,16667));
    f.ns=51000ULL*1000;
    assert(poll(&t,&f) == PEARL_SCANOUT_REFUSED && !f.plane_writes && !t.report.touched);

    t=setup(&f);o=ops(&f);submit(&t,&f);f.ns=52000ULL*1000;
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_RESTORE_PENDING && t.report.touched);
    recover(&t,&f,55000);

    t=setup(&f);o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,11112));
    f.end_blank_read=f.reads+4; /* blank closes during the layout reads */
    eof(&f,1000);
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_PENDING);
    assert(!t.report.touched && !f.plane_writes);
    f.blank=1;f.end_blank_on_readback=1;
    eof(&f,12000);
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_SUBMITTED);
    assert(f.plane_writes == 2 && !f.blank && t.physical == FRONT);
    eof(&f,23000);assert(!poll(&t,&f));
    assert(poll(&t,&f) == PEARL_SCANOUT_PRESENTED && t.physical == BACK);

    t=setup(&f);o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,11112));
    f.end_blank_write=2;eof(&f,1000);
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_RESTORE_PENDING);
    assert(t.report.error == PEARL_SCANOUT_ERROR_TIMEOUT && t.report.touched);
    f.blank=1;recover(&t,&f,12000);

    t=setup(&f);o=ops(&f);f.fail_write=2;
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,16667));eof(&f,1000);
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_RESTORE_PENDING && t.report.touched);
    assert(f.regs[0][0xf40/4] == (lk_u32)BACK && f.regs[1][0xf40/4] == (lk_u32)(FRONT+2160));
    f.fail_write=0;recover(&t,&f,18000);

    t=setup(&f);o=ops(&f);submit(&t,&f);
    assert(!pearl_scanout_restore(&t,&o));
    f.fail_write=f.plane_writes+1;eof(&f,18000);
    assert(poll(&t,&f) == PEARL_SCANOUT_UNSAFE && t.report.touched);
    saved=t.report;
    assert(pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,16667) == PEARL_SCANOUT_REFUSED);
    assert(!memcmp(&saved,&t.report,sizeof(saved))); /* failure cannot unpin memory */

    t=setup(&f);o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,16667));
    assert(pearl_scanout_restore(&t,&o) == PEARL_SCANOUT_RECOVERED && !f.plane_writes);
    t=setup(&f);o=ops(&f);submit(&t,&f);
    assert(!pearl_scanout_restore(&t,&o));recover(&t,&f,18000);
    t=setup(&f);o=ops(&f);submit(&t,&f);
    assert(!pearl_scanout_restore(&t,&o));f.ns=53000ULL*1000;
    assert(poll(&t,&f) == PEARL_SCANOUT_UNSAFE && t.report.touched);

    t=setup(&f);o=ops(&f);
    assert(pearl_scanout_begin(&t,&o,FRONT,BACK,2160,16667) == PEARL_SCANOUT_REFUSED);
    assert(!f.plane_writes);

    t=setup(&f);o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,11112));
    eof(&f,1000);
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_SUBMITTED);
    assert(t.physical == FRONT && f.plane_writes == 2);
    assert(!poll(&t,&f) && t.physical == FRONT); /* still blank */
    f.blank=0;f.active=1;f.ns=1300ULL*1000;
    assert(!poll(&t,&f) && t.report.phase == PEARL_SCANOUT_OBSERVED);
    assert(t.report.observed_active && t.report.observed_ns > t.report.submitted_ns);
    assert(poll(&t,&f) == PEARL_SCANOUT_PRESENTED && t.physical == BACK);
    /* Sleep while a new generation is pending on an already-confirmed BACK.
     * No new EOF is available: preserve that front without restoration writes. */
    unsigned writes=f.plane_writes;
    assert(!pearl_scanout_begin(&t,&o,BACK,FRONT,PITCH,11112));
    f.ns+=1000000000ULL;
    assert(pearl_scanout_cancel(&t,&o) == PEARL_SCANOUT_REFUSED);
    assert(t.report.error == PEARL_SCANOUT_ERROR_CANCELLED && !t.report.touched);
    assert(t.physical == BACK && f.plane_writes == writes);
    assert(!pearl_scanout_begin(&t,&o,BACK,FRONT,PITCH,11112));
    assert(pearl_scanout_cancel(&t,&o) == PEARL_SCANOUT_REFUSED);
    assert(t.physical == BACK && f.plane_writes == writes);
    /* Teardown still requires confirmed restoration of that allocated front. */
    assert(!pearl_scanout_restore(&t,&o));
    f.blank=1;f.active=0;recover(&t,&f,(unsigned)(f.ns/1000)+1000);

    t=setup(&f);o=ops(&f);submit(&t,&f);
    assert(!pearl_scanout_cancel(&t,&o));
    assert(t.report.phase == PEARL_SCANOUT_SUBMITTED && t.report.touched && t.paused);
    writes=f.plane_writes;f.ns+=1000000000ULL;
    assert(!pearl_scanout_cancel(&t,&o) && t.paused && f.plane_writes==writes);
    assert(!poll(&t,&f) && !t.paused && t.report.phase==PEARL_SCANOUT_SUBMITTED);
    eof(&f,(unsigned)(f.ns/1000)+17000);assert(!poll(&t,&f));
    assert(poll(&t,&f)==PEARL_SCANOUT_PRESENTED && t.physical==BACK);
    assert(f.plane_writes==writes); /* wake retires the submitted front, no rewind */
    t=setup(&f);o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,11112));
    f.regs[0][0xf40/4]+=16;
    assert(pearl_scanout_cancel(&t,&o) == PEARL_SCANOUT_UNSAFE && t.report.touched);
    assert(pearl_scanout_cancel(&t,&o) == PEARL_SCANOUT_UNSAFE);
    /* 90 Hz / 120 Hz restore keeps a 50 ms floor and confirms via active scanout. */
    t=setup(&f);o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,11112));
    eof(&f,1000);assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_SUBMITTED);
    assert(!pearl_scanout_restore(&t,&o));
    f.ns=45000ULL*1000;assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_RESTORE_PENDING);
    eof(&f,46000);assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_RESTORE_SUBMITTED);
    f.blank=0;f.active=1;f.ns=46400ULL*1000;
    assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_RESTORE_OBSERVED && t.report.observed_active);
    assert(poll(&t,&f)==PEARL_SCANOUT_RECOVERED && t.physical==FRONT && !t.report.touched);
    /* MT6895 shadow-register immediate flip: flip #1 establishes events > 0 via
     * blank+EOF; flip #2 submits immediately during active scanout (no VFP wait),
     * refuses premature active-scanout retirement, and retires only on post-write EOF. */
    t=setup(&f);t.shadow_latch=1;o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,8334));
    eof(&f,1000);assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_SUBMITTED && !t.shadow_submitted);
    eof(&f,9334);assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_OBSERVED);
    assert(poll(&t,&f)==PEARL_SCANOUT_PRESENTED && t.physical==BACK && t.report.events>=2);
    f.blank=0;f.active=1;f.ns=12000ULL*1000;
    assert(!pearl_scanout_begin(&t,&o,BACK,FRONT,PITCH,8334));
    assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_SUBMITTED && t.shadow_submitted);
    assert(t.report.submitted_event>=2);
    /* Must NOT retire via active scanout before a genuine post-write EOF. */
    f.ns=13000ULL*1000;
    assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_SUBMITTED && !t.report.observed_active);
    eof(&f,17668);
    assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_OBSERVED && !t.report.observed_active);
    assert(t.report.observed_event > t.report.submitted_event);
    assert(poll(&t,&f)==PEARL_SCANOUT_PRESENTED && t.physical==FRONT);

    /* Fast VFP 1-flip-per-VSync chaining: retire immediately on EOF #2 and
     * allow a pre-staged next flip to submit in the exact same VFP window
     * (within 120 us), while refusing same-VFP submit if blank closed or stale. */
    t=setup(&f);t.fast_vfp=1;o=ops(&f);
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,8334));
    eof(&f,1000);
    assert(!poll(&t,&f) && t.report.phase==PEARL_SCANOUT_SUBMITTED);
    eof(&f,9334);
    assert(poll(&t,&f)==PEARL_SCANOUT_PRESENTED && t.physical==BACK);
    assert(t.report.phase==PEARL_SCANOUT_RETIRED && t.vfp_eof_ns!=0);
    /* Pre-staged flip begins 20 us later in the same VFP: submits immediately. */
    f.ns=9354ULL*1000;f.blank=1;
    assert(!pearl_scanout_begin(&t,&o,BACK,FRONT,PITCH,8334));
    assert(t.report.phase==PEARL_SCANOUT_SUBMITTED && t.report.touched && t.vfp_eof_ns==0);
    assert(f.regs[0][0xf40/4]==(lk_u32)FRONT);
    /* Next EOF retires FRONT immediately; a late begin (>120 us) stays PENDING. */
    eof(&f,17668);
    assert(poll(&t,&f)==PEARL_SCANOUT_PRESENTED && t.physical==FRONT);
    f.ns=17850ULL*1000;f.blank=1;
    assert(!pearl_scanout_begin(&t,&o,FRONT,BACK,PITCH,8334));
    assert(t.report.phase==PEARL_SCANOUT_PENDING && !t.report.touched);
    puts("MT6895 CPU scanout: owned W0C, stale/racing EOF, delayed frame, bounded polling, partial writes, timeout, sleep cancellation, 90Hz restore active-confirm, shadow-latch flip, fast-VFP 120Hz chaining and teardown restoration PASS");
}
