#include <lk/xnu_abi.h>
#include <lk/xnu.h>
#include <lk/adt.h>
#include <lk/memory.h>
#include <lk/pearl_options.h>

int lk_xnu_check_args(const struct lk_xnu_boot_args *args)
{
    if (!args || args->revision != 2 || args->version != 2 || args->machine_type || args->boot_flags ||
        !args->physical_base || !args->virtual_base ||
        ((args->physical_base | args->virtual_base) & (LK_XNU_BASE_ALIGN - 1)) ||
        !args->memory_size || (args->memory_size & (LK_XNU_PAGE_SIZE - 1)) ||
        args->memory_size > ~(lk_u64)0 - args->physical_base ||
        args->memory_size > ~(lk_u64)0 - args->virtual_base ||
        args->actual_memory_size < args->memory_size ||
        args->top_of_kernel_data <= args->physical_base ||
        args->top_of_kernel_data - args->physical_base > args->memory_size ||
        (args->top_of_kernel_data & (LK_XNU_PAGE_SIZE - 1)) ||
        args->device_tree < args->virtual_base || !args->device_tree_size ||
        args->device_tree_size > LK_ADT_MAX_SIZE || (args->device_tree_size & 3)) return -1;
    lk_u64 offset = args->device_tree - args->virtual_base;
    if (offset > args->top_of_kernel_data - args->physical_base ||
        args->device_tree_size > args->top_of_kernel_data - args->physical_base - offset ||
        (args->device_tree & 3)) return -1;
    lk_u32 end = 0;
    while (end < LK_XNU_COMMAND_LINE_SIZE && args->command_line[end]) {
        unsigned char ch = (unsigned char)args->command_line[end++];
        if (ch < 32 || ch > 126) return -1;
    }
    if (end == LK_XNU_COMMAND_LINE_SIZE) return -1;
    if (args->video.base) {
        const struct lk_xnu_video *v = &args->video;
        if (v->display != 1 || v->depth != 32 || !v->width || !v->height ||
            v->width > 16384 || v->height > 16384 || v->row_bytes < v->width * 4 ||
            (v->row_bytes & 3) || v->row_bytes > ~(lk_u64)0 / v->height ||
            v->row_bytes * v->height > ~(lk_u64)0 - v->base) return -1;
    } else if (args->video.display || args->video.row_bytes || args->video.width ||
               args->video.height || args->video.depth) return -1;
    return 0;
}

int lk_xnu_build_args(const struct lk_xnu_args_input *in, struct lk_xnu_boot_args *args)
{
    if (!args) return -1;
    memset(args, 0, sizeof(*args));
    if (!in || !in->command_line || in->adt_base < in->physical_base ||
        in->adt_base - in->physical_base > ~(lk_u64)0 - in->virtual_base) return -1;
    args->revision = args->version = 2;
    args->virtual_base = in->virtual_base; args->physical_base = in->physical_base;
    args->memory_size = in->memory_size; args->actual_memory_size = in->actual_memory_size;
    args->top_of_kernel_data = in->top_of_kernel_data;
    args->device_tree = in->virtual_base + (in->adt_base - in->physical_base);
    args->device_tree_size = in->adt_size;
    lk_u32 n = 0;
    while (n < LK_XNU_COMMAND_LINE_SIZE && in->command_line[n]) {
        args->command_line[n] = in->command_line[n]; ++n;
    }
    if (n == LK_XNU_COMMAND_LINE_SIZE) goto invalid;
    if (in->framebuffer) {
        const struct lk_framebuffer *fb = in->framebuffer;
        if (lk_simplefb_validate(fb)) goto invalid;
        /* Boot_Video describes native little-endian B,G,R,unused pixels.
         * Other layouts need a real XNU console driver, not a fake depth. */
        if (fb->format == LK_PIXEL_XRGB8888 || fb->format == LK_PIXEL_ARGB8888)
            /* XNU's Boot_Video uses bit 0 of v_baseAddr to mark the value as a
             * physical address. Without it, initialize_screen() treats the
             * panel PA as a kernel VA and never maps the framebuffer. */
            args->video = (struct lk_xnu_video){fb->base | 1, 1, fb->stride, fb->width, fb->height, 32};
    }
    if (!lk_xnu_check_args(args)) return 0;
invalid:
    memset(args, 0, sizeof(*args));
    return -1;
}

/* Rewrite only the bounded command_line field. Carry the prepared USB
 * speed preference in yukino-usb=2 so mode selection does not consume
 * extra space needed by the iOS development boot profile. */
#ifndef LK_XNU_WIFI_PROBE
#define LK_XNU_WIFI_PROBE 0
#endif

static int prefix_word(const char *word, lk_u32 length,
                       const char *prefix, lk_u32 prefix_length)
{
    if (length < prefix_length) return 0;
    for (lk_u32 i = 0; i < prefix_length; ++i)
        if (word[i] != prefix[i]) return 0;
    return 1;
}

static int append_word(char *out, lk_u32 *used, const char *word, lk_u32 length)
{
    if (!word || !length) return 0;
    if (*used && *used + 1 >= LK_XNU_COMMAND_LINE_SIZE) return -1;
    if (*used) out[(*used)++] = ' ';
    if (length >= LK_XNU_COMMAND_LINE_SIZE - *used) return -1;
    for (lk_u32 i = 0; i < length; ++i) out[(*used)++] = word[i];
    return 0;
}

int lk_xnu_patch_options(struct lk_xnu_boot *boot, int usb_mode)
{
    if (!boot || !boot->args) return -1;
    struct lk_xnu_boot_args *args =
        (struct lk_xnu_boot_args *)(lk_uptr)boot->args;
    char out[LK_XNU_COMMAND_LINE_SIZE];
    lk_u32 used = 0;
    int usb_high_speed = 0;
    int usb_kdp = usb_mode == LK_PEARL_USB_DEBUG;
    int apple_usb = usb_mode == LK_PEARL_USB_APPLE || usb_kdp;
    const char *p = args->command_line;
    while (*p) {
        while (*p == ' ') ++p;
        const char *word = p;
        while (*p && *p != ' ') ++p;
        lk_u32 length = (lk_u32)(p - word);
        if (!length) break;
        if ((length == 12 && prefix_word(word, length, "yukino-usb=2", 12)) ||
            (length == 14 && prefix_word(word, length, "-usb-highspeed", 14))) {
            usb_high_speed = 1;
            continue;
        }
        if (apple_usb && (prefix_word(word, length, "debug=", 6) ||
            prefix_word(word, length, "kdp_match_name=", 15)))
            continue;
        if ((length == 2 && prefix_word(word, length, "-v", 2)) ||
            (length == 9 && prefix_word(word, length, "debug=0x9", 9)) ||
            (length >= 11 && prefix_word(word, length, "yukino-usb=", 11)) ||
            (length == 10 && prefix_word(word, length, "-usb-apple", 10)) ||
            (length == 9 && prefix_word(word, length, "-usb-both", 9)) ||
            (length >= 18 && prefix_word(word, length, "yukino-wifi-probe=", 18)))
            continue;
        if (append_word(out, &used, word, length)) return -1;
    }
    const char *debug = usb_kdp ? "debug=0x88" : (apple_usb ? "debug=0x8" : "debug=0x9");
    if (append_word(out, &used, "-v", 2) ||
        append_word(out, &used, debug, usb_kdp ? 10 : 9))
        return -1;
    if (usb_mode == 0) {
        if (append_word(out, &used, "yukino-usb=0", 12)) return -1;
    } else {
        if (append_word(out, &used, usb_high_speed ? "yukino-usb=2" : "yukino-usb=1", 12)) return -1;
        if (usb_mode == LK_PEARL_USB_APPLE &&
            append_word(out, &used, "-usb-apple", 10)) return -1;
        if (usb_mode == LK_PEARL_USB_DEBUG &&
            append_word(out, &used, "-usb-both", 9)) return -1;
    }
#if LK_XNU_WIFI_PROBE == 10
    if (append_word(out, &used, "yukino-wifi-probe=10", 20)) return -1;
#elif LK_XNU_WIFI_PROBE == 11
    if (append_word(out, &used, "yukino-wifi-probe=11", 20)) return -1;
#elif LK_XNU_WIFI_PROBE != 0
#error "LK_XNU_WIFI_PROBE must be 0, 10 or 11"
#endif
    if (used >= LK_XNU_COMMAND_LINE_SIZE) return -1;
    out[used] = 0;
    for (lk_u32 i = 0; i <= used; ++i) args->command_line[i] = out[i];
    return 0;
}
