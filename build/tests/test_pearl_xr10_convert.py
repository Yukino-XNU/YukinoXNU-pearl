#!/usr/bin/env python3
"""lk_fb_convert_xr10: Apple b3a8 plane 0 (extended-range 10-bit) -> XRGB8888,
and its use by the display presenter for GPU-composed frames."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

TEST = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <lk/fb_blit.h>
static uint32_t px(unsigned r,unsigned g,unsigned b){return (r<<20)|(g<<10)|b;}
int main(void){
 static uint32_t src[4*3+8],dst[6*4];
 memset(dst,0xaa,sizeof dst);
 /* row stride 5 words (padding), 4x3 picture */
 src[0]=px(384,384,384);    /* 0.0  -> 0 */
 src[1]=px(894,894,894);    /* 1.0  -> 255 */
 src[2]=px(1023,0,639);     /* >1.0 clamps 255, <0 clamps 0, 0.5 -> 128 */
 src[3]=px(385,386,893);    /* rounding: 1,1,255 */
 struct lk_framebuffer d={(uint64_t)(uintptr_t)dst,sizeof dst,6,4,24,LK_PIXEL_XRGB8888};
 assert(lk_fb_convert_xr10(&d,(uint64_t)(uintptr_t)src,sizeof src,20,4,3)==1);
 assert(dst[0]==0xff000000u);
 assert(dst[1]==0xffffffffu);
 assert(dst[2]==0xffff0080u);
 assert(dst[3]==0xff0101ffu);
 assert(dst[4]==0xaaaaaaaau && dst[5]==0xaaaaaaaau);   /* outside width untouched */
 assert(dst[6*3]==0xaaaaaaaau);                        /* outside height untouched */
 /* bad metadata */
 assert(lk_fb_convert_xr10(&d,(uint64_t)(uintptr_t)src,sizeof src,12,4,3)==-1);  /* stride < width*4 */
 assert(lk_fb_convert_xr10(&d,(uint64_t)(uintptr_t)src,40,20,4,3)==-1);          /* src too small */
 assert(lk_fb_convert_xr10(&d,(uint64_t)(uintptr_t)src,sizeof src,20,7,3)==-1);  /* wider than dst */
 assert(lk_fb_convert_xr10(&d,0,sizeof src,20,4,3)==-1);
 struct lk_framebuffer bgr=d;bgr.format=LK_PIXEL_XBGR8888;
 assert(lk_fb_convert_xr10(&bgr,(uint64_t)(uintptr_t)src,sizeof src,20,4,3)==-1);
 assert(lk_fb_convert_xr10(&d,(uint64_t)(uintptr_t)dst,sizeof dst,24,4,3)==-1);  /* overlap */
 /* Fused decode+scale: 2x2 source -> 4x4 destination, each pixel doubled. */
 static uint32_t s2[4],d2[4*4];
 s2[0]=px(894,384,1023);s2[1]=px(384,894,385);
 s2[2]=px(0,0,0);s2[3]=px(1023,1023,1023);
 memset(d2,0xaa,sizeof d2);
 struct lk_framebuffer d2f={(uint64_t)(uintptr_t)d2,sizeof d2,4,4,16,LK_PIXEL_XRGB8888};
 assert(lk_fb_convert_xr10_scaled(&d2f,(uint64_t)(uintptr_t)s2,sizeof s2,8,2,2,0,0,4,4)==1);
 assert(d2[0]==0xffff00ffu && d2[1]==0xffff00ffu);
 assert(d2[2]==0xff00ff01u && d2[3]==0xff00ff01u);
 assert(d2[4]==0xffff00ffu && d2[5]==0xffff00ffu);
 assert(d2[8]==0xff000000u && d2[9]==0xff000000u);
 assert(d2[10]==0xffffffffu && d2[11]==0xffffffffu);
 /* Clipped viewport: the destination column past its width stays untouched. */
 struct lk_framebuffer d3=d2f;d3.width=3;memset(d2,0xaa,sizeof d2);
 assert(lk_fb_convert_xr10_scaled(&d3,(uint64_t)(uintptr_t)s2,sizeof s2,8,2,2,0,0,6,4)==1);
 assert(d2[1]!=0xaaaaaaaau && d2[3]==0xaaaaaaaau && d2[7]==0xaaaaaaaau);
 /* bad metadata */
 assert(lk_fb_convert_xr10_scaled(&d2f,(uint64_t)(uintptr_t)s2,sizeof s2,4,2,2,0,0,4,4)==-1);
 assert(lk_fb_convert_xr10_scaled(&d2f,(uint64_t)(uintptr_t)s2,sizeof s2,8,2,2,0,0,0,4)==-1);
 puts("xr10 convert PASS");return 0;
}
'''


class Xr10ConvertTests(unittest.TestCase):
    def test_convert(self):
        with tempfile.TemporaryDirectory() as t:
            p = Path(t)
            (p / 'test.c').write_text(TEST)
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-I' + str(ROOT / 'application/include'),
                            str(p / 'test.c'), str(ROOT / 'application/simplefb/blit.c'), '-o', str(p / 'test')],
                           check=True)
            out = subprocess.run([str(p / 'test')], check=True, capture_output=True, text=True, timeout=20)
            self.assertIn('PASS', out.stdout)

    def test_presenter_handles_b3a8(self):
        fb = (ROOT / 'application/xnu/kernel_framebuffer.cpp').read_text()
        body = fb.split('AppleCLCD::present(', 1)[1]
        self.assertIn('#define YUKINO_FB_FORMAT_B3A8            0x62336138', fb)
        self.assertIn('surface->pixelFormat==YUKINO_FB_FORMAT_B3A8 && surface->planeCount==2', body)
        self.assertIn('lk_fb_convert_xr10(&dst,address+start', body)
        self.assertIn('lk_fb_convert_xr10_scaled_rows(', fb)
        self.assertIn('job.isXr10 = true;', body)
        # Checked before the BGRA path, which skips planar surfaces.
        self.assertLess(body.index('YUKINO_FB_FORMAT_B3A8'), body.index('!surface->planeCount'))


if __name__ == '__main__':
    unittest.main()
