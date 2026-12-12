/* SPDX-License-Identifier: MIT */
/* Register contract: MT6895 mt6895_pos{,_gen}.c/CODA and gen4m soc7_0.c.
 * CONN_BUS_CR is1804b000, not the different ON-domain bus at1800e000. */
#include <lk/pearl_wifi_rom.h>
#define CPU_RESET 0x18000120U
struct saved {lk_u32 address,value,mask;};
struct probe {const struct pearl_wifi_rom_io *io;struct saved saved[20];unsigned count;};
static int read_reg(struct probe *p,lk_u32 a,lk_u32 *v)
{return p->io->ready(p->io->context)&&!p->io->read(p->io->context,a,v)&&*v!=0xffffffffU;}
static int write_reg(struct probe *p,lk_u32 a,lk_u32 v)
{return p->io->ready(p->io->context)&&!p->io->write(p->io->context,a,v);}
static int patch(struct probe *p,lk_u32 a,lk_u32 mask,lk_u32 wanted)
{
    lk_u32 old,actual;
    if(p->count>=20||!read_reg(p,a,&old))return 0;
    p->saved[p->count++]=(struct saved){a,old,mask};
    return write_reg(p,a,(old&~mask)|(wanted&mask))&&read_reg(p,a,&actual)&&
        (actual&mask)==(wanted&mask);
}
static int checkpoint(struct probe *p,const char *phase)
{return !p->io->checkpoint(p->io->context,phase);}
int pearl_wifi_rom_probe(const struct pearl_wifi_rom_io *io,lk_u64 emi,
                         struct pearl_wifi_rom_result *r)
{
    if(!r)return 0;
    *r=(struct pearl_wifi_rom_result){0};
    if(!io||!io->ready||!io->read||!io->write||!io->delay_us||!io->checkpoint||
       !emi||(emi&0xffffU)||emi>>36)return 0;
    struct probe p={.io=io};lk_u32 reset,efuse;int extension_ok=1;
    if(!read_reg(&p,CPU_RESET,&reset)||(reset&1)||!checkpoint(&p,"before-digital-init"))return 0;
    /* Only the MCU, WLAN peripheral and SCP windows used by the ROM.
     * MD/GPS/BT mappings are not reprogrammed. EMI comes from W4 ownership,
     * never from a compiled physical address. Preserve upper remap bits. */
    if(!patch(&p,0x1804b354U,0xfffffU,(lk_u32)(emi>>16))||
       !read_reg(&p,0x1804b354U,&r->emi_remap)||
       !patch(&p,0x1804b364U,0xfffffU,0x1000)||
       !patch(&p,0x1804b370U,0xfffffU,0x1c60)||
       !patch(&p,0x1804b070U,0xffffffffU,0x04000000)||
       !patch(&p,0x1804b074U,0xffffffffU,0x43ffffff)||
       !patch(&p,0x18000050U,0xffffffffU,0)||
       !patch(&p,0x18000054U,0xffffffffU,3)||
       !patch(&p,0x18000070U,0xffffffffU,0)||
       !patch(&p,0x18000074U,0xffffffffU,1))goto cleanup;
    /* Exclusive CONN lifetime: Android clears the complete 20KiB SYSRAM.
     * When BGF is already live (RGU+0x20 bit 7), preserve BT's CMDBT image
     * and shared A-die/radio state instead of wiping SYSRAM underneath it.
     * Copy only the real D-die efuse; do not fabricate A-die calibration.
     * Build mode 3 and 26MHz co-clock 1 match the captured original Android. */
    lk_u32 bgf_power=0,radio=0;
    if(!read_reg(&p,0x18000020U,&bgf_power))goto cleanup;
    if(!(bgf_power&128U)){
        for(lk_u32 a=0x18050000U;a<0x18055000U;a+=4)
            if(!write_reg(&p,a,0))goto cleanup;
    }else if(!read_reg(&p,0x18053834U,&radio)||!write_reg(&p,0x18053834U,radio|(1U<<3)))goto cleanup;
    if(!read_reg(&p,0x18011020U,&efuse)||!write_reg(&p,0x18053820U,efuse)||
       !write_reg(&p,0x18053838U,3)||!write_reg(&p,0x1805383cU,1))goto cleanup;
    /* SOC7 WMMCU bus timeout defaults, before releasing reset. */
    if(!patch(&p,0x184f0440U,0x900000ffU,0x90000003U)||
       !patch(&p,0x18400120U,0xffffffffU,0x810f0000U)||
       !patch(&p,0x18500000U,0xffff021cU,0x04f50008U))goto cleanup;
    lk_u32 v;
    if(!read_reg(&p,0x18500000U,&v)||!write_reg(&p,0x18500000U,v|0x200)||
       !write_reg(&p,0x18500000U,v&~0x200U)||
       !patch(&p,0x1850000cU,0x100,0x100)||
       !read_reg(&p,0x18500000U,&v)||!write_reg(&p,0x18500000U,v|0x1c)||
       !patch(&p,0x18060b00U,1,1)||!patch(&p,0x18060b04U,0x1f,0xc)||
       !read_reg(&p,CPU_RESET,&v)||(v&1)||!checkpoint(&p,"before-cpu-release"))goto cleanup;
    /* Mark attempted release before the write: a failed posted write is
     * uncertain too. Always reassert/read back reset before restoring maps. */
    r->released=1;
    if(!write_reg(&p,CPU_RESET,v|1)||!read_reg(&p,CPU_RESET,&v)||!(v&1)||
       !checkpoint(&p,"cpu-released"))goto cleanup;
    for(r->polls=0;r->polls<1001;++r->polls){
        if(!read_reg(&p,0x18060b10U,&r->mailbox))goto cleanup;
        if(r->mailbox==0x1d1e){r->ready=1;break;}
        io->delay_us(io->context,1000);
    }
    if(!read_reg(&p,0x184c1604U,&r->rom_index)){r->ready=0;goto cleanup;}
    if(!checkpoint(&p,r->ready?"rom-idle":"rom-timeout"))r->ready=0;
    if(r->ready&&io->on_idle){
        r->extension_called=1;r->extension_status=io->on_idle(io->context);
        if(r->extension_status==-2)return -1; /* Uncertain handoff: no force-off. */
        extension_ok=r->extension_status==0;
    }
    /* Persistent driver handoff: the firmware owner keeps running and the
     * remap/WMMCU wiring above stays programmed.  Never restore here. */
    if(io->retain&&r->ready&&extension_ok){
        if(!checkpoint(&p,"rom-live-retained"))return 0;
        return 1;
    }
cleanup:
    if(!read_reg(&p,CPU_RESET,&reset))return -1;
    if((reset&1)&&(!write_reg(&p,CPU_RESET,reset&~1U)||
       !read_reg(&p,CPU_RESET,&reset)||(reset&1)))return -1;
    r->reset_restored=1;
    /* Reverse order restores debug registers before their remap window.
     * SYSRAM belongs to this powered lifetime and is discarded on shutdown. */
    while(p.count){
        const struct saved *s=&p.saved[--p.count];lk_u32 v,actual;
        if(!read_reg(&p,s->address,&v)||
           !write_reg(&p,s->address,(v&~s->mask)|(s->value&s->mask))||
           !read_reg(&p,s->address,&actual)||(actual&s->mask)!=(s->value&s->mask))return -1;
    }
    r->config_restored=1;
    if(!checkpoint(&p,"reset-and-config-restored"))return 0;
    return r->ready&&extension_ok?1:0;
}
