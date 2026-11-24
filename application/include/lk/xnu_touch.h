#pragma once
#include <lk/goodix.h>
int yukino_touch_open(void (*delay_ms)(unsigned));
int yukino_touch_poll(struct lk_touch_frame *);
void yukino_touch_bounds(lk_u32 *,lk_u32 *);
void yukino_touch_display_on(void);
void yukino_touch_display_power(int on);
/* Independent atomic counters: diagnostics, not input events or a snapshot
 * transaction. Only the opt-in native framebuffer overlay reads these. */
struct lk_touch_diagnostics {
    int ready,status;
    lk_u32 irq,polls,packets,frames,rejected,flags,point,x,y,request;
    lk_u32 page;
    lk_u32 raw[8];
    lk_u32 states[5];
    lk_u32 valid;
    lk_u32 vx, vy;
};
void yukino_touch_diagnostics(struct lk_touch_diagnostics *);
void yukino_hid_touch_diagnostics(lk_u32 *clients,lk_u32 *events);
/* Optional two-line framebuffer HUD (implemented by PearlFramebuffer). */
void yukino_ui_touch(const char *,const char *);
