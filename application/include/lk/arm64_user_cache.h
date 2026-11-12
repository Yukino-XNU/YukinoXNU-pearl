/* SPDX-License-Identifier: MIT */
#pragma once
#if defined(__ASSEMBLER__) || defined(ASSEMBLER)
/* Cortex EL0 cache-maintenance libraries read CTR_EL0 to choose line sizes.
 * XNU's default already permits user cache instructions (UCI), but leaves
 * CTR reads trapped (UCT). Preserve every other SCTLR policy bit. */
.macro lk_el1_user_cache value
    orr \value, \value, #0x8000 /* SCTLR_EL1.UCT */
.endm
#endif
