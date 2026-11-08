#include <lk/cpu.h>
#include <lk/log.h>

const char *lk_cpu_arm_part(lk_u32 part)
{
    switch (part) {
    case 0xd03: return "Cortex-A53";
    case 0xd05: return "Cortex-A55";
    case 0xd07: return "Cortex-A57";
    case 0xd41: return "Cortex-A78";
    case 0xd46: return "Cortex-A510";
    case 0xd4d: return "Cortex-A715";
    case 0xd4e: return "Cortex-X3";
    default: return "unidentified ARM part";
    }
}

void lk_cpu_log_info(const char *role)
{
    lk_u64 midr, mpidr;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    lk_u32 implementer = (midr >> 24) & 255, part = (midr >> 4) & 4095;
    lk_puts("YukinoXNU: "); lk_puts(role); lk_puts(" CPU ");
    lk_puts(implementer == 0x41 ? lk_cpu_arm_part(part) : "unidentified implementer");
    lk_puts(" part="); lk_puthex(part);
    lk_puts(" affinity="); lk_puthex(mpidr & 0xff00ffffffULL);
    lk_puts("\n");
    lk_debug_event("cpu.midr", midr);
    lk_debug_event("cpu.mpidr", mpidr);
#ifdef LK_DEBUG
    lk_u64 revidr;
    __asm__ volatile("mrs %0, revidr_el1" : "=r"(revidr));
    lk_debug_event("cpu.revidr", revidr);
#endif
}

/* The entry has already checked M=C=0 and installed exception vectors.
 * The loaded image is immutable and clean to PoC under the boot protocol.
 */
lk_u64 lk_cpu_enable_icache(lk_u64 exception_level)
{
    lk_u64 control;
    if (exception_level == 2) __asm__ volatile("mrs %0, sctlr_el2" : "=r"(control));
    else __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
    if (!(control & (1U << 12))) {
        __asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
        control |= 1U << 12;
        if (exception_level == 2)
            __asm__ volatile("msr sctlr_el2, %0; isb" :: "r"(control) : "memory");
        else __asm__ volatile("msr sctlr_el1, %0; isb" :: "r"(control) : "memory");
    }
    if (exception_level == 2) __asm__ volatile("mrs %0, sctlr_el2" : "=r"(control));
    else __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
    return control;
}

lk_u64 lk_cpu_ticks(void)
{
    lk_u64 ticks;
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(ticks) :: "memory");
    return ticks;
}

lk_u32 lk_cpu_counter_frequency(void)
{
    lk_u64 frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    return (lk_u32)frequency;
}

/* Bring-up identity map for the low 4GiB, 4KiB granule, 2MiB blocks.
 *
 * The D-cache stays disabled on purpose: the XNU handoff must arrive with
 * SCTLR.M=C=0, so keeping C=0 avoids cleaning/invalidating dirty lines before
 * the jump. MMU translation is still worth enabling because it replaces the
 * default Device-nGnRnE type (used while the MMU is off) with Normal
 * non-cacheable for the framebuffer, which allows the core to combine stores.
 *
 * MAIR index 0 = Normal write-back, 1 = Normal non-cacheable, 2 = Device.
 */
#define LK_MMU_BLOCK   0x200000ULL
#define LK_MMU_1G      0x40000000ULL
#define LK_MMU_DEVICE  0x409ULL /* AttrIndx 2, AF=1 */
#define LK_MMU_NORMAL  0x701ULL /* AttrIndx 0, inner shareable, AF=1 */
#define LK_MMU_NC      0x705ULL /* AttrIndx 1, inner shareable, AF=1 */
#define LK_MMU_TABLE   0x3ULL
#define LK_MMU_MAIR    0x44FFULL
/* T0SZ=25 (39-bit VA), WB walks, inner shareable, 4KiB granule, 40-bit PA. */
#define LK_MMU_TCR     0x23519ULL
#define LK_MMU_TCR_EL1 (LK_MMU_TCR | (1ULL << 23)) /* EPD1: high VA faults */

static lk_u64 lk_mmu_l1[512] __attribute__((aligned(4096)));
static lk_u64 lk_mmu_l2[4][512] __attribute__((aligned(4096)));

static lk_u64 lk_mmu_sctlr(lk_u64 exception_level)
{
    lk_u64 control;
    if (exception_level == 2) __asm__ volatile("mrs %0, sctlr_el2" : "=r"(control));
    else __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
    return control;
}

int lk_cpu_mmu_enable(lk_u64 exception_level, lk_u64 framebuffer_base, lk_u64 framebuffer_size)
{
    if (exception_level != 1 && exception_level != 2) return -1;
    if (lk_mmu_sctlr(exception_level) & 1) return 0;
    if (framebuffer_size > ~(lk_u64)0 - framebuffer_base) return -1;

    for (lk_u32 group = 0; group < 4; ++group) {
        lk_u64 base = (lk_u64)group * LK_MMU_1G;
        lk_u64 attr = group == 1 || group == 2 ? LK_MMU_NORMAL : LK_MMU_DEVICE;
        for (lk_u32 i = 0; i < 512; ++i) {
            lk_u64 address = base + (lk_u64)i * LK_MMU_BLOCK;
            int framebuffer = framebuffer_size &&
                address + LK_MMU_BLOCK > framebuffer_base &&
                framebuffer_base + framebuffer_size > address;
            lk_mmu_l2[group][i] = address | (framebuffer ? LK_MMU_NC : attr);
        }
        lk_mmu_l1[group] = ((lk_u64)(lk_uptr)lk_mmu_l2[group] & ~(lk_u64)0xfff) | LK_MMU_TABLE;
    }
    lk_u64 ttbr = (lk_u64)(lk_uptr)lk_mmu_l1;

    __asm__ volatile("dsb sy" ::: "memory");
    if (exception_level == 2) {
        __asm__ volatile("msr mair_el2, %0" :: "r"(LK_MMU_MAIR));
        __asm__ volatile("msr tcr_el2, %0" :: "r"(LK_MMU_TCR));
        __asm__ volatile("msr ttbr0_el2, %0" :: "r"(ttbr));
    } else {
        __asm__ volatile("msr mair_el1, %0" :: "r"(LK_MMU_MAIR));
        __asm__ volatile("msr tcr_el1, %0" :: "r"(LK_MMU_TCR_EL1));
        __asm__ volatile("msr ttbr0_el1, %0" :: "r"(ttbr));
    }
    __asm__ volatile("dsb sy; isb" ::: "memory");
    if (exception_level == 2) __asm__ volatile("tlbi alle2" ::: "memory");
    else __asm__ volatile("tlbi vmalle1" ::: "memory");
    __asm__ volatile("dsb sy; isb" ::: "memory");
    lk_u64 control = lk_mmu_sctlr(exception_level) | 1;
    if (exception_level == 2)
        __asm__ volatile("msr sctlr_el2, %0; isb" :: "r"(control) : "memory");
    else
        __asm__ volatile("msr sctlr_el1, %0; isb" :: "r"(control) : "memory");
    /* Code was fetched under the previous attributes. */
    __asm__ volatile("ic iallu; dsb sy; isb" ::: "memory");
    return 0;
}

void lk_cpu_mmu_disable(lk_u64 exception_level)
{
    if (exception_level != 1 && exception_level != 2) return;
    lk_u64 control = lk_mmu_sctlr(exception_level);
    if (!(control & 5)) return;
    control &= ~(lk_u64)5;
    __asm__ volatile("dsb sy" ::: "memory");
    if (exception_level == 2)
        __asm__ volatile("msr sctlr_el2, %0; isb" :: "r"(control) : "memory");
    else
        __asm__ volatile("msr sctlr_el1, %0; isb" :: "r"(control) : "memory");
    if (exception_level == 2) __asm__ volatile("tlbi alle2" ::: "memory");
    else __asm__ volatile("tlbi vmalle1" ::: "memory");
    __asm__ volatile("dsb sy; isb; ic iallu; dsb sy; isb" ::: "memory");
}
