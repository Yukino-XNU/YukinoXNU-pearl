#!/usr/bin/env python3
"""Run the real G610 CSF loader against a bounded DMA/MMIO firmware model."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
FW = ROOT / "out/pearl/firmware/mali_csffw.bin"

HARNESS = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <lk/pearl_csf.h>
#include <lk/pearl_compute.h>
#include <lk/pearl_clear.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef void *DTEntry;
#define kSuccess 0
#define NSEC_PER_MSEC 1
static int SecureDTLookupEntry(DTEntry,const char *,DTEntry *);
static int SecureDTGetProperty(DTEntry,const char *,const void **,unsigned *);
static uint64_t mach_absolute_time(void);
static void clock_interval_to_deadline(unsigned,unsigned,uint64_t *);
static void model_tick(void);
static int test_printf(const char *,...);
#define printf test_printf
#define __atomic_thread_fence(order) model_tick()
ACTUAL_SOURCE
#undef printf

static const char *scenario;
static unsigned char *firmware,*pool;
static uint32_t gpu[4096],doorbell[1024];
static uint64_t handoff_data[]={1,0x51000000,258048,0x52000000,PEARL_CSF_POOL_BYTES,0x59f1a1219975509dULL};
static uint64_t owner_data[]={0x50000000,0x4000000},usable_data[]={0x60000000,0x10000000};
static uint64_t ticks;
static unsigned maps,waits,l2_on,l2_off,as_updates,boots,pings,stops,flushes,writes;
static int power=1,running;
static char text[12000];
static unsigned text_used;
static int is(const char *s){return !strcmp(s,scenario);}
static int test_printf(const char *fmt,...){
    va_list ap;va_start(ap,fmt);
    int n=vsnprintf(text+text_used,sizeof(text)-text_used,fmt,ap);va_end(ap);
    assert(n>=0&&(unsigned)n<sizeof(text)-text_used);text_used+=(unsigned)n;return n;
}
static int SecureDTLookupEntry(DTEntry parent,const char *path,DTEntry *out){
    assert(!parent);
    if(!strcmp(path,"/yukino-gpu")){*out=(void *)1;return is("missing")?-1:0;}
    assert(!strcmp(path,"/yukino-memory"));*out=(void *)2;return 0;
}
static int SecureDTGetProperty(DTEntry node,const char *name,const void **out,unsigned *size){
    if(node==(void *)1&&!strcmp(name,"csf-handoff")){
        *out=handoff_data;*size=is("truncated")?40:sizeof(handoff_data);
    }else if(node==(void *)1&&!strcmp(name,"owner-image")){
        *out=owner_data;*size=sizeof(owner_data);
    }else{
        assert(node==(void *)2&&!strcmp(name,"usable-ranges"));
        *out=usable_data;*size=sizeof(usable_data);
    }return 0;
}
vm_offset_t ml_io_map_wcomb(vm_offset_t pa,vm_size_t size){
    ++maps;
    if(pa==handoff_data[1]){assert(size==258048);return is("fw_map")?0:(uintptr_t)firmware;}
    assert(pa==handoff_data[3]&&size==PEARL_CSF_POOL_BYTES);
    return is("pool_map")?0:(uintptr_t)pool;
}
vm_offset_t ml_io_map(vm_offset_t pa,vm_size_t size){
    ++maps;assert(power);
    if(pa==0x13000000){assert(size==0x4000);return is("gpu_map")?0:(uintptr_t)gpu;}
    assert(pa==0x13080000&&size==0x1000);return is("doorbell_map")?0:(uintptr_t)doorbell;
}
static uint64_t mach_absolute_time(void){return ticks;}
static void clock_interval_to_deadline(unsigned n,unsigned scale,uint64_t *out){assert(scale==1);*out=ticks+n;}
static int powered(void *cookie){assert(cookie==gpu);return power;}
static void pause_ms(void *cookie){assert(cookie==gpu&&++waits<10000);if(!is("frozen_clock"))++ticks;model_tick();}
static uint64_t read64(unsigned off){return (uint64_t)gpu[(off+4)/4]<<32|gpu[off/4];}
static void *dma(uint32_t va){
    uint64_t pa=read64(0x2400);
    for(unsigned level=0;level<4;++level){
        assert(pa>=handoff_data[3]&&pa+4096<=handoff_data[3]+PEARL_CSF_POOL_BYTES&&!(pa&4095));
        uint64_t *table=(void *)(pool+pa-handoff_data[3]);
        uint64_t entry=table[((uint64_t)va>>(39-level*9))&511];
        assert((entry&3)==3);pa=entry&0x000000fffffff000ULL;
    }
    assert(pa>=handoff_data[3]&&pa+4096<=handoff_data[3]+PEARL_CSF_POOL_BYTES);
    return pool+pa-handoff_data[3]+(va&4095);
}
static void model_tick(void){
    if(!power)return;
    if(gpu[0x24/4]){gpu[0x20/4]&=~gpu[0x24/4];gpu[0x24/4]=0;++writes;}
    if(gpu[0x1004/4]){gpu[0x1000/4]&=~gpu[0x1004/4];gpu[0x1004/4]=0;++writes;}
    if(gpu[0x2004/4]){gpu[0x2000/4]&=~gpu[0x2004/4];gpu[0x2004/4]=0;++writes;}
    if(gpu[0x1a0/4]){
        assert(!boots);++l2_on;++writes;gpu[0x1a0/4]=0;
        if(!is("l2_timeout"))gpu[0x160/4]=1;
    }
    if(gpu[0x1e0/4]){
        assert(!running);++l2_off;++writes;gpu[0x1e0/4]=0;
        if(!is("l2_off_stuck"))gpu[0x160/4]=0;
    }
    if(gpu[0x2418/4]){
        ++as_updates;++writes;gpu[0x2418/4]=0;
        gpu[0x2000/4]|=1U<<16; /* CSF AS0 request completion, not bus fault. */
        if(read64(0x2400)){
            assert(gpu[0x160/4]==1&&!running);
            if(is("as_busy"))gpu[0x2428/4]=1;
            if(is("as_readback"))gpu[0x2430/4]^=0x100;
        }else assert(!running);
    }
    if(gpu[0x700/4]==2&&!boots){
        ++boots;++writes;running=1;gpu[0x704/4]=1;
        uint32_t *h=dma(0x04000000);
        h[0]=is("bad_caps")?0:0x1000001;h[2]=0x04020000;h[3]=is("bad_iface")?0xfffff000:0x04021000;h[4]=1;h[5]=128;
        uint32_t *g=dma(0x04001000);g[5]=is("bad_group")?33:1;g[6]=16;
        if(!is("boot_timeout")&&!is("frozen_clock"))gpu[0x1000/4]|=0x80000000U;
        if(is("mmu_fault")){gpu[0x2000/4]=1;gpu[0x241c/4]=0xc0;gpu[0x2420/4]=0x1000000;}
        if(is("mcu_fatal"))gpu[0x704/4]=3;
        if(is("power_lost")){power=0;return;}
    }
    if(doorbell[0]){
        assert(running&&power);++pings;++writes;doorbell[0]=0;
        uint32_t *in=dma(0x04020000),*out=dma(0x04021000);
        assert(in[1]&0x100);
        if(!is("ping1_timeout")&&!(is("ping2_timeout")&&pings==2)){
            out[0]=(out[0]&~0x100U)|(in[0]&0x100U);gpu[0x1000/4]|=0x80000000U;
        }
    }
    if(running&&gpu[0x700/4]==0){
        if(!is("stop_stuck")){running=0;gpu[0x704/4]=0;++stops;}
    }
    if(gpu[0x30/4]){
        assert(gpu[0x30/4]==0x23304&&!running);++flushes;++writes;gpu[0x30/4]=0;
        if(!is("flush_timeout"))gpu[0x20/4]|=1<<17;
    }
}
int main(int argc,char **argv){
    assert(argc==3);scenario=argv[1];
    FILE *f=fopen(argv[2],"rb");assert(f);
    firmware=aligned_alloc(16384,262144);pool=aligned_alloc(16384,PEARL_CSF_POOL_BYTES);assert(firmware&&pool);
    assert(fread(firmware,1,258048,f)==258048);fclose(f);memset(pool,0,PEARL_CSF_POOL_BYTES);
    gpu[0]=0xa8670004;gpu[0x14/4]=0x2830;gpu[0x18/4]=255;gpu[0x304/4]=31;
    gpu[0x28/4]=0x12340000;gpu[0x1008/4]=5;gpu[0x2008/4]=5;
    gpu[0x2408/4]=0x44332211;gpu[0x240c/4]=0x88776655;
    if(is("wrong_version"))handoff_data[0]=2;
    if(is("bad_size"))handoff_data[4]-=16384;
    if(is("unaligned"))handoff_data[3]+=4;
    if(is("overlap"))handoff_data[3]=handoff_data[1];
    if(is("usable_overlap"))usable_data[0]=handoff_data[3];
    if(is("owner_overflow"))owner_data[1]=UINT64_MAX;
    if(is("bad_hash"))firmware[8192]^=1;
    if(is("dirty"))pool[4096]=1;
    if(is("off"))power=0;
    if(is("wrong_gpu"))gpu[0]=0xa8670005;
    if(is("owned_as"))gpu[0x2400/4]=0x70000000;
    if(is("owned_mcu"))gpu[0x704/4]=1;
    if(is("stale_irq"))gpu[0x1000/4]=1;
    int result=pearl_csf_probe(4,powered,pause_ms,gpu);
    int retain=is("power_lost")||is("stop_stuck")||is("flush_timeout")||is("l2_off_stuck")||is("as_busy");
    assert(result==(is("success")?1:retain?-1:0));
    if(is("success")){
        assert(boots==1&&pings==2&&stops==1&&flushes==1&&l2_on==1&&l2_off==1&&as_updates==2);
        assert(!running&&!read64(0x2400)&&gpu[0x2430/4]==0x41000001);
        assert(gpu[0x28/4]==0x12340000&&gpu[0x1008/4]==5&&gpu[0x2008/4]==5);
        assert(read64(0x2408)==0x8877665544332211ULL);
        assert(strstr(text,"two PINGs PASS")&&strstr(text,"cleanup MCU=disabled"));
    }
    if(!strcmp(scenario,"ping2_timeout"))assert(pings==2&&!running);
    if(is("stop_stuck"))assert(running&&!flushes&&read64(0x2400)&&!l2_off);
    if(is("flush_timeout"))assert(!running&&read64(0x2400)&&!l2_off);
    if(is("power_lost"))assert(boots==1&&!stops&&!flushes&&!l2_off);
    if(is("missing")||is("truncated")||is("wrong_version")||is("bad_size")||is("unaligned")||
       is("overlap")||is("usable_overlap")||is("owner_overflow")||is("off"))assert(!maps&&!writes);
    if(!boots)assert(!pings);
    if(!retain){assert(!running);if(l2_on)assert(l2_off==1);}
    free(pool);free(firmware);return 0;
}
'''


class CsfRuntimeTests(unittest.TestCase):
    def test_actual_boot_ping_cleanup_and_fault_paths(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu_csf.c").read_text()
        source = "\n".join(line for line in source.splitlines() if not line.startswith("#include"))
        cases = ("success", "missing", "truncated", "wrong_version", "bad_size", "unaligned",
                 "overlap", "usable_overlap", "owner_overflow", "bad_hash", "dirty", "off",
                 "fw_map", "pool_map", "gpu_map", "doorbell_map", "wrong_gpu", "owned_as",
                 "owned_mcu", "stale_irq", "l2_timeout", "as_busy", "as_readback", "boot_timeout",
                 "bad_caps", "bad_iface", "bad_group", "mmu_fault", "mcu_fatal", "power_lost",
                 "ping1_timeout", "ping2_timeout", "stop_stuck", "flush_timeout", "l2_off_stuck",
                 "frozen_clock")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            fixture = path / "probe.c"
            fixture.write_text(HARNESS.replace("ACTUAL_SOURCE", source))
            binary = path / "probe"
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-g", "-I" + str(ROOT / "application/include"),
                            str(fixture), str(ROOT / "application/gpu/pearl_csf.c"), "-o", str(binary)], check=True)
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(binary), case, str(FW)], capture_output=True, text=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
