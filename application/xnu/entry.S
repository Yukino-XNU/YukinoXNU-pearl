#include <lk/arm64_el2.h>
.text
.balign 16
.global lk_xnu_jump
.hidden lk_xnu_jump
.type lk_xnu_jump, %function
/* x0=physical entry, x1=physical boot_args, x2=reserved stack top.
 * Preconditions checked before the menu: M=C=0, little endian, other CPUs
 * OFF, complete immutable boot data. There are no stack accesses here.
 */
lk_xnu_jump:
    msr daifset, #0xf
    mov x16, x0
    mov x0, x1
    msr tpidr_el1, xzr
    msr tpidr_el0, xzr
    msr tpidrro_el0, xzr
    mrs x4, CurrentEL
    cmp x4, #8
    b.eq 2f
    cmp x4, #4
    b.ne 9f
    mrs x4, sctlr_el1
    bic x4, x4, #0x1000
    dsb sy
    msr sctlr_el1, x4
    isb
    ic iallu
    dsb sy
    isb
    msr cntp_ctl_el0, xzr
    msr cntv_ctl_el0, xzr
    msr spsel, #1
    mov sp, x2
    mov x1, xzr
    mov x2, xzr
    mov x3, xzr
    mov x30, xzr
    br x16
2:
    /* Non-VHE EL2 cold boot to EL1h. No stage-2 mappings or VM state survive.
     * Physical counter/timer remain accessible to EL1; x0 stays physical.
     */
    lk_el2_prepare x4, x5
    msr cntp_ctl_el0, xzr
    msr cntv_ctl_el0, xzr
    mrs x4, vbar_el2
    msr vbar_el1, x4
    mov x4, #0x0800
    movk x4, #0x30d0, lsl #16
    msr sctlr_el1, x4
    msr sp_el1, x2
    msr elr_el2, x16
    mov x4, #0x3c5
    msr spsr_el2, x4
    ic iallu
    dsb sy
    isb
    mov x1, xzr
    mov x2, xzr
    mov x3, xzr
    mov x30, xzr
    eret
9:
    wfe
    b 9b
.size lk_xnu_jump, . - lk_xnu_jump
.section .note.GNU-stack, "", %progbits
