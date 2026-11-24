/* SPDX-License-Identifier: MIT */
/* Pearl SOC7_0 live Wi-Fi board/runtime owner.
 *
 * The xaga/corot probes proved power, EMI staging, ROM release and one
 * bounded SCAN_REQ_V2.  This file keeps that validated path alive and
 * speaks the SOC7 normal-space command set (ENUM_CMD_ID in the shipping
 * gen4m driver) so the IO80211/BSD frontend has a real radio.
 */
#include <lk/xnu_wifi.h>
#include <lk/pearl_wifi_live.h>
#include <lk/pearl_wifi_rom.h>
#include <lk/pearl_nv.h>
#include <lk/wifi_nvram.h>
#include <lk/xnu_irq.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <lk/pearl_cdc_control.h>
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>

int pearl_wifi_power_begin_live(void);
int pearl_wifi_power_end_live(void);
void yukino_wifi_publish_mac(const unsigned char *);
extern void delay(int);

#define SCAN_CMD_HEADER_BYTES 64U
#define SCAN_CMD_BYTES 1252U
/* The firmware's own SCAN_REQ_V2 timeout is 4000 ms. The worker polls every
 * 20 ms, so 200 polls expires at the same instant as the firmware deadline
 * and races the completion event. Leave margin for the firmware to finish,
 * publish SCAN_DONE and drain the command ring before the host cancels. */
#define SCAN_TIMEOUT_POLLS 600U
#define DOMAIN_LEGACY_BYTES 64U
#define DOMAIN_V2_BYTES 100U /* 12-byte header + eleven 8-byte channels. */

static struct lk_wifi_probe *owner_probe;
static struct pearl_wfdma_live *radio;
static unsigned scan_sequence=0x6f;
static unsigned scan_polls;
static unsigned scan_frames;
static unsigned logged_events,logged_frames,logged_fw;
static unsigned domain_v2;

static unsigned u16(const unsigned char *p){return p[0]|(unsigned)p[1]<<8;}
static unsigned u32(const unsigned char *p){return u16(p)|u16(p+2)<<16;}
static void p16(unsigned char *p,unsigned v){p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);}
static void p32(unsigned char *p,lk_u32 v){p16(p,v);p16(p+2,v>>16);}

static int normal_header(unsigned char *p,unsigned total,unsigned cid,
                         unsigned seq,unsigned set)
{
    if(!p||total<64||total>4096||seq>255)return -1;
    for(unsigned i=0;i<total;++i)p[i]=0;
    p32(p,total|(2U<<23));
    p32(p+4,1U<<16);
    p16(p+32,total-32U);
    p[36]=(unsigned char)cid;
    p[37]=0xa0; /* CMD_PACKET_TYPE_ID used by the SOC7 driver */
    p[38]=(unsigned char)set;
    p[39]=(unsigned char)seq;
    p[42]=0;
    return 0;
}
static int send_packet(const unsigned char *packet,unsigned bytes)
{
    if(!radio||!packet||bytes>4096)return -1;
    unsigned slot=0;
    int error=pearl_wfdma_live_send(radio,packet,bytes,&slot);
    if(error)pearl_wifi_log("YukinoXNU: WiFi control TX failed cid=%u seq=%u slot=%u bytes=%u rc=%d\n",
        bytes>36?packet[36]:0,bytes>39?packet[39]:0,slot,bytes,error);
    return error;
}
static unsigned build_domain(unsigned char *p,unsigned seq,const unsigned char country[2])
{
    if(domain_v2){
        (void)normal_header(p,64U+DOMAIN_V2_BYTES,0x0f,seq,1);
        unsigned char *q=p+64;
        q[0]=country?country[0]:'0';q[1]=country?country[1]:'0';
        q[4]=q[5]=q[6]=1; /* CONFIG_BW_20M */
        q[8]=11; /* 2.4GHz count; 5GHz/6GHz counts remain zero. */
        for(unsigned i=0;i<11;++i)p16(q+12+8*i,i+1);
        return 64U+DOMAIN_V2_BYTES;
    }
    unsigned char q[DOMAIN_LEGACY_BYTES]={0};
    /* COUNTRY_CODE_CN is ('C' << 8) | 'N', transmitted as little-endian u16. */
    q[0]=(country&&country[1]>='A'&&country[1]<='Z')?country[1]:'0';
    q[1]=(country&&country[0]>='A'&&country[0]<='Z')?country[0]:'0';
    /* One 2.4GHz sub-band, 1..13, 5MHz channel spacing. */
    q[4]=81;q[5]=1;q[6]=1;q[7]=1;q[8]=13; /* CHNL_SPAN_5 is enum value 1. */
    q[60]=1;q[61]=1; /* Preserve the previous legacy layout on unknown firmware. */
    (void)normal_header(p,64U+sizeof(q),0x0f,seq,1);
    memcpy(p+64,q,sizeof(q));
    return 64U+sizeof(q);
}
static int parse_domain_capabilities(const unsigned char *p,unsigned bytes,unsigned *v2)
{
    if(!p||!v2||bytes<16||u16(p)!=bytes||p[4]!=0xec)return -1;
    unsigned count=u16(p+12),at=16,sku=0;
    if(!count||count>128||count>(bytes-at)/8)return -1;
    for(unsigned i=0;i<count;++i){
        if(bytes-at<8)return -1;
        unsigned tag=u32(p+at),n=u32(p+at+4);at+=8;
        if(n>bytes-at)return -1;
        if(tag==3){if(sku||n<12)return -1;sku=1;} /* TAG_CAP_SINGLE_SKU */
        at+=n;
    }
    if(bytes-at>3)return -1;
    while(at<bytes)if(p[at++])return -1;
    *v2=sku;return 0;
}
static int query_domain_capabilities(void)
{
    unsigned char command[64],buffer[4096];
    domain_v2=0;
    (void)normal_header(command,sizeof(command),0x8a,0x18,0);
    if(send_packet(command,sizeof(command)))return -1;
    for(unsigned i=0;i<2000;++i){
        unsigned bytes=0,ring=0;
        int error=pearl_wfdma_live_poll(radio,buffer,sizeof(buffer),&bytes,&ring);
        if(error<0)return -1;
        if(error==1&&ring==2&&bytes>=40){
            unsigned n=u16(buffer+24);
            if(n<=bytes-24&&buffer[28]==0xec&&buffer[29]==0x18){
                if(parse_domain_capabilities(buffer+24,n,&domain_v2))goto unavailable;
                pearl_wifi_log("YukinoXNU: WiFi NIC capability V2 tags=%u domain=%s\n",u16(buffer+36),domain_v2?"active-channel-v2":"legacy");
                return 0;
            }
        }
        if(!error)delay(1000);
    }
unavailable:
    pearl_wifi_log("YukinoXNU: WiFi NIC capability query unavailable; retaining legacy domain layout\n");
    return 0;
}
static void build_rx_filter(unsigned char *p,unsigned seq)
{
    unsigned char q[68]={0};
    p32(q,0x0d); /* directed | all-multicast | broadcast */
    (void)normal_header(p,64U+sizeof(q),0x0a,seq,1);
    memcpy(p+64,q,sizeof(q));
}
static void build_bss_info(unsigned char *p,unsigned seq)
{
    unsigned char q[116]={0};
    q[0]=0;   /* BSS0 */
    q[1]=1;   /* MEDIA_STATE_DISCONNECTED */
    q[2]=0;   /* INFRASTRUCTURE */
    q[3]=0;
    p16(q+44,0x0fff);
    p16(q+46,0x0fff);
    q[48]=0xff;
    q[52]=1;  /* ERP */
    q[53]=0;  /* open */
    q[54]=0;
    q[55]=0x7b;
    q[58]=4;  /* first non-BIP BMC WTBL entry on SOC7 */
    q[69]=1;  /* BAND_2G4 */
    q[93]=2;  /* NSS */
    (void)normal_header(p,64U+sizeof(q),0x12,seq,1);
    memcpy(p+64,q,sizeof(q));
}
static void build_bss_activate(unsigned char *p,unsigned seq,
                               const unsigned char mac[6],unsigned active)
{
    unsigned char q[12]={0};
    q[0]=0;q[1]=(unsigned char)active;q[2]=0;q[3]=0;
    if(active&&mac)memcpy(q+4,mac,6);
    q[10]=4;
    (void)normal_header(p,64U+sizeof(q),0x11,seq,1);
    memcpy(p+64,q,sizeof(q));
}
static int scan_uses_active_probe(const unsigned char country[2])
{
    /* The factory Pearl country profile and stock scan capture permit
     * directed transmission on these eleven 2.4 GHz channels. */
    return country[0]=='C' && country[1]=='N';
}
static void build_scan(unsigned char *p,unsigned seq,const unsigned char country[2])
{
    (void)normal_header(p,SCAN_CMD_BYTES,0x03,seq,1);
    unsigned char *q=p+SCAN_CMD_HEADER_BYTES;
    unsigned char active=(unsigned char)scan_uses_active_probe(country);
    q[0]=(unsigned char)seq;
    q[1]=0;   /* BSS0 */
    q[2]=active; /* SCAN_TYPE_ACTIVE_SCAN on the factory channel profile. */
    q[3]=active; /* SCAN_REQ_SSID_WILDCARD. */
    q[6]=2;   /* disable DBDC scan */
    q[7]=1;   /* auVersion */
    p16(q+154,active?40:120);
    p16(q+156,4000);
    q[158]=4; /* SCAN_CHANNEL_SPECIFIED */
    q[159]=11;
    for(unsigned i=0;i<11;++i){q[160+2*i]=1;q[161+2*i]=(unsigned char)(i+1);}
    p16(q+828,20);
    /* Leave aucBSSID zero for wildcard discovery, as in the stock requests. */
}
static int nvram_ready(struct lk_wifi_probe *s)
{
    unsigned bytes=0;const void *blob=pearl_nv_wifi_blob(&bytes);
    s->nvram_stage=1;
    if(blob&&bytes&&!lk_wifi_nvram_open(blob,bytes,&s->nvram)){
        s->nvram_stage=5;s->nvram_error=0;
        yukino_wifi_publish_mac(s->nvram.mac);
        return 0;
    }
    /* Fall back to the validated factory identity extractor.  The radio can
     * scan without the calibration TLVs; association still needs them. */
    const struct pearl_nv_identity *id=pearl_nv_identity();
    if(id&&id->wifi_valid){
        memcpy(s->nvram.mac,id->wifi_mac,6);
        if(id->country_valid){s->nvram.country[0]=id->country[0];s->nvram.country[1]=id->country[1];}
        s->nvram.enabled=1;s->nvram.size=bytes;s->nvram.tags=id->wifi_tags;
        s->nvram_stage=5;s->nvram_error=0;
        yukino_wifi_publish_mac(s->nvram.mac);
        pearl_wifi_log("YukinoXNU: WiFi board using identity fallback MAC (calibration blob unparsed)\n");
        return 0;
    }
    s->nvram_error=-1;
    return -1;
}
static int mask_poll_irqs(void)
{
    DTEntry node;const void *value;unsigned bytes;lk_u32 intids[2];
    if(SecureDTLookupEntry(NULL,"/yukino-wifi-memory",&node)!=kSuccess||
       SecureDTGetProperty(node,"poll-gic-intids",&value,&bytes)!=kSuccess||
       bytes!=sizeof(intids))return -1;
    memcpy(intids,value,sizeof(intids));
    if(intids[0]<32||intids[0]>=1020||intids[1]<32||intids[1]>=1020||
       intids[0]==intids[1])return -1;
    for(unsigned i=0;i<2;++i){
        int error=yukino_gic_mask_spi(intids[i]);
        pearl_wifi_log("YukinoXNU: WiFi polling GIC mask INTID=%u rc=%d\n",intids[i],error);
        if(error)return error;
    }
    return 0;
}
int yukino_wifi_board_probe(struct lk_wifi_probe *s,const struct lk_wifi_bundle *bundle)
{
    (void)bundle;
    if(!s)return -1;
    DTEntry node;const void *value;unsigned bytes;lk_u64 regs[10];
    if(SecureDTLookupEntry(NULL,"/wlan",&node)!=kSuccess||
       SecureDTGetProperty(node,"compatible",&value,&bytes)!=kSuccess||
       bytes!=sizeof("xiaomi,pearl-soc7-wifi")||memcmp(value,"xiaomi,pearl-soc7-wifi",bytes)||
       SecureDTGetProperty(node,"registers",&value,&bytes)!=kSuccess||bytes!=sizeof(regs))return -1;
    memcpy(regs,value,sizeof(regs));
    if(regs[0]!=0x18000000||regs[6]!=0x1c001000)return -1;
    if(owner_probe)return -2;
    /* Mask inherited firmware IRQs before activating this polling owner. */
    if(mask_poll_irqs())return -1;
    owner_probe=s;
    (void)pearl_nv_probe();
    if(nvram_ready(s))return -1;
    int error=pearl_wifi_power_begin_live();
    if(error){pearl_wifi_log("YukinoXNU: WiFi live power/ROM rc=%d\n",error);owner_probe=0;return error;}
    radio=pearl_wfdma_live_get();
    if(!radio){pearl_wifi_log("YukinoXNU: WiFi live WFDMA owner missing\n");pearl_wifi_power_end_live();owner_probe=0;return -1;}
    s->runtime_ready=1;s->device_active=1;s->control_ready=1;s->stage=200;
    error=query_domain_capabilities();
    if(error){
        pearl_wifi_log("YukinoXNU: WiFi capability transport failed rc=%d\n",error);
        pearl_wfdma_live_stop(radio);pearl_wifi_power_end_live();
        radio=0;owner_probe=0;return error;
    }
    /* NVRAM fragments are normal-space CMD_ID_SET_NVRAM_SETTINGS. */
    unsigned blob_bytes=0;const void *blob=pearl_nv_wifi_blob(&blob_bytes);
    if(blob&&blob_bytes){
        unsigned char fragment[1500];unsigned char packet[1564];
        struct lk_wifi_nvram nv;unsigned seq=0x20;
        if(!lk_wifi_nvram_open(blob,blob_bytes,&nv)){
            for(unsigned i=0;i<nv.tags;++i){
                unsigned used=0;
                if(lk_wifi_nvram_fragment(blob,blob_bytes,i,fragment,sizeof(fragment),&used))break;
                if(normal_header(packet,64U+1500U,0x48,seq++,1))break;
                memset(packet+64,0,1500);memcpy(packet+64,fragment,used);
                if(send_packet(packet,64U+1500U))break;
                delay(1000);
                ++s->nvram_submitted;
            }
        }
    }
    unsigned char cmd[1600];unsigned seq=0x50;
    if(normal_header(cmd,64U+12U,0x02,seq++,1))error=-1;
    else error=send_packet(cmd,64U+12U);
    if(!error){unsigned bytes=build_domain(cmd,seq++,s->nvram.country);error=send_packet(cmd,bytes);}
    if(!error){build_rx_filter(cmd,seq++);error=send_packet(cmd,64U+68U);}
    if(!error){build_bss_info(cmd,seq++);error=send_packet(cmd,64U+116U);}
    if(!error){delay(2000);build_bss_activate(cmd,seq++,s->nvram.mac,1);error=send_packet(cmd,64U+12U);}
    if(error){
        pearl_wifi_log("YukinoXNU: WiFi live control sequence failed rc=%d\n",error);
        pearl_wfdma_live_stop(radio);pearl_wifi_power_end_live();
        radio=0;owner_probe=0;return error;
    }
    pearl_wifi_log("YukinoXNU: WiFi live ready MAC=%02x:%02x:%02x:%02x:%02x:%02x country=%c%c nvram=%u\n",
        s->nvram.mac[0],s->nvram.mac[1],s->nvram.mac[2],s->nvram.mac[3],s->nvram.mac[4],s->nvram.mac[5],
        s->nvram.country[0]?s->nvram.country[0]:'0',s->nvram.country[1]?s->nvram.country[1]:'0',
        s->nvram_submitted);
    return 0;
}
int yukino_wifi_board_stop(void)
{
    int error=0;
    if(radio){pearl_wfdma_live_stop(radio);radio=0;}
    error=pearl_wifi_power_end_live();
    owner_probe=0;pearl_cdc_guard_stop();return error;
}
int yukino_wifi_runtime_enable(struct lk_wifi_probe *s,unsigned active)
{
    if(!s||!radio||active>1)return -1;
    unsigned char packet[128];unsigned seq=0x60;
    /* CMD_ID_NIC_POWER_CTRL mode 1 shuts N9 down; it is not an enable bit.
     * Keep the runtime/DMA owner alive and toggle the BSS activation only. */
    build_bss_activate(packet,seq++,s->nvram.mac,active);
    int e=send_packet(packet,64U+12U);
    if(!e)s->device_active=active;
    pearl_wifi_log("YukinoXNU: WiFi radio BSS active=%u rc=%d\n",active,e);
    return e;
}
static void scan_snapshot(const char *phase)
{
    struct pearl_wfdma_live_status st={0};
    int error=pearl_wfdma_live_status(radio,&st);
    pearl_wifi_log("YukinoXNU: WiFi scan %s status=%d own=%08x sync=%08x glo=%08x TX=%u/%u RX0=%u/%u RX2=%u/%u\n",
        phase,error,st.ownership,st.sync,st.global,st.tx_cidx,st.tx_didx,
        st.rx0_cidx,st.rx0_didx,st.rx2_cidx,st.rx2_didx);
}
int yukino_wifi_runtime_scan(struct lk_wifi_probe *s)
{
    if(!s||!radio||!s->control_ready||!s->device_active||s->scan_active)return -1;
    /* The hardware watchdog is a last-resort bus-hang recovery, not a scan
     * deadline.  Give the firmware time to answer; the scan timeout below
     * completes the request normally and stops the guard well before this. */
    int guard=pearl_cdc_guard_start(20);
    if(guard){pearl_wifi_log("YukinoXNU: WiFi scan watchdog unavailable rc=%d\n",guard);return -1;}
    unsigned char packet[SCAN_CMD_BYTES];
    unsigned seq=(scan_sequence+1U)&255U;
    scan_snapshot("before");
    build_scan(packet,seq,s->nvram.country);
    scan_sequence=seq;
    int e=send_packet(packet,sizeof(packet));
    if(!e){
        s->scan_active=1;s->scan_done=0;s->scan_sequence=seq;s->scan_received=0;s->scan_channels=0;
        s->scan_raw=s->scan_rejected=0;s->scan_error=0;
        scan_polls=0;scan_frames=0;
    }
    pearl_wifi_log("YukinoXNU: WiFi scan submit seq=%u mode=%s rc=%d\n",
        seq,scan_uses_active_probe(s->nvram.country)?"active":"passive",e);
    if(e)pearl_cdc_guard_stop();
    return e;
}
static int parse_frame(const unsigned char *buf,unsigned bytes)
{
    if(bytes<32)return -1;
    unsigned d0=buf[0]|(unsigned)buf[1]<<8|(unsigned)buf[2]<<16|(unsigned)buf[3]<<24;
    unsigned d1=buf[4]|(unsigned)buf[5]<<8|(unsigned)buf[6]<<16|(unsigned)buf[7]<<24;
    unsigned d2=buf[8]|(unsigned)buf[9]<<8|(unsigned)buf[10]<<16|(unsigned)buf[11]<<24;
    unsigned d3=buf[12]|(unsigned)buf[13]<<8|(unsigned)buf[14]<<16|(unsigned)buf[15]<<24;
    unsigned total=d0&0xffff;
    unsigned pkt=(d0>>27)&0x1f;
    unsigned sw=(d0>>16)&0x380fU;
    if(total<24||total>bytes)return -1;
    if(pkt!=2&&sw!=0x3801U)return -1;
    if(d1&(0x0b800000U))return -2; /* FCS/ICV/CLM/cipher mismatch */
    unsigned groups=(d1>>11)&0x1f;
    unsigned off=24;
    if(groups&8)off+=16;
    if(groups&1)off+=16;
    if(groups&2)off+=8;
    if(groups&4)off+=8;
    if(groups&16)off+=72;
    off+=(d2>>14)&3;
    if(off+36>total)return -1;
    const unsigned char *f=buf+off;unsigned n=total-off;
    unsigned fc=u16(f);
    if((fc&0x00fc)!=0x0080U&&(fc&0x00fc)!=0x0050U)return 1;
    if((fc&0x4703U)||u16(f+22)&15)return -1;
    unsigned any=0;for(unsigned i=16;i<22;++i)any|=f[i];if(!any)return -1;
    struct lk_wifi_bss b={0};
    b.interval=(unsigned short)u16(f+32);b.capability=(unsigned short)u16(f+34);
    for(unsigned i=0;i<6;++i)b.bssid[i]=f[16+i];
    unsigned at=36,ssid=0;b.rssi=-95;
    while(at+2<=n){
        unsigned id=f[at],len=f[at+1];
        if(len>n-at-2)return -1;
        const unsigned char *v=f+at+2;
        if(id==0){if(ssid++||len>32)return -1;b.ssid_bytes=len;memcpy(b.ssid,v,len);}
        if(id==3&&len==1)b.channel=v[0];
        if((id==1||id==50))for(unsigned i=0;i<len&&b.rate_count<15;++i)b.rates[b.rate_count++]=v[i]&127;
        if(len+2<=LK_WIFI_SCAN_IE_MAX-b.ie_bytes){memcpy(b.ies+b.ie_bytes,f+at,len+2);b.ie_bytes+=len+2;}
        at+=len+2;
    }
    if(!ssid||!b.channel){
        unsigned ch=(d3>>8)&255;
        if(!b.channel&&ch>=1&&ch<=14)b.channel=ch;
    }
    if(!b.channel||b.channel>14)return -1;
    if(!logged_frames){
        logged_frames=1;
        pearl_wifi_log("YukinoXNU: WiFi first data RXD=%08x/%08x/%08x/%08x groups=%x off=%u frame=%u SSID=%u ch=%u\n",
            d0,d1,d2,d3,groups,off,n,b.ssid_bytes,b.channel);
    }
    ++scan_frames;
    yukino_wifi_network_scan_bss(&b);
    return 0;
}
static void finish_scan(struct lk_wifi_probe *s,int error)
{
    s->scan_active=0;
    s->scan_done=0;
    s->scan_error=error;
    pearl_cdc_guard_stop();
    yukino_wifi_network_scan_complete(error,s->scan_channels,s->scan_received);
    pearl_wifi_log("YukinoXNU: WiFi scan done seq=%u frames=%u raw=%u rejected=%u rc=%d\n",
        scan_sequence,scan_frames,s->scan_raw,s->scan_rejected,error);
}
int yukino_wifi_runtime_poll(struct lk_wifi_probe *s)
{
    if(!s||!radio||s->runtime_ready!=1)return -1;
    /* Capture the first two RX polls in pstore, including the one that
     * stopped after the first empty poll on Pearl. Arming the trace does
     * not perform a readiness probe or access hardware. */
    unsigned trace=s->scan_active&&scan_polls<2U;
    pearl_wifi_progress_mark(PEARL_WIFI_POLL_BEGIN,scan_polls);
    if(trace)pearl_wifi_log("YukinoXNU: WiFi runtime enter poll=%u; watchdog pet begin\n",scan_polls);
    if(s->scan_active){
        pearl_cdc_guard_pet();
        if((scan_polls%20U)==0U){
            struct pearl_wfdma_live_status st={0};
            int se=pearl_wfdma_live_status(radio,&st);
            pearl_wifi_log("YukinoXNU: WiFi scan poll=%u active=%u done=%u raw=%u rejected=%u status=%d TX=%u/%u RX0=%u/%u RX2=%u/%u\n",
                scan_polls,s->scan_active,s->scan_done,s->scan_raw,s->scan_rejected,se,
                st.tx_cidx,st.tx_didx,st.rx0_cidx,st.rx0_didx,st.rx2_cidx,st.rx2_didx);
        }
    }
    pearl_wifi_progress_mark(PEARL_WIFI_PET_END,scan_polls);
    if(trace)pearl_wifi_log("YukinoXNU: WiFi watchdog pet end poll=%u\n",scan_polls);
    if(trace){
        if(!scan_polls)pearl_wifi_log("YukinoXNU: WiFi scan first RX poll\n");
        pearl_wifi_log("YukinoXNU: WiFi RX trace arm begin poll=%u\n",scan_polls);
        pearl_wifi_progress_mark(PEARL_WIFI_TRACE_BEGIN,scan_polls);
        pearl_wfdma_live_trace_begin(radio);
        pearl_wifi_progress_mark(PEARL_WIFI_TRACE_END,scan_polls);
        pearl_wifi_log("YukinoXNU: WiFi RX trace arm end poll=%u\n",scan_polls);
    }
    unsigned char buffer[4096];
    for(unsigned i=0;i<32;++i){
        unsigned bytes=0,ring=0;
        if((i&7U)==0U)pearl_cdc_guard_pet();
        int e=pearl_wfdma_live_poll(radio,buffer,sizeof(buffer),&bytes,&ring);
        if(trace&&i<2)pearl_wifi_log("YukinoXNU: WiFi scan RX returned poll=%u batch=%u rc=%d bytes=%u ring=%u\n",
            scan_polls,i,e,bytes,ring);
        if(e==0)break;
        if(e<0){
            if(s->scan_active)finish_scan(s,e);
            return e;
        }
        ++s->runtime_events;
        if(ring==2){
            if(bytes<24+12)continue;
            const unsigned char *p=buffer+24;
            unsigned len=u16(p),type=u16(p+2),eid=p[4],seq=p[5];
            if(len<12||len>bytes-24)continue;
            /* Vendor EVENT_DEBUG_MSG has a 12-byte header after WIFI_EVENT.
             * Preserve bounded ASCII diagnostics instead of hiding the reason
             * firmware rejected a command behind a generic scan timeout. */
            if(eid==0x27&&len>=24&&p[14]==3&&(s->scan_active||logged_fw<8)){
                unsigned n=u16(p+20);
                if(n<=len-24){
                    char message[256];if(n>255)n=255;
                    for(unsigned j=0;j<n;++j){unsigned char ch=p[24+j];message[j]=ch>=32&&ch<127?(char)ch:' ';}
                    message[n]=0;++logged_fw;
                    pearl_wifi_log("YukinoXNU: WiFi firmware: %s\n",message);
                }
            }
            if(logged_events<24||(s->scan_active&&eid!=7)){
                ++logged_events;
                pearl_wifi_log("YukinoXNU: WiFi evt len=%u type=%04x eid=%u seq=%u data=%02x%02x%02x%02x\n",
                    len,type,eid,seq,len>12?p[12]:0,len>13?p[13]:0,len>14?p[14]:0,len>15?p[15]:0);
            }
            if(eid==13&&len>=20&&s->scan_active){
                unsigned scan=p[12];
                /* EVENT_SCAN_DONE: sequence + sparse flag + CHANNEL_INFO,
                 * then ucCompleteChanCount at payload offset 4. */
                if(scan==scan_sequence){
                    s->scan_done=1;s->scan_channels=p[16];
                    pearl_wifi_log("YukinoXNU: WiFi scan completion seq=%u channels=%u state=%u version=%u bytes=%u\n",
                        scan,p[16],p[17],p[18],len);
                }
            }else if((eid==0||eid==0xfd)&&len>=14){
                s->command_status=p[13];
            }
        }else if(ring==0){
            ++s->scan_raw;
            int e=parse_frame(buffer,bytes);
            if(e<0)++s->scan_rejected;
            else if(!e)++s->scan_received;
        }
    }
    if(s->scan_active){
        ++scan_polls;
        if(s->scan_done||scan_polls>=SCAN_TIMEOUT_POLLS){
            if(!s->scan_done){
                unsigned char cancel[64U+4U];
                (void)normal_header(cancel,sizeof(cancel),0x1b,scan_sequence,1);
                cancel[64]=(unsigned char)scan_sequence;
                int rc=send_packet(cancel,sizeof(cancel));
                pearl_wifi_log("YukinoXNU: WiFi scan cancel seq=%u rc=%d\n",scan_sequence,rc);
            }
            scan_snapshot("end");
            finish_scan(s,s->scan_done&&s->scan_channels?0:-3);
            return 0;
        }
    }
    pearl_wifi_progress_mark(PEARL_WIFI_POLL_END,scan_polls);
    if(trace)pearl_wifi_log("YukinoXNU: WiFi scan runtime returned polls=%u active=%u\n",scan_polls,s->scan_active);
    if(!s->scan_active)pearl_cdc_guard_stop();
    return 0;
}
int yukino_wifi_runtime_join(struct lk_wifi_probe *s,const struct lk_wifi_join *join,const struct lk_wifi_bss *ap)
{
    (void)s;(void)join;(void)ap;
    return -1;
}
void yukino_wifi_runtime_disconnect(void){}
int yukino_wifi_runtime_output(const void *p,unsigned bytes){(void)p;(void)bytes;return -1;}
void yukino_wifi_runtime_data_counts(unsigned *tx,unsigned *rx){if(tx)*tx=0;if(rx)*rx=0;}
