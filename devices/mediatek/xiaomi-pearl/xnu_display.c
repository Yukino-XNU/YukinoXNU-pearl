/* SPDX-License-Identifier: MIT */
/* MT6895 inherited display: passive first-frame probe plus opt-in CPU MMIO
 * scanout transactions. The probe remains read-only; scanout owns only EOF
 * and OVL underflow ACKs, without a GCE/clock/power/panel takeover. */
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <lk/xnu_console.h>
#include <lk/pearl_display_probe.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
static lk_u32 started;
static struct pearl_display_snapshot snapshot;
struct display_mappings {
    struct { lk_u64 physical; vm_offset_t virtual_address; } pages[24];
    unsigned count;
};
static struct display_mappings diagnostic_mappings, scanout_mappings;
/* One bounded diagnostic object lives for the boot. ONCE prevents concurrent
 * invocations when the callback re-enqueues itself; it never runs on the FB
 * workloop or waits there for a scan position. */
#define TIMING_ROUNDS 3U
#define TIMING_SAMPLES 16U
static thread_call_t timing_call;
static unsigned timing_round, timing_index;
static struct {
    lk_u64 begin, end;
    int result;
    struct pearl_display_timing registers;
} timing_samples[TIMING_SAMPLES];

static int read32(void *context, lk_u64 base, lk_u32 offset, lk_u32 *value)
{
    struct display_mappings *mappings=context ? context : &diagnostic_mappings;
    if ((base & 0xfff) || (offset & 3) || offset>0xffc || !value) return -1;
    unsigned i;
    for (i=0;i<mappings->count;++i) if (mappings->pages[i].physical==base) break;
    if (i==mappings->count) {
        if (i>=sizeof(mappings->pages)/sizeof(mappings->pages[0])) return -1;
        vm_offset_t address=ml_io_map(base,0x1000);
        if (!address) return -1;
        mappings->pages[i].physical=base;
        mappings->pages[i].virtual_address=address;
        ++mappings->count;
    }
    *value=*(volatile lk_u32 *)(mappings->pages[i].virtual_address+offset);
    return 0;
}

static int write32(lk_u64 base, lk_u32 offset, lk_u32 value)
{
    lk_u32 ignored;
    if (read32(NULL, base, offset, &ignored)) return -1;
    for (unsigned i = 0; i < diagnostic_mappings.count; ++i) {
        if (diagnostic_mappings.pages[i].physical == base) {
#if defined(__aarch64__)
            __asm__ volatile("dsb sy" ::: "memory");
#endif
            *(volatile lk_u32 *)(diagnostic_mappings.pages[i].virtual_address + offset) = value;
#if defined(__aarch64__)
            __asm__ volatile("dsb sy" ::: "memory");
#endif
            return 0;
        }
    }
    return -1;
}

static int scanout_lines(lk_u32 lines[4])
{
    struct pearl_display_timing sample;
    if (pearl_display_timing_capture(read32,&scanout_mappings,&sample) ||
        !sample.stable || sample.dsi_state!=PEARL_DISP_COMPLETE ||
        sample.dsi_mode!=1 || sample.rdma_line_valid_mask!=3 ||
        (sample.ovl_roi_valid_mask&0xaU)!=0xaU) return -1;

    lines[0]=(sample.ovl_roi[1]>>16)&0x1fffU;
    lines[1]=(sample.ovl_roi[3]>>16)&0x1fffU;
    lines[2]=sample.rdma_out_line[0];
    lines[3]=sample.rdma_out_line[1];
    for (unsigned i=0;i<4;++i)
        if (lines[i]>PEARL_SCANOUT_HEIGHT) return -1;
    return 0;
}

/* Both OVL fetches and both RDMA outputs must have reached active height.
 * This identifies blanking; the presenter must detect its leading edge. */
int pearl_display_scanout_blank(void)
{
    lk_u32 con, mode, vsa, vbp, vfp, vact, hfp;
    lk_u32 lines[4];
    if (read32(&scanout_mappings,0x14017000,0x10,&con) ||
        read32(&scanout_mappings,0x14017000,0x14,&mode) ||
        read32(&scanout_mappings,0x14017000,0x20,&vsa) ||
        read32(&scanout_mappings,0x14017000,0x24,&vbp) ||
        read32(&scanout_mappings,0x14017000,0x28,&vfp) ||
        read32(&scanout_mappings,0x14017000,0x2c,&vact) ||
        read32(&scanout_mappings,0x14017000,0x58,&hfp) ||
        !pearl_scanout_period_us(con,mode,vsa,vbp,vfp,vact,hfp) ||
        scanout_lines(lines)) return -1;
    for (unsigned i=0;i<4;++i)
        if (lines[i]!=PEARL_SCANOUT_HEIGHT) return 0;
    return 1;
}

/* The panel is driven by two OVL blocks on the DSI0 pipe (dual pipe).
 * MT6895 vendor layout (mediatek_v2/mtk_disp_ovl.c):
 *   SRC_CON 0x2c, CON 0x30+0x20*l, SRC_SIZE 0x38, OFFSET 0x3c,
 *   PITCH_MSB 0x40, PITCH 0x44, ADDR 0xf40, ADDR_MSB 0xf4c.
 * The bootloader scans two separate half buffers: left at the inherited
 * physical base and right at another base with its own pitch.  A flip points
 * both pipes at one 1080-wide back buffer (left x=0, right x=540). */
#define PEARL_OVL_BLOCKS 4U
#define PEARL_OVL_LAYERS 4U
#define PEARL_OVL_MAX_LAYERS PEARL_SCANOUT_PLANES
#define PEARL_OVL_SRC_CON 0x2cU
#define PEARL_OVL_ADDR 0xf40U
#define PEARL_OVL_ADDR_MSB 0xf4cU
#define PEARL_OVL_INTSTA 0x8U
#define PEARL_OVL_UNDERFLOW ((1U << 2) | (0xfU << 9))
#define PEARL_OVL_PANEL_WIDTH 1080U
#define PEARL_OVL_PANEL_HEIGHT 2460U
#define PEARL_OVL_BACK_PITCH 4352U
static const lk_u64 scanout_ovl_base[PEARL_OVL_BLOCKS] = {
    0x14002000ULL, 0x14004000ULL, 0x14402000ULL, 0x14404000ULL
};
/* pearl_display_timing contains four OVLs, not the 19-block D0 snapshot. */
static const unsigned scanout_ovl_timing[PEARL_OVL_BLOCKS] = { 0U, 1U, 2U, 3U };
static struct pearl_scanout_transaction scanout_flip;

static int write32_scanout(lk_u64 base, lk_u32 offset, lk_u32 value)
{
    lk_u32 ignored;
    if (read32(&scanout_mappings, base, offset, &ignored)) return -1;
    for (unsigned i = 0; i < scanout_mappings.count; ++i) {
        if (scanout_mappings.pages[i].physical != base) continue;
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#endif
        *(volatile lk_u32 *)(scanout_mappings.pages[i].virtual_address + offset) = value;
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#endif
        return 0;
    }
    return -1;
}

static int read_layer(lk_u64 base, unsigned layer, lk_u32 *src_con,
    lk_u32 *src_size, lk_u32 *offset, lk_u32 *pitch, lk_u64 *source)
{
    lk_u32 size = 0, off = 0, pitch_lo = 0, pitch_msb = 0;
    lk_u32 addr = 0, addr_msb = 0;
    if (!src_con || !src_size || !offset || !pitch || !source) return -1;
    if (read32(&scanout_mappings, base, PEARL_OVL_SRC_CON, src_con) ||
        read32(&scanout_mappings, base, 0x38U + 0x20U * layer, &size) ||
        read32(&scanout_mappings, base, 0x3cU + 0x20U * layer, &off) ||
        read32(&scanout_mappings, base, 0x40U + 0x20U * layer, &pitch_msb) ||
        read32(&scanout_mappings, base, 0x44U + 0x20U * layer, &pitch_lo) ||
        read32(&scanout_mappings, base, PEARL_OVL_ADDR + 0x20U * layer, &addr) ||
        read32(&scanout_mappings, base, PEARL_OVL_ADDR_MSB + 0x20U * layer, &addr_msb))
        return -1;
    *src_size = size;
    *offset = off;
    *pitch = ((pitch_msb & 0xfU) << 16) | (pitch_lo & 0xffffU);
    /* OFFSET is the destination x/y (vendor mtk_ovl_layer_config), not a
     * byte offset into the source buffer. */
    *source = ((lk_u64)(addr_msb & 0xfU) << 32) | addr;
    return 0;
}

/* One-time hardware preparation: the bootloader enables an opaque OVL0
 * layer over OVL0_2L, so both pipes show the same source half.  The query is
 * read-only; this separate, verified write disables only that duplicate. */
int pearl_display_prepare(lk_u64 physical)
{
    static const lk_u64 top_blocks[2] = { 0x14002000ULL, 0x14402000ULL };
    struct pearl_display_timing timing;
    if (pearl_display_timing_capture(read32, &scanout_mappings, &timing) ||
        !timing.prerequisites_valid || !timing.stable) return 0;
    unsigned bottom_ok = 0;
    static const struct { lk_u64 base; unsigned layer; } bottoms[2] = {
        { 0x14004000ULL, 0U }, { 0x14404000ULL, 0U }
    };
    for (unsigned i = 0; i < 2; ++i) {
        lk_u32 src_con = 0, size = 0, off = 0, pitch = 0;
        lk_u64 source = 0;
        if (read_layer(bottoms[i].base, bottoms[i].layer, &src_con, &size, &off, &pitch, &source)) continue;
        if (!(src_con & 1U) || (size & 0x1fffU) != PEARL_OVL_PANEL_WIDTH / 2U ||
            ((size >> 16) & 0x1fffU) != PEARL_OVL_PANEL_HEIGHT ||
            (source != physical && source != physical + PEARL_OVL_PANEL_WIDTH * 2U)) continue;
        ++bottom_ok;
    }
    if (bottom_ok != 2) {
        printf("YukinoXNU: DISP PREP bottom layout unresolved (%u/2); hardware untouched\n", bottom_ok);
        return 0;
    }
    unsigned changed = 0;
    for (unsigned i = 0; i < 2; ++i) {
        lk_u32 src_con = 0, rdma = 0;
        if (read32(&scanout_mappings, top_blocks[i], PEARL_OVL_SRC_CON, &src_con)) continue;
        if (!(src_con & 2U)) { ++changed; continue; }
        if (read32(&scanout_mappings, top_blocks[i], 0xe0, &rdma)) continue;
        if (write32_scanout(top_blocks[i], PEARL_OVL_SRC_CON, src_con & ~2U) ||
            write32_scanout(top_blocks[i], 0xe0, rdma & ~1U)) continue;
        printf("YukinoXNU: DISP PREP disabled duplicate block=%u src-con=%08x->%08x rdma=%08x->%08x\n",
            i, src_con, src_con & ~2U, rdma, rdma & ~1U);
        ++changed;
    }
    /* The disabled duplicate OVLs can retain boot-time underflow bits. Clear
     * them once so the first page-flip health sample is not a stale error. */
    for (unsigned b = 0; b < PEARL_OVL_BLOCKS; ++b) {
        lk_u32 status = 0;
        if (read32(&scanout_mappings, scanout_ovl_base[b], PEARL_OVL_INTSTA, &status)) continue;
        lk_u32 owned = status & PEARL_OVL_UNDERFLOW;
        if (!owned) continue;
        (void)write32_scanout(scanout_ovl_base[b], PEARL_OVL_INTSTA, ~owned);
        printf("YukinoXNU: DISP PREP W0C block=%u underflow=%08x\n", b, owned);
    }
    return changed == 2U;
}

static void dump_rdma(const char *tag, lk_u64 base)
{
    lk_u32 global = 0, size0 = 0, size1 = 0, start = 0, msb = 0, pitch = 0, memcon = 0;
    if (read32(&scanout_mappings, base, 0x10, &global) ||
        read32(&scanout_mappings, base, 0x14, &size0) ||
        read32(&scanout_mappings, base, 0x18, &size1) ||
        read32(&scanout_mappings, base, 0xf00, &start) ||
        read32(&scanout_mappings, base, 0xf10, &msb) ||
        read32(&scanout_mappings, base, 0x2c, &pitch) ||
        read32(&scanout_mappings, base, 0x24, &memcon)) return;
    printf("YukinoXNU: DISP RDMA %s base=%llx global=%08x size=%ux%u start=%08x/%x pitch=%u memcon=%08x\n",
        tag, (unsigned long long)base, global, size0 & 0x1fffU, size1 & 0xfffffU,
        start, msb & 0xfU, pitch, memcon);
}

/* Read-only GCE/M4U probe. The inherited display may run with the display
 * IOMMU bypassed (physical OVL addresses) or through IOVA; a page flip must
 * not guess. Threads are reported before any packet is built. */
static void probe_gce(void)
{
    static int done;
    if (done) return;
    done = 1;
    for (unsigned gce = 0; gce < 2; ++gce) {
        const lk_u64 base = gce ? 0x1e990000ULL : 0x1e980000ULL;
        for (unsigned t = 0; t < 8; ++t) {
            const lk_u32 off = 0x100U + 0x80U * t;
            lk_u32 en = 0, st = 0, curr = 0, end = 0, irq = 0, irqen = 0, wait = 0, sec = 0;
            if (read32(&scanout_mappings, base, off + 0x04, &en) ||
                read32(&scanout_mappings, base, off + 0x0c, &st) ||
                read32(&scanout_mappings, base, off + 0x20, &curr) ||
                read32(&scanout_mappings, base, off + 0x24, &end) ||
                read32(&scanout_mappings, base, off + 0x10, &irq) ||
                read32(&scanout_mappings, base, off + 0x14, &irqen) ||
                read32(&scanout_mappings, base, off + 0x30, &wait) ||
                read32(&scanout_mappings, base, off + 0x18, &sec)) continue;
            printf("YukinoXNU: GCE PROBE gce%u t%u en=%08x st=%08x curr=%08x end=%08x irq=%08x/%08x wait=%08x sec=%08x\n",
                gce, t, en, st, curr, end, irq, irqen, wait, sec);
        }
    }
    lk_u32 ctrl = 0, pt = 0, fault = 0, va = 0;
    if (!read32(&scanout_mappings, 0x1e802000ULL, 0x210, &ctrl) &&
        !read32(&scanout_mappings, 0x1e802000ULL, 0x000, &pt) &&
        !read32(&scanout_mappings, 0x1e802000ULL, 0x224, &fault) &&
        !read32(&scanout_mappings, 0x1e802000ULL, 0x228, &va))
        printf("YukinoXNU: M4U PROBE base=1e802000 ctrl=%08x pt=%08x fault=%08x va=%08x\n",
            ctrl, pt, fault, va);
}

int pearl_display_scanout_query(lk_u64 physical, struct pearl_display_scanout *info)
{
    struct pearl_display_timing timing;
    const struct pearl_display_scanout empty = {0};
    struct pearl_display_scanout found = {0};
    struct pearl_scanout_transaction candidate = {0};
    static int dumped;
    unsigned full = 0, left = 0, right = 0, wide = 0;
    if (!info) return -1;
    *info = empty;
    if (scanout_flip.report.phase != PEARL_SCANOUT_IDLE) return -1;
    probe_gce();
    if (pearl_display_timing_capture(read32, &scanout_mappings, &timing) ||
        !timing.prerequisites_valid || !timing.stable) {
        if (!dumped) printf("YukinoXNU: DISP FLIP timing capture failed\n");
        return -1;
    }
    if (!dumped) {
        if (timing.rdma_state[0] == PEARL_DISP_COMPLETE) dump_rdma("0", 0x14006000ULL);
        if (timing.rdma_state[1] == PEARL_DISP_COMPLETE) dump_rdma("2", 0x14406000ULL);
    }
    for (unsigned block = 0; block < PEARL_OVL_BLOCKS; ++block) {
        const unsigned index = scanout_ovl_timing[block];
        if (timing.ovl_state[index] != PEARL_DISP_COMPLETE) continue;
        lk_u32 src_con = 0;
        if (read32(&scanout_mappings, scanout_ovl_base[block], PEARL_OVL_SRC_CON, &src_con)) continue;
        if (!dumped) printf("YukinoXNU: DISP FLIP block=%u base=%llx en=%08x src-con=%08x state=%u\n",
            block, (unsigned long long)scanout_ovl_base[block],
            timing.ovl_enable[index], src_con, timing.ovl_state[index]);
        for (unsigned layer = 0; layer < PEARL_OVL_LAYERS; ++layer) {
            lk_u32 layer_src_con = 0, src_size = 0, off = 0, pitch = 0;
            lk_u64 source = 0;
            if (!(src_con & (1U << layer))) continue;
            if (read_layer(scanout_ovl_base[block], layer, &layer_src_con, &src_size, &off, &pitch, &source))
                continue;
            const unsigned width = src_size & 0x1fffU;
            const unsigned height = (src_size >> 16) & 0x1fffU;
            if (height != PEARL_OVL_PANEL_HEIGHT) continue;
            ++full;
            unsigned x = 0;
            if (width == PEARL_OVL_PANEL_WIDTH && source == physical) { ++wide; }
            else if (width == PEARL_OVL_PANEL_WIDTH / 2U) {
                if (source == physical) x = 0;
                else if (source == physical + PEARL_OVL_PANEL_WIDTH * 2U)
                    x = PEARL_OVL_PANEL_WIDTH / 2U;
                else {
                    if (!dumped) printf("YukinoXNU: DISP QUERY block=%u layer=%u other source=%llx\n",
                        block, layer, (unsigned long long)source);
                    continue;
                }
                if (x) ++right; else ++left;
            } else {
                if (!dumped) printf("YukinoXNU: DISP FLIP block=%u layer=%u unsupported width=%u height=%u\n",
                    block, layer, width, height);
                continue;
            }
            if (!dumped) printf("YukinoXNU: DISP FLIP block=%u layer=%u src-con=%08x size=%08x dst=%u,%u pitch=%u src=%llx x=%u\n",
                block, layer, layer_src_con, src_size, off >> 16, off & 0xffffU,
                pitch, (unsigned long long)source, x);
            if (!candidate.count) {
                found.ovl_base = scanout_ovl_base[block];
                found.addr = (lk_u32)source;
                found.offset = off;
                found.pitch = pitch;
            }
            if (candidate.count == PEARL_OVL_MAX_LAYERS) return -1;
            struct pearl_scanout_plane *d = &candidate.plane[candidate.count++];
            d->base = scanout_ovl_base[block];
            d->layer = layer;
            d->source = d->orig_source = source;
            d->offset = d->orig_offset = off;
            d->pitch = d->orig_pitch = pitch;
            d->x = x;
            d->width = width;
            d->height = height;
            found.layers |= 1U << (block * 4U + layer);
        }
    }
    dumped = 1;
    if (!candidate.count || full != candidate.count) {
        printf("YukinoXNU: DISP QUERY incomplete full=%u matched=%u\n", full, candidate.count);
        return -1;
    }
    if (!((wide == 1U && candidate.count == 1U) ||
          (wide == 0U && left == 1U && right == 1U && candidate.count == 2U))) {
        printf("YukinoXNU: DISP FLIP pipe layout wide=%u left=%u right=%u count=%u\n",
            wide, left, right, candidate.count);
        return -1;
    }
    candidate.physical = physical;
    candidate.original_physical = physical;
    int vblank_gate = 0;
    PE_parse_boot_argn("fb-vblank-gate", &vblank_gate, sizeof(vblank_gate));
    candidate.shadow_latch = vblank_gate == 1 ? 0U : 1U;
    scanout_flip = candidate;
    *info = found;
    return 0;
}

static int scanout_write(void *context, lk_u64 base, lk_u32 offset, lk_u32 value)
{
    (void)context;
    return write32_scanout(base, offset, value);
}

static lk_u64 scanout_now_ns(void *context)
{
    (void)context;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static int scanout_blank(void *context)
{
    (void)context;
    return pearl_display_scanout_blank();
}

static int scanout_active(void *context)
{
    (void)context;
    lk_u32 lines[4];
    if (scanout_lines(lines)) return -1;
    /* A wrapped counter alone can be a reset during blank. Require pixels
     * to have reached RDMA output on both sides, with both OVLs in-frame. */
    for (unsigned i=0;i<4;++i)
        if (!lines[i] || lines[i]>=PEARL_SCANOUT_HEIGHT) return 0;
    return 1;
}

static const struct pearl_scanout_ops scanout_ops = {
    .read = read32,
    .write = scanout_write,
    .now_ns = scanout_now_ns,
    .blank = scanout_blank,
    .context = &scanout_mappings,
    .active = scanout_active,
};

static lk_u32 scanout_period_us(void)
{
    const lk_u64 base = PEARL_SCANOUT_DSI_BASE;
    lk_u32 con, mode, vsa, vbp, vfp, vact, hfp;
    if (read32(&scanout_mappings,base,0x10,&con) ||
        read32(&scanout_mappings,base,0x14,&mode) ||
        read32(&scanout_mappings,base,0x20,&vsa) ||
        read32(&scanout_mappings,base,0x24,&vbp) ||
        read32(&scanout_mappings,base,0x28,&vfp) ||
        read32(&scanout_mappings,base,0x2c,&vact) ||
        read32(&scanout_mappings,base,0x58,&hfp)) return 0;
    lk_u32 period = pearl_scanout_period_us(con,mode,vsa,vbp,vfp,vact,hfp);
    static unsigned reports;
    if (reports++ < 4)
        printf("YukinoXNU: DISP PERIOD con=%08x mode=%u vsa=%u vbp=%u vfp=%u vact=%u hfp=%u period-us=%u\n",
            con,mode,vsa,vbp,vfp,vact,hfp,period);
    return period;
}

static int scanout_report(int result, struct pearl_scanout_report *out)
{
    static lk_u64 logged_generation;
    static lk_u32 logged_phase;
    static unsigned failures;
    const struct pearl_scanout_report *r = &scanout_flip.report;
    if (out) *out = *r;
    if (r->generation != logged_generation || r->phase != logged_phase) {
        logged_generation = r->generation;
        logged_phase = r->phase;
        if (r->generation <= 4 ||
            (r->error && failures++ < 8) ||
            (r->phase == PEARL_SCANOUT_RETIRED && r->generation % 120 == 0))
            printf("YukinoXNU: DISP CPU EOF gen=%llu phase=%u events=%llu submit=%llu observe=%llu ack=%08x/%08x period-us=%u error=%u result=%d\n",
                (unsigned long long)r->generation, r->phase,
                (unsigned long long)r->events, (unsigned long long)r->submitted_event,
                (unsigned long long)r->observed_event, r->ack_before, r->ack_after,
                r->period_us, r->error, result);
    }
    return result;
}

int pearl_display_scanout_begin(lk_u64 from, lk_u64 to, lk_u32 pitch,
    struct pearl_scanout_report *out)
{
    return scanout_report(pearl_scanout_begin(&scanout_flip, &scanout_ops,
        from, to, pitch, scanout_period_us()), out);
}

int pearl_display_scanout_poll(struct pearl_scanout_report *out)
{
    return scanout_report(pearl_scanout_poll(&scanout_flip, &scanout_ops), out);
}

int pearl_display_scanout_restore(struct pearl_scanout_report *out)
{
    return scanout_report(pearl_scanout_restore(&scanout_flip, &scanout_ops), out);
}

int pearl_display_scanout_cancel(struct pearl_scanout_report *out)
{
    return scanout_report(pearl_scanout_cancel(&scanout_flip, &scanout_ops), out);
}

int pearl_display_scanout_health(void)
{
    int bad = 0;
    static unsigned reports;
    /* The one-time preparation discards inherited underflow status. Check
     * only our active planes, once per genuinely observed presented frame. */
    for (unsigned i = 0; i < scanout_flip.count; ++i) {
        const struct pearl_scanout_plane *p = &scanout_flip.plane[i];
        lk_u32 enabled, status;
        if (read32(&scanout_mappings,p->base,PEARL_OVL_SRC_CON,&enabled) ||
            !(enabled & (1U << p->layer)) ||
            read32(&scanout_mappings,p->base,PEARL_OVL_INTSTA,&status)) return -1;
        lk_u32 owned = status & PEARL_OVL_UNDERFLOW;
        if (!owned) continue;
        bad = 1;
        if (reports++ < 8)
            printf("YukinoXNU: DISP HEALTH gen=%llu base=%llx layer=%u status=%08x underflow=%08x\n",
                (unsigned long long)scanout_flip.report.generation,
                (unsigned long long)p->base,p->layer,status,owned);
        if (write32_scanout(p->base,PEARL_OVL_INTSTA,~owned)) return -1;
    }
    return bad;
}

static int dsi_poll_idle(lk_u64 base, unsigned timeout_us)
{
    lk_u32 sta = 0;
    lk_u64 start = mach_absolute_time();
    for (unsigned iter = 0; iter < 500000; ++iter) {
        if (read32(NULL, base, 0x0c, &sta)) return -1;
        if (!(sta & 0x80000000U)) return 0;
        uint64_t elapsed_ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &elapsed_ns);
        if (elapsed_ns >= (uint64_t)timeout_us * 1000ULL) break;
    }
    return -1;
}

static int dsi_send_dcs2(lk_u64 base, unsigned char cmd, unsigned char param)
{
    /* MT6895 DSI CMDQ short write with 1 param (mtk_dsi_cmdq_gce, mtk_dsi.c:4700):
     *   DSI_CMDQ0 (0xd00) = (param << 24) | (cmd << 16) | (0x15 << 8) | SHORT_PACKET(0)
     *   DSI_CMDQ_SIZE (0x60) = CMDQ_SIZE(1) | CMDQ_SIZE_SEL(BIT(15)) = 0x8001 */
    lk_u32 word = ((lk_u32)param << 24) | ((lk_u32)cmd << 16) | (0x15U << 8);
    if (dsi_poll_idle(base, 50000)) return -1;
    if (write32(base, 0xd00, word) ||
        write32(base, 0x60, 0x8001U) ||
        write32(base, 0x00, 0U) ||
        write32(base, 0x00, 1U)) return -1;
    return dsi_poll_idle(base, 50000);
}

/* Stage A1 (phz=90): pure VFP change (1330 -> 60), no DCS/stop/start.
 * Stage B1 (phz=120): vendor MT6895 HFP+DCS sequence (mtk_dsi_vdo_timing_change):
 *   stop VDO -> poll idle -> VFP=60, HFP=380 -> DCS FF 25 / FB 01 / 18 21 /
 *   FF 10 / FB 01 -> start VDO + dual-pipe MUTEX_EN(0) + DSI_START=1.
 * Same DSI PLL (1100/550) and identical DSC params; one attempt per boot. */
int pearl_display_apply_boot_refresh(void)
{
    static lk_u32 attempted;
    int hz = 0;
    if (!PE_parse_boot_argn("panel-hz", &hz, sizeof(hz)) &&
        !PE_parse_boot_argn("phz", &hz, sizeof(hz))) return 0;
    if (hz != 90 && hz != 120) return 0;
    if (__atomic_exchange_n(&attempted, 1, __ATOMIC_ACQ_REL)) return 0;

    const lk_u64 base = 0x14017000;
    lk_u32 con, mode, vsa, vbp, vfp, vact, hsa, hbp, hfp;
    if (read32(NULL, base, 0x10, &con) || read32(NULL, base, 0x14, &mode) ||
        read32(NULL, base, 0x20, &vsa) || read32(NULL, base, 0x24, &vbp) ||
        read32(NULL, base, 0x28, &vfp) || read32(NULL, base, 0x2c, &vact) ||
        read32(NULL, base, 0x50, &hsa) || read32(NULL, base, 0x54, &hbp) ||
        read32(NULL, base, 0x58, &hfp)) {
        printf("PearlPanel: %dHz read failed; staying at 60Hz\n", hz);
        return 0;
    }
    if (!((con & 7U) == 2U || con == 0x01000000U) || mode != 1 ||
        vsa != 8 || vbp != 12 || vfp != 1330 || vact != 2460 ||
        hsa != 20 || hbp != 28 || hfp != 972) {
        printf("PearlPanel: %dHz precondition mismatch con=%08x mode=%u vsa=%u vbp=%u vfp=%u vact=%u hsa=%u hbp=%u hfp=%u; staying at 60Hz\n",
            hz, con, mode, vsa, vbp, vfp, vact, hsa, hbp, hfp);
        return 0;
    }
    if (hz == 90) {
        if (write32(base, 0x28, 60)) {
            printf("PearlPanel: 90Hz VFP write failed; staying at 60Hz\n");
            return 0;
        }
        lk_u32 after = 0;
        read32(NULL, base, 0x28, &after);
        printf("PearlPanel: 90Hz VFP %u -> %u (DSI timing only)\n", vfp, after);
        return after == 60 ? 90 : 0;
    }

    /* Wait briefly for VFP blanking boundary before stopping video mode. */
    lk_u32 dbg7 = 0;
    lk_u64 vfp_start = mach_absolute_time();
    for (unsigned i = 0; i < 250000; ++i) {
        if (!read32(NULL, base, 0x164, &dbg7) && (dbg7 & (1U << 12))) break;
        uint64_t elapsed_ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - vfp_start, &elapsed_ns);
        if (elapsed_ns >= 25000000ULL) break;
    }
    if (write32(base, 0x14, 0U) || write32(base, 0x00, 0U) ||
        dsi_poll_idle(base, 50000)) {
        printf("PearlPanel: 120Hz stop VDO timed out; restoring 60Hz\n");
        (void)write32(base, 0x14, 1U);
        (void)write32(base, 0x00, 1U);
        return 0;
    }
    static const unsigned char dcs120[5][2] = {
        {0xff, 0x25}, {0xfb, 0x01}, {0x18, 0x21}, {0xff, 0x10}, {0xfb, 0x01},
    };
    unsigned sent = 0;
    int dcs_err = 0;
    if (write32(base, 0x28, 60U) || write32(base, 0x58, 380U)) {
        dcs_err = -1;
    } else {
        for (unsigned i = 0; i < 5; ++i) {
            if (dsi_send_dcs2(base, dcs120[i][0], dcs120[i][1])) {
                dcs_err = -2;
                break;
            }
            ++sent;
        }
    }
    if (dcs_err) {
        /* Roll back timings to 60Hz before restarting VDO. */
        (void)write32(base, 0x28, 1330U);
        (void)write32(base, 0x58, 972U);
    }
    (void)write32(base, 0x00, 0U);
    (void)write32(base, 0x14, 1U);
    (void)write32(0x14001000ULL, 0x20, 1U);
    (void)write32(0x14401000ULL, 0x20, 1U);
    (void)write32(base, 0x00, 1U);

    lk_u32 after_vfp = 0, after_hfp = 0, sta = 0, gmc0 = 0, gmc1 = 0;
    read32(NULL, base, 0x28, &after_vfp);
    read32(NULL, base, 0x58, &after_hfp);
    read32(NULL, base, 0x0c, &sta);
    read32(NULL, 0x14006000ULL, 0x30, &gmc0);
    read32(NULL, 0x14406000ULL, 0x30, &gmc1);
    printf("PearlPanel: 120Hz VFP %u->%u HFP %u->%u DCS=%u/5 err=%d intsta=%08x rdma_gmc=%08x/%08x\n",
        vfp, after_vfp, hfp, after_hfp, sent, dcs_err, sta, gmc0, gmc1);
    return (!dcs_err && after_vfp == 60 && after_hfp == 380) ? 120 : 0;
}

static void timing_schedule(unsigned usec)
{
    uint64_t deadline;
    clock_interval_to_deadline(usec,1000,&deadline);
    (void)thread_call_enter_delayed(timing_call,deadline);
}

static void timing_fired(__unused thread_call_param_t param0,
    __unused thread_call_param_t param1)
{
    if (timing_round>=TIMING_ROUNDS || timing_index>=TIMING_SAMPLES) return;
    unsigned i=timing_index++;
    timing_samples[i].begin=mach_absolute_time();
    timing_samples[i].result=pearl_display_timing_capture(read32,NULL,&timing_samples[i].registers);
    timing_samples[i].end=mach_absolute_time();
    if (timing_index<TIMING_SAMPLES) {
        timing_schedule(1000);
        return;
    }
    /* Buffer the short samples; printing between them would perturb the
     * observed timing. Actual timestamps, not requested 1ms gaps, are data. */
    for (i=0;i<TIMING_SAMPLES;++i) {
        const struct pearl_display_timing *s=&timing_samples[i].registers;
        printf("YukinoXNU: DISP T1 r=%u n=%u begin=%llx end=%llx result=%d prereq=%u stable=%u readable=%u/%u dsi-state=%u con=%08x mode=%08x vfp-valid=%u vfp-raw=%08x\n",
            timing_round,i,(unsigned long long)timing_samples[i].begin,
            (unsigned long long)timing_samples[i].end,timing_samples[i].result,
            s->prerequisites_valid,s->stable,s->pipe_readable[0],s->pipe_readable[1],
            s->dsi_state,s->dsi_control,s->dsi_mode,s->dsi_vfp_valid,s->dsi_vfp);
        printf("YukinoXNU: DISP T1 OVL r=%u n=%u roi-mask=%x state=%u/%u/%u/%u en=%08x/%08x/%08x/%08x roi=%08x/%08x/%08x/%08x\n",
            timing_round,i,s->ovl_roi_valid_mask,s->ovl_state[0],s->ovl_state[1],s->ovl_state[2],s->ovl_state[3],
            s->ovl_enable[0],s->ovl_enable[1],s->ovl_enable[2],s->ovl_enable[3],
            s->ovl_roi[0],s->ovl_roi[1],s->ovl_roi[2],s->ovl_roi[3]);
        printf("YukinoXNU: DISP T1 RDMA r=%u n=%u line-mask=%x state=%u/%u global=%08x/%08x in=%08x/%08x out=%08x/%08x\n",
            timing_round,i,s->rdma_line_valid_mask,s->rdma_state[0],s->rdma_state[1],
            s->rdma_global[0],s->rdma_global[1],s->rdma_in_line[0],s->rdma_in_line[1],
            s->rdma_out_line[0],s->rdma_out_line[1]);
    }
    ++timing_round;timing_index=0;
    if (timing_round<TIMING_ROUNDS) timing_schedule(1000000);
    else printf("YukinoXNU: DISP T1 done; 48 passive samples, VFP/ROI are observations, no ready or completion inference\n");
}

static void timing_start(void)
{
    timing_call=thread_call_allocate_with_options(timing_fired,NULL,
        THREAD_CALL_PRIORITY_USER,THREAD_CALL_OPTIONS_ONCE);
    if (!timing_call) {
        printf("YukinoXNU: DISP T1 unavailable: no diagnostic thread call\n");
        return;
    }
    printf("YukinoXNU: DISP T1 scheduled; 3x16 short reads, requested gap=1000us; no waits on framebuffer workloop\n");
    timing_schedule(1000000);
}

void pearl_display_probe_present(void)
{
    pearl_display_apply_boot_refresh();
    /* Console output alone must never trigger a display-controller read. */
    if (!yukino_console_graphics_active() ||
        __atomic_exchange_n(&started,1,__ATOMIC_ACQ_REL)) return;
    lk_u32 enabled=0;
    PE_parse_boot_argn("disp-probe",&enabled,sizeof(enabled));
    if (enabled!=1) return;
    DTEntry node;const void *value;unsigned size;
    const char compatible[]="mediatek,mt6895-inherited-display";
    if (SecureDTLookupEntry(NULL,"/yukino-framebuffer",&node)!=kSuccess ||
        SecureDTGetProperty(node,"compatible",&value,&size)!=kSuccess ||
        size!=sizeof(compatible) || memcmp(value,compatible,size)) return;
    struct lk_framebuffer fb;
    if (yukino_console_framebuffer(&fb)) return;
    printf("YukinoXNU: DISP D0 first graphics; inherited fb=%llx %ux%u stride=%u; read-only, ownership unchanged\n",
        (unsigned long long)fb.base,fb.width,fb.height,fb.stride);
    int result=pearl_display_snapshot_capture(read32,NULL,&snapshot);
    printf("YukinoXNU: DISP D0 result=%d prereq=%u stable=%u power=%08x/%08x/%08x protect=%08x/%08x ready=%08x/%08x\n",
        result,snapshot.prerequisites_valid,snapshot.stable,snapshot.power[0],snapshot.power[1],snapshot.power[2],
        snapshot.protect_enable[0],snapshot.protect_enable[1],snapshot.protect_ready[0],snapshot.protect_ready[1]);
    for (unsigned pipe=0;pipe<2;++pipe)
        printf("YukinoXNU: DISP D0 pipe=%u ready=%u CG=%08x/%08x/%08x\n",pipe,
            snapshot.pipe_ready[pipe],snapshot.clocks[pipe][0],snapshot.clocks[pipe][1],snapshot.clocks[pipe][2]);
    for (unsigned i=0;i<PEARL_DISPLAY_BLOCKS;++i) {
        const struct pearl_display_block *b=&snapshot.blocks[i];
        printf("YukinoXNU: DISP D0 block=%u pa=%llx kind=%u pipe=%u layers=%u state=%u count=%u\n",
            i,(unsigned long long)b->base,b->kind,b->pipe,b->layers,b->state,b->count);
        unsigned j=0;
        for (;j+4<=b->count;j+=4)
            printf("YukinoXNU: DISP D0 regs b=%u %03x=%08x %03x=%08x %03x=%08x %03x=%08x\n",i,
                b->regs[j].offset,b->regs[j].value,b->regs[j+1].offset,b->regs[j+1].value,
                b->regs[j+2].offset,b->regs[j+2].value,b->regs[j+3].offset,b->regs[j+3].value);
        for (;j<b->count;++j)
            printf("YukinoXNU: DISP D0 regs b=%u %03x=%08x\n",i,b->regs[j].offset,b->regs[j].value);
    }
    printf("YukinoXNU: DISP D0 done; no takeover/flip; DMA addresses not proven physical\n");
    timing_start();
}
