#!/usr/bin/env python3
"""Exercise actual scanout sampling and the host's integrity-checked PNG path."""
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import zlib

ROOT=Path(__file__).resolve().parents[2]

class ScreenTests(unittest.TestCase):
    def test_actual_panel_sampler(self):
        source=(ROOT/'application/xnu/kernel_framebuffer.cpp').read_text()
        start=source.index('extern "C" int pearl_screen_capture(')
        end=source.index('\nstatic char uiCrashText',start)
        function=source[start:end]
        harness=r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <lk/pearl_screen.h>
struct IOLock {bool held=false;};
static bool IOLockTryLock(IOLock *l){if(l->held)return false;l->held=true;return true;}
static void IOLockUnlock(IOLock *l){assert(l->held);l->held=false;}
static IOLock lock,*screenCaptureLock=&lock;
static uintptr_t screenCapturePixels;
static unsigned screenCaptureWidth=3,screenCaptureHeight=2,screenCaptureStride=16;
static unsigned screenCaptureOff,screenCaptureEpoch;
ACTUAL
int main(){
    uint32_t pixels[8]={0xffff0000,0xff00ff00,0xff0000ff,0xdeadbeef,
                        0xffffffff,0xff000000,0xff00ffff,0xdeadbeef};
    screenCapturePixels=(uintptr_t)pixels;unsigned char out[20];memset(out,0xa5,sizeof(out));
    unsigned w=99,h=99,off=99;
    assert(!pearl_screen_capture(out,18,&w,&h,&off)&&w==3&&h==2&&off==0&&!lock.held);
    const unsigned char expected[]={255,0,0,0,255,0,0,0,255,255,255,255,0,0,0,0,255,255};
    assert(!memcmp(out,expected,18)&&out[18]==0xa5&&out[19]==0xa5);
    screenCaptureOff=1;assert(!pearl_screen_capture(out,18,&w,&h,&off)&&off==1);
    w=h=off=99;assert(pearl_screen_capture(out,17,&w,&h,&off)==-1&&w==99&&h==99&&off==99&&!lock.held);
    screenCaptureEpoch=1;assert(pearl_screen_capture(out,18,&w,&h,&off)==-1&&!lock.held);
    screenCaptureEpoch=2;lock.held=true;assert(pearl_screen_capture(out,18,&w,&h,&off)==-1&&lock.held);
    lock.held=false;screenCapturePixels=0;assert(pearl_screen_capture(out,18,&w,&h,&off)==-1&&!lock.held);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'screen.cpp').write_text(harness.replace('ACTUAL',function))
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),str(p/'screen.cpp'),'-o',str(p/'screen')],check=True)
            subprocess.run([str(p/'screen')],check=True,timeout=10)

    def test_transfer_and_png_integrity(self):
        spec=importlib.util.spec_from_file_location('control',ROOT/'build/pearl-cdc-control.py')
        control=importlib.util.module_from_spec(spec);spec.loader.exec_module(control)
        raw=bytes((0,0xf8,0xe0,7,0x1f,0))
        def download(corrupt=False):
            def transaction(verb):
                if verb=='SCREENSHOT':return {'state':'queued','format':'rgb565le'}
                return {'state':'ready','width':'3','height':'1','total':'6','offset':'1' if corrupt else '0',
                        'done':'1','off':'0','image_crc':f'{zlib.crc32(raw):08x}','data':raw.hex()}
            return control.download_screenshot(transaction)
        data,meta=download();self.assertEqual(data,raw)
        with self.assertRaises(ValueError):download(True)
        png=control.screenshot_png(data,meta['width'],meta['height'])
        import io
        from PIL import Image
        image=Image.open(io.BytesIO(png));self.assertEqual(image.size,(3,1))
        self.assertEqual(list(image.getdata()),[(255,0,0),(0,255,0),(0,0,255)])

    def test_native_compressed_blocks(self):
        spec=importlib.util.spec_from_file_location('control',ROOT/'build/pearl-cdc-control.py')
        control=importlib.util.module_from_spec(spec);spec.loader.exec_module(control)
        raw=bytes(range(256))*24;packed=zlib.compress(raw)
        def transaction(verb):
            if verb=='SCREENSHOT':return {'state':'queued','format':'rgb888z'}
            return {'state':'ready','format':'rgb888z','width':'1024','height':'2','raw':str(len(raw)),
                    'total':str(len(packed)),'off':'0','block':'4096','image_crc':f'{zlib.crc32(packed):08x}','raw_crc':f'{zlib.crc32(raw):08x}'}
        data,meta=control.download_screenshot(transaction,lambda block:packed[block*4096:(block+1)*4096])
        self.assertEqual(data,raw);self.assertEqual(meta['format'],'rgb888')
        import io
        from PIL import Image
        image=Image.open(io.BytesIO(control.screenshot_png(data,1024,2,'rgb888')))
        self.assertEqual(image.tobytes(),raw)
        with self.assertRaises(ValueError):control.download_screenshot(transaction,lambda block:packed[:-1])

if __name__=='__main__':unittest.main()
