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

/* Normal Android keeps the live DTB bootargs unchanged.  Recovery mode must
 * not let the bootloader's bootconfig apply: it contains
 * androidboot.force_normal_boot = "1", which init applies after the kernel
 * command line and forces normal boot.  Drop the bootconfig token and carry
 * the essential recovery properties on the command line instead. */
static int token_is(const char *word, unsigned length, const char *text)
{
    unsigned i = 0;
    while (text[i] && i < length && word[i] == text[i]) ++i;
    return !text[i] && i == length;
}

static int token_prefix(const char *word, unsigned length, const char *prefix)
{
    unsigned i = 0;
    while (prefix[i] && i < length && word[i] == prefix[i]) ++i;
    return !prefix[i];
}

static int append_token(char *out, unsigned *used, unsigned capacity,
                        const char *word, unsigned length)
{
    if (*used && *used + 1 >= capacity) return -1;
    if (*used) out[(*used)++] = ' ';
    if (length >= capacity - *used) return -1;
    for (unsigned i = 0; i < length; ++i) out[(*used)++] = word[i];
    return 0;
}

static void edit_android_bootargs(struct lk_fdt *tree, int recovery)
{
    if (!recovery) return;
    const unsigned char *value = 0;
    lk_u32 size = 0;
    if (!tree || lk_fdt_chosen_property(tree, "bootargs", &value, &size) ||
        !value || !size) return;
    char out[2048];
    unsigned n = 0, seen_console = 0, seen_root = 0;
    const char *p = (const char *)value;
    while (*p && n + 1 < sizeof(out)) {
        while (*p == ' ') ++p;
        const char *word = p;
        while (*p && *p != ' ') ++p;
        unsigned length = (unsigned)(p - word);
        if (!length) break;
        /* Free room for the recovery tokens without changing kernel policy:
         * drop duplicates and diagnostics that recovery does not need.  The
         * first console/root pair is kept. */
        if (token_is(word, length, "console=tty0")) {
            if (seen_console) continue;
            seen_console = 1;
        }
        if (token_is(word, length, "root=/dev/ram")) {
            if (seen_root) continue;
            seen_root = 1;
        }
        if (token_prefix(word, length, "androidboot.") ||
            token_is(word, length, "usb2jtag_mode=0") ||
            token_prefix(word, length, "panic_on_taint=") ||
            token_is(word, length, "arm64.nomte") ||
            token_prefix(word, length, "debug_ext.initrd_size=") ||
            token_prefix(word, length, "hwid.") ||
            token_prefix(word, length, "aee_aed.") ||
            token_is(word, length, "bootconfig"))
            continue;
        if (append_token(out, &n, sizeof(out), word, length)) return;
    }
    if (append_token(out, &n, sizeof(out), "androidboot.force_normal_boot=0",
                     sizeof("androidboot.force_normal_boot=0") - 1) ||
        append_token(out, &n, sizeof(out), "androidboot.mode=recovery",
                     sizeof("androidboot.mode=recovery") - 1) ||
        append_token(out, &n, sizeof(out), "androidboot.hardware=mt6895",
                     sizeof("androidboot.hardware=mt6895") - 1) ||
        append_token(out, &n, sizeof(out), "androidboot.slot_suffix=_a",
                     sizeof("androidboot.slot_suffix=_a") - 1) ||
        append_token(out, &n, sizeof(out), "androidboot.verifiedbootstate=orange",
                     sizeof("androidboot.verifiedbootstate=orange") - 1) ||
        append_token(out, &n, sizeof(out),
                     "androidboot.boot_devices=bootdevice,soc/112b0000.ufshci,112b0000.ufshci",
                     sizeof("androidboot.boot_devices=bootdevice,soc/112b0000.ufshci,112b0000.ufshci") - 1))
        return;
    out[n] = 0;
    if (n + 1 > size) {
        lk_puts("YukinoXNU: Android bootargs refuse: needs ");
        lk_putdec(n + 1); lk_puts(" bytes, property has ");
        lk_putdec(size); lk_puts("\n");
        return;
    }
    char *dst = (char *)(lk_uptr)value;
    for (unsigned i = 0; i <= n; ++i) dst[i] = out[i];
    /* The kernel consumes the whole FDT property, not just strlen().  The
     * old tail would otherwise reappear after the new NUL and duplicate
     * panel/ramoops tokens.  Fill the remainder with spaces. */
    for (unsigned i = n + 1; i < size; ++i) dst[i] = ' ';
    lk_puts("YukinoXNU: Android bootargs patched bytes=");
    lk_putdec(n); lk_puts("/"); lk_putdec(size);
    lk_puts(" recovery=force_normal_boot=0 mode=recovery\n");
}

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

static _Noreturn void android_chainload(void *context, int recovery)
{
    const unsigned char *image = __android_image_start;
    lk_u64 image_bytes = (lk_u64)(__android_image_end - __android_image_start);
    lk_u64 stub_bytes = (lk_u64)(__android_chain_stub_end - __android_chain_stub_start);
    lk_u64 declared, initrd_start = 0, initrd_end = 0;
    struct lk_fdt tree;

    if (recovery)
        lk_puts("YukinoXNU: Recovery: reading live FDT and bootloader initrd\n");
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
    if (recovery) {
        lk_puts("YukinoXNU: Recovery: vendor_boot ramdisk is in the live initrd\n");
        lk_puts("YukinoXNU: Recovery: initrd="); lk_puthex(initrd_start);
        lk_puts("-"); lk_puthex(initrd_end);
        lk_puts(" bytes="); lk_putdec(initrd_end - initrd_start); lk_puts("\n");
    }
    edit_android_bootargs(&tree, recovery);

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
    lk_puts(recovery ? "\nYukinoXNU: Recovery: chain dst=" : "\nYukinoXNU: Android chain dst=");
    lk_puthex(ANDROID_IMAGE_PA);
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
    lk_puts(recovery ? "YukinoXNU: Recovery: jumping to stock Android kernel\n"
                     : "YukinoXNU: Android jumping\n");
    ((android_chain_fn)(lk_uptr)ANDROID_STUB_PA)(
        (lk_u64)(lk_uptr)context, ANDROID_IMAGE_PA,
        (lk_u64)(lk_uptr)image, image_bytes, ANDROID_IMAGE_PA);
    refuse("chain stub returned");
}

_Noreturn void lk_pearl_android_enter(void *context)
{
    android_chainload(context, 0);
}

int lk_pearl_android_present(void)
{
    lk_u64 bytes = (lk_u64)(__android_image_end - __android_image_start);
    return bytes >= 64 &&
           read_le32(__android_image_start + 56) == ANDROID_ARM64_MAGIC;
}

_Noreturn void lk_pearl_android_recovery_enter(void *context)
{
    android_chainload(context, 1);
}
