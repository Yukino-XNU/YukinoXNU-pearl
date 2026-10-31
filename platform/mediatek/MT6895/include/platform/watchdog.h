#pragma once

#include <lk/fdt.h>
#include <lk/memory_map.h>

/* pearl's live FDT places the watchdog under /soc:
 *   watchdog@1c007000: compatible "mediatek,mt6895-wdt",
 *                      "mediatek,mt6589-wdt", reg 0x1c007000 + 0x100.
 * The TOPRGU register layout is shared with the existing MediaTek port; only
 * the verified pearl base and compatible string are used here.
 */
int mt6895_watchdog_resource(const struct lk_fdt *tree, struct lk_memory_range *range);
/* Diagnostic/bring-up only: clear AP watchdog EN, preserving other mode bits.
 * Caller supplies a verified aligned mapping. Returns -1 if readback still
 * reports an enabled watchdog.
 */
int mt6895_watchdog_stop(volatile void *mapping, lk_u64 size,
                         lk_u32 *before, lk_u32 *after);
