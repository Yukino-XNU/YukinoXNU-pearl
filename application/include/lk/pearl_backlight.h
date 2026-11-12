/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/power.h>
#ifdef __cplusplus
extern "C" {
#endif
#define PEARL_BL_MAX 4095U
struct pearl_backlight {
    struct lk_power_bus bus;
    unsigned level, code, revision, cfg1, cfg2, enable;
    int ready, failed;
};
/* Read inherited settings only. No power/voltage/enable initialization. */
int pearl_bl_init(struct pearl_backlight *, const struct lk_power_bus *);
/* Write/read back brightness registers04/05 only; uncertain I/O quarantines. */
int pearl_bl_set(struct pearl_backlight *, unsigned);
unsigned pearl_bl_code(unsigned);
unsigned pearl_bl_inverse(unsigned);
unsigned pearl_bl_fade(unsigned from, unsigned to, lk_u64 elapsed, lk_u64 duration);
int pearl_backlight_open(struct pearl_backlight *);
int pearl_backlight_start(void *provider);
void pearl_backlight_power(int on);
#ifdef __cplusplus
}
#endif
