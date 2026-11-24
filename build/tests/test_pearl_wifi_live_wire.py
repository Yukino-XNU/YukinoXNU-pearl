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
#define pearl_wifi_log printf
ACTUAL_SOURCE
static unsigned char event_packet[256];
static unsigned event_bytes,event_pending,completions,channels;
static unsigned tx_cid,tx_seq,tx_active,tx_bytes,tx_calls,tx_payload_seq;
static unsigned guard_stops;
static int tx_error,poll_error,completion_error;
int pearl_cdc_guard_start(unsigned seconds){assert(seconds==20);return 0;}
void pearl_cdc_guard_pet(void){}
void pearl_cdc_guard_stop(void){++guard_stops;}
void pearl_wifi_progress_mark(unsigned operation,unsigned address){(void)operation;(void)address;}
static lk_u32 irq_ids[2]={554,569};
static unsigned irq_bytes=sizeof(irq_ids),irq_missing,mask_calls,mask_fail;
int SecureDTLookupEntry(DTEntry a,const char *b,DTEntry *c){
    (void)a;if(irq_missing||strcmp(b,"/yukino-wifi-memory"))return -1;*c=(void *)1;return 0;
}
int SecureDTGetProperty(DTEntry a,const char *b,const void **c,unsigned *d){
    if(a!=(void *)1||strcmp(b,"poll-gic-intids"))return -1;
    *c=irq_ids;*d=irq_bytes;return 0;
}
int yukino_gic_mask_spi(unsigned irq){
    assert(irq==irq_ids[mask_calls]);++mask_calls;return mask_calls==mask_fail?-1:0;
}
int pearl_nv_probe(void){return -1;}
const struct pearl_nv_identity *pearl_nv_identity(void){return NULL;}
const void *pearl_nv_wifi_blob(unsigned *bytes){*bytes=0;return NULL;}
void yukino_wifi_publish_mac(const unsigned char *mac){(void)mac;}
int pearl_wifi_power_begin_live(void){return -1;}
int pearl_wifi_power_end_live(void){return 0;}
void delay(int us){(void)us;}
struct pearl_wfdma_live *pearl_wfdma_live_get(void){return NULL;}
int pearl_wfdma_live_send(struct pearl_wfdma_live *r,const void *p,unsigned n,unsigned *slot){
    (void)r;(void)slot;const unsigned char *q=p;assert(n>=64&&q[37]==0xa0);
    ++tx_calls;tx_cid=q[36];tx_seq=q[39];tx_bytes=n;tx_active=n>=66?q[65]:0;
    tx_payload_seq=n>64?q[64]:0;
    assert(tx_cid!=4); /* Wi-Fi enable must never send NIC shutdown. */
    return tx_error;
}
int pearl_wfdma_live_poll(struct pearl_wfdma_live *r,void *p,unsigned n,unsigned *bytes,unsigned *ring){
    (void)r;assert(n>=event_bytes);
    if(poll_error)return poll_error;
    if(!event_pending)return 0;
    event_pending=0;memcpy(p,event_packet,event_bytes);*bytes=event_bytes;*ring=2;return 1;
}
int pearl_wfdma_live_status(struct pearl_wfdma_live *r,struct pearl_wfdma_live_status *s){(void)r;memset(s,0,sizeof(*s));return 0;}
void pearl_wfdma_live_stop(struct pearl_wfdma_live *r){(void)r;}
void pearl_wfdma_live_trace_begin(struct pearl_wfdma_live *r){(void)r;}
void yukino_wifi_network_scan_bss(const struct lk_wifi_bss *b){(void)b;}
void yukino_wifi_network_scan_complete(int error,unsigned count,unsigned frames){
    assert(frames==0);++completions;channels=count;completion_error=error;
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
    assert(build_domain(packet,9,country)==128);
    assert(packet[36]==0x0f&&packet[37]==0xa0&&packet[39]==9);
    assert(packet[64]=='N'&&packet[65]=='C');
    assert(packet[70]==1&&packet[71]==1&&packet[72]==13); /* 5MHz is enum step 1. */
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
    build_scan(packet,0x70,country);const unsigned char *q=packet+64;
    assert(packet[36]==3&&packet[37]==0xa0&&packet[39]==0x70);
    assert(packet[32]==0xc4&&packet[33]==4); /* command byte count 1220 */
    assert(q[0]==0x70&&q[2]==1&&q[3]==1&&q[5]==0&&q[7]==1&&q[158]==4&&q[159]==11);
    assert(u16(q+154)==40&&u16(q+828)==20);
    for(unsigned i=0;i<6;++i)assert(q[1112+i]==0);
    for(unsigned i=0;i<11;++i)assert(q[160+2*i]==1&&q[161+2*i]==i+1);
    const unsigned char unknown[2]={0};
    build_scan(packet,0x70,unknown);
    assert(q[2]==0&&q[3]==0&&u16(q+154)==120);
    struct lk_wifi_probe probe={0};probe.runtime_ready=1;probe.control_ready=1;probe.device_active=1;
    radio=(struct pearl_wfdma_live *)(uintptr_t)1;
    for(unsigned i=0;i<10;++i){
        assert(yukino_wifi_runtime_enable(&probe,0)==0&&probe.device_active==0);
        assert(tx_cid==0x11&&tx_active==0&&probe.runtime_ready==1);
        assert(yukino_wifi_runtime_enable(&probe,1)==0&&probe.device_active==1);
        assert(tx_cid==0x11&&tx_active==1&&probe.runtime_ready==1);
    }
    tx_error=-1;assert(yukino_wifi_runtime_enable(&probe,0)==-1&&probe.device_active==1);tx_error=0;
    assert(yukino_wifi_runtime_scan(&probe)==0);
    /* Header sequence is independent; correlate the scan payload sequence. */
    scan_event(0x71,20);assert(yukino_wifi_runtime_poll(&probe)==0&&completions==0);
    scan_event(0x70,13);assert(yukino_wifi_runtime_poll(&probe)==0&&completions==0);
    scan_event(0x70,20);event_bytes=37;
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==0);
    scan_event(0x70,20);assert(yukino_wifi_runtime_poll(&probe)==0);
    assert(completions==1&&channels==11&&!completion_error&&!probe.scan_active);
    assert(yukino_wifi_runtime_scan(&probe)==0&&tx_seq==0x71&&probe.scan_channels==0);
    scan_event(0x70,20);
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==1&&probe.scan_active);
    scan_event(0x71,20);event_packet[40]=0;
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==2&&completion_error==-3&&!probe.scan_active);
    assert(yukino_wifi_runtime_scan(&probe)==0&&tx_seq==0x72);
    unsigned stops=guard_stops;
    poll_error=-1;
    assert(yukino_wifi_runtime_poll(&probe)==-1&&completions==3&&completion_error==-1);
    assert(!probe.scan_active&&guard_stops==stops+1);
    poll_error=0;
    assert(yukino_wifi_runtime_scan(&probe)==0&&tx_seq==0x73);
    unsigned submitted=tx_calls;
    scan_polls=SCAN_TIMEOUT_POLLS-1;
    assert(yukino_wifi_runtime_poll(&probe)==0&&completions==4&&completion_error==-3);
    assert(tx_calls==submitted+1&&tx_cid==0x1b&&tx_payload_seq==0x73&&tx_bytes==68);
    assert(!probe.scan_active&&guard_stops==stops+2);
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
