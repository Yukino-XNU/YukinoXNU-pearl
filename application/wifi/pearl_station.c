/* SPDX-License-Identifier: GPL-2.0-only
 * SOC7 MT6637 CONNAC2X wire adapter. Field layouts follow the device's
 * gen4m wsys_cmd_handler_fw.h and nic_connac2x_rx.h (db00f101a04d).
 * The working transaction order and fixed management rates were checked
 * against hakios-xaga 23cee09c7fd6 (see docs/pearl-wifi-dualband.md).
 * WPA state, MIC/replay checks and iOS messages remain in the shared engine.
 */
#include <lk/pearl_wifi_station.h>
#include <string.h>
static unsigned u16(const unsigned char *p){return p[0]|(unsigned)p[1]<<8;}
static unsigned u32(const unsigned char *p){return u16(p)|(unsigned)u16(p+2)<<16;}
static void p16(unsigned char *p,unsigned v){p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);}
static void p32(unsigned char *p,unsigned v){p16(p,v);p16(p+2,v>>16);}
int pearl_wifi_station_command(const struct lk_wifi_station *s,unsigned cmd,unsigned seq,
                               void *out,unsigned cap,unsigned *used)
{
    if(!s || !out || !used || seq>255 || cap<272 || s->join.ssid_bytes>32 || !lk_wifi_scan_band(s->ap.channel))return -1;
    unsigned char *p=out,*q=p+64;memset(p,0,272);
    unsigned band=lk_wifi_scan_band(s->ap.channel),n=0,cid=0;
    unsigned op=band==2 ? 0xff0:0xfff,basic=band==2 ? 0x150:0xf;
    if(cmd==LK_WIFI_STA_BSS || cmd==LK_WIFI_STA_CONNECTED || cmd==LK_WIFI_STA_PORT_OPEN || cmd==LK_WIFI_STA_BSS_IDLE){
        cid=0x12;n=116;unsigned idle=cmd==LK_WIFI_STA_BSS_IDLE;
        q[1]=(cmd==LK_WIFI_STA_CONNECTED || cmd==LK_WIFI_STA_PORT_OPEN) ? 0:1;
        if(!idle){q[3]=(unsigned char)s->join.ssid_bytes;memcpy(q+4,s->join.ssid,s->join.ssid_bytes);memcpy(q+36,s->ap.bssid,6);}
        q[42]=1;p16(q+44,op);p16(q+46,basic);q[48]=idle ? 255:0;
        p16(q+50,band==2 ? 0x4b:0);q[52]=band==2 ? 3:1;
        q[53]=!idle && s->join.auth_upper ? 7:0;
        q[54]=!idle && s->join.auth_upper ? (cmd==LK_WIFI_STA_PORT_OPEN ? 6:7):1;
        q[55]=band==2 ? 0x18:0x13;q[58]=PEARL_WIFI_WLAN_BMC;
        q[69]=(unsigned char)band;q[70]=(unsigned char)s->ap.channel;q[81]=1;
        q[87]=q[88]=q[93]=1;q[90]=255;
    }else if(cmd==LK_WIFI_STA_PEER || cmd==LK_WIFI_STA_PEER_AUTH || cmd==LK_WIFI_STA_PEER_ASSOC){
        cid=0x13;n=208;q[1]=0x41;memcpy(q+2,s->ap.bssid,6);p16(q+8,s->status.aid);p16(q+10,10);
        q[13]=band==2 ? 0x18:0x13;p16(q+14,op);p16(q+16,basic);q[18]=1;
        q[20]=cmd==LK_WIFI_STA_PEER_ASSOC ? 2:cmd==LK_WIFI_STA_PEER_AUTH ? 1:0;
        q[21]=q[24]=255;q[54]=PEARL_WIFI_WLAN_AP;q[55]=255;
        p16(q+74,band==2 ? 0x4b:0);p16(q+96,65535);
    }else if(cmd==LK_WIFI_STA_CH_REQUEST || cmd==LK_WIFI_STA_CH_RELEASE){
        cid=0x1c;n=24;q[1]=(unsigned char)s->token;q[2]=cmd==LK_WIFI_STA_CH_RELEASE;
        q[3]=(unsigned char)s->ap.channel;q[5]=(unsigned char)band;q[10]=255;p32(q+12,4000);
    }else if(cmd==LK_WIFI_STA_PAIRWISE_KEY || cmd==LK_WIFI_STA_GROUP_KEY){
        cid=7;n=64;unsigned pair=cmd==LK_WIFI_STA_PAIRWISE_KEY;
        q[0]=1;q[1]=q[2]=(unsigned char)pair;memcpy(q+4,s->ap.bssid,6);
        q[11]=4;q[12]=pair ? 0:(unsigned char)s->gtk_index;q[13]=16;
        q[14]=pair ? PEARL_WIFI_WLAN_AP:PEARL_WIFI_WLAN_BMC;
        memcpy(q+16,pair ? s->ptk+32:s->gtk,16);if(!pair)memcpy(q+48,s->rsc,8);
    }else if(cmd==LK_WIFI_STA_PEER_REMOVE){cid=0x14;n=4;}
    else return -1;
    p32(p,(64+n)|(2U<<23));p32(p+4,1U<<16);
    p16(p+32,32+n);p16(p+34,0x8000);p[36]=(unsigned char)cid;p[37]=0xa0;
    p[38]=1;p[39]=(unsigned char)seq;*used=64+n;return 0;
}
int pearl_wifi_station_management(const void *frame,unsigned bytes,unsigned band,void *out,unsigned cap,unsigned *used)
{
    if(!frame || !out || !used || bytes<24 || bytes>LK_WIFI_STATION_FRAME || (band!=1 && band!=2))return -1;
    unsigned n=(32+bytes+3)&~3U;if(cap<n)return -1;
    const unsigned char *f=frame;unsigned char *p=out;memset(p,0,n);
    unsigned type=(f[0]>>2)&3,sub=f[0]>>4,pid=32+((u16(f+22)>>4)%96);
    /* TX15 MCU_Q0_INDEX (0, nic_tx.h:502), format2, fixed CCK1M or OFDM6M. */
    p32(p,(32+bytes)|(16U<<16)|(2U<<23));
    p32(p+4,PEARL_WIFI_WLAN_AP|(1U<<10)|(12U<<11)|(2U<<16)|(1U<<31));
    p32(p+8,sub|(type<<4)|(32U<<16)|(1U<<31));p32(p+12,(7U<<11)|(1U<<28));
    p32(p+20,pid|(1U<<9));p32(p+24,(band==2 ? 0x4bU:0)<<16);p32(p+28,(sub<<16)|(type<<20));
    memcpy(p+32,f,bytes);*used=n;return 0;
}
int pearl_wifi_station_rx(const void *data,unsigned size,struct lk_wifi_rx_packet *out)
{
    if(!data || !out || size<24 || size>4096)return -1;
    const unsigned char *p=data;unsigned d0=u32(p),d1=u32(p+4),d2=u32(p+8),d3=u32(p+12);
    unsigned n=d0&65535,g=(d1>>11)&31,at=24;
    if(n<24 || n>size || size-n>3 || ((d0>>27)!=2 && ((d0>>16)&0x380f)!=0x3801))return -1;
    if((d1&0x0e000000U) || (d2&0x01800000U))return -2;
    struct lk_wifi_rx_packet r={.ethernet=!!(d2&(1U<<13)),.cipher=(d1>>16)&31,
        .wlan=d1&1023,.tid=(d2>>16)&15,.channel=(d3>>8)&255,.rssi=-110};
    static const unsigned char bits[]={8,1,2,4,16},lengths[]={16,16,8,8,72};
    for(unsigned i=0;i<5;++i)if(g&bits[i]){
        if(lengths[i]>n-at)return -1;
        if(bits[i]==1){r.pn_valid=1;for(unsigned k=0;k<6;++k)r.pn|=(lk_u64)p[at+k]<<(8*k);}
        if(bits[i]==4){unsigned a=p[at+4],b=p[at+5],rcpi=a<=220 ? a:0;if(b<=220 && b>rcpi)rcpi=b;r.rssi=(int)(rcpi>>1)-110;}
        at+=lengths[i];
    }
    unsigned pad=((d2>>14)&3)*2;if(pad>n-at)return -1;at+=pad;
    r.data=p+at;r.bytes=n-at;if(r.bytes<(r.ethernet ? 14U:24U))return -1;
    int plain_mgmt=!r.ethernet && !r.cipher && !(u16(r.data)&0x470f) && !(u16(r.data+22)&15);
    if(((d1&0x01800000U) || (d2&(1U<<25))) && !plain_mgmt)return -3;
    r.management_status=plain_mgmt && !!((d1&0x01800000U) || (d2&(1U<<25)));
    *out=r;return 0;
}
/* Adapt real legacy events to the shared engine's validated event envelope.
 * No ACK or grant is generated from a host DMA completion. */
int pearl_wifi_station_event(struct lk_wifi_station *s,const void *data,unsigned bytes,lk_u64 now)
{
    if(!s || !data || bytes<12)return -1;
    const unsigned char *p=data;if(u16(p)!=bytes || (u16(p+2)&0x380f)!=0x3800)return -1;
    unsigned char e[48]={0};unsigned n=0;
    if(p[4]==0x10){
        if(bytes<28)return -1;
        n=36;e[4]=0x27;p16(e+18,20);memcpy(e+20,p+12,16);
    }else if(p[4]==0x0f){
        if(bytes<20)return -1;
        n=48;e[4]=0x2d;p16(e+18,32);memcpy(e+20,p+12,8);
    }else return 1;
    p16(e,n);p16(e+2,0x3800);e[6]=2;
    return lk_wifi_station_event(s,e,n,now);
}
