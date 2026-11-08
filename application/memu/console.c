#include <lk/memu.h>
#include <lk/log.h>

void lk_memu_render(const struct lk_memu *menu)
{
    if (!menu || !menu->entries || !menu->count || menu->count > LK_MEMU_MAX_ENTRIES ||
        menu->selected >= menu->count) return;
    lk_puts("\nYukinoXNU boot menu\n");
    for (lk_u32 i = 0; i < menu->count; ++i) {
        lk_puts(i == menu->selected ? " > " : "   ");
        lk_puts(menu->entries[i].name);
        lk_puts(menu->entries[i].unavailable ? " [unavailable]\n" : " [ready]\n");
    }
    const char *reason = menu->entries[menu->selected].unavailable;
    if (reason) { lk_puts("   "); lk_puts(reason); lk_puts("\n"); }
    lk_puts("Volume +/-: select | Power: boot\n");
}

_Noreturn void lk_memu_run(struct lk_memu *menu)
{
    int input = lk_device_memu_input_init();
    lk_memu_render(menu);
    if (input) {
        lk_puts("YukinoXNU: menu input unavailable on this device\n");
        for (;;) __asm__ volatile("wfe");
    }
    for (;;) {
        enum lk_memu_key key = lk_device_memu_poll();
        enum lk_memu_action action = lk_memu_step(menu, key);
        if (action == LK_MEMU_REDRAW) lk_memu_render(menu);
        if (action == LK_MEMU_BLOCKED) {
            lk_puts("YukinoXNU: cannot boot: ");
            const char *reason = menu->entries[menu->selected].unavailable;
            lk_puts(reason ? reason : "handoff missing"); lk_puts("\n");
        }
        if (action == LK_MEMU_BOOT) {
            const struct lk_memu_entry *entry = &menu->entries[menu->selected];
            entry->boot(entry->context);
            /* A returning kernel/handoff is a failure, never an automatic retry. */
            lk_puts("YukinoXNU: kernel handoff unexpectedly returned\n");
            for (;;) __asm__ volatile("wfe");
        }
        /* Optional: publish a coalesced console scroll that is still pending.
         * It only submits when the console's batch window has expired. */
        if (menu->idle) menu->idle(menu->idle_context);
        /* DAIF is masked: WFE could sleep forever with polled keys/UART.
         * No output or allocation while idle. */
        __asm__ volatile("yield" ::: "memory");
    }
}
