#!/usr/bin/env python3
"""Exercise production display metadata and the full-size panel copy."""
import os
import re
from pathlib import Path
import subprocess
import tempfile
import unittest
import sys

ROOT=Path(__file__).resolve().parents[2]

class DisplayTests(unittest.TestCase):
    def test_pearl_canvas_preserves_width_and_panel_proportions(self):
        sys.path.insert(0,str(ROOT/'build'))
        from config import configuration
        values=configuration(ROOT/'devices/mediatek/xiaomi-pearl/device.mk')
        width=int(values['DISPLAY_CANVAS_WIDTH'])
        height=int(values['DISPLAY_CANVAS_HEIGHT'])
        self.assertEqual(width,375*3)
        self.assertEqual(height%3,0)
        distortion=(2460/height)/(1080/width)-1
        self.assertLess(abs(distortion),0.0002)

    def test_vsync_deadlines_do_not_accumulate_render_time(self):
        source=(ROOT/'application/xnu/kernel_framebuffer.cpp').read_text()
        body=source[source.index('void AppleCLCD::scheduleVsync(void)'):]
        body=body[:body.index('\n}\n')+3]
        model=r'''
#include <cassert>
#include <cstdint>
#include <lk/fb_vsync.h>
static uint64_t now;
static uint64_t mach_absolute_time(){return now;}
struct Timer {uint64_t deadline;void wakeAtTime(uint64_t value){deadline=value;}};
struct AppleCLCD {uint64_t fNextVsync,fVsyncInterval;Timer *fVsync;
 uint64_t fMeasuredPeriodTicks,fVsyncSkipped;void scheduleVsync(void);};
ACTUAL
int main(){
 Timer t{};AppleCLCD fb{0,100,&t,0,0};fb.scheduleVsync();assert(t.deadline==100);
 now=120;fb.scheduleVsync();assert(t.deadline==200);
 now=450;fb.scheduleVsync();assert(t.deadline==500);
 now=600;fb.scheduleVsync();assert(t.deadline==700);
 now=10009;fb.scheduleVsync();assert(t.deadline==10100);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            p=Path(directory);(p/'timer.cpp').write_text(model.replace('ACTUAL',body))
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                            '-I'+str(ROOT/'application/include'),str(p/'timer.cpp'),'-o',str(p/'timer')],check=True)
            subprocess.run([str(p/'timer')],check=True)

    def test_production_hid_frame_uses_selected_viewport(self):
        source=(ROOT/'application/hid/kernel_hid.cpp').read_text()
        a=source.index('void YukinoHIDTouch::frame(');b=source.index('{',a)+1;depth=1
        while depth:
            depth+=(source[b]=='{')-(source[b]=='}');b+=1
        body=source[a:b]
        names=sorted(set(re.findall(r'\bkIOHID\w+',body)))
        model=(ROOT/'build/tests/pearl_hid_viewport_test.cpp').read_text()
        model=model.replace('FIELDS','enum {'+','.join(names)+'};').replace('ACTUAL_FRAME',body)
        with tempfile.TemporaryDirectory() as directory:
            p=Path(directory);(p/'hid.cpp').write_text(model)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror','-g','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),str(p/'hid.cpp'),'-o',str(p/'hid')],check=True)
            subprocess.run([str(p/'hid')],check=True,timeout=15)

    def test_canvas_scanout_pixels_padding_and_input(self):
        with tempfile.TemporaryDirectory() as directory:
            binary=Path(directory)/'display'
            sources=['build/tests/pearl_display_test.c','application/xnu/platform.c',
                     'application/xnu/adt.c','application/memory/ranges.c',
                     'application/simplefb/layout.c','application/simplefb/blit.c']
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-g','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),
                            *[str(ROOT/s) for s in sources],'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True,timeout=30)

if __name__=='__main__':unittest.main()
