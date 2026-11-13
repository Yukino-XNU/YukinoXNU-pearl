#include <platform/watchdog.h>

int mt6895_watchdog_resource(const struct lk_fdt *tree, struct lk_memory_range *range)
{
    if (!tree || !range) return -1;
    struct lk_memory_range candidate;
    struct lk_fdt_resource_request request = {
        .compatible = "mediatek,mt6895-wdt",
        .first_address = 0x1c007000,
        .ranges = &candidate,
        .capacity = 1,
    };
    int status = lk_fdt_identity_bus_resources(tree, "soc", &request);
    if (status == -2) {
        lk_u32 count = 0;
        status = lk_fdt_root_resources(tree, "mediatek,mt6895-wdt", 0x1c007000,
                                       &candidate, 1, &count);
        if (!status && count != 1) status = -1;
    } else if (!status && request.count != 1) {
        status = -1;
    }
    if (status || candidate.size != 0x100) return -1;
    *range = candidate;
    return 0;
}

int mt6895_watchdog_stop(volatile void *mapping, lk_u64 size,
                         lk_u32 *before, lk_u32 *after)
{
    if (!mapping || ((lk_uptr)mapping & 3) || size < 4 || !before || !after) return -1;
    volatile lk_u32 *mode = mapping;
    *before = *mode;
    if (*before == ~(lk_u32)0) return -1;
    /* Shared MediaTek TOPRGU stop sequence: MODE_KEY=0x22000000, clear EN. */
    if (*before & 1U) {
        *mode = (*before & ~1U) | 0x22000000U;
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#endif
    }
    *after = *mode;
    return (*after & 1U) ? -1 : 0;
}
