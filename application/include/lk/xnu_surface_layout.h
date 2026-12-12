/* SPDX-License-Identifier: MIT */
#pragma once
#include <lk/types.h>

/* Dedicated BGRA storage may include the final Mali 16x4 tile's rows. Keep
 * the caller's pixel dimensions, pitch and offset; a pitch too narrow for
 * a whole tile still needs the runtime's shadow-image path. */
static inline lk_u64 lk_surface_bgra_tile_allocation(lk_u32 width, lk_u32 height,
    lk_u32 pitch, lk_u32 offset, lk_u64 allocation, lk_u64 limit)
{
    if (!width || !height || !pitch || offset > limit) return allocation;
    lk_u64 tile_row = (((lk_u64)width + 15) & ~15ULL) * 4;
    lk_u64 tile_rows = ((lk_u64)height + 3) & ~3ULL;
    if (pitch < tile_row || tile_rows > (limit - offset) / pitch) return allocation;
    lk_u64 padded = offset + tile_rows * pitch;
    return padded > allocation ? padded : allocation;
}
