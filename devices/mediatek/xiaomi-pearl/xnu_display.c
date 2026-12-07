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
#include <lk/pearl_gce_cmdq.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
static lk_u32 started;
static struct pearl_display_snapshot snapshot;
struct display_mappings {
    struct { lk_u64 physical; vm_offset_t virtual_address; } pages[32];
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

static inline lk_u32 mmio_read32(vm_offset_t addr)
{
#if defined(__aarch64__)
    lk_u32 v;
    /* Never emit `ldr wzr, [addr]` (SRT=31): MT6895 EL2 HYP-MMU Stage-2 MMIO
     * trap emulator writes regs[SRT] without skipping 31 (ELR_EL2!). */
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
#else
    return *(volatile lk_u32 *)addr;
#endif
}

static inline void mmio_write32(vm_offset_t addr, lk_u32 value)
{
#if defined(__aarch64__)
    /* Use "r" (never "rZ"/wzr) so Stage-2 MMIO traps never read regs[31]. */
    __asm__ volatile("dsb sy\n\tstr %w0, [%1]\n\tdsb sy"
        :: "r"(value), "r"(addr) : "memory");
#else
    *(volatile lk_u32 *)addr = value;
#endif
}

static vm_offset_t map_page(struct display_mappings *mappings, lk_u64 base)
{
    if (!mappings || (base & 0xfffULL)) return 0;
    unsigned i;
    for (i = 0; i < mappings->count; ++i)
        if (mappings->pages[i].physical == base)
            return mappings->pages[i].virtual_address;
    if (i >= sizeof(mappings->pages) / sizeof(mappings->pages[0])) return 0;
    vm_offset_t address = ml_io_map(base, 0x1000);
    if (!address) return 0;
    mappings->pages[i].physical = base;
    mappings->pages[i].virtual_address = address;
    ++mappings->count;
    return address;
}

static int read32(void *context, lk_u64 base, lk_u32 offset, lk_u32 *value)
{
    struct display_mappings *mappings = context ? context : &diagnostic_mappings;
    if ((base & 0xfff) || (offset & 3) || offset > 0xffc || !value) return -1;
    vm_offset_t va = map_page(mappings, base);
    if (!va) return -1;
    *value = mmio_read32(va + offset);
    return 0;
}

static int write32(lk_u64 base, lk_u32 offset, lk_u32 value)
{
    if ((base & 0xfff) || (offset & 3) || offset > 0xffc) return -1;
    vm_offset_t va = map_page(&diagnostic_mappings, base);
    if (!va) return -1;
    mmio_write32(va + offset, value);
    return 0;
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
    if ((base & 0xfff) || (offset & 3) || offset > 0xffc) return -1;
    vm_offset_t va = map_page(&scanout_mappings, base);
    if (!va) return -1;
    mmio_write32(va + offset, value);
    return 0;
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
    /* Keep VFP-blank gating by default: writing OVL4/OVL6 addresses during
     * active scanout on the inherited LK pipe causes mid-frame underflow noise. */
    int shadow_latch = 0;
    PE_parse_boot_argn("fb-shadow-latch", &shadow_latch, sizeof(shadow_latch));
    candidate.shadow_latch = shadow_latch == 1 ? 1U : 0U;
    /* Enable 1-flip-per-VSync fast VFP chaining by default (escape hatch: fb-fast-vfp=0). */
    int fast_vfp = 1;
    PE_parse_boot_argn("fb-fast-vfp", &fast_vfp, sizeof(fast_vfp));
    candidate.fast_vfp = fast_vfp == 1 ? 1U : 0U;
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

/* Fast VFP-only check for steady-state 120Hz flipping (~197 us VFP window):
 * requires DSI_STATE_DBG7[12] (VFP_PERIOD) == 1 so we NEVER write OVL4/OVL6
 * during VSA/VBP line-0 pre-fetch (which glitches the top-left corner under
 * BYPASS_SHADOW=1), plus the 4 active pipe line counters == 2460. */
static int scanout_blank(void *context)
{
    (void)context;
    lk_u32 dbg7 = 0, roi4 = 0, roi6 = 0, out0 = 0, out2 = 0;
    if (read32(&scanout_mappings, PEARL_SCANOUT_DSI_BASE, 0x164, &dbg7) ||
        dbg7 == 0xffffffffU) return -1;
    if (!(dbg7 & (1U << 12))) return 0;
    if (read32(&scanout_mappings, 0x14004000ULL, 0x244, &roi4) ||
        read32(&scanout_mappings, 0x14404000ULL, 0x244, &roi6) ||
        read32(&scanout_mappings, 0x14006000ULL, 0x12c, &out0) ||
        read32(&scanout_mappings, 0x14406000ULL, 0x12c, &out2)) return -1;
    if (roi4 == 0xffffffffU || roi6 == 0xffffffffU ||
        out0 == 0xffffffffU || out2 == 0xffffffffU) return -1;
    return (((roi4 >> 16) & 0x1fffU) == PEARL_SCANOUT_HEIGHT &&
            ((roi6 >> 16) & 0x1fffU) == PEARL_SCANOUT_HEIGHT &&
            out0 == PEARL_SCANOUT_HEIGHT &&
            out2 == PEARL_SCANOUT_HEIGHT) ? 1 : 0;
}

static int scanout_irq_disable(void *context)
{
    (void)context;
#if defined(__aarch64__)
    unsigned long daif;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #2" : "=r"(daif) :: "memory");
    return (int)(daif & 0x3c0UL);
#else
    return 0;
#endif
}

static void scanout_irq_restore(void *context, int state)
{
    (void)context;
#if defined(__aarch64__)
    unsigned long daif = (unsigned long)(unsigned int)state;
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
#else
    (void)state;
#endif
}

static const struct pearl_scanout_ops scanout_ops = {
    .read = read32,
    .write = scanout_write,
    .now_ns = scanout_now_ns,
    .blank = scanout_blank,
    .context = &scanout_mappings,
    /* Never retire early on active scanout (~231 us): wait for a genuine
     * post-write EOF so parallel CPU blit never overwrites the live front. */
    .active = NULL,
    .irq_disable = scanout_irq_disable,
    .irq_restore = scanout_irq_restore,
};

static lk_u32 scanout_period_us(void)
{
    static lk_u32 cached_period;
    static unsigned reports;
    if (cached_period && reports >= 4) return cached_period;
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
    if (period) cached_period = period;
    if (reports++ < 4)
        printf("YukinoXNU: DISP PERIOD con=%08x mode=%u vsa=%u vbp=%u vfp=%u vact=%u hfp=%u period-us=%u\n",
            con,mode,vsa,vbp,vfp,vact,hfp,period);
    return period;
}

static int scanout_report(int result, struct pearl_scanout_report *out);

/* MT6895 GCE-D (0x1e980000) hardware CMDQ flip engine state.
 * Activated ONLY after boot-time self-tests prove DMA fetch (mminfra) and
 * pulse-triggered hardware DSI0_EOF (0x139) with zero display writes.
 * Any error or timeout automatically disables GCE-D and falls back cleanly
 * to the Batch 6i CPU Fast-VFP backend. */
static void *gce_buf_va;
static lk_u64 gce_buf_pa;
static lk_u64 gce_mminfra;
static lk_u32 gce_active;
static lk_u16 gce_flip_event = PEARL_GCE_EVENT_DSI0_EOF;
static lk_u32 gce_in_flight;

#if defined(__aarch64__)
extern void FlushPoC_DcacheRegion(vm_offset_t, size_t);
static inline void gce_flush_buf(void *va, size_t len)
{
    FlushPoC_DcacheRegion((vm_offset_t)va, len);
    __asm__ volatile("dsb sy" ::: "memory");
}
#else
static inline void gce_flush_buf(void *va, size_t len)
{
    (void)va;
    (void)len;
}
#endif

static int gce_read32(lk_u32 offset, lk_u32 *value)
{
    return read32(&scanout_mappings, PEARL_GCE_D_BASE, offset, value);
}

static int gce_write32(lk_u32 offset, lk_u32 value)
{
    return write32_scanout(PEARL_GCE_D_BASE, offset, value);
}

static int gce_thr_suspend(unsigned thr)
{
    const lk_u32 base = PEARL_GCE_THR_OFF(thr);
    if (gce_write32(base + PEARL_GCE_THR_SUSPEND_TASK, PEARL_GCE_THR_SUSPEND))
        return -1;
    lk_u64 start = scanout_now_ns(NULL);
    for (unsigned i = 0; i < 50000; ++i) {
        lk_u32 st = 0;
        if (gce_read32(base + PEARL_GCE_THR_CURR_STATUS, &st)) return -1;
        if (st & PEARL_GCE_THR_SUSPENDED) return 0;
        if (scanout_now_ns(NULL) - start >= 1000000ULL) break;
    }
    return -1;
}

static int gce_thr_warm_reset(unsigned thr)
{
    const lk_u32 base = PEARL_GCE_THR_OFF(thr);
    if (gce_write32(base + PEARL_GCE_THR_WARM_RESET, PEARL_GCE_THR_DO_WARM_RESET))
        return -1;
    lk_u64 start = scanout_now_ns(NULL);
    for (unsigned i = 0; i < 50000; ++i) {
        lk_u32 rst = 0;
        if (gce_read32(base + PEARL_GCE_THR_WARM_RESET, &rst)) return -1;
        if (!(rst & PEARL_GCE_THR_DO_WARM_RESET)) return 0;
        if (scanout_now_ns(NULL) - start >= 1000000ULL) break;
    }
    return -1;
}

static void gce_thr_stop(unsigned thr)
{
    const lk_u32 base = PEARL_GCE_THR_OFF(thr);
    lk_u32 en = 0, irq = 0;
    if (!gce_read32(base + PEARL_GCE_THR_ENABLE_TASK, &en) && en)
        (void)gce_thr_suspend(thr);
    (void)gce_thr_warm_reset(thr);
    (void)gce_write32(base + PEARL_GCE_THR_ENABLE_TASK, PEARL_GCE_THR_DISABLED);
    (void)gce_write32(base + PEARL_GCE_THR_SUSPEND_TASK, PEARL_GCE_THR_RESUME);
    if (!gce_read32(base + PEARL_GCE_THR_IRQ_STATUS, &irq) && irq)
        (void)gce_write32(base + PEARL_GCE_THR_IRQ_STATUS, ~irq);
}

static int gce_thr_start(unsigned thr, lk_u64 pa, unsigned inst_count, lk_u64 mminfra)
{
    const lk_u32 base = PEARL_GCE_THR_OFF(thr);
    lk_u32 curr_enc = 0, end_enc = 0, irq = 0;
    if (!inst_count) return -1;
    if (pearl_gce_encode_addr(pa, mminfra, &curr_enc) ||
        pearl_gce_encode_addr(pa + (lk_u64)inst_count * PEARL_GCE_INST_SIZE,
            mminfra, &end_enc))
        return -1;
    if (gce_thr_warm_reset(thr)) return -1;
    if (!gce_read32(base + PEARL_GCE_THR_IRQ_STATUS, &irq) && irq) {
        if (gce_write32(base + PEARL_GCE_THR_IRQ_STATUS, ~irq)) return -1;
    }
    if (gce_write32(base + PEARL_GCE_THR_SUSPEND_TASK, PEARL_GCE_THR_RESUME) ||
        gce_write32(base + PEARL_GCE_THR_INST_CYCLES, 0U) ||
        gce_write32(base + PEARL_GCE_THR_CFG, PEARL_GCE_DISP_PRIO) ||
        gce_write32(base + PEARL_GCE_THR_END_ADDR, end_enc) ||
        gce_write32(base + PEARL_GCE_THR_CURR_ADDR, curr_enc) ||
        gce_write32(base + PEARL_GCE_THR_IRQ_ENABLE, PEARL_GCE_IRQ_EN) ||
        gce_write32(base + PEARL_GCE_THR_ENABLE_TASK, PEARL_GCE_THR_ENABLED))
        return -1;
    return 0;
}

struct gce_test_snap {
    lk_u32 irq, en, st, curr, end, wait, cnt;
    lk_u32 iommu_int, iommu_f0, iommu_id0;
};

#if defined(__aarch64__)
static void gce_enable_debug_smc(void)
{
    register unsigned long x0 __asm__("x0") = 0xC2000518UL; /* MTK_SIP_CMDQ_CONTROL */
    register unsigned long x1 __asm__("x1") = 0UL;          /* CMDQ_ENABLE_DEBUG */
    register unsigned long x2 __asm__("x2") = 0UL;          /* hwid 0 (GCE-D) */
    register unsigned long x3 __asm__("x3") = 0UL;
    __asm__ volatile("smc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "x4", "x5", "x6", "x7", "memory");
}
#else
static void gce_enable_debug_smc(void) {}
#endif

static void gce_dump_dbg(void)
{
    gce_enable_debug_smc();
    lk_u32 dbg0[3] = {0}, dbg2[6] = {0}, dbg3 = 0;
    for (unsigned i = 0; i < 6U; ++i) {
        lk_u32 sel = i < 3U ? ((i << 8) | i) : (i << 8);
        if (write32_scanout(PEARL_GCE_D_DBG_BASE, PEARL_GCE_DBG_CTL, sel)) return;
        if (i < 3U)
            (void)read32(&scanout_mappings, PEARL_GCE_D_DBG_BASE, PEARL_GCE_DBG0, &dbg0[i]);
        (void)read32(&scanout_mappings, PEARL_GCE_D_DBG_BASE, PEARL_GCE_DBG2, &dbg2[i]);
    }
    (void)read32(&scanout_mappings, PEARL_GCE_D_DBG_BASE, PEARL_GCE_DBG3, &dbg3);
    printf("YukinoXNU: GCE-D DBG dbg0=%08x/%08x/%08x dbg2=%08x/%08x/%08x/%08x/%08x/%08x dbg3=%08x\n",
        dbg0[0], dbg0[1], dbg0[2],
        dbg2[0], dbg2[1], dbg2[2], dbg2[3], dbg2[4], dbg2[5], dbg3);
}

static int gce_run_sync_test(unsigned thr, lk_u64 pa, unsigned inst_count,
    lk_u64 mminfra, lk_u64 timeout_us, lk_u64 *elapsed_us_out,
    struct gce_test_snap *snap_out, int dump_dbg_on_fail)
{
    const lk_u32 base = PEARL_GCE_THR_OFF(thr);
    struct gce_test_snap snap = {0};
    lk_u64 start = scanout_now_ns(NULL);
    if (gce_thr_start(thr, pa, inst_count, mminfra)) return -1;
    lk_u32 irq = 0;
    lk_u64 elapsed_ns = 0;
    for (;;) {
        if (gce_read32(base + PEARL_GCE_THR_IRQ_STATUS, &irq)) {
            gce_thr_stop(thr);
            return -1;
        }
        elapsed_ns = scanout_now_ns(NULL) - start;
        if (irq & PEARL_GCE_IRQ_EN) break;
        if (elapsed_ns >= timeout_us * 1000ULL) break;
    }
    if (elapsed_us_out) *elapsed_us_out = elapsed_ns / 1000ULL;
    snap.irq = irq;
    if ((irq & PEARL_GCE_IRQ_DONE) && !(irq & PEARL_GCE_IRQ_ERROR)) {
        (void)gce_write32(base + PEARL_GCE_THR_IRQ_STATUS, ~irq);
        (void)gce_write32(base + PEARL_GCE_THR_ENABLE_TASK, PEARL_GCE_THR_DISABLED);
        if (snap_out) *snap_out = snap;
        return 0;
    }
    /* Capture live thread + MDP IOMMU + GCE_DBG state BEFORE warm reset wipes it. */
    (void)gce_read32(base + PEARL_GCE_THR_ENABLE_TASK, &snap.en);
    (void)gce_read32(base + PEARL_GCE_THR_CURR_STATUS, &snap.st);
    (void)gce_read32(base + PEARL_GCE_THR_CURR_ADDR, &snap.curr);
    (void)gce_read32(base + PEARL_GCE_THR_END_ADDR, &snap.end);
    (void)gce_read32(base + PEARL_GCE_THR_WAIT_TOKEN, &snap.wait);
    (void)gce_read32(base + PEARL_GCE_THR_CNT, &snap.cnt);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x124, &snap.iommu_int);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x130, &snap.iommu_f0);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x150, &snap.iommu_id0);
    if (dump_dbg_on_fail) gce_dump_dbg();
    if (snap_out) *snap_out = snap;
    gce_thr_stop(thr);
    return -1;
}

static int gce_ovl_matches(lk_u64 expected_base)
{
    if (scanout_flip.count != 2U) return -1;
    int matched = 0;
    for (unsigned i = 0; i < 2U; ++i) {
        const struct pearl_scanout_plane *p = &scanout_flip.plane[i];
        lk_u32 low = 0, high = 0;
        if (read32(&scanout_mappings, p->base, PEARL_OVL_ADDR + 0x20U * p->layer, &low) ||
            read32(&scanout_mappings, p->base, PEARL_OVL_ADDR_MSB + 0x20U * p->layer, &high))
            return -1;
        lk_u64 src = ((lk_u64)(high & 0xfU) << 32) | low;
        if (src == expected_base + (lk_u64)p->x * 4ULL) ++matched;
    }
    return matched;
}

#if defined(__aarch64__)
static unsigned long gce_hypmmu_smc(unsigned long fid, unsigned long a1,
    unsigned long a2, unsigned long a3)
{
    register unsigned long x0 __asm__("x0") = fid;
    register unsigned long x1 __asm__("x1") = a1;
    register unsigned long x2 __asm__("x2") = a2;
    register unsigned long x3 __asm__("x3") = a3;
    __asm__ volatile("smc #0"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        :
        : "x4", "x5", "x6", "x7", "memory");
    return x0;
}
#else
static unsigned long gce_hypmmu_smc(unsigned long fid, unsigned long a1,
    unsigned long a2, unsigned long a3)
{
    (void)fid; (void)a1; (void)a2; (void)a3;
    return 0;
}
#endif

static lk_u32 gce_iommu_tlb_addr(lk_u64 iova)
{
    return ((lk_u32)(iova & 0xfffff000ULL)) | ((lk_u32)(iova >> 32));
}

static int gce_setup_mdp_iommu(lk_u64 buf_pa, void *pgd_va, lk_u64 pgd_pa,
    lk_u32 pgd_bytes)
{
    if (!pgd_va || !pgd_pa || (pgd_pa & 0xffffULL) || pgd_pa >= (1ULL << 32) ||
        pgd_bytes < PEARL_IOMMU_PGD_BYTES || buf_pa >= (1ULL << 34))
        return -1;

    lk_u32 existing_pt = 0;
    if (read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, PEARL_IOMMU_PT_BASE,
            &existing_pt) || existing_pt != 0U) {
        printf("YukinoXNU: GCE-D MDP-IOMMU already owns pt=%08x; skipping setup\n",
            existing_pt);
        return -1;
    }

    unsigned long hyp_type2 = gce_hypmmu_smc(PEARL_IOMMU_HYP_TYPE2_EN, 0, 0, 0);

    memset(pgd_va, 0, PEARL_IOMMU_PGD_BYTES);
    lk_u32 *pgd = (lk_u32 *)pgd_va;
    lk_u32 pte = pearl_gce_iommu_section_pte(buf_pa);
    unsigned idx0 = (unsigned)((buf_pa >> 20) & (PEARL_IOMMU_PGD_ENTRIES - 1U));
    unsigned idx1 = (unsigned)(((buf_pa + PEARL_GCE_MMINFRA_DEFAULT) >> 20) &
        (PEARL_IOMMU_PGD_ENTRIES - 1U));
    pgd[idx0] = pte;
    pgd[idx1] = pte;
    gce_flush_buf(pgd_va, PEARL_IOMMU_PGD_BYTES);

    /* Match mainline mt6895_data_mdp mtk_iommu_hw_init (keeping IRQs masked
     * since XNU has no GIC SPI 393 ISR). All MMIO accesses use inline asm so
     * LLVM never emits ldr/str wzr (SRT=31), which corrupts ELR_EL2 in MTK's
     * EL2 HYP-MMU Stage-2 trap emulator. */
    const lk_u64 iommu = PEARL_GCE_MDP_IOMMU_BASE;
    lk_u32 ctrl = 0, wr_len = 0, misc = 0;
    if (read32(&scanout_mappings, iommu, PEARL_IOMMU_CTRL_REG, &ctrl) ||
        read32(&scanout_mappings, iommu, PEARL_IOMMU_WR_LEN_CTRL, &wr_len) ||
        read32(&scanout_mappings, iommu, PEARL_IOMMU_MISC_CTRL, &misc))
        return -1;
    ctrl |= (1U << 3) | (1U << 1);
    wr_len &= ~((1U << 5) | (1U << 21));
    misc &= ~((1U << 3) | (1U << 19) | (1U << 1) | (1U << 17));
    lk_u32 ivrp = (lk_u32)(buf_pa & 0xffffffffULL) | (lk_u32)(buf_pa >> 32);
    lk_u32 pt_val = (lk_u32)(pgd_pa & 0xffffff80ULL) | (lk_u32)(pgd_pa >> 32);

    if (write32_scanout(iommu, PEARL_IOMMU_CTRL_REG, ctrl) ||
        write32_scanout(iommu, PEARL_IOMMU_DCM_DIS, 0U) ||
        write32_scanout(iommu, PEARL_IOMMU_WR_LEN_CTRL, wr_len) ||
        write32_scanout(iommu, PEARL_IOMMU_MISC_CTRL, misc) ||
        write32_scanout(iommu, PEARL_IOMMU_IVRP_PADDR, ivrp) ||
        write32_scanout(iommu, PEARL_IOMMU_PT_BASE, pt_val))
        return -1;

    unsigned long inv0 = 0, inv1 = 0;
    if (hyp_type2 == 1UL) {
        lk_u64 sec0 = buf_pa & ~0xfffffULL;
        lk_u64 sec1 = (buf_pa + PEARL_GCE_MMINFRA_DEFAULT) & ~0xfffffULL;
        inv0 = gce_hypmmu_smc(PEARL_IOMMU_HYP_TYPE2_INV,
            gce_iommu_tlb_addr(sec0), gce_iommu_tlb_addr(sec0 + 0xfffffULL), 0);
        inv1 = gce_hypmmu_smc(PEARL_IOMMU_HYP_TYPE2_INV,
            gce_iommu_tlb_addr(sec1), gce_iommu_tlb_addr(sec1 + 0xfffffULL), 0);
    }

    if (write32_scanout(iommu, PEARL_IOMMU_INV_SEL_GEN2, 0x3U) ||
        write32_scanout(iommu, PEARL_IOMMU_INVALIDATE, 0x2U))
        return -1;

    lk_u32 verify_pt = 0, verify_ivrp = 0, verify_ctrl = 0, verify_misc = 0;
    (void)read32(&scanout_mappings, iommu, PEARL_IOMMU_PT_BASE, &verify_pt);
    (void)read32(&scanout_mappings, iommu, PEARL_IOMMU_IVRP_PADDR, &verify_ivrp);
    (void)read32(&scanout_mappings, iommu, PEARL_IOMMU_CTRL_REG, &verify_ctrl);
    (void)read32(&scanout_mappings, iommu, PEARL_IOMMU_MISC_CTRL, &verify_misc);
    printf("YukinoXNU: GCE-D MDP-IOMMU ready hyp2=%lu inv=%lu/%lu pgd=%llx pt=%08x ivrp=%08x ctrl=%08x misc=%08x pte[%u/%u]=%08x\n",
        hyp_type2, inv0, inv1, (unsigned long long)pgd_pa,
        verify_pt, verify_ivrp, verify_ctrl, verify_misc, idx0, idx1, pte);
    /* Under MTK EL2 HYP-MMU type2, EL2 traps PT_BASE writes and installs its
     * own shadow PGD PA in hardware (e.g. 0x7d100000), syncing guest PTEs on
     * HYP_PMM_HYPMMU_TYPE2_INV (inv=0/0). */
    if (hyp_type2 == 1UL)
        return (verify_pt != 0U && inv0 == 0UL && inv1 == 0UL) ? 0 : -1;
    return verify_pt == pt_val ? 0 : -1;
}

int pearl_display_gce_init(void *buf_va, lk_u64 buf_pa, lk_u32 buf_bytes,
    void *pgd_va, lk_u64 pgd_pa, lk_u32 pgd_bytes)
{
    gce_active = 0;
    gce_in_flight = 0;
    gce_buf_va = NULL;
    gce_buf_pa = 0;
    gce_mminfra = 0;

    int enabled = 1;
    PE_parse_boot_argn("fb-gce", &enabled, sizeof(enabled));
    if (enabled != 1) {
        printf("YukinoXNU: GCE-D CMDQ disabled by boot-arg fb-gce=%d\n", enabled);
        return 0;
    }
    if (!buf_va || !buf_pa || (buf_pa & 0xfffULL) || buf_bytes < 256U ||
        scanout_flip.count != 2U) {
        printf("YukinoXNU: GCE-D CMDQ init skipped (pa=%llx bytes=%u planes=%u)\n",
            (unsigned long long)buf_pa, buf_bytes, scanout_flip.count);
        return 0;
    }
    if (scanout_flip.plane[0].layer >= 4U || scanout_flip.plane[1].layer >= 4U ||
        scanout_flip.plane[0].orig_pitch != scanout_flip.plane[1].orig_pitch) {
        printf("YukinoXNU: GCE-D CMDQ init skipped (asymmetric planes)\n");
        return 0;
    }

    const lk_u32 tbase = PEARL_GCE_THR_OFF(PEARL_GCE_DISP_THR);
    lk_u32 en = 0, st = 0, sec = 0;
    if (gce_read32(tbase + PEARL_GCE_THR_ENABLE_TASK, &en) ||
        gce_read32(tbase + PEARL_GCE_THR_CURR_STATUS, &st) ||
        gce_read32(tbase + PEARL_GCE_THR_SECURITY, &sec) ||
        en != 0U || sec != 0U) {
        printf("YukinoXNU: GCE-D CMDQ thr0 unavailable en=%08x st=%08x sec=%08x\n",
            en, st, sec);
        return -1;
    }

    /* Read inherited GCE-D global regs, real MT6895 MDP IOMMU (0x1e810000),
     * SMI MDP common (0x1e80f000), and MMINFRA config (0x1e800000). */
    lk_u32 gslot = 0, gbus = 0, ggctl = 0, gout = 0, gpref = 0, gtpr = 0;
    (void)gce_read32(PEARL_GCE_THR_SLOT_CYCLES, &gslot);
    (void)gce_read32(PEARL_GCE_BUS_GCTL, &gbus);
    (void)gce_read32(PEARL_GCE_GCTL_VALUE, &ggctl);
    (void)gce_read32(PEARL_GCE_OUTPIN_EVENT, &gout);
    (void)gce_read32(PEARL_GCE_PREFETCH_GSIZE, &gpref);
    (void)gce_read32(PEARL_GCE_TPR_MASK, &gtpr);
    printf("YukinoXNU: GCE-D INIT global slot=%08x bus=%08x gctl=%08x out=%08x pref=%08x tpr=%08x\n",
        gslot, gbus, ggctl, gout, gpref, gtpr);

    lk_u32 mpt = 0, msta = 0, mmisc = 0, mctrl = 0, mint = 0, mf0 = 0, mid0 = 0;
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x000, &mpt);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x008, &msta);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x048, &mmisc);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x110, &mctrl);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x124, &mint);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x130, &mf0);
    (void)read32(&scanout_mappings, PEARL_GCE_MDP_IOMMU_BASE, 0x150, &mid0);
    lk_u32 sbus = 0, sm4u = 0, sdcm = 0, cg0 = 0, cg1 = 0, hre = 0;
    (void)read32(&scanout_mappings, PEARL_GCE_SMI_MDP_BASE, 0x220, &sbus);
    (void)read32(&scanout_mappings, PEARL_GCE_SMI_MDP_BASE, 0x234, &sm4u);
    (void)read32(&scanout_mappings, PEARL_GCE_SMI_MDP_BASE, 0x300, &sdcm);
    (void)read32(&scanout_mappings, PEARL_GCE_MMINFRA_CFG_BASE, 0x100, &cg0);
    (void)read32(&scanout_mappings, PEARL_GCE_MMINFRA_CFG_BASE, 0x110, &cg1);
    (void)read32(&scanout_mappings, PEARL_GCE_MMINFRA_CFG_BASE, 0x280, &hre);
    printf("YukinoXNU: GCE-D INIT mdp-iommu pt=%08x sta=%08x misc=%08x ctrl=%08x int=%08x f0=%08x id0=%08x\n",
        mpt, msta, mmisc, mctrl, mint, mf0, mid0);
    printf("YukinoXNU: GCE-D INIT smi-mdp bus=%08x m4u=%08x dcm=%08x mminfra-cg=%08x/%08x hre=%08x\n",
        sbus, sm4u, sdcm, cg0, cg1, hre);

    /* GCE-D (M4U_LARB32_GCE_D) translates unconditionally through MDP IOMMU
     * (0x1e810000); install a 64 KiB ARMv7s identity L1 table for buf_pa. */
    if (gce_setup_mdp_iommu(buf_pa, pgd_va, pgd_pa, pgd_bytes) != 0) {
        printf("YukinoXNU: GCE-D MDP-IOMMU setup skipped/failed; staying on CPU Fast-VFP\n");
        return -1;
    }

    /* Minimal MT6895 GCE-D global setup; preserve inherited GCE_GCTL_VALUE first. */
    if (gce_write32(PEARL_GCE_TPR_MASK, PEARL_GCE_TPR_EN) ||
        gce_write32(PEARL_GCE_OUTPIN_EVENT, 0U) ||
        gce_write32(PEARL_GCE_BUS_GCTL, PEARL_GCE_ULTRA_EN) ||
        gce_write32(PEARL_GCE_THR_SLOT_CYCLES, PEARL_GCE_SLOT_CYCLES_VAL)) {
        printf("YukinoXNU: GCE-D CMDQ global init write failed\n");
        return -1;
    }

    /* Self-Test 1: No-op [CLEAR_EVENT, EOC, JUMP(+8)] DMA fetch with zero display
     * writes. Try (mminfra=0x40000000, inherited GCTL), (0, inherited GCTL),
     * then (0x40000000, sw_ddr GCTL). */
    lk_u64 *pkt = (lk_u64 *)buf_va;
    unsigned nnoop = pearl_gce_build_noop(pkt, buf_bytes / PEARL_GCE_INST_SIZE);
    if (!nnoop) return -1;
    gce_flush_buf(buf_va, 64);

    static const struct { lk_u64 mminfra; lk_u32 set_gctl; } trials[3] = {
        { PEARL_GCE_MMINFRA_DEFAULT, 0U },
        { 0ULL, 0U },
        { PEARL_GCE_MMINFRA_DEFAULT, PEARL_GCE_GCTL_DDR_SW },
    };
    int noop_ok = 0;
    lk_u64 chosen_mminfra = 0, noop_us = 0;
    for (unsigned c = 0; c < 3U; ++c) {
        if (trials[c].set_gctl)
            (void)gce_write32(PEARL_GCE_GCTL_VALUE, trials[c].set_gctl);
        struct gce_test_snap snap = {0};
        if (gce_run_sync_test(PEARL_GCE_DISP_THR, buf_pa, nnoop,
                trials[c].mminfra, 5000ULL, &noop_us, &snap, c == 0U) == 0) {
            chosen_mminfra = trials[c].mminfra;
            noop_ok = 1;
            break;
        }
        printf("YukinoXNU: GCE-D noop[%u] mminfra=%#llx gctl=%08x failed irq=%08x en=%x st=%08x curr=%08x end=%08x cnt=%08x wait=%08x iommu=%08x/%08x/%08x us=%llu\n",
            c, (unsigned long long)trials[c].mminfra,
            trials[c].set_gctl ? trials[c].set_gctl : ggctl,
            snap.irq, snap.en, snap.st, snap.curr, snap.end, snap.cnt, snap.wait,
            snap.iommu_int, snap.iommu_f0, snap.iommu_id0,
            (unsigned long long)noop_us);
    }
    if (!noop_ok) {
        printf("YukinoXNU: GCE-D CMDQ noop failed; staying on CPU Fast-VFP\n");
        return -1;
    }

    /* Self-Test 2: Read-only 2-frame pulse probes on MUTEX0_EOF (0x156) and
     * DSI0_EOF (0x139) with immediate DSI VFP + OVL/RDMA line sampling.
     * Prefer MUTEX0_EOF when it pulses in VFP so OVL4/OVL6 addresses are never
     * written after VSA/VBP line-0 pre-fetch under BYPASS_SHADOW=1. */
    lk_u32 ovl4_sh = 0, ovl4_en = 0, ovl6_sh = 0, ovl6_en = 0;
    (void)read32(&scanout_mappings, 0x14004000ULL, 0x004, &ovl4_sh);
    (void)read32(&scanout_mappings, 0x14004000ULL, 0x00c, &ovl4_en);
    (void)read32(&scanout_mappings, 0x14404000ULL, 0x004, &ovl6_sh);
    (void)read32(&scanout_mappings, 0x14404000ULL, 0x00c, &ovl6_en);
    printf("YukinoXNU: OVL4 sh=%08x en=%08x OVL6 sh=%08x en=%08x\n",
        ovl4_sh, ovl4_en, ovl6_sh, ovl6_en);
    lk_u32 r0_ints = 0, r0_gmc0 = 0, r0_gmc1 = 0, r0_gmc2 = 0, r0_fifo = 0, r0_flog = 0;
    lk_u32 o4_g1 = 0, o4_fc = 0, o4_g2 = 0, o4_sta = 0, dsi_sta = 0;
    (void)read32(&scanout_mappings, 0x14006000ULL, 0x004, &r0_ints);
    (void)read32(&scanout_mappings, 0x14006000ULL, 0x030, &r0_gmc0);
    (void)read32(&scanout_mappings, 0x14006000ULL, 0x034, &r0_gmc1);
    (void)read32(&scanout_mappings, 0x14006000ULL, 0x03c, &r0_gmc2);
    (void)read32(&scanout_mappings, 0x14006000ULL, 0x040, &r0_fifo);
    (void)read32(&scanout_mappings, 0x14006000ULL, 0x044, &r0_flog);
    (void)read32(&scanout_mappings, 0x14004000ULL, 0x0c8, &o4_g1);
    (void)read32(&scanout_mappings, 0x14004000ULL, 0x0d0, &o4_fc);
    (void)read32(&scanout_mappings, 0x14004000ULL, 0x1e0, &o4_g2);
    (void)read32(&scanout_mappings, 0x14004000ULL, 0x008, &o4_sta);
    (void)read32(&scanout_mappings, PEARL_SCANOUT_DSI_BASE, 0x00c, &dsi_sta);
    printf("YukinoXNU: RDMA0 ints=%08x gmc=%08x/%08x/%08x fifo=%08x/%08x OVL4 g=%08x/%08x/%08x sta=%08x DSI0 sta=%08x\n",
        r0_ints, r0_gmc0, r0_gmc1, r0_gmc2, r0_fifo, r0_flog, o4_g1, o4_fc, o4_g2, o4_sta, dsi_sta);

    static const lk_u16 probe_events[2] = {
        PEARL_GCE_EVENT_MUTEX0_EOF, PEARL_GCE_EVENT_DSI0_EOF
    };
    int ev_ok[2] = { 0, 0 };
    int ev_vfp[2] = { 0, 0 };
    lk_u64 ev_eof1[2] = { 0, 0 }, ev_eof2[2] = { 0, 0 };
    struct gce_test_snap ev_s1[2] = {{0}}, ev_s2[2] = {{0}};
    for (unsigned ei = 0; ei < 2U; ++ei) {
        unsigned neof = pearl_gce_build_eof_probe(pkt, buf_bytes / PEARL_GCE_INST_SIZE,
            probe_events[ei]);
        if (!neof) continue;
        gce_flush_buf(buf_va, 64);
        int ok = (gce_run_sync_test(PEARL_GCE_DISP_THR, buf_pa, neof,
                      chosen_mminfra, 25000ULL, &ev_eof1[ei], &ev_s1[ei], 0) == 0 &&
                  gce_run_sync_test(PEARL_GCE_DISP_THR, buf_pa, neof,
                      chosen_mminfra, 25000ULL, &ev_eof2[ei], &ev_s2[ei], 0) == 0 &&
                  ev_eof2[ei] >= 4000ULL);
        lk_u32 dbg7 = 0, roi4 = 0, roi6 = 0, out0 = 0, out2 = 0;
        (void)read32(&scanout_mappings, PEARL_SCANOUT_DSI_BASE, 0x164, &dbg7);
        (void)read32(&scanout_mappings, 0x14004000ULL, 0x244, &roi4);
        (void)read32(&scanout_mappings, 0x14404000ULL, 0x244, &roi6);
        (void)read32(&scanout_mappings, 0x14006000ULL, 0x12c, &out0);
        (void)read32(&scanout_mappings, 0x14406000ULL, 0x12c, &out2);
        ev_ok[ei] = ok;
        ev_vfp[ei] = (dbg7 & (1U << 12)) ? 1 : 0;
        printf("YukinoXNU: GCE-D event 0x%x probe ok=%d eof1=%llu eof2=%llu dbg7=%08x vfp=%d ovl=%u/%u rdma=%u/%u\n",
            probe_events[ei], ok, (unsigned long long)ev_eof1[ei],
            (unsigned long long)ev_eof2[ei], dbg7, ev_vfp[ei],
            (roi4 >> 16) & 0x1fffU, (roi6 >> 16) & 0x1fffU, out0, out2);
    }

    int chosen_ei = -1;
    if (ev_ok[0] && (ev_vfp[0] || !ev_vfp[1])) {
        chosen_ei = 0;
    } else if (ev_ok[1]) {
        chosen_ei = 1;
    } else if (ev_ok[0]) {
        chosen_ei = 0;
    }
    if (chosen_ei < 0) {
        printf("YukinoXNU: GCE-D EOF probe failed irq=%08x/%08x eof1-us=%llu eof2-us=%llu curr=%08x/%08x wait=%08x/%08x; staying on CPU Fast-VFP\n",
            ev_s1[1].irq, ev_s2[1].irq, (unsigned long long)ev_eof1[1],
            (unsigned long long)ev_eof2[1], ev_s1[1].curr, ev_s2[1].curr,
            ev_s1[1].wait, ev_s2[1].wait);
        return -1;
    }

    gce_flip_event = probe_events[chosen_ei];
    gce_buf_va = buf_va;
    gce_buf_pa = buf_pa;
    gce_mminfra = chosen_mminfra;
    gce_active = 1;
    gce_in_flight = 0;
    if (scanout_flip.report.events == 0ULL) scanout_flip.report.events = 1ULL;
    printf("YukinoXNU: GCE-D CMDQ flip active thr=%u pa=%llx mminfra=%#llx eof-event=0x%x noop-us=%llu eof1-us=%llu eof2-us=%llu\n",
        PEARL_GCE_DISP_THR, (unsigned long long)buf_pa,
        (unsigned long long)chosen_mminfra, gce_flip_event,
        (unsigned long long)noop_us, (unsigned long long)ev_eof1[chosen_ei],
        (unsigned long long)ev_eof2[chosen_ei]);
    return 1;
}

static int gce_scanout_begin(lk_u64 from, lk_u64 to, lk_u32 pitch, lk_u32 period_us)
{
    if (scanout_flip.result == PEARL_SCANOUT_UNSAFE || gce_in_flight ||
        (scanout_flip.report.phase != PEARL_SCANOUT_IDLE &&
         scanout_flip.report.phase != PEARL_SCANOUT_RETIRED &&
         scanout_flip.report.phase != PEARL_SCANOUT_RESTORED &&
         scanout_flip.report.phase != PEARL_SCANOUT_FAILED))
        return PEARL_SCANOUT_REFUSED;

    lk_u64 generation = scanout_flip.report.generation + 1ULL;
    lk_u64 events = scanout_flip.report.events ? scanout_flip.report.events : 1ULL;
    struct pearl_scanout_report report = {0};
    report.generation = generation;
    report.events = events;
    report.submitted_event = events;
    report.from = from;
    report.to = to;
    report.started_ns = scanout_now_ns(NULL);
    report.period_us = period_us;
    scanout_flip.report = report;
    scanout_flip.paused = 0;
    scanout_flip.shadow_submitted = 0;
    scanout_flip.result = PEARL_SCANOUT_WAITING;

    if (scanout_flip.count != 2U || from != scanout_flip.physical ||
        !to || from == to || (to & 0xfU) || to >= (1ULL << 36) ||
        pitch != scanout_flip.plane[0].orig_pitch ||
        pitch != scanout_flip.plane[1].orig_pitch ||
        (lk_u64)pitch * PEARL_SCANOUT_HEIGHT > (1ULL << 36) - to ||
        period_us < 5000U || period_us > 33334U) {
        scanout_flip.report.error = PEARL_SCANOUT_ERROR_ARGUMENT;
        scanout_flip.report.phase = PEARL_SCANOUT_FAILED;
        scanout_flip.result = PEARL_SCANOUT_REFUSED;
        return PEARL_SCANOUT_REFUSED;
    }

    const struct pearl_scanout_plane *p0 = &scanout_flip.plane[0];
    const struct pearl_scanout_plane *p1 = &scanout_flip.plane[1];
    unsigned ninst = pearl_gce_build_dual_flip((lk_u64 *)gce_buf_va, 32U,
        gce_flip_event,
        (lk_u32)(p0->base + PEARL_OVL_ADDR + 0x20U * p0->layer),
        (lk_u32)(p0->base + PEARL_OVL_ADDR_MSB + 0x20U * p0->layer),
        to + (lk_u64)p0->x * 4ULL,
        (lk_u32)(p1->base + PEARL_OVL_ADDR + 0x20U * p1->layer),
        (lk_u32)(p1->base + PEARL_OVL_ADDR_MSB + 0x20U * p1->layer),
        to + (lk_u64)p1->x * 4ULL);
    if (!ninst) {
        gce_active = 0;
        scanout_flip.report.error = PEARL_SCANOUT_ERROR_ARGUMENT;
        scanout_flip.report.phase = PEARL_SCANOUT_FAILED;
        scanout_flip.result = PEARL_SCANOUT_REFUSED;
        return PEARL_SCANOUT_REFUSED;
    }
    gce_flush_buf(gce_buf_va, 128);

    if (gce_thr_start(PEARL_GCE_DISP_THR, gce_buf_pa, ninst, gce_mminfra)) {
        printf("YukinoXNU: GCE-D CMDQ start failed gen=%llu; falling back to CPU Fast-VFP\n",
            (unsigned long long)generation);
        gce_thr_stop(PEARL_GCE_DISP_THR);
        gce_active = 0;
        scanout_flip.report.error = PEARL_SCANOUT_ERROR_IO;
        scanout_flip.report.phase = PEARL_SCANOUT_FAILED;
        scanout_flip.result = PEARL_SCANOUT_REFUSED;
        return PEARL_SCANOUT_REFUSED;
    }

    scanout_flip.target_pitch = pitch;
    scanout_flip.report.phase = PEARL_SCANOUT_PENDING;
    scanout_flip.report.submitted_ns = scanout_now_ns(NULL);
    scanout_flip.deadline_ns = scanout_flip.report.started_ns + 50000000ULL;
    gce_in_flight = 1;
    return PEARL_SCANOUT_WAITING;
}

static int gce_complete_retire(lk_u64 now)
{
    const lk_u64 to = scanout_flip.report.to;
    scanout_flip.physical = to;
    for (unsigned i = 0; i < 2U; ++i) {
        scanout_flip.plane[i].source = to + (lk_u64)scanout_flip.plane[i].x * 4ULL;
        scanout_flip.plane[i].pitch = scanout_flip.target_pitch;
    }
    ++scanout_flip.report.events;
    scanout_flip.report.observed_event = scanout_flip.report.events;
    scanout_flip.report.observed_ns = now;
    scanout_flip.report.retired_ns = now;
    scanout_flip.report.phase = PEARL_SCANOUT_RETIRED;
    scanout_flip.report.touched = 0;
    scanout_flip.result = PEARL_SCANOUT_PRESENTED;
    return PEARL_SCANOUT_PRESENTED;
}

static int gce_scanout_poll(void)
{
    const lk_u32 tbase = PEARL_GCE_THR_OFF(PEARL_GCE_DISP_THR);
    lk_u32 irq = 0;
    if (gce_read32(tbase + PEARL_GCE_THR_IRQ_STATUS, &irq)) {
        gce_thr_stop(PEARL_GCE_DISP_THR);
        gce_in_flight = 0;
        gce_active = 0;
        if (gce_ovl_matches(scanout_flip.report.from) == 2) {
            scanout_flip.report.error = PEARL_SCANOUT_ERROR_IO;
            scanout_flip.report.phase = PEARL_SCANOUT_FAILED;
            scanout_flip.report.touched = 0;
            scanout_flip.result = PEARL_SCANOUT_REFUSED;
            return PEARL_SCANOUT_REFUSED;
        }
        scanout_flip.report.touched = 1;
        return pearl_scanout_restore(&scanout_flip, &scanout_ops);
    }

    if ((irq & PEARL_GCE_IRQ_DONE) && !(irq & PEARL_GCE_IRQ_ERROR)) {
        (void)gce_write32(tbase + PEARL_GCE_THR_IRQ_STATUS, ~irq);
        (void)gce_write32(tbase + PEARL_GCE_THR_ENABLE_TASK, PEARL_GCE_THR_DISABLED);
        gce_in_flight = 0;
        if (gce_ovl_matches(scanout_flip.report.to) == 2)
            return gce_complete_retire(scanout_now_ns(NULL));
        printf("YukinoXNU: GCE-D CMDQ OVL readback mismatch gen=%llu to=%llx; restoring on CPU\n",
            (unsigned long long)scanout_flip.report.generation,
            (unsigned long long)scanout_flip.report.to);
        gce_active = 0;
        scanout_flip.report.touched = 1;
        return pearl_scanout_restore(&scanout_flip, &scanout_ops);
    }

    lk_u64 now = scanout_now_ns(NULL);
    if ((irq & PEARL_GCE_IRQ_ERROR) || now >= scanout_flip.deadline_ns) {
        lk_u32 curr = 0, end = 0, st = 0, wait = 0;
        (void)gce_read32(tbase + PEARL_GCE_THR_CURR_ADDR, &curr);
        (void)gce_read32(tbase + PEARL_GCE_THR_END_ADDR, &end);
        (void)gce_read32(tbase + PEARL_GCE_THR_CURR_STATUS, &st);
        (void)gce_read32(tbase + PEARL_GCE_THR_WAIT_TOKEN, &wait);
        printf("YukinoXNU: GCE-D CMDQ flip %s gen=%llu irq=%08x curr=%08x end=%08x st=%08x wait=%08x; falling back to CPU Fast-VFP\n",
            (irq & PEARL_GCE_IRQ_ERROR) ? "error" : "timeout",
            (unsigned long long)scanout_flip.report.generation,
            irq, curr, end, st, wait);
        gce_thr_stop(PEARL_GCE_DISP_THR);
        gce_in_flight = 0;
        gce_active = 0;
        if (gce_ovl_matches(scanout_flip.report.from) == 2) {
            scanout_flip.report.error = PEARL_SCANOUT_ERROR_TIMEOUT;
            scanout_flip.report.phase = PEARL_SCANOUT_FAILED;
            scanout_flip.report.touched = 0;
            scanout_flip.result = PEARL_SCANOUT_REFUSED;
            return PEARL_SCANOUT_REFUSED;
        }
        scanout_flip.report.touched = 1;
        return pearl_scanout_restore(&scanout_flip, &scanout_ops);
    }

    return PEARL_SCANOUT_WAITING;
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
            printf("YukinoXNU: DISP %s EOF gen=%llu phase=%u events=%llu submit=%llu observe=%llu ack=%08x/%08x period-us=%u error=%u result=%d\n",
                gce_active ? "GCE" : "CPU",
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
    lk_u32 period = scanout_period_us();
    if (gce_active)
        return scanout_report(gce_scanout_begin(from, to, pitch, period), out);
    return scanout_report(pearl_scanout_begin(&scanout_flip, &scanout_ops,
        from, to, pitch, period), out);
}

int pearl_display_scanout_poll(struct pearl_scanout_report *out)
{
    if (gce_in_flight)
        return scanout_report(gce_scanout_poll(), out);
    return scanout_report(pearl_scanout_poll(&scanout_flip, &scanout_ops), out);
}

int pearl_display_scanout_restore(struct pearl_scanout_report *out)
{
    if (gce_in_flight) {
        gce_thr_stop(PEARL_GCE_DISP_THR);
        gce_in_flight = 0;
        if (gce_ovl_matches(scanout_flip.report.from) != 2)
            scanout_flip.report.touched = 1;
    }
    return scanout_report(pearl_scanout_restore(&scanout_flip, &scanout_ops), out);
}

int pearl_display_scanout_cancel(struct pearl_scanout_report *out)
{
    if (gce_in_flight) {
        gce_thr_stop(PEARL_GCE_DISP_THR);
        gce_in_flight = 0;
        if (gce_ovl_matches(scanout_flip.report.from) == 2) {
            scanout_flip.report.error = PEARL_SCANOUT_ERROR_CANCELLED;
            scanout_flip.report.phase = PEARL_SCANOUT_FAILED;
            scanout_flip.report.touched = 0;
            scanout_flip.result = PEARL_SCANOUT_REFUSED;
            return scanout_report(PEARL_SCANOUT_REFUSED, out);
        }
        if (gce_ovl_matches(scanout_flip.report.to) == 2)
            return scanout_report(gce_complete_retire(scanout_now_ns(NULL)), out);
        scanout_flip.report.touched = 1;
        return scanout_report(pearl_scanout_restore(&scanout_flip, &scanout_ops), out);
    }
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
    static int applied_hz;
    int hz = 0;
    if (!PE_parse_boot_argn("panel-hz", &hz, sizeof(hz)) &&
        !PE_parse_boot_argn("phz", &hz, sizeof(hz))) return 0;
    if (hz != 90 && hz != 120) return 0;
    if (__atomic_exchange_n(&attempted, 1, __ATOMIC_ACQ_REL))
        return __atomic_load_n(&applied_hz, __ATOMIC_ACQUIRE);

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
        int res90 = after == 60 ? 90 : 0;
        __atomic_store_n(&applied_hz, res90, __ATOMIC_RELEASE);
        return res90;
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
    int res120 = (!dcs_err && after_vfp == 60 && after_hfp == 380) ? 120 : 0;
    __atomic_store_n(&applied_hz, res120, __ATOMIC_RELEASE);
    return res120;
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
