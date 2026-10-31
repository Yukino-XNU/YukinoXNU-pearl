.section .text.boot, "ax"
.balign 8
.global _start
_start:
    b lk_entry
    .long 0
    .quad 0x80000
    .quad __image_end - _start
    .quad 8
    .quad 0, 0, 0
    .long 0x644d5241
    .long 0

lk_entry:
#ifdef LK_DIAGNOSTIC_PROBE
    /* Probe A: paint the first scan-out pixel blue before any handoff check,
     * so "executed but rejected" is distinguishable from "never reached".
     * x9/x10 are scratch here and re-assigned below; x0-x3 stay untouched.
     */
    movz x9, #0x3000
    movk x9, #0xff5c, lsl #16
    movz w10, #0x00ff
    str w10, [x9]
    dsb sy
#endif
    /* Preserve x0-x3 exactly as the existing bootloader supplied them. */
    mrs x4, CurrentEL
    lsr x4, x4, #2
    cmp x4, #1
    b.eq 1f
    cmp x4, #2
    b.ne lk_rejected
    mrs x5, sctlr_el2
    b 2f
1:
    mrs x5, sctlr_el1
2:
    /* The handoff must arrive with MMU and D-cache off. pearl's LK does:
     * the running image reports "cache I=on D=off MMU=off", so this stays a
     * hard requirement rather than a tolerated condition.
     */
    tbnz x5, #0, lk_rejected
    tbnz x5, #2, lk_rejected
    msr daifset, #0xf
#ifdef LK_DIAGNOSTIC_PROBE
    /* Entry probe: publish proof this Image executed before any C code.
     * 0x48120000 is the ramoops console zone (sig/start/size + payload);
     * 0xff5c3000 is the LK scan-out layer the mainline pearl DTS pins.
     * Deliberately no FDT parsing, no memory plan, no console attach.
     */
    movz x9, #0x0000
    movk x9, #0x4812, lsl #16
    str wzr, [x9, #4]
    str wzr, [x9, #8]
    movz w10, #0x5250
    movk w10, #0x424f, lsl #16
    str w10, [x9, #12]
    movz w10, #0x0a45
    str w10, [x9, #16]
    movz w10, #6
    str w10, [x9, #8]
    movz w10, #0x4244
    movk w10, #0x4347, lsl #16
    str w10, [x9]
    movz x11, #0x3000
    movk x11, #0xff5c, lsl #16
    movz w12, #0x0000
    movk w12, #0x00ff, lsl #16
    str w12, [x11]
    str w12, [x11, #4]
    str w12, [x11, #8]
    str w12, [x11, #12]
    dsb sy
#endif
    msr spsel, #1
    adr x9, __stack_top
    mov sp, x9

    adr x9, __bss_start
    adr x10, __bss_end
3:
    cmp x9, x10
    b.hs 4f
    str xzr, [x9], #8
    b 3b
4:
    adr x9, lk_vectors
    cmp x4, #2
    b.eq 5f
    msr vbar_el1, x9
    b 6f
5:
    msr vbar_el2, x9
6:
    isb
    bl lk_main

.global lk_rejected
lk_rejected:
    /* No RAM writes or attempted MMU teardown for an unsupported entry. */
    wfe
    b lk_rejected

.balign 2048
.global lk_vectors
.hidden lk_vectors
lk_vectors:
.rept 16
    b lk_exception_entry
    .balign 128
.endr

lk_exception_entry:
    msr daifset, #0xf
    /* Preserve only registers used by this fixup dispatcher. The probe
     * fault sites have exact PC/EC matches; unrelated faults still halt.
     */
    stp x0, x1, [sp, #-64]!
    stp x2, x3, [sp, #16]
    stp x9, x10, [sp, #32]
    stp x11, x12, [sp, #48]
    mrs x9, CurrentEL
    cmp x9, #8
    b.eq 7f
    mrs x0, esr_el1
    mrs x1, elr_el1
    mrs x2, far_el1
    b 8f
7:
    mrs x0, esr_el2
    mrs x1, elr_el2
    mrs x2, far_el2
8:
    lsr x11, x0, #26
    adr x10, lk_probe_read32_fault
    cmp x1, x10
    b.ne 9f
    cmp x11, #0x25 /* Data abort at the current EL, including alignment. */
    b.ne 11f
    adr x10, lk_probe_read32_failed
    b 10f
9:
    adr x10, lk_probe_read16_fault
    cmp x1, x10
    b.ne 15f
    cmp x11, #0x25
    b.ne 11f
    adr x10, lk_probe_read16_failed
    b 10f
15:
    adr x10, lk_probe_write32_fault
    cmp x1, x10
    b.ne 16f
    cmp x11, #0x25
    b.ne 11f
    adr x10, lk_probe_write32_failed
    b 10f
16:
    adr x10, lk_probe_dsu110_fault
    cmp x1, x10
    b.ne 11f
    cbz x11, 12f /* Undefined implementation-defined MRS. */
    cmp x11, #0x18
    b.ne 11f
12:
    adr x10, lk_probe_dsu110_failed
10:
    cmp x9, #8
    b.eq 13f
    msr elr_el1, x10
    b 14f
13:
    msr elr_el2, x10
14:
    ldp x11, x12, [sp, #48]
    ldp x9, x10, [sp, #32]
    ldp x2, x3, [sp, #16]
    ldp x0, x1, [sp], #64
    eret
11:
    add sp, sp, #64
    b lk_exception

.section .note.GNU-stack, "", %progbits
