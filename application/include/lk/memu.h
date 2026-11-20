#pragma once
#include <lk/types.h>

/* Entries are prepared before opening the menu. Selecting an entry never
 * invokes discovery, allocation, decompression or loading. */
#define LK_MEMU_MAX_ENTRIES 8U
enum lk_memu_key { LK_MEMU_NONE, LK_MEMU_UP, LK_MEMU_DOWN, LK_MEMU_CONFIRM };
enum lk_memu_action { LK_MEMU_IDLE, LK_MEMU_REDRAW, LK_MEMU_BLOCKED, LK_MEMU_ACTION, LK_MEMU_BOOT };
#define LK_KEY_UP 1U
#define LK_KEY_DOWN 2U
#define LK_KEY_POWER 4U
struct lk_key_edges {
    lk_u64 changed, debounce;
    lk_u32 candidate, stable;
    int initialized, armed;
};
void lk_key_edges_init(struct lk_key_edges *, lk_u64 debounce_ticks);
enum lk_memu_key lk_key_edges_update(struct lk_key_edges *, lk_u32 pressed, lk_u64 now);
struct lk_memu_entry {
    const char *name;
    const char *unavailable; /* NULL only when final handoff is ready. */
    int kernel_present; /* 1 when the boot payload exists; 0 when absent. */
    void (*boot)(void *context); /* Ready entries must not return. */
    void *context;
    void (*action)(void *context); /* Page/toggle action; may return. */
};
struct lk_memu {
    const struct lk_memu_entry *entries;
    lk_u32 count, selected;
    int committed;
    int page; /* Renderer-owned page: 0=main selector, 1=advanced. */
    /* Auto-boot the selected ready entry after this many seconds without a
     * key press. 0 disables it. Any key cancels it permanently. */
    int auto_boot_seconds;
    int auto_boot_remaining; /* Renderer-visible seconds, 0 when cancelled. */
    /* Optional idle poll while waiting for input. It may publish a deferred
     * console scroll or repaint an idle UI region, but must not print,
     * allocate or block. */
    void (*idle)(void *context);
    void *idle_context;
    /* Called once after key input is initialized and before the first frame.
     * Graphical menus use it to attach their text sink without replaying the
     * boot transcript, so the first visible frame is the menu itself. */
    void (*prepare)(void *context);
    void *prepare_context;
    /* Optional graphical renderer. When set, it owns the framebuffer and the
     * text renderer is only used as the fallback. */
    void (*render)(const struct lk_memu *, void *);
    void *render_context;
    const char *notice;
};
int lk_memu_open(struct lk_memu *menu, const struct lk_memu_entry *entries, lk_u32 count);
enum lk_memu_action lk_memu_step(struct lk_memu *menu, enum lk_memu_key key);
void lk_memu_render(const struct lk_memu *menu);
void lk_memu_render_miuix(const struct lk_memu *menu, void *context);
/* Earliest branded frame, used as soon as the framebuffer is safe to draw.
 * Does not require or mutate the menu cache. */
void lk_memu_splash_miuix(void *context);
/* Apple-logo + empty progress track for the XNU handoff.  The XNU quiet
 * framebuffer console keeps this frame and fills the bar. */
void lk_memu_ios_splash(void *context);
/* Hides the key hint bar after the idle timeout; safe as menu->idle. */
void lk_memu_idle_miuix(void *context);
/* Nonblocking, edge-triggered device input. -2 means no verified backend.
 * A held key must not repeat confirmation. No kernel preparation here. */
int lk_device_memu_input_init(void);
enum lk_memu_key lk_device_memu_poll(void);
int lk_device_pmic_shutdown(void) __attribute__((visibility("hidden")));
/* Persist only the tiny advanced-menu state in the MT6685 RTC spare field.
 * The RTC battery keeps it across a full power cycle; 0 on success. */
struct lk_boot_options;
int lk_device_settings_load(struct lk_boot_options *options);
int lk_device_settings_save(const struct lk_boot_options *options);
_Noreturn void lk_memu_run(struct lk_memu *menu);
