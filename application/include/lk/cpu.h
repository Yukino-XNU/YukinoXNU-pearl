#pragma once

#include <lk/types.h>

int lk_cpu_dsu110_decode(lk_u64 config, lk_u32 *cores, lk_u32 *pes);
const char *lk_cpu_arm_part(lk_u32 part);
/* Report the executing ARM64 CPU only; does not start other cores. */
void lk_cpu_log_info(const char *role);
/* Local I-cache only. MMU, D-cache and firmware frequency controls untouched. */
lk_u64 lk_cpu_enable_icache(lk_u64 exception_level);
/* Identity-map the low 4GiB and enable stage-1 translation with the D-cache
 * left off. RAM is Normal write-back; [framebuffer_base, +size) is Normal
 * non-cacheable so the framebuffer stores can combine; other MMIO is Device.
 * Returns 0 when translation is active, -1 when the level/metadata is unsupported.
 */
int lk_cpu_mmu_enable(lk_u64 exception_level, lk_u64 framebuffer_base, lk_u64 framebuffer_size);
/* Restore the boot protocol state SCTLR.M=C=0 before the XNU handoff. No cache
 * maintenance is needed because the D-cache was never enabled. */
void lk_cpu_mmu_disable(lk_u64 exception_level);
/* arm64 boot protocol requires EL1 access to the physical counter. */
lk_u64 lk_cpu_ticks(void) __attribute__((visibility("hidden")));
lk_u32 lk_cpu_counter_frequency(void);
lk_u64 lk_cpu_ticks_to_us(lk_u64 ticks, lk_u32 frequency);
