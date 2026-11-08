/*
 * Pearl Wi-Fi board description (minimal-node validation build).
 *
 * Lesson: a /wlan node with registers/interrupts stops XNU early in IOKit,
 * while removing the node restores boot. Publish only compatible first to
 * prove the node itself is safe; the address table stays in the XNU board
 * code until the property that wedges the bus is identified.
 */
#include <lk/adt.h>
#include <lk/xnu.h>

int lk_device_xnu_wifi(struct lk_adt_writer *, const struct lk_xnu_environment *);

int lk_device_xnu_wifi(struct lk_adt_writer *w,
                       const struct lk_xnu_environment *env)
{
    if (!w || !env)
        return 0;

    /* Keep compatible + registers only. interrupts/emi/dma stay unpublished:
     * the full property set hung XNU early, so prove registers first. */
    const lk_u64 banks[] = {
        0x18000000ULL, 0x00700000ULL,
        0x10001000ULL, 0x00001000ULL,
        0x10005000ULL, 0x00001000ULL,
        0x1c001000ULL, 0x00001000ULL,
        0x1c007000ULL, 0x00001000ULL,
    };

    return lk_adt_begin(w, "wlan") ||
        lk_adt_string(w, "compatible", "xiaomi,pearl-soc7-wifi") ||
        lk_adt_property(w, "registers", banks, sizeof(banks)) ||
        lk_adt_end(w);
}
