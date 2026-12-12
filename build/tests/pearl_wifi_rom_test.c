/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/pearl_wifi_rom.h>
#include <lk/pearl_wifi_stage.h>
#include <lk/pearl_wifi_wfdma.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
static const uint32_t bases[]={0x18000000,0x18010000,0x18048000,0x18050000,
    0x18054000,0x18060000,0x18400000,0x184c0000,0x184f0000,0x18500000,
    0x18504000,0x18020000,0x8e994000};
#define BASE_COUNT (sizeof(bases)/sizeof(*bases))
static uint32_t pages[BASE_COUNT][4096],original[BASE_COUNT][4096],dma_page[4096];
static unsigned events,fail_event,gate_calls,lose_at,waits,checkpoints,fail_checkpoint;
static unsigned released,release_event,restore_event,restore_fail,timeout_mode;
static unsigned map_calls,fail_map,live_maps,peak_maps,map_live[BASE_COUNT+1],verified;
static unsigned extension_calls,extension_mode;
static int cb_ready(void *arg){assert(arg==(void *)0x1234);++gate_calls;return !lose_at||gate_calls<lose_at;}
static uint32_t *ptr(uint32_t a){
    for(unsigned i=0;i<BASE_COUNT;++i)if((a&~16383U)==bases[i])return &pages[i][(a&16383U)/4];
    fprintf(stderr,"unexpected register %08x\n",a);abort();
}
static void release_check(void){
    assert((*ptr(0x1804b354)&0xfffff)==0x8e50);
    assert((*ptr(0x1804b364)&0xfffff)==0x1000&&(*ptr(0x1804b370)&0xfffff)==0x1c60);
    assert(*ptr(0x1804b070)==0x04000000&&*ptr(0x1804b074)==0x43ffffff);
    assert(*ptr(0x18000050)==0&&*ptr(0x18000054)==3&&*ptr(0x18000070)==0&&*ptr(0x18000074)==1);
    assert(*ptr(0x18053820)==0x12345678&&*ptr(0x18053838)==3&&*ptr(0x1805383c)==1);
    if(!(*ptr(0x18000020)&128U)){
        for(unsigned a=0x18050000;a<0x18055000;a+=4)
            if(a!=0x18053820&&a!=0x18053838&&a!=0x1805383c)assert(!*ptr(a));
    }else{
        assert(*ptr(0x18050000)==0x16001040U&&*ptr(0x18050ffc)==0xdeadbeefU);
        assert(*ptr(0x18053834)==((1U<<0)|(1U<<3)));
    }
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
    for(unsigned i=0;i<BASE_COUNT;++i)for(unsigned j=0;j<4096;++j)pages[i][j]=0xa4000020;
    *ptr(0x18000120)=0x20;*ptr(0x18011020)=0x12345678;
    *ptr(0x18060b10)=0;*ptr(0x184c1604)=0x3344;
    memcpy(original,pages,sizeof(pages));
    events=fail_event=gate_calls=lose_at=waits=checkpoints=fail_checkpoint=0;
    released=release_event=restore_event=restore_fail=timeout_mode=0;
    map_calls=fail_map=live_maps=peak_maps=0;memset(map_live,0,sizeof(map_live));verified=1;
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
        for(unsigned i=0;i<BASE_COUNT;++i)if((a&~16383U)==bases[i])assert(*ptr(a)==original[i][(a&16383U)/4]);}
}
#ifdef NATIVE_ADAPTER
void pearl_wifi_progress_mark(unsigned operation,unsigned address){(void)operation;(void)address;}
#define __atomic_thread_fence(order) native_tick()
#define pearl_wifi_log printf
#include "devices/mediatek/xiaomi-pearl/xnu_wifi_rom.c"
#undef __atomic_thread_fence
vm_offset_t ml_io_map_unmappable(vm_offset_t pa,vm_size_t n,unsigned flags){
    assert(n==16384&&flags==7&&!(pa&16383));
    if(++map_calls==fail_map)return 0;
    if(pa==0x18024000){assert(!map_live[BASE_COUNT]);map_live[BASE_COUNT]=1;if(++live_maps>peak_maps)peak_maps=live_maps;return (uintptr_t)dma_page;}
    for(unsigned i=0;i<BASE_COUNT;++i)if(bases[i]==pa){assert(!map_live[i]);map_live[i]=1;
        if(++live_maps>peak_maps)peak_maps=live_maps;return (uintptr_t)pages[i];}
    abort();
}
void ml_io_unmap(vm_offset_t va,vm_size_t n){
    assert(n==16384);
    if(va==(uintptr_t)dma_page){assert(map_live[BASE_COUNT]&&live_maps);map_live[BASE_COUNT]=0;--live_maps;return;}
    for(unsigned i=0;i<BASE_COUNT;++i)if((uintptr_t)pages[i]==va){assert(map_live[i]&&live_maps);map_live[i]=0;--live_maps;return;}
    abort();
}
void delay(int us){cb_wait_us((void *)0x1234,us);}
lk_u64 pearl_wifi_staged_emi_base(void *owner){assert(owner==(void *)0x1234);return verified?0x8e500000:0;}
int pearl_wifi_staged_dma(void *owner,lk_u64 *base,lk_u32 *size)
{(void)owner;(void)base;(void)size;return -1;}
int pearl_wifi_staged_ram(void *owner,lk_u64 *source,lk_u32 *source_size,
                          struct lk_wifi_image *ram,lk_u32 *ram_offset)
{(void)owner;(void)source;(void)source_size;(void)ram;(void)ram_offset;return -1;}
int pearl_wfdma_ring_test(const struct pearl_wfdma_io *io,lk_u64 base,
                          lk_u32 size,struct pearl_wfdma_report *report)
{(void)io;(void)base;(void)size;(void)report;return 0;}
int pearl_wfdma_start_n9(const struct pearl_wfdma_io *io,lk_u64 base,
                         lk_u32 size,const struct pearl_wfdma_dyn_region *regions,
                         unsigned count,struct pearl_wfdma_report *report)
{(void)io;(void)base;(void)size;(void)regions;(void)count;(void)report;return 0;}
int pearl_wfdma_scan_test(const struct pearl_wfdma_io *io,lk_u64 base,
                         lk_u32 size,const struct pearl_wfdma_dyn_region *regions,
                         unsigned count,struct pearl_wfdma_report *report)
{(void)io;(void)base;(void)size;(void)regions;(void)count;(void)report;return 0;}
int pearl_wfdma_live_start(const struct pearl_wfdma_io *io,lk_u64 base,
                          lk_u32 size,const struct pearl_wfdma_dyn_region *regions,
                          unsigned count,int use_soc7_dmashdl,
                          struct pearl_wfdma_report *report)
{(void)io;(void)base;(void)size;(void)regions;(void)count;(void)use_soc7_dmashdl;(void)report;return 0;}
void pearl_wifi_power_trace_begin(void){}
int pearl_usb_log_checkpoint_line(const char *line){
    if(strstr(line,"result="))return 0;
    return cb_checkpoint((void *)0x1234,line);
}
int main(void){
    /* Exercise the actual native reg/read/write mapper across both 16KiB
     * pages. The previous mapper rejects the third N9 region at offset4000. */
    reset_model();struct rom_context window={.owner=(void *)0x1234,.gate=cb_ready};
    const uint32_t edges[]={0x18500000,0x18503ffc,0x18504000,0x18507ffc};
    for(unsigned i=0;i<sizeof(edges)/sizeof(*edges);++i){uint32_t value;
        assert(!write_reg(&window,edges[i],0x12345600+i));
        assert(!read_reg(&window,edges[i],&value)&&value==0x12345600+i);
    }
    assert(window.pages==2&&map_calls==2&&live_maps==2);
    assert(write_reg(&window,0x18508000,1)<0&&!reg(&window,0x18500002));
    assert(!reg(&window,0x184ffffc)&&!reg(&window,0x18041000)&&map_calls==2);
    while(window.pages){--window.pages;ml_io_unmap(window.page[window.pages].va,16384);}
    assert(!live_maps);
    reset_model();window=(struct rom_context){.owner=(void *)0x1234,.gate=cb_ready};
    uint32_t sample;
    assert(!read_reg(&window,0x18023610U,&sample)&&sample==0xa4000020U);
    assert(!read_reg(&window,0x18023608U,&sample)&&sample==0xa4000020U);
    assert(read_reg(&window,0x18023604U,&sample)<0&&window.pages==1);
    assert(write_reg(&window,0x18023610U,0)<0&&*ptr(0x18023610U)==0xa4000020U);
    assert(write_reg(&window,0x18023608U,0)<0&&*ptr(0x18023608U)==0xa4000020U);
    ml_io_unmap(window.page[0].va,16384);
    assert(!live_maps);
    reset_model();
    live=(struct rom_context){.owner=(void *)0x1234,.gate=cb_ready,.dma_va=1,.emi_base=0x8e500000};
    *ptr(0x8e995404)=2;
    const char fw_print[]="prior debug text\n<ASSERT> scan.c #21\nprivate trailing text";
    memcpy(ptr(0x8e995500),fw_print,sizeof(fw_print));
    *ptr(0x8e99540c)=sizeof(fw_print)-1;
    struct pearl_wifi_fw_dump dump;
    assert(!pearl_wifi_fw_dump_read(&dump)&&!live_maps);
    assert(dump.state==2&&dump.print_bytes==sizeof(fw_print)-1);
    assert(!strcmp(dump.cause,"<ASSERT> scan.c #21"));
    *ptr(0x8e99540c)=0xffffffff;
    assert(!pearl_wifi_fw_dump_read(&dump)&&!live_maps&&!dump.cause[0]);
    gate_calls=0;lose_at=2;
    assert(pearl_wifi_fw_dump_read(&dump)<0&&!live_maps);
    live=(struct rom_context){0};
    reset_model();window=(struct rom_context){.owner=(void *)0x1234,.gate=cb_ready};
    lose_at=2;assert(write_reg(&window,0x18504000,1)<0&&window.pages==1&&map_calls==1);
    assert(*ptr(0x18504000)==0xa4000020); /* gate closes after mapping, before write */
    ml_io_unmap(window.page[0].va,16384);assert(!live_maps);
    reset_model();window=(struct rom_context){.owner=(void *)0x1234,.gate=cb_ready};
    fail_map=1;assert(!reg(&window,0x18504000)&&!window.pages&&!live_maps);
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
    puts("PASS: native ROM adapter, full32KiB dyn-window boundaries/owner gate,10 temporary16KiB ROM mappings, mapping faults/timeout/no staged image/lost ownership and paired unmap");
}
#else
int main(void){
    struct pearl_wifi_rom_io io={(void *)0x1234,cb_ready,cb_read_reg,cb_write_reg,cb_wait_us,cb_checkpoint,NULL,0};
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
    /* Live BGF coexistence: preserve CMDBT/SYSRAM and BT radio bit when RGU+0x20 bit 7 is set. */
    io.on_idle=NULL;
    reset_model();
    *ptr(0x18000020)=0x42540080U;
    *ptr(0x18050000)=0x16001040U;*ptr(0x18050ffc)=0xdeadbeefU;*ptr(0x18053834)=1U;
    assert(pearl_wifi_rom_probe(&io,0x8e500000,&r)==1&&r.released&&r.ready);restored();
    assert(*ptr(0x18050000)==0x16001040U&&*ptr(0x18050ffc)==0xdeadbeefU&&*ptr(0x18053834)==9U);
    printf("PASS: actual ROM probe,%u individual I/O faults,5 cb_checkpoint faults, timeout, failed reset, live-BGF SYSRAM preservation and ownership loss\n",total);
}
#endif
