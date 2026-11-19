/* First-stage Android chainload for Pearl.
 *
 * boot_a = [LK][raw Android Image].  The bootloader already placed the stock
 * Android boot ramdisk and the vendor_boot ramdisk in the initrd region and
 * the live FDT describes them, exactly as it did when booting Android
 * normally.  Selecting Android only has to copy the embedded Image over LK at
 * 0x40000000 and enter it with x0 = FDT. */
#include <lk/boot.h>
#include <lk/cpu.h>
#include <lk/fdt.h>
#include <lk/log.h>
#include <lk/pearl_android.h>
#include <lk/probe.h>

#define ANDROID_IMAGE_PA 0x40000000ULL
#define ANDROID_STUB_PA  0x4A000000ULL
#define ANDROID_ARM64_MAGIC 0x644D5241U

extern const unsigned char __android_image_start[] __attribute__((visibility("hidden")));
extern const unsigned char __android_image_end[] __attribute__((visibility("hidden")));
extern const unsigned char __android_chain_stub_start[] __attribute__((visibility("hidden")));
extern const unsigned char __android_chain_stub_end[] __attribute__((visibility("hidden")));

typedef void (*android_chain_fn)(lk_u64 fdt, lk_u64 destination, lk_u64 source,
                                 lk_u64 bytes, lk_u64 entry);

static lk_u32 read_le32(const unsigned char *p)
{
    return (lk_u32)p[0] | (lk_u32)p[1] << 8 | (lk_u32)p[2] << 16 |
           (lk_u32)p[3] << 24;
}

static lk_u64 read_le64(const unsigned char *p)
{
    return (lk_u64)read_le32(p) | (lk_u64)read_le32(p + 4) << 32;
}

static _Noreturn void refuse(const char *reason)
{
    lk_puts("YukinoXNU: Android chainload refused: ");
    lk_puts(reason);
    lk_puts("\n");
    for (;;) __asm__ volatile("wfe");
}

_Noreturn void lk_pearl_android_enter(void *context)
{
    const unsigned char *image = __android_image_start;
    lk_u64 image_bytes = (lk_u64)(__android_image_end - __android_image_start);
    lk_u64 stub_bytes = (lk_u64)(__android_chain_stub_end - __android_chain_stub_start);
    lk_u64 declared, initrd_start = 0, initrd_end = 0;
    struct lk_fdt tree;

    if (!context) refuse("no live FDT");
    if (image_bytes < 64) refuse("empty Android Image");
    lk_u32 code0 = read_le32(image);
    lk_u32 code1 = read_le32(image + 4);
    if (!((code0 == 0x91005A4DU && (code1 & 0xFC000000U) == 0x14000000U) ||
          (code0 & 0xFC000000U) == 0x14000000U))
        refuse("Image entry is not an AArch64 branch");
    if (read_le32(image + 56) != ANDROID_ARM64_MAGIC)
        refuse("Image has no ARM64 magic");
    declared = read_le64(image + 16);
    if (declared < 0x100000ULL || declared > image_bytes)
        refuse("Image size is inconsistent");
    if (stub_bytes < 16 || stub_bytes > 0x1000)
        refuse("chain stub is not bounded");
    if (lk_fdt_open(context, LK_FDT_MAX_SIZE, &tree))
        refuse("live FDT is not readable");
    (void)lk_fdt_chosen_u64(&tree, "linux,initrd-start", &initrd_start);
    (void)lk_fdt_chosen_u64(&tree, "linux,initrd-end", &initrd_end);
    if (!initrd_start || initrd_end <= initrd_start)
        refuse("live FDT has no initrd");

    lk_puts("YukinoXNU: Android Image bytes="); lk_putdec(image_bytes);
    lk_puts(" declared="); lk_putdec(declared);
    lk_puts(" dtb="); lk_puthex((lk_u64)(lk_uptr)context);
    lk_puts("\nYukinoXNU: Android initrd="); lk_puthex(initrd_start);
    lk_puts("-"); lk_puthex(initrd_end);
    lk_puts(" bytes="); lk_putdec(initrd_end - initrd_start);
    lk_u32 head = 0;
    if (!lk_probe_read32((const volatile lk_u32 *)(lk_uptr)initrd_start, &head)) {
        lk_puts(" head="); lk_puthex(head);
    }
    lk_puts("\nYukinoXNU: Android chain dst="); lk_puthex(ANDROID_IMAGE_PA);
    lk_puts(" src="); lk_puthex((lk_u64)(lk_uptr)image);
    lk_puts(" entry="); lk_puthex(ANDROID_IMAGE_PA);
    lk_puts(" stub="); lk_puthex(ANDROID_STUB_PA);
    lk_puts("\n");

    /* Move the position-independent copy stub above the image and the FDT
     * before it is used.  The copy will overwrite all of LK, including this
     * function's stack, so the stub must never return. */
    volatile unsigned char *stub = (volatile unsigned char *)(lk_uptr)ANDROID_STUB_PA;
    for (lk_u64 i = 0; i < stub_bytes; ++i) stub[i] = __android_chain_stub_start[i];
    __asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");

    lk_cpu_mmu_disable(lk_boot_status.exception_level);
    lk_puts("YukinoXNU: Android jumping\n");
    ((android_chain_fn)(lk_uptr)ANDROID_STUB_PA)(
        (lk_u64)(lk_uptr)context, ANDROID_IMAGE_PA,
        (lk_u64)(lk_uptr)image, image_bytes, ANDROID_IMAGE_PA);
    refuse("chain stub returned");
}
