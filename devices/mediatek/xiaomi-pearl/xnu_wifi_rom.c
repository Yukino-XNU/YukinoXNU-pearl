/* SPDX-License-Identifier: MIT */
#include <lk/pearl_wifi_rom.h>
#include <lk/pearl_wifi_hif.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <libkern/libkern.h>
#include <vm/memory_types.h>
extern vm_offset_t ml_io_map_unmappable(vm_offset_t,vm_size_t,unsigned int);
extern void ml_io_unmap(vm_offset_t,vm_size_t);
extern void delay(int);
extern lk_u64 pearl_wifi_staged_emi_base(void *);
int pearl_wifi_start_rom(void *,int (*)(void *));
int pearl_wifi_start_rom_hif(void *,int (*)(void *));
int pearl_wifi_start_rom_hif_owned(void *,int (*)(void *));
#define PAGE_BYTES 16384U
struct rom_context {
    void *owner;
    int (*gate)(void *);
    struct {lk_u32 pa;vm_offset_t va;} page[12];
    unsigned pages;
    int acquire_owner;
};
static int ready(void *arg)
{struct rom_context *c=arg;return c->gate(c->owner);}
static volatile lk_u32 *reg(struct rom_context *c,lk_u32 address)
{
    lk_u32 page=address&~(PAGE_BYTES-1);
    if((address&3)||!ready(c))return NULL;
    /* Only the audited digital ROM path. Never map RF-SPI, AFE, PMIC,
     * analog controls or an arbitrary address supplied by firmware. */
    if(page!=0x18000000U&&page!=0x18010000U&&page!=0x18048000U&&
       page!=0x18050000U&&page!=0x18054000U&&page!=0x18060000U&&
       page!=0x18024000U&&page!=0x18400000U&&page!=0x184c0000U&&page!=0x184f0000U&&page!=0x18500000U)return NULL;
    unsigned i;
    for(i=0;i<c->pages;++i)if(c->page[i].pa==page)break;
    if(i==c->pages){
        if(i>=12)return NULL;
        vm_offset_t va=ml_io_map_unmappable(page,PAGE_BYTES,VM_WIMG_IO);
        if(!va)return NULL;
        c->page[i].pa=page;c->page[i].va=va;++c->pages;
    }
    return ready(c)?(volatile lk_u32 *)(c->page[i].va+address-page):NULL;
}
static void barrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy":::"memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
static int read_reg(void *arg,lk_u32 a,lk_u32 *v)
{volatile lk_u32 *p=reg(arg,a);if(!p)return -1;*v=*p;barrier();return 0;}
static int write_reg(void *arg,lk_u32 a,lk_u32 v)
{volatile lk_u32 *p=reg(arg,a);if(!p)return -1;*p=v;barrier();return 0;}
static void wait_us(void *arg,unsigned us)
{(void)arg;delay((int)us);}
static int checkpoint(void *arg,const char *phase)
{
    (void)arg;char line[160];snprintf(line,sizeof(line),"YukinoXNU: WiFi W5 phase=%s\n",phase);
    printf("%s",line);return pearl_usb_log_checkpoint_line(line);
}
static int pearl_wifi_hif_owner_write(void *arg,lk_u32 command)
{
    if(command!=1&&command!=2)return -1;
    return write_reg(arg,0x18060010U,command);
}
static int observe_hif(void *arg)
{
    if(checkpoint(arg,"before-hif-observation"))return -1;
    struct rom_context *c=arg;
    struct pearl_wifi_hif_io io={arg,ready,read_reg,NULL,NULL};struct pearl_wifi_hif_report r;
    io.write_owner=pearl_wifi_hif_owner_write;io.delay_us=wait_us;
    int error=c->acquire_owner?pearl_wifi_hif_with_owner(&io,&r):pearl_wifi_hif_observe(&io,&r);char line[256];
    if(c->acquire_owner){
        snprintf(line,sizeof(line),"YukinoXNU: WiFi W7 owner initial=%08x final=%08x requested=%u acquired=%u restored=%u polls=%u result=%d\n",r.initial_owner,r.final_owner,r.owner_requested,r.owner_acquired,r.owner_restored,r.owner_polls,error);
        printf("%s",line);if(pearl_usb_log_checkpoint_line(line))return error==-2?-2:-1;
    }
    snprintf(line,sizeof(line),"YukinoXNU: WiFi W6 snapshot result=%d reads=%u failed=%08x own=%08x irq=%08x/%08x sync=%08x DMA-sampled=%u config-ready=%u; no DMA/ring/IRQ writes\n",
        error,r.reads,r.failed_register,r.lp_control,r.own_irq,r.own_irq_enable,r.sync,r.dma_sampled,r.can_configure);
    printf("%s",line);if(pearl_usb_log_checkpoint_line(line))return error==-2?-2:-1;
    if(error==-2)return -2;
    if(r.dma_sampled){
        snprintf(line,sizeof(line),"YukinoXNU: WiFi W6 WFDMA GLO=%08x PDA=%08x INT=%08x/%08x idle=%u disabled=%u rings-empty=%u\n",
            r.global_config,r.pda_config,r.interrupt_status,r.interrupt_enable,r.dma_idle,r.dma_disabled,r.rings_empty);
        printf("%s",line);if(pearl_usb_log_checkpoint_line(line))return -1;
        const lk_u32 *rings[]={r.command_ring,r.download_ring,r.event_ring};
        const char *names[]={"CMD15","FWDL16","EVT2"};
        for(unsigned i=0;i<3;++i){
            snprintf(line,sizeof(line),"YukinoXNU: WiFi W6 %s base=%08x count=%08x cpu=%08x dma=%08x\n",names[i],rings[i][0],rings[i][1],rings[i][2],rings[i][3]);
            printf("%s",line);if(pearl_usb_log_checkpoint_line(line))return -1;
        }
    }
    return error;
}

static int start_rom(void *owner,int (*gate)(void *),int hif)
{
    lk_u64 emi=pearl_wifi_staged_emi_base(owner);
    if(!emi||!gate||!gate(owner))return 0;
    struct rom_context c={.owner=owner,.gate=gate,.acquire_owner=hif>1};
    struct pearl_wifi_rom_io io={&c,ready,read_reg,write_reg,wait_us,checkpoint,hif?observe_hif:NULL};
    struct pearl_wifi_rom_result r;
    int result=pearl_wifi_rom_probe(&io,emi,&r);
    char line[240];
    snprintf(line,sizeof(line),"YukinoXNU: WiFi W5 ROM result=%d released=%u idle=%u polls=%u mailbox=%08x index=%08x remap=%08x reset-restored=%u config-restored=%u extension=%u/%d; no N9/RF/DMA\n",
        result,r.released,r.ready,r.polls,r.mailbox,r.rom_index,r.emi_remap,r.reset_restored,r.config_restored,r.extension_called,r.extension_status);
    printf("%s",line);(void)pearl_usb_log_checkpoint_line(line);
    while(c.pages){--c.pages;ml_io_unmap(c.page[c.pages].va,PAGE_BYTES);}
    return result;
}
int pearl_wifi_start_rom(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,0);}
int pearl_wifi_start_rom_hif(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,1);}
int pearl_wifi_start_rom_hif_owned(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,2);}
