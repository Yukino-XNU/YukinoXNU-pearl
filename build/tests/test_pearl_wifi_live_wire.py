#!/usr/bin/env python3
"""Check the live board packets and scan events against the vendor wire ABI."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from pearl_wifi_test_support import station_test_sources

ROOT=Path(__file__).resolve().parents[2]
HARNESS=r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <lk/wifi_ios.h>
static uint64_t mach_absolute_time(void){return 0;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=t;}
static void read_random(void *p,unsigned n){memset(p,0x5a,n);}
typedef void *DTEntry;
#define kSuccess 0
int SecureDTLookupEntry(DTEntry,const char *,DTEntry *);
int SecureDTGetProperty(DTEntry,const char *,const void **,unsigned *);
int PE_parse_boot_argn(const char *,void *,unsigned);
#define pearl_wifi_log printf
ACTUAL_SOURCE
static unsigned char event_packet[512];
static unsigned char nvram_blob[2048],tx_history[128],tx_sequences[128];
static unsigned nvram_bytes,tx_fail_call;
static unsigned event_bytes,event_pending,completions,channels,bss_count,completed_frames;
static unsigned tx_cid,tx_seq,tx_active,tx_bytes,tx_calls,tx_payload_seq;
static unsigned tx_own_mac_index,tx_bmc_index;
static unsigned guard_stops,scheduler_samples,power_stops,mcu_samples;
static unsigned dump_samples,management_submissions,data_submissions;
static unsigned expected_channel=6;
static int expected_rssi=-110;
static unsigned config_delays[8],config_delay_count;
static int tx_error,poll_error,completion_error,dma_stop_error;
int pearl_cdc_guard_start(unsigned seconds){assert(seconds==20);return 0;}
void pearl_cdc_guard_pet(void){}
void pearl_cdc_guard_stop(void){++guard_stops;}
void pearl_wifi_progress_mark(unsigned operation,unsigned address){(void)operation;(void)address;}
static lk_u32 irq_ids[2]={554,569};
static unsigned irq_bytes=sizeof(irq_ids),irq_missing,mask_calls,mask_fail;
int SecureDTLookupEntry(DTEntry a,const char *b,DTEntry *c){
    (void)a;if(irq_missing||strcmp(b,"/yukino-wifi-memory"))return -1;*c=(void *)1;return 0;
}
int PE_parse_boot_argn(const char *arg,void *value,unsigned size){(void)arg;(void)value;(void)size;return 0;}
int SecureDTGetProperty(DTEntry a,const char *b,const void **c,unsigned *d){
    if(a!=(void *)1||strcmp(b,"poll-gic-intids"))return -1;
    *c=irq_ids;*d=irq_bytes;return 0;
}
int yukino_gic_mask_spi(unsigned irq){
    assert(irq==irq_ids[mask_calls]);++mask_calls;return mask_calls==mask_fail?-1:0;
}
int pearl_nv_probe(void){return -1;}
const struct pearl_nv_identity *pearl_nv_identity(void){return NULL;}
const void *pearl_nv_wifi_blob(unsigned *bytes){*bytes=nvram_bytes;return nvram_blob;}
void yukino_wifi_publish_mac(const unsigned char *mac){(void)mac;}
int pearl_wifi_power_begin_live(void){return -1;}
int pearl_wifi_power_end_live(void){++power_stops;return 0;}
void delay(int us){
    if(us==20000||us==30000){
        assert(config_delay_count<sizeof(config_delays)/sizeof(config_delays[0]));
        config_delays[config_delay_count++]=(unsigned)us;
    }
}
struct pearl_wfdma_live *pearl_wfdma_live_get(void){return NULL;}
int pearl_wfdma_live_send(struct pearl_wfdma_live *r,const void *p,unsigned n,unsigned *slot){
    (void)r;(void)slot;const unsigned char *q=p;
    assert(n>=40);
    if(q[37]!=0xa0){assert((u32(q)>>25)==0);++management_submissions;return 0;}
    assert(tx_calls<sizeof(tx_history));
    tx_history[tx_calls]=q[36];tx_sequences[tx_calls]=q[39];
    ++tx_calls;tx_cid=q[36];tx_seq=q[39];tx_bytes=n;tx_active=n>=66?q[65]:0;
    tx_payload_seq=n>64?q[64]:0;
    if(tx_cid==0x11){
        assert(n==76);
        tx_own_mac_index=q[64+3];tx_bmc_index=q[64+10];
    }
    if(tx_cid==0x48){
        assert(n==1564);
        unsigned offset=q[64]==7 ? 262:0,used=offset ? 4:262;
        assert(!memcmp(q+64,nvram_blob+offset,used));
        for(unsigned i=used;i<1500;++i)assert(!q[64+i]);
    }
    /* CMD_ID_NIC_POWER_CTRL mode 1 shuts N9 down; mode 0 is the power-on
     * command used during runtime configuration. */
    assert(tx_cid!=4 || q[64]==0);
    return tx_calls==tx_fail_call?-1:tx_error;
}
int pearl_wfdma_live_poll(struct pearl_wfdma_live *r,void *p,unsigned n,unsigned *bytes,unsigned *ring){
    (void)r;assert(n>=event_bytes);
    if(poll_error)return poll_error;
    if(!event_pending)return 0;
    event_pending=0;memcpy(p,event_packet,event_bytes);*bytes=event_bytes;*ring=2;return 1;
}
int pearl_wfdma_live_status(struct pearl_wfdma_live *r,struct pearl_wfdma_live_status *s){(void)r;memset(s,0,sizeof(*s));return 0;}
int pearl_wfdma_live_dmashdl_status(struct pearl_wfdma_live *r,struct pearl_wfdma_dmashdl_status *s){
    assert(r==radio);memset(s,0,sizeof(*s));++scheduler_samples;return -1;
}
int pearl_wfdma_live_mcu_status(struct pearl_wfdma_live *r,struct pearl_wfdma_mcu_status *s){
    assert(r==radio);memset(s,0,sizeof(*s));++mcu_samples;return 0;
}
int pearl_wifi_fw_dump_read(struct pearl_wifi_fw_dump *d){
    memset(d,0,sizeof(*d));++dump_samples;return 0;
}
int pearl_wfdma_live_stop(struct pearl_wfdma_live *r){assert(r==radio);return dma_stop_error;}
int pearl_wfdma_live_data(struct pearl_wfdma_live *r,const void *p,unsigned n,int protect)
{(void)r;(void)p;assert(n>=14);assert(!protect);++data_submissions;return 0;}
int pearl_wfdma_live_tx_complete(struct pearl_wfdma_live *r,const void *p,unsigned n)
{(void)r;(void)p;(void)n;return -1;}
void yukino_wifi_network_station(const struct lk_wifi_station_status *s){(void)s;}
void yukino_wifi_network_input(const void *p,unsigned n){(void)p;(void)n;}
void pearl_wfdma_live_trace_begin(struct pearl_wfdma_live *r){(void)r;}
void yukino_wifi_network_scan_bss(const struct lk_wifi_bss *b){
    assert(b->channel==expected_channel&&b->ssid_bytes==4&&!memcmp(b->ssid,"test",4));
    assert(b->rssi==expected_rssi);
    /* Production serializer and GET27 must agree with the live RX channel. */
    unsigned char encoded[LK_WIFI_SCAN_IOS_BYTES+1],profile[273];
    memset(encoded,0xa5,sizeof(encoded));memset(profile,0xa5,sizeof(profile));
    unsigned used=99;
    assert(!lk_wifi_scan_ios(b,encoded,LK_WIFI_SCAN_IOS_BYTES,&used));
    assert(used==LK_WIFI_SCAN_IOS_BYTES&&encoded[used]==0xa5);
    assert(u32(encoded+8)==expected_channel&&u32(encoded+12)==(expected_channel>14?16U:8U));
    assert((short)u16(encoded+22)==expected_rssi);
    assert(encoded[96]==4&&!memcmp(encoded+97,"test",4));
    const unsigned char rates[]={1,2,5,11,6,9,12,18,24,36,48,54};
    assert(b->rate_count==sizeof(rates)&&encoded[34]==sizeof(rates));
    for(unsigned i=0;i<sizeof(rates);++i)assert(u32(encoded+36+4*i)==rates[i]);
    struct lk_wifi_ios_state state={.country={'C','N'},.scan_dualband=1};
    unsigned char country[4]={0xa5,0xa5,0xa5,0xa5};
    assert(!lk_wifi_ios_get(&state,51,country,3,&used)&&used==3&&!memcmp(country,"CN\0",3)&&country[3]==0xa5);
    assert(!lk_wifi_ios_get(&state,27,profile,272,&used)&&used==272&&profile[272]==0xa5);
    unsigned found=0;
    for(unsigned i=0;i<u32(profile+4);++i){
        if(u32(profile+12+12*i)==expected_channel){
            assert(u32(profile+16+12*i)==(2U|u32(encoded+12)));++found;
        }
    }
    assert(found==1);
    ++bss_count;
}
void yukino_wifi_network_scan_complete(int error,unsigned count,unsigned frames){
    ++completions;channels=count;completion_error=error;completed_frames=frames;
}

static void rx2_management(unsigned groups,unsigned padding,unsigned status,unsigned subtype){
    const unsigned char ssid_ie[]={0,4,'t','e','s','t'};
    const unsigned char channel_ie[]={3,1,6};
    const unsigned char rates_ie[]={1,12,0x82,0x84,0x8b,0x96,12,18,24,36,48,72,96,108};
    /* Vendor nic_rxd_v2_fill_rfb: RXD=24, groups4/1/2/3/5=16/16/8/8/72.
     * Header offset is a count of two-byte units after the valid groups. */
    unsigned offset=24+((groups&8)?16:0)+((groups&1)?16:0)+
        ((groups&2)?8:0)+((groups&4)?8:0)+((groups&16)?72:0)+2*padding;
    memset(event_packet,0xa5,sizeof(event_packet));
    expected_rssi=(groups&4)?-28:-110; /* synthetic group3 RCPI bytes are 0xa5 */
    memset(event_packet,0,24);
    unsigned char *frame=event_packet+offset;
    memset(frame,0,36);
    event_bytes=offset+36+sizeof(ssid_ie)+sizeof(rates_ie)+sizeof(channel_ie);
    p32(event_packet,(0x3801U<<16)|event_bytes);
    p32(event_packet+4,(groups<<11)|status);
    p32(event_packet+8,(padding<<14)|(12U<<8));
    frame[0]=(unsigned char)subtype;
    frame[16]=0x02;frame[21]=0x01;
    memcpy(frame+36,ssid_ie,sizeof(ssid_ie));
    memcpy(frame+36+sizeof(ssid_ie),rates_ie,sizeof(rates_ie));
    memcpy(frame+36+sizeof(ssid_ie)+sizeof(rates_ie),channel_ie,sizeof(channel_ie));
    event_pending=1;
}
static void rx2_beacon(void){rx2_management(0,0,0,0x80);}
static void rx2_channel(unsigned groups,unsigned padding,unsigned subtype,unsigned channel){
    rx2_management(groups,padding,1U<<23,subtype);
    /* Real 5GHz Beacon/Probe Response: SSID, no DS Parameter Set, channel
     * supplied by RXD DW3[15:8], as in 02019501/0201a101 from the device. */
    event_bytes-=3;p16(event_packet,event_bytes);p32(event_packet+12,0x02010001U|(channel<<8));
}
static void test_scan_rx_5g(void){
    const unsigned char five[]={36,40,44,48,149,153,157,161,165};
    for(unsigned i=0;i<sizeof(five);++i){
        expected_channel=five[i];
        for(unsigned groups=0;groups<32;++groups)for(unsigned padding=0;padding<4;++padding){
            for(unsigned response=0;response<2;++response){
                rx2_channel(groups,padding,response?0x50:0x80,expected_channel);
                unsigned before=bss_count;
                assert(parse_frame(event_packet,event_bytes)==0&&bss_count==before+1);
            }
        }
    }
    unsigned before=bss_count;
    const unsigned char invalid[]={0,15,35,37,50,52,64,100,144,148,150,166,177,233,255};
    for(unsigned i=0;i<sizeof(invalid);++i){
        rx2_channel(0,0,0x80,invalid[i]);
        assert(parse_frame(event_packet,event_bytes)<0&&bss_count==before);
    }
    scan_2g_only=1;rx2_channel(0,0,0x80,149);
    assert(parse_frame(event_packet,event_bytes)<0&&bss_count==before);scan_2g_only=0;
    /* A valid 5GHz channel must not bypass integrity or frame checks. */
    rx2_channel(0,0,0x80,149);p32(event_packet+4,1U<<27);
    assert(parse_frame(event_packet,event_bytes)<0&&bss_count==before);
    rx2_channel(0,0,0x80,149);event_packet[25]|=0x40;
    assert(parse_frame(event_packet,event_bytes)<0&&bss_count==before);
    expected_channel=6;
    bss_count=scan_frames=logged_frames=logged_rx_rejects=event_pending=0;
    memset(event_packet,0,sizeof(event_packet));event_bytes=0;
}
static void test_scan_rcpi(void){
    const unsigned pairs[][2]={{150,132},{100,180},{101,0},{0,0},{220,130},
                               {255,144},{140,255},{255,255},{221,254}};
    for(unsigned groups=0;groups<32;++groups)for(unsigned padding=0;padding<4;++padding){
        for(unsigned i=0;i<sizeof(pairs)/sizeof(pairs[0]);++i){
            rx2_channel(groups,padding,0x80,149);expected_channel=149;
            unsigned best=0;expected_rssi=-110;
            if(groups&4){
                unsigned at=24+((groups&8)?16:0)+((groups&1)?16:0)+((groups&2)?8:0);
                event_packet[at+4]=(unsigned char)pairs[i][0];event_packet[at+5]=(unsigned char)pairs[i][1];
                for(unsigned j=0;j<2;++j)if(pairs[i][j]<=220&&pairs[i][j]>best)best=pairs[i][j];
                expected_rssi=(int)(best>>1)-110;
            }
            unsigned before=bss_count;
            assert(parse_frame(event_packet,event_bytes)==0&&bss_count==before+1);
        }
    }
    expected_channel=6;expected_rssi=-110;
    bss_count=scan_frames=logged_frames=logged_rx_rejects=event_pending=0;
    memset(event_packet,0,sizeof(event_packet));event_bytes=0;
}

static void test_scan_rx_layout(void){
    for(unsigned groups=0;groups<32;++groups){
        for(unsigned padding=0;padding<4;++padding){
            for(unsigned response=0;response<2;++response){
                rx2_management(groups,padding,0,response?0x50:0x80);
                unsigned before=bss_count;
                assert(parse_frame(event_packet,event_bytes)==0&&bss_count==before+1);
            }
        }
    }
    /* Plain scan management may carry CIPHER_MISMATCH without an RX error. */
    rx2_management(0,0,1U<<23,0x80);
    unsigned before=bss_count;
    assert(parse_frame(event_packet,event_bytes)==0&&bss_count==before+1);
    rx2_management(0,0,(1U<<24)|(1U<<23),0x80);before=bss_count;
    assert(parse_frame(event_packet,event_bytes)==0&&bss_count==before+1);
    static const unsigned errors[]={1U<<25,1U<<26,1U<<27};
    for(unsigned i=0;i<sizeof(errors)/sizeof(errors[0]);++i){
        rx2_management(0,0,errors[i],0x80);before=bss_count;
        assert(parse_frame(event_packet,event_bytes)<0&&bss_count==before);
    }
    rx2_management(31,3,0,0x80);before=bss_count;
    unsigned valid_bytes=event_bytes;
    for(unsigned bytes=0;bytes<valid_bytes;++bytes)
        assert(parse_frame(event_packet,bytes)<0&&bss_count==before);
    /* Cipher mismatch does not admit protected or fragmented management. */
    rx2_management(0,0,1U<<23,0x80);event_packet[25]=0x40;
    assert(parse_frame(event_packet,event_bytes)<0);
    rx2_management(0,0,1U<<23,0x80);event_packet[25]=0x04;
    assert(parse_frame(event_packet,event_bytes)<0);
    rx2_management(0,0,0,0x80);event_packet[24+22]=1;
    assert(parse_frame(event_packet,event_bytes)<0);
    rx2_management(0,0,0,0x80);event_packet[24+36+1]=255;
    assert(parse_frame(event_packet,event_bytes)<0);
    rx2_management(0,0,(1U<<24)|(4U<<16),0x80);
    assert(parse_frame(event_packet,event_bytes)<0);
    rx2_management(0,0,1U<<24,0x80);p32(event_packet+8,1U<<13);
    assert(parse_frame(event_packet,event_bytes)<0);
    assert(bss_count==before);
    bss_count=scan_frames=logged_frames=logged_rx_rejects=event_pending=0;
    memset(event_packet,0,sizeof(event_packet));event_bytes=0;
}

static void scan_event(unsigned payload_sequence,unsigned length){
    memset(event_packet,0,sizeof(event_packet));
    event_packet[24]=(unsigned char)length;
    event_packet[26]=0x00;event_packet[27]=0x38;
    event_packet[28]=0x0d;event_packet[29]=0x37;
    event_packet[36]=(unsigned char)payload_sequence;
    event_packet[37]=1; /* ucSparseChannelValid is not the completed count. */
    event_packet[38]=1;event_packet[39]=6; /* CHANNEL_INFO */
    event_packet[40]=11;event_packet[41]=3;event_packet[42]=1;
    event_bytes=24+length;event_pending=1;
}
static void test_country_power(void)
{
    static const unsigned char channels[]={
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,
        36,38,40,42,44,46,48,50,52,54,56,58,60,62,64,
        100,102,104,106,108,110,112,114,116,118,120,122,124,
        126,128,130,132,134,136,138,140,142,144,149,151,153,
        155,157,159,161,163,165,
    };
    unsigned char packet[1564];
    const enum country_power_format formats[]={
        POWER_LIMIT_11AC_V2, POWER_LIMIT_HE_160, POWER_LIMIT_ANT_V2,
    };
    const unsigned wire_types[]={1,8,7};
    for(unsigned n=0;n<3;++n){
        memset(packet,0xa5,sizeof(packet));
        build_cn_power_limit(packet,0x20+n,formats[n]);
        assert(u16(packet)==1536&&u16(packet+32)==1504);
        assert(packet[36]==0x49&&packet[37]==0xa0&&packet[38]==1&&packet[39]==0x20+n);
        const unsigned char *q=packet+64;
        assert(!q[2]&&q[4]==(n!=0)&&!q[5]&&q[6]==wire_types[n]&&q[7]==1);
        unsigned used=8;
        if(n<2){
            assert(q[0]=='N'&&q[1]=='C'&&q[3]==sizeof(channels));
            unsigned stride=n==0?15:24,rates=n==0?12:21;
            for(unsigned i=0;i<sizeof(channels);++i){
                const unsigned char *entry=q+used;
                assert(entry[0]==channels[i]);
                unsigned limit=channels[i]<=14?40:channels[i]<=64?46:63;
                for(unsigned j=1;j<=rates;++j)assert(entry[j]==limit);
                for(unsigned j=rates+1;j<stride;++j)assert(!entry[j]);
                used+=stride;
            }
        }else{
            assert(!q[0]&&!q[1]&&!q[3]);
        }
        for(unsigned i=used;i<1472;++i)assert(!q[i]);
        assert(packet[1536]==0xa5);
    }

    nvram_blob[4]=2;nvram_blob[9]=1;
    nvram_blob[10]='C';nvram_blob[11]='N';
    nvram_blob[257]=3;nvram_blob[259]=1;nvram_blob[260]=10;
    nvram_blob[262]=7;nvram_blob[263]=1;nvram_blob[265]=0x5a;
    nvram_bytes=sizeof(nvram_blob);
    struct lk_wifi_probe s={0};
    assert(lk_wifi_nvram_open(nvram_blob,nvram_bytes,&s.nvram)==0);
    domain_v2=0;
    unsigned before=tx_calls;
    const unsigned char sequence[]={0x04,0x02,0x0f,0x49,0x49,0x49,0x48,0x48,0x0a,0x12,0x11,0x05};
    assert(configure_runtime(&s)==0&&s.nvram_submitted==2);
    assert(tx_calls==before+sizeof(sequence));
    assert(memcmp(tx_history+before,sequence,sizeof(sequence))==0);
    for(unsigned i=0;i<sizeof(sequence);++i)assert(tx_sequences[before+i]==0x19+i);
    assert(command_sequence==0x24);
    before=tx_calls;tx_fail_call=before+4;
    assert(configure_runtime(&s)==-1&&tx_calls==before+4&&!s.nvram_submitted);
    tx_fail_call=0;
    use_xaga_scan_setup=1;
    use_pearl_bss_indices=1;
    before=tx_calls;
    const unsigned char scan_setup[]={0x02,0x0f,0x49,0x49,0x49,0x48,0x48,
                                      0x12,0x11,0x05};
    assert(configure_runtime(&s)==0&&s.nvram_submitted==2);
    assert(tx_calls==before+sizeof(scan_setup));
    assert(!memcmp(tx_history+before,scan_setup,sizeof(scan_setup)));
    assert(command_sequence==0x22&&config_delay_count==3);
    assert(config_delays[0]==20000&&config_delays[1]==20000&&config_delays[2]==30000);
    assert(tx_cid==0x05&&tx_own_mac_index==1&&tx_bmc_index==5);
    use_xaga_minimal=1;
    use_xaga_scan_setup=1;
    use_pearl_bss_indices=0;
    unsigned saved_sequence=command_sequence;
    before=tx_calls;
    const unsigned char minimal_setup[]={0x02,0x0f,0x11};
    assert(configure_runtime(&s)==0&&s.nvram_submitted==0);
    assert(tx_calls==before+sizeof(minimal_setup));
    assert(!memcmp(tx_history+before,minimal_setup,sizeof(minimal_setup)));
    assert(tx_own_mac_index==0&&tx_bmc_index==4);
    assert(config_delay_count==6&&config_delays[3]==20000&&
           config_delays[4]==20000&&config_delays[5]==30000);
    use_runtime_nvram=1;config_delay_count=0;
    before=tx_calls;
    unsigned char original_nvram[sizeof(nvram_blob)];memcpy(original_nvram,nvram_blob,sizeof(nvram_blob));
    const unsigned char factory_setup[]={0x02,0x0f,0x48,0x48,0x11};
    assert(!configure_runtime(&s) && s.nvram_submitted==2);
    assert(tx_calls==before+sizeof(factory_setup) && !memcmp(tx_history+before,factory_setup,sizeof(factory_setup)));
    assert(!memcmp(nvram_blob,original_nvram,sizeof(nvram_blob)));
    for(unsigned fail=3;fail<=4;++fail){
        config_delay_count=0;before=tx_calls;tx_fail_call=before+fail;
        assert(configure_runtime(&s)==-1 && tx_calls==before+fail && s.nvram_submitted==fail-3);
        assert(tx_cid==0x48 && !memcmp(nvram_blob,original_nvram,sizeof(nvram_blob)));
    }
    tx_fail_call=0;config_delay_count=0;before=tx_calls;nvram_blob[259]=0;
    assert(configure_runtime(&s)==-4 && tx_calls==before+2 && !s.nvram_submitted);
    nvram_blob[259]=1;use_runtime_nvram=0;
    use_xaga_minimal=0;
    use_pearl_bss_indices=0;
    use_xaga_scan_setup=0;
    command_sequence=saved_sequence;
    config_delay_count=3;
    const unsigned char other_country[]={'U','S'};
    unsigned char seq=0x19;
    before=tx_calls;
    assert(send_country_power_limits(packet,&seq,other_country)==0&&tx_calls==before);
    domain_v2=1;
    assert(send_country_power_limits(packet,&seq,s.nvram.country)==0&&tx_calls==before);
    assert(seq==0x19);
}


static void runtime_reply(unsigned fc,const struct lk_wifi_probe *probe,const struct lk_wifi_bss *ap){
    memset(event_packet,0,sizeof(event_packet));event_bytes=54;
    p32(event_packet,(0x3801U<<16)|event_bytes);
    unsigned char *f=event_packet+24;f[0]=(unsigned char)fc;
    memcpy(f+4,probe->nvram.mac,6);memcpy(f+10,ap->bssid,6);memcpy(f+16,ap->bssid,6);
    if(fc==0xb0)p16(f+26,2);else p16(f+28,0xc001);
    event_pending=1;
}


static void test_scan_firmware_statistics(void){
    unsigned char p[488]={0};p[18]=4;p[28]=3;
    p[32]=6;p[33]=36;p[34]=149;
    p[224]=9;p[225]=7;p[226]=3;
    p[288]=44;p[289]=33;p[290]=11;
    p16(p+360,550);p16(p+362,123);p16(p+364,321);
    p32(p+352,15);p32(p+356,25);
    memset(&scan_firmware,0,sizeof(scan_firmware));
    scan_firmware_statistics(p,sizeof(p),0x70);
    assert(scan_firmware.valid && scan_firmware.channels[1]==1 && scan_firmware.channels[2]==2);
    assert(scan_firmware.beacons[1]==9 && scan_firmware.beacons[2]==10);
    assert(scan_firmware.mdrdy[1]==44 && scan_firmware.mdrdy[2]==44);
    assert(scan_firmware.time_raw[1]==550 && scan_firmware.time_raw[2]==444);
    assert(scan_firmware.reported_beacons[1]==15 && scan_firmware.reported_beacons[2]==25);
    memset(&scan_firmware,0,sizeof(scan_firmware));
    for(unsigned n=0;n<sizeof(p);++n){scan_firmware_statistics(p,n,0x70);assert(!scan_firmware.valid);}
    p[18]=3;scan_firmware_statistics(p,sizeof(p),0x70);assert(!scan_firmware.valid);
    p[18]=4;p[28]=65;scan_firmware_statistics(p,sizeof(p),0x70);assert(!scan_firmware.valid);
}

static void test_runtime_rx2_data(void){
    struct lk_wifi_probe probe={.runtime_ready=1,.scan_active=1};
    expected_channel=6;expected_rssi=-110;
    rx2_beacon();p32(event_packet,(2U<<27)|event_bytes);
    unsigned before=bss_count,normal=scan_rx2_data,soft=scan_rx2_software;
    assert(!yukino_wifi_runtime_poll(&probe));
    assert(bss_count==before+1 && probe.scan_raw==1 && probe.scan_received==1 && !probe.scan_rejected);
    assert(scan_rx2_data==normal+1 && scan_rx2_software==soft);
    rx2_beacon();assert(!yukino_wifi_runtime_poll(&probe));
    assert(bss_count==before+2 && probe.scan_received==2 && scan_rx2_software==soft+1);
}

static void test_native_join(void){
    tx_calls=tx_fail_call=0;tx_error=poll_error=0;use_pearl_bss_indices=0;
    for(unsigned i=0;i<2;++i){
        struct lk_wifi_probe probe={.control_ready=1,.device_active=1,.runtime_ready=1,.scan_dualband=1};
        struct lk_wifi_join j={.ssid_bytes=4};struct lk_wifi_bss ap={.channel=i ? 149:6,.ssid_bytes=4,.interval=100,.capability=1};
        memcpy(j.ssid,"test",4);memcpy(ap.ssid,"test",4);ap.bssid[0]=2;ap.bssid[5]=1;
        probe.nvram.mac[0]=2;probe.nvram.mac[5]=2;
        owner_probe=&probe;
        assert(!yukino_wifi_runtime_join(&probe,&j,&ap));
        assert(!yukino_wifi_runtime_poll(&probe));assert(!yukino_wifi_runtime_poll(&probe));
        assert(station.status.phase==LK_WIFI_STA_CHANNEL);
        memset(event_packet,0,sizeof(event_packet));event_bytes=60;
        unsigned char *grant=event_packet+24;p16(grant,36);p16(grant+2,0x3800);grant[4]=0x10;
        grant[13]=(unsigned char)station.token;grant[15]=(unsigned char)ap.channel;grant[17]=(unsigned char)(i ? 2:1);event_pending=1;
        assert(!yukino_wifi_runtime_poll(&probe));assert(station.status.phase==LK_WIFI_STA_AUTH);
        runtime_reply(0xb0,&probe,&ap);assert(!yukino_wifi_runtime_poll(&probe));
        assert(!yukino_wifi_runtime_poll(&probe));assert(station.status.phase==LK_WIFI_STA_ASSOC);
        runtime_reply(0x10,&probe,&ap);assert(!yukino_wifi_runtime_poll(&probe));
        for(unsigned n=0;n<3;++n)assert(!yukino_wifi_runtime_poll(&probe));
        assert(station.status.phase==LK_WIFI_STA_RUN);
        unsigned char frame[60]={0};memcpy(frame,ap.bssid,6);memcpy(frame+6,probe.nvram.mac,6);frame[12]=8;
        assert(!yukino_wifi_runtime_output(frame,sizeof(frame)));unsigned tx,rx;yukino_wifi_runtime_data_counts(&tx,&rx);assert(tx==1&&!rx);
        yukino_wifi_runtime_disconnect();assert(station.status.phase==LK_WIFI_STA_DOWN);
    }
    assert(management_submissions==6 && data_submissions==2);
}

int main(void){
    test_scan_rx_layout();
    test_scan_rx_5g();
    test_scan_rcpi();
    assert(mask_poll_irqs()==0&&mask_calls==2);mask_calls=0;
    irq_missing=1;assert(mask_poll_irqs()<0&&!mask_calls);irq_missing=0;
    irq_bytes=4;assert(mask_poll_irqs()<0&&!mask_calls);irq_bytes=8;
    lk_u32 invalid[]={1,27,31,1020,~(lk_u32)0,569};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i){
        irq_ids[0]=invalid[i];assert(mask_poll_irqs()<0&&!mask_calls);
    }
    irq_ids[0]=554;
    mask_fail=1;assert(mask_poll_irqs()<0&&mask_calls==1);mask_calls=0;
    mask_fail=2;assert(mask_poll_irqs()<0&&mask_calls==2);mask_calls=mask_fail=0;
    unsigned char packet[1252];const unsigned char country[2]={'C','N'};
    memset(packet,0xa5,sizeof(packet));
    assert(build_domain(packet,9,country)==120);
    assert(packet[36]==0x0f&&packet[37]==0xa0&&packet[39]==9);
    assert(u16(packet+32)==88);
    assert(packet[64]=='N'&&packet[65]=='C');
    assert(packet[70]==1&&packet[71]==1&&packet[72]==13); /* 5MHz is enum step 1. */
    assert(packet[64+12]==115&&packet[64+13]==2&&packet[64+14]==4&&
           packet[64+15]==36&&packet[64+16]==4);
    assert(packet[64+20]==118&&packet[64+21]==2&&packet[64+22]==4&&
           packet[64+23]==52&&packet[64+24]==4);
    assert(packet[64+28]==125&&packet[64+29]==2&&packet[64+30]==4&&
           packet[64+31]==149&&packet[64+32]==5);
    assert(packet[64+36]==0&&packet[64+37]==0&&packet[64+40]==0);
    assert(packet[116]==1&&packet[117]==1&&packet[120]==0xa5);
    unsigned char capability[56]={0};unsigned variant=99;
    capability[0]=36;capability[4]=0xec;capability[5]=0x18;capability[12]=1;
    capability[16]=3;capability[20]=12;
    assert(parse_domain_capabilities(capability,36,&variant)==0&&variant==1);
    variant=99;capability[20]=255;
    assert(parse_domain_capabilities(capability,36,&variant)==-1&&variant==99);capability[20]=12;
    assert(parse_domain_capabilities(capability,35,&variant)==-1&&variant==99);
    capability[0]=56;capability[12]=2;capability[36]=3;capability[40]=12;
    assert(parse_domain_capabilities(capability,56,&variant)==-1&&variant==99); /* duplicate SKU */
    capability[0]=36;capability[12]=1;capability[16]=8;
    assert(parse_domain_capabilities(capability,36,&variant)==0&&variant==0);
    capability[16]=3;radio=(struct pearl_wfdma_live *)(uintptr_t)1;
    memcpy(event_packet+24,capability,36);event_bytes=60;event_pending=1;
    assert(query_domain_capabilities()==0&&domain_v2==1&&tx_cid==0x8a&&tx_seq==0x18&&tx_bytes==64);
    tx_error=-1;assert(query_domain_capabilities()==-1&&domain_v2==0);tx_error=0;
    domain_v2=1;
    memset(packet,0xa5,sizeof(packet));assert(build_domain(packet,10,country)==164);
    assert(packet[64]=='C'&&packet[65]=='N'&&packet[66]==0&&packet[67]==0);
    assert(packet[68]==1&&packet[69]==1&&packet[70]==1&&packet[72]==11&&packet[73]==0&&packet[74]==0);
    for(unsigned i=0;i<11;++i){
        const unsigned char *entry=packet+76+8*i;
        assert(entry[0]==i+1&&entry[1]==0);
        for(unsigned j=2;j<8;++j)assert(entry[j]==0);
    }
    assert(packet[164]==0xa5);
    build_bss_info(packet,0x50);
    assert(packet[36]==0x12&&packet[64+58]==4&&packet[64+88]==1&&packet[64+93]==1);
    assert(packet[64+44]==0xf0&&packet[64+45]==0x0f&&packet[64+46]==0x50&&packet[64+47]==0x01);
    assert(packet[64+52]==3&&packet[64+55]==0x18&&packet[64+81]==1&&packet[64+90]==0xff);
    const unsigned char mac[]={2,1,2,3,4,5};
    build_bss_activate(packet,0x51,mac,1);
    assert(packet[36]==0x11&&packet[64+3]==0&&packet[64+10]==4&&!memcmp(packet+64+4,mac,6));
    build_scan(packet,0x53,0x70,country);const unsigned char *q=packet+64;
    assert(packet[34]==0&&packet[35]==0x80); /* CONNAC2X PQ_ID */
    assert(packet[36]==3&&packet[37]==0xa0&&packet[39]==0x53);
    assert(packet[32]==0xc4&&packet[33]==4); /* command byte count 1220 */
    assert(q[0]==0x70&&q[2]==1&&q[3]==1&&q[5]==2&&q[6]==0&&q[7]==1&&q[158]==4&&q[159]==22);
    assert(u16(q+154)==50&&u16(q+156)==5000&&u16(q+828)==20);
    for(unsigned i=0;i<6;++i)assert(q[1112+i]==0);
    for(unsigned i=0;i<13;++i)assert(q[160+2*i]==1&&q[161+2*i]==i+1);
    static const unsigned char channels5g[9]={
        36,40,44,48,149,153,157,161,165
    };
    for(unsigned i=0;i<9;++i){
        assert(q[160+2*(13+i)]==2);
        assert(q[161+2*(13+i)]==channels5g[i]);
    }
    assert(q[160+2*22]==0&&q[161+2*22]==0);
    for(unsigned i=1118;i<1124;++i)assert(q[i]==0);
    /* The 2.4GHz-only boot arg must drop the 5GHz domain and channels.
     * The live firmware reports domain=legacy; exercise that path. */
    domain_v2=0;
    scan_2g_only=1;
    build_domain(packet,9,country);
    assert(packet[64+12]==0&&packet[64+28]==0&&packet[64+52]==1);
    build_scan(packet,0x53,0x70,country);
    assert(q[159]==13&&q[160+2*12]==1&&q[161+2*12]==13);
    assert(q[160+2*13]==0&&q[161+2*13]==0);
    scan_2g_only=0;
    const unsigned char unknown[2]={0};
    build_scan(packet,0x53,0x70,unknown);
    assert(q[2]==0&&q[3]==1&&q[5]==0&&q[6]==0&&u16(q+154)==50&&q[159]==22&&q[1118]==0);
    scan_passive_channel=6;
    memset(packet,0xa5,sizeof(packet));
    build_scan(packet,0x53,0x70,country);
    assert(!scan_uses_active_probe(country)&&q[2]==0&&q[3]==1&&q[4]==0&&q[5]==0&&q[6]==0);
    assert(u16(q+154)==120&&u16(q+828)==120&&u16(q+156)==5000);
    assert(q[158]==4&&q[159]==1&&q[160]==1&&q[161]==6);
    for(unsigned i=162;i<224;++i)assert(q[i]==0);
    for(unsigned i=1112;i<1124;++i)assert(q[i]==0);
    scan_passive_channel=0;
    struct lk_wifi_probe probe={0};probe.runtime_ready=1;probe.control_ready=1;probe.device_active=1;
    radio=(struct pearl_wfdma_live *)(uintptr_t)1;
    for(unsigned i=0;i<10;++i){
        assert(yukino_wifi_runtime_enable(&probe,0)==0&&probe.device_active==0);
        assert(tx_cid==0x11&&tx_active==0&&probe.runtime_ready==1);
        assert(yukino_wifi_runtime_enable(&probe,1)==0&&probe.device_active==1);
        assert(tx_cid==0x11&&tx_active==1&&probe.runtime_ready==1);
    }
    tx_error=-1;assert(yukino_wifi_runtime_enable(&probe,0)==-1&&probe.device_active==1);tx_error=0;
    unsigned first_scan=tx_calls;
    scan_mcu_diagnostics=1;
    unsigned before_seq=(command_sequence+1U)&255U;
    capability[5]=(unsigned char)before_seq;
    memcpy(event_packet+24,capability,36);event_bytes=60;event_pending=1;
    assert(yukino_wifi_runtime_scan(&probe)==0);
    assert(scheduler_samples==1); /* Optional sample failure still submits the scan. */
    assert(mcu_samples==1);
    assert(tx_calls==first_scan+3&&!event_pending);
    assert(tx_history[first_scan]==0x8a&&tx_sequences[first_scan]==before_seq);
    assert(tx_cid==0x8a&&tx_bytes==64&&scan_capability_pending==(int)tx_seq);
    assert(tx_history[tx_calls-2]==0x03&&((tx_sequences[tx_calls-2]+1U)&255U)==tx_seq);
    capability[5]=(unsigned char)(tx_seq^1U);
    memcpy(event_packet+24,capability,36);event_bytes=60;event_pending=1;
    assert(yukino_wifi_runtime_poll(&probe)==0&&scan_capability_pending==(int)tx_seq);
    capability[5]=(unsigned char)tx_seq;
    memcpy(event_packet+24,capability,36);event_bytes=60;event_pending=1;
    assert(yukino_wifi_runtime_poll(&probe)==0&&scan_capability_pending==-1);
    assert(probe.scan_active&&!completions);
    scan_polls=24;
    assert(yukino_wifi_runtime_poll(&probe)==0&&mcu_samples==2&&!completions);
    /* Header sequence is independent; correlate the scan payload sequence. */
    scan_event(0x71,20);assert(yukino_wifi_runtime_poll(&probe)==0&&completions==0);
    scan_event(0x70,13);assert(yukino_wifi_runtime_poll(&probe)==0&&completions==0);
    scan_event(0x70,20);event_bytes=37;
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==0);
    rx2_beacon();
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==0&&bss_count==1);
    assert(probe.scan_received==1&&probe.scan_raw==1&&!probe.scan_rejected);
    scan_event(0x70,20);assert(yukino_wifi_runtime_poll(&probe)==0);
    assert(completions==1&&channels==11&&completed_frames==1&&!completion_error&&!probe.scan_active);
    unsigned second_scan=tx_calls;
    assert(yukino_wifi_runtime_scan(&probe)==0&&tx_payload_seq==0x71&&probe.scan_channels==0);
    assert(tx_calls==second_scan+1&&tx_cid==0x03);
    scan_event(0x70,20);
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==1&&probe.scan_active);
    scan_event(0x71,20);event_packet[40]=0;
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==2&&!completed_frames&&completion_error==-3&&!probe.scan_active);
    assert(yukino_wifi_runtime_scan(&probe)==0&&tx_payload_seq==0x72);
    unsigned stops=guard_stops;
    poll_error=-1;
    assert(yukino_wifi_runtime_poll(&probe)==-1&&completions==3&&completion_error==-1);
    assert(!probe.scan_active&&guard_stops==stops+1);
    poll_error=0;
    command_sequence=0xfe;
    assert(yukino_wifi_runtime_scan(&probe)==0&&tx_seq==0xff&&tx_payload_seq==0x73);
    unsigned submitted=tx_calls;
    scan_polls=SCAN_TIMEOUT_POLLS-1;
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==4&&completion_error==-3);
    assert(tx_calls==submitted+1&&tx_cid==0x1b&&tx_seq==0x00&&tx_payload_seq==0x73&&tx_bytes==68);
    assert(!probe.scan_active&&guard_stops==stops+2);
    assert(scheduler_samples==2); /* Follow a timeout through SCAN_CANCEL. */
    assert(mcu_samples==3);
    test_country_power();
    use_xaga_scan_setup=1;
    scan_mcu_diagnostics=0;
    scan_capability_probed=0;
    use_pearl_bss_indices=1;
    unsigned first_xaga_scan=tx_calls;
    assert(yukino_wifi_runtime_scan(&probe)==0&&mcu_samples==4&&dump_samples==1);
    assert(tx_calls==first_xaga_scan+1&&tx_cid==0x03&&scan_capability_pending==-1);
    scan_event(tx_payload_seq,20);
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==5&&!completion_error);
    use_pearl_bss_indices=1;
    assert(yukino_wifi_runtime_enable(&probe,0)==0&&config_delay_count==3);
    assert(tx_active==0&&tx_own_mac_index==1&&tx_bmc_index==5);
    assert(yukino_wifi_runtime_enable(&probe,1)==0&&config_delay_count==4&&config_delays[3]==30000);
    assert(tx_active==1&&tx_own_mac_index==1&&tx_bmc_index==5);
    use_pearl_bss_indices=0;
    use_xaga_scan_setup=0;
    test_scan_firmware_statistics();
    test_runtime_rx2_data();
    test_native_join();
    dma_stop_error=-1;owner_probe=&probe;stops=guard_stops;
    assert(yukino_wifi_board_stop()==-1&&radio&&owner_probe==&probe);
    assert(!power_stops&&guard_stops==stops);
    dma_stop_error=0;
    assert(yukino_wifi_board_stop()==0&&!radio&&!owner_probe);
    assert(power_stops==1&&guard_stops==stops+1);
    puts("PASS: domain ABI, radio toggles, active and passive scan, sequence correlation and terminal failures");
    return 0;
}
'''

class LiveWireTests(unittest.TestCase):
    def test_vendor_packets_and_scan_event_bounds(self):
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_live.c').read_text()
        source='\n'.join(line for line in source.splitlines()
                         if not line.startswith(('#include <libkern/','#include <pexpert/','#include <mach/','#include <kern/','#include <sys/random')))
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp);(path/'wire.c').write_text(HARNESS.replace('ACTUAL_SOURCE',source))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-DBR_LE_UNALIGNED=0','-DBR_BE_UNALIGNED=0','-g','-I'+str(ROOT/'application/include'),
                            '-ffunction-sections','-fdata-sections','-Wl,--gc-sections',
                            str(path/'wire.c'),str(ROOT/'application/wifi/nvram.c'),
                            str(ROOT/'application/wifi/scan.c'),str(ROOT/'application/wifi/ios.c'),
                            *station_test_sources(),
                            '-I'+str(ROOT/'build/tools/bearssl-source/inc'),
                            '-I'+str(ROOT/'build/tools/bearssl-source/src'),
                            '-o',str(path/'wire')],check=True)
            subprocess.run([str(path/'wire')],check=True,timeout=10,
                           env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

if __name__=='__main__':unittest.main()
