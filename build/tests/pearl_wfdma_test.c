/* SPDX-License-Identifier: MIT */
/* Host model of the SOC7_0 WFDMA0 ring/CMD path and AP2WF dyn window. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/pearl_nv.h>
#include <lk/pearl_wifi_wfdma.h>
#include <lk/wifi.h>

const void *pearl_nv_wifi_blob(unsigned *bytes)
{
    *bytes=0;
    return NULL;
}

#define DMA_BASE 0xbd000000ULL
#define DMA_SIZE 0x1400000U
#define MCU_SIZE 0x2300000U
static uint32_t regs[0x1000/4], initial_regs[0x1000/4];
static uint32_t remap_page[0x1000/4], initial_remap[0x1000/4];
static uint32_t wcir_page[0x1000/4];
_Alignas(uint32_t) static uint8_t dma[PEARL_WFDMA_LAYOUT_SIZE];
static uint8_t *mcu;
static unsigned events,fail_event,checkpoints,fail_checkpoint,waits;
static unsigned dma_enable_events,tx_kick_events,ready_events,gate_calls;
static unsigned stuck_tx,no_ready_event,gate_lost;
static uint32_t fail_read_address,fail_write_address,fail_address;
static unsigned address_read_failed,address_write_failed,fail_cleanup_after_write;
static unsigned region_limit_ok,event_packets;
static unsigned rx_rejected_events,event_sample_reads,poison_event_tail;
static unsigned legacy_rx_length;
static uint32_t event_length,rx_capacity_override,completed_length_override;
static uint32_t completed_sdlen1,event_header_length;
static uint32_t expected_event_word0;
/* Independent ABI fixture copied from gen4m hif_pdma.h RXD_STRUCT. Do not
 * share production masks/shifts: the model must observe the vendor layout. */
struct vendor_rx_descriptor {
    uint32_t SDPtr0;
    uint32_t SDLen1:14;
    uint32_t LastSec1:1;
    uint32_t Burst:1;
    uint32_t SDLen0:14;
    uint32_t LastSec0:1;
    uint32_t DMADONE:1;
    uint32_t SDPtr1;
    uint32_t RXINFO;
};
_Static_assert(sizeof(struct vendor_rx_descriptor)==16,"vendor RXD size");
_Static_assert(offsetof(struct vendor_rx_descriptor,SDPtr1)==8,"vendor RXD word2");
_Static_assert(offsetof(struct vendor_rx_descriptor,RXINFO)==12,"vendor RXD word3");
#define VENDOR_RX_EVENT_OFFSET 24U
static uint8_t *model_dma(uint32_t pa,unsigned size)
{
    assert(pa>=DMA_BASE&&(uint64_t)pa+size<=DMA_BASE+sizeof(dma));
    return dma+(pa-(uint32_t)DMA_BASE);
}
static struct vendor_rx_descriptor load_rx_descriptor(uint32_t pa)
{
    struct vendor_rx_descriptor d;
    memcpy(&d,model_dma(pa,sizeof(d)),sizeof(d));return d;
}
static void verify_vendor_rx_abi(void)
{
    struct vendor_rx_descriptor d={0};uint32_t words[4];
    d.SDPtr0=0xbd002200U;d.SDLen0=3840;d.SDPtr1=0x1234U;d.RXINFO=0x89abcdefU;
    memcpy(words,&d,sizeof(words));
    assert(words[0]==0xbd002200U&&words[1]==0x0f000000U&&
           words[2]==0x1234U&&words[3]==0x89abcdefU);
    d.SDLen1=0x2abcU;d.LastSec1=1;d.Burst=1;d.LastSec0=1;d.DMADONE=1;
    memcpy(words,&d,sizeof(words));assert(words[1]==0xcf00eabcU);
}
static uint8_t event_byte(unsigned offset)
{
    if(offset<4)return (uint8_t)(expected_event_word0>>(offset*8));
    if(offset<8)return (uint8_t)(0x101U>>((offset-4)*8));
    /* INIT_EVENT_CMD_RESULT.ucStatus must be 0 for the FW-start gate. */
    if(offset==8)return 0;
    return (uint8_t)(0x40U+offset*7U);
}
static int cb_ready(void *arg){assert(arg==(void *)0x1234);++gate_calls;return !gate_lost;}
static uint32_t *reg_ptr(uint32_t a)
{
    if(a>=0x18024000U&&a<0x18025000U)return &regs[(a-0x18024000U)/4];
    if(a>=0x18400000U&&a<0x18401000U)return &remap_page[(a-0x18400000U)/4];
    if(a>=0x18060000U&&a<0x18061000U)return &wcir_page[(a-0x18060000U)/4];
    if(a>=0x18500000U&&a<0x18508000U){
        assert(mcu);
        return (uint32_t *)(mcu+remap_page[0x120/4]+(a-0x18500000U));
    }
    fprintf(stderr,"unexpected register %08x\n",a);abort();
}
static void wfdma_model(uint32_t a,uint32_t v)
{
    if(a==0x18024208U&&(v&5)==5){
        ++dma_enable_events;
        /* UMAC rejects a TXINFO-prefixed command; the SOC7_0 AXI path always
         * leaves OMIT_TX_INFO set, with 128-byte bursts and little endian. */
        assert(v&(1U<<28));assert((v&0x30U)==0x30U);assert(v&(1U<<12));
        assert(v&(1U<<6));assert(!(v&(1U<<27)));
        assert(*reg_ptr(0x1802463cU)==0x02c00004U);
        assert(*reg_ptr(0x18024688U)==0x00800004U);
        uint32_t rx_base=*reg_ptr(0x18024520U);
        assert(*reg_ptr(0x18024524U)==16&&*reg_ptr(0x18024528U)==15);
        for(unsigned i=0;i<16;++i){
            struct vendor_rx_descriptor d=load_rx_descriptor(rx_base+i*16);
            assert(d.SDPtr0==(uint32_t)(DMA_BASE+0x2200U+i*3840U));
            assert(d.SDLen0==3840&&!d.SDLen1&&!d.LastSec1&&!d.Burst&&
                   !d.LastSec0&&!d.DMADONE&&!d.SDPtr1&&!d.RXINFO);
        }
        /* An earlier owner left this prefix dirty. Only the sampled 32 bytes
         * are cleared, and the next buffer remains untouched. */
        uint8_t *buf=model_dma(load_rx_descriptor(rx_base).SDPtr0,33);
        for(unsigned i=0;i<32;++i)assert(!buf[i]);
        assert(buf[32]==0xa5&&dma[0x2200U+3840U]==0xa5);
    }
    if(a==0x180243f8U&&v==1){
        ++tx_kick_events;
        uint32_t packet=*(uint32_t *)&dma[0];
        assert(packet==(uint32_t)(DMA_BASE+0x2000U));
        uint32_t w1=*(uint32_t *)&dma[4];
        assert(((w1>>16)&0x3fff)==72&&(w1&(1U<<30)));
        /* exact INIT_CMD_ID_DYN_MEM_MAP_FW_FINISH packet contract */
        assert(*(uint32_t *)&dma[0x2000]==(72U|(2U<<23)));
        assert(*(uint32_t *)&dma[0x2004]==(1U<<16));
        assert(*(uint32_t *)&dma[0x2020]==0x28U);
        assert(*(uint32_t *)&dma[0x2024]==(0x41U|(0xA0U<<8)|(1U<<24)));
        if(stuck_tx)return;
        *(uint32_t *)&dma[4]|=1U<<31;
        *reg_ptr(0x180243fcU)=1;
        if(!no_ready_event){
            uint32_t rx_base=*reg_ptr(0x18024520U);
            struct vendor_rx_descriptor d=load_rx_descriptor(rx_base);
            /* Receive through the actual descriptor buffer/capacity. The old
             * low-bit SDLen1 bug must never manufacture an event or READY. */
            if(!d.SDLen0||event_length+VENDOR_RX_EVENT_OFFSET>d.SDLen0){++rx_rejected_events;return;}
            uint8_t *buf=model_dma(d.SDPtr0,d.SDLen0);
            expected_event_word0=(0xE000U<<16)|(event_header_length==UINT32_MAX?
                event_length:event_header_length);
            for(unsigned i=0;i<event_length;++i)buf[VENDOR_RX_EVENT_OFFSET+i]=event_byte(i);
            if(poison_event_tail&&event_length<32)
                memset(buf+VENDOR_RX_EVENT_OFFSET+event_length,0xa5,32-event_length);
            d.SDLen0=completed_length_override==UINT32_MAX?
                VENDOR_RX_EVENT_OFFSET+event_length:completed_length_override;
            d.SDLen1=completed_sdlen1;d.LastSec0=1;d.DMADONE=1;
            memcpy(model_dma(rx_base,sizeof(d)),&d,sizeof(d));
            *reg_ptr(0x1802452cU)=1;
            *reg_ptr(0x180600f0U)|=3U;
            ++ready_events;++event_packets;
        }
    }
    if(a==0x180243f8U&&v==2){
        ++tx_kick_events;
        assert(*(uint32_t *)&dma[0x10]==(uint32_t)(DMA_BASE+0x2400U));
        uint32_t w1=*(uint32_t *)&dma[0x14];
        assert(((w1>>16)&0x3fff)==64&&(w1&(1U<<30)));
        /* CMD_ID_GET_NIC_CAPABILITY (0x80) query, seq 0x5A, empty payload. */
        assert(*(uint32_t *)&dma[0x2400]==(64U|(2U<<23)));
        assert(*(uint32_t *)&dma[0x2404]==(1U<<16));
        assert(*(uint32_t *)&dma[0x2420]==32U);
        assert(*(uint32_t *)&dma[0x2424]==0x5A01A080U);
        *(uint32_t *)&dma[0x14]|=1U<<31;
        *reg_ptr(0x180243fcU)=2;
        uint32_t rx_base=*reg_ptr(0x18024520U);
        struct vendor_rx_descriptor d=load_rx_descriptor(rx_base+16);
        uint8_t *buf=model_dma(d.SDPtr0,d.SDLen0);
        memset(buf,0,24);
        uint32_t words[4]={0x38000010U,0x00005A01U,0x00000001U,0x11223344U};
        memcpy(buf+24,words,sizeof(words));
        d.SDLen0=24+16;d.LastSec0=1;d.DMADONE=1;
        memcpy(model_dma(rx_base+16,sizeof(d)),&d,sizeof(d));
        *reg_ptr(0x1802452cU)=2;
    }
}
static int cb_read(void *arg,uint32_t a,uint32_t *v)
{
    assert(arg==(void *)0x1234);
    if(++events==fail_event){fail_address=a;return -1;}
    if(a==fail_read_address&&!address_read_failed){address_read_failed=1;return -1;}
    *v=*reg_ptr(a);return 0;
}
static int cb_write(void *arg,uint32_t a,uint32_t v)
{
    assert(arg==(void *)0x1234);
    if(++events==fail_event){fail_address=a;return -1;}
    if(a==fail_write_address&&!address_write_failed){address_write_failed=1;return -1;}
    if(address_write_failed&&fail_cleanup_after_write&&a==0x18024208U){
        fail_cleanup_after_write=0;return -1;
    }
    if(a==0x18024200U){*reg_ptr(a)&=~v;return 0;} /* write-1-clear */
    if(a==0x1802420cU||a==0x18024280U)return 0;   /* pointer reset */
    *reg_ptr(a)=v;wfdma_model(a,v);return 0;
}
static int cb_read_dma(void *arg,uint32_t pa,uint32_t *v)
{
    assert(arg==(void *)0x1234&&pa>=DMA_BASE&&pa+4<=DMA_BASE+sizeof(dma));
    if(pa>=DMA_BASE+0x2200U+VENDOR_RX_EVENT_OFFSET&&
       pa<DMA_BASE+0x2200U+VENDOR_RX_EVENT_OFFSET+32U)++event_sample_reads;
    if(++events==fail_event){fail_address=pa;return -1;}
    *v=*(uint32_t *)&dma[pa-(uint32_t)DMA_BASE];return 0;
}
static int cb_write_dma(void *arg,uint32_t pa,uint32_t v)
{
    assert(arg==(void *)0x1234&&pa>=DMA_BASE&&pa+4<=DMA_BASE+sizeof(dma));
    if(++events==fail_event){fail_address=pa;return -1;}
    *(uint32_t *)&dma[pa-(uint32_t)DMA_BASE]=v;return 0;
}
static int cb_set_remap(void *arg,uint32_t v)
{
    assert(arg==(void *)0x1234);
    if(++events==fail_event){fail_address=0x18400120U;return -1;}
    remap_page[0x120/4]=v;return 0;
}
static void cb_delay(void *arg,unsigned us)
{
    assert(arg==(void *)0x1234&&(us==1000||us==10000));++waits;
}
static int cb_checkpoint(void *arg,const char *phase)
{
    assert(arg==(void *)0x1234&&phase);
    if(!strcmp(phase,"wfdma-fw-start")&&(legacy_rx_length||rx_capacity_override!=UINT32_MAX)){
        uint32_t rx_base=*reg_ptr(0x18024520U);
        struct vendor_rx_descriptor d=load_rx_descriptor(rx_base);
        if(legacy_rx_length){d.SDLen1=d.SDLen0;d.SDLen0=0;}
        else d.SDLen0=rx_capacity_override;
        memcpy(model_dma(rx_base,sizeof(d)),&d,sizeof(d));
    }
    ++checkpoints;return checkpoints==fail_checkpoint?-1:0;
}
static void reset_model(void)
{
    memset(regs,0,sizeof(regs));memset(remap_page,0,sizeof(remap_page));
    memset(wcir_page,0,sizeof(wcir_page));memset(dma,0,sizeof(dma));
    memset(dma+0x2200U,0xa5,64);dma[0x2200U+3840U]=0xa5;
    *reg_ptr(0x18024208U)=0x0010b870U;
    *reg_ptr(0x180243f4U)=512;*reg_ptr(0x18024524U)=512;
    memcpy(initial_regs,regs,sizeof(regs));
    memcpy(initial_remap,remap_page,sizeof(remap_page));
    events=fail_event=checkpoints=fail_checkpoint=waits=0;
    dma_enable_events=tx_kick_events=ready_events=gate_calls=0;
    stuck_tx=no_ready_event=gate_lost=0;
    fail_read_address=fail_write_address=0;
    address_read_failed=address_write_failed=fail_cleanup_after_write=0;
    event_packets=0;expected_event_word0=0;region_limit_ok=1;
    rx_rejected_events=event_sample_reads=poison_event_tail=legacy_rx_length=0;
    event_length=24;rx_capacity_override=completed_length_override=UINT32_MAX;
    completed_sdlen1=0;event_header_length=UINT32_MAX;
    if(!mcu){mcu=calloc(1,MCU_SIZE);assert(mcu);}
}
static void restored(void)
{
    for(unsigned i=0;i<sizeof(regs)/4;++i)assert(regs[i]==initial_regs[i]);
    for(unsigned i=0;i<sizeof(remap_page)/4;++i)assert(remap_page[i]==initial_remap[i]);
    assert(!(*reg_ptr(0x18024208U)&5));
}
static struct pearl_wfdma_io io={ (void *)0x1234,cb_ready,cb_read,cb_write,
    cb_read_dma,cb_write_dma,cb_set_remap,cb_delay,cb_checkpoint };
static struct pearl_wfdma_dyn_region regions[3];
static unsigned char region_bytes[3][0x8000];
static void default_regions(void)
{
    for(unsigned i=0;i<3;++i){
        for(unsigned j=0;j<sizeof(region_bytes[i]);++j)
            region_bytes[i][j]=(unsigned char)(i*37+j*11);
        regions[i].data=region_bytes[i];
        regions[i].address=0x400000U+i*0x1000U;
        regions[i].size=0x40U;
    }
}
static void verify_regions(void)
{
    for(unsigned i=0;i<3;++i)
        assert(!memcmp(mcu+regions[i].address,regions[i].data,regions[i].size));
}
static void verify_event_header(const struct pearl_wfdma_report *r,unsigned length)
{
    const uint8_t *bytes=(const uint8_t *)r->event_header;
    unsigned sampled=length<sizeof(r->event_header)?length:sizeof(r->event_header);
    for(unsigned i=0;i<sizeof(r->event_header);++i)
        assert(bytes[i]==(i<sampled?event_byte(i):0));
    assert(event_sample_reads==(sampled+3)/4);
}
int main(int argc,char **argv)
{
    struct pearl_wfdma_report r;
    verify_vendor_rx_abi();
    reset_model();default_regions();
    assert(pearl_wfdma_ring_test(&io,DMA_BASE,DMA_SIZE,&r)==1);
    assert(r.dma_enabled&&r.restored&&!r.failed_register&&r.tx_count==512&&r.rx_count==16);
    assert(dma_enable_events==1&&tx_kick_events==0);restored();

    reset_model();
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==1);
    assert(r.cmd_sent&&r.tx_done&&r.ready&&r.event_seen&&r.restored);
    assert(ready_events==1&&event_packets==1&&r.event_header[0]==expected_event_word0);
    /* EID 1/seq 1 carries INIT_EVENT_CMD_RESULT: status then CID. */
    assert(r.cmd_result_seen&&r.event_match&&r.cmd_status==0&&
        r.cmd_cid==0x7f&&r.cmd_seq==1);
    /* Post-ready normal-space query: capability event echoes seq 0x5A. */
    assert(r.query_seen&&r.query_eid==1&&r.query_seq==0x5A&&
        r.query_payload0==1U&&r.query_payload1==0x11223344U);
    assert(!r.failed_register);verify_regions();restored();

    /* Exercise the completed RXD length, including non-word-aligned tails,
     * the 32-byte diagnostic limit, and the full allocated RX capacity. Dirty
     * bytes after a short DMA write expose a missing partial-word mask. */
    const unsigned rx_lengths[]={1,3,4,24,31,32,33,3816};
    for(unsigned i=0;i<sizeof(rx_lengths)/sizeof(rx_lengths[0]);++i){
        reset_model();default_regions();event_length=rx_lengths[i];poison_event_tail=1;
        assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==1);
        assert(r.ready&&r.event_seen&&r.restored&&!r.failed_register);
        verify_event_header(&r,event_length);restored();
    }
    /* SDLen1 and the packet's own length are independent of completed SDLen0. */
    reset_model();default_regions();event_length=5;completed_sdlen1=0x3fffU;
    event_header_length=0xffffU;poison_event_tail=1;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==1);
    verify_event_header(&r,event_length);restored();

    /* Device completion faults must never read a body outside its allocation
     * or claim an event when the completed first segment is empty. */
    const unsigned bad_rx_lengths[]={0,3841,0x3fffU};
    for(unsigned i=0;i<sizeof(bad_rx_lengths)/sizeof(bad_rx_lengths[0]);++i){
        reset_model();default_regions();completed_length_override=bad_rx_lengths[i];
        assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
        assert(r.cmd_sent&&r.tx_done&&r.ready&&!r.event_seen&&r.restored&&
            r.failed_register==(uint32_t)(DMA_BASE+0x2104U)&&!event_sample_reads);
        restored();
    }
    reset_model();default_regions();completed_length_override=0;
    fail_read_address=0x180600f0U;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
    assert(r.failed_register==0x180600f0U&&r.restored&&!r.event_seen&&!event_sample_reads);
    restored();

    /* Reintroducing the original SDLen1 capacity error cannot make this
     * descriptor-driven model report READY. A 24-byte event also requires at
     * least 24 bytes in the descriptor's actual first buffer. */
    reset_model();default_regions();legacy_rx_length=1;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
    assert(rx_rejected_events==1&&!event_packets&&!ready_events&&r.tx_done&&
        !r.ready&&!r.event_seen&&r.restored&&r.failed_register==0x180600f0U);
    restored();
    reset_model();default_regions();rx_capacity_override=23;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
    assert(rx_rejected_events==1&&!event_packets&&!ready_events&&r.restored);restored();
    reset_model();default_regions();rx_capacity_override=48;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==1);
    assert(!rx_rejected_events&&event_packets==1&&ready_events==1&&r.restored);
    verify_event_header(&r,event_length);restored();

    reset_model();*reg_ptr(0x18024208U)|=1;initial_regs[0x208/4]|=1;
    assert(pearl_wfdma_ring_test(&io,DMA_BASE,DMA_SIZE,&r)==0);
    assert(!r.dma_enabled&&r.global_config==0x0010b871U);

    reset_model();stuck_tx=1;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
    assert(r.cmd_sent&&!r.tx_done&&r.restored&&r.failed_register==0x180243fcU);restored();

    reset_model();no_ready_event=1;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
    assert(r.cmd_sent&&r.tx_done&&!r.ready&&r.restored&&r.polls==3000&&
        r.failed_register==0x180600f0U);restored();

    /* Reproduce the native xaga119 failure at the third region's offset4000:
     * event sampling, remap restore and DMA shutdown must keep that address. */
    reset_model();default_regions();regions[2].size=0x4040;
    fail_write_address=0x18504000U;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
    assert(address_write_failed&&r.dyn_region==2&&r.dyn_offset==0x4000&&
        r.failed_register==0x18504000U&&!r.cmd_sent&&r.restored);restored();
    reset_model();default_regions();regions[2].size=0x4040;
    fail_read_address=0x18500004U;fail_write_address=0x18504000U;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
    assert(address_read_failed&&address_write_failed&&r.dyn_read_failed&&
        r.failed_register==0x18504000U&&!r.cmd_sent&&r.restored);restored();
    reset_model();default_regions();regions[2].size=0x4040;
    fail_write_address=0x18504000U;fail_cleanup_after_write=1;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==-1);
    assert(address_write_failed&&r.failed_register==0x18504000U&&!r.restored);
    reset_model();default_regions();regions[2].size=0x4040;
    fail_read_address=0x18500004U;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==1);
    assert(r.dyn_read_failed&&!r.failed_register&&r.cmd_sent&&r.tx_done&&r.ready);
    verify_regions();restored();
    reset_model();default_regions();

    reset_model();regions[1].size=PEARL_WFDMA_DYN_LIMIT+4;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);
    assert(r.restored&&tx_kick_events==0);restored();

    reset_model();regions[0].address=2;
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==0);restored();

    reset_model();gate_lost=1;
    assert(pearl_wfdma_ring_test(&io,DMA_BASE,DMA_SIZE,&r)==0&&events==0);

    reset_model();
    assert(pearl_wfdma_ring_test(&io,DMA_BASE,PEARL_WFDMA_LAYOUT_SIZE-1,&r)==0);
    assert(pearl_wfdma_ring_test(&io,DMA_BASE+2,DMA_SIZE,&r)==0);
    assert(pearl_wfdma_ring_test(&io,0xffffff0000000000ULL,0x1000,&r)==0);
    assert(pearl_wfdma_ring_test(&io,DMA_BASE,DMA_SIZE,NULL)==-1);
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,NULL,3,&r)==0);

    /* fail every register/DMA/remap access in the success path */
    reset_model();default_regions();
    assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r)==1);
    unsigned total=events;
    for(unsigned i=1;i<=total;++i){
        reset_model();fail_event=i;default_regions();
        int rc=pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r);
        assert(rc<=1);
        /* A fault on the write-only AP2WF readback is diagnostic, not fatal. */
        if(rc==1&&!r.dyn_read_failed)
            fprintf(stderr,"tolerated i=%u addr=%08x fail=%08x ev=%u ready=%u\n",
                i,fail_address,r.failed_register,r.event_seen,r.ready);
        if(rc==1)assert(r.dyn_read_failed&&r.restored);
        if(!rc)assert(r.restored||!r.dma_enabled);
    }
    for(unsigned i=1;i<=4;++i){
        reset_model();fail_checkpoint=i;
        int rc=pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,regions,3,&r);
        assert(rc<=0&&r.restored);
    }

    /* real N9 image: plain regions must reach MCU memory byte-exact */
    if(argc==2){
        FILE *f=fopen(argv[1],"rb");assert(f);
        assert(!fseek(f,0,SEEK_END));
        long length=ftell(f);assert(length>0);rewind(f);
        unsigned char *image=malloc((size_t)length);assert(image);
        assert(fread(image,1,(size_t)length,f)==(size_t)length);fclose(f);
        struct lk_wifi_image parsed;
        assert(!lk_wifi_connac_image(image,(lk_u64)length,&parsed));
        unsigned count=0;struct pearl_wfdma_dyn_region real[8];
        for(unsigned i=0;i<parsed.count;++i){
            const struct lk_wifi_region *reg=&parsed.regions[i];
            if((reg->features&0xc1U)||!reg->size)continue;
            real[count++]=(struct pearl_wfdma_dyn_region){image+reg->offset,
                reg->address,reg->size};
        }
        assert(count==3);
        assert(real[0].address==0x904000&&real[0].size==4784);
        assert(real[1].address==0x2201c00&&real[1].size==192);
        assert(real[2].address==0x404000&&real[2].size==31888);
        reset_model();
        assert(pearl_wfdma_start_n9(&io,DMA_BASE,DMA_SIZE,real,count,&r)==1);
        for(unsigned i=0;i<count;++i)
            assert(!memcmp(mcu+real[i].address,real[i].data,real[i].size));
        restored();free(image);
    }else region_limit_ok=0;
    printf("PASS: %sWFDMA rings/CMD/FW_START, vendor RXD ABI, descriptor-driven RX, RX length/tail/capacity boundaries, dyn window byte-exact, idle gate, stalled TX, ready timeout, bad region/size/base, %u I/O faults and 4 checkpoint faults\n",
        region_limit_ok?"real N9 regions, ":"",total);
    return 0;
}
