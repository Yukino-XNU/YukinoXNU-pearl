/* SPDX-License-Identifier: MIT */
/* Contract: MT6895 SOC7_0 _HIF_AXI mapping, wf_wfdma_host_dma0.h,
 * soc7_0_bus_info and cmm_asic_connac2x LowPowerOwnRead. */
#include <lk/pearl_wifi_hif.h>
struct observer {const struct pearl_wifi_hif_io *io;struct pearl_wifi_hif_report *report;};
static int read_reg(struct observer *o,lk_u32 a,lk_u32 *v)
{
    lk_u32 reset,mailbox;
    o->report->failed_register=a;
    if(!o->io->ready(o->io->context)||
       o->io->read(o->io->context,0x18000120U,&reset)||reset==0xffffffffU||!(reset&1)||
       o->io->read(o->io->context,0x18060b10U,&mailbox)||mailbox!=0x1d1eU||
       !o->io->ready(o->io->context)||o->io->read(o->io->context,a,v)||*v==0xffffffffU)return -1;
    ++o->report->reads;return 0;
}
static int own(struct observer *o)
{
    lk_u32 value;
    if(read_reg(o,0x18060010U,&value))return 0;
    o->report->lp_control=value;o->report->driver_owned=!(value&4);
    return o->report->driver_owned;
}
static int read_dma(struct observer *o,lk_u32 a,lk_u32 *v)
{return own(o)?read_reg(o,a,v):-1;}
int pearl_wifi_hif_observe(const struct pearl_wifi_hif_io *io,struct pearl_wifi_hif_report *r)
{
    if(!r)return -1;*r=(struct pearl_wifi_hif_report){0};
    if(!io||!io->ready||!io->read)return -1;
    struct observer o={io,r};
    if(read_reg(&o,0x18060010U,&r->lp_control)||read_reg(&o,0x18060014U,&r->own_irq)||
       read_reg(&o,0x18060018U,&r->own_irq_enable)||read_reg(&o,0x180600f0U,&r->sync))return -1;
    r->driver_owned=!(r->lp_control&4);
    if(!r->driver_owned){r->failed_register=0;return 0;}
    if(read_dma(&o,0x18024200U,&r->interrupt_status)||
       read_dma(&o,0x18024204U,&r->interrupt_enable)||
       read_dma(&o,0x18024208U,&r->global_config)||read_dma(&o,0x1802480cU,&r->pda_config))return -1;
    for(unsigned i=0;i<4;++i){
        if(read_dma(&o,0x180243f0U+i*4,&r->command_ring[i])||
           read_dma(&o,0x18024400U+i*4,&r->download_ring[i])||
           read_dma(&o,0x18024520U+i*4,&r->event_ring[i]))return -1;
    }
    if(!own(&o))return -1;
    r->dma_sampled=1;r->dma_idle=!(r->global_config&0xa);
    r->dma_disabled=!(r->global_config&5);
    r->rings_empty=!(r->command_ring[1]&0xffffU)&&!(r->download_ring[1]&0xffffU)&&
        !(r->event_ring[1]&0xffffU);
    r->can_configure=r->dma_idle&&r->dma_disabled&&r->rings_empty&&!r->interrupt_enable;
    r->failed_register=0;return 0;
}
static int wait_owner(struct observer *o,lk_u32 wanted)
{
    for(unsigned i=0;i<101;++i){
        lk_u32 value;++o->report->owner_polls;
        if(read_reg(o,0x18060010U,&value))return -1;
        o->report->final_owner=value;
        if((value&4)==wanted)return 0;
        o->io->delay_us(o->io->context,1000);
    }
    return -1;
}
int pearl_wifi_hif_with_owner(const struct pearl_wifi_hif_io *io,struct pearl_wifi_hif_report *r)
{
    if(!r)return -1;*r=(struct pearl_wifi_hif_report){0};
    if(!io||!io->ready||!io->read||!io->write_owner||!io->delay_us)return -1;
    struct observer o={io,r};lk_u32 initial;
    if(read_reg(&o,0x18060010U,&initial))return -1;
    r->initial_owner=initial;
    int error=0;
    if(initial&4){
        r->owner_requested=1;
        if(!io->ready(io->context)||io->write_owner(io->context,2)||wait_owner(&o,0))error=-1;
        else r->owner_acquired=1;
    }
    if(!error){
        struct pearl_wifi_hif_report snapshot;
        error=pearl_wifi_hif_observe(io,&snapshot);
        unsigned acquired=r->owner_acquired,requested=r->owner_requested,polls=r->owner_polls;
        *r=snapshot;r->initial_owner=initial;r->owner_acquired=acquired;r->owner_requested=requested;r->owner_polls=polls;
    }
    if(r->owner_requested){
        /* Even an unacknowledged clear request must be superseded by SET.
         * Stop all WFDMA access before restoring the FW-owned state. */
        lk_u32 current;
        if(read_reg(&o,0x18060010U,&current)||!io->ready(io->context)||
           io->write_owner(io->context,1)||wait_owner(&o,4))return -2;
    }else if(wait_owner(&o,initial&4))return -2;
    r->owner_restored=1;
    return error;
}
