#pragma once
#include <lk/simplefb.h>
/* Distinct mapped, owned 32-bit buffers. Rectangles clip at both boundaries.
 * Returns 1 when pixels changed, 0 when wholly clipped, -1 for bad metadata.
 * ARGB/ABGR sources use premultiplied alpha when blend is nonzero. */
int lk_fb_blit(const struct lk_framebuffer *dst,const struct lk_framebuffer *src,
               int sx,int sy,int dx,int dy,int width,int height,int blend);
/* Nearest-neighbour source/destination rectangles. Clipping keeps the original
 * scale origin. Equal sizes use the row-copy fast path above. */
/* Apple 'b3a8' (RGB10A8_2P_XR10) plane 0 -> opaque XRGB8888. Each source
 * word holds extended-range 10-bit B (bits 0-9), G (10-19), R (20-29); code
 * 384 is 0.0 and 894 is 1.0, so 8-bit = clamp((code - 384) / 2). The alpha
 * plane is ignored: this is only used for a full-screen opaque layer.
 * Returns 1 on success, -1 for bad metadata (dst must be XRGB/ARGB 8888 and
 * at least width x height; src rows must hold width 32-bit words). */
int lk_fb_convert_xr10(const struct lk_framebuffer *dst,lk_u64 src,lk_u64 src_size,
                       lk_u32 src_stride,lk_u32 width,lk_u32 height);
/* Native normal-thread SIMD implementation availability; other profiles use
 * the original scalar conversion. This does not imply GPU/display readiness. */
int lk_fb_xr10_vector_supported(void);
/* Same decode while scaling into a destination viewport: one pass replaces
 * the logical canvas plus a separate nearest-neighbour scale. The mapping
 * matches lk_fb_blit_scaled() with sx=sy=0, sw=src width, sh=src height. */
int lk_fb_convert_xr10_scaled(const struct lk_framebuffer *dst,lk_u64 src,lk_u64 src_size,
                              lk_u32 src_stride,lk_u32 sw,lk_u32 sh,
                              int dx,int dy,int dw,int dh);
int lk_fb_convert_xr10_scaled_rows(const struct lk_framebuffer *dst,lk_u64 src,lk_u64 src_size,
                                   lk_u32 src_stride,lk_u32 sw,lk_u32 sh,
                                   int dx,int dy,int dw,int dh,int y_begin,int y_end);
void lk_fb_xr10_prepare_maps(lk_u32 sw,lk_u32 sh,int dx,int dy,int dw,int dh,
                             lk_u32 width,lk_u32 height);
int lk_fb_blit_scaled(const struct lk_framebuffer *dst,const struct lk_framebuffer *src,
                     int sx,int sy,int sw,int sh,int dx,int dy,int dw,int dh,int blend);
int lk_fb_blit_scaled_rows(const struct lk_framebuffer *dst,const struct lk_framebuffer *src,
                           int sx,int sy,int sw,int sh,int dx,int dy,int dw,int dh,int blend,
                           int y_begin,int y_end);
/* Fused multi-layer nearest-neighbour composite into a row slice of dst.
 * All layers must share dimensions and BGRA (LK_PIXEL_ARGB8888) format;
 * layer 0 is treated as opaque and layers 1..layer_count-1 use premultiplied
 * alpha over the accumulated result, writing each output pixel once. */
int lk_fb_blit_composite_rows(const struct lk_framebuffer *dst,
                              const struct lk_framebuffer *layers,unsigned layer_count,
                              int dx,int dy,int dw,int dh,
                              int y_begin,int y_end);
