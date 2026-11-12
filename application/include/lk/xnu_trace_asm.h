/* Included only by our experimental XNU start.s. x20 is physical boot_args.
 * These cold-boot hooks may clobber x16/x17 and flags; all other registers,
 * the current SP and LR survive a call into the retained LK screen capsule. */
#include <lk/xnu_trace.h>

/* Establish fatal diagnostics before the first C prologue. C code may reuse
 * the registers that the old cold/warm selector relied on. x16/x17 scratch. */
.macro yukino_trace_fault_prepare
    adrp x16, EXT(yukino_trace_fault_capsule)@page
    add x16, x16, EXT(yukino_trace_fault_capsule)@pageoff
    stp xzr, xzr, [x16]
    mrs x17, mpidr_el1
    MOV64 x16, 0xff00ffffff
    and x17, x17, x16
    adrp x16, EXT(yukino_trace_fault_capsule)@page
    add x16, x16, EXT(yukino_trace_fault_capsule)@pageoff
    str x17, [x16, #16]
    add x16, x20, #LK_XNU_TRACE_OFFSET
    ldr x17, [x16]
    MOV64 x16, LK_XNU_TRACE_MAGIC
    cmp x16, x17
    b.ne 99f
    add x16, x20, #LK_XNU_TRACE_OFFSET
    ldr x17, [x16, #8]
    adrp x16, EXT(yukino_trace_fault_capsule)@page
    add x16, x16, EXT(yukino_trace_fault_capsule)@pageoff
    str x17, [x16]
    add x16, x20, #LK_XNU_TRACE_OFFSET
    ldr x17, [x16, #16]
    adrp x16, EXT(yukino_trace_fault_capsule)@page
    add x16, x16, EXT(yukino_trace_fault_capsule)@pageoff
    str x17, [x16, #8]
99:
.endmacro

.macro yukino_trace_mark stage, mapped=0
    MOV64 x16, LK_XNU_TRACE_OFFSET
    add x16, x20, x16
    ldr x17, [x16]
    MOV64 x16, LK_XNU_TRACE_MAGIC
    cmp x16, x17
    b.ne 99f
    MOV64 x16, LK_XNU_TRACE_OFFSET
    add x16, x20, x16
    .if \mapped
        ldr x17, [x16, #24]
        cmp x17, #1
        b.ne 99f
    .endif
    ldr x16, [x16, #16]
    cbz x16, 99f
    mov x17, sp
    mov sp, x16
    sub sp, sp, #256
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x18, x19, [sp, #128]
    stp x20, x21, [sp, #144]
    stp x22, x23, [sp, #160]
    stp x24, x25, [sp, #176]
    stp x26, x27, [sp, #192]
    stp x28, x29, [sp, #208]
    stp x30, x17, [sp, #224]
    mov x0, #\stage
    .if \stage == 255
        mrs x1, esr_el1
        mrs x2, elr_el1
        mrs x3, far_el1
    .else
        mov x1, xzr
        mov x2, xzr
        mov x3, xzr
    .endif
    MOV64 x16, LK_XNU_TRACE_OFFSET
    add x16, x20, x16
    ldr x16, [x16, #8]
    cbz x16, 98f
    blr x16
98:
    ldp x0, x1, [sp, #0]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x18, x19, [sp, #128]
    ldp x20, x21, [sp, #144]
    ldp x22, x23, [sp, #160]
    ldp x24, x25, [sp, #176]
    ldp x26, x27, [sp, #192]
    ldp x28, x29, [sp, #208]
    ldp x30, x17, [sp, #224]
    mov sp, x17
99:
.endmacro

/* Add only empty slots in the EXISTING V=P L2 table. Creating another table
 * for the same L1 index would silently replace the kernel's RAM mapping.
 * No page allocation, no guessed table offset and no overwrite of valid TTEs.
 * Expanded once, in the cold entry; named labels avoid nested macro collisions. */
.macro yukino_trace_map
    MOV64 x4, LK_XNU_TRACE_OFFSET
    add x4, x20, x4
    ldr x5, [x4]
    MOV64 x6, LK_XNU_TRACE_MAGIC
    cmp x5, x6
    b.ne Lyukino_map_done
    ldr x5, [x4, #32]
    cbz x5, Lyukino_map_fail
    cmp x5, #LK_XNU_TRACE_MAX
    b.hi Lyukino_map_fail
    add x6, x4, #LK_XNU_TRACE_HEADER
1:
    ldp x7, x8, [x6], #16
    tst x7, #(LK_XNU_TRACE_BLOCK-1)
    b.ne Lyukino_map_fail
    cmp x8, #2
    b.hi Lyukino_map_fail
    lsr x9, x7, #ARM_TT_L1_SHIFT
    and x9, x9, #(TTE_PGENTRIES-1)
    ldr x10, [x25, x9, lsl #TTE_SHIFT]
    and x11, x10, #3
    cmp x11, #3
    b.ne Lyukino_map_fail
    and x10, x10, #ARM_TTE_TABLE_MASK
    lsr x9, x7, #ARM_TT_L2_SHIFT
    and x9, x9, #(TTE_PGENTRIES-1)
    add x10, x10, x9, lsl #TTE_SHIFT
    ldr x11, [x10]
    /* Always install our own normal-memory block here. Skipping a valid TTE
     * means inheriting whatever attributes the bootstrap mapping chose; if
     * that region is not normal cacheable memory, fetching the trace callback
     * after the MMU comes up faults and the boot dies silently. */
    nop
    MOV64 x12, (ARM_TTE_TYPE_BLOCK | ARM_TTE_VALID | ARM_TTE_BLOCK_SH(SH_OUTER_MEMORY) | ARM_TTE_BLOCK_AF | ARM_TTE_BLOCK_NX | ARM_TTE_BLOCK_ATTRINDX(CACHE_ATTRINDX_WRITECOMB))
    cbz x8, 2f
    orr x12, x12, #ARM_TTE_BLOCK_PNX
    cmp x8, #2
    b.ne 2f
    MOV64 x12, (ARM_TTE_TYPE_BLOCK | ARM_TTE_VALID | ARM_TTE_BLOCK_SH(SH_OUTER_MEMORY) | ARM_TTE_BLOCK_AF | ARM_TTE_BLOCK_NX | ARM_TTE_BLOCK_PNX | ARM_TTE_BLOCK_ATTRINDX(CACHE_ATTRINDX_DISABLE))
2:
    orr x12, x12, x7
    str x12, [x10]
3:
    subs x5, x5, #1
    b.ne 1b
    mov x5, #1
    str x5, [x4, #24]
    b Lyukino_map_done
Lyukino_map_fail:
    yukino_trace_mark 254
    str xzr, [x4, #8] /* Disable callbacks if identity mappings were refused. */
Lyukino_map_done:
.endmacro
