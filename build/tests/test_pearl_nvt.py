#!/usr/bin/env python3
"""Exercise the real Pearl report decoder and idempotent display state hook."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
HARNESS=r'''
#include <assert.h>
#include <string.h>
#include <lk/goodix.h>
#define NVT_REPORT_LEN 65U
#define NVT_REPORT_POINTS 10U
static struct {unsigned ten_s,max_x,max_y,last_vx,last_vy,display_reinit;
 volatile unsigned display_awake,display_on;} touch;
ACTUAL_SOURCE
static void checksum(unsigned char *p){unsigned sum=0;for(unsigned i=1;i<65;++i)sum+=p[i];p[65]=(unsigned char)-sum;}
int main(void){
    unsigned char report[109]={0};struct lk_touch_frame frame={0};int valid;
    touch.max_x=1080;touch.max_y=2460;touch.ten_s=1;
    /* Zero contacts with a correct checksum is a legitimate idle/release. */
    checksum(report);assert(!nvt_parse_report(report,&frame,&valid)&&valid&&!frame.mask);
    report[1]=9;report[2]=0x0c;report[3]=0x80;report[4]=0x24;report[5]=0x54;
    checksum(report);assert(nvt_parse_report(report,&frame,&valid)==1&&valid&&frame.mask==1);
    assert(frame.x[0]==320&&frame.y[0]==930);
    /* Preserve the supported partial-update packet, including bad checksum. */
    report[65]^=1;frame=(struct lk_touch_frame){0};
    assert(nvt_parse_report(report,&frame,&valid)==1&&!valid&&frame.mask==1);
    report[1]=11;checksum(report);frame=(struct lk_touch_frame){0};
    assert(!nvt_parse_report(report,&frame,&valid)&&valid&&!frame.mask); /* state3 lift */
    memset(report,255,sizeof(report));frame=(struct lk_touch_frame){0};
    assert(!nvt_parse_report(report,&frame,&valid)&&!valid&&!frame.mask); /* unreadable bus */
    memset(report,0,sizeof(report));report[1]=81;report[2]=report[3]=report[4]=report[5]=255;
    checksum(report);frame=(struct lk_touch_frame){0};
    assert(nvt_parse_report(report,&frame,&valid)==1&&frame.mask==(1U<<9));
    assert(frame.x[9]==1079&&frame.y[9]==2459);
    touch.display_reinit=1;touch.display_awake=1;
    yukino_touch_display_power(1);assert(!touch.display_on);
    yukino_touch_display_power(0);assert(!touch.display_awake&&!touch.display_on);
    yukino_touch_display_power(1);assert(touch.display_awake&&touch.display_on);
    touch.display_on=0;yukino_touch_display_power(1);assert(!touch.display_on);
    return 0;
}
'''

class NovatekTests(unittest.TestCase):
    def test_report_release_and_display_power(self):
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_touch.c').read_text()
        pieces=[]
        for name in ('nvt_parse_report','yukino_touch_display_on','yukino_touch_display_power'):
            token=('static unsigned ' if name=='nvt_parse_report' else 'void ')+name+'('
            a=source.index(token);b=source.index('\n}',a)+2;pieces.append(source[a:b])
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'nvt.c').write_text(HARNESS.replace('ACTUAL_SOURCE','\n'.join(pieces)))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-g',
                '-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),
                str(p/'nvt.c'),'-o',str(p/'nvt')],check=True)
            subprocess.run([str(p/'nvt')],check=True,timeout=10,
                env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

if __name__=='__main__':unittest.main()
