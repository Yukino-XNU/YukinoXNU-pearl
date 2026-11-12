/* SPDX-License-Identifier: MIT */
/* Pearl FDT i2c6@11281000/gate_ic@11 and MT6895 SCL6/SDA6 GPIO31/32 fn1.
 * Linux binding mediatek,MI_I2C_LCD_BIAS and 4095-level LM36273 driver verified
 * on this device. Inherit the bootloader's bus timing and panel power. */
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>
#include <lk/xnu_power.h>
#include <lk/pearl_backlight.h>

int pearl_backlight_open(struct pearl_backlight *out)
{
    DTEntry node;
    const void *value;
    unsigned bytes;
    if (!out || SecureDTLookupEntry(NULL, "/yukino-power", &node) != kSuccess ||
        SecureDTGetProperty(node, "compatible", &value, &bytes) != kSuccess ||
        bytes != sizeof("xiaomi,pearl-power") ||
        memcmp(value, "xiaomi,pearl-power", bytes)) return -1;
    struct lk_power_bus bus;
    if (yukino_i2c_open(2, 0x11281000, 0, 0, 31, 32, 1, &bus)) {
        printf("YukinoXNU: BL i2c6 inherited bus unavailable\n");
        return -1;
    }
    if (pearl_bl_init(out, &bus)) {
        printf("YukinoXNU: BL LM36273 inherited configuration/read failed\n");
        return -1;
    }
    printf("YukinoXNU: BL LM36273 rev=%x cfg=%x/%x enable=%x code=%u level=%u; inherited read-only probe PASS\n",
        out->revision, out->cfg1, out->cfg2, out->enable, out->code, out->level);
    return 0;
}
