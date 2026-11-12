#include <lk/pearl_wifi_hif.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static unsigned operations,fail_operation,gates,lose_gate,lp_reads,change_own,dma_reads;
static uint32_t invalid_address,global_config,interrupt_enable,ring_count;
static int fw_owned,dead,cpu_reset,wrong_mailbox,acquire_stuck,restore_stuck;
static unsigned owner_writes,waits,fail_write;
static int owner_write(void *arg,uint32_t command){assert(arg==(void *)0x1234&&(command==1||command==2));if(++owner_writes==fail_write)return -1;if(command==2&&!acquire_stuck)fw_owned=0;if(command==1&&!restore_stuck)fw_owned=1;return 0;}
static void delay_us(void *arg,unsigned us){assert(arg==(void *)0x1234&&us==1000);++waits;}
static const uint32_t dma_addresses[]={0x18024200,0x18024204,0x18024208,0x1802480c,
    0x180243f0,0x180243f4,0x180243f8,0x180243fc,0x18024400,0x18024404,0x18024408,0x1802440c,
    0x18024520,0x18024524,0x18024528,0x1802452c};
static int ready(void *arg){assert(arg==(void *)0x1234);if(++gates==lose_gate)dead=1;return !dead;}
static int read_reg(void *arg,uint32_t a,uint32_t *v){
    assert(arg==(void *)0x1234&&!dead);
    if(++operations==fail_operation)return -1;
    if(a==invalid_address){*v=0xffffffffU;return 0;}
    if(a==0x18000120){*v=cpu_reset?0:1;return 0;}
    if(a==0x18060b10){*v=wrong_mailbox?0:0x1d1e;return 0;}
    if(a==0x18060010){if(++lp_reads==change_own)fw_owned=1;*v=fw_owned?4:0;return 0;}
    if(a==0x18060014||a==0x18060018||a==0x180600f0){*v=0;return 0;}
    assert(!fw_owned);unsigned found=0;
    for(unsigned i=0;i<sizeof(dma_addresses)/sizeof(*dma_addresses);++i)found|=a==dma_addresses[i];
    assert(found);++dma_reads;*v=0;
    if(a==0x18024208)*v=global_config;
    if(a==0x18024204)*v=interrupt_enable;
    if(a==0x180243f4||a==0x18024404||a==0x18024524)*v=ring_count;
    return 0;
}
static void reset(void){
    operations=fail_operation=gates=lose_gate=lp_reads=change_own=dma_reads=0;
    invalid_address=global_config=interrupt_enable=ring_count=0;
    fw_owned=dead=cpu_reset=wrong_mailbox=acquire_stuck=restore_stuck=0;owner_writes=waits=fail_write=0;
}
int main(void){
    const struct pearl_wifi_hif_io io={(void *)0x1234,ready,read_reg,NULL,NULL};struct pearl_wifi_hif_report r;
    reset();assert(!pearl_wifi_hif_observe(&io,&r));
    assert(r.driver_owned&&r.dma_sampled&&r.dma_idle&&r.dma_disabled&&r.rings_empty&&r.can_configure&&dma_reads==16);
    unsigned total_ops=operations,total_gates=gates;
    for(unsigned i=1;i<=total_ops;++i){reset();fail_operation=i;assert(pearl_wifi_hif_observe(&io,&r)&&!r.dma_sampled);}
    for(unsigned i=1;i<=total_gates;++i){reset();lose_gate=i;assert(pearl_wifi_hif_observe(&io,&r)&&!r.dma_sampled);}
    for(unsigned i=0;i<sizeof(dma_addresses)/sizeof(*dma_addresses);++i){reset();invalid_address=dma_addresses[i];assert(pearl_wifi_hif_observe(&io,&r));}
    reset();fw_owned=1;assert(!pearl_wifi_hif_observe(&io,&r)&&!r.driver_owned&&!r.dma_sampled&&!dma_reads&&r.reads==4);
    reset();change_own=3;assert(pearl_wifi_hif_observe(&io,&r)&&!r.dma_sampled&&dma_reads==1&&!r.driver_owned&&r.lp_control==4);
    reset();cpu_reset=1;assert(pearl_wifi_hif_observe(&io,&r)&&!dma_reads);
    reset();wrong_mailbox=1;assert(pearl_wifi_hif_observe(&io,&r)&&!dma_reads);
    reset();global_config=2;assert(!pearl_wifi_hif_observe(&io,&r)&&!r.dma_idle&&!r.can_configure);
    reset();global_config=5;assert(!pearl_wifi_hif_observe(&io,&r)&&!r.dma_disabled&&!r.can_configure);
    reset();ring_count=16;assert(!pearl_wifi_hif_observe(&io,&r)&&!r.rings_empty&&!r.can_configure);
    reset();interrupt_enable=1;assert(!pearl_wifi_hif_observe(&io,&r)&&!r.can_configure);
    assert(pearl_wifi_hif_observe(0,&r)&&pearl_wifi_hif_observe(&io,0));
    struct pearl_wifi_hif_io owned=io;owned.write_owner=owner_write;owned.delay_us=delay_us;
    reset();fw_owned=1;assert(!pearl_wifi_hif_with_owner(&owned,&r)&&r.owner_acquired&&r.owner_restored&&r.dma_sampled&&fw_owned&&owner_writes==2);
    reset();assert(!pearl_wifi_hif_with_owner(&owned,&r)&&r.owner_restored&&!owner_writes);
    reset();fw_owned=1;acquire_stuck=1;assert(pearl_wifi_hif_with_owner(&owned,&r)==-1&&r.owner_restored&&!r.dma_sampled&&owner_writes==2);
    reset();fw_owned=1;restore_stuck=1;assert(pearl_wifi_hif_with_owner(&owned,&r)==-2&&!r.owner_restored);
    reset();fw_owned=1;invalid_address=0x18024200;assert(pearl_wifi_hif_with_owner(&owned,&r)==-1&&r.owner_restored&&fw_owned);
    reset();fw_owned=1;assert(!pearl_wifi_hif_with_owner(&owned,&r));unsigned owned_ops=operations,owned_gates=gates;
    for(unsigned i=1;i<=owned_ops;++i){reset();fw_owned=1;fail_operation=i;int rc=pearl_wifi_hif_with_owner(&owned,&r);assert(rc<0);if(rc!=-2&&r.owner_requested)assert(r.owner_restored&&fw_owned);}
    for(unsigned i=1;i<=owned_gates;++i){reset();fw_owned=1;lose_gate=i;assert(pearl_wifi_hif_with_owner(&owned,&r)<0);}
    reset();fw_owned=1;fail_write=1;assert(pearl_wifi_hif_with_owner(&owned,&r)==-1&&r.owner_restored&&fw_owned);
    reset();fw_owned=1;fail_write=2;assert(pearl_wifi_hif_with_owner(&owned,&r)==-2&&!r.owner_restored);
    puts("PASS: actual SOC7 HIF observer, physical CMD15/FWDL16/EVT2 profile; zero writes, FW-own blocks all DMA reads, running-ROM gate, every I/O/ownership failure, busy/active rings and interrupts reject configure eligibility");
}
