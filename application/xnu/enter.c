#include <lk/xnu.h>
#include <lk/boot.h>
#include <lk/log.h>
#include <lk/xnu_trace.h>
#include <lk/endian.h>
#include <lk/probe.h>
#ifndef LK_XNU_TRACE_DRAW
#define LK_XNU_TRACE_DRAW 1
#endif

/* 1 = re-arm the AP watchdog at handoff so a silent kernel death causes a
 * warm reset (radar replay). 0 = leave it stopped so panic text stays on
 * screen for the -v console-takeover runs. */
/* The kernel does not service the AP watchdog yet, so arming it here only
 * guarantees a reset mid-boot. Leave it disarmed until the kernel feeds it. */
#define LK_XNU_WATCHDOG_AUTORESET 0

_Noreturn void lk_xnu_enter(void *context)
{
    const struct lk_xnu_boot *boot = context;
    if (!boot || !boot->ready || boot->status || boot->unavailable || !lk_smp_quiesced()) {
        lk_puts("YukinoXNU: XNU handoff refused\n");
        for (;;) __asm__ volatile("wfe");
    }
    lk_boot_status.stage = LK_STAGE_XNU;
    /* Always report the handoff parameters: once we jump there is no console,
     * so this line is the only evidence of what XNU received. */
    lk_puts("YukinoXNU: XNU entry="); lk_puthex(boot->entry);
    lk_puts(" args="); lk_puthex(boot->args);
    lk_puts(" stack="); lk_puthex(boot->stack_top);
    lk_puts(" RAM_window_MiB="); lk_putdec(boot->memory_size >> 20); lk_puts("\n");
    /* Self-check: prove what the kernel will actually find in the capsule and
     * whether LK is willing to draw. Without this, "no stage lines at all" is
     * ambiguous between a stale MAGIC and a kernel that never started. */
    {
        volatile const lk_u64 *capsule =
            (volatile const lk_u64 *)(lk_uptr)(boot->args + LK_XNU_TRACE_OFFSET);
        lk_puts("YukinoXNU: capsule off="); lk_puthex(LK_XNU_TRACE_OFFSET);
        lk_puts(" magic="); lk_puthex(capsule[0]);
        lk_puts(" cb="); lk_puthex(capsule[1]);
        lk_puts(" draw="); lk_putdec(LK_XNU_TRACE_DRAW);
        lk_puts("\n");
    }
    /* Entry sanity: show the first instructions the CPU will fetch. Expected
     * 0x14000719 ("b start_first_cpu") if the image layout is intact. */
    {
        volatile const lk_u32 *code = (volatile const lk_u32 *)(lk_uptr)boot->entry;
        lk_u32 first = 0, second = 0;
        if (!lk_probe_read32(code, &first) && !lk_probe_read32(code + 1, &second)) {
            lk_puts("YukinoXNU: entry words="); lk_puthex(first);
            lk_puts(" "); lk_puthex(second); lk_puts("\n");
        } else {
            lk_puts("YukinoXNU: entry unreadable\n");
        }
    }
    lk_puts("YukinoXNU: entering XNU\n");
#if defined(LK_XNU_BOOTSTRAP) && LK_XNU_WATCHDOG_AUTORESET
    /* Off for console-takeover runs: a warm reset would wipe the panic text
     * that this experiment relies on. Enable again for radar replays. */
    extern void lk_platform_watchdog_arm(void);
    lk_platform_watchdog_arm();
#endif
    lk_xnu_jump(boot->entry, boot->args, boot->stack_top);
}
