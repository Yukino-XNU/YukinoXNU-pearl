/* Exercise production live TX against a consuming 512-entry DMA ring. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../application/wifi/pearl_wfdma.c"

/* Four RX pools plus TX0's descriptor and 64 packet slots. */
static unsigned char memory[0x238000];
static unsigned next_slot=1,kicks,writes,stalled,unavailable;
static unsigned ready_checks,trace_arms;
static unsigned firmware_owned,owner_requests,owner_stuck;
static unsigned scheduler_reads,scheduler_ready=3;
static lk_u32 scheduler_read_fault;
static unsigned mcu_reads;
static lk_u32 mcu_read_fault;
static unsigned rx_producer[4],rx_published[4]={127,127,127,127},rx_updates;
static const unsigned char *expected;
static unsigned expected_bytes;
static const lk_u64 base=0xbd000000;

static unsigned char wifi_nvram[2048];
static unsigned wifi_nvram_bytes;
const void *pearl_nv_wifi_blob(unsigned *bytes)
{
    *bytes=wifi_nvram_bytes;
    return wifi_nvram;
}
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
    if(address==0x180600f0U){assert(!firmware_owned);*value=scheduler_ready;return 0;}
    if(address==0x18023610U||address==0x18023608U){
        assert(arg==memory&&!firmware_owned&&scheduler_ready==3);
        *value=address==mcu_read_fault?UINT32_MAX:address+mcu_reads;
        ++mcu_reads;
        return 0;
    }
    if(address>=0x18026000U&&address<0x18026200U){
        assert(arg==memory&&!firmware_owned&&scheduler_ready==3);
        ++scheduler_reads;
        switch(address){
        case 0x18026010U:*value=0xffe00000;break;
        case 0x1802601cU:*value=0x00180001;break;
        case 0x18026100U:*value=0x01230045;break;
        case 0x18026140U:*value=0x00100007;break;
        case 0x1802617cU:*value=0x00080002;break;
        case 0x18026020U:*value=0x02000010;break;
        case 0x1802605cU:*value=0x00300008;break;
        default:assert(0);
        }
        if(address==scheduler_read_fault)*value=UINT32_MAX;
        return 0;
    }
    for(unsigned ring=0;ring<4;++ring){
        if(address!=RX_RING(ring)+12)continue;
        assert(!firmware_owned);
        *value=rx_producer[ring];return 0;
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
    for(unsigned ring=0;ring<4;++ring){
        if(address!=RX_RING(ring)+8)continue;
        assert(value==(rx_published[ring]+1)%128);
        rx_published[ring]=value;++rx_updates;return 0;
    }
    assert(arg==memory&&address==TX_RING(TX_CMD_RING)+8);
    assert(value==(next_slot+1)%512);
    ++kicks;
    lk_u32 words[4];memcpy(words,memory+next_slot*16,sizeof(words));
    /* Independent descriptor/pool geometry from the live layout. */
    unsigned buffer=0x6000+(next_slot%16)*4096;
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

static lk_u32 boot_regs[1024],boot_remap,boot_window,boot_ready;
static lk_u32 boot_dmashdl[0x78/4],boot_dmashdl_original[0x78/4];
static unsigned boot_commands,boot_events,boot_fault,boot_dmashdl_writes;
static int boot_dmashdl_enabled,boot_dmashdl_restore_fault;
enum {
    BOOT_OK, BOOT_WRONG_SEQUENCE, BOOT_BAD_CAL_STATUS,
    BOOT_BAD_CAL_LENGTH, BOOT_NOT_READY, BOOT_DMA_BUSY,
    BOOT_DMASHDL_SNAPSHOT, BOOT_DMASHDL_WRITE, BOOT_DMASHDL_READBACK
};

static int boot_read(void *arg,lk_u32 address,lk_u32 *value)
{
    assert(arg==memory);
    if(address==AP2WF_REMAP)*value=boot_remap;
    else if(address==PEARL_WFDMA_DYN_WINDOW)*value=boot_window;
    else if(address==WFDMA_READY_REG)*value=boot_ready;
    else if(address>=0x18026000U&&address<0x18026078U){
        if(boot_fault==BOOT_DMASHDL_SNAPSHOT&&address==0x1802606cU)return -1;
        *value=boot_dmashdl[(address-0x18026000U)/4];
    }
    else {
        assert(address>=0x18024000U&&address<0x18025000U);
        *value=boot_regs[(address-0x18024000U)/4];
    }
    return 0;
}

static void boot_reply(unsigned seq,int calibrate)
{
    unsigned slot=boot_events++;
    lk_u32 desc=0x5000+slot*16U;
    lk_u32 buffer=0x116000+slot*4096U;
    lk_u32 flags=(60U<<16)|DESC_DMADONE;
    memcpy(memory+desc+4,&flags,4);
    unsigned char *frame=memory+buffer;
    memset(frame,0,60);
    frame[28]=5;
    frame[29]=(unsigned char)seq;
    put32(frame+32,0x556789aa);
    frame[36]=1;
    frame[37]=1;
    put16(frame+38,20);
    put16(frame+40,calibrate?1:0);
    put16(frame+42,boot_fault==BOOT_BAD_CAL_LENGTH&&calibrate?17:16);
    frame[44]=calibrate?0x81:0;
    frame[45]=boot_fault==BOOT_BAD_CAL_STATUS&&calibrate;
    boot_regs[(RX_RING(2)+12-0x18024000U)/4]=boot_events;
}

static int boot_write(void *arg,lk_u32 address,lk_u32 value)
{
    assert(arg==memory);
    if(address>=0x18026000U&&address<0x18026078U){
        assert(!(boot_regs[(WFDMA_GLO_CFG-0x18024000U)/4]&(GLO_TX_EN|GLO_RX_EN)));
        unsigned index=(address-0x18026000U)/4;
        ++boot_dmashdl_writes;
        if(boot_dmashdl_restore_fault&&address==0x1802605cU)return -1;
        boot_dmashdl[index]=value;
        if(boot_dmashdl_writes==4&&boot_fault==BOOT_DMASHDL_WRITE)return -1;
        if(boot_dmashdl_writes==4&&boot_fault==BOOT_DMASHDL_READBACK)boot_dmashdl[index]^=1;
        return 0;
    }
    if(address==PEARL_WFDMA_DYN_WINDOW){
        assert(boot_commands==2&&boot_remap==0x904000);
        boot_window=value;
        return 0;
    }
    assert(address>=0x18024000U&&address<0x18025000U);
    if(boot_fault==BOOT_DMA_BUSY&&boot_commands==1){
        assert(address!=WFDMA_RST_DTX&&address!=WFDMA_RST_DRX);
        if(address==WFDMA_GLO_CFG)value|=GLO_TX_BUSY;
    }
    boot_regs[(address-0x18024000U)/4]=value;
    if(address==WFDMA_GLO_CFG&&(value&GLO_TX_EN)){
        for(unsigned ring=0;ring<4;++ring){
            unsigned reg=(0x500U+ring*0x10U)/4;
            assert(boot_regs[reg]==base+0x4000U+ring*0x800U);
            assert(boot_regs[reg+1]==128&&boot_regs[reg+2]==127);
            assert(boot_regs[(0x680U+ring*4U)/4]==0x00400000U*ring+4U);
        }
        assert(boot_regs[0x600U/4]==0x02000004U);
        assert(boot_regs[0x63cU/4]==0x02c00004U);
    }
    if(address==WFDMA_GLO_CFG&&(value&GLO_TX_EN)&&boot_dmashdl_enabled){
        assert(boot_dmashdl[0x08/4]==0xa7048007U);
        assert(boot_dmashdl[0x0c/4]==0xa7a00000U);
        assert(boot_dmashdl[0x10/4]==0xfff00000U);
        assert(boot_dmashdl[0x1c/4]==0xa0180001U);
        assert(boot_dmashdl[0x20/4]==0xa2000010U);
        assert(boot_dmashdl[0x2c/4]==0xa1ff0010U);
        assert(boot_dmashdl[0x30/4]==0xa0000000U);
        assert(boot_dmashdl[0x5c/4]==0xa0300030U);
        assert(boot_dmashdl[0x60/4]==0x21112000U);
        assert(boot_dmashdl[0x6c/4]==0x11111000U);
        assert(boot_dmashdl[0x70/4]==0x76543210U);
        assert(boot_dmashdl[0x74/4]==0xfedcba98U);
    }
    if(address!=TX_RING(TX_CMD_RING)+8||!value)return 0;
    assert(value==++boot_commands&&value<=3);
    unsigned char *desc=memory+(value-1)*16U;
    lk_u32 packet_pa,flags;
    memcpy(&packet_pa,desc,4);
    memcpy(&flags,desc+4,4);
    assert(packet_pa==base+0x2000);
    const unsigned char *p=memory+(packet_pa-(lk_u32)base);
    unsigned length=value==1?508:value==2?516:72;
    assert(flags==((length<<16)|TXD_LASTSEC0));
    assert(get16(p)==length&&p[6]==1&&get16(p+32)==length-32);
    assert(p[36]==(value<3?8:0x41)&&p[37]==0xa0&&p[38]==0&&p[39]==value);
    flags|=DESC_DMADONE;memcpy(desc+4,&flags,4);
    boot_regs[(TX_RING(TX_CMD_RING)+12-0x18024000U)/4]=value;
    if(value==3){
        assert(boot_window==0x12345678&&boot_remap==0x2000000);
        for(unsigned i=64;i<72;++i)assert(!p[i]);
        if(boot_fault!=BOOT_NOT_READY)boot_ready=3;
        return 0;
    }
    assert(get16(p+64)==0x89aa&&get16(p+66)==0x5567);
    assert(p[68]==value+2&&p[69]==1&&get16(p+70)==length-72);
    p+=72;
    if(value==2){
        assert(get16(p)==1&&get16(p+2)==4&&p[4]==1);
        assert(!p[5]&&!p[6]&&!p[7]);p+=8;
    }
    assert(get16(p)==0&&get16(p+2)==280);
    assert(p[4]==7&&p[57]==8&&p[124]==9&&p[215]==21);
    assert(p[217]==0&&p[218]==21&&p[282]==0&&p[283]==0);
    p+=284;
    assert(get16(p)==2&&get16(p+2)==104);
    for(unsigned i=4;i<108;++i)assert(!p[i]);
    p+=108;
    assert(get16(p)==3&&get16(p+2)==40&&get16(p+4)==0x6895);
    for(unsigned i=6;i<44;++i)assert(!p[i]);
    if(boot_fault==BOOT_DMA_BUSY)return 0;
    if(value==1)boot_reply(0x99,0); /* Stale response must be recycled. */
    if(boot_fault!=BOOT_WRONG_SEQUENCE||value!=1)
        boot_reply(value,value==2);
    return 0;
}

static int boot_set_remap(void *arg,lk_u32 value)
{assert(arg==memory);boot_remap=value;return 0;}
static int boot_checkpoint(void *arg,const char *phase)
{assert(arg==memory&&strstr(phase,"wfdma-live-")==phase);return 0;}
static void boot_wait(void *arg,unsigned us)
{assert(arg==memory&&(us==1000||us==20000));}

static void check_phy_boot(void)
{
    struct pearl_wfdma_report report;
    struct pearl_wfdma_io io={memory,ready_test,boot_read,boot_write,
        read_dma_test,write_dma_test,boot_set_remap,boot_wait,boot_checkpoint};
    const unsigned char code[]={0x78,0x56,0x34,0x12};
    const struct pearl_wfdma_dyn_region region={code,0x904000,sizeof(code)};
    live=(struct live_context){0};
    assert(pearl_wfdma_live_start(&io,base,sizeof(memory),&region,1,0,&report)==0);
    assert(!report.phy_stage&&!boot_commands);
    wifi_nvram[4]=2;wifi_nvram[9]=1;
    wifi_nvram[257]=3;wifi_nvram[259]=1;
    const unsigned tags[][2]={{7,50},{8,64},{9,88},{10,64},{21,64}};
    unsigned at=262;
    for(unsigned i=0;i<sizeof(tags)/sizeof(tags[0]);++i){
        wifi_nvram[at]=(unsigned char)tags[i][0];
        wifi_nvram[at+1]=(unsigned char)tags[i][1];
        memset(wifi_nvram+at+3,(int)tags[i][0],tags[i][1]);
        at+=3+tags[i][1];
    }
    put16(wifi_nvram+260,at-256);
    wifi_nvram_bytes=sizeof(wifi_nvram);
    for(boot_fault=BOOT_OK;boot_fault<=BOOT_DMA_BUSY;++boot_fault){
        memset(boot_regs,0,sizeof(boot_regs));
        for(unsigned ring=0;ring<4;++ring)
            boot_regs[(RX_RING(ring)-0x18024000U)/4]=0x1357+ring;
        boot_regs[(RX_EXT(3)-0x18024000U)/4]=0x1234;
        boot_remap=0x2000000;
        boot_ready=boot_window=boot_commands=boot_events=0;
        int result=pearl_wfdma_live_start(&io,base,sizeof(memory),&region,1,0,&report);
        if(boot_fault==BOOT_OK){
            assert(result==1&&report.phy_stage==4&&report.phy_event==0x81);
            assert(!report.phy_status&&report.ready&&live.tx_next==3);
            assert(live.rx_cidx[2]==2&&pearl_wfdma_live_get());
            assert(pearl_wfdma_live_stop(pearl_wfdma_live_get())==0);
        }else{
            assert(result==(boot_fault==BOOT_DMA_BUSY?-1:0));
            assert(!report.ready&&!pearl_wfdma_live_get());
            assert(report.restored==(boot_fault!=BOOT_DMA_BUSY));
            assert(boot_commands==(boot_fault==BOOT_NOT_READY?3:
                boot_fault==BOOT_WRONG_SEQUENCE||boot_fault==BOOT_DMA_BUSY?1:2));
            assert(report.phy_stage==(boot_fault==BOOT_NOT_READY?4:
                boot_fault==BOOT_WRONG_SEQUENCE||boot_fault==BOOT_DMA_BUSY?1:3));
        }
        if(boot_fault!=BOOT_DMA_BUSY){
            for(unsigned ring=0;ring<4;++ring)
                assert(boot_regs[(RX_RING(ring)-0x18024000U)/4]==0x1357+ring);
            assert(boot_regs[(RX_EXT(3)-0x18024000U)/4]==0x1234);
        }
    }
    assert(!boot_dmashdl_writes);

    const unsigned dmashdl_cases[]={BOOT_OK,BOOT_NOT_READY,BOOT_DMASHDL_SNAPSHOT,
                                   BOOT_DMASHDL_WRITE,BOOT_DMASHDL_READBACK};
    for(unsigned i=0;i<sizeof(dmashdl_cases)/sizeof(dmashdl_cases[0]);++i){
        boot_fault=dmashdl_cases[i];
        memset(boot_regs,0,sizeof(boot_regs));
        for(unsigned n=0;n<sizeof(boot_dmashdl)/sizeof(boot_dmashdl[0]);++n)
            boot_dmashdl[n]=0xa7a10000U;
        memcpy(boot_dmashdl_original,boot_dmashdl,sizeof(boot_dmashdl));
        boot_remap=0x2000000;
        boot_ready=boot_window=boot_commands=boot_events=boot_dmashdl_writes=0;
        boot_dmashdl_enabled=1;
        int result=pearl_wfdma_live_start(&io,base,sizeof(memory),&region,1,1,&report);
        assert(result==(boot_fault==BOOT_OK));
        if(boot_fault==BOOT_OK){
            struct pearl_wfdma_live *owner=pearl_wfdma_live_get();
            assert(owner&&boot_commands==3&&boot_dmashdl_writes==26);
            boot_dmashdl_restore_fault=1;
            assert(pearl_wfdma_live_stop(owner)==-1&&pearl_wfdma_live_get()==owner);
            boot_dmashdl_restore_fault=0;
            assert(pearl_wfdma_live_stop(owner)==0&&!pearl_wfdma_live_get());
        }else{
            assert(report.restored);
            assert(boot_commands==(boot_fault==BOOT_NOT_READY?3:0));
            if(boot_fault==BOOT_DMASHDL_SNAPSHOT)
                assert(!boot_dmashdl_writes&&report.failed_register==0x1802606cU);
            if(boot_fault==BOOT_DMASHDL_WRITE||boot_fault==BOOT_DMASHDL_READBACK)
                assert(boot_dmashdl_writes==8&&report.failed_register==0x18026024U);
        }
        assert(!memcmp(boot_dmashdl,boot_dmashdl_original,sizeof(boot_dmashdl)));
    }
}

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
    for(unsigned i=0x2000;i<0x6000;++i)assert(memory[i]==0xa5);
    for(unsigned i=0x16000;i<sizeof(memory);++i)assert(memory[i]==0xa5);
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
    for(unsigned ring=0;ring<4;++ring){
        live.rx_cidx[ring]=127;
        rx_producer[ring]=2;
        for(unsigned i=0;i<rx_producer[ring];++i){
            unsigned desc=0x4000+ring*0x800+i*16;
            unsigned buffer=0x16000+ring*0x80000+i*4096;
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
    for(unsigned i=0;i<8;++i){
        assert(pearl_wfdma_live_poll(owner,received,sizeof(received),&bytes,&ring)==1);
        unsigned expected_ring=i/2,index=i%2;
        assert(ring==expected_ring&&bytes==68);
        for(unsigned j=0;j<bytes;++j)assert(received[j]==0x50+expected_ring+index);
        assert(rx_published[expected_ring]==index&&rx_updates==i+1);
    }
    assert(pearl_wfdma_live_poll(owner,received,sizeof(received),&bytes,&ring)==0&&bytes==0);
    assert(owner_requests==before_rx+10);
    live.report.failed_register=0;
    rx_producer[0]=128;
    assert(pearl_wfdma_live_poll(owner,received,sizeof(received),&bytes,&ring)==-1);
    assert(!bytes&&rx_updates==8&&live.report.failed_register==RX_RING(0)+12);
    struct pearl_wfdma_dmashdl_status scheduler;
    unsigned dma_writes=writes,owner_writes=owner_requests;
    firmware_owned=1;
    assert(pearl_wfdma_live_dmashdl_status(owner,&scheduler)==0);
    assert(scheduler_reads==7&&writes==dma_writes&&owner_requests==owner_writes+1);
    assert(scheduler.page_status==0x01230045&&scheduler.refill==0xffe00000);
    assert(scheduler.packet_max==0x00180001&&scheduler.group0==0x00100007);
    assert(scheduler.group15==0x00080002&&scheduler.quota0==0x02000010&&scheduler.quota15==0x00300008);
    scheduler_ready=1;
    assert(pearl_wfdma_live_dmashdl_status(owner,&scheduler)==-1&&scheduler_reads==7);
    scheduler_ready=3;scheduler_read_fault=0x18026010U;
    assert(pearl_wfdma_live_dmashdl_status(owner,&scheduler)==-1&&scheduler_reads==9);
    assert(live.report.failed_register==RX_RING(0)+12&&writes==dma_writes);
    struct pearl_wfdma_mcu_status mcu={0};
    owner_writes=owner_requests;
    firmware_owned=1;
    assert(pearl_wfdma_live_mcu_status(owner,&mcu)==-1&&!mcu_reads);
    firmware_owned=0;
    scheduler_ready=1;
    assert(pearl_wfdma_live_mcu_status(owner,&mcu)==-1&&!mcu_reads);
    scheduler_ready=3;
    assert(pearl_wfdma_live_mcu_status(owner,&mcu)==0&&mcu_reads==6);
    assert(mcu.pc[0]==0x18023610U&&mcu.pc[2]==0x18023614U);
    assert(mcu.gpr[0]==0x18023609U&&mcu.gpr[2]==0x1802360dU);
    mcu_read_fault=0x18023608U;
    assert(pearl_wfdma_live_mcu_status(owner,&mcu)==-1&&mcu_reads==8);
    assert(mcu.pc[0]==0x18023610U&&owner_requests==owner_writes&&writes==dma_writes);
    assert(live.report.failed_register==RX_RING(0)+12);
    check_phy_boot();
    puts("PASS: live rings, PHY and FW_START, safe cleanup, read-only MCU sampling");
    return 0;
}
