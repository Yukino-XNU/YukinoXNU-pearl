/* SPDX-License-Identifier: MIT */
/* Host WFDMA0 setup for the SOC7_0 N9 firmware handoff.
 * Register/field contract:
 *   - gen4m asicConnac2xWfdmaConfig/asicConnac2xWfdmaTxRingExtCtrl,
 *     halWpdmaInitTxRing/halWpdmaInitRxRing,
 *     soc7_0SetRxRingHwAddr (CMD ring15, FWDL ring16, EVT ring2);
 *   - downloadImgByDynMemMap: AP2WF remap 0x18400120 + 0x18500000 window;
 *   - wlanRamCodeDynMemMapSendComplete: INIT_CMD_ID_DYN_MEM_MAP_FW_FINISH
 *     (0x41) over the CMD ring, INIT_WIFI_CMD 0xA0, then WLAN ready bit.
 * PHY calibration is issued to firmware over CMD15. This code does not
 * access RF or PMIC registers directly. */
#include <lk/pearl_wifi_wfdma.h>
#include <lk/pearl_wifi_live.h>
#include <lk/pearl_nv.h>
#include <lk/wifi_nvram.h>

#define WFDMA_INT_STA 0x18024200U
#define WFDMA_INT_ENA 0x18024204U
#define WFDMA_GLO_CFG 0x18024208U
#define WFDMA_RST_DTX 0x1802420cU
#define WFDMA_RST_DRX 0x18024280U
#define TX_RING(n) (0x18024300U + (n) * 0x10U)
#define RX_RING(n) (0x18024500U + (n) * 0x10U)
#define TX_EXT(n) (0x18024600U + (n) * 4U)
#define RX_EXT(n) (0x18024680U + (n) * 4U)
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
/* SOC7_0 WF_HIF_DMASHDL_TOP at chip 0x7c026000, inside the existing
 * 16 KiB WFDMA/CONN_INFRA AXI mapping. */
#define DMASHDL_BASE 0x18026000U
#define DMASHDL_OPTIONAL_CONTROL (DMASHDL_BASE+0x08U)
#define DMASHDL_PAGE_SETTING (DMASHDL_BASE+0x0cU)
#define DMASHDL_REFILL_CONTROL (DMASHDL_BASE+0x10U)
#define DMASHDL_PACKET_MAX_SIZE (DMASHDL_BASE+0x1cU)
#define DMASHDL_GROUP_CONTROL(n) (DMASHDL_BASE+0x20U+4U*(n))
#define DMASHDL_QUEUE_MAPPING(n) (DMASHDL_BASE+0x60U+4U*(n))
#define DMASHDL_PRIORITY_MAPPING(n) (DMASHDL_BASE+0x70U+4U*(n))
#define DMASHDL_STATUS (DMASHDL_BASE+0x100U)
#define DMASHDL_GROUP_STATUS(n) (DMASHDL_BASE+0x140U+4U*(n))
#define AP2WF_REMAP 0x18400120U
#define TX_DESC_OFF 0x0000U
#define CMD_PKT_OFF 0x2000U
#define CMD_PKT2_OFF 0x2400U
#define RX_DESC_OFF 0x2100U
#define RX_BUF_OFF 0x2200U
/* The 16 RX buffers end at 0x11200; leave that tail as the large normal
 * command buffer so a full 1188-byte CMD_SCAN_REQ_V2 fits without touching
 * the event ring descriptors or buffers. */
#define CMD_PKT_SCAN_OFF 0x11200U
#define CMD_PKT_SCAN_MAX 0xE00U
#define SCAN_CMD_HEADER_BYTES 64U
#define SCAN_PAYLOAD_BYTES 1188U
#define SCAN_CMD_BYTES (SCAN_CMD_HEADER_BYTES+SCAN_PAYLOAD_BYTES)
#define RX_EVENT_OFFSET 24U
#define TX_RING_WORDS (PEARL_WFDMA_TX_RING_SIZE * 4U)
#define RX_RING_WORDS (PEARL_WFDMA_RX_RING_SIZE * 4U)
#define FW_START_CMD 0x41U
/* Normal command space after FW start. CID 3 (INIT_CMD_ID_ACCESS_REG) is
 * CMD_ID_SCAN_REQ_V2 there and produced a real SCAN_DONE in xaga128. */
#define NIC_CAPABILITY_CMD 0x80U
/* Post-start ENUM_CMD_ID: BSS_ACTIVATE_CTRL=0x11, SET_BSS_INFO=0x12.
 * The vendor structs are 12 and 116 bytes. */
#define BSS_ACTIVATE_CMD 0x11U
#define SET_BSS_INFO_CMD 0x12U
#define BSS_ACTIVATE_PAYLOAD 12U
#define BSS_INFO_PAYLOAD 116U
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
    lk_u32 glo,int_ena,tx[4],rx[4],tx_ext,rx_ext[4];
    lk_u32 tx0[4],tx0_ext,rx0[4],rx1[4],rx3[4];
    int has_live_rings;
};
struct context {
    const struct pearl_wfdma_io *io;
    struct pearl_wfdma_report *report;
    lk_u64 dma_base;
    lk_u32 dma_size;
    lk_u32 rx_cidx;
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
static int snapshot(struct context *c,struct saved_regs *s,int with_live_rings)
{
    s->has_live_rings=with_live_rings;
    if(rd(c,WFDMA_GLO_CFG,&s->glo)||rd(c,WFDMA_INT_ENA,&s->int_ena))return -1;
    for(unsigned i=0;i<4;++i)
        if(rd(c,TX_RING(TX_CMD_RING)+i*4,&s->tx[i])||
           rd(c,RX_RING(RX_EVT_RING)+i*4,&s->rx[i])||
           (with_live_rings&&(rd(c,TX_RING(0)+i*4,&s->tx0[i])||
                             rd(c,RX_RING(0)+i*4,&s->rx0[i])||
                             rd(c,RX_RING(1)+i*4,&s->rx1[i])||
                             rd(c,RX_RING(3)+i*4,&s->rx3[i]))))return -1;
    if(rd(c,TX_EXT_CMD,&s->tx_ext)||rd(c,RX_EXT_EVT,&s->rx_ext[0])||
       rd(c,RX_EXT_PREFETCH,&s->rx_ext[1])||rd(c,RX_EXT_DATA0,&s->rx_ext[2])||
       (with_live_rings&&(rd(c,TX_EXT(0),&s->tx0_ext)||rd(c,RX_EXT(3),&s->rx_ext[3]))))return -1;
    return 0;
}
static int restore(struct context *c,const struct saved_regs *s)
{
    int error=0;
    for(unsigned i=0;i<4;++i){
        if(wr(c,TX_RING(TX_CMD_RING)+i*4,s->tx[i])||
           wr(c,RX_RING(RX_EVT_RING)+i*4,s->rx[i]))error=-1;
        if(s->has_live_rings){
            if(wr(c,TX_RING(0)+i*4,s->tx0[i]))error=-1;
            if(wr(c,RX_RING(0)+i*4,s->rx0[i]))error=-1;
            if(wr(c,RX_RING(1)+i*4,s->rx1[i]))error=-1;
            if(wr(c,RX_RING(3)+i*4,s->rx3[i]))error=-1;
        }
    }
    if(wr(c,TX_EXT_CMD,s->tx_ext)||wr(c,RX_EXT_EVT,s->rx_ext[0])||
       wr(c,RX_EXT_PREFETCH,s->rx_ext[1])||wr(c,RX_EXT_DATA0,s->rx_ext[2]))error=-1;
    if(s->has_live_rings&&(wr(c,TX_EXT(0),s->tx0_ext)||wr(c,RX_EXT(3),s->rx_ext[3])))error=-1;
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
    if(value&(GLO_TX_BUSY|GLO_RX_BUSY)){failed(c,WFDMA_GLO_CFG);return -1;}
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
    if(snapshot(c,s,0))return 1;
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
/* TXD (32B), INIT_WIFI_CMD (32B, including u2TxByteCount), then payload.
 * The boot commands fit before the producer index wraps. */
static int send_init_cmd_at(struct context *c,unsigned slot,lk_u32 packet_off,
                            lk_u32 cid,const unsigned char *payload,
                            unsigned length,lk_u32 seq,unsigned query)
{
    lk_u32 bytes=TXD_BYTES+TX_HEADER_BYTES+length;
    lk_u32 desc_off=TX_DESC_OFF+slot*16U;
    if((lk_u64)packet_off+bytes>c->dma_size)return -1;
    for(lk_u32 i=0;i<(TXD_BYTES+TX_HEADER_BYTES)/4U;++i)
        if(dwrite(c,packet_off+i*4,0))return -1;
    for(unsigned i=0;i<length;i+=4){
        lk_u32 word=0;
        for(unsigned j=0;j<4&&i+j<length;++j)
            word|=(lk_u32)payload[i+j]<<(8*j);
        if(dwrite(c,packet_off+TXD_BYTES+TX_HEADER_BYTES+i,word))return -1;
    }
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
    for(unsigned i=0;i<200;++i){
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
static int send_init_cmd(struct context *c,unsigned slot,lk_u32 cid,
                         const unsigned char *payload,unsigned length,
                         lk_u32 seq,unsigned query)
{
    return send_init_cmd_at(c,slot,slot?CMD_PKT2_OFF:CMD_PKT_OFF,cid,
                            payload,length,seq,query);
}
static int send_fw_start(struct context *c)
{
    /* INIT_CMD_WIFI_START payload: u4Override, u4Address. The tailer has no
     * VALID_RAM_ENTRY region, so both stay zero like the shipping driver. */
    const unsigned char payload[8]={0};
    return send_init_cmd(c,0,FW_START_CMD,payload,sizeof(payload),1,0);
}
static void put16(unsigned char *p,unsigned v)
{p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);}
static void put32(unsigned char *p,lk_u32 v){put16(p,v);put16(p+2,v>>16);}
/* CONNAC2X_WIFI_CMD: 32-byte TXD, u2Length at +32, CID at +36, packet type
 * 0x20 at +37, set/query at +38, sequence at +39, payload at +64. */
static int normal_header(unsigned char *p,unsigned total,unsigned cid,
                         unsigned seq,unsigned set)
{
    if(!p || total<64 || total>CMD_PKT_SCAN_MAX || seq>255)return -1;
    for(unsigned i=0;i<total;++i)p[i]=0;
    put32(p,total|(2U<<23));
    put32(p+4,1U<<16); /* HEADER_FORMAT_COMMAND */
    put16(p+32,total-32U);
    put16(p+34,0);
    p[36]=(unsigned char)cid;
    p[37]=0x20; /* CMD packet */
    p[38]=(unsigned char)set;
    p[39]=(unsigned char)seq;
    p[42]=0;    /* S2D_INDEX_CMD_H2N */
    return 0;
}
/* Normal-space CMD_SCAN_REQ_V2 for the SOC7 N9 command ring.
 *
 * Layout is the pinned CONNAC2X_WIFI_CMD header (32-byte TXD followed by the
 * 32-byte command header) and sizeof(struct CMD_SCAN_REQ_V2)=1188 payload
 * bytes.  In the post-start ENUM_CMD_ID space CID 3 is SCAN_REQ_V2; the
 * MT6639 unified CID 0x16 is not accepted here.  Payload offsets match
 * wsys_cmd_handler_fw.h exactly:
 *   dwell=154, timeout=156, channel list=160, min dwell=828, BSSID=1112. */
/* CMD_SET_BSS_INFO for BSS0: AIS, disconnected, open, no fixed channel.
 * The normal scan path assumes BSS0 has already been created by the
 * connection FSM; this probe never runs that FSM, so send the same minimal
 * record before activating the BSS. Offsets are struct CMD_SET_BSS_INFO. */
static int build_bss_info_packet(unsigned char *p,unsigned seq)
{
    if(normal_header(p,64U+BSS_INFO_PAYLOAD,SET_BSS_INFO_CMD,seq,1))return -1;
    unsigned char *q=p+64;
    q[0]=0;                 /* ucBssIndex */
    q[1]=1;                 /* MEDIA_STATE_DISCONNECTED */
    q[2]=0;                 /* OP_MODE_INFRASTRUCTURE */
    q[3]=0;                 /* ucSSIDLen; AUC SSID stays zero */
    put16(q+44,0x0fff);     /* u2OperationalRateSet */
    put16(q+46,0x0fff);     /* u2BSSBasicRateSet */
    q[48]=0xff;             /* ucStaRecIdxOfAP: none */
    q[52]=1;                /* ucNonHTBasicPhyType: ERP */
    q[53]=0;                /* AUTH_MODE_OPEN */
    q[54]=0;                /* no encryption */
    q[55]=0x7b;             /* HR/DSSS + ERP + OFDM + HT + VHT + HE */
    q[58]=0;                /* ucBMCWlanIndex */
    q[68]=0;                /* rBssRlmParam.ucBssIndex */
    q[69]=1;                /* BAND_2G4 */
    q[70]=0;                /* no fixed primary channel */
    q[90]=0;                /* ucDBDCBand */
    q[93]=2;                /* ucNss */
    return 0;
}

/* CMD_BSS_ACTIVATE_CTRL: activate BSS0 as an AIS BSS with the factory own
 * MAC from the WIFI NV blob (header MAC starts at offset 4). */
static int build_bss_activate_packet(unsigned char *p,unsigned seq,
                                     const unsigned char *mac)
{
    if(!mac||normal_header(p,64U+BSS_ACTIVATE_PAYLOAD,BSS_ACTIVATE_CMD,seq,1))
        return -1;
    unsigned char *q=p+64;
    q[0]=0;                 /* BSS0 */
    q[1]=1;                 /* active */
    q[2]=0;                 /* NETWORK_TYPE_AIS */
    q[3]=0;                 /* own MAC index */
    for(unsigned i=0;i<6;++i)q[4+i]=mac[i];
    q[10]=0;                /* BMC WLAN index */
    q[11]=0;
    return 0;
}

static int build_scan_packet(unsigned char *p,unsigned seq)
{
    if(normal_header(p,SCAN_CMD_BYTES,0x03,seq,1))return -1;
    unsigned char *q=p+SCAN_CMD_HEADER_BYTES;
    q[0]=(unsigned char)seq; /* ucSeqNum */
    q[1]=0;                  /* BSS0 */
    q[2]=1;                  /* SCAN_TYPE_ACTIVE_SCAN */
    q[3]=0;                  /* broadcast SSID */
    q[4]=0;                  /* ucSSIDNum */
    q[5]=0;                  /* ucNumProbeReq */
    q[6]=0;                  /* ucScnFuncMask */
    q[7]=1;                  /* auVersion */
    put16(q+152,0);          /* u2ProbeDelayTime */
    put16(q+154,120);        /* u2ChannelDwellTime */
    put16(q+156,4000);       /* u2TimeoutValue */
    q[158]=4;                /* SCAN_CHANNEL_SPECIFIED */
    q[159]=11;               /* ucChannelListNum */
    for(unsigned i=0;i<11;++i){
        q[160+2*i]=1;        /* BAND_2G4 */
        q[161+2*i]=(unsigned char)(i+1);
    }
    put16(q+224,0);          /* u2IELen */
    q[826]=0;                /* ucChannelListExtNum */
    q[827]=0;                /* ucSSIDExtNum */
    put16(q+828,20);         /* u2ChannelMinDwellTime */
    for(unsigned i=0;i<6;++i)q[1112+i]=0xff; /* broadcast BSSID */
    return 0;
}
/* Send a normal-space packet through TX ring15 slot1.  The packet layout is
 * the runtime/CONNAC2X one (TXD at +0, command header at +32), so it must
 * not be rewritten by send_init_cmd. */
static int send_normal_packet(struct context *c,unsigned index,
                              const unsigned char *packet,unsigned bytes)
{
    if(!packet||bytes<32||bytes>CMD_PKT_SCAN_MAX||index>=PEARL_WFDMA_TX_RING_SIZE)return -1;
    lk_u32 packet_off=bytes>0x100?CMD_PKT_SCAN_OFF:CMD_PKT_OFF,desc_off=TX_DESC_OFF+index*16U;
    if((lk_u64)packet_off+bytes>c->dma_size)return -1;
    for(unsigned i=0;i<bytes;i+=4){
        lk_u32 word=0;
        for(unsigned j=0;j<4&&i+j<bytes;++j)word|=(lk_u32)packet[i+j]<<(8*j);
        if(dwrite(c,packet_off+i,word))return -1;
    }
    if(dwrite(c,desc_off+0,(lk_u32)(c->dma_base+packet_off))||
       dwrite(c,desc_off+4,(bytes<<16)|TXD_LASTSEC0)||
       dwrite(c,desc_off+8,0)||dwrite(c,desc_off+12,0))return -1;
    if(wr(c,TX_RING(TX_CMD_RING)+8,index+1))return -1;
    c->report->cmd_sent=1;
    for(unsigned i=0;i<1000;++i){
        lk_u32 didx,desc;
        if(rd(c,TX_RING(TX_CMD_RING)+12,&didx))return -1;
        c->report->tx_didx=didx;
        if(didx>index){
            if(dread(c,desc_off+4,&desc))return -1;
            c->report->tx_done=!!(desc&DESC_DMADONE);
            if(c->report->tx_done)return 0;
        }
        wait_ms(c,1);
    }
    failed(c,TX_RING(TX_CMD_RING)+12);
    return -1;
}
static int sample_event(struct context *c,unsigned target_seq)
{
    lk_u32 didx;
    if(rd(c,RX_RING(RX_EVT_RING)+12,&didx))return -1;
    c->report->rx_didx=didx;
    c->report->rx_event_count=0;
    /* The firmware owns DIDX, the host owns CIDX. Consume every descriptor
     * between the last published CIDX and DIDX, then give the slots back.
     * Without this the 16-entry event ring fills after the NVRAM/BSS burst
     * and the scan-done event never arrives. */
    lk_u32 cidx=c->rx_cidx;
    lk_u32 pending=(didx+PEARL_WFDMA_RX_RING_SIZE-1U-cidx)%PEARL_WFDMA_RX_RING_SIZE;
    if(!pending)return 0;
    for(unsigned n=0;n<pending;++n){
        cidx=(cidx+1U)%PEARL_WFDMA_RX_RING_SIZE;
        unsigned idx=cidx;
        lk_u32 buf,desc;
        if(dread(c,RX_DESC_OFF+idx*16,&buf)||
           dread(c,RX_DESC_OFF+idx*16+4,&desc))return -1;
        if(!(desc&DESC_DMADONE)||!buf)goto next_event;
        lk_u32 length=(desc>>DESC_SDLEN0_SHIFT)&DESC_SDLEN_MASK;
        if(length<=RX_EVENT_OFFSET||length>PEARL_WFDMA_RX_BUFFER_SIZE){
            failed(c,(lk_u32)(c->dma_base+RX_DESC_OFF+idx*16+4));return -1;
        }
        if(buf<(lk_u32)c->dma_base||(lk_u64)buf+length>c->dma_base+c->dma_size)
            goto next_event;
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
        /* SCAN_DONE uses EID 14 in the normal event space. Its sequence is
         * not required to match the host request, so match the EID. */
        if(eid==14U){
            if(!c->report->scan_event_seen)
                for(unsigned i=0;i<8;++i)c->report->scan_event[i]=event[i];
            c->report->scan_event_seen=1;
            c->report->scan_done=1;
        }
        if(target_seq&&target_seq!=QUERY_SEQ&&seq==target_seq){
            for(unsigned i=0;i<8;++i)c->report->scan_event[i]=event[i];
            c->report->scan_event_seen=1;
        }
        const int match=words>=2&&eid==1U&&seq==1U;
        if(match||(!c->report->event_seen&&event[0])){
            for(unsigned i=0;i<8;++i)c->report->event_header[i]=event[i];
            c->report->event_seen=1;
            if(match)c->report->event_match=1;
        }
next_event:
        /* Return the slot to the firmware. The buffer address stays; only the
         * length/done word is reset. */
        if(dwrite(c,RX_DESC_OFF+idx*16+4,
                  PEARL_WFDMA_RX_BUFFER_SIZE<<DESC_SDLEN0_SHIFT)||
           dwrite(c,RX_DESC_OFF+idx*16+8,0)||
           dwrite(c,RX_DESC_OFF+idx*16+12,0))return -1;
    }
    c->rx_cidx=cidx;
    c->report->rx_cidx=cidx;
    if(wr(c,RX_RING(RX_EVT_RING)+8,cidx))return -1;
    return 0;
}
int pearl_wfdma_ring_test(const struct pearl_wfdma_io *io,lk_u64 dma_base,
                          lk_u32 dma_size,struct pearl_wfdma_report *report)
{
    if(!report)return -1;
    *report=(struct pearl_wfdma_report){0};
    if(!io||!io->ready||!io->read32||!io->write32||!io->read_dma||
       !io->write_dma||!io->checkpoint||!layout_valid(dma_base,dma_size))return 0;
    struct context c={io,report,dma_base,dma_size,PEARL_WFDMA_RX_RING_SIZE-1};struct saved_regs saved;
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
    struct context c={io,report,dma_base,dma_size,PEARL_WFDMA_RX_RING_SIZE-1};struct saved_regs saved;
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
/* Stage 11: keep the N9/WFDMA handoff live long enough to submit one
 * normal-space SCAN_REQ_V2 and observe its RX event.  This is still a
 * bounded bring-up probe: no scan results are published to iOS and the
 * touched DMA registers are restored on every return path. */
int pearl_wfdma_scan_test(const struct pearl_wfdma_io *io,lk_u64 dma_base,
                          lk_u32 dma_size,
                          const struct pearl_wfdma_dyn_region *regions,
                          unsigned count,struct pearl_wfdma_report *report)
{
    if(!report)return -1;
    *report=(struct pearl_wfdma_report){0};
    if(!io||!io->ready||!io->read32||!io->write32||!io->read_dma||
       !io->write_dma||!io->checkpoint||!regions||
       !layout_valid(dma_base,dma_size))return 0;
    struct context c={io,report,dma_base,dma_size,PEARL_WFDMA_RX_RING_SIZE-1};struct saved_regs saved;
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
    if(!error&&report->ready&&report->cmd_result_seen&&report->cmd_status==0){
        wait_ms(&c,10);
        unsigned char packet[64U+1500U];
        unsigned char fragment[1500];
        unsigned seq=0x20U,slot=1;
        unsigned wifi_bytes=0;
        const void *wifi=pearl_nv_wifi_blob(&wifi_bytes);
        const unsigned char *own_mac=0;
        if(wifi&&wifi_bytes>=10)own_mac=(const unsigned char *)wifi+4;
        if(wifi&&wifi_bytes){
            (void)checkpoint(&c,"scan-nvram-begin");
            struct lk_wifi_nvram nv;
            if(!lk_wifi_nvram_open(wifi,wifi_bytes,&nv)){
                for(unsigned i=0;i<nv.tags;++i){
                    unsigned frag=0;
                    if(lk_wifi_nvram_fragment(wifi,wifi_bytes,i,fragment,
                                              sizeof(fragment),&frag)){
                        error=-1;break;
                    }
                    if(normal_header(packet,64U+1500U,0x48,seq++,1)){
                        error=-1;break;
                    }
                    for(unsigned j=0;j<frag;++j)packet[64+j]=fragment[j];
                    if(send_normal_packet(&c,slot++,packet,64U+1500U)){
                        error=-1;break;
                    }
                    if(sample_event(&c,0)){error=-1;break;}
                    ++report->nvram_fragments;
                    wait_ms(&c,1);
                }
            }
        }
        (void)checkpoint(&c,"scan-nvram-end");
        if(!error){
            (void)checkpoint(&c,"scan-basic");
            if(normal_header(packet,64U+12U,0x02,seq++,1)||
               send_normal_packet(&c,slot++,packet,64U+12U))error=-1;
            else if(sample_event(&c,0))error=-1;
            else report->basic_config=1;
        }
        /* BSS0 must exist and be active before the normal scan command. */
        if(!error&&own_mac){
            (void)checkpoint(&c,"scan-bss-info");
            if(build_bss_info_packet(packet,seq++)||
               send_normal_packet(&c,slot++,packet,64U+BSS_INFO_PAYLOAD))
                error=-1;
            else if(sample_event(&c,0))error=-1;
            else report->bss_info=1;
        }
        if(!error&&own_mac){
            (void)checkpoint(&c,"scan-bss-activate");
            if(build_bss_activate_packet(packet,seq++,own_mac)||
               send_normal_packet(&c,slot++,packet,64U+BSS_ACTIVATE_PAYLOAD))
                error=-1;
            else if(sample_event(&c,0))error=-1;
            else report->bss_active=1;
            if(!error)wait_ms(&c,5);
        }
        if(!error){
            (void)checkpoint(&c,"scan-request");
            unsigned scan_seq=0x5bU;
            if(build_scan_packet(packet,scan_seq))error=-1;
            else{
                report->scan_seq=scan_seq;
                report->scan_sent=!send_normal_packet(&c,slot++,packet,
                                                      SCAN_CMD_BYTES);
                if(report->scan_sent){
                    (void)checkpoint(&c,"scan-wait");
                    lk_u32 before=0;
                    if(rd(&c,RX_RING(RX_EVT_RING)+12,&before))error=-1;
                    else for(unsigned polls=0;polls<6000;++polls){
                        lk_u32 didx;
                        if(rd(&c,RX_RING(RX_EVT_RING)+12,&didx)){error=-1;break;}
                        if(didx!=before){
                            before=didx;
                            if(sample_event(&c,0)){error=-1;break;}
                            if(report->scan_event_seen)break;
                        }
                        wait_ms(&c,1);
                    }
                }else{
                    error=-1;
                }
            }
        }
    }
    report->scan_done=report->scan_event_seen;
    if(shutdown_dma(&c,&saved))return -1;
    if(error)return 0;
    if(report->ready)report->failed_register=0;
    return report->ready&&report->scan_sent&&report->scan_event_seen?1:0;
}

/* ------------------------------------------------------------------ */
/* Persistent live owner.  The bounded probes above always restore the
 * WFDMA; this path keeps the validated SOC7 profile running for the XNU
 * IO80211 runtime. Use the four SOC7 RX rings from xaga's scan path
 * (b730de2, connsys_wf_wfdma_init) in Pearl's validated DMA reservation. */
#define LIVE_TX_DESC_OFF  0x0000U
#define LIVE_FW_PKT_OFF   0x2000U
#define LIVE_RX_DESC_OFF  0x4000U
#define LIVE_TX_BUF_OFF   0x6000U
#define LIVE_RX_BUF_OFF   0x16000U
#define LIVE_RX_RINGS     4U
#define LIVE_RX_COUNT     128U
#define LIVE_TX_SLOTS     16U
#define LIVE_BUF_SIZE     4096U
#define LIVE_TX0_EXT      0x02000004U /* prefetch index8 */
#define LIVE_TX15_EXT     0x02c00004U /* prefetch index11 */
/* xaga b730de2 programs TX0 (AP DATA0) alongside TX15.  The scan engine
 * touches all four RX rings and TX0; a missing TX0 ring leaves the firmware
 * idle after CMD_SCAN_REQ_V2 even for passive scans. */
#define LIVE_TX0_DESC_OFF 0x216000U
#define LIVE_TX0_BUF_OFF  0x218000U
#define LIVE_TX0_COUNT    128U
#define LIVE_TX0_SLOTS    64U
#define LIVE_TX0_BUF_SIZE 2048U
_Static_assert(LIVE_RX_DESC_OFF+LIVE_RX_RINGS*LIVE_RX_COUNT*16U<=LIVE_TX_BUF_OFF,
    "live RX descriptors overlap TX buffers");
_Static_assert(LIVE_TX_BUF_OFF+LIVE_TX_SLOTS*LIVE_BUF_SIZE<=LIVE_RX_BUF_OFF,
    "live TX and RX buffers overlap");
_Static_assert(LIVE_RX_BUF_OFF+LIVE_RX_RINGS*LIVE_RX_COUNT*LIVE_BUF_SIZE==
    LIVE_TX0_DESC_OFF,"live RX buffers must end at the TX0 descriptor block");
_Static_assert(LIVE_TX0_DESC_OFF+LIVE_TX0_COUNT*16U<=LIVE_TX0_BUF_OFF,
    "live TX0 descriptors overlap TX0 buffers");
_Static_assert(LIVE_TX0_BUF_OFF+LIVE_TX0_SLOTS*LIVE_TX0_BUF_SIZE==
    PEARL_WFDMA_LIVE_LAYOUT_SIZE,"live DMA span must cover TX0 and every RX buffer");

#define PHY_ACTION_CMD 0x08U
#define PHY_ACTION_EVENT 0x05U
#define PHY_ACTION_MAGIC 0x556789aaU
#define PHY_FORCE_CAL_REQ 0x01U
#define PHY_FORCE_CAL_RSP 0x81U
#define PHY_TAG_NVRAM 0U
#define PHY_TAG_CAL 1U
#define PHY_TAG_COM_FEM 2U
#define PHY_TAG_LAA 3U
#define PHY_NVRAM_MAX 512U
#define PHY_FEM_BYTES 104U /* ID and count (4B each), then 32 pin triples. */
#define PHY_LAA_BYTES 40U  /* Chip ID and count, then 8 four-byte pins. */
#define PHY_HEADER_BYTES 8U
#define PHY_PAYLOAD_MAX (PHY_HEADER_BYTES+8U+4U+PHY_NVRAM_MAX+ \
                         4U+PHY_FEM_BYTES+4U+PHY_LAA_BYTES)

/* SOC7_0 gen4m hal_dmashdl_soc7_0, with the non-tri-TX queue layout
 * also used by xaga. Only modify the fields written by the vendor driver. */
static const struct {
    lk_u32 address, mask, value;
} dmashdl_profile[] = {
    {DMASHDL_PACKET_MAX_SIZE, 0x0fff0fffU, 0x00180001U},
    {DMASHDL_REFILL_CONTROL,  0xffff0000U, 0xfff00000U},
    {DMASHDL_GROUP_CONTROL(0),  0x0fff0fffU, 0x02000010U},
    {DMASHDL_GROUP_CONTROL(1),  0x0fff0fffU, 0x02000010U},
    {DMASHDL_GROUP_CONTROL(2),  0x0fff0fffU, 0x02000010U},
    {DMASHDL_GROUP_CONTROL(3),  0x0fff0fffU, 0x01ff0010U},
    {DMASHDL_GROUP_CONTROL(4),  0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(5),  0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(6),  0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(7),  0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(8),  0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(9),  0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(10), 0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(11), 0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(12), 0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(13), 0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(14), 0x0fff0fffU, 0},
    {DMASHDL_GROUP_CONTROL(15), 0x0fff0fffU, 0x00300030U},
    {DMASHDL_QUEUE_MAPPING(0), 0xffffffffU, 0x21112000U},
    {DMASHDL_QUEUE_MAPPING(1), 0xffffffffU, 0x21112000U},
    {DMASHDL_QUEUE_MAPPING(2), 0xffffffffU, 0x11111000U},
    {DMASHDL_QUEUE_MAPPING(3), 0xffffffffU, 0x11111000U},
    {DMASHDL_PRIORITY_MAPPING(0), 0xffffffffU, 0x76543210U},
    {DMASHDL_PRIORITY_MAPPING(1), 0xffffffffU, 0xfedcba98U},
    {DMASHDL_PAGE_SETTING, 0x00010000U, 0},
    {DMASHDL_OPTIONAL_CONTROL, 0x00ffffffU, 0x00048007U},
};
#define DMASHDL_PROFILE_COUNT (sizeof(dmashdl_profile)/sizeof(dmashdl_profile[0]))

struct live_context {
    struct context c;
    struct saved_regs saved;
    struct pearl_wfdma_io io;
    struct pearl_wfdma_report report;
    lk_u32 rx_cidx[LIVE_RX_RINGS];
    lk_u32 dmashdl_original[DMASHDL_PROFILE_COUNT];
    unsigned dmashdl_written;
    unsigned tx_next,tx_pending;
    unsigned tx0_next,tx0_token,tx0_fault;
    unsigned tx0_used[LIVE_TX0_SLOTS],tx0_ids[LIVE_TX0_SLOTS];
    unsigned started;
};
static struct live_context live;
struct pearl_wfdma_live { unsigned unused; };

static int live_poll_ring(struct context *,unsigned,void *,unsigned,unsigned *);
static unsigned get16(const unsigned char *p)
{return p[0]|(unsigned)p[1]<<8;}

/* Stock wlanGetEpaElnaFromNvram passes the 2G/5G/system TLVs, followed
 * by the 6 GHz common TLV when present, with zero padding to four bytes. */
static unsigned phy_nvram(unsigned char *out)
{
    unsigned bytes=0;
    const unsigned char *blob=pearl_nv_wifi_blob(&bytes);
    struct lk_wifi_nvram nv;
    if(lk_wifi_nvram_open(blob,bytes,&nv)||!nv.enabled||
       nv.used>256U+nv.declared_size)return 0;
    unsigned start=0,end=0,common=0,six=0,six_bytes=0;
    for(unsigned at=256;at<nv.used;){
        unsigned tag=blob[at],length=3U+get16(blob+at+1);
        if(tag==7)start=at;
        if(tag>=7&&tag<=9&&start&&!end)common|=1U<<(tag-7U);
        if(tag==10)end=at;
        if(tag==21){six=at;six_bytes=length;}
        at+=length;
    }
    if(common!=7||end<=start||end-start+six_bytes>PHY_NVRAM_MAX)return 0;
    unsigned length=end-start;
    for(unsigned i=0;i<length;++i)out[i]=blob[start+i];
    for(unsigned i=0;i<six_bytes;++i)out[length+i]=blob[six+i];
    return (length+six_bytes+3U)&~3U;
}

/* Same-device Android reports FEM ID and pin count zero, LAA chip
 * 0x6895 and pin count zero. Preserve the vendor fixed-size TLVs. */
static unsigned build_phy_payload(unsigned char *out,int calibrate)
{
    for(unsigned i=0;i<PHY_PAYLOAD_MAX;++i)out[i]=0;
    unsigned at=PHY_HEADER_BYTES;
    if(calibrate){
        put16(out+at,PHY_TAG_CAL);
        put16(out+at+2,4);
        out[at+4]=PHY_FORCE_CAL_REQ;
        at+=8;
    }
    unsigned nvram=phy_nvram(out+at+4);
    if(!nvram)return 0;
    put16(out+at,PHY_TAG_NVRAM);
    put16(out+at+2,nvram);
    at+=4+nvram;
    put16(out+at,PHY_TAG_COM_FEM);
    put16(out+at+2,PHY_FEM_BYTES);
    at+=4+PHY_FEM_BYTES;
    put16(out+at,PHY_TAG_LAA);
    put16(out+at+2,PHY_LAA_BYTES);
    put32(out+at+4,0x6895U);
    at+=4+PHY_LAA_BYTES;
    put32(out,PHY_ACTION_MAGIC);
    out[4]=calibrate?4:3;
    out[5]=1;
    put16(out+6,at-PHY_HEADER_BYTES);
    return at;
}

/* 0 is an unrelated event; a matching response must be well-formed and
 * successful. Do not interpret or dereference firmware EMI pointers. */
static int phy_response(struct pearl_wfdma_report *r,const unsigned char *frame,
                        unsigned bytes,unsigned seq,int calibrate)
{
    if(bytes<RX_EVENT_OFFSET+8||frame[RX_EVENT_OFFSET+4]!=PHY_ACTION_EVENT||
       frame[RX_EVENT_OFFSET+5]!=seq)return 0;
    const unsigned char *p=frame+RX_EVENT_OFFSET+8;
    bytes-=RX_EVENT_OFFSET+8;
    if(bytes<PHY_HEADER_BYTES||get16(p)!=(PHY_ACTION_MAGIC&0xffffU)||
       get16(p+2)!=(PHY_ACTION_MAGIC>>16))return -1;
    unsigned end=PHY_HEADER_BYTES+get16(p+6),at=PHY_HEADER_BYTES;
    if(end>bytes)return -1;
    unsigned found=0;
    for(unsigned n=0;n<p[4];++n){
        if(end-at<4)return -1;
        unsigned tag=get16(p+at),len=get16(p+at+2);
        at+=4;
        if(len>end-at)return -1;
        if(tag==(calibrate?PHY_TAG_CAL:PHY_TAG_NVRAM)){
            if(found||len<16)return -1;
            found=1;
            r->phy_event=p[at];
            r->phy_status=p[at+1];
        }
        at+=len;
    }
    return found&&at==end&&!r->phy_status&&
           (!calibrate||r->phy_event==PHY_FORCE_CAL_RSP)?1:-1;
}

static int live_phy_action(struct context *c,const unsigned char *payload,
                           unsigned length,unsigned slot,int calibrate)
{
    unsigned seq=slot+1;
    c->report->phy_stage=calibrate?3:1;
    c->report->phy_event=0;
    c->report->phy_status=0xff;
    if(send_init_cmd_at(c,slot,LIVE_FW_PKT_OFF,PHY_ACTION_CMD,payload,length,seq,0))
        return -1;
    unsigned char frame[LIVE_BUF_SIZE];
    for(unsigned i=0;i<5000;++i){
        unsigned bytes;
        int result=live_poll_ring(c,RX_EVT_RING,frame,sizeof(frame),&bytes);
        if(result<0)return -1;
        if(result){
            result=phy_response(c->report,frame,bytes,seq,calibrate);
            if(result<0)return -1;
            if(result>0){
                ++c->report->phy_stage;
                return 0;
            }
        }
        wait_ms(c,1);
    }
    return -1;
}

static int live_layout_valid(lk_u64 base,lk_u32 size)
{
    return !(base&0x3fffU) && !(base&0xffffffff00000000ULL) &&
        size>=PEARL_WFDMA_LIVE_LAYOUT_SIZE && base+size<=0x100000000ULL && base+size>base;
}
static int live_program_rx_ring(struct context *c,unsigned ring)
{
    lk_u32 desc_off=LIVE_RX_DESC_OFF+ring*LIVE_RX_COUNT*16U;
    lk_u32 buf_off=LIVE_RX_BUF_OFF+ring*LIVE_RX_COUNT*LIVE_BUF_SIZE;
    for(unsigned i=0;i<LIVE_RX_COUNT;++i){
        lk_u32 desc=desc_off+i*16U;
        lk_u32 buffer=(lk_u32)(c->dma_base+buf_off+i*LIVE_BUF_SIZE);
        if(dwrite(c,desc,buffer)||
           dwrite(c,desc+4,LIVE_BUF_SIZE<<DESC_SDLEN0_SHIFT)||
           dwrite(c,desc+8,0)||dwrite(c,desc+12,0))return -1;
    }
    return wr(c,RX_RING(ring),(lk_u32)(c->dma_base+desc_off))||
        wr(c,RX_RING(ring)+4,LIVE_RX_COUNT)||
        wr(c,RX_RING(ring)+8,LIVE_RX_COUNT-1U)||wr(c,RX_RING(ring)+12,0)||
        wr(c,RX_EXT(ring),0x00400000U*ring+4U)?-1:0;
}
static int live_program_rings(struct context *c)
{
    lk_u64 base=c->dma_base;
    lk_u32 tx_desc=(lk_u32)(base+LIVE_TX_DESC_OFF);
    for(lk_u32 i=0;i<PEARL_WFDMA_TX_RING_SIZE*4U;++i)
        if(dwrite(c,LIVE_TX_DESC_OFF+i*4,0))return -1;
    for(lk_u32 i=0;i<LIVE_TX_SLOTS*LIVE_BUF_SIZE/4U;++i)
        if(dwrite(c,LIVE_TX_BUF_OFF+i*4,0))return -1;
    if(wr(c,TX_RING(TX_CMD_RING)+0,tx_desc)||
       wr(c,TX_RING(TX_CMD_RING)+4,PEARL_WFDMA_TX_RING_SIZE)||
       wr(c,TX_RING(TX_CMD_RING)+8,0)||
       wr(c,TX_RING(TX_CMD_RING)+12,0)||wr(c,TX_EXT_CMD,LIVE_TX15_EXT))return -1;
    /* TX0: xaga zeroes the ring and buffers, then lets the firmware own the
     * producer index.  It is the data/probe-request path. */
    for(lk_u32 i=0;i<LIVE_TX0_COUNT*4U;++i)
        if(dwrite(c,LIVE_TX0_DESC_OFF+i*4,0))return -1;
    for(lk_u32 i=0;i<LIVE_TX0_SLOTS*LIVE_TX0_BUF_SIZE/4U;++i)
        if(dwrite(c,LIVE_TX0_BUF_OFF+i*4,0))return -1;
    if(wr(c,TX_RING(0)+0,(lk_u32)(base+LIVE_TX0_DESC_OFF))||
       wr(c,TX_RING(0)+4,LIVE_TX0_COUNT)||
       wr(c,TX_RING(0)+8,0)||wr(c,TX_RING(0)+12,0)||
       wr(c,TX_EXT(0),LIVE_TX0_EXT))return -1;
    for(unsigned ring=0;ring<LIVE_RX_RINGS;++ring)
        if(live_program_rx_ring(c,ring))return -1;
    return 0;
}
static int live_program_dmashdl(struct context *c)
{
    for(unsigned i=0;i<DMASHDL_PROFILE_COUNT;++i){
        lk_u32 address=dmashdl_profile[i].address;
        if(rd(c,address,&live.dmashdl_original[i]))return -1;
    }
    for(unsigned i=0;i<DMASHDL_PROFILE_COUNT;++i){
        lk_u32 address=dmashdl_profile[i].address,mask=dmashdl_profile[i].mask;
        lk_u32 requested=dmashdl_profile[i].value,actual;
        lk_u32 value=(live.dmashdl_original[i]&~mask)|requested;
        live.dmashdl_written=i+1; /* A failed MMIO write may have reached the device. */
        if(wr(c,address,value)||rd(c,address,&actual))return -1;
        if((actual&mask)!=requested){failed(c,address);return -1;}
    }
    return 0;
}
static int live_shutdown_dma(void)
{
    struct context *c=&live.c;
    if(shutdown_dma(c,&live.saved))return -1;
    int error=0;
    for(unsigned n=live.dmashdl_written;n>0;--n){
        unsigned i=n-1;
        if(wr(c,dmashdl_profile[i].address,live.dmashdl_original[i]))error=-1;
    }
    if(error)c->report->restored=0;
    else live.dmashdl_written=0;
    return error;
}
static int live_init_dma(struct context *c,struct saved_regs *s,int use_soc7_dmashdl)
{
    lk_u32 value;
    if(snapshot(c,s,1))return 1;
    if(s->glo&(GLO_TX_EN|GLO_RX_EN|GLO_TX_BUSY|GLO_RX_BUSY)){
        c->report->global_config=s->glo;
        failed(c,WFDMA_GLO_CFG);
        return 1;
    }
    if(wr(c,WFDMA_RST_DTX,0xffffffffU)||wr(c,WFDMA_RST_DRX,0xffffffffU))return -1;
    if(!checkpoint(c,"wfdma-live-before-rings")||live_program_rings(c))return -1;
    if(use_soc7_dmashdl&&
       (!checkpoint(c,"wfdma-live-dmashdl-profile")||live_program_dmashdl(c)))return -1;
    if(wr(c,WFDMA_INT_ENA,0)||wr(c,WFDMA_INT_STA,0xffffffffU))return -1;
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
    if(!checkpoint(c,"wfdma-live-rings-enabled"))return -1;
    return 0;
}
int pearl_wfdma_live_start(const struct pearl_wfdma_io *io,lk_u64 dma_base,
                           lk_u32 dma_size,
                           const struct pearl_wfdma_dyn_region *regions,
                           unsigned count,int use_soc7_dmashdl,
                           struct pearl_wfdma_report *report)
{
    if(!report)return -1;
    *report=(struct pearl_wfdma_report){0};
    report->phy_status=0xff;
    if(live.started)return -1;
    if(!io||!io->ready||!io->read32||!io->write32||!io->read_dma||
       !io->write_dma||!io->checkpoint||!regions||
       !live_layout_valid(dma_base,dma_size))return 0;
    unsigned char phy_setup[PHY_PAYLOAD_MAX],phy_cal[PHY_PAYLOAD_MAX];
    unsigned setup_bytes=build_phy_payload(phy_setup,0);
    unsigned cal_bytes=build_phy_payload(phy_cal,1);
    if(!setup_bytes||!cal_bytes)return 0;
    live=(struct live_context){0};
    live.report.phy_status=0xff;
    live.io=*io;
    live.c=(struct context){&live.io,&live.report,dma_base,dma_size,0};
    for(unsigned ring=0;ring<LIVE_RX_RINGS;++ring)
        live.rx_cidx[ring]=LIVE_RX_COUNT-1U;
    int state=live_init_dma(&live.c,&live.saved,use_soc7_dmashdl);
    if(state>0){*report=live.report;return 0;}
    int error=state? -1:0;
    if(!error&&read_rings(&live.c))error=-1;
    if(!error&&!checkpoint(&live.c,"wfdma-live-phy-config"))error=-1;
    if(!error)error=live_phy_action(&live.c,phy_setup,setup_bytes,0,0);
    if(!error&&!checkpoint(&live.c,"wfdma-live-phy-calibrate"))error=-1;
    if(!error)error=live_phy_action(&live.c,phy_cal,cal_bytes,1,1);
    if(!error&&!checkpoint(&live.c,"wfdma-live-dyn-map"))error=-1;
    if(!error&&dyn_copy(&live.c,regions,count))error=-1;
    if(!error&&!checkpoint(&live.c,"wfdma-live-fw-start"))error=-1;
    const unsigned char fw_start[8]={0};
    if(!error)error=send_init_cmd_at(&live.c,2,LIVE_FW_PKT_OFF,FW_START_CMD,
                                    fw_start,sizeof(fw_start),3,0);
    lk_u32 value;
    if(!error){
        for(live.report.polls=0;live.report.polls<3000;++live.report.polls){
            if(rd(&live.c,WFDMA_READY_REG,&value)){error=-1;break;}
            live.report.ready_value=value;
            if((value&WFDMA_READY_BITS)==WFDMA_READY_BITS){live.report.ready=1;break;}
            wait_ms(&live.c,1);
        }
        if(!live.report.ready){failed(&live.c,WFDMA_READY_REG);error=-1;}
    }
    if(!error){
        wait_ms(&live.c,20);
        live.tx_next=3; /* PHY config, PHY calibration and FW_START. */
        live.started=1;
        *report=live.report;
        return 1;
    }
    int cleanup=live_shutdown_dma();
    *report=live.report;
    return cleanup?-1:0;
}
struct pearl_wfdma_live *pearl_wfdma_live_get(void)
{
    return live.started?(struct pearl_wfdma_live *)&live:0;
}
static int live_driver_own(struct context *c,int refresh)
{
    lk_u32 control;
    if(rd(c,0x18060010U,&control))return -1;
    if(refresh||(control&4)){
        if(wr(c,0x18060010U,2))return -1;
        for(unsigned i=0;i<101;++i){
            if(rd(c,0x18060010U,&control))return -1;
            if(!(control&4))break;
            wait_ms(c,1);
        }
        if(control&4){failed(c,0x18060010U);return -1;}
    }
    return 0;
}
static int live_tx_retire(struct context *c)
{
    lk_u32 descriptor,offset=LIVE_TX_DESC_OFF+live.tx_next*16U+4U;
    if(dread(c,offset,&descriptor))return -1;
    if(!(descriptor&DESC_DMADONE))return 0;
    live.tx_pending=0;
    live.tx_next=(live.tx_next+1U)%PEARL_WFDMA_TX_RING_SIZE;
    ++c->report->cmd_sent;
    return 1;
}
int pearl_wfdma_live_send(struct pearl_wfdma_live *owner,const void *packet,
                          unsigned bytes,unsigned *submitted_slot)
{
    (void)owner;
    if(submitted_slot)*submitted_slot=live.tx_next;
    if(!live.started||!packet||!bytes||bytes>LIVE_BUF_SIZE)return -1;
    struct context *c=&live.c;
    if(live_driver_own(c,0))return -1;
    /* The 512 descriptor positions share 16 packet buffers. Commands are
     * serialized through DMADONE before a packet buffer is reused. */
    if(live.tx_pending&&live_tx_retire(c)<=0)return -1;
    unsigned slot=live.tx_next;
    if(submitted_slot)*submitted_slot=slot;
    lk_u32 packet_off=LIVE_TX_BUF_OFF+(slot%LIVE_TX_SLOTS)*LIVE_BUF_SIZE;
    lk_u32 desc_off=LIVE_TX_DESC_OFF+slot*16U;
    if((lk_u64)packet_off+bytes>c->dma_size)return -1;
    for(unsigned i=0;i<bytes;i+=4){
        lk_u32 word=0;
        for(unsigned j=0;j<4&&i+j<bytes;++j)word|=(lk_u32)((const unsigned char *)packet)[i+j]<<(8*j);
        if(dwrite(c,packet_off+i,word))return -1;
    }
    if(dwrite(c,desc_off+0,(lk_u32)(c->dma_base+packet_off))||
       dwrite(c,desc_off+4,(bytes<<DESC_SDLEN0_SHIFT)|TXD_LASTSEC0)||
       dwrite(c,desc_off+8,0)||dwrite(c,desc_off+12,0))return -1;
    live.tx_pending=1; /* A failed doorbell write may have reached the device. */
    if(wr(c,TX_RING(TX_CMD_RING)+8,(slot+1U)%PEARL_WFDMA_TX_RING_SIZE))return -1;
    for(unsigned i=0;i<2000;++i){
        int retired=live_tx_retire(c);
        if(retired)return retired>0?0:-1;
        wait_ms(c,1);
    }
    failed(c,TX_RING(TX_CMD_RING)+12);
    return -1;
}
int pearl_wfdma_live_data(struct pearl_wfdma_live *owner,const void *frame,unsigned bytes,int protect)
{
    (void)owner;
    if(!live.started || live.tx0_fault || !frame || bytes<14 || bytes>1514)return -1;
    struct context *c=&live.c;if(live_driver_own(c,0))return -1;
    lk_u32 didx;if(rd(c,TX_RING(0)+12,&didx) || didx>=LIVE_TX0_COUNT)return -1;
    unsigned next=(live.tx0_next+1U)%LIVE_TX0_COUNT;
    if(next==didx)return -16;
    unsigned b=0;while(b<LIVE_TX0_SLOTS && live.tx0_used[b])++b;
    if(b==LIVE_TX0_SLOTS)return -16;
    unsigned token;
    for(unsigned tries=0;;++tries){
        if(tries==1024)return -16;
        token=live.tx0_token++&1023U;unsigned i=0;
        while(i<LIVE_TX0_SLOTS && (!live.tx0_used[i] || live.tx0_ids[i]!=token))++i;
        if(i==LIVE_TX0_SLOTS)break;
    }
    lk_u32 off=LIVE_TX0_BUF_OFF+b*LIVE_TX0_BUF_SIZE;
    lk_u32 desc=LIVE_TX0_DESC_OFF+live.tx0_next*16U;
    lk_u32 words[16]={
        (32U+bytes)|(10U<<16),
        5U|(1U<<10)|(1U<<15)|(1U<<31), /* WTBL AP5, Ethernet II */
        32U<<16,(7U<<11)|(protect ? 2U:0),0,0,0,0,
        token|0x8000U,0,(lk_u32)(c->dma_base+off+64U),(bytes&4095U)|0x8000U,0,0,0,0
    };
    for(unsigned i=0;i<16;++i)if(dwrite(c,off+i*4,words[i]))return -1;
    for(unsigned i=0;i<bytes;i+=4){
        lk_u32 word=0;for(unsigned j=0;j<4 && i+j<bytes;++j)word|=(lk_u32)((const unsigned char *)frame)[i+j]<<(8*j);
        if(dwrite(c,off+64+i,word))return -1;
    }
    if(dwrite(c,desc,(lk_u32)(c->dma_base+off)) ||
       dwrite(c,desc+4,(64U<<DESC_SDLEN0_SHIFT)|TXD_LASTSEC0) ||
       dwrite(c,desc+8,0) || dwrite(c,desc+12,0))return -1;
    live.tx0_used[b]=1;live.tx0_ids[b]=token;
    /* A failed doorbell may already have reached hardware. Retain this
     * payload until a completion or the existing DMA-stop ownership fence. */
    if(wr(c,TX_RING(0)+8,next)){live.tx0_fault=1;return -1;}
    live.tx0_next=next;return 0;
}
int pearl_wfdma_live_tx_complete(struct pearl_wfdma_live *owner,const void *packet,unsigned bytes)
{
    (void)owner;
    if(!live.started || !packet || bytes<8 || bytes>LIVE_BUF_SIZE)return -1;
    const unsigned char *p=packet;
    unsigned d0=get16(p)|(unsigned)get16(p+2)<<16,d1=get16(p+4)|(unsigned)get16(p+6)<<16;
    unsigned n=d0&65535,ver=(d1>>16)&7,count=(d0>>16)&(ver==3 ? 1023U:127U);
    if((d0>>27)!=6 || n<8 || n>bytes || bytes-n>3 || ver>3 || count>LIVE_TX0_SLOTS)return -1;
    unsigned tokens[LIVE_TX0_SLOTS],at=8,found=0;
    while(found<count){
        unsigned stride=ver==0 ? 2:4;if(stride>n-at)return -1;
        unsigned word=get16(p+at);if(stride==4)word|=(unsigned)get16(p+at+2)<<16;at+=stride;
        if(ver==3 && (word&(1U<<31)))continue; /* P1 has no MSDU ID. */
        tokens[found++]=ver==3 ? (word>>16)&32767U:ver==2 ? word&32767U:word&65535U;
    }
    /* Validate the complete record before releasing anything. Stale or
     * duplicate tokens never release an unrelated, still-owned payload. */
    if(n-at>3)return -1;
    for(unsigned i=0;i<found;++i)for(unsigned b=0;b<LIVE_TX0_SLOTS;++b)
        if(live.tx0_used[b] && live.tx0_ids[b]==tokens[i]){live.tx0_used[b]=0;break;}
    return 0;
}
static int live_poll_ring(struct context *c,unsigned ring,void *out,
                          unsigned capacity,unsigned *bytes)
{
    unsigned desc_off=LIVE_RX_DESC_OFF+ring*LIVE_RX_COUNT*16U;
    unsigned buf_off=LIVE_RX_BUF_OFF+ring*LIVE_RX_COUNT*LIVE_BUF_SIZE;
    lk_u32 *saved_cidx=&live.rx_cidx[ring];
    /* The hardware publishes DIDX as the next free descriptor; read only the
     * descriptors the firmware has actually produced. */
    lk_u32 didx,producer=RX_RING(ring)+12;
    if(rd(c,producer,&didx))return -1;
    if(didx>=LIVE_RX_COUNT){failed(c,producer);return -1;}
    lk_u32 pending=(didx+LIVE_RX_COUNT-1U-*saved_cidx)%LIVE_RX_COUNT;
    if(!pending)return 0;
    lk_u32 cidx=(*saved_cidx+1U)%LIVE_RX_COUNT;
    unsigned desc=desc_off+cidx*16U;
    lk_u32 buffer,flags;
    if(dread(c,desc,&buffer)||dread(c,desc+4,&flags))return -1;
    if(!(flags&DESC_DMADONE))return 0;
    unsigned length=(flags>>DESC_SDLEN0_SHIFT)&DESC_SDLEN_MASK;
    if(!buffer||buffer<c->dma_base||length>LIVE_BUF_SIZE||
       (lk_u64)buffer+length>c->dma_base+c->dma_size||length>capacity){
        failed(c,(lk_u32)(c->dma_base+desc+4));
        return -1;
    }
    lk_u32 offset=buffer-(lk_u32)c->dma_base;
    if(offset!=buf_off+cidx*LIVE_BUF_SIZE){
        failed(c,buffer);return -1;
    }
    for(unsigned i=0;i<length;i+=4){
        lk_u32 word;
        if(dread(c,offset+i,&word))return -1;
        unsigned n=length-i<4?length-i:4;
        for(unsigned j=0;j<n;++j)((unsigned char *)out)[i+j]=(unsigned char)(word>>(8*j));
    }
    if(dwrite(c,desc+4,LIVE_BUF_SIZE<<DESC_SDLEN0_SHIFT)||
       dwrite(c,desc+8,0)||dwrite(c,desc+12,0))return -1;
    *saved_cidx=cidx;
    /* Recycle every consumed descriptor. A short event batch must not leave
     * its final buffers withheld indefinitely while firmware waits for space. */
    c->report->rx_cidx=cidx;
    if(wr(c,RX_RING(ring)+8,cidx))return -1;
    *bytes=length;
    return 1;
}
int pearl_wfdma_live_poll(struct pearl_wfdma_live *owner,void *out,
                          unsigned capacity,unsigned *bytes,unsigned *ring)
{
    (void)owner;
    if(!live.started||!out||!bytes||!ring||capacity<64)return -1;
    *bytes=0;
    /* Refresh the HIF wake/driver-own handshake before reading RX registers,
     * including when the last cached ownership state was already driver-own. */
    if(live_driver_own(&live.c,1))return -1;
    for(unsigned index=0;index<LIVE_RX_RINGS;++index){
        int e=live_poll_ring(&live.c,index,out,capacity,bytes);
        if(e){*ring=index;return e;}
    }
    return 0;
}
void pearl_wfdma_live_trace_begin(struct pearl_wfdma_live *owner)
{
    (void)owner;
    /* Arming diagnostics must not call ready() before the traced poll. */
    if(live.started&&live.io.checkpoint)
        (void)live.io.checkpoint(live.io.context,"runtime-rx-trace");
}
int pearl_wfdma_live_sync(struct pearl_wfdma_live *owner,lk_u32 *value)
{
    (void)owner;
    if(!live.started||!value)return -1;
    int e=rd(&live.c,WFDMA_READY_REG,value);
    live.c.report->ready_value=*value;
    return e;
}
int pearl_wfdma_live_status(struct pearl_wfdma_live *owner,struct pearl_wfdma_live_status *s)
{
    (void)owner;
    if(!live.started||!s)return -1;
    struct context *c=&live.c;
    return rd(c,0x18060010U,&s->ownership)||rd(c,WFDMA_READY_REG,&s->sync)||
        rd(c,WFDMA_GLO_CFG,&s->global)||
        rd(c,TX_RING(TX_CMD_RING)+8,&s->tx_cidx)||rd(c,TX_RING(TX_CMD_RING)+12,&s->tx_didx)||
        rd(c,RX_RING(0)+8,&s->rx0_cidx)||rd(c,RX_RING(0)+12,&s->rx0_didx)||
        rd(c,RX_RING(1)+8,&s->rx1_cidx)||rd(c,RX_RING(1)+12,&s->rx1_didx)||
        rd(c,RX_RING(2)+8,&s->rx2_cidx)||rd(c,RX_RING(2)+12,&s->rx2_didx)||
        rd(c,RX_RING(3)+8,&s->rx3_cidx)||rd(c,RX_RING(3)+12,&s->rx3_didx)?-1:0;
}
int pearl_wfdma_live_dmashdl_status(struct pearl_wfdma_live *owner,
                                   struct pearl_wfdma_dmashdl_status *s)
{
    if(!live.started||owner!=(struct pearl_wfdma_live *)&live||!s)return -1;
    *s=(struct pearl_wfdma_dmashdl_status){0};
    struct context *c=&live.c;
    lk_u32 sync,failed_register=c->report->failed_register;
    /* Wake the HIF as for an RX poll and sample only after N9 is ready.
     * Optional telemetry must preserve the first WFDMA failure address. */
    int error=live_driver_own(c,1)||rd(c,WFDMA_READY_REG,&sync)||
        (sync&WFDMA_READY_BITS)!=WFDMA_READY_BITS||
        rd(c,DMASHDL_STATUS,&s->page_status)||
        rd(c,DMASHDL_REFILL_CONTROL,&s->refill)||
        rd(c,DMASHDL_PACKET_MAX_SIZE,&s->packet_max)||
        rd(c,DMASHDL_GROUP_STATUS(0),&s->group0)||
        rd(c,DMASHDL_GROUP_STATUS(15),&s->group15)||
        rd(c,DMASHDL_GROUP_CONTROL(0),&s->quota0)||
        rd(c,DMASHDL_GROUP_CONTROL(15),&s->quota15);
    c->report->failed_register=failed_register;
    return error?-1:0;
}
int pearl_wfdma_live_mcu_status(struct pearl_wfdma_live *owner,
                               struct pearl_wfdma_mcu_status *s)
{
    if(!live.started||owner!=(struct pearl_wfdma_live *)&live||!s)return -1;
    struct context *c=&live.c;
    lk_u32 ownership,sync,failed_register=c->report->failed_register;
    struct pearl_wfdma_mcu_status sample;
    /* SOC7_0 WFSYS CPU PCR registers are read-only. Skip sampling when
     * firmware owns the HIF or N9 is not ready. */
    int error=rd(c,0x18060010U,&ownership)||(ownership&4U)||
        rd(c,WFDMA_READY_REG,&sync)||(sync&WFDMA_READY_BITS)!=WFDMA_READY_BITS;
    for(unsigned i=0;!error&&i<PEARL_WIFI_MCU_SAMPLES;++i){
        if(i)wait_ms(c,1);
        error=rd(c,PEARL_WIFI_MCU_PC_LOG,&sample.pc[i])||
            rd(c,PEARL_WIFI_MCU_GPR_LOG,&sample.gpr[i]);
    }
    c->report->failed_register=failed_register;
    if(error)return -1;
    *s=sample;
    return 0;
}
int pearl_wfdma_live_stop(struct pearl_wfdma_live *owner)
{
    if(!live.started)return 0;
    if(owner!=(struct pearl_wfdma_live *)&live||live_shutdown_dma())return -1;
    live.started=0;
    return 0;
}
