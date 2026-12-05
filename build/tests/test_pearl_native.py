#!/usr/bin/env python3
"""Run production native allocation/teardown and GPUEB ownership code in host models."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from test_pearl_gpueb import HARNESS as GPUEB_HARNESS
from test_pearl_wifi_power import ROOT


def function(source, signature):
    a=source.index(signature);b=source.index('{',a)+1;depth=1
    while depth:
        depth+=(source[b]=='{')-(source[b]=='}');b+=1
    return source[a:b]


MODEL=r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
using IOOptionBits=unsigned;using IOByteCount=size_t;
constexpr unsigned kIODirectionInOut=1,kIOMemoryMapperNone=2,kIOMemoryPhysicallyContiguous=4,kIOMapInhibitCache=8,kIOReturnSuccess=0;
constexpr size_t PAGE_MASK=16383;constexpr unsigned PAGE_SHIFT=14;
constexpr unsigned kIOMapAnywhere=16,kIOMapWriteCombineCache=32;
void *kernel_task;
static bool fail_prepare,short_segment,fail_map,short_map,empty_map;
static unsigned releases,completes;static bool drained;
static std::set<unsigned> ppns;
struct IOMemoryMap {
 void *p;size_t size;
 uintptr_t getVirtualAddress(){return empty_map?0:reinterpret_cast<uintptr_t>(p);}
 size_t getLength(){return short_map?0:size;}
 void release(){delete this;}
};
struct IOBufferMemoryDescriptor {
 void *p,*backing;size_t size;
 static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *,IOOptionBits flags,size_t size,uint64_t){
  assert(!(flags&kIOMapInhibitCache));drained=false;
  assert(!(size&PAGE_MASK));auto *m=new IOBufferMemoryDescriptor;m->size=size;m->p=aligned_alloc(16384,size);m->backing=aligned_alloc(16384,size);memset(m->p,0xcc,size);memset(m->backing,0xdd,size);return m;
 }
 unsigned prepare(){return fail_prepare?1:0;}
 void release(){++releases;free(p);free(backing);delete this;}
 unsigned complete(){++completes;return 0;}
 uint64_t getPhysicalSegment(unsigned,IOByteCount *len,unsigned){*len=short_segment?size-1:size;return 0x50000000;}
 void *getBytesNoCopy(){return p;}
 IOMemoryMap *createMappingInTask(void *,unsigned,unsigned flags){assert(flags==(kIOMapAnywhere|kIOMapWriteCombineCache));return fail_map?nullptr:new IOMemoryMap{backing,size};}
};
struct Mem {IOBufferMemoryDescriptor *md;uint8_t *kva;uint64_t pa;size_t size;IOMemoryMap *mapping=nullptr;};
static void cpuDmaDrain(void *p,size_t size){assert(p&&size&&!(size&PAGE_MASK));drained=true;}
static void pmap_set_cache_attributes(unsigned pn,unsigned attr){assert(attr==6||attr==2);if(attr==6){assert(drained);ppns.insert(pn);}else ppns.erase(pn);}
ALLOCATE
static bool gPoisoned;
constexpr unsigned kNoSlot=~0U,kMaxQueues=4,kCsgStateMask=7,kCsgStateSuspend=2,kCsStateMask=7;
struct In {uint32_t req;};struct Out {uint32_t ack;};
struct SlotView {In *in;Out *out;};struct CsView {In *in;};
struct Context {unsigned residentGroups;};struct Hw {bool used;};struct Queue {Mem ring;};
struct Group {bool used,suspended;unsigned id,csg,queues;Context *ctx;Hw *hw;Queue q[4];Mem sync;};
static Group *gSlotGroup[8];static In input,cs_input[4];static Out output;
static std::string scenario;static unsigned writes,frees;
static bool slotView(unsigned,SlotView &s){s={&input,&output};return scenario!="bad_interface";}
static bool csView(const SlotView &,unsigned n,CsView &c){c.in=&cs_input[n];return true;}
static void ringGlobalDoorbell(unsigned){++writes;}
static void faultReport(){}
template<typename F>static bool waitUs(unsigned,F f){
 if(input.req==2){if(scenario!="suspend_fallback")output.ack=2;}
 else if(scenario!="terminate_timeout")output.ack=0;
 return f();
}
static void memFree(Mem &){++frees;}
STOP
RELEASE
DESTROY
int main(int argc,char **argv){
 assert(argc==2);scenario=argv[1];
 if(scenario=="pages"){
  for(size_t bytes:{size_t(1),size_t(4096),size_t(16384),size_t(16385)}){
   ppns.clear();Mem m={};assert(memAlloc(m,bytes));
   assert(m.size==((bytes+4095)&~size_t(4095))&&m.pa==0x50000000);
   assert(m.md->size==((bytes+16383)&~size_t(16383)));
   assert(ppns.size()==m.md->size/16384&&*ppns.begin()==(0x50000000U>>14));
   assert(m.kva==m.md->backing&&m.mapping);
   for(size_t i=0;i<m.md->size;++i){assert(!m.kva[i]);assert(static_cast<unsigned char *>(m.md->p)[i]==0xcc);}
   m.mapping->release();m.md->complete();m.md->release();
  }
  ppns.clear();fail_prepare=true;Mem m={};assert(!memAlloc(m,4096)&&ppns.empty());fail_prepare=false;
  short_segment=true;assert(!memAlloc(m,4096)&&ppns.empty());short_segment=false;
  fail_map=true;assert(!memAlloc(m,4096)&&ppns.empty());fail_map=false;
  short_map=true;assert(!memAlloc(m,4096)&&ppns.empty());short_map=false;
  empty_map=true;assert(!memAlloc(m,4096)&&ppns.empty());empty_map=false;
  assert(!memAlloc(m,0)&&!memAlloc(m,SIZE_MAX));return 0;
 }
 Context ctx{1};Hw hw{true};Group g={};g.used=true;g.csg=3;g.id=4;g.queues=3;g.ctx=&ctx;g.hw=&hw;gSlotGroup[3]=&g;output.ack=1;
 bool suspend=scenario=="suspend"||scenario=="suspend_fallback";
 groupStop(g,suspend);
 bool retained=scenario=="terminate_timeout"||scenario=="bad_interface";
 if(retained){assert(gPoisoned&&g.used&&g.csg==3&&ctx.residentGroups==1&&gSlotGroup[3]==&g);groupDestroy(&g);assert(!frees&&g.used&&hw.used);}
 else {assert(!gPoisoned&&g.csg==kNoSlot&&!ctx.residentGroups&&!gSlotGroup[3]);assert(g.suspended==(scenario=="suspend"));groupDestroy(&g);assert(frees==5&&!g.used&&!hw.used);}
 return 0;
}
'''


class NativeTests(unittest.TestCase):
    def test_file_backed_copy_uses_each_pool_mapping(self):
        source = (ROOT / 'application/gpu/pearl_native.cpp').read_text()
        copy = function(source, 'static IOByteCount copyFileBackedBo(')
        model = r'''
#include <cassert>
#include <cstdint>
#include <cstring>

using IOByteCount = size_t;
constexpr size_t kGranule = 0x200000;
constexpr size_t tailSize = 4096;
struct Bo { bool pooled; uint8_t *kva; size_t size; unsigned *poolIdx; unsigned poolCount; };
struct PoolGranule { uint8_t *kva; };
static struct { PoolGranule *g; } gBoPool;

struct IOMemoryDescriptor {
  unsigned calls = 0;
  bool shortSecondRead = false;

  IOByteCount readBytes(IOByteCount offset, void *destination, IOByteCount length) {
    assert(destination && length && length <= kGranule);
    assert(offset == calls * kGranule);
    memset(destination, static_cast<int>(++calls), length);
    return shortSecondRead && calls == 2 ? length - 1 : length;
  }
};

ACTUAL

int main() {
  static uint8_t first[kGranule], second[kGranule], third[kGranule];
  PoolGranule granules[] = {{second}, {third}, {first}};
  unsigned indices[] = {2, 0, 1};
  gBoPool.g = granules;
  Bo poolCopy{true, nullptr, 2 * kGranule + tailSize, indices, 3};
  IOMemoryDescriptor source;
  assert(copyFileBackedBo(source, poolCopy) == poolCopy.size && source.calls == 3);
  assert(first[0] == 1 && first[kGranule - 1] == 1);
  assert(second[0] == 2 && second[kGranule - 1] == 2);
  assert(third[0] == 3 && third[tailSize - 1] == 3 && third[tailSize] == 0);

  IOMemoryDescriptor shortSource{0, true};
  assert(copyFileBackedBo(shortSource, poolCopy) == 2 * kGranule - 1 && shortSource.calls == 2);
  granules[0].kva = nullptr;
  IOMemoryDescriptor missingSegment;
  assert(copyFileBackedBo(missingSegment, poolCopy) == kGranule && missingSegment.calls == 1);

  IOMemoryDescriptor ordinary;
  Bo flatCopy{false, first, tailSize, nullptr, 0};
  assert(copyFileBackedBo(ordinary, flatCopy) == tailSize && ordinary.calls == 1);
  flatCopy.kva = nullptr;
  assert(copyFileBackedBo(ordinary, flatCopy) == 0 && ordinary.calls == 1);
}
'''.replace('ACTUAL', copy)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'copy.cpp').write_text(model)
            subprocess.run([
                os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra',
                '-Werror', '-fsanitize=address,undefined', str(path / 'copy.cpp'),
                '-o', str(path / 'copy'),
            ], check=True)
            subprocess.run([str(path / 'copy')], check=True, timeout=15)

    def test_explicit_dma_cache_lines(self):
        src=(ROOT/'application/gpu/pearl_native.cpp').read_text()
        body=function(src,'void cpuDmaDrain(void *address, size_t size)')
        body=body.replace('__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));','ctr = testCtr;')
        body=body.replace('__asm__ volatile("dsb sy" ::: "memory");','++barriers;')
        body=body.replace('__asm__ volatile("dc civac, %0" :: "r"(at) : "memory");','lines.push_back(at);')
        model=r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <vector>
static uint64_t testCtr;static unsigned barriers;static std::vector<uintptr_t> lines;
ACTUAL
int main(){
 for(unsigned shift:{3U,4U,5U,6U})for(size_t offset:{0U,1U,31U,63U})for(size_t size:{0U,1U,63U,64U,65U,16384U,32768U}){
  lines.clear();barriers=0;testCtr=uint64_t(shift)<<16;
  uintptr_t addr=0x10000+offset,line=uintptr_t(4)<<shift;
  cpuDmaDrain(reinterpret_cast<void *>(addr),size);
  if(!size){assert(lines.empty()&&!barriers);continue;}
  assert(barriers==2&&lines.front()==(addr&~(line-1)));
  assert(lines.back()<addr+size&&lines.back()+line>=addr+size);
  for(size_t n=1;n<lines.size();++n)assert(lines[n]==lines[n-1]+line);
 }
}
'''.replace('ACTUAL',body)
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'cache.cpp').write_text(model)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'cache.cpp'),'-o',str(p/'cache')],check=True)
            subprocess.run([str(p/'cache')],check=True,timeout=15)

    def test_cpu_pages_and_uncertain_stop_quarantine(self):
        src=(ROOT/'application/gpu/pearl_native.cpp').read_text()
        alloc=function(src,'bool memAlloc(Mem &m, size_t size)')
        alloc=re.sub(r'__asm__ volatile\(.*?\);','',alloc,flags=re.S)
        code=MODEL.replace('ALLOCATE',alloc).replace('STOP',re.sub(r'__asm__ volatile\(.*?\);','',function(src,'void groupStop(Group &g, bool suspend = false)'),flags=re.S))
        code=code.replace('RELEASE',function(src,'void groupRelease(Group &g)')).replace('DESTROY',function(src,'void groupDestroy(Group *g)'))
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'native.cpp').write_text(code)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g',str(p/'native.cpp'),'-o',str(p/'native')],check=True)
            for case in ['pages','terminate','suspend','suspend_fallback','terminate_timeout','bad_interface']:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'native'),case],capture_output=True,text=True,timeout=15);self.assertEqual(r.returncode,0,r.stdout+r.stderr)

    def test_gpu_extent_guards_and_page_table_publication(self):
        src=(ROOT/'application/gpu/pearl_native.cpp').read_text()
        model=(ROOT/'build/tests/pearl_native_mmu_test.cpp').read_text()
        signatures={'ALLOCATE':'bool memAlloc(Mem &m, size_t size)','VM_INIT':'bool vmInit(Vm &vm, size_t pages)',
                    'TABLE_KVA':'uint8_t *tableKva(Vm &vm, uint64_t pa)','PT_NEW':'uint64_t *ptNew(Vm &vm, uint64_t *pa)',
                    'PT_MAP':'bool ptMap(Vm &vm, uint64_t va, uint64_t pa, uint64_t leaf)',
                    'VM_MAP':'bool vmMap(Vm &vm, uint64_t va, const Mem &mem, uint64_t leaf)',
                    'CTX_BIND':'bool ctxBind(Ctx &c, uint64_t va, const Mem &m, uint64_t leaf)',
                    'KERNEL_VA':'uint64_t ctxKernelVa(Ctx &c, size_t size)',
                    'AS_ENABLE':'bool asEnable(unsigned as, uint64_t transtab)','AS_FLUSH':'bool asFlushAll(unsigned as)'}
        for token,signature in signatures.items():
            body=function(src,signature)
            body=re.sub(r'__asm__ volatile\(.*?\);','publishTables();' if token in ['AS_ENABLE','AS_FLUSH'] else '',body,flags=re.S)
            model=model.replace(token,body)
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'mmu.cpp').write_text(model)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g',str(p/'mmu.cpp'),'-o',str(p/'mmu')],check=True)
            subprocess.run([str(p/'mmu')],check=True,timeout=15)

    def test_real_fragment_abi_alignment_and_validation(self):
        src=(ROOT/'application/gpu/pearl_native.cpp').read_text()
        body=re.sub(r'__asm__ volatile\(.*?\);','',function(src,'bool m3c()'),flags=re.S)
        model=(ROOT/'build/tests/pearl_native_fragment_test.cpp').read_text().replace('ACTUAL_FRAGMENT',body)
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'fragment.cpp').write_text(model)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g','-I'+str(ROOT/'application/include'),str(p/'fragment.cpp'),'-o',str(p/'fragment')],check=True)
            for case in ['success','pixel','padding','future','marker','error','sync_guard','timeout']:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'fragment'),case],capture_output=True,text=True,timeout=15)
                    self.assertEqual(r.returncode,0,r.stdout+r.stderr)

    def test_cache_restore_uses_cpu_page_numbers(self):
        src=(ROOT/'application/gpu/pearl_native.cpp').read_text()
        model=r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <set>
constexpr unsigned PAGE_SHIFT=14;
static bool gPoisoned;static unsigned gBoLive,completed,released;
static std::set<unsigned> restored;
static void pmap_set_cache_attributes(unsigned pn,unsigned attr){assert(attr==2);assert(restored.insert(pn).second);}
struct Descriptor {int complete(){++completed;return 0;}void release(){++released;}};
struct View {unsigned *count;void release(){++*count;}};
struct Mem {Descriptor *md;uint8_t *kva;uint64_t pa;size_t size;View *mapping=nullptr;};
struct Bo {bool pooled;unsigned poolCount,*poolIdx;Descriptor *host,*md;uint64_t *pages;size_t size;};
struct Pool {struct Granule {unsigned used;} *g;unsigned inUse;} gBoPool;
#define IODeleteData(ptr,type,count) delete[] (ptr)
#define IODelete(ptr,type,count) delete (ptr)
ACTUAL_MEM_FREE
ACTUAL_BO_FREE
int main(){
 Descriptor d;unsigned unmaps=0;View view{&unmaps};Mem m={&d,nullptr,0x50000000,32768,&view};memFree(m);
 assert(unmaps==1&&!m.mapping);
 assert(restored==std::set<unsigned>({0x50000000U>>14,0x50004000U>>14}));
 assert(!m.md&&!m.kva&&!m.size&&completed==1&&released==1);
 restored.clear();Bo *b=new Bo{};b->size=32768;b->pages=new uint64_t[8];b->md=&d;
 for(unsigned n=0;n<8;++n)b->pages[n]=0x60000000ULL+n*4096;
 gBoLive=1;boFree(b);assert(!gBoLive&&completed==2&&released==2);
 assert(restored==std::set<unsigned>({0x60000000U>>14,0x60004000U>>14}));
 gPoisoned=true;restored.clear();m={&d,nullptr,0x70000000,16384,&view};memFree(m);assert(unmaps==1&&m.mapping==&view);
 assert(restored.empty()&&m.md==&d&&completed==2&&released==2);
}
'''
        for token,signature in [('ACTUAL_MEM_FREE','void memFree(Mem &m)'),('ACTUAL_BO_FREE','void boFree(Bo *bo)')]:
            body=re.sub(r'__asm__ volatile\(.*?\);','',function(src,signature),flags=re.S)
            model=model.replace(token,body)
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'restore.cpp').write_text(model)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g',str(p/'restore.cpp'),'-o',str(p/'restore')],check=True)
            subprocess.run([str(p/'restore')],check=True,timeout=15)

    def test_verified_firmware_plan_trace_fixups(self):
        src=(ROOT/'application/gpu/pearl_native.cpp').read_text()
        loader=re.sub(r'__asm__ volatile\(.*?\);','',function(src,'bool loadFirmware()'),flags=re.S)
        model=r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
extern "C" {
#include <lk/pearl_csf.h>
}
struct Mem {void *md;uint8_t *kva;uint64_t pa;size_t size;};
struct Vm {Mem pool;size_t used;};
struct Section {uint32_t flags,vaStart,vaEnd;Mem mem;};
constexpr unsigned kMaxSections=16,kSharedVa=0x04000000;
static Vm gMcuVm;static Section gSections[16];static unsigned gSectionCount;static Section *gShared;
static unsigned char *pool;static std::vector<unsigned char> firmware;static pearl_csf_plan baseline;
static std::string scenario;
static int pearl_csf_native_plan(pearl_csf_plan *out){
 int ok=pearl_csf_prepare(out,firmware.data(),firmware.size(),pool,0x50000000,PEARL_CSF_POOL_BYTES);
 baseline=*out;
 if(scenario=="missing_trace")out->traces=0;
 if(scenario=="oversize")out->used=out->bytes+1;
 if(scenario=="wrong_root")out->root+=4096;
 if(scenario=="failed_prepare")return 0;
 return ok;
}
LOADER
static uint32_t le(const unsigned char *p){uint32_t v;memcpy(&v,p,4);return v;}
int main(int argc,char **argv){
 assert(argc==3);scenario=argv[1];std::ifstream f(argv[2],std::ios::binary);firmware=std::vector<unsigned char>(std::istreambuf_iterator<char>(f),{});
 pool=static_cast<unsigned char *>(aligned_alloc(16384,PEARL_CSF_POOL_BYTES));assert(pool);memset(pool,0,PEARL_CSF_POOL_BYTES);
 bool ok=loadFirmware();
 if(scenario!="success"){assert(!ok&&!gShared);free(pool);return 0;}
 assert(ok&&baseline.traces==5&&gSectionCount==baseline.regions&&gShared);
 assert(gMcuVm.pool.kva==pool&&!gMcuVm.pool.md&&gMcuVm.pool.pa==baseline.root&&gMcuVm.pool.size==PEARL_CSF_POOL_BYTES);
 assert(gMcuVm.used==baseline.used);
 for(unsigned i=0;i<baseline.regions;++i){assert(gSections[i].mem.kva==pool+baseline.region[i].offset);assert(!gSections[i].mem.md);}
 unsigned traces=0,cursor=0x04100000;
 for(unsigned at=20;at<le(firmware.data()+16);){
  unsigned header=le(firmware.data()+at),size=(header>>8)&255;
  if((header&255)==3){
   const unsigned char *e=firmware.data()+at+4;
   const unsigned expected[]={16384,cursor+16384,cursor+16448,cursor};
   for(unsigned i=0;i<4;++i){auto p=static_cast<unsigned char *>(pearl_csf_address(&baseline,le(e+4+i*4),4,0));assert(p&&le(p)==expected[i]);}
   for(unsigned i=0;i<(le(e+24)+31)/32;++i){auto p=static_cast<unsigned char *>(pearl_csf_address(&baseline,le(e+20)+i*4,4,0));assert(p&&!le(p));}
   cursor+=32768;++traces;
  }
  at+=size;
 }
 assert(traces==5);free(pool);return 0;
}
'''.replace('LOADER',loader)
        fw=ROOT/'out/pearl/firmware/mali_csffw.bin'
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'loader.cpp').write_text(model)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-fsanitize=address,undefined','-g','-I'+str(ROOT/'application/include'),'-c',str(ROOT/'application/gpu/pearl_csf.c'),'-o',str(p/'csf.o')],check=True)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g','-I'+str(ROOT/'application/include'),str(p/'loader.cpp'),str(p/'csf.o'),'-o',str(p/'loader')],check=True)
            for case in ['success','missing_trace','oversize','wrong_root','failed_prepare']:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'loader'),case,str(fw)],capture_output=True,text=True,timeout=15);self.assertEqual(r.returncode,0,r.stdout+r.stderr)

    def test_gpueb_native_context_survives_worker_return(self):
        source = (ROOT / 'devices/mediatek/xiaomi-pearl/xnu_gpueb.c').read_text()
        source = '\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
        with tempfile.TemporaryDirectory() as directory:
            fixture = Path(directory) / 'eb.c'
            binary = Path(directory) / 'eb'
            fixture.write_text(GPUEB_HARNESS.replace('/* actual probe */', source))
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined', '-g',
                            '-I' + str(ROOT / 'application/include'), str(fixture), '-o', str(binary)],
                           check=True)
            for case in ['g8_active', 'g8_skip', 'g8_retained']:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case], capture_output=True, text=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__=='__main__':unittest.main()
