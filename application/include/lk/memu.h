#pragma once
#include <lk/types.h>

/* Entries are prepared before opening the menu. Selecting an entry never
 * invokes discovery, allocation, decompression or loading. */
#define LK_MEMU_MAX_ENTRIES 8U
enum lk_memu_key { LK_MEMU_NONE, LK_MEMU_UP, LK_MEMU_DOWN, LK_MEMU_CONFIRM };
enum lk_memu_action { LK_MEMU_IDLE, LK_MEMU_REDRAW, LK_MEMU_BLOCKED, LK_MEMU_BOOT };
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
    void (*boot)(void *context); /* Ready entries must not return. */
    void *context;
};
struct lk_memu {
    const struct lk_memu_entry *entries;
    lk_u32 count, selected;
    int committed;
    /* Optional idle poll while waiting for input. It may publish a deferred
     * console scroll but must not print, allocate or block. */
    void (*idle)(void *context);
    void *idle_context;
};
int lk_memu_open(struct lk_memu *menu, const struct lk_memu_entry *entries, lk_u32 count);
enum lk_memu_action lk_memu_step(struct lk_memu *menu, enum lk_memu_key key);
void lk_memu_render(const struct lk_memu *menu);
/* Nonblocking, edge-triggered device input. -2 means no verified backend.
 * A held key must not repeat confirmation. No kernel preparation here. */
int lk_device_memu_input_init(void);
enum lk_memu_key lk_device_memu_poll(void);
_Noreturn void lk_memu_run(struct lk_memu *menu);
