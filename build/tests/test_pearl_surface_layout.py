#!/usr/bin/env python3
"""Check BGRA allocations against the GPU's complete tile write footprint."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class SurfaceLayoutTests(unittest.TestCase):
    def test_tile_footprints_offsets_limits_and_shadow_fallback(self):
        program = r'''
#include <assert.h>
#include <lk/xnu_surface_layout.h>
static lk_u64 round_page(lk_u64 n) { return (n + 16383) & ~16383ULL; }
static lk_u64 footprint(lk_u32 w,lk_u32 h,lk_u32 pitch,lk_u32 offset) {
    return offset + (((lk_u64)h + 3) / 4 * 4 - 1) * pitch +
        ((lk_u64)w + 15) / 16 * 16 * 4;
}
int main(void) {
    const lk_u64 limit = 256ULL << 20;
    for (lk_u32 pitch=4544;pitch<=4608;pitch+=64) {
        lk_u64 old=round_page((lk_u64)pitch*2562);
        assert(footprint(1125,2562,pitch,0)>old);
        lk_u64 size=round_page(lk_surface_bgra_tile_allocation(1125,2562,pitch,0,old,limit));
        assert(size>=footprint(1125,2562,pitch,0) && size<=old+16384);
        assert(lk_surface_bgra_tile_allocation(1125,2562,pitch,0,size,limit)==size);
    }
    for(lk_u32 w=1;w<1200;w+=17)for(lk_u32 h=1;h<2600;h+=31) {
        lk_u32 pitch=(w+15)/16*64;
        lk_u32 offset=64;
        lk_u64 old=round_page(offset+(lk_u64)pitch*h);
        lk_u64 size=lk_surface_bgra_tile_allocation(w,h,pitch,offset,old,limit);
        assert(size>=old && size>=footprint(w,h,pitch,offset) && size<=limit);
    }
    assert(lk_surface_bgra_tile_allocation(17,2,68,0,4096,limit)==4096);
    assert(lk_surface_bgra_tile_allocation(0,2,64,0,4096,limit)==4096);
    assert(lk_surface_bgra_tile_allocation(16,0,64,0,4096,limit)==4096);
    assert(lk_surface_bgra_tile_allocation(16,2,0,0,4096,limit)==4096);
    assert(lk_surface_bgra_tile_allocation(16,2,64,8192,4096,4096)==4096);
    assert(lk_surface_bgra_tile_allocation(16,3,64,0,192,192)==192);
    assert(lk_surface_bgra_tile_allocation(0xffffffffU,0xffffffffU,0xffffffffU,0xffffffffU,limit,limit)==limit);
    assert(lk_surface_bgra_tile_allocation(16,4,64,0,8192,limit)==8192);
}
'''
        with tempfile.TemporaryDirectory(prefix='pearl-surface-layout-') as directory:
            folder = Path(directory)
            (folder / 'test.c').write_text(program)
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined',
                            '-I' + str(ROOT / 'application/include'), str(folder / 'test.c'),
                            '-o', str(folder / 'test')], check=True)
            subprocess.run([str(folder / 'test')], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
