/* SPDX-License-Identifier: MIT */
/* First-graphics-frame MT6895 display observation. No ownership change,
 * interrupt ACK, clock/power write, DMA mapping or panel command is issued. */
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

/* Called by the serialized framebuffer workloop. Both OVL fetches and both
 * RDMA outputs must have reached the active height. This only identifies the
 * blanking interval; the presenter must detect its leading edge. */
int pearl_display_scanout_blank(void)
{
    struct pearl_display_timing sample;
    const lk_u32 height=2460;
    if (pearl_display_timing_capture(read32,&scanout_mappings,&sample) ||
        !sample.stable || sample.dsi_state!=PEARL_DISP_COMPLETE ||
        sample.dsi_mode!=1 || sample.rdma_line_valid_mask!=3 ||
        (sample.ovl_roi_valid_mask&0xaU)!=0xaU) return -1;

    lk_u32 vfp, vact;
    if (read32(&scanout_mappings,0x14017000,0x28,&vfp) ||
        read32(&scanout_mappings,0x14017000,0x2c,&vact) ||
        vfp!=1330 || vact!=height) return -1;

    lk_u32 left=(sample.ovl_roi[1]>>16)&0x1fffU;
    lk_u32 right=(sample.ovl_roi[3]>>16)&0x1fffU;
    lk_u32 out0=sample.rdma_out_line[0],out1=sample.rdma_out_line[1];
    if (left>height || right>height || out0>height || out1>height) return -1;
    return left==height && right==height && out0==height && out1==height;
}

/* Stage A1: 60 -> 90 Hz is a pure VFP change on this panel.  Do not touch
 * DCS, PLL/clock, DSC, OVL, RDMA or MUTEX here.  One write per boot, and only
 * after every inherited 60 Hz timing field matches.  A failed precondition
 * leaves the panel at 60 Hz. */
static void pearl_display_apply_boot_refresh(void)
{
    static lk_u32 attempted;
    int hz = 0;
    if (!PE_parse_boot_argn("panel-hz", &hz, sizeof(hz)) || hz != 90) return;
    if (__atomic_exchange_n(&attempted, 1, __ATOMIC_ACQ_REL)) return;

    const lk_u64 base = 0x14017000;
    lk_u32 con, mode, vsa, vbp, vfp, vact, hfp;
    if (read32(NULL, base, 0x10, &con) || read32(NULL, base, 0x14, &mode) ||
        read32(NULL, base, 0x20, &vsa) || read32(NULL, base, 0x24, &vbp) ||
        read32(NULL, base, 0x28, &vfp) || read32(NULL, base, 0x2c, &vact) ||
        read32(NULL, base, 0x58, &hfp)) {
        printf("PearlPanel: 90Hz read failed; staying at 60Hz\n");
        return;
    }
    if (!(con & 2) || mode != 1 || vsa != 8 || vbp != 12 ||
        vfp != 1330 || vact != 2460 || hfp != 972) {
        printf("PearlPanel: 90Hz precondition mismatch con=%08x mode=%u vsa=%u vbp=%u vfp=%u vact=%u hfp=%u; staying at 60Hz\n",
            con, mode, vsa, vbp, vfp, vact, hfp);
        return;
    }
    if (write32(base, 0x28, 60)) {
        printf("PearlPanel: 90Hz VFP write failed; staying at 60Hz\n");
        return;
    }
    lk_u32 after = 0;
    read32(NULL, base, 0x28, &after);
    printf("PearlPanel: 90Hz VFP %u -> %u (DSI timing only)\n", vfp, after);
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
