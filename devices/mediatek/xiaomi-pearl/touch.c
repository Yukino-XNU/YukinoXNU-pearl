/* Pearl touch wiring from the captured live FDT.
 *
 * SPI2 (0x11012000) carries the Novatek NT36672E on the SPI2_A pin group.
 * The panel is 1080x2460; firmware reporting may use the panel's 10x
 * super-resolution coordinate space, so the kernel adapter prefers the
 * controller's FWINFO bounds and only uses this value as a fallback.
 */
#include <lk/xnu.h>
#include <lk/adt.h>
#include <lk/fdt.h>

int lk_device_xnu_touch(struct lk_adt_writer *w,
                        const struct lk_xnu_environment *env);

int lk_device_xnu_touch(struct lk_adt_writer *w,
                        const struct lk_xnu_environment *env)
{
    if (!w || !env || !env->tree)
        return 0;

    if (lk_adt_begin(w, "yukino-buttons") ||
        lk_adt_string(w, "compatible", "xiaomi,pearl-keys") ||
        lk_adt_u64_pair(w, "keypad-reg", 0x1c00e000, 0x1000) ||
        lk_adt_u64_pair(w, "pmif-reg", 0x1c804000, 0x1000) ||
        lk_adt_end(w))
        return -1;

    struct lk_memory_range reg;
    struct lk_fdt_resource_request request = {
        .compatible = "mediatek,mt6983-spi",
        .first_address = 0x11012000,
        .ranges = &reg,
        .capacity = 1,
    };
    if (lk_fdt_identity_bus_resources(env->tree, "soc", &request) ||
        request.count != 1 || reg.base != 0x11012000 || reg.size != 0x100)
        return 0;

    const lk_u32 pins[] = {109, 110, 111, 112, 135};
    const lk_u32 bounds[] = {1080, 2460};
    return lk_adt_begin(w, "yukino-touch") ||
        lk_adt_string(w, "compatible", "mediatek,mt6895-novatek-spi") ||
        lk_adt_u64_pair(w, "reg", reg.base, reg.size) ||
        lk_adt_u64_pair(w, "gpio-reg", 0x10005000, 0x1000) ||
        lk_adt_u64_pair(w, "clock-reg", 0x11036000, 0x1000) ||
        lk_adt_u64_pair(w, "mux-reg", 0x10000000, 0x1000) ||
        lk_adt_property(w, "pins", pins, sizeof(pins)) ||
        lk_adt_property(w, "raw-bounds", bounds, sizeof(bounds)) ||
        lk_adt_end(w);
}
