#!/usr/bin/env python3
"""Check the live board packets and scan events against the vendor wire ABI."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
HARNESS=r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef void *DTEntry;
#define kSuccess 0
int SecureDTLookupEntry(DTEntry,const char *,DTEntry *);
int SecureDTGetProperty(DTEntry,const char *,const void **,unsigned *);
int PE_parse_boot_argn(const char *,void *,unsigned);
#define pearl_wifi_log printf
ACTUAL_SOURCE
static unsigned char event_packet[256];
static unsigned char nvram_blob[2048],tx_history[128],tx_sequences[128];
static unsigned nvram_bytes,tx_fail_call;
static unsigned event_bytes,event_pending,completions,channels,bss_count,completed_frames;
static unsigned tx_cid,tx_seq,tx_active,tx_bytes,tx_calls,tx_payload_seq;
static unsigned tx_own_mac_index,tx_bmc_index;
static unsigned guard_stops,scheduler_samples,power_stops,mcu_samples;
static unsigned dump_samples;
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
    (void)r;(void)slot;const unsigned char *q=p;assert(n>=64&&q[37]==0xa0);
    assert(tx_calls<sizeof(tx_history));
    tx_history[tx_calls]=q[36];tx_sequences[tx_calls]=q[39];
    ++tx_calls;tx_cid=q[36];tx_seq=q[39];tx_bytes=n;tx_active=n>=66?q[65]:0;
    tx_payload_seq=n>64?q[64]:0;
    if(tx_cid==0x11){
        assert(n==76);
        tx_own_mac_index=q[64+3];tx_bmc_index=q[64+10];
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
void pearl_wfdma_live_trace_begin(struct pearl_wfdma_live *r){(void)r;}
void yukino_wifi_network_scan_bss(const struct lk_wifi_bss *b){
    assert(b->channel==6&&b->ssid_bytes==4&&!memcmp(b->ssid,"test",4));
    ++bss_count;
}
void yukino_wifi_network_scan_complete(int error,unsigned count,unsigned frames){
    ++completions;channels=count;completion_error=error;completed_frames=frames;
}

static void rx2_beacon(void){
    const unsigned char ssid_ie[]={0,4,'t','e','s','t'};
    const unsigned char channel_ie[]={3,1,6};
    memset(event_packet,0,sizeof(event_packet));
    unsigned char *frame=event_packet+24;
    event_bytes=24+36+sizeof(ssid_ie)+sizeof(channel_ie);
    p32(event_packet,(0x3801U<<16)|event_bytes);
    frame[0]=0x80; /* Beacon. */
    frame[16]=0x02;frame[21]=0x01;
    memcpy(frame+36,ssid_ie,sizeof(ssid_ie));
    memcpy(frame+36+sizeof(ssid_ie),channel_ie,sizeof(channel_ie));
    event_pending=1;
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

int main(void){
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
                         if not line.startswith(('#include <libkern/','#include <pexpert/')))
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp);(path/'wire.c').write_text(HARNESS.replace('ACTUAL_SOURCE',source))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-g','-I'+str(ROOT/'application/include'),
                            str(path/'wire.c'),str(ROOT/'application/wifi/nvram.c'),'-o',str(path/'wire')],check=True)
            subprocess.run([str(path/'wire')],check=True,timeout=10,
                           env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

if __name__=='__main__':unittest.main()
