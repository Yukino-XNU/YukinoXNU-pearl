OUTPUT_ARCH(aarch64)
ENTRY(_start)

PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}

SECTIONS
{
    . = 0;
    __image_start = .;
    .text : { KEEP(*(.text.boot)) *(.text .text.*) } :text
    /* The embedded font's redistribution notice must survive section GC. */
    .rodata : { KEEP(*(.rodata.lk_font_license)) *(.rodata .rodata.*) } :text
    .data : { *(.data .data.*) } :data
    .got : { *(.got .got.*) } :data
    . = ALIGN(16);
    .bss (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.*) *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }
    .stack (NOLOAD) : {
        . = ALIGN(16);
        . += 16384;
        __stack_top = .;
    }
    /* Caller-initialized scratch is owned by the Image but needs no BSS
     * clearing. Glyph readiness is reset explicitly before any cache read.
     */
    .scratch (NOLOAD) : { *(.scratch .scratch.*) } :data
    /* Materialize all reserved RAM in the raw image, including BSS and stack. */
    .tail : { BYTE(0); . = ALIGN(16); }
    __core_end = .;
    /* A bundled kernel is data. Keep entry/stack/scratch within ADR reach
     * while accounting for the entire bundle in the ARM64 Image size. */
    .xnu_payload : {
        __xnu_payload_start = .;
        KEEP(*(.xnu_payload))
        __xnu_payload_end = .;
    } :data
    .wifi_payload : {
        . = ALIGN(16);
        __wifi_payload_start = .;
        KEEP(*(.wifi_payload))
        __wifi_payload_end = .;
        /* Materialize alignment even when no firmware was selected. */
        BYTE(0); . = ALIGN(16);
    } :data
    .gpu_csf : {
        . = ALIGN(16384);
        __gpu_csf_start = .;
        KEEP(*(.gpu_csf))
        __gpu_csf_end = .;
    } :data
    /* Keep DMA scratch out of the ADR-constrained loader core and reserve it
     * in the materialized Image only when the audited firmware is bundled. */
    .gpu_csf_pool (NOLOAD) : {
        . = ALIGN(16384);
        __gpu_csf_pool_start = .;
        . += (__gpu_csf_end > __gpu_csf_start) ? 0x400000 : 0;
        __gpu_csf_pool_end = .;
    } :data
    .gpu_csf_tail : { BYTE(0); . = ALIGN(16); } :data
    /* Raw Android arm64 Image. The bootloader decompresses it as part of the
     * LK Image; chainload copies it down to 0x40000000 after the menu. */
    .android_image : {
        . = ALIGN(0x1000);
        __android_image_start = .;
        KEEP(*(.android_image))
        __android_image_end = .;
    } :data
    __image_end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}

ASSERT(_start == 0, "entry must be at the start of the raw image")
ASSERT(SIZEOF(.got) == 0, "GOT entries require unsupported runtime relocation")
ASSERT((__core_end - __image_start) < 0x100000, "entry ADR range exceeded")
