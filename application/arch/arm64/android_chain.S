/* Copy the embedded Android Image over LK and enter it.
 *
 * x0 = live FDT physical address
 * x1 = destination (0x40000000, Android Image text_offset == 0)
 * x2 = source (LK .android_image section)
 * x3 = byte length
 * x4 = entry address
 *
 * The destination overlaps both LK and the source region.  dst < src, so a
 * forward copy never overwrites bytes it has not read yet.  LK has already
 * quiesced the secondary CPUs and runs with the MMU and D-cache off.
 *
 * This routine is copied to a high scratch page by the caller; it uses no
 * stack, no globals and only PC-relative branches, so the copy may overwrite
 * every byte of LK underneath it.
 */
.section .text.android_chain, "ax"
.balign 16
.global __android_chain_stub_start
.hidden __android_chain_stub_start
.global __android_chain_stub_end
.hidden __android_chain_stub_end
__android_chain_stub_start:
    mov     x9, x0                  /* save FDT */
    mov     x10, x4                 /* save entry */

    lsr     x5, x3, #3
    lsl     x5, x5, #3              /* whole doublewords */
    cbz     x5, 2f
1:  ldr     x6, [x2], #8
    str     x6, [x1], #8
    subs    x5, x5, #8
    b.ne    1b

2:  and     x5, x3, #7              /* tail bytes */
    cbz     x5, 3f
4:  ldrb    w6, [x2], #1
    strb    w6, [x1], #1
    subs    x5, x5, #1
    b.ne    4b

3:  dsb     sy
    ic      iallu
    dsb     sy
    isb

    mov     x0, x9                  /* Linux arm64: x0 = FDT */
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    br      x10
__android_chain_stub_end:
