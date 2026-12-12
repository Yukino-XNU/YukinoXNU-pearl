/* Production BGF lifecycle, firmware staging and HCI protocol with faulted IO. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/pearl_bluetooth.h>
#include "../../application/bluetooth/pearl_bt_cmdbt.h"
static unsigned char mcu[147072],bt[599944],emi[0x100000],sr[0x5000],original_sr[0x5000];
static struct {unsigned a,v;} regs[160],original_regs[160];static unsigned nregs,original_nregs;
static const char *scenario;static unsigned writes,fw_writes,bgf_on,ever_on,held,code_loaded,tx_n,rx_n,rx_at,ready_calls;
static unsigned char tx[260],rx[600];static unsigned rf_address,rf_value=0x12340000,rf_initial;
static unsigned version_replies,firmware_checks,delayed,stages[20],function_off,btif_saved;
static unsigned char controller_address[6];
static int is(const char *s){return !strcmp(scenario,s);}
static unsigned *reg(unsigned a){
    for(unsigned i=0;i<nregs;++i)if(regs[i].a==a)return &regs[i].v;
    assert(nregs<160);regs[nregs].a=a;return &regs[nregs++].v;
}
static int ready(void *ctx){assert(ctx==emi);++ready_calls;return !(is("owner-loss")&&fw_writes>200);}
static void enqueue(const unsigned char *p,unsigned n){assert(rx_n+n<=sizeof(rx));memcpy(rx+rx_n,p,n);rx_n+=n;}
static int read32(void *ctx,lk_u32 a,lk_u32 *v){
    assert(ctx==emi && !(a&3));
    if(a>=0x1100c000 && a<0x1100d000)assert(bgf_on);
    if((is("btif-restore-fault")||is("live-close-fault"))&&function_off&&a==0x1100c064)return -1;
    if(a>=0x8e500000 && a<0x8e600000){memcpy(v,emi+a-0x8e500000,4);if(is("emi-corrupt")&&a==0x8e500004)*v^=1;return 0;}
    if(a>=0x18050000 && a<0x18055000){memcpy(v,sr+a-0x18050000,4);return 0;}
    if(a==0x18000010){*v=is("wfsys-active")||is("live-wifi")?128:0;return 0;}
    if(a==0x18000020){*v=bgf_on?0x42540080:0x42540000;return 0;}
    if(a==0x18011000){*v=0x02050100;return 0;}
    if(a==0x18001210){*v=is("conn-ready-timeout")?0:1U<<16;return 0;}
    if(a==0x18060a10){*v=bgf_on?1U<<18:is("off-isolation")?1U<<19:0;if((is("off-timeout")||is("live-off-timeout"))&&ever_on&&!bgf_on)*v=1U<<18;return 0;}
    if(a==0x18000424){*v=(*reg(0x18001208)&1)?(1U<<24)|1:0;return 0;}
    if(a==0x18001454||a==0x18001464){
        unsigned ctl=*reg(a-4);*v=((ctl&16)?1U<<22:0)|((ctl&1)?1U<<23:0);
        if(is("protection-timeout")&&bgf_on)*v=0xc00000;
        return 0;
    }
    if(a==0x18812000){assert(bgf_on);*v=is("wrong-bgf-ip")?0:0x02060000;return 0;}
    if(a==0x1880016c){assert(bgf_on && (*reg(0x18000124)&1));assert((*reg(0x1804b354)&0xfffff)==0x8e50 && (*reg(0x1804b368)&0xfffff)==0x1e00);*v=is("mcu-timeout")?0:0x1d1e;return 0;}
    if(a==0x18060c00){assert(code_loaded);*v=is("cmdbt-timeout")?0:1U<<15;return 0;}
    if(a==0x18072030){*v=is("sema-timeout")?0:1;held=*v;return 0;}
    if(a==0x18042000){*v=0;return 0;}
    if(a==0x18042058){assert(held);*v=rf_value;return 0;}
    if(a==0x1c00d004){*v=is("rc-mode")?1:0;return 0;}
    if(a==0x1100c014){assert(bgf_on);*v=(is("tx-timeout")?0:0x60)|(rx_at<rx_n);return 0;}
    if(a==0x1100c000){assert(bgf_on && rx_at<rx_n);*v=rx[rx_at++];if(rx_at==rx_n)rx_at=rx_n=0;return 0;}
    if(a==0x1100c04c && is("dma-busy")){*v=3;return 0;}
    if(is("remap-readback")&&a==0x1804b354&&writes){*v=*reg(a)^1;return 0;}
    if(is("snapshot-fault")&&a==0x18001300)return -1;
    *v=*reg(a);return 0;
}
static void handle_command(void){
    assert(tx[0]==1 && tx_n==4U+tx[3]);unsigned op=tx[1]|(unsigned)tx[2]<<8;
    if(op==0xfc6f){
        const unsigned char command[]={1,0x6f,0xfc,6,1,6,2,0,0,1};
        assert(tx_n==sizeof(command)&&!memcmp(tx,command,sizeof(command)-1)&&tx[9]<=1);
        if(!tx[9])++function_off;
        unsigned char ack[]={4,0xe4,5,2,6,1,0,0};
        if(is("bad-wmt")||(is("bad-wmt-off")&&!tx[9]))ack[7]=1;
        if(!(is("wmt-off-timeout")&&!tx[9]))enqueue(ack,sizeof(ack));
    }else{
        unsigned char e[15]={4,14,4,1,tx[1],tx[2],0};unsigned n=7;
        if(op==0x1001){n=15;e[2]=12;e[7]=12;e[10]=12;e[11]=70;e[13]=0x34;e[14]=0x12;++version_replies;}
        if(op==0xc03)memset(controller_address,0,sizeof(controller_address));
        if(op==0xfc1a){
            assert(tx[3]==6);
            if(is("factory-set-error"))e[6]=1;
            else memcpy(controller_address,tx+4,6);
        }
        if(op==0x1009){n=13;e[2]=10;memcpy(e+7,controller_address,6);if(is("factory-mismatch"))e[7]^=1;}
        if(is("hci-status")&&op==0xc03)e[6]=1;
        if(is("wrong-opcode")&&op==0xc03)e[4]^=1;
        enqueue(e,n);
        if(op==0x200c&&tx[4]){const unsigned char adv[]={4,0x3e,3,2,1,0};enqueue(adv,sizeof(adv));}
    }
    tx_n=0;
}
static int write32(void *ctx,lk_u32 a,lk_u32 v){
    assert(ctx==emi && !(a&3));++writes;
    if(a>=0x1100c000 && a<0x1100d000)assert(bgf_on);
    if(a==0x1100c004&&v==0)btif_saved=1;
    if((a==0x18001450||a==0x18001460)&&(v&17)&&bgf_on&&btif_saved)
        assert(!version_replies||function_off);
    if(a>=0x8e500000 && a<0x8e600000){
        assert(!bgf_on);++fw_writes;memcpy(emi+a-0x8e500000,&v,4);return 0;
    }
    if(a>=0x18050000 && a<0x18055000){assert(!bgf_on || a>=0x18053800);memcpy(sr+a-0x18050000,&v,4);return 0;}
    if(a==0x18072230){assert(held);held=0;return 0;}
    if(a==0x18042050){assert(held);rf_address=v;return 0;}
    if(a==0x18042054){assert(held);if((rf_address&0xf000)==0xa000)rf_value=v;return 0;}
    if(a==0x18000020){
        assert(v>>16==0x4254);bgf_on=!!(v&128);if(bgf_on)ever_on=1;
        if(!bgf_on&&version_replies)assert(function_off==1);
        if(bgf_on){assert(fw_writes==(147072+599944+0x18000)/4);assert(!memcmp(emi,mcu,sizeof(mcu))&&!memcmp(emi+0x5bc00,bt,sizeof(bt)));
            for(unsigned i=0;i<0x18000;++i)assert(!emi[0x43c00+i]);
            ++firmware_checks;
            assert(!memcmp(sr,pearl_bt_cmdbt,sizeof(pearl_bt_cmdbt)));code_loaded=1;}
        return 0;
    }
    if(a==0x1100c000){assert(bgf_on);assert(tx_n<260);tx[tx_n++]=(unsigned char)v;if(tx_n>=4&&tx_n==4U+tx[3])handle_command();return 0;}
    *reg(a)=v;return 0;
}
static void pause_us(void *ctx,unsigned us){assert(ctx==emi&&us>0&&us<=1000);delayed+=us;assert(delayed<12000000);}
static void progress(void *ctx,unsigned n,int e){assert(ctx==emi&&n<20);++stages[n];(void)e;}
int main(int argc,char **argv){
    assert(argc==2);scenario=argv[1];memset(emi,0xa5,sizeof(emi));memset(sr,0xcc,sizeof(sr));memcpy(original_sr,sr,sizeof(sr));
    for(unsigned i=0;i<sizeof(mcu);++i)mcu[i]=(unsigned char)(i*13+3);
    for(unsigned i=0;i<sizeof(bt);++i)bt[i]=(unsigned char)(i*19+7);
    *reg(0x18001450)=*reg(0x18001460)=17;*reg(0x1103603c)=1U<<14;*reg(0x18003120)=16;
    rf_initial=rf_value;
    /* Precreate every snapshotted register so restoration can be checked independently. */
    const unsigned addresses[]={0x18011050,0x18001200,0x18001300,0x18001304,0x18001340,0x18001348,
        0x18001350,0x18001354,0x18001360,0x18001364,0x18001370,0x18001374,0x18001380,0x18001384,
        0x1804b354,0x1804b368,0x18023a04,0x10001bf8,0x180601a8,0x18060c04,0x18003128,0x1100c00c,0x1100c06c,0x1100c048,0x1100c060,0x1100c04c,0x1100c004,0x1100c064};
    for(unsigned i=0;i<sizeof(addresses)/sizeof(addresses[0]);++i)(void)reg(addresses[i]);
    original_nregs=nregs;memcpy(original_regs,regs,sizeof(regs));
    const struct pearl_bt_io io={emi,ready,read32,write32,pause_us,progress};
    struct pearl_bt_firmware f={mcu,bt,sizeof(mcu),sizeof(bt)};struct pearl_bt_report r;
    if(is("wrong-firmware-size"))--f.bt_bytes;
    unsigned char factory[]={0x02,0x12,0x34,0x56,0x78,0x9a};
    int factory_case=!strncmp(scenario,"factory-",8)||!strncmp(scenario,"live",4);
    if(is("factory-invalid"))memset(factory,255,sizeof(factory));
    struct pearl_bt_options options={factory,!strncmp(scenario,"live",4),is("live-wifi")};
    int result=factory_case?pearl_bt_run(&io,&f,&options,&r):pearl_bt_diagnose(&io,&f,&r);
    if(is("factory-invalid")){assert(result==-1&&!writes);return 0;}
    if(options.retain&&factory_case){
        assert(result==1&&r.live&&!r.restored&&r.address_match&&!memcmp(r.address,factory,6));
        assert(bgf_on&&!function_off);
        unsigned char reset[]={1,3,12,0},event[260];
        assert(!pearl_bt_tx(reset,sizeof(reset))&&pearl_bt_rx(event,sizeof(event),100)==7);
        assert(!pearl_bt_reapply_address()&&r.address_match);
        const unsigned char acl[]={2,1,0,3,0,7,8,9};
        enqueue(acl,sizeof(acl));
        assert(pearl_bt_rx(event,sizeof(event),100)==sizeof(acl)&&!memcmp(event,acl,sizeof(acl)));
        assert(pearl_bt_rx(event,sizeof(event),0)==0);
        result=pearl_bt_close();
        if(is("live-close-fault")||is("live-off-timeout")){
            assert(result==-1&&r.live&&!r.restored);
            assert(pearl_bt_tx(reset,sizeof(reset))==-1);
            if(is("live-close-fault"))assert(bgf_on&&r.failed_address==0x1100c064);
            return 0;
        }
        assert(!r.live);
    }
    if(is("wrong-firmware-size")||is("wfsys-active")||is("snapshot-fault")){assert(result==-1&&!writes);return 0;}
    if(is("owner-loss")||is("off-timeout")||is("remap-readback")){assert(result==-1&&!r.restored);return 0;}
    if(is("btif-restore-fault")){assert(result==-1&&!r.restored&&bgf_on&&r.failed_address==0x1100c064);return 0;}
    assert(!result && r.restored && !bgf_on && !held);
    int success=is("success")||is("rc-mode")||is("off-isolation")||is("factory-mac")||options.retain;assert((r.error==0)==success);
    if(success){assert(r.wmt&&r.wmt_off&&function_off==1&&r.reset&&r.version&&r.ble_reports==1&&r.manufacturer==70&&r.subversion==0x1234);assert(version_replies==1&&firmware_checks==1);}
    if(is("bad-wmt-off")||is("wmt-off-timeout"))assert(r.error==-6&&!r.wmt_off&&r.restored);
    if(is("factory-mac")||options.retain)assert(r.address_set&&r.address_match&&!memcmp(r.address,factory,6));
    if(is("factory-set-error")||is("factory-mismatch"))assert(r.error==-8&&!r.address_match);
    if(is("bad-wmt"))assert(!r.wmt&&!r.reset&&!r.version);
    if(is("hci-status")||is("wrong-opcode"))assert(r.wmt&&!r.reset&&!r.version);
    assert(!memcmp(sr,original_sr,sizeof(sr))&&rf_value==rf_initial);
    for(unsigned i=0;i<original_nregs;++i)assert(*reg(original_regs[i].a)==original_regs[i].v);
    printf("PASS BT %s stage=%u error=%d restored=%u HCI=%u BLE=%u\n",scenario,r.stage,r.error,r.restored,r.version,r.ble_reports);
}
