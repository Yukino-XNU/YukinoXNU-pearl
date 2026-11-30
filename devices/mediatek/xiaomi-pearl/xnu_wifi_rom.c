/* SPDX-License-Identifier: MIT */
#include <lk/pearl_wifi_rom.h>
#include <lk/pearl_wifi_hif.h>
#include <lk/pearl_wifi_wfdma.h>
#include <lk/pearl_wifi_live.h>
#include <lk/pearl_wifi_stage.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
extern vm_offset_t ml_io_map_unmappable(vm_offset_t,vm_size_t,unsigned int);
extern void ml_io_unmap(vm_offset_t,vm_size_t);
extern void delay(int);
extern void pearl_wifi_power_trace_begin(void);
extern lk_u64 pearl_wifi_staged_emi_base(void *);
int pearl_wifi_start_rom(void *,int (*)(void *));
int pearl_wifi_start_rom_hif(void *,int (*)(void *));
int pearl_wifi_start_rom_hif_owned(void *,int (*)(void *));
int pearl_wifi_start_rom_n9(void *,int (*)(void *));
int pearl_wifi_start_rom_ring(void *,int (*)(void *));
int pearl_wifi_start_rom_scan(void *,int (*)(void *));
int pearl_wifi_start_rom_live(void *,int (*)(void *));
#define PAGE_BYTES 16384U
#define WFDMA_MAP_BYTES ((PEARL_WFDMA_LAYOUT_SIZE+PAGE_BYTES-1U)&~(PAGE_BYTES-1U))
#define LIVE_DMA_MAP_BYTES ((PEARL_WFDMA_LIVE_LAYOUT_SIZE+PAGE_BYTES-1U)&~(PAGE_BYTES-1U))
/* MT6895 conninfra coredump config and connsys_coredump_emi.h. */
#define WFSYS_DUMP_EMI_OFFSET 0x495400U
#define WFSYS_DUMP_STATE 0x04U
#define WFSYS_DUMP_PRINT_COUNT 0x0cU
#define WFSYS_DUMP_PRINT_OFFSET 0x100U
#define WFSYS_DUMP_PRINT_LIMIT 0x7f00U
#define WFSYS_DUMP_PRINT_SAMPLE 384U
_Static_assert((WFSYS_DUMP_EMI_OFFSET%PAGE_BYTES)+WFSYS_DUMP_PRINT_OFFSET+
    WFSYS_DUMP_PRINT_SAMPLE<=PAGE_BYTES,"WFSYS dump sample crosses mapping");
struct rom_context {
    void *owner;
    int (*gate)(void *);
    struct {lk_u32 pa;vm_offset_t va;} page[13];
    unsigned pages;
    int acquire_owner;
    vm_offset_t dma_va;
    lk_u64 dma_base,emi_base;
    lk_u32 dma_size;
    unsigned trace_budget;
};
static int ready(void *arg)
{
    struct rom_context *c=arg;
    pearl_wifi_progress_mark(PEARL_WIFI_READY_BEGIN,0);
    int result=c->gate(c->owner);
    pearl_wifi_progress_mark(PEARL_WIFI_READY_END,(unsigned)result);
    return result;
}
static int mcu_monitor_address(lk_u32 address)
{
    return address==PEARL_WIFI_MCU_GPR_LOG||address==PEARL_WIFI_MCU_PC_LOG;
}
static volatile lk_u32 *reg(struct rom_context *c,lk_u32 address)
{
    lk_u32 page=address&~(PAGE_BYTES-1);
    if((address&3)||!ready(c))return NULL;
    /* Only the audited digital ROM path. Never map RF-SPI, AFE, PMIC,
     * analog controls or an arbitrary address supplied by firmware. */
    const int dyn_window=page>=PEARL_WFDMA_DYN_WINDOW&&
        page-PEARL_WFDMA_DYN_WINDOW<PEARL_WFDMA_DYN_LIMIT;
    if(page!=0x18000000U&&page!=0x18010000U&&page!=0x18048000U&&
       page!=0x18050000U&&page!=0x18054000U&&page!=0x18060000U&&
       page!=0x18024000U&&page!=0x18400000U&&page!=0x184c0000U&&
       page!=0x184f0000U&&!dyn_window&&!mcu_monitor_address(address))return NULL;
    unsigned i;
    for(i=0;i<c->pages;++i)if(c->page[i].pa==page)break;
    if(i==c->pages){
        if(i>=sizeof(c->page)/sizeof(c->page[0]))return NULL;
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
static int trace_io(struct rom_context *c,const char *kind,lk_u32 address)
{
    if(!c->trace_budget)return 0;
    --c->trace_budget;
    pearl_wifi_log("YukinoXNU: WiFi IO %s begin addr=%08x\n",kind,address);
    return 1;
}
static int read_reg(void *arg,lk_u32 a,lk_u32 *v)
{
    struct rom_context *c=arg;int trace=trace_io(c,"read",a);
    volatile lk_u32 *p=reg(c,a);if(!p)return -1;
    if(trace)pearl_wifi_log("YukinoXNU: WiFi IO gate passed addr=%08x\n",a);
    pearl_wifi_progress_mark(PEARL_WIFI_READ_BEGIN,a);
    *v=*p;barrier();
    pearl_wifi_progress_mark(PEARL_WIFI_READ_END,a);
    if(trace)pearl_wifi_log("YukinoXNU: WiFi IO read end addr=%08x value=%08x\n",a,*v);
    return 0;
}
static int write_reg(void *arg,lk_u32 a,lk_u32 v)
{
    if(mcu_monitor_address(a))return -1;
    struct rom_context *c=arg;int trace=trace_io(c,"write",a);
    volatile lk_u32 *p=reg(c,a);if(!p)return -1;
    if(trace)pearl_wifi_log("YukinoXNU: WiFi IO gate passed addr=%08x\n",a);
    pearl_wifi_progress_mark(PEARL_WIFI_WRITE_BEGIN,a);
    *p=v;barrier();
    pearl_wifi_progress_mark(PEARL_WIFI_WRITE_END,a);
    if(trace)pearl_wifi_log("YukinoXNU: WiFi IO write end addr=%08x value=%08x\n",a,v);
    return 0;
}
static void wait_us(void *arg,unsigned us)
{(void)arg;delay((int)us);}
static int checkpoint(void *arg,const char *phase)
{
    struct rom_context *c=arg;
    if(!strcmp(phase,"runtime-rx-trace")){
        c->trace_budget=12;pearl_wifi_power_trace_begin();
#if defined(__aarch64__)
        unsigned long irq_state;__asm__ volatile("mrs %0, daif":"=r"(irq_state));
        pearl_wifi_log("YukinoXNU: WiFi RX trace interrupt state=%lx\n",irq_state);
#endif
        return 0;
    }
    char line[160];snprintf(line,sizeof(line),"YukinoXNU: WiFi W5 phase=%s\n",phase);
    pearl_wifi_log("%s",line);return pearl_usb_log_checkpoint_line(line);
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
        pearl_wifi_log("%s",line);if(pearl_usb_log_checkpoint_line(line))return error==-2?-2:-1;
    }
    snprintf(line,sizeof(line),"YukinoXNU: WiFi W6 snapshot result=%d reads=%u failed=%08x own=%08x irq=%08x/%08x sync=%08x DMA-sampled=%u config-ready=%u; no DMA/ring/IRQ writes\n",
        error,r.reads,r.failed_register,r.lp_control,r.own_irq,r.own_irq_enable,r.sync,r.dma_sampled,r.can_configure);
    pearl_wifi_log("%s",line);if(pearl_usb_log_checkpoint_line(line))return error==-2?-2:-1;
    if(error==-2)return -2;
    if(r.dma_sampled){
        snprintf(line,sizeof(line),"YukinoXNU: WiFi W6 WFDMA GLO=%08x PDA=%08x INT=%08x/%08x idle=%u disabled=%u rings-empty=%u\n",
            r.global_config,r.pda_config,r.interrupt_status,r.interrupt_enable,r.dma_idle,r.dma_disabled,r.rings_empty);
        pearl_wifi_log("%s",line);if(pearl_usb_log_checkpoint_line(line))return -1;
        const lk_u32 *rings[]={r.command_ring,r.download_ring,r.event_ring};
        const char *names[]={"CMD15","FWDL16","EVT2"};
        for(unsigned i=0;i<3;++i){
            snprintf(line,sizeof(line),"YukinoXNU: WiFi W6 %s base=%08x count=%08x cpu=%08x dma=%08x\n",names[i],rings[i][0],rings[i][1],rings[i][2],rings[i][3]);
            pearl_wifi_log("%s",line);if(pearl_usb_log_checkpoint_line(line))return -1;
        }
    }
    return error;
}

static int dma_read(void *arg,lk_u32 pa,lk_u32 *value)
{
    struct rom_context *c=arg;
    if(!c->dma_va||pa<c->dma_base||(lk_u64)pa+4>c->dma_base+c->dma_size)return -1;
    int trace=trace_io(c,"DMA read",pa);
    *value=*(volatile lk_u32 *)(c->dma_va+(pa-(lk_u32)c->dma_base));
    if(trace)pearl_wifi_log("YukinoXNU: WiFi IO DMA read end addr=%08x\n",pa);
    return 0;
}
static int dma_write(void *arg,lk_u32 pa,lk_u32 value)
{
    struct rom_context *c=arg;
    if(!c->dma_va||pa<c->dma_base||(lk_u64)pa+4>c->dma_base+c->dma_size)return -1;
    *(volatile lk_u32 *)(c->dma_va+(pa-(lk_u32)c->dma_base))=value;barrier();return 0;
}
static int set_remap(void *arg,lk_u32 value)
{return write_reg(arg,0x18400120U,value);}
/* W9: acquire driver ownership, program WFDMA0, optionally copy the plain
 * N9 regions through the AP2WF dyn window and send FW_START, then restore
 * the firmware owner. mode 1 is ring-only, mode 2 adds one 2.4GHz
 * SCAN_REQ_V2 probe. -2 retains WFSYS/CONN when the handoff is uncertain. */
static int n9_common(void *arg,int mode)
{
    struct rom_context *c=arg;char line[256];
    if(!c->gate(c->owner))return -1;
    lk_u64 dma_base;lk_u32 dma_size;
    if(pearl_wifi_staged_dma(c->owner,&dma_base,&dma_size)||
       dma_size<PEARL_WFDMA_LAYOUT_SIZE){
        pearl_wifi_log("YukinoXNU: WiFi W9 no validated DMA reservation; no WFDMA access\n");return -1;
    }
    lk_u32 control;int requested=0;
    if(read_reg(c,0x18060010U,&control))return -1;
    if(control&4){
        requested=1;
        if(write_reg(c,0x18060010U,2))return -2;
        int ack=0;
        for(unsigned i=0;i<101;++i){
            if(read_reg(c,0x18060010U,&control))return -2;
            if(!(control&4)){ack=1;break;}
            delay(1000);
        }
        if(!ack)return -2;
    }
    int status=-1;
    vm_offset_t dma=ml_io_map_unmappable((vm_offset_t)dma_base,
        WFDMA_MAP_BYTES,VM_WIMG_IO);
    if(!dma)goto ownership;
    c->dma_va=dma;c->dma_base=dma_base;c->dma_size=WFDMA_MAP_BYTES;
    {
        struct pearl_wfdma_io io={c,ready,read_reg,write_reg,dma_read,dma_write,
            set_remap,wait_us,checkpoint};
        struct pearl_wfdma_report report={0};
        int result=0;
        if(mode==1){
            result=pearl_wfdma_ring_test(&io,dma_base,dma_size,&report);
        }else{
            lk_u64 source=0;lk_u32 source_size=0,ram_offset=0;
            struct lk_wifi_image ram;
            if(!pearl_wifi_staged_ram(c->owner,&source,&source_size,&ram,&ram_offset)&&
               source_size){
                vm_offset_t image=ml_io_map_unmappable((vm_offset_t)source,
                    source_size,VM_WIMG_IO);
                if(image){
                    const unsigned char *bytes=(const unsigned char *)image+ram_offset;
                    struct pearl_wfdma_dyn_region regions[PEARL_WFDMA_MAX_DYN_REGIONS];
                    unsigned count=0;
                    for(unsigned i=0;i<ram.count&&count<PEARL_WFDMA_MAX_DYN_REGIONS;++i){
                        const struct lk_wifi_region *r=&ram.regions[i];
                        lk_u32 begin=ram_offset+r->offset;
                        if((r->features&(0x80U|0x40U|0x01U))||!r->size)continue;
                        if(begin>source_size||r->size>source_size-begin)continue;
                        regions[count++]=(struct pearl_wfdma_dyn_region){bytes+r->offset,
                            r->address,r->size};
                    }
                    if(count)result=mode==2?
                        pearl_wfdma_scan_test(&io,dma_base,dma_size,regions,count,&report):
                        pearl_wfdma_start_n9(&io,dma_base,dma_size,regions,count,&report);
                    ml_io_unmap(image,source_size);
                }
            }
        }
        if(mode!=1){
            snprintf(line,sizeof(line),"YukinoXNU: WiFi W9 dyn rfail=%u mismatch=%u at=%u/%x %08x>%08x\n",
                report.dyn_read_failed,report.dyn_mismatch,report.dyn_region,
                report.dyn_offset,report.dyn_expected,report.dyn_actual);
            pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
            if(report.cmd_result_seen){
                snprintf(line,sizeof(line),"YukinoXNU: WiFi W9 cmd-result status=%u cid=%u seq=%u\n",
                    report.cmd_status,report.cmd_cid,report.cmd_seq);
                pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
            }
            if(report.query_seen){
                snprintf(line,sizeof(line),"YukinoXNU: WiFi W9 query eid=%u seq=%u data=%08x/%08x\n",
                    report.query_eid,report.query_seq,report.query_payload0,
                    report.query_payload1);
                pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
            }
            if(report.event_seen){
                snprintf(line,sizeof(line),"YukinoXNU: WiFi W9 event match=%u words=%08x/%08x/%08x/%08x/%08x/%08x/%08x/%08x\n",
                    report.event_match,
                    report.event_header[0],report.event_header[1],report.event_header[2],report.event_header[3],
                    report.event_header[4],report.event_header[5],report.event_header[6],report.event_header[7]);
                pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
            }
            if(report.rx_event_count){
                int at=0;at+=snprintf(line+at,sizeof(line)-at,"YukinoXNU: WiFi W9 rx n=%u",report.rx_event_count);
                for(unsigned i=0;i<report.rx_event_count&&at<(int)sizeof(line)-32;++i)
                    at+=snprintf(line+at,sizeof(line)-at," %08x/%08x/%08x/%08x",
                        report.rx_event[i][0],report.rx_event[i][1],
                        report.rx_event[i][2],report.rx_event[i][3]);
                snprintf(line+at,sizeof(line)-at,"\n");pearl_wifi_log("%s",line);
                (void)pearl_usb_log_checkpoint_line(line);
            }
            if(mode==2){
                snprintf(line,sizeof(line),"YukinoXNU: WiFi W10 scan seq=%u sent=%u done=%u event=%u/%08x/%08x/%08x/%08x nvram=%u basic=%u bss=%u/%u\n",
                    report.scan_seq,report.scan_sent,report.scan_done,
                    report.scan_event_seen,report.scan_event[0],
                    report.scan_event[1],report.scan_event[2],
                    report.scan_event[3],report.nvram_fragments,
                    report.basic_config,report.bss_info,report.bss_active);
                pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
            }
        }
        snprintf(line,sizeof(line),"YukinoXNU: WiFi W9 %s result=%d dma=%llx/%x glo=%08x TX15=%08x/%u/%u/%u RX2=%08x/%u/%u/%u cmd=%u txdone=%u ready=%u/%08x polls=%u event=%u/%08x query=%u/%u/%08x/%08x failed=%08x restored=%u\n",
            mode==1?"ring":mode==2?"scan":"n9",result,(unsigned long long)dma_base,dma_size,
            report.global_config,
            report.tx_base,report.tx_count,report.tx_cidx,report.tx_didx,
            report.rx_base,report.rx_count,report.rx_cidx,report.rx_didx,
            report.cmd_sent,report.tx_done,report.ready,report.ready_value,report.polls,
            report.event_seen,report.event_header[0],
            report.query_seen,report.query_eid,report.query_payload0,
            report.query_payload1,report.failed_register,report.restored);
        pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
        status=result==1?0:result<0?-2:-1;
    }
    c->dma_va=0;ml_io_unmap(dma,WFDMA_MAP_BYTES);
ownership:
    if(requested){
        if(write_reg(c,0x18060010U,1))return -2;
        int ack=0;
        for(unsigned i=0;i<101;++i){
            if(read_reg(c,0x18060010U,&control))return -2;
            if(control&4){ack=1;break;}
            delay(1000);
        }
        if(!ack)return -2;
    }
    return status;
}

/* Persistent N9 owner for the live IO80211 driver.  The ROM extension runs
 * while the WMMCU is idle; on success the CPU, WFDMA rings and AP2WF/WMMCU
 * wiring stay live.  The context and mappings are static because every
 * runtime register/DMA accessor retains this pointer. */
static struct rom_context live;
int pearl_wifi_fw_dump_read(struct pearl_wifi_fw_dump *out)
{
    struct rom_context *c=&live;
    if(!out||!c->dma_va||!c->emi_base||!c->gate(c->owner))return -1;
    /* emi_base comes from the validated, reserved current-boot WFSYS slab. */
    lk_u64 page=c->emi_base+(WFSYS_DUMP_EMI_OFFSET&~(PAGE_BYTES-1U));
    vm_offset_t mapping=ml_io_map_unmappable((vm_offset_t)page,PAGE_BYTES,VM_WIMG_IO);
    if(!mapping)return -1;
    if(!c->gate(c->owner)){ml_io_unmap(mapping,PAGE_BYTES);return -1;}
    volatile const unsigned char *dump=(volatile const unsigned char *)
        (mapping+(WFSYS_DUMP_EMI_OFFSET%PAGE_BYTES));
    struct pearl_wifi_fw_dump sample={0};
    sample.state=*(volatile const lk_u32 *)(dump+WFSYS_DUMP_STATE);
    sample.print_bytes=*(volatile const lk_u32 *)(dump+WFSYS_DUMP_PRINT_COUNT);
    if(sample.print_bytes<=WFSYS_DUMP_PRINT_LIMIT){
        char print[WFSYS_DUMP_PRINT_SAMPLE];
        unsigned total=sample.print_bytes;
        unsigned start=total>WFSYS_DUMP_PRINT_SAMPLE?total-WFSYS_DUMP_PRINT_SAMPLE:0;
        unsigned bytes=total-start;
        barrier();
        for(unsigned i=0;i<bytes;++i)print[i]=(char)dump[WFSYS_DUMP_PRINT_OFFSET+start+i];
        /* Keep a printable tail even when no coredump was latched; this is
         * the firmware's own log, not interpreted as host control data. */
        unsigned out=0;
        for(unsigned i=0;i<bytes&&out+1<sizeof(sample.print_tail);++i){
            unsigned char ch=(unsigned char)print[i];
            if(ch=='\n'||ch=='\r'||ch=='\t')ch=' ';
            if(ch<32||ch>126)ch='.';
            sample.print_tail[out++]=(char)ch;
        }
        sample.print_tail[out]=0;
        for(unsigned i=0;i<bytes;++i){
            if(print[i]!='<')continue;
            if((bytes-i<8||memcmp(print+i,"<ASSERT>",8))&&
               (bytes-i<11||memcmp(print+i,"<EXCEPTION>",11)))continue;
            unsigned n=0;
            for(;i<bytes&&n+1<sizeof(sample.cause);++i,++n){
                unsigned char ch=(unsigned char)print[i];
                if(ch<32||ch>126)break;
                sample.cause[n]=(char)ch;
            }
            sample.cause[n]=0;
            break;
        }
    }
    ml_io_unmap(mapping,PAGE_BYTES);
    *out=sample;
    return 0;
}
static int n9_live(void *arg)
{
    struct rom_context *c=arg;char line[256];
    if(!c->gate(c->owner))return -1;
    lk_u64 dma_base;lk_u32 dma_size;
    if(pearl_wifi_staged_dma(c->owner,&dma_base,&dma_size)||dma_size<LIVE_DMA_MAP_BYTES){
        pearl_wifi_log("YukinoXNU: WiFi live no validated DMA reservation; no WFDMA access\n");return -1;
    }
    lk_u32 control;int requested=0;
    if(read_reg(c,0x18060010U,&control))return -1;
    if(control&4){
        requested=1;
        if(write_reg(c,0x18060010U,2))return -2;
        int ack=0;
        for(unsigned i=0;i<101;++i){
            if(read_reg(c,0x18060010U,&control))return -2;
            if(!(control&4)){ack=1;break;}
            delay(1000);
        }
        if(!ack)return -2;
    }
    vm_offset_t dma=ml_io_map_unmappable((vm_offset_t)dma_base,LIVE_DMA_MAP_BYTES,VM_WIMG_IO);
    if(!dma)goto ownership;
    c->dma_va=dma;c->dma_base=dma_base;c->dma_size=LIVE_DMA_MAP_BYTES;
    {
        lk_u64 source=0;lk_u32 source_size=0,ram_offset=0;
        struct lk_wifi_image ram;
        if(pearl_wifi_staged_ram(c->owner,&source,&source_size,&ram,&ram_offset)||!source_size){
            pearl_wifi_log("YukinoXNU: WiFi live no staged RAM regions\n");goto dma_fail;
        }
        vm_offset_t image=ml_io_map_unmappable((vm_offset_t)source,source_size,VM_WIMG_IO);
        if(!image)goto dma_fail;
        const unsigned char *bytes=(const unsigned char *)image+ram_offset;
        struct pearl_wfdma_dyn_region regions[PEARL_WFDMA_MAX_DYN_REGIONS];unsigned count=0;
        for(unsigned i=0;i<ram.count&&count<PEARL_WFDMA_MAX_DYN_REGIONS;++i){
            const struct lk_wifi_region *r=&ram.regions[i];
            lk_u32 begin=ram_offset+r->offset;
            if((r->features&(0x80U|0x40U|0x01U))||!r->size)continue;
            if(begin>source_size||r->size>source_size-begin)continue;
            regions[count++]=(struct pearl_wfdma_dyn_region){bytes+r->offset,r->address,r->size};
        }
        int result=0;
        unsigned dmashdl=0;
        (void)PE_parse_boot_argn("wf-shdl",&dmashdl,sizeof(dmashdl));
        struct pearl_wfdma_report report={0};
        if(count)result=pearl_wfdma_live_start(&(struct pearl_wfdma_io){c,ready,read_reg,write_reg,
            dma_read,dma_write,set_remap,wait_us,checkpoint},dma_base,c->dma_size,regions,count,
            dmashdl==1,&report);
        ml_io_unmap(image,source_size);
        snprintf(line,sizeof(line),"YukinoXNU: WiFi live PHY stage=%u event=%02x status=%02x result=%d\n",
            report.phy_stage,report.phy_event,report.phy_status,result);
        pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
        if(result==1){
            snprintf(line,sizeof(line),"YukinoXNU: WiFi live N9 ready glo=%08x TX15=%08x/%u RX2=%08x/%u polls=%u ready=%08x\n",
                report.global_config,report.tx_base,report.tx_count,report.rx_base,report.rx_count,
                report.polls,report.ready_value);
            pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
            return 0;
        }
        snprintf(line,sizeof(line),"YukinoXNU: WiFi live N9 start failed result=%d failed=%08x\n",result,report.failed_register);
        pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
        if(result<0)return -2;
    }
dma_fail:
    c->dma_va=0;ml_io_unmap(dma,LIVE_DMA_MAP_BYTES);
ownership:
    if(requested){
        if(write_reg(c,0x18060010U,1))return -2;
        int ack=0;
        for(unsigned i=0;i<101;++i){
            if(read_reg(c,0x18060010U,&control))return -2;
            if(control&4){ack=1;break;}
            delay(1000);
        }
        if(!ack)return -2;
    }
    return -1;
}
static int n9_bringup(void *arg){return n9_common(arg,0);}
static int ring_bringup(void *arg){return n9_common(arg,1);}
static int scan_bringup(void *arg){return n9_common(arg,2);}

static int start_rom(void *owner,int (*gate)(void *),int mode)
{
    lk_u64 emi=pearl_wifi_staged_emi_base(owner);
    if(!emi||!gate||!gate(owner))return 0;
    struct rom_context c={.owner=owner,.gate=gate,.acquire_owner=mode==2};
    int (*extension)(void *)=mode==3?n9_bringup:
        mode==4?ring_bringup:mode>=5?scan_bringup:
        mode?observe_hif:NULL;
    struct pearl_wifi_rom_io io={&c,ready,read_reg,write_reg,wait_us,checkpoint,extension,0};
    struct pearl_wifi_rom_result r;
    int result=pearl_wifi_rom_probe(&io,emi,&r);
    char line[240];
    snprintf(line,sizeof(line),"YukinoXNU: WiFi W5 ROM result=%d released=%u idle=%u polls=%u mailbox=%08x index=%08x remap=%08x reset-restored=%u config-restored=%u extension=%u/%d; no RF/calibration\n",
        result,r.released,r.ready,r.polls,r.mailbox,r.rom_index,r.emi_remap,r.reset_restored,r.config_restored,r.extension_called,r.extension_status);
    pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
    while(c.pages){--c.pages;ml_io_unmap(c.page[c.pages].va,PAGE_BYTES);}
    return result;
}
int pearl_wifi_start_rom(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,0);}
int pearl_wifi_start_rom_hif(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,1);}
int pearl_wifi_start_rom_hif_owned(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,2);}
int pearl_wifi_start_rom_n9(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,3);}
int pearl_wifi_start_rom_ring(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,4);}
int pearl_wifi_start_rom_scan(void *owner,int (*gate)(void *))
{return start_rom(owner,gate,5);}
int pearl_wifi_start_rom_live(void *owner,int (*gate)(void *))
{
    lk_u64 emi=pearl_wifi_staged_emi_base(owner);
    if(!emi||!gate||!gate(owner))return 0;
    live=(struct rom_context){.owner=owner,.gate=gate,.acquire_owner=1,.emi_base=emi};
    struct pearl_wifi_rom_io io={&live,ready,read_reg,write_reg,wait_us,checkpoint,n9_live,1};
    struct pearl_wifi_rom_result r;
    int result=pearl_wifi_rom_probe(&io,emi,&r);
    char line[240];
    snprintf(line,sizeof(line),"YukinoXNU: WiFi W5 live ROM result=%d released=%u idle=%u mailbox=%08x remap=%08x retained=%u extension=%u/%d\n",
        result,r.released,r.ready,r.mailbox,r.emi_remap,
        result==1&&r.reset_restored==0&&r.config_restored==0,r.extension_called,r.extension_status);
    pearl_wifi_log("%s",line);(void)pearl_usb_log_checkpoint_line(line);
    if(result!=1){
        if(live.dma_va){ml_io_unmap(live.dma_va,LIVE_DMA_MAP_BYTES);live.dma_va=0;}
        while(live.pages){--live.pages;ml_io_unmap(live.page[live.pages].va,PAGE_BYTES);}
    }
    return result;
}
