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
#define PASSIVE_SCAN_DWELL_MS 120U
/* The worker polls every 20 ms. Leave the firmware time to finish and
 * publish SCAN_DONE before the independent host cancellation deadline. */
#define SCAN_TIMEOUT_POLLS 600U
#define DOMAIN_LEGACY_BYTES 56U /* 4-byte header, six 8-byte subbands, 4-byte trailer. */
#define DOMAIN_V2_BYTES 100U /* 12-byte header + eleven 8-byte channels. */
#define POWER_LIMIT_CMD_BYTES (64U+8U+61U*24U)
#define RX_SW_TYPE_MASK 0x380fU
#define RX_SW_FRAME 0x3801U
#define XAGA_BMC_WLAN_INDEX 4U
#define PEARL_AIS_OWN_MAC_INDEX 1U
#define PEARL_AIS_BMC_WLAN_INDEX 5U

enum country_power_format {
    POWER_LIMIT_11AC_V2=1,
    POWER_LIMIT_ANT_V2=7,
    POWER_LIMIT_HE_160=8,
};

static struct lk_wifi_probe *owner_probe;
static struct pearl_wfdma_live *radio;
static unsigned char command_sequence;
static unsigned scan_sequence=0x6f;
static unsigned scan_polls;
static unsigned scan_frames;
static unsigned logged_events,logged_frames,logged_fw;
static int scan_capability_pending=-1;
static unsigned scan_capability_probed;
static unsigned domain_v2;
static unsigned scan_2g_only;
static unsigned scan_passive_channel;
static unsigned scan_mcu_diagnostics;
static unsigned use_xaga_scan_setup;
static unsigned use_pearl_bss_indices;
static unsigned use_xaga_minimal;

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
    /* WFDMA command length covers the 32-byte WIFI_CMD tail plus payload.
     * total-64 broke COUNTRY_POWER type 7, so keep the validated total-32. */
    p16(p+32,total-32U);
    p16(p+34,0x8000U); /* CONNAC2X u2PQ_ID used by the shipping driver. */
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
    /* 2.4GHz 1..13 (5MHz span) plus the CN 5GHz 20MHz sub-bands.  The
     * firmware's CMD_SET_DOMAIN_INFO accepts up to six CMD_SUBBAND_INFO
     * records; Android's stock scan uses 36..64 and 149..165. */
    q[4]=81;q[5]=1;q[6]=1;q[7]=1;q[8]=13;
    if(!scan_2g_only){
        q[12]=115;q[13]=2;q[14]=4;q[15]=36;q[16]=4;
        q[20]=118;q[21]=2;q[22]=4;q[23]=52;q[24]=4;
        q[28]=125;q[29]=2;q[30]=4;q[31]=149;q[32]=5;
    }
    q[52]=1;q[53]=1; /* 2.4 GHz and 5 GHz bandwidths after the six subbands. */
    (void)normal_header(p,64U+sizeof(q),0x0f,seq,1);
    memcpy(p+64,q,sizeof(q));
    return 64U+sizeof(q);
}
static int country_is_cn(const unsigned char country[2])
{
    return country[0]=='C'&&country[1]=='N';
}
/* SOC7 gen4m legacy country power table. rlm_txpwr_init.h supplies the CN
 * half-dBm limits and rlm_domain.c supplies the channel strides. The
 * firmware consumes the whole 1472-byte union even for the shorter AC
 * records and the empty antenna table used without txpowerctrl.cfg. */
static void build_cn_power_limit(unsigned char *p,unsigned seq,
                                 enum country_power_format format)
{
    static const struct {
        unsigned char first,last,step,limit;
    } subbands[]={
        {1,14,1,40}, {36,50,2,46}, {52,64,2,46},
        {100,144,2,63}, {149,165,2,63},
    };
    (void)normal_header(p,POWER_LIMIT_CMD_BYTES,0x49,seq,1);
    unsigned char *q=p+64;
    q[4]=format!=POWER_LIMIT_11AC_V2; /* fgPwrTblKeep */
    q[6]=(unsigned char)format;
    q[7]=1;
    if(format==POWER_LIMIT_ANT_V2)return;

    p16(q,('C'<<8)|'N');
    unsigned stride=format==POWER_LIMIT_HE_160?24U:15U;
    unsigned rates=format==POWER_LIMIT_HE_160?21U:12U;
    unsigned char *entry=q+8;
    for(unsigned i=0;i<sizeof(subbands)/sizeof(subbands[0]);++i){
        for(unsigned channel=subbands[i].first;channel<=subbands[i].last;
            channel+=subbands[i].step){
            entry[0]=(unsigned char)channel;
            memset(entry+1,subbands[i].limit,rates);
            entry+=stride;
            ++q[3];
        }
    }
}
static int send_country_power_limits(unsigned char *p,unsigned char *seq,
                                     const unsigned char country[2])
{
    if(domain_v2||!country_is_cn(country))return 0;
    static const enum country_power_format formats[]={
        POWER_LIMIT_11AC_V2,POWER_LIMIT_HE_160,POWER_LIMIT_ANT_V2,
    };
    for(unsigned i=0;i<sizeof(formats)/sizeof(formats[0]);++i){
        unsigned sequence=(*seq)++;
        build_cn_power_limit(p,sequence,formats[i]);
        int error=send_packet(p,POWER_LIMIT_CMD_BYTES);
        pearl_wifi_log("YukinoXNU: WiFi country power type=%u seq=%u bytes=%u tx=%d\n",
            (unsigned)formats[i],sequence,POWER_LIMIT_CMD_BYTES,error);
        if(error)return error;
    }
    return 0;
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
static int send_nic_capability_query(unsigned seq)
{
    unsigned char command[64];
    (void)normal_header(command,sizeof(command),0x8a,seq,0);
    return send_packet(command,sizeof(command));
}
/* Positive tag count for a valid reply, zero if unavailable, negative on
 * transport error. Use only while the worker has no scan in flight. */
static int query_nic_capability(unsigned seq,unsigned *v2)
{
    unsigned char buffer[4096];
    if(send_nic_capability_query(seq))return -1;
    for(unsigned i=0;i<2000;++i){
        unsigned bytes=0,ring=0;
        int error=pearl_wfdma_live_poll(radio,buffer,sizeof(buffer),&bytes,&ring);
        if(error<0)return -1;
        if(error==1&&ring==2&&bytes>=40){
            const unsigned char *event=buffer+24;
            unsigned n=u16(event);
            if(n<=bytes-24&&event[4]==0xec&&event[5]==seq){
                if(parse_domain_capabilities(event,n,v2))return 0;
                return u16(event+12);
            }
        }
        if(!error)delay(1000);
    }
    return 0;
}
static int query_domain_capabilities(void)
{
    domain_v2=0;
    int tags=query_nic_capability(0x18,&domain_v2);
    if(tags<0)return tags;
    if(tags)
        pearl_wifi_log("YukinoXNU: WiFi NIC capability V2 tags=%u domain=%s\n",
            (unsigned)tags,domain_v2?"active-channel-v2":"legacy");
    else
        pearl_wifi_log("YukinoXNU: WiFi NIC capability query unavailable; retaining legacy domain layout\n");
    return 0;
}
static void probe_idle_capability(const char *phase)
{
    unsigned format=0;
    unsigned seq=++command_sequence;
    int tags=query_nic_capability(seq,&format);
    pearl_wifi_log("YukinoXNU: WiFi MCU probe phase=%s seq=%u result=%s tags=%u\n",
        phase,seq,tags>0?"reply":tags?"transport-error":"no-reply",
        tags>0?(unsigned)tags:0);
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
    q[3]=0;   /* SSID length: wildcard scan has no BSS */
    q[42]=1;  /* ucIsQBSS */
    p16(q+44,0x0ff0); /* 2.4G operational rates */
    p16(q+46,0x0150); /* 2.4G basic rates */
    q[48]=0xff; /* ucStaRecIdxOfAP = invalid */
    p16(q+50,0x004b); /* RATE_OFDM_6M */
    q[52]=3;  /* OFDM non-HT basic PHY */
    q[53]=0;  /* AUTH_MODE_OPEN */
    q[54]=1;  /* encryption disabled */
    q[55]=0x18; /* OFDM|HT */
    q[58]=use_pearl_bss_indices?PEARL_AIS_BMC_WLAN_INDEX:XAGA_BMC_WLAN_INDEX;
    q[68]=0;  /* rBssRlmParam.ucBssIndex */
    q[69]=1;  /* BAND_2G4 */
    q[70]=1;  /* xaga's disconnected BSS uses channel 1 before scan */
    q[81]=1;  /* short slot */
    q[87]=1;  /* ucTxNss */
    q[88]=1;  /* ucRxNss */
    q[90]=0xff; /* ucDBDCBand = auto */
    q[91]=0;  /* ucWmmSet */
    q[93]=1;  /* ucNss */
    (void)normal_header(p,64U+sizeof(q),0x12,seq,1);
    memcpy(p+64,q,sizeof(q));
}
static void build_bss_activate(unsigned char *p,unsigned seq,
                               const unsigned char mac[6],unsigned active)
{
    unsigned char q[12]={0};
    q[0]=0;q[1]=(unsigned char)active;q[2]=0;
    /* Pearl's working gen4m AIS0 activation uses OwnMac1 / BMCIndex 5.
     * gen4m reserves OwnMac0 for MBSS. Match the same indices on disable. */
    q[3]=use_pearl_bss_indices?PEARL_AIS_OWN_MAC_INDEX:0;
    if(active&&mac)memcpy(q+4,mac,6);
    q[10]=use_pearl_bss_indices?PEARL_AIS_BMC_WLAN_INDEX:XAGA_BMC_WLAN_INDEX;
    (void)normal_header(p,64U+sizeof(q),0x11,seq,1);
    memcpy(p+64,q,sizeof(q));
}
static int scan_uses_active_probe(const unsigned char country[2])
{
    return !scan_passive_channel&&country_is_cn(country);
}
static void build_scan(unsigned char *p,unsigned cmd_seq,unsigned scan_seq,
                       const unsigned char country[2])
{
    int active=scan_uses_active_probe(country);
    (void)normal_header(p,SCAN_CMD_BYTES,0x03,cmd_seq,1);
    unsigned char *q=p+SCAN_CMD_HEADER_BYTES;
    q[0]=(unsigned char)scan_seq;
    q[1]=0;   /* BSS0 */
    q[2]=(unsigned char)active;
    q[3]=1;   /* SCAN_REQ_SSID_WILDCARD, including passive scans. */
    q[5]=active?2U:0U; /* num_probe_req */
    q[6]=0;   /* scn_func_mask; the shipping scan leaves it clear. */
    q[7]=1;   /* auVersion */
    p16(q+152,0);
    p16(q+154,scan_passive_channel?PASSIVE_SCAN_DWELL_MS:50);
    p16(q+156,5000); /* u2TimeoutValue, as the shipping AIS scan. */
    p16(q+828,scan_passive_channel?PASSIVE_SCAN_DWELL_MS:20);
    q[158]=4; /* SCAN_CHANNEL_SPECIFIED */
    if(scan_passive_channel){
        q[159]=1;
        q[160]=1; /* 2.4 GHz */
        q[161]=(unsigned char)scan_passive_channel;
        return;
    }
    /* The shipping scan list is 13 x 2.4GHz plus the non-DFS 5GHz set.
     * Active scans must not request DFS channels (52..64). */
    static const unsigned char channels5g[9]={
        36,40,44,48,149,153,157,161,165
    };
    q[159]=scan_2g_only?13:22;
    for(unsigned i=0;i<13;++i){q[160+2*i]=1;q[161+2*i]=(unsigned char)(i+1);}
    if(!scan_2g_only){
        for(unsigned i=0;i<9;++i){
            q[160+2*(13+i)]=2;
            q[161+2*(13+i)]=channels5g[i];
        }
    }
    /* aucBSSID and aucRandomMac stay zero; scn_func_mask does not select
     * a randomized address in this profile. */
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
static int configure_runtime(struct lk_wifi_probe *s)
{
    s->nvram_submitted=0;
    unsigned blob_bytes=0;
    const void *blob=pearl_nv_wifi_blob(&blob_bytes);
    struct lk_wifi_nvram nv;
    if(lk_wifi_nvram_open(blob,blob_bytes,&nv))return -1;

    unsigned char packet[64U+LK_WIFI_NVRAM_FRAGMENT];
    unsigned char seq=0x19; /* After the 0x18 NIC capability query. */
    if(!use_xaga_scan_setup){
        (void)normal_header(packet,64U+4U,0x04,seq++,1);
        int error=send_packet(packet,64U+4U);
        if(error)return error;
    }
    (void)normal_header(packet,64U+12U,0x02,seq++,1);
    int error=send_packet(packet,64U+12U);
    if(error)return error;
    if(use_xaga_minimal){
        /* xaga b730de2 first-scan order: BASIC_CONFIG, DOMAIN_INFO,
         * BSS_ACTIVATE, scan.  No country-power, NVRAM-fragment or PS
         * commands are sent; their 1.5 KiB payloads are the main difference
         * from the sequence that currently traps the firmware. */
        delay(20000);
        unsigned domain_bytes=build_domain(packet,seq++,s->nvram.country);
        error=send_packet(packet,domain_bytes);
        if(error)return error;
        delay(20000);
        build_bss_activate(packet,seq++,s->nvram.mac,1);
        error=send_packet(packet,64U+12U);
        if(error)return error;
        pearl_wifi_log("YukinoXNU: WiFi xaga minimal activation own-mac=%u bmc=%u\n",
            packet[64+3],packet[64+10]);
        delay(30000);
        command_sequence=(unsigned char)(seq-1);
        return 0;
    }
    if(use_xaga_scan_setup)delay(20000);
    unsigned bytes=build_domain(packet,seq++,s->nvram.country);
    error=send_packet(packet,bytes);
    if(error)return error;
    if(use_xaga_scan_setup)delay(20000);
    error=send_country_power_limits(packet,&seq,s->nvram.country);
    if(error)return error;
    /* wlanLoadManufactureData sends the regulatory commands before NVRAM. */
    for(unsigned i=0;i<nv.tags;++i){
        unsigned used=0;
        (void)normal_header(packet,sizeof(packet),0x48,seq++,1);
        if(lk_wifi_nvram_fragment(blob,blob_bytes,i,packet+64,
                                  LK_WIFI_NVRAM_FRAGMENT,&used))return -1;
        error=send_packet(packet,sizeof(packet));
        if(error)return error;
        ++s->nvram_submitted;
        delay(1000);
    }

    if(use_xaga_scan_setup){
        /* The full reset (PM_BSS_ABORT + remove STA records) trapped the
         * firmware before the first scan.  Keep only the disconnected BSS
         * descriptor; activation follows below. */
        build_bss_info(packet,seq++);
        error=send_packet(packet,64U+116U);
        if(error)return error;
        delay(2000);
    }else{
        build_rx_filter(packet,seq++);
        error=send_packet(packet,64U+68U);
        if(error)return error;
        build_bss_info(packet,seq++);
        error=send_packet(packet,64U+116U);
        if(error)return error;
        delay(2000);
    }
    build_bss_activate(packet,seq++,s->nvram.mac,1);
    error=send_packet(packet,64U+12U);
    if(error)return error;
    if(use_pearl_bss_indices)
        pearl_wifi_log("YukinoXNU: WiFi Pearl AIS activation own-mac=%u bmc=%u\n",
            packet[64+3],packet[64+10]);
    /* CMD_SET_PS_PROFILE: BSS0 CAM so the scan engine stays awake.  The
     * vendor struct is 8 bytes (ucBssIndex, ucPsProfile), not 4. */
    (void)normal_header(packet,64U+8U,0x05,seq++,1);
    packet[64]=0; /* BSS0 */
    packet[65]=0; /* CAM/Active */
    error=send_packet(packet,64U+8U);
    if(error)return error;
    if(use_xaga_scan_setup){
        delay(30000);
        command_sequence=(unsigned char)(seq-1);
        return 0;
    }
    command_sequence=(unsigned char)(seq-1);
    return 0;
}
int yukino_wifi_board_probe(struct lk_wifi_probe *s,const struct lk_wifi_bundle *bundle)
{
    (void)bundle;
    if(!s)return -1;
    unsigned two_g=0;
    if(PE_parse_boot_argn("yukino-wifi-2g",&two_g,sizeof(two_g)))
        scan_2g_only=two_g?1U:0U;
    DTEntry node;const void *value;unsigned bytes;lk_u64 regs[10];
    if(SecureDTLookupEntry(NULL,"/wlan",&node)!=kSuccess||
       SecureDTGetProperty(node,"compatible",&value,&bytes)!=kSuccess||
       bytes!=sizeof("xiaomi,pearl-soc7-wifi")||memcmp(value,"xiaomi,pearl-soc7-wifi",bytes)||
       SecureDTGetProperty(node,"registers",&value,&bytes)!=kSuccess||bytes!=sizeof(regs))return -1;
    memcpy(regs,value,sizeof(regs));
    if(regs[0]!=0x18000000||regs[6]!=0x1c001000)return -1;
    if(owner_probe)return -2;
    use_xaga_scan_setup=0;
    (void)PE_parse_boot_argn("wfxaga",&use_xaga_scan_setup,sizeof(use_xaga_scan_setup));
    use_pearl_bss_indices=0;
    (void)PE_parse_boot_argn("wfbss",&use_pearl_bss_indices,sizeof(use_pearl_bss_indices));
    use_xaga_minimal=0;
    (void)PE_parse_boot_argn("wfxagamini",&use_xaga_minimal,sizeof(use_xaga_minimal));
    if(use_xaga_minimal){
        use_xaga_scan_setup=1;
        use_pearl_bss_indices=0;
    }else if(use_pearl_bss_indices)use_xaga_scan_setup=1;
    scan_mcu_diagnostics=0;
    (void)PE_parse_boot_argn("wfdiag",&scan_mcu_diagnostics,sizeof(scan_mcu_diagnostics));
    scan_passive_channel=0;
    if(PE_parse_boot_argn("wifi-passive",&scan_passive_channel,sizeof(scan_passive_channel))){
        if(!scan_passive_channel||scan_passive_channel>11){
            pearl_wifi_log("YukinoXNU: WiFi invalid passive test channel=%u\n",scan_passive_channel);
            return -1;
        }
        pearl_wifi_log("YukinoXNU: WiFi passive scan test channel=%u dwell_ms=%u\n",
            scan_passive_channel,PASSIVE_SCAN_DWELL_MS);
    }
    /* Mask inherited firmware IRQs before activating this polling owner. */
    if(mask_poll_irqs())return -1;
    owner_probe=s;
    (void)pearl_nv_probe();
    if(nvram_ready(s)){owner_probe=0;return -1;}
    int error=pearl_wifi_power_begin_live();
    if(error){pearl_wifi_log("YukinoXNU: WiFi live power/ROM rc=%d\n",error);owner_probe=0;return error;}
    radio=pearl_wfdma_live_get();
    if(!radio){pearl_wifi_log("YukinoXNU: WiFi live WFDMA owner missing\n");pearl_wifi_power_end_live();owner_probe=0;return -1;}
    error=query_domain_capabilities();
    if(error){
        pearl_wifi_log("YukinoXNU: WiFi capability transport failed rc=%d\n",error);
        (void)yukino_wifi_board_stop();
        return error;
    }
    error=configure_runtime(s);
    if(error){
        pearl_wifi_log("YukinoXNU: WiFi live control sequence failed rc=%d\n",error);
        (void)yukino_wifi_board_stop();
        return error;
    }
    if(use_xaga_scan_setup){
        pearl_wifi_log("YukinoXNU: WiFi xaga scan setup ready, factory NVRAM fragments=%u\n",
            s->nvram_submitted);
    }else{
        /* Runtime polling parses firmware debug events when enabled. */
        unsigned char log_cmd[64U+4U];
        (void)normal_header(log_cmd,sizeof(log_cmd),0xc5,++command_sequence,1);
        log_cmd[64]=1; /* ucFwLog2HostCtrl */
        int log_error=send_packet(log_cmd,sizeof(log_cmd));
        pearl_wifi_log("YukinoXNU: WiFi FW log enable rc=%d\n",log_error);
        probe_idle_capability("configured");
    }
    scan_capability_probed=0;
    scan_capability_pending=-1;
    s->runtime_ready=1;s->device_active=1;s->control_ready=1;s->stage=200;
    pearl_wifi_log("YukinoXNU: WiFi live ready MAC=%02x:%02x:%02x:%02x:%02x:%02x country=%c%c nvram=%u\n",
        s->nvram.mac[0],s->nvram.mac[1],s->nvram.mac[2],s->nvram.mac[3],s->nvram.mac[4],s->nvram.mac[5],
        s->nvram.country[0]?s->nvram.country[0]:'0',s->nvram.country[1]?s->nvram.country[1]:'0',
        s->nvram_submitted);
    return 0;
}
int yukino_wifi_board_stop(void)
{
    if(radio&&pearl_wfdma_live_stop(radio)){
        pearl_wifi_log("YukinoXNU: WiFi DMA cleanup uncertain; WFSYS retained\n");
        return -1;
    }
    radio=0;
    int error=pearl_wifi_power_end_live();
    owner_probe=0;pearl_cdc_guard_stop();return error;
}
int yukino_wifi_runtime_enable(struct lk_wifi_probe *s,unsigned active)
{
    if(!s||!radio||active>1)return -1;
    unsigned char packet[128];
    /* CMD_ID_NIC_POWER_CTRL mode 1 shuts N9 down; it is not an enable bit.
     * Keep the runtime/DMA owner alive and toggle the BSS activation only. */
    build_bss_activate(packet,++command_sequence,s->nvram.mac,active);
    int e=send_packet(packet,64U+12U);
    if(!e){
        if(active&&use_xaga_scan_setup)delay(30000);
        s->device_active=active;
    }
    pearl_wifi_log("YukinoXNU: WiFi radio BSS active=%u rc=%d\n",active,e);
    return e;
}
static void scan_snapshot(const char *phase)
{
    struct pearl_wfdma_live_status st={0};
    int error=pearl_wfdma_live_status(radio,&st);
    pearl_wifi_log("YukinoXNU: WiFi scan %s status=%d own=%08x sync=%08x glo=%08x TX=%u/%u RX0=%u/%u RX1=%u/%u RX2=%u/%u RX3=%u/%u\n",
        phase,error,st.ownership,st.sync,st.global,st.tx_cidx,st.tx_didx,
        st.rx0_cidx,st.rx0_didx,st.rx1_cidx,st.rx1_didx,
        st.rx2_cidx,st.rx2_didx,st.rx3_cidx,st.rx3_didx);
}
static void scan_scheduler_snapshot(unsigned seq,const char *phase)
{
    struct pearl_wfdma_dmashdl_status st;
    pearl_wifi_log("YukinoXNU: WiFi DMASHDL sample seq=%u phase=%s\n",seq,phase);
    int error=pearl_wfdma_live_dmashdl_status(radio,&st);
    if(error){
        pearl_wifi_log("YukinoXNU: WiFi DMASHDL sample unavailable seq=%u rc=%d\n",seq,error);
        return;
    }
    pearl_wifi_log("YukinoXNU: WiFi DMASHDL seq=%u phase=%s free=%u ffa=%u refill=%08x packet_max=%08x g0=%u/%u quota0=%08x g15=%u/%u quota15=%08x\n",
        seq,phase,(st.page_status>>16)&0xfffU,st.page_status&0xfffU,
        st.refill,st.packet_max,st.group0&0xfffU,(st.group0>>16)&0xfffU,st.quota0,
        st.group15&0xfffU,(st.group15>>16)&0xfffU,st.quota15);
}
static void scan_mcu_snapshot(unsigned seq,const char *phase)
{
    if(!scan_mcu_diagnostics&&!use_xaga_scan_setup)return;
    if(use_pearl_bss_indices){
        struct pearl_wifi_fw_dump dump;
        if(!pearl_wifi_fw_dump_read(&dump)){
            pearl_wifi_log("YukinoXNU: WiFi WFSYS dump seq=%u phase=%s state=%u print=%u cause=%s\n",
                seq,phase,dump.state,dump.print_bytes,dump.cause[0]?dump.cause:"none");
            if(dump.print_tail[0]){
                pearl_wifi_log("YukinoXNU: WiFi WFSYS tail seq=%u phase=%s \"%s\"\n",
                    seq,phase,dump.print_tail);
            }
        }else
            pearl_wifi_log("YukinoXNU: WiFi WFSYS dump seq=%u phase=%s unavailable\n",seq,phase);
    }
    struct pearl_wfdma_mcu_status st;
    int error=pearl_wfdma_live_mcu_status(radio,&st);
    if(error){
        pearl_wifi_log("YukinoXNU: WiFi MCU snapshot seq=%u phase=%s unavailable rc=%d\n",
            seq,phase,error);
        return;
    }
    pearl_wifi_log("YukinoXNU: WiFi MCU snapshot seq=%u phase=%s pc=%08x/%08x/%08x gpr=%08x/%08x/%08x\n",
        seq,phase,st.pc[0],st.pc[1],st.pc[2],st.gpr[0],st.gpr[1],st.gpr[2]);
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
    if(scan_sequence==0x6f)scan_scheduler_snapshot(seq,"before-first-scan");
    /* Both initialization and radio enable activate BSS0 before setting
     * device_active. As in the AIS FSM, scan an already-active BSS directly. */
    int first_scan=!scan_capability_probed;
    int probe_scan=first_scan&&!use_xaga_scan_setup;
    scan_capability_probed=1;
    if(probe_scan)probe_idle_capability("before-scan");
    if(first_scan)scan_mcu_snapshot(seq,"before-first-scan");
    build_scan(packet,++command_sequence,seq,s->nvram.country);
    scan_sequence=seq;
    int e=send_packet(packet,sizeof(packet));
    if(!e){
        s->scan_active=1;s->scan_done=0;s->scan_sequence=seq;s->scan_received=0;s->scan_channels=0;
        s->scan_raw=s->scan_rejected=0;s->scan_error=0;
        scan_polls=0;scan_frames=0;
    }
    pearl_wifi_log("YukinoXNU: WiFi scan submit seq=%u mode=%s rc=%d\n",
        seq,scan_uses_active_probe(s->nvram.country)?"active":"passive",e);
    if(e){
        pearl_cdc_guard_stop();
    }else if(probe_scan){
        unsigned capability_seq=++command_sequence;
        int sent=send_nic_capability_query(capability_seq);
        if(!sent)scan_capability_pending=(int)capability_seq;
        pearl_wifi_log("YukinoXNU: WiFi MCU probe phase=scan seq=%u scan=%u tx=%d\n",
            capability_seq,seq,sent);
    }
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
    unsigned sw=(d0>>16)&RX_SW_TYPE_MASK;
    if(total<24||total>bytes)return -1;
    if(pkt!=2&&sw!=RX_SW_FRAME)return -1;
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
    if(scan_capability_pending>=0){
        pearl_wifi_log("YukinoXNU: WiFi MCU probe phase=scan seq=%u scan=%u result=no-reply\n",
            (unsigned)scan_capability_pending,scan_sequence);
        scan_capability_pending=-1;
    }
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
        /* RX2 carries management frames as well as MCU events. The
         * descriptor type must be checked before reading a WIFI_EVENT. */
        if(ring==0||ring==1||(ring==2&&bytes>=4&&(u16(buffer+2)&RX_SW_TYPE_MASK)==RX_SW_FRAME)){
            ++s->scan_raw;
            int frame=parse_frame(buffer,bytes);
            if(frame<0)++s->scan_rejected;
            else if(!frame)++s->scan_received;
        }else if(ring==2){
            if(bytes<24+12)continue;
            const unsigned char *p=buffer+24;
            unsigned len=u16(p),type=u16(p+2),eid=p[4],seq=p[5];
            if(len<12||len>bytes-24)continue;
            if(eid==0xec&&(int)seq==scan_capability_pending){
                unsigned capability_format=0;
                int error=parse_domain_capabilities(p,len,&capability_format);
                pearl_wifi_log("YukinoXNU: WiFi MCU probe phase=scan seq=%u scan=%u result=%s tags=%u\n",
                    seq,scan_sequence,error?"invalid-reply":"reply",error?0:u16(p+12));
                scan_capability_pending=-1;
            }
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
        }
    }
    if(s->scan_active){
        ++scan_polls;
        if(scan_polls==25U&&scan_sequence==0x70U&&!s->scan_done)
            scan_mcu_snapshot(scan_sequence,"first-scan-pending");
        if(s->scan_done||scan_polls>=SCAN_TIMEOUT_POLLS){
            if(!s->scan_done){
                scan_mcu_snapshot(scan_sequence,"before-cancel");
                unsigned char cancel[64U+4U];
                (void)normal_header(cancel,sizeof(cancel),0x1b,++command_sequence,1);
                cancel[64]=(unsigned char)scan_sequence;
                int rc=send_packet(cancel,sizeof(cancel));
                pearl_wifi_log("YukinoXNU: WiFi scan cancel seq=%u rc=%d\n",scan_sequence,rc);
                scan_scheduler_snapshot(scan_sequence,rc?"cancel-stalled":"cancel-consumed");
                if(rc)scan_mcu_snapshot(scan_sequence,"cancel-stalled");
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
