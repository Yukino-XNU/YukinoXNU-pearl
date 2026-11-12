#!/usr/bin/env python3
"""Run the actual display observation code, including its first-frame gate."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class DisplayProbeTests(unittest.TestCase):
    def compile_run(self, directory, sources, includes=(), arguments=()):
        binary=Path(directory)/'probe'
        subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra',
            '-Werror','-g','-fsanitize=address,undefined',
            '-I'+str(ROOT/'application/include'),*['-I'+str(p) for p in includes],
            *[str(s) for s in sources],'-o',str(binary)],check=True)
        subprocess.run([str(binary),*arguments],check=True,timeout=20)

    def test_actual_snapshot_prerequisites_and_partial_failures(self):
        with tempfile.TemporaryDirectory() as d:
            self.compile_run(d,[ROOT/'application/display/pearl_display_probe.c',
                ROOT/'build/tests/pearl_display_probe_test.c'])

    def test_actual_first_graphics_gate_and_read_only_mapping(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)
            for name in ['libkern/libkern.h','pexpert/pexpert.h','pexpert/device_tree.h']:
                f=p/name;f.parent.mkdir(parents=True,exist_ok=True)
                f.write_text('#include "stubs.h"\n')
            (p/'stubs.h').write_text(r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
typedef uintptr_t vm_offset_t;typedef size_t vm_size_t;typedef void *DTEntry;
#define kSuccess 0
int PE_parse_boot_argn(const char *,void *,int);
int SecureDTLookupEntry(void *,const char *,DTEntry *);
int SecureDTGetProperty(DTEntry,const char *,const void **,unsigned *);
''')
            (p/'harness.c').write_text(r'''
#include "stubs.h"
#include <assert.h>
#include <stdlib.h>
#include <lk/xnu_console.h>
#include <lk/pearl_display_probe.h>
static int graphics,enabled,board,maps;
static uint32_t pages[24][1024],before[24][1024];
int yukino_console_graphics_active(void){return graphics;}
int yukino_console_framebuffer(struct lk_framebuffer *fb){
 *fb=(struct lk_framebuffer){.base=0xfe14f000,.size=4352ULL*2460,.width=1080,.height=2460,.stride=4352};return 0;}
int PE_parse_boot_argn(const char *name,void *v,int size){
 assert(!strcmp(name,"disp-probe") && size==4);memcpy(v,&enabled,4);return 1;}
int SecureDTLookupEntry(void *root,const char *path,DTEntry *entry){
 (void)root;assert(!strcmp(path,"/yukino-framebuffer"));*entry=(void *)1;return 0;}
int SecureDTGetProperty(DTEntry node,const char *name,const void **v,unsigned *size){
 assert(node==(void *)1 && !strcmp(name,"compatible"));
 *v=board?"mediatek,mt6895-inherited-display":"other";*size=(unsigned)strlen(*v)+1;return 0;}
vm_offset_t ml_io_map(vm_offset_t base,vm_size_t size){
 assert(size==4096 && !(base&4095) && maps<24);
 unsigned i=(unsigned)maps++;
 if(base==0x1c001000){pages[i][0xe64/4]=pages[i][0xe68/4]=pages[i][0xe6c/4]=0xc000000d;}
 memcpy(before[i],pages[i],4096);return (vm_offset_t)pages[i];}
int main(int argc,char **argv){assert(argc==2);int mode=atoi(argv[1]);enabled=mode==4?1:mode;board=mode!=4;
 /* Console phase never parses options, maps or consumes the once gate. */
 pearl_display_probe_present();assert(!maps);
 graphics=1;pearl_display_probe_present();
 int after=maps;assert((enabled==1 && board)?after==21:after==0);
 for(int i=0;i<after;++i)assert(!memcmp(before[i],pages[i],4096));
 /* Later frames cannot acquire more permanent mappings or repeat the probe. */
 pearl_display_probe_present();assert(maps==after);return 0;}
''')
            sources=[p/'harness.c',ROOT/'devices/mediatek/xiaomi-pearl/xnu_display.c',
                ROOT/'application/display/pearl_display_probe.c']
            self.compile_run(d,sources,[p],['1'])
            for mode in ['0','2','4']:
                subprocess.run([str(p/'probe'),mode],check=True,timeout=20,stdout=subprocess.DEVNULL)

if __name__=='__main__':unittest.main()
