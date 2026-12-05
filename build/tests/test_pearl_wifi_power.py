#!/usr/bin/env python3
"""Execute the production CONN cycle with an AO-only MMIO ownership model."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HARNESS = '#include "'+str(ROOT/'application/include/lk/pearl_wifi_checkpoint.h')+'"\n'+r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef void *DTEntry;
#define kSuccess 0
#define NSEC_PER_MSEC 1
static int PE_parse_boot_argn(const char *,void *,unsigned);
static int SecureDTLookupEntry(DTEntry,const char *,DTEntry *);
static int SecureDTGetProperty(DTEntry,const char *,const void **,unsigned *);
static uint64_t mach_absolute_time(void);
static void clock_interval_to_deadline(unsigned,unsigned,uint64_t *);
static void model_tick(void);
static int test_printf(const char *,...);
void pearl_wifi_progress_mark(unsigned operation,unsigned address){(void)operation;(void)address;}
int pearl_usb_log_checkpoint(void);
int pearl_usb_log_checkpoint_line(const char *);
#define printf test_printf
#define pearl_wifi_log test_printf
#define __atomic_thread_fence(order) model_tick()
#define yukino_pmif_open test_pmif_open
#define yukino_pmif_read test_pmif_read
#define yukino_pmif_update test_pmif_update
static int test_pmif_open(uint64_t base,uint64_t size){(void)base;(void)size;return -1;}
static int test_pmif_read(unsigned slave,unsigned address,unsigned char *value){(void)slave;(void)address;*value=0;return -1;}
static int test_pmif_update(unsigned slave,unsigned address,unsigned mask,unsigned value){(void)slave;(void)address;(void)mask;(void)value;return -1;}
ACTUAL_SOURCE
#undef printf
static const char *scenario;
static uint32_t spm[1024],infra[1024],top[1024];
static uint64_t ticks;
int pearl_bluetooth_probe(void *owner,int (*gate)(void *)){(void)owner;(void)gate;assert(0);return -1;}
static unsigned maps,writes,on,off,clocks,waits;
static unsigned requests_staged[3];
static int was_requested,ever_on,closing;
static char text[12000];static unsigned used;
static int is(const char *s){return !strcmp(s,scenario);}
int pearl_usb_log_checkpoint(void){return is("checkpoint_rejected")?-1:0;}
int pearl_usb_log_checkpoint_line(const char *line){assert(strstr(line,"WiFi W4"));return pearl_usb_log_checkpoint();}
static unsigned stage_calls;
int pearl_wifi_start_rom(void *arg,int (*ready)(void *)){
    assert(ready(arg));return 1;
}
static unsigned hif_calls;
int pearl_wifi_start_rom_hif(void *arg,int (*ready)(void *)){
    ++hif_calls;return pearl_wifi_start_rom(arg,ready);
}
int pearl_wifi_stage_firmware(void *arg,int (*ready)(void *)){
    assert(ready(arg));++stage_calls;return !is("stage_rejected");
}
int pearl_wifi_start_rom_hif_owned(void *arg,int (*ready)(void *)){return pearl_wifi_start_rom_hif(arg,ready);}
int pearl_wifi_start_rom_n9(void *arg,int (*ready)(void *)){return pearl_wifi_start_rom(arg,ready);}
int pearl_wifi_start_rom_ring(void *arg,int (*ready)(void *)){return pearl_wifi_start_rom(arg,ready);}
int pearl_wifi_start_rom_scan(void *arg,int (*ready)(void *)){return pearl_wifi_start_rom(arg,ready);}
int pearl_wifi_start_rom_live(void *arg,int (*ready)(void *)){return pearl_wifi_start_rom(arg,ready);}
static int deferred(void){return is("recorded_clock_deferred")||is("deferred_primary_timeout");}
static int test_printf(const char *f,...){va_list ap;va_start(ap,f);int n=vsnprintf(text+used,sizeof(text)-used,f,ap);va_end(ap);assert(n>=0&&(unsigned)n<sizeof(text)-used);used+=n;return n;}
static int PE_parse_boot_argn(const char *n,void *v,unsigned z){
    assert(z==sizeof(int));
    if(!strcmp(n,"wfadie")){*(int *)v=0;return 1;}
    assert(!strcmp(n,"yukino-wifi-probe"));*(int *)v=is("disabled")?1:2;return !is("missing_arg");
}
static int SecureDTLookupEntry(DTEntry p,const char *n,DTEntry *o){assert(!p&&!strcmp(n,"/wlan"));*o=(void *)1;return is("missing_node")?-1:0;}
static int SecureDTGetProperty(DTEntry n,const char *key,const void **v,unsigned *z){
    static char compatible[]="xiaomi,pearl-soc7-wifi";
    static uint64_t banks[]={0x18000000,0x700000,0x10001000,4096,0x10005000,4096,0x1c001000,4096,0x1c007000,4096};
    assert(n==(void *)1);
    if(!strcmp(key,"compatible")){*v=compatible;*z=is("bad_compatible_size")?3:sizeof(compatible);if(is("foreign"))compatible[0]='z';return 0;}
    assert(!strcmp(key,"registers"));*v=banks;*z=is("bad_banks_size")?8:sizeof(banks);
    if(is("bad_spm"))banks[6]+=4096;if(is("bad_infra"))banks[2]+=4096;return 0;
}
vm_offset_t ml_io_map(vm_offset_t pa,vm_size_t n){
    ++maps;assert(n==4096);
    /* No 0x18xxxxxx mapping or access is legal, even on successful power-on. */
    if(pa==0x1c001000)return is("map_spm")?0:(uintptr_t)spm;
    if(pa==0x10001000)return is("map_infra")?0:(uintptr_t)infra;
    assert(pa==0x10000000);return is("map_top")?0:(uintptr_t)top;
}
static uint64_t mach_absolute_time(void){return ticks;}
static void clock_interval_to_deadline(unsigned n,unsigned s,uint64_t *o){assert(n==50&&s==1);*o=ticks+n;}
void delay(int us){assert(us>0&&us<=5000&&++waits<10000);ticks+=(us+999)/1000;model_tick();}
static void model_tick(void){
    if(spm[0]>>16){assert((spm[0]>>16)==0xb16);++writes;spm[0]&=0xffff;if(is("enable_timeout"))spm[0]&=~1U;}
    uint32_t ctrl=spm[0xe04/4];
    if(ctrl==UINT32_MAX)return;
    if((ctrl&4)&&!was_requested){
        assert(requests_staged[0]==3&&requests_staged[1]==(1U<<12)&&requests_staged[2]==(1U<<8));
        ++on;was_requested=1;
    }
    if(!(ctrl&12)&&was_requested){++off;was_requested=0;}
    if((ctrl&0x1f)==0xd){assert((ctrl&0xc0000000)==0xc0000000U);ever_on=1;}
    if(ever_on&&(ctrl&2))closing=1;
    uint32_t ack=((ctrl&4)&&!is("primary_timeout")&&!is("deferred_primary_timeout")?1U<<30:0)|((ctrl&8)&&!is("secondary_timeout")?1U<<31:0);
    if(is("off_timeout")&&ever_on&&!(ctrl&12))ack=0xc0000000U;
    spm[0xe04/4]=(ctrl&~0xc0000000U)|ack;
    if(deferred()&&ever_on&&(infra[0xc90/4]&1))infra[0xc9c/4]|=1;
    const unsigned bank[]={0xc90,0xc50,0xc40},mask[]={3,1U<<12,1U<<8};
    for(unsigned i=0;i<3;++i){
        if(infra[(bank[i]+4)/4]){
            uint32_t set=infra[(bank[i]+4)/4];assert(!(set&~mask[i]));++writes;
            requests_staged[i]|=set;infra[bank[i]/4]|=set;infra[(bank[i]+4)/4]=0;
            uint32_t acknowledged=set;
            if(deferred()&&!ever_on&&i==0)acknowledged&=~1U;
            if(!(is("cleanup_protect_timeout")&&ever_on)&&!(is("powered_protect_timeout")&&i==0))infra[(bank[i]+12)/4]|=acknowledged;
        }
        if(infra[(bank[i]+8)/4]){
            assert((spm[0xe04/4]&0xc000001fU)==0xc000000dU);
            uint32_t clear=infra[(bank[i]+8)/4];assert(!(clear&~mask[i]));++writes;
            infra[bank[i]/4]&=~clear;infra[(bank[i]+8)/4]=0;
            if(is("conn2ap_tx_request_stuck")&&i==0&&(clear&2))infra[bank[i]/4]|=2;
            if(is("conn2ap_rx_request_stuck")&&i==2)infra[bank[i]/4]|=clear;
            if(!(is("release_mcu_timeout")&&i==0)&&!(is("release_infra1_timeout")&&i==1)&&!(is("conn2ap_rx_rdy_sticky")&&i==2)&&
               !(is("conn2ap_tx_rdy_sticky")&&i==0&&(clear&2))&&
               !(is("conn2ap_both_rdy_sticky")&&((i==0&&(clear&2))||i==2)))infra[(bank[i]+12)/4]&=~clear;
        }
    }
    if(top[0x158/4]){assert(top[0x158/4]==15);++writes;top[0x150/4]&=~15U;top[0x158/4]=0;}
    if(top[0x154/4]){assert(!(top[0x154/4]&~15U));++writes;top[0x150/4]|=top[0x154/4];top[0x154/4]=0;}
    if(top[0xc/4]){
        assert(top[0xc/4]==(1U<<18));top[0xc/4]=0;++clocks;++writes;
        if(is("clock_timeout")&&!closing)top[0x150/4]=(top[0x150/4]&~15U)|7;
        if(is("clock_restore_timeout")&&closing)top[0x150/4]=(top[0x150/4]&~15U)|6;
    }
    if(is("zero_en")||is("recorded_baseline")){
        infra[0xc90/4]=infra[0xc50/4]=infra[0xc40/4]=0;
    }
    if(is("final_protect_lost")&&ever_on&&!(spm[0xe04/4]&12))infra[0xc9c/4]&=~1U;
}
int main(int argc,char **argv){
    assert(argc==2);scenario=argv[1];spm[0]=0x8004;spm[0xe04/4]=0x12;spm[0xebc/4]=0x1112;top[0x150/4]=0x12345678;
    infra[0xc90/4]=infra[0xc9c/4]=0xa0000003;infra[0xc50/4]=infra[0xc5c/4]=0xb0001000;infra[0xc40/4]=infra[0xc4c/4]=0xc0000100;
    if(is("owned_conn"))spm[0xe04/4]=0xc000000d;
    if(is("partial_conn"))spm[0xe04/4]=0x40000016;
    if(is("gpu_retained"))spm[0xebc/4]|=0xc0000000;
    if(is("bad_power"))spm[0xe04/4]=UINT32_MAX;
    if(is("bad_enable"))spm[0]=UINT32_MAX;
    if(is("bad_clock"))top[0x150/4]=UINT32_MAX;
    if(is("bad_protect"))infra[0xc9c/4]=UINT32_MAX;
    if(is("unprotected"))infra[0xc90/4]&=~1U;
    if(is("unprotected_ready"))infra[0xc5c/4]&=~(1U<<12);
    if(is("zero_en")||is("recorded_baseline"))infra[0xc90/4]=infra[0xc50/4]=infra[0xc40/4]=0;
    if(is("recorded_baseline")||deferred()||is("conn2ap_both_rdy_sticky")){
        infra[0xc9c/4]=0xe000fffe;infra[0xc5c/4]=0xfbf81080;infra[0xc4c/4]=0xefff1900;top[0x150/4]=0x01020101;
    }
    if(is("powered_protect_timeout"))infra[0xc9c/4]&=~1U;
    if(is("sparse_ready"))infra[0xc9c/4]=infra[0xc5c/4]=infra[0xc4c/4]=0;
    uint32_t saved_clock=top[0x150/4];
    uint32_t saved_mfg=spm[0xebc/4];
    if(is("gpu_retained"))assert(pearl_wifi_power_ready());
    if(is("owned_conn")||is("partial_conn")||is("bad_power"))assert(!pearl_wifi_power_ready());
    pearl_wifi_power_probe();pearl_wifi_power_probe();
    assert(spm[0xebc/4]==saved_mfg);
    if(is("gpu_retained"))assert(strstr(text,"persistent GPU owner"));
    int success=is("success")||is("gpu_retained")||is("zero_en")||is("recorded_baseline")||is("sparse_ready")||is("unprotected")||is("unprotected_ready")||is("recorded_clock_deferred")||is("conn2ap_rx_rdy_sticky")||is("conn2ap_tx_rdy_sticky")||is("conn2ap_both_rdy_sticky");
    int retained=is("cleanup_protect_timeout")||is("off_timeout")||is("clock_restore_timeout")||is("final_protect_lost")||is("powered_protect_timeout")||is("deferred_primary_timeout");
    if(success){
        assert(on==1&&off==1&&clocks==2&&spm[0]==0x8004&&spm[0xe04/4]==0x12&&top[0x150/4]==saved_clock);
        if(!is("zero_en")&&!is("recorded_baseline"))assert(infra[0xc90/4]==0xa0000003&&infra[0xc50/4]==0xb0001000&&infra[0xc40/4]==0xc0000100);
        assert((infra[0xc9c/4]&3)==3&&(infra[0xc5c/4]&(1U<<12))&&(infra[0xc4c/4]&(1U<<8)));
        assert(strstr(text,"power ACK/clock/reset/protection PASS")&&strstr(text,"W1 result=1"));
    }else if(retained){
        assert(strstr(text,"W1 result=-1"));
        if(is("cleanup_protect_timeout"))assert((spm[0xe04/4]&0xc000001fU)==0xc000000dU&&!off);
        if(is("powered_protect_timeout")||is("deferred_primary_timeout"))assert(on==1&&!off&&!clocks);
    }else if(is("primary_timeout")||is("secondary_timeout")||is("enable_timeout")||is("release_mcu_timeout")||is("release_infra1_timeout")||is("clock_timeout")||is("conn2ap_tx_request_stuck")||is("conn2ap_rx_request_stuck")){
        assert(strstr(text,"W1 result=0")&&spm[0xe04/4]==0x12&&spm[0]==0x8004&&top[0x150/4]==0x12345678);
    }else assert(!writes&&!on&&!off&&!clocks);
    if(is("disabled")||is("missing_arg")||is("missing_node")||is("foreign")||is("bad_compatible_size")||is("bad_banks_size")||is("bad_spm")||is("bad_infra"))assert(!maps);
    return 0;
}
'''


class WifiPowerTests(unittest.TestCase):
    def test_production_ao_cycle_and_failure_ownership(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu_wifi_power.c").read_text()
        source = "\n".join(l for l in source.splitlines() if not l.startswith("#include"))
        cases = ("success", "disabled", "missing_arg", "missing_node", "foreign", "bad_compatible_size",
                 "bad_banks_size", "bad_spm", "bad_infra", "map_spm", "map_infra", "map_top", "owned_conn",
                 "partial_conn", "gpu_retained", "bad_power", "bad_enable", "bad_clock", "bad_protect",
                 "unprotected", "unprotected_ready", "enable_timeout", "primary_timeout", "secondary_timeout",
                 "release_mcu_timeout", "release_infra1_timeout", "conn2ap_rx_rdy_sticky", "clock_timeout",
                 "cleanup_protect_timeout", "off_timeout", "clock_restore_timeout",
                 "zero_en", "recorded_baseline", "sparse_ready", "powered_protect_timeout", "final_protect_lost",
                 "recorded_clock_deferred", "deferred_primary_timeout", "conn2ap_tx_rdy_sticky", "conn2ap_both_rdy_sticky",
                 "conn2ap_tx_request_stuck", "conn2ap_rx_request_stuck")
        with tempfile.TemporaryDirectory() as d:
            p = Path(d); (p / "wifi.c").write_text(HARNESS.replace("ACTUAL_SOURCE", source))
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-misleading-indentation", "-fsanitize=address,undefined", "-g",
                            str(p / "wifi.c"), "-o", str(p / "wifi")], check=True)
            for case in cases:
                with self.subTest(case=case):
                    r = subprocess.run([str(p / "wifi"), case], capture_output=True, text=True, timeout=10)
                    self.assertEqual(r.returncode, 0, r.stdout+r.stderr)


if __name__ == "__main__":
    unittest.main()
