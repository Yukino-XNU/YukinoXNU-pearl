#!/usr/bin/env python3
"""Verify the actual bounded user/kernel mapping query without touching data."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_gpu_readback import function

ROOT=Path(__file__).resolve().parents[2]

class CPUViewTests(unittest.TestCase):
    def test_actual_mapping_reference_ownership_bounds_and_translations(self):
        body=function((ROOT/'application/gpu/pearl_native.cpp').read_text(),'void MaliClient::cpuViewProbe(')
        for instruction,result,address,isuser in [('s1e0r','userPar','u','true'),('s1e1r','kernelPar','k','false')]:
            assembly=f'__asm__ volatile("at {instruction}, %1\\n\\tisb\\n\\tmrs %0, par_el1" : "=r"({result}) : "r"({address}) : "memory");'
            self.assertIn(assembly,body)
            body=body.replace(assembly,f'{result}=translation({address},{isuser});')
        harness=r'''
#include <cassert>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
using task_t=void*;constexpr unsigned PAGE_SHIFT=14;
constexpr unsigned kIOMapAnywhere=1,kIOMapReference=2;
static task_t running=(void*)1;static bool gPoisoned;static unsigned queries,releases,translations;
static std::string logtext;static bool user_fault,kernel_fault,wrong_pa;
static task_t current_task(){return running;}
static int diagnostic(const char *fmt,...){char text[512];va_list ap;va_start(ap,fmt);int n=vsnprintf(text,sizeof text,fmt,ap);va_end(ap);assert(n>=0&&n<int(sizeof text));logtext+=text;return n;}
static uint64_t translation(uint64_t address,bool user){
 ++translations;(void)address;if(user?user_fault:kernel_fault)return 1;
 return (user?0xff00000000000000ULL:0x4400000000000000ULL)|((wrong_pa&&user)?0x60000000ULL:0x50000000ULL);
}
struct Descriptor;
struct IOMemoryMap {
 task_t owner=(void*)1;Descriptor *md=nullptr;uint64_t address=0x100000000,length=65536;
 uint64_t getVirtualAddress(){return address;}uint64_t getLength(){return length;}
 task_t getAddressTask(){return owner;}Descriptor *getMemoryDescriptor(){return md;}
 unsigned getMapOptions(){return 0x401;}
 void release(){++releases;}
};
struct Descriptor {
 IOMemoryMap *view=nullptr;
 IOMemoryMap *createMappingInTask(task_t task,uint64_t addr,unsigned flags){
  assert(task==(void*)1 && !addr && flags==(kIOMapAnywhere|kIOMapReference));++queries;return view;}
};
struct Bo{bool host=false;Descriptor *md=nullptr;uint8_t *kva=(uint8_t*)0x40000000;uint64_t *pages=nullptr;uint64_t size=4096;};
struct MapRec{Bo *bo;uint64_t va;};struct Ctx{unsigned mapCount;MapRec *maps;};struct Group{Ctx *ctx;};
struct MaliClient {
 bool closed=false;char ownerName[17]="gpu-test";task_t ownerTask=(void*)1;unsigned cpuViewReports=0;
 void cpuViewProbe(Group &,const char *);
};
ACTUAL
static void reset(){queries=releases=translations=0;logtext.clear();user_fault=kernel_fault=wrong_pa=false;gPoisoned=false;running=(void*)1;}
int main(){
 uint64_t pages[16];for(auto &p:pages)p=0x50000000;
 Descriptor md;IOMemoryMap view;md.view=&view;view.md=&md;Bo bo;bo.md=&md;bo.pages=pages;
 MapRec records[80];for(auto &r:records)r={&bo,0x70000000};Ctx ctx{80,records};Group g{&ctx};MaliClient c;
 reset();c.cpuViewProbe(g,"before-submit");assert(queries==1&&releases==1&&translations==2);
 assert(logtext.find("scanned=64 mapped=1")!=std::string::npos && logtext.find("same-PA=1")!=std::string::npos);
 assert(logtext.find("EL0-PAR=ff")!=std::string::npos && logtext.find("EL1-PAR=44")!=std::string::npos);
 c.cpuViewProbe(g,"second");c.cpuViewProbe(g,"third");unsigned previous=queries;c.cpuViewProbe(g,"fourth");assert(queries==previous);
 for(unsigned gate=0;gate<5;++gate){reset();c=MaliClient{};Group gateGroup=g;
  if(gate==0)c.closed=true;if(gate==1)strcpy(c.ownerName,"other");if(gate==2)gPoisoned=true;if(gate==3)gateGroup.ctx=nullptr;if(gate==4)running=(void*)2;
  c.cpuViewProbe(gateGroup,"skip");assert(!queries&&!translations);}
 for(unsigned gate=0;gate<6;++gate){reset();c=MaliClient{};Bo changed=bo;
  if(gate==0)changed.host=true;if(gate==1)changed.md=nullptr;if(gate==2)changed.kva=nullptr;if(gate==3)changed.pages=nullptr;if(gate==4)changed.size=4095;if(gate==5)changed.size=65537;
  MapRec r{&changed,0};Ctx one{1,&r};Group group{&one};c.cpuViewProbe(group,"skipBO");assert(!queries&&!translations);}
 for(unsigned gate=0;gate<6;++gate){reset();c=MaliClient{};IOMemoryMap original=view;
  if(gate==0)view.owner=(void*)2;if(gate==1)view.md=nullptr;if(gate==2)view.address=0;if(gate==3)view.address=1ULL<<48;if(gate==4)view.length=4095;if(gate==5)view.address=(1ULL<<48)-4095;
  c.cpuViewProbe(g,"badview");assert(queries==64&&releases==64&&!translations);view=original;}
 reset();c=MaliClient{};md.view=nullptr;c.cpuViewProbe(g,"no-map");assert(queries==64&&!translations&&!releases);md.view=&view;
 for(unsigned fault=0;fault<3;++fault){reset();c=MaliClient{};user_fault=fault==0;kernel_fault=fault==1;wrong_pa=fault==2;c.cpuViewProbe(g,"par-fault");assert(logtext.find("same-PA=0")!=std::string::npos);}
 reset();c=MaliClient{};Bo many[10];Descriptor descriptors[10];IOMemoryMap views[10];MapRec maps[10];
 for(unsigned i=0;i<10;++i){many[i]=bo;many[i].md=&descriptors[i];descriptors[i].view=&views[i];views[i].md=&descriptors[i];maps[i]={&many[i],i};}
 Ctx manyctx{10,maps};Group manygroup{&manyctx};c.cpuViewProbe(manygroup,"cap");assert(queries==8&&releases==8&&translations==16);
 reset();c=MaliClient{};bo.size=65536;ctx.mapCount=1;c.cpuViewProbe(g,"four-pages");assert(queries==1&&translations==8&&releases==1);
 puts("GPU CPU views: reference-only, owned mapping, bounds, fault handling, deduplication and 3x64/8/4 limits PASS");
}
'''
        # Keep independent conditional test fixtures warning-free.
        harness=harness.replace(';if(', ';\n  if(')
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'probe.cpp').write_text(harness.replace('ACTUAL',body.replace('printf(', 'diagnostic(')))
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                '-g','-fsanitize=address,undefined',str(p/'probe.cpp'),'-o',str(p/'probe')],check=True)
            subprocess.run([str(p/'probe')],check=True,timeout=20)

if __name__=='__main__':unittest.main()
