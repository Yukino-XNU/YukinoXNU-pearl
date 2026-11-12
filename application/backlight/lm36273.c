/* SPDX-License-Identifier: GPL-2.0-only */
#include <lk/pearl_backlight.h>
#include <lk/pearl_backlight_levels.h>

unsigned pearl_bl_code(unsigned level)
{
    return pearl_bl_levels[level > PEARL_BL_MAX ? PEARL_BL_MAX : level];
}

unsigned pearl_bl_inverse(unsigned code)
{
    unsigned lo = 0, hi = PEARL_BL_MAX;
    if (code > 2047) code = 2047;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (pearl_bl_levels[mid] < code) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

unsigned pearl_bl_fade(unsigned from, unsigned to, lk_u64 elapsed, lk_u64 duration)
{
    if (from > PEARL_BL_MAX) from = PEARL_BL_MAX;
    if (to > PEARL_BL_MAX) to = PEARL_BL_MAX;
    if (!duration || elapsed >= duration) return to;
    /* Caller uses bounded milliseconds,not an unbounded counter product. */
    if (duration > 5000) duration = 5000;
    if (elapsed >= duration) return to;
    return from < to ? from + (unsigned)((to - from) * elapsed / duration) :
        from - (unsigned)((from - to) * elapsed / duration);
}

static int read_reg(const struct lk_power_bus *bus, unsigned reg, unsigned char *out)
{
    unsigned char r = (unsigned char)reg;
    return bus->transfer(bus->context, 0x11, &r, 1, out, 1);
}

int pearl_bl_init(struct pearl_backlight *out, const struct lk_power_bus *bus)
{
    if (!out || !bus || !bus->transfer) return -1;
    struct pearl_backlight state = { .bus = *bus };
    unsigned char rev, cfg1, cfg2, enable, low, high;
    if (read_reg(bus, 1, &rev) || read_reg(bus, 2, &cfg1) ||
        read_reg(bus, 3, &cfg2) || read_reg(bus, 8, &enable) ||
        read_reg(bus, 4, &low) || read_reg(bus, 5, &high)) return -1;
    /* Android's inherited I2C brightness mode; refuse another control mode.
     * Bias09..0e,enable08 and dimming02/03 remain exactly as inherited. */
    if (cfg1 != 0x30 || (enable & 0x17) != 0x17) return -1;
    state.revision = rev; state.cfg1 = cfg1; state.cfg2 = cfg2; state.enable = enable;
    state.code = ((unsigned)high << 3) | (low & 7);
    state.level = pearl_bl_inverse(state.code); state.ready = 1;
    *out = state;
    return 0;
}

int pearl_bl_set(struct pearl_backlight *state, unsigned level)
{
    if (!state || !state->ready || state->failed || level > PEARL_BL_MAX) return -1;
    unsigned code = pearl_bl_code(level);
    unsigned char low, high;
    if (read_reg(&state->bus, 4, &low) || read_reg(&state->bus, 5, &high)) goto failed;
    if ((((unsigned)high << 3) | (low & 7)) != code) {
        unsigned char data[2] = { 4, (unsigned char)((low & 0xf8) | (code & 7)) };
        if (state->bus.transfer(state->bus.context, 0x11, data, 2, 0, 0)) goto failed;
        data[0] = 5; data[1] = (unsigned char)(code >> 3);
        if (state->bus.transfer(state->bus.context, 0x11, data, 2, 0, 0)) goto failed;
    }
    if (read_reg(&state->bus, 4, &low) || read_reg(&state->bus, 5, &high) ||
        ((((unsigned)high << 3) | (low & 7)) != code)) goto failed;
    state->code = code; state->level = level;
    return 0;
failed:
    state->failed = 1;
    return -1;
}
