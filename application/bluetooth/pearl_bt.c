/* SPDX-License-Identifier: MIT
 * Bounded MT6637 bring-up using the stock MT6895 BGF/BTIF register contract.
 * Transaction order and CMDBT image cross-checked with hakios-xaga 23cee09c.
 * Copyright (c) 2026 the HakiOS authors (CMDBT reference); see accompanying
 * LICENSES/hakios-xaga-LICENSE. No Apple controller is fabricated.
 */
#include <lk/pearl_bluetooth.h>
#include <string.h>
#include "pearl_bt_cmdbt.h"
#define RGU 0x18000000U
#define CFG 0x18001000U
#define WT 0x18003000U
#define CC 0x18011000U
#define HOST 0x18060000U
#define SR 0x18050000U
#define RF 0x18042000U
#define SEM 0x18070000U
#define BTIF 0x1100c000U
#define EMI 0x8e500000U
struct saved {lk_u32 a,v,mask;};
struct bt_context {
    const struct pearl_bt_io *io;struct pearl_bt_report *r;
    struct saved save[40];unsigned count,cmdbt_saved,bgf_changed,xo_changed,xo_saved,rf_held;
    unsigned transport_base,transport_saved;
    unsigned active;
    const struct pearl_bt_options *options;
    lk_u32 old_code[1024],old_xo,old_power_status;
};
static struct bt_context state;
static int rd(struct bt_context *c,lk_u32 a,lk_u32 *v)
{
    if(!c->io->ready(c->io->context)||c->io->read(c->io->context,a,v)){
        c->r->failed_address=a;return -1;
    }
    return 0;
}
static int wr(struct bt_context *c,lk_u32 a,lk_u32 v)
{
    if(!c->io->ready(c->io->context)||c->io->write(c->io->context,a,v)){
        c->r->failed_address=a;return -1;
    }
    return 0;
}
static void pause(struct bt_context *c,unsigned us){c->io->delay(c->io->context,us);}
static int rmw(struct bt_context *c,lk_u32 a,lk_u32 mask,lk_u32 value)
{lk_u32 v;if(rd(c,a,&v)||v==~0U)return -1;return wr(c,a,(v&~mask)|(value&mask));}
static int poll(struct bt_context *c,lk_u32 a,lk_u32 mask,lk_u32 want,unsigned ms)
{
    for(unsigned i=0;i<ms*2;++i){lk_u32 v;if(rd(c,a,&v)||v==~0U)return -1;c->r->failed_value=v;if((v&mask)==want)return 0;pause(c,500);}
    c->r->failed_address=a;return -1;
}
static void stage(struct bt_context *c,unsigned n,int error)
{c->r->stage=n;if(c->io->progress)c->io->progress(c->io->context,n,error);}
static int save(struct bt_context *c,lk_u32 a,lk_u32 mask)
{
    lk_u32 v;if(c->count==40||rd(c,a,&v)||v==~0U)return -1;
    c->save[c->count++]=(struct saved){a,v,mask};return 0;
}
static int restore_to(struct bt_context *c,unsigned base)
{
    while(c->count>base){struct saved *s=&c->save[c->count-1];lk_u32 v=0;
        if(rmw(c,s->a,s->mask,s->v)||rd(c,s->a,&v)||(v&s->mask)!=(s->v&s->mask)){
            c->r->failed_address=s->a;c->r->failed_value=v;return -1;}
        --c->count;
    }
    return 0;
}
static int spi_lock(struct bt_context *c)
{
    for(unsigned i=0;i<100;++i){lk_u32 v;if(rd(c,SEM+0x2030,&v)||v==~0U)return -1;
        if(v&1){c->rf_held=1;return 0;}pause(c,10);}
    return -1;
}
static int spi_unlock(struct bt_context *c)
{if(!c->rf_held)return 0;c->rf_held=0;return wr(c,SEM+0x2230,1);}
static int spi(struct bt_context *c,unsigned addr,lk_u32 *v,int write)
{
    if(poll(c,RF,1U<<5,0,5)||wr(c,RF+0x50,(write?0xa000:0xb000)|addr)||wr(c,RF+0x54,write?*v:0))return -1;
    pause(c,2);if(poll(c,RF,1U<<5,0,5))return -1;
    return write?0:rd(c,RF+0x58,v);
}
static int xo(struct bt_context *c,int enable)
{
    if(rmw(c,WT+0x120,1,1)||poll(c,WT+0x120,2,0,10)||spi_lock(c))return -1;
    int e=0;lk_u32 v=7;
    if(enable){e=spi(c,0xb18,&c->old_xo,0);if(!e){c->xo_saved=1;c->xo_changed=1;e=spi(c,0xb18,&v,1);}}
    else if(c->xo_changed&&c->xo_saved){v=c->old_xo;e=spi(c,0xb18,&v,1);if(!e)c->xo_changed=0;}
    if(spi_unlock(c))e=-1;
    if(rmw(c,WT+0x120,1,0)||poll(c,WT+0x120,3,0,10))e=-1;
    return e;
}
static int copy_firmware(struct bt_context *c,lk_u32 address,const unsigned char *p,unsigned n)
{
    if(!p||!n||(n&3))return -1;
    for(unsigned i=0;i<n;i+=4){lk_u32 v=p[i]|(lk_u32)p[i+1]<<8|(lk_u32)p[i+2]<<16|(lk_u32)p[i+3]<<24,r;
        if(wr(c,address+i,v)||rd(c,address+i,&r)||r!=v)return -1;
        if(!(i&4095U))pause(c,1);
    }
    c->r->fw_bytes+=n;return 0;
}
static int power_on(struct bt_context *c)
{
    if(rmw(c,HOST+0x1a8,1,1))return -1;
    pause(c,200);
    if(poll(c,CC,~0U,0x02050100,10)||poll(c,CFG+0x210,1U<<16,1U<<16,20)||rmw(c,RGU+0x124,1,0))return -1;
    lk_u32 v;if(rd(c,RGU+0x20,&v))return -1;
    c->bgf_changed=1;
    if(wr(c,RGU+0x20,0x42540080U|(v&~0xffff0080U))||poll(c,HOST+0xa10,3U<<18,1U<<18,50)||
       rmw(c,CFG+0x208,1,1)||poll(c,RGU+0x424,(1U<<24)|1,(1U<<24)|1,50))return -1;
    for(unsigned a=0;a<2;++a){unsigned ctl=CFG+(a?0x460:0x450),status=ctl+4;
        if(rmw(c,ctl,16,0)||poll(c,status,1U<<22,0,50)||rmw(c,ctl,1,0)||poll(c,status,1U<<23,0,50))return -1;}
    pause(c,420);
    if(rd(c,0x18812000,&c->r->bgf_ip)||c->r->bgf_ip!=0x02060000)return -1;
    stage(c,4,0);
    if(rmw(c,0x18800100,1U<<31,0)||wr(c,0x18800104,4)||rmw(c,0x18820284,0xf0000,0x80000)||
       rmw(c,0x18812100,4,4)||rmw(c,HOST+0xc04,0x3fffff,0x300001)||poll(c,HOST+0xc00,1U<<15,1U<<15,50))return -1;
    if(wr(c,HOST+0x34,1)||wr(c,HOST+0x3c,1)||rmw(c,RGU+0x124,1,1)||rmw(c,HOST+0xc04,0x3fffff,0))return -1;
    int idle=poll(c,0x1880016c,~0U,0x1d1e,500);
    (void)rd(c,0x1880016c,&c->r->mcu_idle);
    (void)wr(c,0x18023a04,0xc0010d2a);
    (void)rd(c,0x18023a00,&c->r->mcu_pc);
    if(idle)return -1;
    if(rmw(c,0x1803f014,3,3)||rmw(c,HOST+0x1a8,1,0))return -1;
    stage(c,5,0);return 0;
}
static int btif_write(struct bt_context *c,unsigned off,lk_u32 v)
{lk_u32 rb;return wr(c,BTIF+off,v)||rd(c,BTIF+off,&rb)?-1:0;}
static int receive(struct bt_context *c,unsigned char *p,unsigned cap,unsigned timeout)
{
    unsigned n=0,want=3,waited=0;
    while(n<want){lk_u32 lsr,v;if(rd(c,BTIF+0x14,&lsr)||lsr==~0U)return -1;
        if(!(lsr&1)){if(waited++>=timeout*10)return -3;pause(c,100);continue;}
        if(rd(c,BTIF,&v))return -1;
        if(!n&&v!=4){if(waited++>=timeout*10)return -4;continue;}
        p[n++]=(unsigned char)v;
        if(n==3){want=3+p[2];if(want>cap)return -4;}
    }
    return (int)n;
}
static int send(struct bt_context *c,const unsigned char *p,unsigned n)
{
    for(unsigned i=0;i<n;++i){
        int ready=0;for(unsigned j=0;j<500;++j){lk_u32 v;if(rd(c,BTIF+0x14,&v)||v==~0U)return -1;
            if(v&0x60){ready=1;break;}pause(c,100);}
        if(!ready||wr(c,BTIF,p[i]))return -1;
    }
    return 0;
}
static int hci(struct bt_context *c,unsigned opcode,const unsigned char *p,unsigned n,unsigned char *event,unsigned *used)
{
    unsigned char cmd[260]={1,(unsigned char)opcode,(unsigned char)(opcode>>8),(unsigned char)n};
    if(n>255)return -1;
    if(n)memcpy(cmd+4,p,n);
    if(send(c,cmd,n+4))return -1;
    for(unsigned i=0;i<4;++i){int got=receive(c,event,260,1000);if(got<0)return got;
        if(event[1]==14&&got>=7&&event[4]==(opcode&255)&&event[5]==(opcode>>8)){
            *used=(unsigned)got;return event[6]? -7:0;}
    }
    return -4;
}
static int function_off(struct bt_context *c)
{
    if(!c->r->wmt)return 0;
    const unsigned char off[]={1,0x6f,0xfc,6,1,6,2,0,0,0},ack[]={4,0xe4,5,2,6,1,0,0};
    unsigned char event[260];
    if(send(c,off,sizeof(off)))return -1;
    for(unsigned i=0;i<4;++i){
        int got=receive(c,event,sizeof(event),1000);
        if(got<0)return got;
        if(got==(int)sizeof(ack)&&!memcmp(event,ack,sizeof(ack))){
            c->r->wmt_off=1;return 0;
        }
    }
    return -1;
}
static int apply_address(struct bt_context *c)
{
    if(!c->options||!c->options->factory_mac)return 0;
    unsigned char wire[6],e[260];unsigned n=0;
    for(unsigned i=0;i<6;++i)wire[i]=c->options->factory_mac[5-i];
    c->r->address_match=0;
    if(hci(c,0xfc1a,wire,6,e,&n)||hci(c,0x1009,NULL,0,e,&n)||n!=13)return -8;
    c->r->address_set=1;
    for(unsigned i=0;i<6;++i)c->r->address[i]=e[12-i];
    if(memcmp(c->r->address,c->options->factory_mac,6))return -8;
    c->r->address_match=1;return 0;
}
static int transport(struct bt_context *c)
{
    if(rmw(c,0x1103603c,1U<<14,0))return -1;
    pause(c,50);
    lk_u32 v;if(rd(c,BTIF+0x4c,&v)||(v&3))return -1; /* No borrowed DMA. */
    c->transport_base=c->count;c->transport_saved=1;
    const unsigned offsets[]={0xc,0x6c,0x48,0x60,0x4c,4,0x64};
    for(unsigned i=0;i<sizeof(offsets)/sizeof(offsets[0]);++i)if(save(c,BTIF+offsets[i],~0U))return -1;
    if(btif_write(c,0xc,0)||btif_write(c,0x6c,1)||rmw(c,BTIF+0x48,1,0)||
       btif_write(c,8,2)||btif_write(c,8,0)||btif_write(c,8,4)||btif_write(c,8,0)||
       btif_write(c,0x60,0x18)||btif_write(c,0x4c,4)||btif_write(c,4,0))return -1;
    if(wr(c,HOST+0x30,2)||poll(c,HOST+0x30,4,0,20)||wr(c,HOST+0x34,1))return -1;
    if(btif_write(c,0x64,0))return -1;
    pause(c,160);
    if(btif_write(c,0x64,1))return -1;
    pause(c,500);
    for(unsigned i=0;i<64;++i){if(rd(c,BTIF+0x14,&v))return -1;if(!(v&1))break;if(rd(c,BTIF,&v))return -1;}
    const unsigned char on[]={1,0x6f,0xfc,6,1,6,2,0,0,1},ack[]={4,0xe4,5,2,6,1,0,0};
    unsigned char e[260];unsigned n=0;
    if(send(c,on,sizeof(on)))return -1;
    int got=receive(c,e,sizeof(e),3000);
    if(got!=(int)sizeof(ack)||memcmp(e,ack,sizeof(ack)))return -5;
    c->r->wmt=1;stage(c,6,0);
    if(hci(c,0xc03,NULL,0,e,&n))return -1;
    c->r->reset=1;
    if(hci(c,0x1001,NULL,0,e,&n)||n!=15)return -1;
    c->r->version=1;c->r->hci_version=e[7];c->r->manufacturer=e[11]|(unsigned)e[12]<<8;c->r->subversion=e[13]|(unsigned)e[14]<<8;
    stage(c,7,0);
    if(apply_address(c))return -8;
    /* Passive public-address LE scan. Reports are counted, never dumped. */
    unsigned char mask[8]={2},params[7]={0,0x10,0,0x10,0,0,0},enable[2]={1,0};
    if(hci(c,0x2001,mask,8,e,&n)||hci(c,0x200b,params,7,e,&n)||hci(c,0x200c,enable,2,e,&n))return -1;
    for(unsigned i=0;i<10;++i){got=receive(c,e,sizeof(e),100);if(got>=5&&e[1]==0x3e&&e[3]==2)c->r->ble_reports+=e[4];}
    enable[0]=0;if(hci(c,0x200c,enable,2,e,&n))return -1;
    stage(c,8,0);return 0;
}
static int power_off(struct bt_context *c)
{
    if(!c->bgf_changed)return 0;
    stage(c,12,0);
    if(rmw(c,HOST+0x1a8,1,1))return -1;
    pause(c,200);
    if(poll(c,CC,~0U,0x02050100,10)||poll(c,CFG+0x210,1U<<16,1U<<16,20))return -1;
    const unsigned ctls[]={0x460,0x450};
    for(unsigned i=0;i<2;++i){
        if(rmw(c,CFG+ctls[i],1,1)||poll(c,CFG+ctls[i]+4,1U<<23,1U<<23,50)||
           rmw(c,CFG+ctls[i],16,16)||poll(c,CFG+ctls[i]+4,1U<<22,1U<<22,50))return -1;
    }
    stage(c,13,0);
    if(rmw(c,CFG+0x208,1,0))return -1;
    lk_u32 v;if(rd(c,RGU+0x20,&v)||wr(c,RGU+0x20,0x42540000|(v&~0xffff0080U))||
       rmw(c,RGU+0x124,1,0))return -1;
    pause(c,1000);
    if(poll(c,HOST+0xa10,3U<<18,c->old_power_status&(3U<<18),50))return -1;
    stage(c,14,0);
    if(rmw(c,WT+0x128,1,0)||poll(c,WT+0x128,2,0,50))return -1;
    for(unsigned a=0x18071200;a<=0x18071260;a+=4)if(wr(c,a,1))return -1;
    stage(c,15,0);
    if(rmw(c,CC+0x118,1,1)||rmw(c,CC+0x118,1,0)||rmw(c,CC+0x118,2,2)||rmw(c,CC+0x118,14,0)||
       rmw(c,CC+0x118,32,32)||rmw(c,CC+0x118,32,0))return -1;
    c->bgf_changed=0;return 0;
}
static int cleanup(struct bt_context *c)
{
    struct pearl_bt_report *r=c->r;
    /* Reject further traffic immediately, but retain the parent's reference
     * until every borrowed register is restored. A failed close must not let
     * WiFi isolate CONN underneath a partially restored BTIF. */
    c->active=0;
    stage(c,10,0);
    if(function_off(c))r->error=-6;
    stage(c,11,0);
    if(c->transport_saved&&restore_to(c,c->transport_base))return -1;
    if(spi_unlock(c)||power_off(c))return -1;
    stage(c,16,0);
    if(c->xo_changed&&xo(c,0))return -1;
    stage(c,17,0);
    if(c->cmdbt_saved)for(unsigned i=0;i<1024;++i)if(wr(c,SR+4*i,c->old_code[i]))return -1;
    stage(c,18,0);
    if(restore_to(c,0))return -1;
    r->restored=1;r->live=0;stage(c,9,r->error);return 0;
}
int pearl_bt_run(const struct pearl_bt_io *io,const struct pearl_bt_firmware *fw,
                 const struct pearl_bt_options *options,struct pearl_bt_report *r)
{
    if(!io||!fw||!r||!io->ready||!io->read||!io->write||!io->delay||
       !fw->mcu||!fw->bt||fw->mcu_bytes!=147072||fw->bt_bytes!=599944)return -1;
    if(state.active)return -1;
    if(options&&options->factory_mac){
        unsigned any=0,all=255;
        for(unsigned i=0;i<6;++i){any|=options->factory_mac[i];all&=options->factory_mac[i];}
        if(!any||all==255||(options->factory_mac[0]&1))return -1;
    }
    if(options&&options->retain&&!options->factory_mac)return -1;
    struct bt_context *c=&state;memset(c,0,sizeof(*c));memset(r,0,sizeof(*r));c->io=io;c->r=r;c->options=options;
    lk_u32 v;if(rd(c,RGU+0x10,&v)||((v&128)&&!(options&&options->wifi_live))||
                 rd(c,RGU+0x20,&v)||(v&128))return -1;
    const struct {unsigned a,mask;} snapshots[]={
        /* Restore the borrowed force-on bit last, after all CONN accesses. */
        {HOST+0x1a8,1},{CC+0x50,0xfffff},{SR+0x3834,1},{CFG+0x200,0xf000},{CFG+0x300,0xffffff},
        {CFG+0x304,1U<<16},{CFG+0x340,0xc00000f1},{CFG+0x348,0x3000ff},
        {CFG+0x350,0x8000},{CFG+0x354,~0U},{CFG+0x360,0x8000},{CFG+0x364,~0U},
        {CFG+0x370,0x8000},{CFG+0x374,~0U},{CFG+0x380,0x8000},{CFG+0x384,~0U},
        {0x10001bf8,128},{0x1103603c,1U<<14},{CFG+0x450,17},{CFG+0x460,17},
        {HOST+0xc04,0x3fffff},{WT+0x120,1},{WT+0x128,1},
        {0x1804b354,0xfffff},{0x1804b368,0xfffff},{0x18023a04,~0U}};
    for(unsigned i=0;i<sizeof(snapshots)/sizeof(snapshots[0]);++i)if(save(c,snapshots[i].a,snapshots[i].mask))return -1;
    if(rd(c,HOST+0xa10,&c->old_power_status)||c->old_power_status==~0U)return -1;
    for(unsigned i=0;i<1024;++i)if(rd(c,SR+4*i,&c->old_code[i]))return -1;
    c->cmdbt_saved=1;stage(c,1,0);
    int error=-1;
    /* BGF precedes WiFi's ROM bootstrap, which normally sets this mapping. */
    if(rmw(c,0x1804b354,0xfffff,EMI>>16)||poll(c,0x1804b354,0xfffff,EMI>>16,5)||
       rmw(c,0x1804b368,0xfffff,0x1e00)||poll(c,0x1804b368,0xfffff,0x1e00,5))goto done;
    if(wr(c,CC+0x50,0x50200))goto done;
    for(unsigned i=0;i<1024;++i){if(wr(c,SR+4*i,pearl_bt_cmdbt[i])||rd(c,SR+4*i,&v)||v!=pearl_bt_cmdbt[i])goto done;}
    if(rmw(c,SR+0x3834,1,1)||xo(c,1))goto done;
    if(rmw(c,CFG+0x200,0xf000,0x1000)||rmw(c,CFG+0x300,0xffffff,0x80706)||rmw(c,CFG+0x304,1U<<16,0))goto done;
    if(rd(c,0x1c00d004,&v))goto done;
    if(v&1){
        for(unsigned i=0;i<4;++i)if(wr(c,CFG+0x354+i*16,0x2080706)||rmw(c,CFG+0x350+i*16,1U<<15,0))goto done;
        if(rmw(c,CFG+0x348,8,8))goto done;
        pause(c,30);
        if(rmw(c,CFG+0x348,0x100007,0x100007)||rmw(c,CFG+0x340,0x80000071,0x70)||
           rmw(c,CFG+0x340,1U<<30,1U<<30)||rmw(c,CFG+0x348,0x2000f0,0x2000c0))goto done;
    }else if(rmw(c,CFG+0x340,128,0))goto done;
    if(rmw(c,0x10001bf8,128,128))goto done;
    stage(c,2,0);
    if(copy_firmware(c,EMI,fw->mcu,fw->mcu_bytes))goto done;
    for(unsigned i=0;i<0x18000;i+=4)if(wr(c,EMI+0x43c00+i,0))goto done;
    if(copy_firmware(c,EMI+0x5bc00,fw->bt,fw->bt_bytes))goto done;
    stage(c,3,0);
    if(power_on(c))goto done;
    error=transport(c);
    if(error)goto done;
    if(options&&options->retain){
        c->active=1;r->live=1;r->error=0;return 1;
    }
    error=0;
done:
    r->error=error;if(error&&io->progress)io->progress(io->context,r->stage,error);
    /* Keep the BTIF/AP clocks and BGF powered until every borrowed transport
     * register has been restored. No BTIF access is allowed after isolation. */
    return cleanup(c);
}
int pearl_bt_diagnose(const struct pearl_bt_io *io,const struct pearl_bt_firmware *fw,struct pearl_bt_report *r)
{return pearl_bt_run(io,fw,NULL,r);}
int pearl_bt_close(void){return state.active?cleanup(&state):0;}
int pearl_bt_reapply_address(void){return state.active?apply_address(&state):-1;}
int pearl_bt_tx(const unsigned char *p,unsigned n)
{return state.active&&p&&n&&n<=4096?send(&state,p,n):-1;}
int pearl_bt_rx(unsigned char *p,unsigned cap,unsigned timeout)
{
    if(!state.active||!p||cap<5||timeout>1000)return -1;
    /* No wait when idle. Runtime H4 receives event and ACL frames. */
    lk_u32 lsr;if(rd(&state,BTIF+0x14,&lsr)||lsr==~0U)return -1;
    if(!(lsr&1))return 0;
    unsigned n=0,want=1,waited=0,header=0;
    while(n<want){
        lk_u32 v;
        if(rd(&state,BTIF+0x14,&lsr)||lsr==~0U)return -1;
        if(!(lsr&1)){if(waited++>=timeout*10)return -3;pause(&state,100);continue;}
        if(rd(&state,BTIF,&v))return -1;
        if(n>=cap)return -4;
        p[n++]=(unsigned char)v;
        if(n==1){header=p[0]==4?3:p[0]==2||p[0]==5?5:p[0]==3?4:0;if(!header)return -4;want=header;}
        if(n==header){
            unsigned body=p[0]==4?p[2]:p[0]==3?p[3]:p[3]|(unsigned)p[4]<<8;
            if(p[0]==5)body&=0x3fff;
            if(body>cap-header)return -4;
            want=header+body;
        }
    }
    return (int)n;
}
