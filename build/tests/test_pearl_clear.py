#!/usr/bin/env python3
"""Decode G7 CS/FBD independently, write pixels, and test real validation/cleanup."""
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_grid import harness as grid_harness
from test_pearl_csf_queue import ROOT, FW, replace_once

MODEL = r'''
static unsigned clear_submits,clear_pixels;
static void execute_clear(uint32_t *r){
    unsigned i=clear_submits-1;assert(i<3);
    assert(r[40]==(CLEAR_DESC+i*256+1)&&!r[41]&&!r[42]&&!r[44]&&!r[45]&&!r[46]);
    permission(CLEAR_DESC,0,0);permission(CLEAR_DATA+i*32768,1,0);
    uint32_t *fb=model_dma(1,r[40]&~63U),*rt=fb+32;
    unsigned w=(fb[8]&65535)+1,h=(fb[8]>>16)+1;
    const unsigned widths[]={32,64,48},heights[]={32,32,48},strides[]={256,320,256};
    const uint32_t colors[]={0xff3366cc,0xff00ff00,0xffff00ff};
    assert(w==widths[i]&&h==heights[i]&&r[43]==((w-1)|((h-1)<<16)));
    assert(fb[4]==CLEAR_DESC+4096&&!fb[5]&&!fb[14]&&!fb[15]);
    assert(!fb[9]&&fb[10]==r[43]);
    uint32_t *samples=model_dma(1,fb[4]);
    assert(samples[0]==0x00800080&&samples[32]==0x00800080);
    for(unsigned n=1;n<64;++n)if(n!=32)assert(!samples[n]);
    assert(fb[11]==0x01009080&&fb[12]==0x00010000); // tile256,1KiB,D24
    assert(rt[0]==0x04000000&&rt[1]==0x86880299); // linear RGBA8,write,clean,identity swizzle
    assert(rt[8]==CLEAR_DATA+i*32768+256&&!rt[9]&&rt[10]==strides[i]&&!rt[11]);
    for(unsigned j=0;j<4;++j)assert(rt[12+j]==colors[i]);
    for(unsigned y=0;y<h;++y)for(unsigned x=0;x<w;++x){
        if(is("g7_missing_pixel")&&x==w-1&&y==h-1)continue;
        uint32_t *p=model_dma(1,rt[8]+y*rt[10]+x*4);
        *p=is("g7_wrong_color")?0:colors[i];++clear_pixels;
    }
    if(is("g7_row_padding"))*(uint32_t *)model_dma(1,rt[8]+w*4)=0;
    if(is("g7_front_guard"))*(uint32_t *)model_dma(1,CLEAR_DATA+i*32768)=0;
    if(is("g7_back_guard"))*(uint32_t *)model_dma(1,CLEAR_DATA+(i+1)*32768-4)=0;
    if(is("g7_future_guard"))*(uint32_t *)model_dma(1,CLEAR_DATA+2*32768+128)=0;
    if(is("g7_grid_corrupt"))*(uint32_t *)model_dma(1,GRID_DATA)=0;
}
static void model_clear_submit(void){
    uint64_t *producer=dma(QUEUE_USER),*extract=dma(QUEUE_USER+4096);
    ++clear_submits;user_doorbell[0]=0;
    assert(*extract==CLEAR_RING_START+(clear_submits-1)*sizeof(pearl_clear_cs[0]));
    assert(*producer==CLEAR_RING_START+clear_submits*sizeof(pearl_clear_cs[0]));
    if(is("g7_timeout"))return;
    if(is("g7_mmu_fault")){gpu[0x2000/4]|=2;return;}
    if(is("g7_power_lost")){power=0;return;}
    if(is("g7_cs_fault")){((uint32_t *)dma(0x04007000))[0]|=1U<<30;return;}
    uint32_t r[256]={0};unsigned resource=0,ran=0,waited=0,flushed=0,fenced=0;
    for(uint64_t at=*extract;at<*producer;at+=8){
        uint64_t ins=*(uint64_t *)model_dma(1,QUEUE_RING+(uint32_t)at);
        unsigned op=ins>>56,dst=(ins>>48)&255;
        if(op==1){r[dst]=(uint32_t)ins;r[dst+1]=(ins>>32)&65535;}
        else if(op==2)r[dst]=(uint32_t)ins;
        else if(op==0x17)assert((ins&255)==0x10);
        else if(op==0x22)resource=ins&15;
        else if(op==7){assert(resource==2&&!(ins&0xffffffffULL));execute_clear(r);ran=1;}
        else if(op==3){if(((ins>>16)&255)&1){assert(ran);waited=1;}}
        else if(op==0x24){assert(((ins>>40)&255)==48&&!r[48]);if(ran){assert(waited&&(ins&255)==0x11);flushed=1;}else assert((ins&0xfff)==0x233);}
        else{
            assert(op==0x26&&flushed&&!resource);unsigned a=(ins>>40)&255,v=(ins>>32)&255;
            assert(a==52&&v==54&&!r[53]&&r[a]==QUEUE_RESULT&&(ins&1));
            uint32_t *target=model_dma(1,r[a]);
            if(!is("g7_fence_missing"))*target=is("g7_wrong_fence")?0:r[v];
            if(is("g7_sync_error"))target[1]=1;
            fenced=1;
        }
    }
    assert(ran&&fenced);if(!is("g7_extract_stuck"))*extract=*producer;
}
'''


def harness():
    h = grid_harness()
    h = replace_once(h, 'static void model_queue_submit(void){', MODEL+'\nstatic void model_queue_submit(void){')
    h = replace_once(h, 'if(*producer<=72){model_queue_submit_g4();return;}',
                     'if(*producer>CLEAR_RING_START){model_clear_submit();return;}\n    if(*producer<=72){model_queue_submit_g4();return;}')
    h = h.replace('ci[0x28/4]==0&&ci[0x34/4]==1', 'ci[0x28/4]==1&&ci[0x34/4]==0x101')
    h = h.replace('g[16]=is("g5_no_compute")?0x6085f:0x7085f;', 'g[16]=is("g7_no_fragment")?0x5085f:is("g7_low_regs")?0x7081f:is("g7_low_scoreboards")?0x7005f:0x7085f;')
    h = h.replace('pearl_csf_probe(7,powered,pause_ms,gpu)', 'pearl_csf_probe(8,powered,pause_ms,gpu)')
    h = h.replace('is("g6_success")', 'is("g7_success")')
    h = replace_once(h, 'assert(grid_submits==3&&grid_stores==416);', '''assert(grid_submits==3&&grid_stores==416);
        assert(clear_submits==3&&clear_pixels==5376);
        assert(strstr(text,"GPU G7 clear post-stop/full-flush PASS cases=3/3"));''')
    h = replace_once(h, 'if(is("g6_postflush_corrupt"))*(uint32_t *)model_dma(1,GRID_DATA)=0;',
                     'if(is("g7_postflush_corrupt"))*(uint32_t *)model_dma(1,CLEAR_DATA+256)=0;')
    h = replace_once(h, 'is("g6_mmu_fault")||is("g6_power_lost");', 'is("g6_mmu_fault")||is("g6_power_lost")||is("g7_mmu_fault")||is("g7_power_lost")||is("g7_cs_fault");')
    return h


class ClearTests(unittest.TestCase):
    def test_generator(self):
        spec = importlib.util.spec_from_file_location('clear_gen', ROOT/'build/prepare-pearl-clear.py')
        m = importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
        h, report = m.generate()
        self.assertEqual(h, (ROOT/'application/include/lk/pearl_clear.h').read_text())
        self.assertEqual(report['cs_bytes'], 152)

    def test_commands_pixels_guards_and_teardown(self):
        source = (ROOT/'devices/mediatek/xiaomi-pearl/xnu_csf.c').read_text()
        source = '\n'.join(l for l in source.splitlines() if not l.startswith('#include'))
        cases = ['g7_success','g7_no_fragment','g7_low_regs','g7_low_scoreboards','g7_missing_pixel','g7_wrong_color','g7_row_padding',
                 'g7_front_guard','g7_back_guard','g7_future_guard','g7_grid_corrupt','g7_timeout',
                 'g7_mmu_fault','g7_power_lost','g7_cs_fault','g7_fence_missing','g7_wrong_fence','g7_sync_error','g7_extract_stuck','g7_postflush_corrupt',
                 'g4_stop_stuck','g4_terminate_stuck','g4_detach_stuck','g5_off_stuck']
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp);(p/'clear.c').write_text(harness().replace('ACTUAL_SOURCE', source))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-g','-I'+str(ROOT/'application/include'),
                            str(p/'clear.c'),str(ROOT/'application/gpu/pearl_csf.c'),'-o',str(p/'clear')],check=True)
            for case in cases:
                with self.subTest(case=case):
                    r = subprocess.run([str(p/'clear'),case,str(FW)],capture_output=True,text=True,timeout=15)
                    self.assertEqual(r.returncode,0,r.stdout+r.stderr)


if __name__ == '__main__': unittest.main()
