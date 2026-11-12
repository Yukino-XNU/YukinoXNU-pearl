#include <lk/xnu.h>
#include <lk/adt.h>
#include <lk/memory.h>

static int overlap(struct lk_memory_range a, struct lk_memory_range b)
{
    return a.base < b.base + b.size && b.base < a.base + a.size;
}
/* These are Apple ADT bus tuples, all little endian and 64-bit. The physical
 * resources are supplied and validated by each platform, not invented here. */
int lk_xnu_write_io(struct lk_adt_writer *w, const struct lk_xnu_io *io)
{
    if (!w || !io || !io->soc.base || !io->soc.size ||
        io->gicd.size < 0x10000 || io->gicr.size < 0x20000 ||
        io->soc.size > ~(lk_u64)0 - io->soc.base ||
        !lk_memory_range_contains(&io->soc, &io->gicd) ||
        !lk_memory_range_contains(&io->soc, &io->gicr) ||
        overlap(io->gicd, io->gicr) ||
        (io->pl011.size && (io->pl011.size < 0x1000 ||
                           !lk_memory_range_contains(&io->soc, &io->pl011) ||
                           overlap(io->pl011, io->gicd) || overlap(io->pl011, io->gicr)))) return -1;
    if ((io->canvas_width || io->canvas_height || io->canvas_dpi) &&
        (!io->framebuffer || !io->canvas_width || !io->canvas_height || !io->canvas_dpi ||
         io->canvas_width>16384 || io->canvas_height>16384 || io->canvas_dpi>1000)) return -1;
    unsigned char ranges[24], gic[32];
    const lk_u64 values[] = {0, io->soc.base, io->soc.size,
        io->gicd.base - io->soc.base, io->gicd.size,
        io->gicr.base - io->soc.base, io->gicr.size};
    for (lk_u32 i = 0; i < 7; ++i)
        for (lk_u32 j = 0; j < 8; ++j)
            (i < 3 ? ranges : gic)[(i < 3 ? i : i - 3) * 8 + j] = values[i] >> (j * 8);
    if (lk_adt_begin(w, "arm-io") || lk_adt_string(w, "device_type", "soc") ||
        lk_adt_property(w, "ranges", ranges, sizeof(ranges)) ||
        lk_adt_begin(w, "gic") || lk_adt_string(w, "compatible", "arm,gic-v3") ||
        /* PE looks the distributor up by this property, not by compatible. */
        lk_adt_string(w, "interrupt-controller", "master") ||
        lk_adt_property(w, "reg", gic, sizeof(gic)) || lk_adt_end(w)) return -1;
    /* arm64 only requires the timer base to be mapped and non-zero; the
     * architected timer itself is a system register. Point it at the same
     * window rather than inventing an MMIO timer this SoC does not have. */
    if (lk_adt_begin(w, "timer") || lk_adt_string(w, "device_type", "timer") ||
        lk_adt_string(w, "compatible", "arm,armv8-timer") ||
        lk_adt_property(w, "reg", gic, 16) || lk_adt_end(w)) return -1;
    /* CPU topology is published by prepare.c at the root /cpus node with
     * the real MPIDR affinities and a single running boot CPU. Do not add a
     * second cpus node under arm-io: it duplicates every CPU and breaks the
     * boot-CPU selection/SGI wait. */
    /* The UFS driver maps its controller from this node (bootloader leaves the
     * link up, the kernel only takes over the transfer lists). */
    if (io->ufs.size) {
        const lk_u64 ufs[2] = {io->ufs.base, io->ufs.size};
        unsigned char raw[16];
        for (lk_u32 i = 0; i < 2; ++i)
            for (lk_u32 j = 0; j < 8; ++j) raw[i * 8 + j] = (unsigned char)(ufs[i] >> (j * 8));
        if (lk_adt_begin(w, "pearl-ufs") ||
            lk_adt_string(w, "compatible", "mediatek,mt8183-ufshci") ||
            lk_adt_property(w, "reg", raw, sizeof(raw)) || lk_adt_end(w)) return -1;
    }
    if (io->pl011.size && (lk_adt_begin(w, "uart0") ||
        lk_adt_string(w, "compatible", "arm,pl011") ||
        lk_adt_u64_pair(w, "reg", io->pl011.base - io->soc.base, io->pl011.size) || lk_adt_end(w))) return -1;
    if(io->framebuffer){
        const struct lk_framebuffer *fb=io->framebuffer;
        lk_u32 cw=io->canvas_width ? io->canvas_width:fb->width;
        lk_u32 ch=io->canvas_height ? io->canvas_height:fb->height;
        lk_u32 dpi=io->canvas_dpi ? io->canvas_dpi:io->display_dpi;
        lk_u32 pitch=io->canvas_width ? (cw*4+63)&~63U:fb->stride;
        unsigned char fbreg[16];
        const lk_u64 fbpair[2] = {fb->base, fb->size};
        for (lk_u32 i = 0; i < 2; ++i)
            for (lk_u32 j = 0; j < 8; ++j) fbreg[i*8+j] = (unsigned char)(fbpair[i] >> (j*8));
        if(lk_simplefb_validate(fb) || !io->display_dpi || io->display_dpi>1000 ||
           lk_adt_begin(w,"disp0") || lk_adt_string(w,"compatible","yukino,framebuffer") ||
           lk_adt_string(w,"device_type","display-subsystem") ||
           /* Userland's canvas is distinct from the physical boot framebuffer. */
           lk_adt_property(w,"reg",fbreg,sizeof(fbreg)) ||
           lk_adt_property(w,"canvas-width",&cw,4) ||
           lk_adt_property(w,"canvas-height",&ch,4) ||
           lk_adt_property(w,"framebuffer-pitch",&pitch,4) ||
           lk_adt_property(w,"scanout-width",&fb->width,4) ||
           lk_adt_property(w,"scanout-height",&fb->height,4) ||
           lk_adt_property(w,"scanout-pitch",&fb->stride,4) ||
           lk_adt_property(w,"physical-dpi",&io->display_dpi,4) ||
           lk_adt_property(w,"display-dpi",&dpi,4) || lk_adt_end(w))return -1;
    }
    return lk_adt_end(w);
}
