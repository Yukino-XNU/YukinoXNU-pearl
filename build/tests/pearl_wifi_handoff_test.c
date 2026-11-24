/* SPDX-License-Identifier: MIT */
#include <lk/adt.h>
#include <lk/xnu.h>
#include <lk/pearl_wifi_stage.h>
#include <assert.h>
#include <openssl/sha.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef const char *DTEntry;
#define kSuccess 0
static unsigned char adt[LK_ADT_MAX_SIZE];static unsigned adt_bytes;
static unsigned char *bundle,*emi;static unsigned bundle_bytes,emi_maps,source_maps,gates,drop_gate;
static unsigned char *source_allocation;
#define SOURCE_OFFSET 48U
static struct lk_fdt fdt;
static struct lk_memory_map original_map;
static struct pearl_wifi_memory original_memory;
static unsigned checkpoint_calls,fail_checkpoint;
const char *lk_previous_pstore_tail(unsigned *bytes){
    static const char previous[]="WIFI t=123 us RX returned\n";
    *bytes=sizeof(previous)-1;return previous;
}
int pearl_usb_log_checkpoint(void){return ++checkpoint_calls==fail_checkpoint?-1:0;}
int pearl_usb_log_checkpoint_line(const char *line){assert(strstr(line,"WiFi W4"));return pearl_usb_log_checkpoint();}
static struct {vm_offset_t address;vm_size_t size;} active_maps[2];
static unsigned live_maps,peak_maps,unmaps,map_calls,fail_map;
static vm_size_t peak_bytes,live_bytes;
static int SecureDTGetProperty(DTEntry node,const char *key,const void **value,unsigned *bytes)
{return lk_adt_lookup(adt,adt_bytes,node,key,value,bytes);}
static int SecureDTLookupEntry(DTEntry unused,const char *path,DTEntry *out)
{
    assert(!unused);const void *v;unsigned n;
    int result=lk_adt_lookup(adt,adt_bytes,path,!strcmp(path,"/yukino-memory")?"usable-ranges":"compatible",&v,&n);
    if(!result)*out=path;return result;
}
vm_offset_t ml_io_map(vm_offset_t address,vm_size_t bytes)
{
    (void)address;(void)bytes;
    assert(!"firmware staging must never consume the permanent8MiB I/O submap");return 0;
}
vm_offset_t ml_io_map_unmappable(vm_offset_t address,vm_size_t bytes,unsigned flags)
{
    assert(!(address&16383)&&!(bytes&16383)&&flags==7);
    if(++map_calls==fail_map)return 0;
    vm_offset_t result;
    if(address==0x41000000){
        assert(bytes==((bundle_bytes+SOURCE_OFFSET+16383)&~16383U));++source_maps;result=(uintptr_t)source_allocation;
    }else{
        assert(address>=original_memory.emi.base&&address+bytes<=original_memory.emi.base+original_memory.emi.size);
        assert(bytes==16384);++emi_maps;result=(uintptr_t)(emi+address-original_memory.emi.base);
    }
    unsigned at=active_maps[0].address?1:0;assert(!active_maps[at].address);
    active_maps[at].address=result;active_maps[at].size=bytes;
    ++live_maps;live_bytes+=bytes;if(live_maps>peak_maps)peak_maps=live_maps;if(live_bytes>peak_bytes)peak_bytes=live_bytes;
    assert(live_maps<=2&&live_bytes<2*1024*1024);
    return result;
}
void ml_io_unmap(vm_offset_t address,vm_size_t bytes)
{
    unsigned i=active_maps[0].address==address?0:1;assert(active_maps[i].address==address&&active_maps[i].size==bytes);
    active_maps[i].address=0;--live_maps;live_bytes-=bytes;++unmaps;
}
#include "../../devices/mediatek/xiaomi-pearl/xnu_wifi_stage.c"
int lk_device_memory_discover(const struct lk_fdt *,const struct lk_memory_range *,lk_u32,struct lk_memory_map *);
int lk_device_xnu_wifi(struct lk_adt_writer *,const struct lk_xnu_environment *);
static int gate(void *unused)
{(void)unused;return ++gates!=drop_gate;}
static void handoff(int mode)
{
    struct lk_adt_writer w;struct lk_memory_map map=original_map;
    if(mode==1)map.usable[0]=original_memory.emi;
    struct lk_xnu_environment env={.tree=&fdt,.memory_map=&map};
    assert(!lk_adt_init(&w,adt,sizeof(adt))&&!lk_adt_begin(&w,"device-tree"));
    assert(!lk_device_xnu_wifi(&w,&env));
    assert(!lk_adt_begin(&w,"yukino-memory"));
    assert(!lk_adt_property(&w,"usable-ranges",map.usable,map.usable_count*sizeof(map.usable[0])));
    assert(!lk_adt_end(&w)&&!lk_adt_end(&w)&&!lk_adt_finish(&w,&adt_bytes));
    if(mode!=1){
        const void *previous;unsigned bytes,expected;
        const char *source=lk_previous_pstore_tail(&expected);
        assert(!lk_adt_lookup(adt,adt_bytes,"/yukino-wifi-memory","previous-pstore-tail",&previous,&bytes));
        assert(bytes==expected&&!memcmp(previous,source,bytes));
    }
    if(mode>=2){
        const void *value;unsigned n;
        const char *path=mode==3?"/yukino-memory":"/yukino-wifi-memory";
        const char *key=mode==2?"ranges":mode==3?"usable-ranges":mode==4?"owner-image":mode==5?"firmware":"reserved-ranges";
        assert(!lk_adt_lookup(adt,adt_bytes,path,key,&value,&n));
        if(mode==2){lk_u64 n;memcpy(&n,(const unsigned char *)value+16,8);n+=0x20000;
            memcpy((unsigned char *)value+16,&n,8);} /* attempts to include SCP */
        if(mode==3)memcpy((void *)value,&original_memory.emi,16); /* XNU allocation conflict */
        if(mode==4||mode==5){lk_u64 n=mode==4?1:~(lk_u64)0;
            memcpy((unsigned char *)value+8,&n,8);} /* excluded/wrapping source */
        if(mode==6)memset((void *)value,0,n); /* missing actual reservation */
    }
}
static unsigned char *load(const char *path,unsigned *size)
{FILE *f=fopen(path,"rb");assert(f&&!fseek(f,0,SEEK_END));long n=ftell(f);assert(n>0);rewind(f);unsigned char *p=malloc(n);assert(p&&fread(p,1,n,f)==(unsigned)n);fclose(f);*size=n;return p;}
static unsigned char *irq_parent,*irq_cells,*irq_phandle,*irq_spec,*irq_reg;
static unsigned irq_node;
static int find_irq_properties(const struct lk_fdt_event *e,void *unused)
{
    (void)unused;
    if(e->depth==1&&e->type==LK_FDT_NODE_BEGIN)
        irq_node=!strcmp(e->name,"interrupt-controller")?1:!strcmp(e->name,"wifi@18000000")?2:0;
    if(e->type!=LK_FDT_PROPERTY)return 0;
    unsigned char *p=(unsigned char *)e->value;
    if(!e->depth&&!strcmp(e->name,"interrupt-parent"))irq_parent=p;
    if(e->depth==1&&irq_node==1){
        if(!strcmp(e->name,"#interrupt-cells"))irq_cells=p;
        if(!strcmp(e->name,"phandle"))irq_phandle=p;
    }
    if(e->depth==1&&irq_node==2){
        if(!strcmp(e->name,"interrupts"))irq_spec=p;
        if(!strcmp(e->name,"reg"))irq_reg=p;
    }
    return 0;
}
static void check_irq_handoff(void)
{
    lk_u32 ids[2];assert(!pearl_wifi_irq_read(&fdt,ids)&&ids[0]==554&&ids[1]==569);
    assert(!lk_fdt_visit(&fdt,find_irq_properties,NULL));
    assert(irq_parent&&irq_cells&&irq_phandle&&irq_spec&&irq_reg);
    unsigned char *targets[]={irq_parent,irq_cells,irq_phandle,irq_spec,irq_spec+4,
        irq_spec+8,irq_spec+12,irq_spec+20,irq_reg+4};
    lk_u32 values[]={2,3,2,1,988,1,1,522,0x18010000};
    for(unsigned i=0;i<sizeof(values)/sizeof(values[0]);++i){
        unsigned char saved[4];memcpy(saved,targets[i],4);
        for(unsigned j=0;j<4;++j)targets[i][j]=(unsigned char)(values[i]>>(24-8*j));
        ids[0]=0xdead;ids[1]=0xbeef;
        assert(pearl_wifi_irq_read(&fdt,ids)<0&&ids[0]==0xdead&&ids[1]==0xbeef);
        memcpy(targets[i],saved,4);
    }
    handoff(0);const void *value;unsigned bytes;
    assert(!lk_adt_lookup(adt,adt_bytes,"/yukino-wifi-memory","poll-gic-intids",&value,&bytes));
    assert(bytes==sizeof(ids));memcpy(ids,value,bytes);assert(ids[0]==554&&ids[1]==569);
    assert(lk_adt_lookup(adt,adt_bytes,"/wlan","interrupts",&value,&bytes));
    assert(lk_adt_lookup(adt,adt_bytes,"/wlan","poll-gic-intids",&value,&bytes));
}
int main(int argc,char **argv)
{
    assert(argc==3);unsigned fdt_bytes;unsigned char *tree=load(argv[1],&fdt_bytes),*raw=load(argv[2],&bundle_bytes);
    source_allocation=calloc(1,(bundle_bytes+SOURCE_OFFSET+16383)&~16383U);assert(source_allocation);
    bundle=source_allocation+SOURCE_OFFSET;memcpy(bundle,raw,bundle_bytes);free(raw);
    assert(!lk_fdt_open(tree,fdt_bytes,&fdt)&&!pearl_wifi_memory_read(&fdt,&original_memory));
    struct lk_memory_range image={0x40080000,0x1800000};
    assert(!lk_device_memory_discover(&fdt,&image,1,&original_map));
    assert(!pearl_wifi_memory_owned(&original_map,&original_memory));
    check_irq_handoff();
    emi=malloc(0x800000);assert(emi);
    for(int mode=0;mode<=8;++mode){
        handoff(mode<=6?mode:0);memset(emi,0xa5,0x800000);emi_maps=source_maps=gates=drop_gate=0;
        if(mode==7)bundle[128]^=1;
        if(mode==8)drop_gate=1;
        int result=pearl_wifi_stage_firmware(NULL,gate);
        assert(pearl_wifi_staged_emi_base(NULL)==(result?original_memory.emi.base:0));
        assert(!pearl_wifi_staged_emi_base((void *)1));
        if(mode==0){
            assert(result==1&&emi_maps>1&&source_maps==1&&peak_maps==2&&peak_bytes<2*1024*1024);
            struct pearl_wifi_files files;assert(!pearl_wifi_files_open(bundle,bundle_bytes,hash,NULL,&files));
            struct pearl_wifi_emi_plan plan;assert(!pearl_wifi_emi_prepare(files.rom,files.rom_bytes,files.ram,files.ram_bytes,original_memory.emi.size,&plan));
            for(unsigned at=0;at<0x800000;++at){unsigned char wanted=0xa5;
                for(unsigned i=0;i<4;++i)if(at>=plan.segment[i].offset&&at-plan.segment[i].offset<plan.segment[i].size)wanted=plan.segment[i].data[at-plan.segment[i].offset];
                assert(emi[at]==wanted);}
        }else{assert(result==0&&emi_maps==0);for(unsigned i=0;i<0x800000;++i)assert(emi[i]==0xa5);}
        assert(!live_maps&&!live_bytes);
        if(mode==7)bundle[128]^=1;
    }
    handoff(0);memset(emi,0xa5,0x800000);gates=0;drop_gate=5;
    assert(pearl_wifi_stage_firmware(NULL,gate)==0); /* reset lost during first chunk */
    assert(gates==6); /* final diagnostic gate read; no additional write */
    for(unsigned i=0;i<0x800000;++i)if(i<0x380000||i>=0x380200)assert(emi[i]==0xa5);
    for(unsigned fail=1;fail<=3;++fail){
        handoff(0);memset(emi,0xa5,0x800000);gates=drop_gate=checkpoint_calls=emi_maps=0;fail_checkpoint=fail;
        assert(pearl_wifi_stage_firmware(NULL,gate)==0&&!emi_maps);
        for(unsigned i=0;i<0x800000;++i)assert(emi[i]==0xa5);
        assert(!live_maps&&!live_bytes);
    }
    fail_checkpoint=drop_gate=0;
    for(unsigned fail=1;fail<=4;++fail){
        handoff(0);memset(emi,0xa5,0x800000);map_calls=gates=0;fail_map=fail;
        assert(pearl_wifi_stage_firmware(NULL,gate)==0&&!live_maps&&!live_bytes);
    }
    free(emi);free(source_allocation);free(tree);
    puts("PASS: actual FDT/LK/native SHA256/window mapping; no permanent I/O allocation; peak2 temporary maps/<2MiB, all maps released on success/error, guarded EMI gaps/SCP, fault injection");
}
