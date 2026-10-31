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
    /* PE reads timebase-frequency from a /cpus child with state="running";
     * without it the kernel assumes 24 MHz and every lock timeout is wrong. */
    if (io->timebase_frequency) {
        /* XNU sizes the boot CPU mask from the /cpus children, so every core
         * LK brought up must be described here or cpus=N is clamped. */
        if (lk_adt_begin(w, "cpus")) return -1;
        for (unsigned i = 0; i < 8; ++i) {
            /* Build the name at run time: a pointer table would emit absolute
             * relocations the position-independent LK image cannot carry. */
            char cpu_name[5] = {'c', 'p', 'u', (char)('0' + i), 0};
            lk_u32 cpu_reg = i;
            /* XNU uses state=="running" only to identify the boot CPU: every
             * running child is treated as another boot CPU and trips
             * assert(topology_info.boot_cpu == NULL) in ml_parse_cpu_topology().
             * Mark exactly cpu0 running; the other cores are still enumerated
             * (and enabled) through reg + cpumask. */
            const char *state = (i == 0) ? "running" : "disabled";
            if (lk_adt_begin(w, cpu_name) ||
                /* XNU derives the hardware CPU id from reg, not from the node
                 * name, so this property is what actually enables SMP. */
                lk_adt_property(w, "reg", &cpu_reg, 4) ||
                lk_adt_string(w, "state", state) ||
                lk_adt_property(w, "timebase-frequency", &io->timebase_frequency, 4) ||
                lk_adt_end(w)) return -1;
        }
        if (lk_adt_end(w)) return -1;
    }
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
        unsigned char fbreg[16];
        const lk_u64 fbpair[2] = {fb->base, fb->size};
        for (lk_u32 i = 0; i < 2; ++i)
            for (lk_u32 j = 0; j < 8; ++j) fbreg[i*8+j] = (unsigned char)(fbpair[i] >> (j*8));
        if(lk_simplefb_validate(fb) || !io->display_dpi || io->display_dpi>1000 ||
           lk_adt_begin(w,"disp0") || lk_adt_string(w,"compatible","yukino,framebuffer") ||
           lk_adt_string(w,"device_type","display-subsystem") ||
           /* The built-in AppleCLCD reads these to publish the panel. */
           lk_adt_property(w,"reg",fbreg,sizeof(fbreg)) ||
           lk_adt_property(w,"canvas-width",&fb->width,4) ||
           lk_adt_property(w,"canvas-height",&fb->height,4) ||
           lk_adt_property(w,"framebuffer-pitch",&fb->stride,4) ||
           lk_adt_property(w,"display-dpi",&io->display_dpi,4) || lk_adt_end(w))return -1;
    }
    return lk_adt_end(w);
}
