/* SPDX-License-Identifier: MIT */
/* Host WFDMA0 setup for the SOC7_0 N9 firmware handoff.
 * Register/field contract:
 *   - gen4m asicConnac2xWfdmaConfig/asicConnac2xWfdmaTxRingExtCtrl,
 *     halWpdmaInitTxRing/halWpdmaInitRxRing,
 *     soc7_0SetRxRingHwAddr (CMD ring15, FWDL ring16, EVT ring2);
 *   - downloadImgByDynMemMap: AP2WF remap 0x18400120 + 0x18500000 window;
 *   - wlanRamCodeDynMemMapSendComplete: INIT_CMD_ID_DYN_MEM_MAP_FW_FINISH
 *     (0x41) over the CMD ring, INIT_WIFI_CMD 0xA0, then WLAN ready bit.
 * No FWDL ring, interrupt, RF, PMIC, key or calibration access. */
#include <lk/pearl_wifi_wfdma.h>

#define WFDMA_INT_STA 0x18024200U
#define WFDMA_INT_ENA 0x18024204U
#define WFDMA_GLO_CFG 0x18024208U
#define WFDMA_RST_DTX 0x1802420cU
#define WFDMA_RST_DRX 0x18024280U
#define TX_RING(n) (0x18024300U + (n) * 0x10U)
#define RX_RING(n) (0x18024500U + (n) * 0x10U)
#define TX_EXT(n) (0x18024600U + (n) * 4U)
#define TX_CMD_RING 15U
#define RX_EVT_RING 2U
#define TX_EXT_CMD TX_EXT(15)
#define RX_EXT_EVT 0x18024680U
#define RX_EXT_PREFETCH 0x18024684U
#define RX_EXT_DATA0 0x18024688U
/* soc7_0asicConnac2xWfdmaManualPrefetch values for the only rings used
 * here: RX ring2 (EVT) and TX ring15 (AP CMD). */
#define TX_EXT_DISP 0x02c00004U
#define RX_EXT_DISP 0x00000004U
#define RX_EXT_PREFETCH_VALUE 0x00400004U
#define RX_EXT_EVT_VALUE 0x00800004U
#define GLO_TX_EN 0x1U
#define GLO_TX_BUSY 0x2U
#define GLO_RX_EN 0x4U
#define GLO_RX_BUSY 0x8U
#define GLO_PDMA_BT_SIZE 0x30U
#define GLO_TX_WB_DDONE 0x40U
#define GLO_FIFO_LITTLE_ENDIAN 0x1000U
#define GLO_CHAIN 0x8000U
#define GLO_OMIT_RX_INFO_PFET2 (1U<<21)
#define GLO_OMIT_RX_INFO (1U<<27)
/* asicConnac2xWfdmaControl: UMAC does not accept the extra 16-byte TXINFO.
 * With this bit clear the DMA prefixes it to every command and the MCU no
 * longer finds INIT_WIFI_CMD at offset 32 (observed: TXDMADONE, no event). */
#define GLO_OMIT_TX_INFO (1U<<28)
#define GLO_CLK_GATE_DIS (1U<<30)
/* SOC7_0 HAL_WIFI_FUNC_READY_CHECK: CONN_CFG_ON + 0xF0 (chip 0x7C0600F0,
 * AXI window 0x180600F0), sw_ready_bits WIFI_FUNC_NO_CR4_READY_BITS=3 at
 * shift 0. This is not the legacy WCIR bit21 used by older chips. */
#define WFDMA_READY_REG 0x180600f0U
#define WFDMA_READY_BITS 0x3U
#define AP2WF_REMAP 0x18400120U
#define TX_DESC_OFF 0x0000U
#define CMD_PKT_OFF 0x2000U
#define CMD_PKT2_OFF 0x2400U
#define RX_DESC_OFF 0x2100U
#define RX_BUF_OFF 0x2200U
#define RX_EVENT_OFFSET 24U
#define TX_RING_WORDS (PEARL_WFDMA_TX_RING_SIZE * 4U)
#define RX_RING_WORDS (PEARL_WFDMA_RX_RING_SIZE * 4U)
#define FW_START_CMD 0x41U
/* Normal command space after FW start. CID 3 (INIT_CMD_ID_ACCESS_REG) is
 * CMD_ID_SCAN_REQ_V2 there and produced a real SCAN_DONE in xaga128. */
#define NIC_CAPABILITY_CMD 0x80U
#define QUERY_SEQ 0x5AU
#define INIT_PKT_TYPE 0xA0U
#define INIT_PKT_FT_CMD 0x2U
#define HEADER_FORMAT_COMMAND 1U
#define TXD_BYTES 32U
#define TX_HEADER_BYTES 32U
/* TXD_STRUCT/RXD_STRUCT word1: SDLen1[13:0], LastSec1[14], Burst[15],
 * SDLen0[29:16], LastSec0[30], DMADONE[31]. */
#define DESC_DMADONE (1U << 31)
#define DESC_SDLEN0_SHIFT 16U
#define DESC_SDLEN_MASK 0x3fffU
#define TXD_LASTSEC0 (1U << 30)
struct saved_regs {
    lk_u32 glo,int_ena,tx[4],rx[4],tx_ext,rx_ext[3];
};
struct context {
    const struct pearl_wfdma_io *io;
    struct pearl_wfdma_report *report;
    lk_u64 dma_base;
    lk_u32 dma_size;
};
static void failed(struct context *c,lk_u32 address)
{
    /* Keep the first fatal access; successful event/cleanup reads must not
     * replace the address which stopped the actual handoff. */
    if(!c->report->failed_register)c->report->failed_register=address;
}
static int rd(struct context *c,lk_u32 address,lk_u32 *value)
{
    if(!c->io->ready(c->io->context)||
       c->io->read32(c->io->context,address,value)||*value==0xffffffffU){
        failed(c,address);return -1;
    }
    return 0;
}
static int wr(struct context *c,lk_u32 address,lk_u32 value)
{
    if(!c->io->ready(c->io->context)||
       c->io->write32(c->io->context,address,value)){
        failed(c,address);return -1;
    }
    return 0;
}
static int dwrite(struct context *c,lk_u32 offset,lk_u32 value)
{
    if((offset&3)||offset>c->dma_size||c->dma_size-offset<4)return -1;
    if(!c->io->ready(c->io->context)||
       c->io->write_dma(c->io->context,(lk_u32)(c->dma_base+offset),value)){
        failed(c,(lk_u32)(c->dma_base+offset));return -1;
    }
    return 0;
}
static int dread(struct context *c,lk_u32 offset,lk_u32 *value)
{
    if((offset&3)||offset>c->dma_size||c->dma_size-offset<4)return -1;
    if(!c->io->ready(c->io->context)||
       c->io->read_dma(c->io->context,(lk_u32)(c->dma_base+offset),value)){
        failed(c,(lk_u32)(c->dma_base+offset));return -1;
    }
    return 0;
}
static int checkpoint(struct context *c,const char *phase)
{
    return !c->io->checkpoint(c->io->context,phase); /* 1=logged, 0=stop */
}
static void wait_ms(struct context *c,unsigned ms)
{
    if(c->io->delay_us)c->io->delay_us(c->io->context,ms*1000U);
}
static int layout_valid(lk_u64 base,lk_u32 size)
{
    return !(base&0x3fffU) && base+size<=0x100000000ULL &&
        base+size>base && size>=PEARL_WFDMA_LAYOUT_SIZE;
}
static int snapshot(struct context *c,struct saved_regs *s)
{
    if(rd(c,WFDMA_GLO_CFG,&s->glo)||rd(c,WFDMA_INT_ENA,&s->int_ena))return -1;
    for(unsigned i=0;i<4;++i)
        if(rd(c,TX_RING(TX_CMD_RING)+i*4,&s->tx[i])||
           rd(c,RX_RING(RX_EVT_RING)+i*4,&s->rx[i]))return -1;
    if(rd(c,TX_EXT_CMD,&s->tx_ext)||rd(c,RX_EXT_EVT,&s->rx_ext[0])||
       rd(c,RX_EXT_PREFETCH,&s->rx_ext[1])||rd(c,RX_EXT_DATA0,&s->rx_ext[2]))return -1;
    return 0;
}
static int restore(struct context *c,const struct saved_regs *s)
{
    int error=0;
    for(unsigned i=0;i<4;++i)
        if(wr(c,TX_RING(TX_CMD_RING)+i*4,s->tx[i])||
           wr(c,RX_RING(RX_EVT_RING)+i*4,s->rx[i]))error=-1;
    if(wr(c,TX_EXT_CMD,s->tx_ext)||wr(c,RX_EXT_EVT,s->rx_ext[0])||
       wr(c,RX_EXT_PREFETCH,s->rx_ext[1])||wr(c,RX_EXT_DATA0,s->rx_ext[2]))error=-1;
    if(wr(c,WFDMA_INT_ENA,s->int_ena)||wr(c,WFDMA_GLO_CFG,s->glo))error=-1;
    return error;
}
static int shutdown_dma(struct context *c,const struct saved_regs *s)
{
    lk_u32 value=0;int error=0;
    if(rd(c,WFDMA_GLO_CFG,&value))return -1;
    if(wr(c,WFDMA_GLO_CFG,value&~(GLO_TX_EN|GLO_RX_EN)))return -1;
    for(unsigned i=0;i<100;++i){
        if(rd(c,WFDMA_GLO_CFG,&value))return -1;
        if(!(value&(GLO_TX_BUSY|GLO_RX_BUSY)))break;
        wait_ms(c,1);
    }
    if(value&(GLO_TX_BUSY|GLO_RX_BUSY)){failed(c,WFDMA_GLO_CFG);error=-1;}
    if(wr(c,WFDMA_RST_DTX,0xffffffffU)||wr(c,WFDMA_RST_DRX,0xffffffffU)||
       wr(c,WFDMA_INT_STA,0xffffffffU)||wr(c,WFDMA_INT_ENA,0))error=-1;
    if(restore(c,s))error=-1;
    c->report->restored=!error;
    return error;
}
static int program_rings(struct context *c)
{
    lk_u64 base=c->dma_base;
    lk_u32 rx_desc=(lk_u32)(base+RX_DESC_OFF),tx_desc=(lk_u32)(base+TX_DESC_OFF);
    for(lk_u32 i=0;i<TX_RING_WORDS;++i)
        if(dwrite(c,TX_DESC_OFF+i*4,0))return -1;
    for(lk_u32 i=0;i<64;++i)if(dwrite(c,CMD_PKT_OFF+i*4,0))return -1;
    for(lk_u32 i=0;i<RX_RING_WORDS;++i)
        if(dwrite(c,RX_DESC_OFF+i*4,0))return -1;
    /* Only the first event's 32-byte diagnostic prefix is sampled. Clear it
     * before publishing RX descriptors so a short event cannot expose bytes
     * left by an earlier owner of the reserved DMA range. */
    for(unsigned i=0;i<8;++i)if(dwrite(c,RX_BUF_OFF+i*4,0))return -1;
    for(unsigned i=0;i<PEARL_WFDMA_RX_RING_SIZE;++i){
        lk_u32 buffer=(lk_u32)(base+RX_BUF_OFF+i*PEARL_WFDMA_RX_BUFFER_SIZE);
        if(dwrite(c,RX_DESC_OFF+i*16+0,buffer)||
           dwrite(c,RX_DESC_OFF+i*16+4,
                  PEARL_WFDMA_RX_BUFFER_SIZE<<DESC_SDLEN0_SHIFT)||
           dwrite(c,RX_DESC_OFF+i*16+8,0)||dwrite(c,RX_DESC_OFF+i*16+12,0))return -1;
    }
    if(wr(c,RX_RING(RX_EVT_RING)+0,rx_desc)||
       wr(c,RX_RING(RX_EVT_RING)+4,PEARL_WFDMA_RX_RING_SIZE)||
       wr(c,RX_RING(RX_EVT_RING)+8,PEARL_WFDMA_RX_RING_SIZE-1)||
       wr(c,RX_RING(RX_EVT_RING)+12,0))return -1;
    if(wr(c,TX_RING(TX_CMD_RING)+0,tx_desc)||
       wr(c,TX_RING(TX_CMD_RING)+4,PEARL_WFDMA_TX_RING_SIZE)||
       wr(c,TX_RING(TX_CMD_RING)+8,0)||wr(c,TX_RING(TX_CMD_RING)+12,0))return -1;
    if(wr(c,TX_EXT_CMD,TX_EXT_DISP)||wr(c,RX_EXT_EVT,RX_EXT_DISP)||
       wr(c,RX_EXT_PREFETCH,RX_EXT_PREFETCH_VALUE)||
       wr(c,RX_EXT_DATA0,RX_EXT_EVT_VALUE))return -1;
    return 0;
}
/* 0=ready to use, 1=failed before any write, -1=failed after writes. */
static int init_dma(struct context *c,struct saved_regs *s)
{
    lk_u32 value;
    if(snapshot(c,s))return 1;
    if(s->glo&(GLO_TX_EN|GLO_RX_EN|GLO_TX_BUSY|GLO_RX_BUSY)){
        c->report->global_config=s->glo;
        failed(c,WFDMA_GLO_CFG);
        return 1; /* DMA is not idle: never reprogram live rings. */
    }
    /* asicConnac2xWfdmaControl(enable=0) resets the DMA pointers before any
     * ring is reprogrammed; stale indices would hide the new descriptor. */
    if(wr(c,WFDMA_RST_DTX,0xffffffffU)||wr(c,WFDMA_RST_DRX,0xffffffffU))return -1;
    if(!checkpoint(c,"wfdma-before-rings")||program_rings(c))return -1;
    if(wr(c,WFDMA_INT_ENA,0)||wr(c,WFDMA_INT_STA,0xffffffffU))return -1;
    /* Manual-prefetch mode, with the same global bits the shipping SOC7_0
     * AXI path leaves set: UMAC rejects every packet that still carries the
     * optional TXINFO, and DMA0 keeps RXINFO disabled. */
    if(wr(c,WFDMA_GLO_CFG,(s->glo&~(GLO_CHAIN|GLO_OMIT_RX_INFO))|
           GLO_PDMA_BT_SIZE|GLO_TX_WB_DDONE|GLO_FIFO_LITTLE_ENDIAN|
           GLO_OMIT_TX_INFO|GLO_OMIT_RX_INFO_PFET2|GLO_CLK_GATE_DIS))return -1;
    if(rd(c,WFDMA_GLO_CFG,&value)||(value&GLO_CHAIN)){
        failed(c,WFDMA_GLO_CFG);return -1;
    }
    if(wr(c,WFDMA_GLO_CFG,value|GLO_TX_EN|GLO_RX_EN))return -1;
    if(rd(c,WFDMA_GLO_CFG,&value))return -1;
    c->report->global_config=value;
    c->report->dma_enabled=(value&GLO_TX_EN)&&(value&GLO_RX_EN);
    if(!c->report->dma_enabled){failed(c,WFDMA_GLO_CFG);return -1;}
    if(!checkpoint(c,"wfdma-rings-enabled"))return -1;
    return 0;
}
static int read_rings(struct context *c)
{
    if(rd(c,TX_RING(TX_CMD_RING)+0,&c->report->tx_base)||
       rd(c,TX_RING(TX_CMD_RING)+4,&c->report->tx_count)||
       rd(c,TX_RING(TX_CMD_RING)+8,&c->report->tx_cidx)||
       rd(c,TX_RING(TX_CMD_RING)+12,&c->report->tx_didx)||
       rd(c,RX_RING(RX_EVT_RING)+0,&c->report->rx_base)||
       rd(c,RX_RING(RX_EVT_RING)+4,&c->report->rx_count)||
       rd(c,RX_RING(RX_EVT_RING)+8,&c->report->rx_cidx)||
       rd(c,RX_RING(RX_EVT_RING)+12,&c->report->rx_didx))return -1;
    return 0;
}
static int dyn_copy(struct context *c,const struct pearl_wfdma_dyn_region *r,
                    unsigned count)
{
    lk_u32 original,current;
    if(!count||count>PEARL_WFDMA_MAX_DYN_REGIONS||!c->io->set_remap)return -1;
    for(unsigned i=0;i<count;++i){
        if(!r[i].data||!r[i].size||r[i].size>PEARL_WFDMA_DYN_LIMIT||
           (r[i].size&3)||(r[i].address&3)||!r[i].address)return -1;
    }
    if(rd(c,AP2WF_REMAP,&original))return -1;
    int error=0;
    for(unsigned i=0;i<count&&!error;++i){
        if(!c->io->ready(c->io->context)||
           c->io->set_remap(c->io->context,r[i].address)||
           rd(c,AP2WF_REMAP,&current)||current!=r[i].address){
            failed(c,AP2WF_REMAP);error=-1;break;
        }
        for(lk_u32 off=0;off<r[i].size;off+=4){
            const unsigned char *p=r[i].data+off;
            lk_u32 word=(lk_u32)p[0]|(lk_u32)p[1]<<8|(lk_u32)p[2]<<16|(lk_u32)p[3]<<24;
            if(wr(c,PEARL_WFDMA_DYN_WINDOW+off,word)){
                c->report->dyn_region=i;c->report->dyn_offset=off;error=-1;break;
            }
            /* downloadImgByDynMemMap uses memcpy_toio: the AP2WF path is a
             * write path. Readback is diagnostic only, never a failure. */
            lk_u32 readback;
            lk_u32 fatal_address=c->report->failed_register;
            if(rd(c,PEARL_WFDMA_DYN_WINDOW+off,&readback)){
                c->report->dyn_read_failed=1;
            }else if(readback!=word){
                c->report->dyn_mismatch=1;
                c->report->dyn_region=i;c->report->dyn_offset=off;
                c->report->dyn_expected=word;c->report->dyn_actual=readback;
            }
            c->report->failed_register=fatal_address;
        }
    }
    if(c->io->set_remap(c->io->context,original)||
       rd(c,AP2WF_REMAP,&current)||current!=original){
        failed(c,AP2WF_REMAP);error=-1;
    }
    return error;
}
/* TXD-format init command in descriptor slot 0/1: TXD (32B), INIT_WIFI_CMD
 * header (32B, including u2TxByteCount) and up to four payload words. */
static int send_init_cmd(struct context *c,unsigned slot,lk_u32 cid,
                         const lk_u32 *payload,unsigned words,lk_u32 seq,
                         unsigned query)
{
    if(slot>1||words>4)return -1;
    lk_u32 bytes=TXD_BYTES+TX_HEADER_BYTES+words*4;
    lk_u32 packet_off=slot?CMD_PKT2_OFF:CMD_PKT_OFF;
    lk_u32 desc_off=TX_DESC_OFF+slot*16U;
    if((lk_u64)packet_off+bytes>c->dma_size)return -1;
    for(lk_u32 i=0;i<(TXD_BYTES+TX_HEADER_BYTES)/4U;++i)
        if(dwrite(c,packet_off+i*4,0))return -1;
    for(unsigned i=0;i<words;++i)
        if(dwrite(c,packet_off+TXD_BYTES+TX_HEADER_BYTES+i*4,payload[i]))return -1;
    if(dwrite(c,packet_off+0,bytes|(INIT_PKT_FT_CMD<<23))||
       dwrite(c,packet_off+4,HEADER_FORMAT_COMMAND<<16)||
       /* asicConnac2xFillInitCmdTxdInfo only fills u2TxByteCount; the
        * CONNAC2X TXD path leaves u2PQ_ID zero. */
       dwrite(c,packet_off+32,bytes-TXD_BYTES)||
       dwrite(c,packet_off+36,cid|(INIT_PKT_TYPE<<8)|
              (query?(1U<<16):0U)|(seq<<24)))return -1;
    if(dwrite(c,desc_off+0,(lk_u32)(c->dma_base+packet_off))||
       dwrite(c,desc_off+4,(bytes<<16)|TXD_LASTSEC0)||
       dwrite(c,desc_off+8,0)||dwrite(c,desc_off+12,0))return -1;
    /* Flush descriptor writes before publishing the producer index. */
    lk_u32 sync;
    if(rd(c,WFDMA_GLO_CFG,&sync)||
       wr(c,TX_RING(TX_CMD_RING)+8,slot+1))return -1;
    c->report->cmd_sent=1;
    for(unsigned i=0;i<1000;++i){
        lk_u32 didx,desc;
        if(rd(c,TX_RING(TX_CMD_RING)+12,&didx))return -1;
        c->report->tx_didx=didx;
        if(didx>slot){
            if(dread(c,desc_off+4,&desc))return -1;
            c->report->tx_done=!!(desc&DESC_DMADONE);
            if(c->report->tx_done)return 0;
        }
        wait_ms(c,1);
    }
    failed(c,TX_RING(TX_CMD_RING)+12);
    return -1;
}
static int send_fw_start(struct context *c)
{
    /* INIT_CMD_WIFI_START payload: u4Override, u4Address. The tailer has no
     * VALID_RAM_ENTRY region, so both stay zero like the shipping driver. */
    const lk_u32 payload[2]={0,0};
    return send_init_cmd(c,0,FW_START_CMD,payload,2,1,0);
}
static int sample_event(struct context *c,unsigned target_seq)
{
    lk_u32 didx;
    if(rd(c,RX_RING(RX_EVT_RING)+12,&didx))return -1;
    c->report->rx_didx=didx;
    c->report->rx_event_count=0;
    if(!didx)return 0;
    /* SOC7 RX buffers start with a 24-byte RXD; the INIT_WIFI_EVENT
     * follows it. Walk the completed descriptors and match EID=1/seq=1. */
    unsigned idx=didx-1;
    for(unsigned n=0;n<PEARL_WFDMA_RX_RING_SIZE;++n,
        idx=(idx+PEARL_WFDMA_RX_RING_SIZE-1)%PEARL_WFDMA_RX_RING_SIZE){
        lk_u32 buf,desc;
        if(dread(c,RX_DESC_OFF+idx*16,&buf)||
           dread(c,RX_DESC_OFF+idx*16+4,&desc))return -1;
        if(!(desc&DESC_DMADONE)||!buf)continue;
        lk_u32 length=(desc>>DESC_SDLEN0_SHIFT)&DESC_SDLEN_MASK;
        if(length<=RX_EVENT_OFFSET||length>PEARL_WFDMA_RX_BUFFER_SIZE){
            failed(c,(lk_u32)(c->dma_base+RX_DESC_OFF+idx*16+4));return -1;
        }
        if(buf<(lk_u32)c->dma_base||(lk_u64)buf+length>c->dma_base+c->dma_size)continue;
        lk_u32 base=buf-(lk_u32)c->dma_base;
        unsigned words=(length-RX_EVENT_OFFSET+3)/4;
        if(words>8)words=8;
        lk_u32 event[8]={0};int ok=1;
        for(unsigned i=0;i<words;++i){
            if(dread(c,base+RX_EVENT_OFFSET+i*4,&event[i])){ok=0;break;}
            lk_u32 remaining=length-RX_EVENT_OFFSET-i*4;
            if(remaining<4)event[i]&=(1U<<(remaining*8))-1U;
        }
        if(!ok)return -1;
        if(c->report->rx_event_count<16){
            for(unsigned i=0;i<4;++i)
                c->report->rx_event[c->report->rx_event_count][i]=event[i];
            ++c->report->rx_event_count;
        }
        /* wlanConfigWifiFuncStatus matches EID/SeqNum only; the init event
         * packet type varies by ROM path (observed 0x0007 for CMD_RESULT). */
        const unsigned eid=event[1]&0xffU,seq=(event[1]>>8)&0xffU;
        /* INIT_EVENT_ID_CMD_RESULT: ucStatus, ucCID in the first payload DW. */
        if(words>=3&&eid==1U&&seq==1U){
            c->report->cmd_result_seen=1;
            c->report->cmd_status=event[2]&0xffU;
            c->report->cmd_cid=(event[2]>>8)&0xffU;
            c->report->cmd_seq=seq;
        }
        /* Query responses echo the host sequence number; record whatever
         * EID the FW used plus the first two payload words. */
        if(seq==QUERY_SEQ){
            c->report->query_seen=1;
            c->report->query_eid=eid;
            c->report->query_seq=seq;
            c->report->query_payload0=event[2];
            c->report->query_payload1=words>3?event[3]:0;
        }
        if(target_seq&&seq==target_seq)return 0;
        const int match=words>=2&&eid==1U&&seq==1U;
        if(match||(!c->report->event_seen&&event[0])){
            for(unsigned i=0;i<8;++i)c->report->event_header[i]=event[i];
            c->report->event_seen=1;
            if(match){c->report->event_match=1;return 0;}
        }
    }
    return 0;
}
int pearl_wfdma_ring_test(const struct pearl_wfdma_io *io,lk_u64 dma_base,
                          lk_u32 dma_size,struct pearl_wfdma_report *report)
{
    if(!report)return -1;
    *report=(struct pearl_wfdma_report){0};
    if(!io||!io->ready||!io->read32||!io->write32||!io->read_dma||
       !io->write_dma||!io->checkpoint||!layout_valid(dma_base,dma_size))return 0;
    struct context c={io,report,dma_base,dma_size};struct saved_regs saved;
    int state=init_dma(&c,&saved);
    if(state>0)return 0;
    int error=state? -1:0;
    if(!error&&read_rings(&c))error=-1;
    if(shutdown_dma(&c,&saved))return -1;
    if(error)return 0;
    report->failed_register=0;
    return 1;
}
int pearl_wfdma_start_n9(const struct pearl_wfdma_io *io,lk_u64 dma_base,
                         lk_u32 dma_size,
                         const struct pearl_wfdma_dyn_region *regions,
                         unsigned count,struct pearl_wfdma_report *report)
{
    if(!report)return -1;
    *report=(struct pearl_wfdma_report){0};
    if(!io||!io->ready||!io->read32||!io->write32||!io->read_dma||
       !io->write_dma||!io->checkpoint||!regions||
       !layout_valid(dma_base,dma_size))return 0;
    struct context c={io,report,dma_base,dma_size};struct saved_regs saved;
    int state=init_dma(&c,&saved);
    if(state>0)return 0;
    int error=state? -1:0;
    if(!error&&read_rings(&c))error=-1;
    if(!error){
        if(!checkpoint(&c,"wfdma-dyn-map"))error=-1;
        else if(dyn_copy(&c,regions,count))error=-1;
    }
    if(!error){
        if(!checkpoint(&c,"wfdma-fw-start"))error=-1;
        else error=send_fw_start(&c);
    }
    lk_u32 value;
    if(!error){
        for(report->polls=0;report->polls<3000;++report->polls){
            if(rd(&c,WFDMA_READY_REG,&value)){error=-1;break;}
            report->ready_value=value;
            if((value&WFDMA_READY_BITS)==WFDMA_READY_BITS){report->ready=1;break;}
            wait_ms(&c,1);
        }
        if(!report->ready)failed(&c,WFDMA_READY_REG);
    }
    if(sample_event(&c,0))error=-1;
    /* First ordinary command after FW_START uses the normal ENUM_CMD_ID
     * space: CMD_ID_GET_NIC_CAPABILITY (0x80) with ucSetQuery=1 and an
     * otherwise empty CONNAC2X_WIFI_CMD. The FW echoes seq 0x5A. (In this
     * space CID 3 is CMD_ID_SCAN_REQ_V2, which xaga128 really executed.)
     * A missing reply is diagnostic, not a WFDMA failure. */
    if(!error&&report->ready&&report->cmd_result_seen&&report->cmd_status==0){
        wait_ms(&c,10);
        lk_u32 before=report->rx_didx;
        unsigned polls=0;
        if(send_init_cmd(&c,1,NIC_CAPABILITY_CMD,0,0,QUERY_SEQ,1))error=-1;
        else{
            for(;polls<3000&&!report->query_seen;++polls){
                lk_u32 didx;
                if(rd(&c,RX_RING(RX_EVT_RING)+12,&didx)){error=-1;break;}
                if(didx!=before){
                    before=didx;
                    if(sample_event(&c,QUERY_SEQ)){error=-1;break;}
                }
                wait_ms(&c,1);
            }
        }
        report->polls+=polls;
    }
    if(shutdown_dma(&c,&saved))return -1;
    if(error)return 0;
    if(report->ready)report->failed_register=0;
    return report->ready?1:0;
}
