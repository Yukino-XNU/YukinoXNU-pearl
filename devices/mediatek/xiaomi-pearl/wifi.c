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
#include <lk/pearl_wifi_memory.h>
#if __STDC_HOSTED__
#define PAYLOAD_ATTRIBUTE __attribute__((weak))
#else
#define PAYLOAD_ATTRIBUTE __attribute__((visibility("hidden")))
#endif
extern unsigned char __wifi_payload_start[] PAYLOAD_ATTRIBUTE;
extern unsigned char __wifi_payload_end[] PAYLOAD_ATTRIBUTE;
extern unsigned char __image_start[] PAYLOAD_ATTRIBUTE;
extern unsigned char __image_end[] PAYLOAD_ATTRIBUTE;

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

    if (lk_adt_begin(w, "wlan") ||
        lk_adt_string(w, "compatible", "xiaomi,pearl-soc7-wifi") ||
        lk_adt_property(w, "registers", banks, sizeof(banks)) ||
        lk_adt_end(w)) return -1;
    /* Dedicated late-probe contract: these properties are not published on
     * /wlan, where generic IOKit drivers could consume them during early boot.
     * All addresses come from this boot's FDT and final exclusion map. */
    struct pearl_wifi_memory m;
    if (!env->tree || !env->memory_map || pearl_wifi_memory_read(env->tree, &m) ||
        pearl_wifi_memory_owned(env->memory_map, &m)) return 0;
    const struct lk_memory_map *map = env->memory_map;
    const lk_u64 ranges[] = {1,m.emi.base,m.emi.size,m.scp.base,m.scp.size,
        m.reservation.base,m.reservation.size,m.dma.base,m.dma.size};
    lk_u64 begin=(lk_uptr)__wifi_payload_start,end=(lk_uptr)__wifi_payload_end;
    lk_u64 owner[]={(lk_uptr)__image_start,(lk_uptr)__image_end-(lk_uptr)__image_start};
    if (end<=begin || !lk_memory_range_contains(&(struct lk_memory_range){owner[0],owner[1]},
            &(struct lk_memory_range){begin,end-begin})) return 0;
    return lk_adt_begin(w,"yukino-wifi-memory") ||
        lk_adt_string(w,"compatible","xiaomi,pearl-wifi-emi-v1") ||
        lk_adt_property(w,"ranges",ranges,sizeof(ranges)) ||
        lk_adt_property(w,"ram-banks",map->banks,map->bank_count*sizeof(map->banks[0])) ||
        lk_adt_property(w,"reserved-ranges",map->reserved,map->reserved_count*sizeof(map->reserved[0])) ||
        lk_adt_property(w,"usable-ranges",map->usable,map->usable_count*sizeof(map->usable[0])) ||
        lk_adt_property(w,"owner-image",owner,sizeof(owner)) ||
        lk_adt_u64_pair(w,"firmware",begin,end-begin) || lk_adt_end(w);
}
