/* Exercise production live TX against a consuming 512-entry DMA ring. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../application/wifi/pearl_wfdma.c"

static unsigned char memory[0xa5000];
static unsigned next_slot=1,kicks,writes,stalled,unavailable;
static unsigned ready_checks,trace_arms;
static unsigned firmware_owned,owner_requests,owner_stuck;
static unsigned rx_producer[2],rx_published[2]={127,15},rx_updates;
static const unsigned char *expected;
static unsigned expected_bytes;
static const lk_u64 base=0xbd000000;

const void *pearl_nv_wifi_blob(unsigned *bytes){*bytes=0;return NULL;}
static int ready_test(void *arg){assert(arg==memory);++ready_checks;return !unavailable;}
static int checkpoint_test(void *arg,const char *phase){
    assert(arg==memory&&!strcmp(phase,"runtime-rx-trace"));++trace_arms;return 0;
}
static int read_dma_test(void *arg,lk_u32 off,lk_u32 *value){
    assert(off>=base);off-=(lk_u32)base;
    assert(arg==memory&&!(off&3)&&off<=sizeof(memory)-4);
    memcpy(value,memory+off,4);return 0;
}
static int write_dma_test(void *arg,lk_u32 off,lk_u32 value){
    assert(off>=base);off-=(lk_u32)base;
    assert(arg==memory&&!(off&3)&&off<=sizeof(memory)-4);
    ++writes;memcpy(memory+off,&value,4);return 0;
}
static int read_reg_test(void *arg,lk_u32 address,lk_u32 *value){
    if(address==0x18060010U){assert(arg==memory);*value=firmware_owned?4:0;return 0;}
    if(address==RX_RING(0)+12||address==RX_RING(2)+12){
        assert(!firmware_owned);
        *value=rx_producer[address==RX_RING(2)+12];return 0;
    }
    assert(arg==memory&&address==TX_RING(TX_CMD_RING)+12);
    *value=next_slot;return 0;
}
static int write_reg_test(void *arg,lk_u32 address,lk_u32 value){
    if(address==0x18060010U){
        assert(arg==memory&&value==2);++owner_requests;
        if(!owner_stuck)firmware_owned=0;
        return 0;
    }
    if(address==RX_RING(0)+8||address==RX_RING(2)+8){
        unsigned ring=address==RX_RING(2)+8,count=ring?16:128;
        assert(value==(rx_published[ring]+1)%count);
        rx_published[ring]=value;++rx_updates;return 0;
    }
    assert(arg==memory&&address==TX_RING(TX_CMD_RING)+8);
    assert(value==(next_slot+1)%512);
    ++kicks;
    lk_u32 words[4];memcpy(words,memory+next_slot*16,sizeof(words));
    /* Independent descriptor/pool geometry from the live layout. */
    unsigned buffer=0x5000+(next_slot%16)*4096;
    assert(words[0]==base+buffer);
    assert(words[1]==((expected_bytes<<16)|(1U<<30)));
    assert(words[2]==0&&words[3]==0);
    assert(!memcmp(memory+buffer,expected,expected_bytes));
    if(!stalled){
        words[1]|=1U<<31;memcpy(memory+next_slot*16,words,sizeof(words));
        next_slot=value;
    }
    return 0;
}
static void wait_test(void *arg,unsigned us){assert(arg==memory&&us==1000);}
int main(void){
    memset(memory,0xa5,sizeof(memory));
    live=(struct live_context){0};live.started=1;live.tx_next=1;
    live.io=(struct pearl_wfdma_io){.context=memory,.ready=ready_test,
        .read32=read_reg_test,.write32=write_reg_test,.read_dma=read_dma_test,
        .write_dma=write_dma_test,.delay_us=wait_test,.checkpoint=checkpoint_test};
    live.c=(struct context){&live.io,&live.report,base,sizeof(memory),0};
    struct pearl_wfdma_live *owner=pearl_wfdma_live_get();assert(owner);
    pearl_wfdma_live_trace_begin(owner);
    assert(trace_arms==1&&!ready_checks);
    unsigned char packet[1564];expected=packet;expected_bytes=sizeof(packet);
    unsigned slot;
    /* Cross both the 16-buffer boundary and the hardware ring wrap. */
    for(unsigned i=1;i<=529;++i){
        for(unsigned j=0;j<sizeof(packet);++j)packet[j]=(unsigned char)(i+j);
        assert(pearl_wfdma_live_send(owner,packet,sizeof(packet),&slot)==0&&slot==i%512);
    }
    assert(kicks==529&&next_slot==18&&live.report.cmd_sent==529);
    /* Neither the firmware packet nor RX descriptors may be overwritten. */
    for(unsigned i=0x2000;i<0x5000;++i)assert(memory[i]==0xa5);
    for(unsigned i=0x15000;i<sizeof(memory);++i)assert(memory[i]==0xa5);
    unsigned before=writes;
    assert(pearl_wfdma_live_send(owner,packet,4097,NULL)==-1);
    assert(pearl_wfdma_live_send(owner,NULL,sizeof(packet),NULL)==-1);
    assert(pearl_wfdma_live_send(owner,packet,0,NULL)==-1);
    assert(writes==before);
    unavailable=1;
    assert(pearl_wfdma_live_send(owner,packet,sizeof(packet),NULL)==-1);
    assert(writes==before);unavailable=0;
    firmware_owned=1;
    assert(pearl_wfdma_live_send(owner,packet,sizeof(packet),&slot)==0&&slot==18);
    assert(owner_requests==1&&!firmware_owned&&next_slot==19);
    before=writes;firmware_owned=owner_stuck=1;
    assert(pearl_wfdma_live_send(owner,packet,sizeof(packet),&slot)==-1&&slot==19);
    assert(writes==before&&owner_requests==2&&next_slot==19);
    firmware_owned=owner_stuck=0;
    live.report.failed_register=0;
    stalled=1;
    assert(pearl_wfdma_live_send(owner,packet,sizeof(packet),&slot)==-1&&slot==19);
    assert(next_slot==19&&live.report.cmd_sent==530);
    assert(live.report.failed_register==TX_RING(TX_CMD_RING)+12);
    before=writes;
    unsigned kicks_before=kicks;
    assert(pearl_wfdma_live_send(owner,packet,sizeof(packet),&slot)==-1&&slot==19);
    assert(writes==before&&kicks==kicks_before&&next_slot==19);
    lk_u32 completed=(sizeof(packet)<<16)|TXD_LASTSEC0|DESC_DMADONE;
    memcpy(memory+19*16+4,&completed,sizeof(completed));
    next_slot=20;stalled=0;
    assert(pearl_wfdma_live_send(owner,packet,sizeof(packet),&slot)==0&&slot==20);
    assert(kicks==kicks_before+1&&next_slot==21&&live.report.cmd_sent==532);
    /* Short RX batches must immediately return every consumed descriptor. */
    live.rx_cidx[0]=127;live.rx_cidx[1]=15;
    rx_producer[0]=3;rx_producer[1]=2;
    for(unsigned ring=0;ring<2;++ring){
        for(unsigned i=0;i<rx_producer[ring];++i){
            unsigned desc=(ring?0x4800:0x4000)+i*16;
            unsigned buffer=(ring?0x95000:0x15000)+i*4096;
            lk_u32 words[4]={(lk_u32)(base+buffer),(68U<<16)|(1U<<31),0,0};
            memcpy(memory+desc,words,sizeof(words));memset(memory+buffer,0x50+ring+i,68);
        }
    }
    unsigned char received[80];unsigned bytes,ring;
    unsigned before_rx=owner_requests;
    before=writes;firmware_owned=owner_stuck=1;
    assert(pearl_wfdma_live_poll(owner,received,sizeof(received),&bytes,&ring)==-1);
    assert(writes==before&&rx_updates==0);
    owner_stuck=0;
    for(unsigned i=0;i<5;++i){
        assert(pearl_wfdma_live_poll(owner,received,sizeof(received),&bytes,&ring)==1);
        unsigned event=i>=3,index=event?i-3:i;
        assert(ring==(event?2:0)&&bytes==68);
        for(unsigned j=0;j<bytes;++j)assert(received[j]==0x50+event+index);
        assert(rx_published[event]==index&&rx_updates==i+1);
    }
    assert(pearl_wfdma_live_poll(owner,received,sizeof(received),&bytes,&ring)==0&&bytes==0);
    assert(owner_requests==before_rx+7);
    live.report.failed_register=0;
    rx_producer[0]=128;
    assert(pearl_wfdma_live_poll(owner,received,sizeof(received),&bytes,&ring)==-1);
    assert(!bytes&&rx_updates==5&&live.report.failed_register==RX_RING(0)+12);
    puts("PASS: live TX ring/pool wrap, DMA bounds, ownership wake/timeout, TX timeout and immediate short-batch RX recycling");
    return 0;
}
