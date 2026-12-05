/* Exercise real SOC7 packets and the real WPA2 engine with independent vectors. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <lk/pearl_wifi_station.h>
#include "pearl_wifi_station_vectors.h"
static unsigned commands,tx,mgmt,input,keys,last_command;
static unsigned char last_tx[1600];static unsigned last_bytes;
static unsigned get16(const unsigned char *p){return p[0]|(unsigned)p[1]<<8;}
static unsigned get32(const unsigned char *p){return get16(p)|(unsigned)get16(p+2)<<16;}
static void p16(unsigned char *p,unsigned v){p[0]=v;p[1]=v>>8;}
static void p32(unsigned char *p,unsigned v){p16(p,v);p16(p+2,v>>16);}
static int command(void *ctx,const struct lk_wifi_station *s,unsigned cmd,unsigned seq)
{
    (void)ctx;unsigned char p[273];memset(p,0xa5,sizeof(p));unsigned n=0;
    assert(!pearl_wifi_station_command(s,cmd,seq,p,272,&n));assert(p[272]==0xa5);
    assert(get16(p+32)==n-32 && p[37]==0xa0 && get16(p+34)==0x8000);
    if(cmd==LK_WIFI_STA_CH_REQUEST){assert(p[36]==0x1c && p[67]==s->ap.channel);assert(p[69]==lk_wifi_scan_band(s->ap.channel));}
    if(cmd==LK_WIFI_STA_BSS){assert(p[36]==0x12 && p[64+69]==lk_wifi_scan_band(s->ap.channel));assert(p[64+58]==4);}
    if(cmd==LK_WIFI_STA_PEER){assert(n==272 && p[36]==0x13 && p[64+54]==5);}
    if(cmd==LK_WIFI_STA_PAIRWISE_KEY || cmd==LK_WIFI_STA_GROUP_KEY){
        assert(p[36]==7 && p[64+14]==(cmd==LK_WIFI_STA_PAIRWISE_KEY ? 5:4));
        assert(!memcmp(p+64+16,cmd==LK_WIFI_STA_PAIRWISE_KEY ? expected_ptk+32:expected_gtk,16));++keys;
    }
    ++commands;last_command=cmd;return 0;
}
static int transmit(void *ctx,const void *data,unsigned n,int management,int protect)
{
    const struct lk_wifi_station *s=ctx;assert(n<=sizeof(last_tx));memcpy(last_tx,data,n);last_bytes=n;
    ++tx;
    if(management){
        unsigned char p[1700];unsigned used;assert(!protect);
        assert(!pearl_wifi_station_management(data,n,lk_wifi_scan_band(s->ap.channel),p,sizeof(p),&used));
        assert((get32(p)>>25)==0 && (get32(p+4)&1023)==5);
        assert(get32(p+24)==(lk_wifi_scan_band(s->ap.channel)==2 ? 0x4bU<<16:0));++mgmt;
    }else if(s->status.phase==LK_WIFI_STA_RUN && ((const unsigned char *)data)[12]!=0x88)assert(protect==!!s->join.auth_upper);
    return 0;
}
static int random_bytes(void *ctx,void *p,unsigned n){(void)ctx;memset(p,0x5a,n);return 0;}
static void ethernet(void *ctx,const void *p,unsigned n){(void)ctx;assert(n==60 && ((const unsigned char *)p)[12]==8);++input;}
static struct lk_wifi_station_io io(struct lk_wifi_station *s)
{return (struct lk_wifi_station_io){s,command,transmit,random_bytes,NULL,ethernet};}
static void begin(struct lk_wifi_station *s,unsigned ch,int secure)
{
    memset(s,0,sizeof(*s));struct lk_wifi_join j={.ssid_bytes=4,.auth_upper=secure ? 8U:0};
    struct lk_wifi_bss b={.channel=ch,.ssid_bytes=4,.rssi=-55,.interval=100,.capability=secure ? 17:1};
    memcpy(j.ssid,"dual",4);memcpy(b.ssid,j.ssid,4);memcpy(b.bssid,ap_mac,6);
    unsigned char rates[]={1,4,0x8c,18,0x98,36};memcpy(b.ies,rates,sizeof(rates));b.ie_bytes=sizeof(rates);
    if(secure){j.pmk_bytes=32;memcpy(j.pmk,expected_pmk,32);j.rsn_bytes=sizeof(rsn_ie);memcpy(j.rsn,rsn_ie,sizeof(rsn_ie));memcpy(b.ies+b.ie_bytes,rsn_ie,sizeof(rsn_ie));b.ie_bytes+=sizeof(rsn_ie);}
    struct lk_wifi_station_io cb=io(s);assert(!lk_wifi_station_begin_soc7(s,&cb,sta_mac,&j,&b,1));
    assert(s->status.phase==LK_WIFI_STA_CONFIG && s->pending==LK_WIFI_STA_BSS+1);
    assert(!lk_wifi_station_control_sent(s,LK_WIFI_STA_BSS));
    assert(!lk_wifi_station_control_sent(s,LK_WIFI_STA_PEER));
    assert(s->status.phase==LK_WIFI_STA_CHANNEL && s->status.channel_ack==0);
    assert(lk_wifi_station_control_sent(s,LK_WIFI_STA_CH_REQUEST)==1 && !s->status.tx);
}
static int grant(struct lk_wifi_station *s,unsigned token,unsigned band)
{
    unsigned char wrong[36]={0};p16(wrong,sizeof(wrong));p16(wrong+2,0x3800);wrong[4]=0x18;
    wrong[13]=token;wrong[15]=s->ap.channel;wrong[17]=band;
    assert(pearl_wifi_station_event(s,wrong,sizeof(wrong),2)==1);
    unsigned char p[36]={0};p16(p,sizeof(p));p16(p+2,0x3800);p[4]=0x10;
    p[13]=token;p[15]=s->ap.channel;p[17]=band;p32(p+24,4000);
    return pearl_wifi_station_event(s,p,sizeof(p),2);
}
static int receive(struct lk_wifi_station *s,const void *frame,unsigned n,int eth,unsigned cipher,unsigned pn)
{
    unsigned char p[2048]={0};unsigned at=24;
    if(pn){p[at]=pn;at+=16;}
    p32(p,(at+n)|(eth ? 2U<<27:0x38010000));
    p32(p+4,5|(pn ? 1U<<11:0)|(cipher<<16));p32(p+8,eth ? 1U<<13:0);p32(p+12,s->ap.channel<<8);
    memcpy(p+at,frame,n);struct lk_wifi_rx_packet r;
    int error=pearl_wifi_station_rx(p,at+n,&r);assert(!error);
    return lk_wifi_station_receive_parsed(s,&r,3);
}
static void auth_assoc(struct lk_wifi_station *s)
{
    assert(!grant(s,s->token,lk_wifi_scan_band(s->ap.channel)));
    assert(s->status.phase==LK_WIFI_STA_AUTH && s->status.tx==1);
    /* MCU TX_DONE is diagnostic; it cannot replace an AP reply. */
    unsigned char done[100]={0};p16(done,sizeof(done));p16(done+2,0x3800);done[4]=0xf;
    done[12]=s->status.tx_pid;done[16]=5;assert(!pearl_wifi_station_event(s,done,sizeof(done),3));
    assert(s->status.phase==LK_WIFI_STA_AUTH && s->status.tx_done==1);
    unsigned char f[30]={0};f[0]=0xb0;memcpy(f+4,sta_mac,6);memcpy(f+10,ap_mac,6);memcpy(f+16,ap_mac,6);p16(f+26,2);
    assert(!receive(s,f,sizeof(f),0,0,0));assert(s->pending==LK_WIFI_STA_PEER_AUTH+1);
    assert(!lk_wifi_station_control_sent(s,LK_WIFI_STA_PEER_AUTH));assert(s->status.phase==LK_WIFI_STA_ASSOC);
    f[0]=0x10;p16(f+26,0);p16(f+28,0xc001);
    assert(!receive(s,f,sizeof(f),0,0,0));assert(s->pending==LK_WIFI_STA_PEER_ASSOC+1);
    assert(!lk_wifi_station_control_sent(s,LK_WIFI_STA_PEER_ASSOC));
    assert(!lk_wifi_station_control_sent(s,LK_WIFI_STA_CONNECTED));
    assert(s->status.phase==(s->join.auth_upper ? LK_WIFI_STA_KEYS:LK_WIFI_STA_ASSOC));
}
static int eapol(struct lk_wifi_station *s,const unsigned char *p,unsigned n)
{
    unsigned char eth[700];memcpy(eth,sta_mac,6);memcpy(eth+6,ap_mac,6);eth[12]=0x88;eth[13]=0x8e;memcpy(eth+14,p,n);
    return receive(s,eth,n+14,1,0,0);
}
static void packet_bounds(void)
{
    for(unsigned g=0;g<32;++g)for(unsigned pad=0;pad<4;++pad){
        unsigned char p[256]={0};unsigned at=24;static const unsigned bits[]={8,1,2,4,16},len[]={16,16,8,8,72};
        for(unsigned i=0;i<5;++i)if(g&bits[i]){if(bits[i]==1)p[at]=7;if(bits[i]==4){p[at+4]=101;p[at+5]=255;}at+=len[i];}
        at+=pad*2;p32(p,(at+14)|(2U<<27));p32(p+4,5|(g<<11)|(4U<<16));p32(p+8,(1U<<13)|(pad<<14));p32(p+12,149<<8);
        struct lk_wifi_rx_packet r;assert(!pearl_wifi_station_rx(p,at+14,&r));assert(r.data==p+at && r.bytes==14 && r.cipher==4 && r.wlan==5);
        assert(r.rssi==(g&4 ? -60:-110));assert(r.pn_valid==!!(g&1));
        for(unsigned n=0;n<at+14;++n)assert(pearl_wifi_station_rx(p,n,&r)<0);
        p[7]|=8;assert(pearl_wifi_station_rx(p,at+14,&r)==-2);
    }
}
int main(void)
{
    packet_bounds();
    const unsigned channels[]={1,6,13,36,48,149,161,165};
    for(unsigned i=0;i<sizeof(channels)/sizeof(channels[0]);++i){
        struct lk_wifi_station s;begin(&s,channels[i],0);
        assert(grant(&s,s.token+1,lk_wifi_scan_band(channels[i]))==1 && !s.status.tx);
        auth_assoc(&s);assert(!lk_wifi_station_control_sent(&s,LK_WIFI_STA_PORT_OPEN));
        assert(s.status.phase==LK_WIFI_STA_RUN && s.status.result==1);
        unsigned char channel[16],raw_ssid[32],raw_bssid[6],auth16[16];unsigned used;
        assert(!lk_wifi_station_ios_get(&s.status,4,channel,sizeof(channel),&used));
        assert(get32(channel+8)==channels[i] && get32(channel+12)==(channels[i]>14 ? 18U:10U));
        assert(!lk_wifi_station_ios_get(&s.status,1,raw_ssid,sizeof(raw_ssid),&used) && used==4 && !memcmp(raw_ssid,"dual",4));
        assert(!lk_wifi_station_ios_get(&s.status,9,raw_bssid,sizeof(raw_bssid),&used) && used==6 && !memcmp(raw_bssid,ap_mac,6));
        assert(!lk_wifi_station_ios_get(&s.status,2,auth16,sizeof(auth16),&used) && used==16 && get32(auth16)==1 && get32(auth16+4)==1 && !get32(auth16+8) && !get32(auth16+12));
        lk_wifi_station_disconnect(&s,0);assert(s.status.phase==LK_WIFI_STA_DISCONNECTING);
        lk_wifi_station_tick(&s,s.deadline);assert(s.status.phase==LK_WIFI_STA_DOWN);
        assert(lk_wifi_station_ios_get(&s.status,1,raw_ssid,sizeof(raw_ssid),&used)==6);
        assert(lk_wifi_station_ios_get(&s.status,9,raw_bssid,sizeof(raw_bssid),&used)==6);
    }
    struct lk_wifi_station s;begin(&s,149,0);assert(grant(&s,s.token,1)<0 && s.status.phase==LK_WIFI_STA_FAILED);
    begin(&s,6,0);lk_wifi_station_tick(&s,s.deadline);assert(s.status.phase==LK_WIFI_STA_FAILED && !s.status.tx);
    for(unsigned band=0;band<2;++band){
        begin(&s,band ? 149:6,1);auth_assoc(&s);assert(s.status.phase==LK_WIFI_STA_KEYS);
        assert(!eapol(&s,m1,sizeof(m1)));assert(last_bytes==14+sizeof(expected_m2));
        assert(!memcmp(s.ptk,expected_ptk,64) && !memcmp(last_tx+14,expected_m2,sizeof(expected_m2)));
        unsigned char bad[sizeof(m3)];memcpy(bad,m3,sizeof(m3));bad[81]^=1;unsigned before=keys;
        assert(eapol(&s,bad,sizeof(bad))<0 && keys==before && s.status.phase==LK_WIFI_STA_KEYS);
        assert(!eapol(&s,m3,sizeof(m3)));assert(s.status.phase==LK_WIFI_STA_INSTALL);
        assert(!lk_wifi_station_control_sent(&s,LK_WIFI_STA_PAIRWISE_KEY));
        assert(!lk_wifi_station_control_sent(&s,LK_WIFI_STA_GROUP_KEY));
        assert(!lk_wifi_station_control_sent(&s,LK_WIFI_STA_PORT_OPEN));
        assert(s.status.phase==LK_WIFI_STA_RUN && s.keys_installed && keys==before+2);
        assert(last_bytes==14+sizeof(expected_m4) && !memcmp(last_tx+14,expected_m4,sizeof(expected_m4)));
        s.rx_pn[0][0]=17;before=keys;assert(!eapol(&s,m3,sizeof(m3)) && keys==before && s.rx_pn[0][0]==17);
        s.rx_pn[0][0]=0;
        unsigned char data[60]={0};memcpy(data,sta_mac,6);memcpy(data+6,ap_mac,6);data[12]=8;
        unsigned before_input=input;assert(!receive(&s,data,sizeof(data),1,4,1));
        assert(receive(&s,data,sizeof(data),1,4,1)<0 && input==before_input+1);
        assert(!receive(&s,data,sizeof(data),1,4,2) && input==before_input+2);
        assert(receive(&s,data,sizeof(data),1,0,3)<0 && input==before_input+2);
        memcpy(data,ap_mac,6);memcpy(data+6,sta_mac,6);assert(!lk_wifi_station_output(&s,data,sizeof(data)));
        lk_wifi_station_disconnect(&s,0);lk_wifi_station_tick(&s,s.deadline);
        for(unsigned i=0;i<sizeof(s.ptk);++i)assert(!s.ptk[i]);
    }
    printf("PASS SOC7 dual-band auth/assoc, WPA2 independent M2/M4 vectors, MIC/replay/key lifetime, RX bounds; commands=%u TX=%u management=%u\n",commands,tx,mgmt);
    return 0;
}
