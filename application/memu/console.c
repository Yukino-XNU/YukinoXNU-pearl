#include <lk/cpu.h>
#include <lk/memu.h>
#include <lk/log.h>
#include <lk/simplefb.h>
#include <lk/simplefb_draw.h>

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

static void draw_menu(struct lk_memu *menu)
{
    if (menu->render) menu->render(menu, menu->render_context);
    else lk_memu_render(menu);
}

static _Noreturn void boot_selected(struct lk_memu *menu)
{
    const struct lk_memu_entry *entry = &menu->entries[menu->selected];
    /* Hand the panel from the menu to the boot log. Clear the menu once and
     * reset the text cursor, so boot output starts at the top instead of over
     * the selection page. */
    if (menu->render && menu->render_context) {
        struct lk_fb_console *fb = menu->render_context;
        if (fb && fb->pixels) {
            lk_fb_fill_rect(fb, 0, 0, (int)fb->framebuffer.width,
                            (int)fb->framebuffer.height, 0x000000U);
            lk_simplefb_discard_pending(fb);
            fb->column = fb->row = 0;
        }
    }
    entry->boot(entry->context);
    /* A returning kernel/handoff is a failure, never an automatic retry. */
    lk_puts("YukinoXNU: kernel handoff unexpectedly returned\n");
    for (;;) __asm__ volatile("wfe");
}

_Noreturn void lk_memu_run(struct lk_memu *menu)
{
    int input = lk_device_memu_input_init();
    if (menu->prepare) menu->prepare(menu->prepare_context);
    lk_u32 hz = lk_cpu_counter_frequency();
    int auto_boot = menu->auto_boot_seconds > 0 &&
                    hz >= 1000 && hz <= 1000000000U;
    lk_u64 auto_boot_ticks = auto_boot ?
        (lk_u64)hz * (lk_u64)menu->auto_boot_seconds : 0;
    lk_u64 auto_boot_deadline = auto_boot ? lk_cpu_ticks() + auto_boot_ticks : 0;
    menu->auto_boot_remaining = auto_boot ? menu->auto_boot_seconds : 0;
    draw_menu(menu);
    if (input) {
        lk_puts("YukinoXNU: menu input unavailable on this device\n");
        for (;;) __asm__ volatile("wfe");
    }
    for (;;) {
        enum lk_memu_key key = lk_device_memu_poll();
        if (key != LK_MEMU_NONE && auto_boot) {
            /* The countdown is only for the untouched first frame.  Once the
             * user selects anything, keep the menu until an explicit confirm. */
            auto_boot = 0;
            auto_boot_deadline = 0;
            menu->auto_boot_remaining = 0;
        }
        enum lk_memu_action action = lk_memu_step(menu, key);
        if (action == LK_MEMU_REDRAW) {
            menu->notice = 0;
            draw_menu(menu);
        }
        if (action == LK_MEMU_BLOCKED) {
            const char *reason = menu->entries[menu->selected].unavailable;
            menu->notice = reason ? reason : "handoff missing";
            if (menu->render) {
                draw_menu(menu);
            } else {
                lk_puts("YukinoXNU: cannot boot: ");
                lk_puts(menu->notice); lk_puts("\n");
            }
        }
        if (action == LK_MEMU_ACTION) {
            const struct lk_memu_entry *entry = &menu->entries[menu->selected];
            entry->action(entry->context);
            menu->notice = 0;
            draw_menu(menu);
        }
        if (action == LK_MEMU_BOOT) {
            menu->committed = 1;
            boot_selected(menu);
        }
        /* Auto-boot only from the untouched top-level selector.  Update the
         * Chinese prompt once per second; Settings pages never auto-boot. */
        if (auto_boot && menu->page == 0 && auto_boot_deadline) {
            lk_u64 now = lk_cpu_ticks();
            int remaining = (int)((auto_boot_deadline - now + hz - 1) / hz);
            if (remaining != menu->auto_boot_remaining) {
                menu->auto_boot_remaining = remaining;
                if (remaining > 0 && menu->render) draw_menu(menu);
            }
            if (now >= auto_boot_deadline) {
                const struct lk_memu_entry *entry =
                    &menu->entries[menu->selected];
                if (!entry->action && !entry->unavailable && entry->boot) {
                    menu->committed = 1;
                    boot_selected(menu);
                }
                auto_boot_deadline = 0;
            }
        }
        /* Optional: publish a coalesced console scroll that is still pending.
         * It only submits when the console's batch window has expired. */
        if (menu->idle) menu->idle(menu->idle_context);
        /* DAIF is masked: WFE could sleep forever with polled keys/UART.
         * No output or allocation while idle. */
        __asm__ volatile("yield" ::: "memory");
    }
}
