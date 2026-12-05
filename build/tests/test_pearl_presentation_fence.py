#!/usr/bin/env python3
"""Check real CSF fence publication across IOSurface adapters and presentation."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]


def function(source,name):
    found=re.search(r'(?:static\s+)?(?:void|bool|uint64_t\s*\*)\s*'+re.escape(name)+r'\(',source)
    if not found: raise AssertionError(name)
    end=source.index('{',found.start())+1;depth=1
    while depth:
        depth+=(source[end]=='{')-(source[end]=='}');end+=1
    return source[found.start():end]


MODEL=r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cerrno>
#include <array>
static constexpr uint64_t PANTHOR_WAIT_CAP_NS=5000000000ULL;
static constexpr unsigned PANTHOR_MAX_BOS=4,YUKINO_FB_LAYERS=4;
static bool gpuUp=true,done;static int error;static unsigned polls,flushes;
static uint64_t clockNow,*replaceSequence;static bool replaceOnPoll;
static uint64_t panthor_now_ns(){return clockNow++;}
static bool pearl_mali610_ready(){return gpuUp;}
static void delay(unsigned n){clockNow+=n*1000ULL;}
static void IODelay(unsigned n){clockNow+=n*1000ULL;}
static uint64_t round_page_64(uint64_t n){return (n+4095)&~4095ULL;}
static void pearl_mali610_flush_dcache(void *,size_t){++flushes;}
static int pearl_mali610_queue_poll(uint32_t,uint32_t,uint64_t,bool *out){
    ++polls;*out=done;if(replaceOnPoll){replaceOnPoll=false;*replaceSequence+=1;done=false;}return error;
}
static uint64_t panthor_pack_surface_seq(uint32_t g,uint32_t q,uint64_t s){return uint64_t(g)<<56|uint64_t(q)<<48|s;}
extern "C" bool pearl_surface_gpu_drawn(uint64_t *,uint64_t);
struct YukinoSurface {uint64_t maliSeq=0;bool gpuReady(){return pearl_surface_gpu_drawn(&maliSeq,0);}};
struct MiniIOSurface {YukinoSurface *yukino=nullptr;uint64_t maliSeq=0;void *kpixels=nullptr;struct{uint32_t allocSize=0;}info;uint64_t *gpuSequence();};
struct panthor_bo {bool imported=true;void *memory=(void *)1;MiniIOSurface *surface=nullptr;};
struct PearlMali610UserClient {
    panthor_bo objects[4];panthor_bo *fBos=objects;bool fSurfaceBoOverflow=false;
    uint32_t fSurfaceBoCount=2,fSurfaceBoHandles[4]={0,1};
    panthor_bo *bo(unsigned n){return n<4?&objects[n]:nullptr;}
    void tagImportedSurfacesPostSubmitLocked(uint32_t,uint32_t,uint64_t);
};
template<class T,unsigned N> using YukinoFrameRefs=std::array<T *,N>;
FUNCTIONS
int main(){
    YukinoSurface surface,other;MiniIOSurface a,b,native;
    a.yukino=b.yukino=&surface;
    assert(a.gpuSequence()==b.gpuSequence()&&a.gpuSequence()==&surface.maliSeq);
    assert(native.gpuSequence()==&native.maliSeq);
    PearlMali610UserClient client;client.objects[0].surface=&a;client.objects[1].surface=&native;
    auto seq=panthor_pack_surface_seq(2,1,42);
    client.tagImportedSurfacesPostSubmitLocked(2,1,42);
    assert(surface.maliSeq==seq&&*b.gpuSequence()==seq&&native.maliSeq==seq);
    YukinoFrameRefs<YukinoSurface,4> frame{&surface,nullptr,&other,nullptr};
    // A GPU still writing must not allow its frame to be copied or cleared.
    done=false;polls=0;assert(!yukino_frame_gpu_ready(frame));
    assert(polls==1&&surface.maliSeq==seq&&!flushes);
    done=true;assert(yukino_frame_gpu_ready(frame));assert(surface.maliSeq==0);
    // Completion of an older generation cannot erase a newly published job.
    surface.maliSeq=seq;replaceSequence=&surface.maliSeq;replaceOnPoll=true;done=true;
    assert(!surface.gpuReady()&&surface.maliSeq==seq+1);
    done=true;assert(surface.gpuReady()&&!surface.maliSeq);
    // No producer and CPU-only surfaces are ready; failed GPU work is not.
    gpuUp=false;assert(other.gpuReady());surface.maliSeq=seq;assert(!surface.gpuReady());
    gpuUp=true;error=EIO;assert(!surface.gpuReady()&&surface.maliSeq==seq);
    error=0;done=false;uint64_t before=clockNow;
    assert(!panthor_surface_drawn(&surface.maliSeq,nullptr,0,1));
    assert(clockNow-before>=1000000ULL&&clockNow-before<1100000ULL);
    // Overflow list still writes into the common underlying surface.
    client.fSurfaceBoOverflow=true;client.objects[2].surface=&b;
    client.tagImportedSurfacesPostSubmitLocked(3,2,99);
    assert(surface.maliSeq==panthor_pack_surface_seq(3,2,99));
    return 0;
}
'''


class PresentationFenceTests(unittest.TestCase):
    def test_shared_producer_completion_before_cpu_copy(self):
        base=ROOT/'devices/mediatek/xiaomi-pearl/pearl_gpu'
        gpu=(base/'pearl.mali610.cpp').read_text()
        iosurface=(base/'pearl_iosurface.cpp').read_text()
        fb=(ROOT/'application/xnu/kernel_framebuffer.cpp').read_text()
        present=fb[fb.index('AppleCLCD::present('):fb.index('void AppleCLCD::presentFired')]
        self.assertLess(present.index('yukino_frame_gpu_ready(frame)'),present.index('FlushPoC_DcacheRegion'))
        functions='\n'.join((function(iosurface,'MiniIOSurface::gpuSequence'),
            function(gpu,'panthor_surface_drawn'),
            'extern "C" '+function(gpu,'pearl_surface_gpu_drawn'),
            function(gpu,'PearlMali610UserClient::tagImportedSurfacesPostSubmitLocked'),
            function(fb,'yukino_frame_gpu_ready')))
        with tempfile.TemporaryDirectory() as directory:
            p=Path(directory);(p/'test.cpp').write_text(MODEL.replace('FUNCTIONS',functions))
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True,timeout=10)


if __name__=='__main__':unittest.main()
