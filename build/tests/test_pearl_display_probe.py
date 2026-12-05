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
        with tempfile.TemporaryDirectory(dir=ROOT/'out/pearl') as d:
            self.compile_run(d,[ROOT/'application/display/pearl_display_probe.c',
                ROOT/'build/tests/pearl_display_probe_test.c'])

    def test_actual_first_graphics_gate_and_read_only_mapping(self):
        with tempfile.TemporaryDirectory(dir=ROOT/'out/pearl') as d:
            p=Path(d)
            for name in ['libkern/libkern.h','pexpert/pexpert.h','pexpert/device_tree.h',
                         'kern/clock.h','kern/thread_call.h','mach/mach_time.h']:
                f=p/name;f.parent.mkdir(parents=True,exist_ok=True)
                f.write_text('#include "stubs.h"\n')
            (p/'stubs.h').write_text(r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
typedef uintptr_t vm_offset_t;typedef size_t vm_size_t;typedef void *DTEntry;
#define __unused __attribute__((unused))
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(void *,void *);
typedef struct FakeCall *thread_call_t;
enum {THREAD_CALL_PRIORITY_USER=2,THREAD_CALL_OPTIONS_ONCE=1};
thread_call_t thread_call_allocate_with_options(thread_call_func_t,void *,int,unsigned);
int thread_call_enter_delayed(thread_call_t,uint64_t);
void clock_interval_to_deadline(uint32_t,uint32_t,uint64_t *);
uint64_t mach_absolute_time(void);
void absolutetime_to_nanoseconds(uint64_t,uint64_t *);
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
static int graphics,enabled,board,maps,allocations,callbacks,allocation_fail;
static int scan_mode;
static uint32_t *dsi_page,*right_rdma_page;
extern int pearl_display_scanout_blank(void);
static uint64_t clock_now;
struct FakeCall {thread_call_func_t function;void *param;uint64_t deadline;int pending;};
static struct FakeCall call;
thread_call_t thread_call_allocate_with_options(thread_call_func_t f,void *p,int pri,unsigned options){
 assert(pri==THREAD_CALL_PRIORITY_USER && options==THREAD_CALL_OPTIONS_ONCE);
 ++allocations;if(allocation_fail)return NULL;call.function=f;call.param=p;return &call;}
int thread_call_enter_delayed(thread_call_t c,uint64_t deadline){
 assert(c==&call && !c->pending && deadline>clock_now);c->deadline=deadline;c->pending=1;return 0;}
void clock_interval_to_deadline(uint32_t interval,uint32_t scale,uint64_t *d){
 assert(scale==1000 && (interval==1000 || interval==1000000));*d=clock_now+interval;}
uint64_t mach_absolute_time(void){return clock_now++;}
void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=t*1000;}
static uint32_t pages[24][1024],before[24][1024];
int yukino_console_graphics_active(void){return graphics;}
int yukino_console_framebuffer(struct lk_framebuffer *fb){
 *fb=(struct lk_framebuffer){.base=0xfe14f000,.size=4352ULL*2460,.width=1080,.height=2460,.stride=4352};return 0;}
int PE_parse_boot_argn(const char *name,void *v,int size){
 assert(size==4);
 if(!strcmp(name,"panel-hz") || !strcmp(name,"phz"))return 0;
 assert(!strcmp(name,"disp-probe"));memcpy(v,&enabled,4);return 1;}
int SecureDTLookupEntry(void *root,const char *path,DTEntry *entry){
 (void)root;assert(!strcmp(path,"/yukino-framebuffer"));*entry=(void *)1;return 0;}
int SecureDTGetProperty(DTEntry node,const char *name,const void **v,unsigned *size){
 assert(node==(void *)1 && !strcmp(name,"compatible"));
 *v=board?"mediatek,mt6895-inherited-display":"other";*size=(unsigned)strlen(*v)+1;return 0;}
vm_offset_t ml_io_map(vm_offset_t base,vm_size_t size){
 assert(size==4096 && !(base&4095) && maps<24);
 unsigned i=(unsigned)maps++;
 if(base==0x1c001000){pages[i][0xe64/4]=pages[i][0xe68/4]=pages[i][0xe6c/4]=0xc000000d;}
 if(scan_mode && base==0x14017000){
  dsi_page=pages[i];dsi_page[0x10/4]=2;dsi_page[0x14/4]=1;
  dsi_page[0x20/4]=8;dsi_page[0x24/4]=12;dsi_page[0x58/4]=972;
  dsi_page[0x10/4]=0x01000000;
  dsi_page[0x28/4]=1330;dsi_page[0x2c/4]=2460;
 }
 if(scan_mode && (base==0x14004000 || base==0x14404000)){
  pages[i][0xc/4]=1;pages[i][0x244/4]=2460U<<16;
 }
 if(scan_mode && (base==0x14006000 || base==0x14406000)){
  pages[i][0x10/4]=0x101;pages[i][0x124/4]=pages[i][0x12c/4]=2460;
  if(base==0x14406000) right_rdma_page=pages[i];
 }
 memcpy(before[i],pages[i],4096);return (vm_offset_t)pages[i];}
int main(int argc,char **argv){assert(argc==2);int mode=atoi(argv[1]);enabled=(mode==4 || mode==5)?1:mode;board=mode!=4;allocation_fail=mode==5;
 if(mode==6){
  scan_mode=1;
  assert(pearl_display_scanout_blank()==1);
  assert(dsi_page && right_rdma_page);
  right_rdma_page[0x12c/4]=2459;
  assert(pearl_display_scanout_blank()==0);
  right_rdma_page[0x12c/4]=2461;
  assert(pearl_display_scanout_blank()==-1);
  right_rdma_page[0x12c/4]=2460;
  dsi_page[0x28/4]=60;
  assert(pearl_display_scanout_blank()==1);
  dsi_page[0x58/4]=380;
  assert(pearl_display_scanout_blank()==1);
  dsi_page[0x28/4]=1330;
  assert(pearl_display_scanout_blank()==-1);
  dsi_page[0x28/4]=60;
  dsi_page[0x58/4]=973;
  assert(pearl_display_scanout_blank()==-1);
  return 0;
 }
 /* With the refresh experiment disabled, console output never maps or consumes the once gate. */
 pearl_display_probe_present();assert(!maps);
 graphics=1;pearl_display_probe_present();
 int after=maps;assert((enabled==1 && board)?after==21:after==0);
 assert((enabled==1 && board)?allocations==1:allocations==0);
 /* Work is deferred to the independent callback, never executed by present. */
 assert(!callbacks);
 while(call.pending){call.pending=0;clock_now=call.deadline;
  call.function(call.param,NULL);assert(++callbacks<=48);}
 assert((enabled==1 && board && !allocation_fail)?callbacks==48:callbacks==0);
 assert(maps==after);
 for(int i=0;i<after;++i)assert(!memcmp(before[i],pages[i],4096));
 /* Later frames cannot acquire more permanent mappings or repeat the probe. */
 pearl_display_probe_present();assert(maps==after);return 0;}
''')
            sources=[p/'harness.c',ROOT/'devices/mediatek/xiaomi-pearl/xnu_display.c',
                ROOT/'application/display/pearl_display_probe.c',
                ROOT/'application/display/pearl_display_flip.c']
            self.compile_run(d,sources,[p],['1'])
            for mode in ['0','2','4','5','6']:
                subprocess.run([str(p/'probe'),mode],check=True,timeout=20,stdout=subprocess.DEVNULL)

if __name__=='__main__':unittest.main()
