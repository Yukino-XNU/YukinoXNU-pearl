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
#include <libkern/libkern.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>

int pearl_wifi_power_begin_live(void);
int pearl_wifi_power_end_live(void);
void yukino_wifi_publish_mac(const unsigned char *);
extern void delay(int);

#define SCAN_CMD_HEADER_BYTES 64U
#define SCAN_CMD_BYTES 1252U
#define SCAN_PAYLOAD_BYTES 1188U
#define SCAN_TIMEOUT_POLLS 400U

static struct lk_wifi_probe *owner_probe;
static struct pearl_wfdma_live *radio;
static unsigned tx_head=1;
static unsigned scan_sequence;
static unsigned scan_polls;
static unsigned scan_frames;
static unsigned logged_events,logged_frames;

static unsigned u16(const unsigned char *p){return p[0]|(unsigned)p[1]<<8;}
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
    p[37]=0x20; /* CONNAC2X_WIFI_CMD packet */
    p[38]=(unsigned char)set;
    p[39]=(unsigned char)seq;
    p[42]=0;
    return 0;
}
static int send_packet(const unsigned char *packet,unsigned bytes)
{
    if(!radio||!packet||bytes>4096)return -1;
    unsigned slot=tx_head++%PEARL_WFDMA_TX_RING_SIZE;
    return pearl_wfdma_live_send(radio,packet,bytes,slot);
}
static int send_simple(unsigned cid,unsigned seq,const void *payload,unsigned bytes)
{
    unsigned char packet[512];
    if(bytes>sizeof(packet)-64U)return -1;
    if(normal_header(packet,64U+bytes,cid,seq,1))return -1;
    if(bytes)memcpy(packet+64,payload,bytes);
    return send_packet(packet,64U+bytes);
}
static void build_domain(unsigned char *p,unsigned seq,const unsigned char country[2])
{
    unsigned char q[64]={0};
    q[0]=(country&&country[0]>='A'&&country[0]<='Z')?country[0]:'0';
    q[1]=(country&&country[1]>='A'&&country[1]<='Z')?country[1]:'0';
    /* One 2.4GHz sub-band, 1..13, 5MHz channel spacing. */
    q[4]=81;q[5]=1;q[6]=5;q[7]=1;q[8]=13;
    q[60]=0; /* 20/40MHz */
    q[61]=1; /* 5GHz 20MHz only until 5GHz is brought up */
    (void)normal_header(p,64U+sizeof(q),0x0f,seq,1);
    memcpy(p+64,q,sizeof(q));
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
static void build_scan(unsigned char *p,unsigned seq)
{
    (void)normal_header(p,SCAN_CMD_BYTES,0x03,seq,1);
    unsigned char *q=p+SCAN_CMD_HEADER_BYTES;
    q[0]=(unsigned char)seq;
    q[1]=0;   /* BSS0 */
    q[2]=1;   /* full scan */
    q[3]=0;
    q[4]=0;
    q[5]=0;
    q[6]=2;   /* disable DBDC scan */
    q[7]=1;   /* auVersion */
    p16(q+152,0);
    p16(q+154,120);
    p16(q+156,4000);
    q[158]=4; /* SCAN_CHANNEL_SPECIFIED */
    q[159]=11;
    for(unsigned i=0;i<11;++i){q[160+2*i]=1;q[161+2*i]=(unsigned char)(i+1);}
    p16(q+224,0);
    q[826]=0;q[827]=0;
    p16(q+828,20);
    memset(q+1110,0xff,6); /* aucBSSID: broadcast */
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
        printf("YukinoXNU: WiFi board using identity fallback MAC (calibration blob unparsed)\n");
        return 0;
    }
    s->nvram_error=-1;
    return -1;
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
    owner_probe=s;
    if(nvram_ready(s))return -1;
    int error=pearl_wifi_power_begin_live();
    if(error){printf("YukinoXNU: WiFi live power/ROM rc=%d\n",error);owner_probe=0;return error;}
    radio=pearl_wfdma_live_get();
    if(!radio){printf("YukinoXNU: WiFi live WFDMA owner missing\n");pearl_wifi_power_end_live();owner_probe=0;return -1;}
    s->runtime_ready=1;s->device_active=1;s->control_ready=1;s->stage=200;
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
    if(!error){build_domain(cmd,seq++,s->nvram.country);error=send_packet(cmd,64U+64U);}
    if(!error){build_rx_filter(cmd,seq++);error=send_packet(cmd,64U+68U);}
    if(!error){build_bss_info(cmd,seq++);error=send_packet(cmd,64U+116U);}
    if(!error){delay(2000);build_bss_activate(cmd,seq++,s->nvram.mac,1);error=send_packet(cmd,64U+12U);}
    if(error){
        printf("YukinoXNU: WiFi live control sequence failed rc=%d\n",error);
        pearl_wfdma_live_stop(radio);pearl_wifi_power_end_live();
        radio=0;owner_probe=0;return error;
    }
    printf("YukinoXNU: WiFi live ready MAC=%02x:%02x:%02x:%02x:%02x:%02x country=%c%c nvram=%u\n",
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
    owner_probe=0;return error;
}
int yukino_wifi_runtime_enable(struct lk_wifi_probe *s,unsigned active)
{
    if(!s||!radio||active>1)return -1;
    unsigned char packet[128];unsigned seq=0x60;
    unsigned char power[4]={(unsigned char)active,0,0,0};
    int e=send_simple(0x04,seq++,power,sizeof(power));
    if(!e){build_bss_activate(packet,seq++,s->nvram.mac,active);e=send_packet(packet,64U+12U);}
    s->device_active=active;return e;
}
int yukino_wifi_runtime_scan(struct lk_wifi_probe *s)
{
    if(!s||!radio||!s->control_ready||!s->device_active||s->scan_active)return -1;
    unsigned char packet[SCAN_CMD_BYTES];
    unsigned seq=0x70;
    build_scan(packet,seq);
    int e=send_packet(packet,sizeof(packet));
    if(!e){
        s->scan_active=1;s->scan_done=0;s->scan_sequence=seq;s->scan_received=0;
        s->scan_raw=s->scan_rejected=0;s->scan_error=0;
        scan_sequence=seq;scan_polls=0;scan_frames=0;
    }
    printf("YukinoXNU: WiFi scan submit seq=%u rc=%d\n",seq,e);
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
        printf("YukinoXNU: WiFi first data RXD=%08x/%08x/%08x/%08x groups=%x off=%u frame=%u SSID=%u ch=%u\n",
            d0,d1,d2,d3,groups,off,n,b.ssid_bytes,b.channel);
    }
    ++scan_frames;
    yukino_wifi_network_scan_bss(&b);
    return 0;
}
int yukino_wifi_runtime_poll(struct lk_wifi_probe *s)
{
    if(!s||!radio||s->runtime_ready!=1)return -1;
    unsigned char buffer[4096];
    for(unsigned i=0;i<32;++i){
        unsigned bytes=0,ring=0;
        int e=pearl_wfdma_live_poll(radio,buffer,sizeof(buffer),&bytes,&ring);
        if(e==0)break;
        if(e<0)return e;
        ++s->runtime_events;
        if(ring==2){
            if(bytes<24+12)continue;
            const unsigned char *p=buffer+24;
            unsigned len=u16(p),type=u16(p+2),eid=p[4],seq=p[5];
            if(logged_events<24){
                ++logged_events;
                printf("YukinoXNU: WiFi evt len=%u type=%04x eid=%u seq=%u data=%02x%02x%02x%02x\n",
                    len,type,eid,seq,p[12],p[13],p[14],p[15]);
            }
            if(eid==13&&s->scan_active){
                unsigned scan=p[12];
                if(scan==scan_sequence){s->scan_done=1;s->scan_channels=p[13];}
            }else if(eid==0||eid==0xfd){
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
            int error=s->scan_done?0:-3;
            s->scan_active=0;s->scan_done=0;s->scan_error=error;
            yukino_wifi_network_scan_complete(error,s->scan_channels,s->scan_received);
            printf("YukinoXNU: WiFi scan done seq=%u frames=%u raw=%u rejected=%u rc=%d\n",
                scan_sequence,scan_frames,s->scan_raw,s->scan_rejected,error);
        }
    }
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
