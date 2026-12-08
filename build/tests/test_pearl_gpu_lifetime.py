#!/usr/bin/env python3
"""Exercise production GPU unmap ordering and waits racing with group teardown."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_pearl_native import function

ROOT = Path(__file__).resolve().parents[2]

UNMAP_MODEL = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>
using IOReturn=int;
constexpr int kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnNoMemory=2,
 kIOReturnNotFound=3,kIOReturnTimeout=4;
struct Bo { unsigned refs;bool freed=false; };
struct MapRec { uint64_t va,size,boOffset;Bo *bo; };
struct Vm { std::map<uint64_t,Bo *> pages; };
struct Ctx { MapRec *maps=nullptr;unsigned mapCount=0,mapCap=0;uint64_t userVaRange=0x100000;Vm pt; };
static std::map<uint64_t,Bo *> hardware;
static std::vector<unsigned> events;
static bool fail_alloc,fail_flush;
template<class T> T *alloc(unsigned n) { return fail_alloc?nullptr:new T[n]{}; }
#define IONewZero(T,N) alloc<T>(N)
#define IODelete(P,T,N) delete[] P
static void boRelease(Bo *bo) {
 events.push_back(3);assert(bo->refs);
 if (!--bo->refs) {
  for (const auto &p:hardware) assert(p.second!=bo);
  bo->freed=true;
 }
}
static void vmUnmap(Vm &pt,uint64_t va,uint64_t size) {
 events.push_back(1);
 for(uint64_t p=va;p<va+size;p+=4096)pt.pages.erase(p);
}
static bool ctxFlush(Ctx &c) {
 events.push_back(2);
 if(fail_flush)return false;
 hardware=c.pt.pages;return true;
}
ACTUAL_RESERVE
ACTUAL_ADD
ACTUAL_UNMAP
static void attach(Ctx &c,uint64_t va,uint64_t size,Bo &bo) {
 assert(mapAdd(c,va,size,0,&bo));
 for(uint64_t p=va;p<va+size;p+=4096)c.pt.pages[p]=&bo;
 hardware=c.pt.pages;
}
static void reset(Ctx &c) {
 delete[] c.maps;c.maps=nullptr;c.mapCount=c.mapCap=0;c.pt.pages.clear();
 hardware.clear();events.clear();fail_alloc=fail_flush=false;
}
int main() {
 Ctx c;
 // A VM mapping is the last reference after the user destroyed the handle.
 Bo a{0};attach(c,0x10000,0x3000,a);events.clear();
 assert(ctxUnmap(c,0x10000,0x3000)==kIOReturnSuccess);
 assert(a.freed&&c.mapCount==0&&hardware.empty());
 assert((events==std::vector<unsigned>{1,2,3}));reset(c);
 // Two disjoint mappings can retain the same object; both retire before free.
 Bo b{0};attach(c,0x10000,0x1000,b);attach(c,0x12000,0x1000,b);events.clear();
 assert(ctxUnmap(c,0x10000,0x3000)==kIOReturnSuccess&&b.freed);
 assert((events==std::vector<unsigned>{1,2,3,3}));reset(c);
 // Failed TLB flush retains the original map and its last BO reference.
 Bo d{0};attach(c,0x10000,0x1000,d);events.clear();fail_flush=true;
 assert(ctxUnmap(c,0x10000,0x1000)==kIOReturnTimeout);
 assert(d.refs==1&&!d.freed&&c.mapCount==1&&hardware.size()==1);
 assert((events==std::vector<unsigned>{1,2}));fail_flush=false;
 assert(ctxUnmap(c,0x10000,0x1000)==kIOReturnSuccess&&d.freed);reset(c);
 // A middle removal needs a second record, even when the table is full.
 Bo e{0};c.maps=new MapRec[1]{};c.mapCap=1;attach(c,0x10000,0x5000,e);
 events.clear();fail_alloc=true;
 assert(ctxUnmap(c,0x11000,0x1000)==kIOReturnNoMemory);
 assert(events.empty()&&c.mapCount==1&&c.maps[0].size==0x5000&&e.refs==1);
 assert(hardware.size()==5);fail_alloc=false;
 assert(ctxUnmap(c,0x11000,0x1000)==kIOReturnSuccess);
 assert(c.mapCount==2&&e.refs==2&&!e.freed&&hardware.size()==4);
 assert(c.maps[0].va==0x10000&&c.maps[0].size==0x1000);
 assert(c.maps[1].va==0x12000&&c.maps[1].size==0x3000&&c.maps[1].boOffset==0x2000);
 assert(ctxUnmap(c,0x10000,0x5000)==kIOReturnSuccess&&e.freed);reset(c);
 Bo f{0};attach(c,0x10000,0x2000,f);events.clear();
 assert(ctxUnmap(c,0x10001,0x1000)==kIOReturnBadArgument&&events.empty());
 assert(ctxUnmap(c,0x30000,0x1000)==kIOReturnNotFound&&events.empty());
 assert(ctxUnmap(c,0x10000,0x2000)==kIOReturnSuccess&&f.freed);reset(c);
 puts("PASS: last BO reference survives until PTE retirement and TLB flush; split allocation/flush failures preserve references");
}
'''

FENCE_MODEL = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
using IOReturn=int;
constexpr int kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnNotAttached=2;
struct Mem { uint8_t *kva; };
struct Group { bool used;uint64_t serial;unsigned queues;Mem sync; };
struct mali_fence_wait_in { unsigned group,queue;uint64_t seqno,timeout_us; };
struct mali_fence_wait_out { uint64_t done_seqno;unsigned signaled,pad; };
class MaliClient {
 public:
 bool closed=false;Group group{};
 Group *groupFor(unsigned id){return id==1&&group.used?&group:nullptr;}
 IOReturn fenceWait(const mali_fence_wait_in &,mali_fence_wait_out *);
};
static MaliClient *active;
static int gLock,action;
static bool locked;
static unsigned sleeps,scans;
static void IOLockLock(int){assert(!locked);locked=true;}
static void IOLockUnlock(int){
 assert(locked);locked=false;
 // Teardown immediately after the first sample recreates the old dangling pointer.
 if(action>=1&&action<=3){
  free(active->group.sync.kva);active->group.sync.kva=nullptr;
  active->group.used=false;
  if(action==2)active->closed=true;
  if(action==3){
   active->group.used=true;++active->group.serial;
   active->group.sync.kva=static_cast<uint8_t *>(calloc(1,64));
   *reinterpret_cast<uint64_t *>(active->group.sync.kva)=99;
  }
  action=0;
 }
}
static void IODelay(unsigned){assert(!locked);++sleeps;if(action==4){*reinterpret_cast<uint64_t *>(active->group.sync.kva)=7;action=0;}}
static void IOSleep(unsigned){IODelay(0);}
static void gpuFaultScan(const char *){assert(locked);++scans;}
ACTUAL_FENCE
int main(int argc,char **argv) {
 assert(argc==2);action=atoi(argv[1]);int scenario=action;
 MaliClient c;active=&c;c.group={true,123,1,{static_cast<uint8_t *>(calloc(1,64))}};
 mali_fence_wait_in in={1,0,7,1000};mali_fence_wait_out out{};
 if(scenario==5){*reinterpret_cast<uint64_t *>(c.group.sync.kva)=7;action=0;in.timeout_us=0;}
 if(scenario==6){action=0;in.queue=1;}
 IOReturn r=c.fenceWait(in,&out);
 if(scenario>=1&&scenario<=3)assert(r==kIOReturnNotAttached&&!out.signaled);
 else if(scenario==6)assert(r==kIOReturnBadArgument&&!sleeps);
 else {
  assert(r==kIOReturnSuccess);
  if(scenario==4||scenario==5)assert(out.signaled&&out.done_seqno==7&&!scans);
  else assert(!out.signaled&&!out.done_seqno&&scans==1);
 }
 assert(!locked);free(c.group.sync.kva);
 puts("PASS: fence snapshot stays safe across group destruction, client close, ID reuse, completion and timeout");
}
'''

DISPATCH_MODEL = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
using IOReturn=int;
constexpr int kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnNotAttached=2,kIOReturnNotReady=3;
enum { MALI_DEV_QUERY=0,MALI_BO_DESTROY=4,MALI_GROUP_DESTROY=7,MALI_GROUP_SUBMIT=8,
 MALI_FENCE_WAIT=9,MALI_LOG=13,MALI_GOP=14,MALI_SELECTOR_COUNT=15 };
struct IOExternalMethodArguments { const void *structureInput;uint32_t structureInputSize;void *structureOutput;uint32_t structureOutputSize; };
struct IOExternalMethodDispatch {};struct OSObject {};
struct mali_gop_in { int x; };union mali_gop_out { int x; };
struct mali_fence_wait_in { int x; };struct mali_fence_wait_out { int x; };
static int gLock,scenario;static bool locked,gPoisoned;
static unsigned calls,sleeps,stats,polls;
class MaliClient {
 public:
 bool closed=false;
 IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *);
 void armTilerPoll(){assert(locked);++polls;}
 IOReturn gopCall(const mali_gop_in &,mali_gop_out *,uint32_t *){return kIOReturnSuccess;}
 IOReturn fenceWait(const mali_fence_wait_in &,mali_fence_wait_out *out){out->x=0;return kIOReturnSuccess;}
 IOReturn dispatch(uint32_t,const uint8_t *,uint32_t,uint8_t *,uint32_t,uint32_t *){
  assert(locked);++calls;
  if(gPoisoned)return kIOReturnNotReady;
  return scenario==0&&calls==4?kIOReturnSuccess:kIOReturnNotReady;
 }
};
static MaliClient *active;
static uint64_t cntvct(){return 0;}
static void IOLockLock(int){assert(!locked);locked=true;}
static void IOLockUnlock(int){assert(locked);locked=false;}
static void IOSleep(unsigned n){assert(!locked&&n==1);++sleeps;if(scenario==7)active->closed=true;}
static void gpuFaultScan(const char *){assert(locked);if(scenario==2)gPoisoned=true;}
static void gpuStallScan(){assert(locked);}
static void callStatRecord(uint32_t,uint64_t,uint64_t,uint64_t){assert(!locked);++stats;}
ACTUAL_DISPATCH
int main(int argc,char **argv){
 assert(argc==2);scenario=atoi(argv[1]);MaliClient c;active=&c;
 int input=0,output=0;IOExternalMethodArguments a{&input,sizeof input,&output,sizeof output};
 unsigned selector=MALI_GROUP_SUBMIT;
 if(scenario==1)gPoisoned=true;
 if(scenario==3)selector=MALI_DEV_QUERY;
 if(scenario==4)selector=MALI_BO_DESTROY;
 if(scenario==5)c.closed=true;
 IOReturn r=c.externalMethod(selector,&a,nullptr,nullptr,nullptr);
 if(scenario==0)assert(r==kIOReturnSuccess&&calls==4&&sleeps==3);
 else if(scenario==5)assert(r==kIOReturnNotAttached&&!calls&&!sleeps);
 else if(scenario==6)assert(r==kIOReturnNotReady&&calls==10001&&sleeps==10000);
 else if(scenario==7)assert(r==kIOReturnNotAttached&&calls==1&&sleeps==1);
 else assert(r==kIOReturnNotReady&&calls==1&&!sleeps);
 assert(!locked&&stats==1&&polls==(scenario==0?1U:0U));
 puts("PASS: only a live GROUP_SUBMIT retries slot pressure; poison/discovery/cleanup fail promptly, closure/bound remain safe");
}
'''


class GpuLifetimeTests(unittest.TestCase):
    def run_model(self, code, cases=((),)):
        with tempfile.TemporaryDirectory() as directory:
            p = Path(directory)
            (p / 'lifetime.cpp').write_text(code)
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-O2',
                            '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            str(p / 'lifetime.cpp'), '-o', str(p / 'lifetime')], check=True)
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(p / 'lifetime'), *case], capture_output=True,
                                            text=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_unmap_retires_hardware_before_last_reference(self):
        source = (ROOT / 'application/gpu/pearl_native.cpp').read_text()
        code = UNMAP_MODEL.replace('ACTUAL_RESERVE', function(source, 'bool mapReserve('))
        code = code.replace('ACTUAL_ADD', function(source, 'bool mapAdd('))
        code = code.replace('ACTUAL_UNMAP', function(source, 'IOReturn ctxUnmap('))
        self.run_model(code)

    def test_wait_racing_with_teardown_and_group_reuse(self):
        source = (ROOT / 'application/gpu/pearl_native.cpp').read_text()
        code = FENCE_MODEL.replace('ACTUAL_FENCE', function(source, 'IOReturn MaliClient::fenceWait('))
        self.run_model(code, tuple((str(i),) for i in range(7)))

    def test_permanent_fault_does_not_retry_discovery_or_cleanup(self):
        source = (ROOT / 'application/gpu/pearl_native.cpp').read_text()
        code = DISPATCH_MODEL.replace('ACTUAL_DISPATCH', function(source, 'IOReturn MaliClient::externalMethod('))
        self.run_model(code, tuple((str(i),) for i in range(8)))


if __name__ == '__main__':
    unittest.main()
