/* DMA consumption never releases a cut-through payload before RX3 TX-free. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../application/wifi/pearl_wfdma.c"
static unsigned char memory[0x238000];
static unsigned didx,kicks,writes,doorbell_fault;
static const lk_u64 base=0xbd000000;
static int ready(void *ctx){assert(ctx==memory);return 1;}
static int reg_read(void *ctx,lk_u32 addr,lk_u32 *v){
    assert(ctx==memory);assert(addr==0x18060010U || addr==TX_RING(0)+12);
    *v=addr==0x18060010U ? 0:didx;return 0;
}
static int reg_write(void *ctx,lk_u32 addr,lk_u32 v){
    assert(ctx==memory && addr==TX_RING(0)+8);++kicks;
    unsigned at=LIVE_TX0_DESC_OFF+live.tx0_next*16U;lk_u32 desc[4];memcpy(desc,memory+at,16);
    assert(desc[1]==((64U<<16)|(1U<<30)) && !desc[2] && !desc[3]);
    unsigned off=desc[0]-(unsigned)base;assert(off>=0x218000 && off<=sizeof(memory)-2048);
    lk_u32 words[16];memcpy(words,memory+off,64);
    assert((words[0]&65535)==92 && (words[0]>>16)==10);
    assert(words[1]==(5U|(1U<<10)|(1U<<15)|(1U<<31)) && !(words[2]&(1U<<10)));
    assert(words[10]==desc[0]+64 && words[11]==(60|0x8000));
    assert(words[8]&0x8000);assert(words[3]==((7U<<11)|2));
    assert(v==(live.tx0_next+1U)%128);
    didx=v;desc[1]|=1U<<31;memcpy(memory+at,desc,16);
    return doorbell_fault ? -1:0;
}
static int dma_read(void *ctx,lk_u32 addr,lk_u32 *v){assert(ctx==memory && addr>=base && addr+4<=base+sizeof(memory));memcpy(v,memory+addr-base,4);return 0;}
static int dma_write(void *ctx,lk_u32 addr,lk_u32 v){assert(ctx==memory && addr>=base && addr+4<=base+sizeof(memory));memcpy(memory+addr-base,&v,4);++writes;return 0;}
static void release(struct pearl_wfdma_live *owner,unsigned token,unsigned ver){
    unsigned char p[16]={0};unsigned n=ver==0 ? 12:ver==3 ? 16:12;
    put32(p,n|(1U<<16)|(6U<<27));put32(p+4,ver<<16);
    if(ver==3){put32(p+8,1U<<31);put32(p+12,token<<16);}else put32(p+8,token);
    assert(!pearl_wfdma_live_tx_complete(owner,p,n));
}
int main(void){
    memset(memory,0xa5,sizeof(memory));live=(struct live_context){0};live.started=1;
    live.io=(struct pearl_wfdma_io){.context=memory,.ready=ready,.read32=reg_read,.write32=reg_write,.read_dma=dma_read,.write_dma=dma_write};
    live.c=(struct context){&live.io,&live.report,base,sizeof(memory),0};
    struct pearl_wfdma_live *owner=pearl_wfdma_live_get();unsigned char eth[60]={0};eth[0]=255;
    for(unsigned i=0;i<64;++i){eth[14]=i;assert(!pearl_wfdma_live_data(owner,eth,sizeof(eth),1));assert(live.tx0_used[i]);}
    assert(didx==64 && kicks==64);unsigned before=writes;
    assert(pearl_wfdma_live_data(owner,eth,sizeof(eth),1)==-16 && writes==before);
    for(unsigned i=0;i<64;++i)assert(memory[0x218000+i*2048+64+14]==i);
    unsigned char bad[12]={0};put32(bad,12|(2U<<16)|(6U<<27));put32(bad+4,2U<<16);put32(bad+8,0);
    assert(pearl_wfdma_live_tx_complete(owner,bad,sizeof(bad))<0);
    assert(live.tx0_used[0] && live.tx0_used[1]);
    release(owner,0,2);assert(!live.tx0_used[0]);
    assert(!pearl_wfdma_live_data(owner,eth,sizeof(eth),1));assert(live.tx0_ids[0]==64 && live.tx0_used[0]);
    release(owner,0,3);assert(live.tx0_used[0]); /* Duplicate belongs to the old buffer generation. */
    release(owner,64,0);assert(!live.tx0_used[0]);
    for(unsigned i=1;i<64;++i)release(owner,i,i%4);
    for(unsigned i=0;i<300;++i){assert(!pearl_wfdma_live_data(owner,eth,sizeof(eth),1));release(owner,live.tx0_ids[0],i%4);}
    assert(kicks==365 && didx==365%128);
    doorbell_fault=1;assert(pearl_wfdma_live_data(owner,eth,sizeof(eth),1)<0 && live.tx0_fault && live.tx0_used[0]);
    before=writes;assert(pearl_wfdma_live_data(owner,eth,sizeof(eth),1)<0 && writes==before);
    puts("PASS TX0 payload ownership, ring wrap, 64-buffer backpressure, malformed/duplicate TX-free and uncertain doorbell fence");
}
