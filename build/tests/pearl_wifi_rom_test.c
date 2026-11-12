/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/pearl_wifi_rom.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
static const uint32_t bases[]={0x18000000,0x18010000,0x18048000,0x18050000,
    0x18054000,0x18060000,0x18400000,0x184c0000,0x184f0000,0x18500000};
static uint32_t pages[11][4096],original[11][4096],dma_page[4096];
static unsigned events,fail_event,gate_calls,lose_at,waits,checkpoints,fail_checkpoint;
static unsigned released,release_event,restore_event,restore_fail,timeout_mode;
static unsigned map_calls,fail_map,live_maps,peak_maps,live[11],verified;
static unsigned extension_calls,extension_mode;
static int cb_ready(void *arg){assert(arg==(void *)0x1234);++gate_calls;return !lose_at||gate_calls<lose_at;}
static uint32_t *ptr(uint32_t a){
    for(unsigned i=0;i<10;++i)if((a&~16383U)==bases[i])return &pages[i][(a&16383U)/4];
    fprintf(stderr,"unexpected register %08x\n",a);abort();
}
static void release_check(void){
    assert((*ptr(0x1804b354)&0xfffff)==0x8e50);
    assert((*ptr(0x1804b364)&0xfffff)==0x1000&&(*ptr(0x1804b370)&0xfffff)==0x1c60);
    assert(*ptr(0x1804b070)==0x04000000&&*ptr(0x1804b074)==0x43ffffff);
    assert(*ptr(0x18000050)==0&&*ptr(0x18000054)==3&&*ptr(0x18000070)==0&&*ptr(0x18000074)==1);
    assert(*ptr(0x18053820)==0x12345678&&*ptr(0x18053838)==3&&*ptr(0x1805383c)==1);
    for(unsigned a=0x18050000;a<0x18055000;a+=4)
        if(a!=0x18053820&&a!=0x18053838&&a!=0x1805383c)assert(!*ptr(a));
    assert((*ptr(0x184f0440)&0x900000ffU)==0x90000003U);
    assert(*ptr(0x18400120)==0x810f0000);
    assert((*ptr(0x18500000)&0xffff021cU)==0x04f5001c);
    assert((*ptr(0x1850000c)&0x100)&&(*ptr(0x18060b00)&1)&&(*ptr(0x18060b04)&31)==12);
    ++released;release_event=events;
}
static void native_tick(void){
    if(*ptr(0x18060010)==2)*ptr(0x18060010)=0;
    else if(*ptr(0x18060010)==1)*ptr(0x18060010)=4;
    if((*ptr(0x18000120)&1)&&!released)release_check();
}
static int cb_read_reg(void *arg,uint32_t a,uint32_t *v){
    assert(arg==(void *)0x1234);
    if(++events==fail_event)return -1;
    *v=*ptr(a);return 0;
}
static int cb_write_reg(void *arg,uint32_t a,uint32_t v){
    assert(arg==(void *)0x1234);
    if(++events==fail_event)return -1;
    if(a==0x18000120&&!(v&1)&&released){restore_event=events;if(restore_fail)return -1;}
    *ptr(a)=v;native_tick();return 0;
}
static void cb_wait_us(void *arg,unsigned us){
    assert(arg==(void *)0x1234&&us==1000&&++waits<=1001);
    if(!timeout_mode&&waits>=3)*ptr(0x18060b10)=0x1d1e;
}
static int cb_checkpoint(void *arg,const char *phase){
    assert(arg==(void *)0x1234&&phase&&++checkpoints<=16);
    return checkpoints==fail_checkpoint?-1:0;
}
static void reset_model(void){
    for(unsigned i=0;i<10;++i)for(unsigned j=0;j<4096;++j)pages[i][j]=0xa4000020;
    *ptr(0x18000120)=0x20;*ptr(0x18011020)=0x12345678;
    *ptr(0x18060b10)=0;*ptr(0x184c1604)=0x3344;
    memcpy(original,pages,sizeof(pages));
    events=fail_event=gate_calls=lose_at=waits=checkpoints=fail_checkpoint=0;
    released=release_event=restore_event=restore_fail=timeout_mode=0;
    map_calls=fail_map=live_maps=peak_maps=0;memset(live,0,sizeof(live));verified=1;
    memset(dma_page,0,sizeof(dma_page));extension_calls=extension_mode=0;
}
static int cb_extension(void *arg){
    assert(arg==(void *)0x1234&&(*ptr(0x18000120)&1)&&*ptr(0x18060b10)==0x1d1e);
    ++extension_calls;if(extension_mode==2)lose_at=gate_calls+1;
    return extension_mode==3?-2:extension_mode?-1:0;
}
static void restored(void){
    assert(*ptr(0x18000120)==0x20);
    const uint32_t regs[]={0x1804b354,0x1804b364,0x1804b370,0x1804b070,0x1804b074,
        0x18000050,0x18000054,0x18000070,0x18000074,0x184f0440,0x18400120,
        0x18500000,0x1850000c,0x18060b00,0x18060b04};
    for(unsigned k=0;k<sizeof(regs)/sizeof(*regs);++k){unsigned a=regs[k];
        for(unsigned i=0;i<10;++i)if((a&~16383U)==bases[i])assert(*ptr(a)==original[i][(a&16383U)/4]);}
}
#ifdef NATIVE_ADAPTER
#define __atomic_thread_fence(order) native_tick()
#include "devices/mediatek/xiaomi-pearl/xnu_wifi_rom.c"
#undef __atomic_thread_fence
vm_offset_t ml_io_map_unmappable(vm_offset_t pa,vm_size_t n,unsigned flags){
    assert(n==16384&&flags==7&&!(pa&16383));
    if(++map_calls==fail_map)return 0;
    if(pa==0x18024000){assert(!live[10]);live[10]=1;if(++live_maps>peak_maps)peak_maps=live_maps;return (uintptr_t)dma_page;}
    for(unsigned i=0;i<10;++i)if(bases[i]==pa){assert(!live[i]);live[i]=1;
        if(++live_maps>peak_maps)peak_maps=live_maps;return (uintptr_t)pages[i];}
    abort();
}
void ml_io_unmap(vm_offset_t va,vm_size_t n){
    assert(n==16384);
    if(va==(uintptr_t)dma_page){assert(live[10]&&live_maps);live[10]=0;--live_maps;return;}
    for(unsigned i=0;i<10;++i)if((uintptr_t)pages[i]==va){assert(live[i]&&live_maps);live[i]=0;--live_maps;return;}
    abort();
}
void delay(int us){cb_wait_us((void *)0x1234,us);}
lk_u64 pearl_wifi_staged_emi_base(void *owner){assert(owner==(void *)0x1234);return verified?0x8e500000:0;}
int pearl_usb_log_checkpoint_line(const char *line){
    if(strstr(line,"result="))return 0;
    return cb_checkpoint((void *)0x1234,line);
}
int main(void){
    reset_model();assert(pearl_wifi_start_rom((void *)0x1234,cb_ready)==1);restored();
    assert(released==1&&peak_maps==10&&!live_maps);unsigned total=map_calls;
    for(unsigned i=1;i<=total;++i){reset_model();fail_map=i;
        int rc=pearl_wifi_start_rom((void *)0x1234,cb_ready);assert(rc<=0&&!live_maps);if(!rc)restored();}
    reset_model();verified=0;assert(!pearl_wifi_start_rom((void *)0x1234,cb_ready)&&!map_calls&&!released);
    reset_model();timeout_mode=1;assert(!pearl_wifi_start_rom((void *)0x1234,cb_ready));restored();assert(waits==1001&&!live_maps);
    reset_model();lose_at=11000;int rc=pearl_wifi_start_rom((void *)0x1234,cb_ready);assert(rc<=0&&!live_maps);
    reset_model();assert(pearl_wifi_start_rom_hif((void *)0x1234,cb_ready)==1);restored();assert(!live_maps&&peak_maps==11);
    reset_model();*ptr(0x18060010)|=4;assert(pearl_wifi_start_rom_hif((void *)0x1234,cb_ready)==1);
    restored();assert(!live_maps&&peak_maps==10); /* FW owns: no WFDMA page */
    reset_model();fail_map=11;assert(!pearl_wifi_start_rom_hif((void *)0x1234,cb_ready));restored();assert(!live_maps);
    reset_model();*ptr(0x18060010)=4;assert(pearl_wifi_start_rom_hif_owned((void *)0x1234,cb_ready)==1);restored();assert(*ptr(0x18060010)==4&&!live_maps&&peak_maps==11);
    puts("PASS: native ROM adapter,10 temporary16KiB mappings, mapping faults/timeout/no staged image/lost ownership and paired unmap");
}
#else
int main(void){
    struct pearl_wifi_rom_io io={(void *)0x1234,cb_ready,cb_read_reg,cb_write_reg,cb_wait_us,cb_checkpoint,NULL};
    struct pearl_wifi_rom_result r;
    reset_model();assert(pearl_wifi_rom_probe(&io,0x8e500000,&r)==1);
    assert(r.released&&r.ready&&r.reset_restored&&r.config_restored&&waits==3);restored();
    unsigned total=events,total_gates=gate_calls;
    /* Fail every read/write in the actual success path, including every
     * SYSRAM word, posted CPU release and all restore operations. */
    for(unsigned i=1;i<=total;++i){reset_model();fail_event=i;
        int rc=pearl_wifi_rom_probe(&io,0x8e500000,&r);
        if(rc>=0)restored();else assert(!r.config_restored);
    }
    for(unsigned i=1;i<=5;++i){reset_model();fail_checkpoint=i;
        int rc=pearl_wifi_rom_probe(&io,0x8e500000,&r);assert(rc<=0);if(!rc)restored();}
    reset_model();timeout_mode=1;assert(!pearl_wifi_rom_probe(&io,0x8e500000,&r));assert(waits==1001&&r.mailbox==0);restored();
    reset_model();restore_fail=1;assert(pearl_wifi_rom_probe(&io,0x8e500000,&r)==-1&&released&&!r.reset_restored);
    for(unsigned i=1;i<=total_gates;i+=113){reset_model();lose_at=i;
        int rc=pearl_wifi_rom_probe(&io,0x8e500000,&r);assert(rc<=0);if(!rc)restored();}
    reset_model();assert(!pearl_wifi_rom_probe(&io,0,&r)&&!events);
    assert(!pearl_wifi_rom_probe(&io,0x8e500001,&r)&&!events);
    assert(!pearl_wifi_rom_probe(&io,1ULL<<36,&r)&&!events);
    io.on_idle=cb_extension;
    reset_model();assert(pearl_wifi_rom_probe(&io,0x8e500000,&r)==1&&extension_calls==1&&r.extension_called&&!r.extension_status);restored();
    reset_model();extension_mode=1;assert(!pearl_wifi_rom_probe(&io,0x8e500000,&r)&&extension_calls==1&&r.ready&&r.extension_status==-1);restored();
    reset_model();extension_mode=2;assert(pearl_wifi_rom_probe(&io,0x8e500000,&r)==-1&&extension_calls==1&&!r.reset_restored);
    reset_model();extension_mode=3;assert(pearl_wifi_rom_probe(&io,0x8e500000,&r)==-1&&extension_calls==1&&!r.reset_restored&&!r.config_restored);
    reset_model();timeout_mode=1;assert(!pearl_wifi_rom_probe(&io,0x8e500000,&r)&&!extension_calls&&!r.extension_called);restored();
    printf("PASS: actual ROM probe,%u individual I/O faults,5 cb_checkpoint faults, timeout, failed reset and ownership loss\n",total);
}
#endif
