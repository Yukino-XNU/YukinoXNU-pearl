#include <lk/device.h>
#include <lk/memory.h>

/* pearl's LK hands over its "Display Reserved" window and the panel mode via
 * atag,videolfb = { u64 fb_base; u32 islcmfound; u32 fps; u32 vram; name[] },
 * plus atag,videolfb-fb_base_l/h and atag,videolfb-vramSize.
 *
 * The scan-out base is fb_base itself, not the tail of the window. The
 * working pearl bring-up reference paints straight at that address over the
 * inherited window and its text console appears on the panel, so the geometry
 * below is taken from it rather than inferred:
 *   FB_BASE 0xFE14F000, visible 1080x2460, pitch 1088*4, a8r8g8b8
 * The panel's DRM mode is 1080x2460; the extra 8 pixels are row padding.
 * No display-controller or panel submission is needed; the panel keeps
 * scanning the buffer LK set up.
 */
#define PEARL_FB_WIDTH 1080U
#define PEARL_FB_HEIGHT 2460U
#define PEARL_FB_STRIDE (1088U * 4U)
#define PEARL_FB_FORMAT LK_PIXEL_ARGB8888
#define PEARL_FB_WINDOW_BASE 0xfe14f000ULL
#define PEARL_FB_WINDOW_SIZE 0x1eb0000ULL

static int pearl_framebuffer(lk_u64 base, lk_u64 size, struct lk_framebuffer *framebuffer)
{
    struct lk_memory_range region = {base, size};
    lk_u64 layer = (lk_u64)PEARL_FB_STRIDE * PEARL_FB_HEIGHT;
    if (region.size < layer) return -1;
    struct lk_framebuffer candidate = {
        .base = region.base,
        .size = layer,
        .width = PEARL_FB_WIDTH,
        .height = PEARL_FB_HEIGHT,
        .stride = PEARL_FB_STRIDE,
        .format = PEARL_FB_FORMAT,
    };
    struct lk_memory_range inner = {candidate.base, candidate.size};
    if (!lk_memory_range_contains(&region, &inner) || lk_simplefb_validate(&candidate)) return -1;
    *framebuffer = candidate;
    return 0;
}

int lk_device_framebuffer(const struct lk_fdt *tree, struct lk_framebuffer *framebuffer)
{
    if (!framebuffer) return -1;
    lk_u64 low = 0, high = 0, size = 0;
    int low_status = lk_fdt_chosen_u64(tree, "atag,videolfb-fb_base_l", &low);
    int high_status = lk_fdt_chosen_u64(tree, "atag,videolfb-fb_base_h", &high);
    int size_status = lk_fdt_chosen_u64(tree, "atag,videolfb-vramSize", &size);
    if (!low_status && !high_status && !size_status && size && high <= 1 &&
        !pearl_framebuffer(low | (high << 32), size, framebuffer)) return 0;
    if (!pearl_framebuffer(PEARL_FB_WINDOW_BASE, PEARL_FB_WINDOW_SIZE, framebuffer)) return 0;
    return low_status == -2 || high_status == -2 || size_status == -2 ? -2 : -1;
}

#ifdef LK_DIAGNOSTIC_DISPLAY
/* Pearl inherits the bootloader's linear scanout; there is no OVL/DSI capture
 * or per-frame command submission to perform.  Present is a no-op because the
 * panel keeps scanning the same memory. */
int lk_device_framebuffer_handoff(const struct lk_fdt *tree,
                                  struct lk_framebuffer *framebuffer)
{
    return lk_device_framebuffer(tree, framebuffer);
}

int lk_device_framebuffer_present(void)
{
    return 0;
}
#endif
