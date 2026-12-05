#!/usr/bin/env python3
"""Exercise the real CPU lock and GPU completion hook before cache handover."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from test_pearl_presentation_fence import function as gpu_function

ROOT = Path(__file__).resolve().parents[2]


def function(source, name):
    found = re.search(r'(?:static\s+)?(?:IOReturn|YukinoSurface\s*\*)\s*' +
                      re.escape(name) + r'\([^;{}]*\)\s*\{', source)
    if not found:
        raise AssertionError(name)
    end = found.end()
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[found.start():end]


MODEL = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cerrno>
#include <cstdio>
#define __unused __attribute__((unused))
using IOReturn=int;using SInt32=int32_t;using vm_offset_t=uintptr_t;using user_addr_t=uintptr_t;
enum {kIOReturnSuccess=0,kIOReturnNotFound=1,kIOReturnBadArgument=2,kIOReturnCannotLock=3};
struct IOLock {unsigned depth=0;};
static IOLock lock;
static void IOLockLock(IOLock *l){assert(!l->depth);++l->depth;}
static void IOLockUnlock(IOLock *l){assert(l->depth==1);--l->depth;}
struct YukinoSurface {
 uint64_t maliSeq=0;unsigned refs=1,id=42,allocSize=4096;uint32_t seed=7;
 void retain(){++refs;}void release(){assert(refs>1);--refs;}
 uintptr_t kernelAddress(){return 0x10000;}
};
struct YukinoSurfaceRef {YukinoSurface *surface;bool detached=false;};
struct OSArray {
 YukinoSurfaceRef *ref;unsigned getCount(){return 1;}
 void *getObject(unsigned i){assert(!i);return ref;}
};
struct IOSurfaceRootUserClient {
 IOLock *fLock;OSArray *fRefs;IOReturn trapLock(void *,void *,void *,void *,void *,void *);
};
static uint32_t *yukino_surface_seed(YukinoSurface *s){return &s->seed;}
static int OSIncrementAtomic(volatile SInt32 *v){return __atomic_fetch_add(v,1,__ATOMIC_RELAXED);}
static unsigned flushes,seedCopies,polls,completeAfter;
static bool copyFault,gpuUp=true;static uint64_t clockNow;
static int copyout_atomic32(uint32_t value,user_addr_t to){++seedCopies;if(copyFault)return 1;*(uint32_t *)to=value;return 0;}
static void FlushPoC_DcacheRegion(vm_offset_t,size_t){++flushes;}
[[maybe_unused]] static void IOLog(const char *,...){}
[[maybe_unused]] static uint32_t yukino_surface_lock_sync_logged;
static constexpr uint64_t PANTHOR_WAIT_CAP_NS=5000000000ULL;
static uint64_t panthor_now_ns(){return clockNow++;}
static bool pearl_mali610_ready(){return gpuUp;}
static void delay(unsigned n){clockNow+=n*1000ULL;}
static void IODelay(unsigned n){clockNow+=n*1000ULL;}
static uint64_t round_page_64(uint64_t n){return (n+4095)&~4095ULL;}
static void pearl_mali610_flush_dcache(void *,size_t){assert(false);}
static int pearl_mali610_queue_poll(uint32_t group,uint32_t queue,uint64_t seq,bool *done){
 assert(!lock.depth&&group==2&&queue==3&&seq==42);
 ++polls;*done=completeAfter&&polls>=completeAfter;return 0;
}
CONSTANTS
FUNCTIONS
int main(){
 YukinoSurface surface;YukinoSurfaceRef ref{&surface};OSArray refs{&ref};
 IOSurfaceRootUserClient client{&lock,&refs};
 auto reset=[&](){
  surface.maliSeq=(2ULL<<56)|(3ULL<<48)|42;surface.refs=1;surface.seed=7;
  ref.detached=false;flushes=seedCopies=polls=completeAfter=0;
  copyFault=false;gpuUp=true;clockNow=0;
 };
 uint32_t seed=0xdeadbeef;
 auto call=[&](unsigned id,unsigned options){return client.trapLock((void *)(uintptr_t)id,(void *)(uintptr_t)options,&seed,nullptr,nullptr,nullptr);};
 reset();
 assert(call(42,kIOSurfaceLockAvoidSync)==kIOReturnCannotLock);
 assert(polls==1&&!flushes&&!seedCopies&&seed==0xdeadbeef&&surface.refs==1&&surface.maliSeq);
 reset();completeAfter=3;
 assert(call(42,kIOSurfaceLockReadOnly)==kIOReturnSuccess);
 assert(polls==3&&flushes==1&&seedCopies==1&&seed==7&&surface.refs==1&&!surface.maliSeq);
 reset();
 assert(call(42,0)==kIOReturnCannotLock);
 assert(clockNow>=YUKINO_SURFACE_LOCK_WAIT_MS*1000000ULL&&clockNow<501000000ULL);
 assert(!flushes&&!seedCopies&&surface.refs==1&&surface.maliSeq);
 reset();gpuUp=false;
 assert(call(42,0)==kIOReturnCannotLock&&!flushes&&!seedCopies&&surface.refs==1);
 reset();surface.maliSeq=0;gpuUp=false;
 assert(call(42,kIOSurfaceLockAvoidSync)==kIOReturnSuccess);
 assert(!polls&&flushes==1&&seedCopies==1&&surface.refs==1);
 reset();completeAfter=1;copyFault=true;
 assert(call(42,0)==kIOReturnBadArgument&&flushes==1&&surface.refs==1);
 reset();
 assert(call(99,0)==kIOReturnNotFound&&!flushes&&!polls&&surface.refs==1);
 ref.detached=true;
 assert(call(42,0)==kIOReturnNotFound&&!flushes&&!polls&&surface.refs==1);
 puts("IOSurface CPU lock: real GPU wait, nonblocking refusal, bounded timeout, no cache/seed handover on failure, retained lifetime PASS");
}
'''


def program(source):
    gpu = (ROOT / 'devices/mediatek/xiaomi-pearl/pearl_gpu/pearl.mali610.cpp').read_text()
    constants = '\n'.join(line for line in source.splitlines()
                          if line.startswith(('#define kIOSurfaceLockReadOnly ',
                                              '#define kIOSurfaceLockAvoidSync ',
                                              '#define YUKINO_SURFACE_LOCK_WAIT_MS ')))
    functions = '\n'.join((function(source, 'yukino_surface_seed_out'),
                            function(source, 'yukino_surface_held'),
                            gpu_function(gpu, 'panthor_surface_drawn'),
                            'extern "C" ' + gpu_function(gpu, 'pearl_surface_gpu_drawn'),
                            function(source, 'IOSurfaceRootUserClient::trapLock')))
    return MODEL.replace('CONSTANTS', constants).replace('FUNCTIONS', functions)


class SurfaceLockTests(unittest.TestCase):
    def test_actual_lock_waits_before_cpu_cache_and_seed_handover(self):
        source = (ROOT / 'application/xnu/kernel_surface.cpp').read_text()
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'lock.cpp').write_text(program(source))
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-Wall',
                            '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
                            str(path / 'lock.cpp'), '-o', str(path / 'lock')], check=True)
            subprocess.run([str(path / 'lock')], check=True, timeout=20)


if __name__ == '__main__':
    unittest.main()
