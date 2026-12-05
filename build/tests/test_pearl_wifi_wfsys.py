#!/usr/bin/env python3
"""Exercise the actual WFSYS power/ID/reset/protection path and failure retention."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_wifi_identify import harness as identify_harness
from test_pearl_wifi_power import ROOT

MODEL = r'''
static uint32_t rgu[1024],cfg_on[1024],ckgen[1024],host[1024],sleep_regs[1024],wf_cfg[1024];
static uint32_t ckgen_alias[1024];
static unsigned wf_maps,wf_reads,wf_on,wf_off,coex_writes;
static unsigned wf_runtime_reads_only;
static int wf_requested,wf_ever_on;
static uint32_t initial_coex0=0x80400040,initial_coex1=0x80804040;
static vm_offset_t wf_map(vm_offset_t pa){
    assert(ever_on&&!closing);
    if(pa==0x18000000)return is("wf_map_rgu")?0:(uintptr_t)rgu;
    if(pa==0x18001000)return is("wf_map_on")?0:(uintptr_t)cfg_on;
    /* XNU io_map allocates a fresh VA, even for an already mapped PA.
     * Both aliases still access the same physical clock registers. */
    if(pa==0x18012000)return is("wf_map_clk")?0:
        is("wf_pos3_remap")?(uintptr_t)ckgen_alias:(uintptr_t)ckgen;
    if(pa==0x18060000)return is("wf_map_host")?0:(uintptr_t)host;
    assert(pa==0x184c3000||pa==0x184b0000);
    assert((rgu[0x10/4]&128)&&(host[0xa10/4]&(1U<<30)));
    assert(!(rgu[0x120/4]&1)&&!(cfg_on[0x444/4]&0xa0000000U));
    ++wf_maps;
    if(pa==0x184c3000)return is("wf_map_sleep")?0:(uintptr_t)sleep_regs;
    assert(!(sleep_regs[0xc/4]&((1U<<23)|(1U<<21))));
    return is("wf_map_cfg")?0:(uintptr_t)wf_cfg;
}
static uint32_t wf_read(vm_offset_t base,unsigned off){
    if(base==(uintptr_t)ckgen_alias)base=(uintptr_t)ckgen;
    if(wf_runtime_reads_only){
        assert(base!=(uintptr_t)rgu);
        assert(base!=(uintptr_t)cfg_on||off!=0x444);
    }
    if(base==(uintptr_t)wf_cfg){
        assert(off==0x10&&!(rgu[0x120/4]&1));
        assert((host[0xa10/4]&(1U<<30))&&!(cfg_on[0x444/4]&0xa0000000U));
        ++wf_reads;
        if(is("wf_ip_delayed")&&wf_reads<3)return 0;
    }
    return *(volatile uint32_t *)(base+off);
}
static void wf_tick(void){
    for(unsigned i=0;i<2;++i){
        unsigned bank=i?0x70:0x60;
        for(unsigned alias=4;alias<=8;alias+=4){
            ckgen[(bank+alias)/4]|=ckgen_alias[(bank+alias)/4];
            ckgen_alias[(bank+alias)/4]=0;
        }
    }
    for(unsigned i=0;i<2;++i){
        unsigned bank=i?0x70:0x60;
        if(ckgen[(bank+4)/4]){
            assert(ckgen[(bank+4)/4]==(i?0x101U:0x01010101U));
            if(!is("wf_clock_fail"))ckgen[bank/4]|=ckgen[(bank+4)/4];
            ckgen[(bank+4)/4]=0;++coex_writes;
        }
        if(ckgen[(bank+8)/4]){
            ckgen[bank/4]&=~ckgen[(bank+8)/4];ckgen[(bank+8)/4]=0;
            if(is("wf_clock_restore_fail"))ckgen[bank/4]^=1;
        }
    }
    if(rgu[0x10/4]!=UINT32_MAX&&(rgu[0x10/4]>>16)){
        assert(rgu[0x10/4]>>16==0x5746);rgu[0x10/4]&=0xffff;
        assert(!(rgu[0x120/4]&1));
        if(rgu[0x10/4]&128){++wf_on;wf_requested=1;}
        else {assert((cfg_on[0x444/4]&0xa2000000U)==0xa2000000U);++wf_off;wf_requested=0;}
    }
    if(wf_requested&&!is("wf_on_timeout")){host[0xa10/4]|=1U<<30;wf_ever_on=1;}
    if(!wf_requested&&!is("wf_off_timeout"))host[0xa10/4]&=~(1U<<30);
    if(wf_requested){
        if(!(cfg_on[0x440/4]&1)&&!is("wf_release_timeout"))cfg_on[0x444/4]&=~0xa2000000U;
        if((cfg_on[0x440/4]&1)&&!is("wf_protect_timeout"))cfg_on[0x444/4]|=0xa2000000U;
    }else cfg_on[0x444/4]|=0xa2000000U;
    if(is("wf_power_lost")&&wf_ever_on)spm[0xe04/4]=0x12;
}
int main(int argc,char **argv){
    assert(argc==2);scenario=argv[1];spm[0]=1;spm[0xe04/4]=0x12;spm[0xebc/4]=0x1112;top[0x150/4]=0x01020101;
    infra[0xc9c/4]=0xe000fffe;infra[0xc5c/4]=0xfbf81080;infra[0xc4c/4]=0xefff1900;
    cfg_regs[0]=0x02050100;
    cfg_on[0x440/4]=0x81;cfg_on[0x444/4]=0xa2000000U;
    rgu[0x10/4]=0x12;rgu[0x120/4]=0x20;
    ckgen[0x60/4]=initial_coex0;ckgen[0x70/4]=initial_coex1;
    if(is("wf_pos3_clocks")||is("wf_pos3_remap")||is("wf_unowned_all_ones")||is("wf_bad_pos3_coex1")){
        wifi_pos3_clocks_owned=!is("wf_unowned_all_ones");
        wifi_pos3_clocks_base=wifi_pos3_clocks_owned?(uintptr_t)ckgen:0;
        initial_coex0=UINT32_MAX;initial_coex1=is("wf_bad_pos3_coex1")?UINT32_MAX:0x0000ffff;
        ckgen[0x60/4]=initial_coex0;ckgen[0x70/4]=initial_coex1;
    }
    wf_cfg[0x10/4]=is("wf_wrong_ip")?0x02050100:is("wf_ip_invalid")?UINT32_MAX:0x02040100;
    if(is("wf_owned")){rgu[0x10/4]|=128;host[0xa10/4]|=1U<<30;}
    if(is("wf_cpu_running"))rgu[0x120/4]|=1;
    if(is("wf_unprotected"))cfg_on[0x440/4]&=~1U;
    if(is("wf_override"))cfg_on[0x440/4]|=2;
    if(is("wf_recorded_xaga52")){
        rgu[0x10/4]=0x52;rgu[0x120/4]=0;cfg_on[0x440/4]=0;host[0xa10/4]=0x0209f600;
        cfg_on[0x444/4]=0;initial_coex0=initial_coex1=0;ckgen[0x60/4]=ckgen[0x70/4]=0;
    }
    if(is("wf_invalid"))rgu[0x10/4]=UINT32_MAX;
    if(is("wf_dma_tx_stuck"))sleep_regs[0xc/4]|=1U<<23;
    if(is("wf_dma_rx_stuck"))sleep_regs[0xc/4]|=1U<<21;
    pearl_wifi_power_probe();pearl_wifi_power_probe();
    int success=is("wf_success")||is("wf_ip_delayed")||is("wf_unprotected")||is("wf_recorded_xaga52")||is("wf_pos3_clocks")||is("wf_pos3_remap");
    int retained=is("wf_off_timeout")||is("wf_protect_timeout")||is("wf_clock_restore_fail")||is("wf_power_lost");
    if(success){assert(strstr(text,"WFSYS IP=02040100")&&strstr(text,"W3 result=1; CONN off/protected"));assert(wf_maps==2&&wf_reads>0&&wf_on==1&&wf_off==1);}
    else if(retained){assert(strstr(text,"W3 result=-1"));if(!is("wf_power_lost"))assert(!off);assert(!strstr(text,"W1 restored"));}
    else {assert(strstr(text,"W3 result=0; CONN off/protected"));}
    if(!retained){
        assert(spm[0xe04/4]==0x12&&spm[0]==1&&top[0x150/4]==0x01020101);
        assert(ckgen[0x60/4]==initial_coex0&&ckgen[0x70/4]==initial_coex1);
    }
    if(is("wf_owned")||is("wf_cpu_running")||is("wf_override")||is("wf_invalid")||!strncmp(scenario,"wf_map_",7)&&wf_maps==0)assert(!wf_on);
    if(is("wf_on_timeout")||is("wf_release_timeout")||is("wf_clock_fail"))assert(!wf_maps&&!wf_reads);
    if(is("wf_dma_tx_stuck")||is("wf_dma_rx_stuck")||is("wf_map_sleep"))assert(!wf_reads);
    if(is("wf_unowned_all_ones")||is("wf_bad_pos3_coex1"))assert(!wf_on&&!wf_maps);
    return 0;
}
'''


def harness(source):
    h=identify_harness(source)
    h=h[:h.index('int main(int argc,char **argv)')]
    h=h.replace('static uint32_t checked_read(vm_offset_t,unsigned);','static uint32_t wf_read(vm_offset_t,unsigned);\nstatic uint32_t checked_read(vm_offset_t,unsigned);')
    h=h.replace('static uint32_t debug_regs[1024],cfg_regs[1024];','static void wf_tick(void);\nstatic vm_offset_t wf_map(vm_offset_t);\nstatic uint32_t debug_regs[1024],cfg_regs[1024];')
    h=h.replace('*(int *)v=3;','*(int *)v=4;')
    h=h.replace('assert(pa==0x18011000&&','if(pa!=0x18011000)return wf_map(pa);\n    assert(pa==0x18011000&&')
    h=h.replace('static void conn_tick(void){','static void conn_tick(void){\n    wf_tick();')
    # All production reads go through the original AO/CONN checks first.
    h=h.replace('return *(volatile uint32_t *)(base+off);','return wf_read(base,off);')
    return h+MODEL


class WfsysTests(unittest.TestCase):
    def test_live_cpu_owner_and_ordered_shutdown(self):
        src=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        src='\n'.join(l for l in src.splitlines() if not l.startswith('#include'))
        src=src.replace('return *(volatile uint32_t *)(base+off);','return checked_read(base,off);')
        src=src.replace('uint32_t value=*(volatile uint32_t *)(base+off);','uint32_t value=checked_read(base,off);')
        model=harness(src)
        # Staging validates WFSYS identity; runtime readiness avoids deep reads.
        model=model.replace('assert(off==0x10&&!(rgu[0x120/4]&1));','assert(off==0x10);')
        model=model.replace(
            'int pearl_wifi_start_rom_live(void *arg,int (*ready)(void *)){return pearl_wifi_start_rom(arg,ready);}',
            '''static void *retained_owner;
static int (*retained_ready)(void *);
int pearl_wifi_start_rom_live(void *arg,int (*ready)(void *)){
    retained_owner=arg;retained_ready=ready;
    assert(ready(arg));
    assert(arg==&live_gate&&live_gate.p==&live_power);
    if(is("wf_live_rom_rejected"))return 0;
    wifi_write(live_gate.rgu,0x120,wifi_read(live_gate.rgu,0x120)|1);
    assert(ready(arg));return 1;
}''')
        model=model[:model.index('    pearl_wifi_power_probe();pearl_wifi_power_probe();')]+r'''
    spm[0xebc/4]|=0xc0000000U;
    int error=pearl_wifi_power_begin_live();
    if(is("wf_live_rom_rejected")){
        assert(error==-1&&!live_active&&off==1&&wf_off==1);
        assert(spm[0xe04/4]==0x12&&!(rgu[0x120/4]&1));
        return 0;
    }
    assert(error==0&&live_active&&on==1&&!off&&wf_on==1&&!wf_off);
    assert(spm[0xe04/4]==0xc000000dU&&(rgu[0x120/4]&1));
    assert(retained_owner==&live_gate&&live_gate.p==&live_power);
    /* This call happens after wifi_power_run's stack frame has returned. */
    assert(retained_ready(retained_owner));
    unsigned reads_before=wf_reads;
    uint32_t saved_ip=wf_cfg[0x10/4];
    wf_cfg[0x10/4]=UINT32_MAX;sleep_regs[0xc/4]|=(1U<<23)|(1U<<21);
    cfg_on[0x444/4]=0xa0000000U;
    assert(!wifi_stage_ready(retained_owner));
    /* Both reset and sleep-protection status have stalled before HIF wake. */
    wf_runtime_reads_only=1;
    assert(retained_ready(retained_owner)&&wf_reads==reads_before);
    wf_runtime_reads_only=0;
    cfg_on[0x444/4]=0;
    wf_cfg[0x10/4]=saved_ip;sleep_regs[0xc/4]=0;
    error=pearl_wifi_power_end_live();
    if(is("wf_live_success")){
        assert(error==0&&!live_active&&off==1&&wf_off==1);
        assert(spm[0xe04/4]==0x12&&!(rgu[0x120/4]&1));
        assert(ckgen[0x60/4]==initial_coex0&&ckgen[0x70/4]==initial_coex1);
        assert(spm[0xebc/4]==0xc0001112U);
        assert(pearl_wifi_power_end_live()==0);
    }else {
        assert(error==-1&&live_active&&!off);
        assert(spm[0xe04/4]==0xc000000dU);
        assert(strstr(text,"live cleanup uncertain; CONN retained"));
    }
    return 0;
}
'''
        cases=['wf_live_success','wf_live_rom_rejected','wf_protect_timeout',
               'wf_off_timeout','wf_clock_restore_fail','cleanup_protect_timeout']
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'live.c').write_text(model)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-Wno-misleading-indentation','-Wno-parentheses','-fsanitize=address,undefined','-g',
                            str(p/'live.c'),'-o',str(p/'live')],check=True)
            for case in cases:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'live'),case],capture_output=True,text=True,timeout=10)
                    self.assertEqual(r.returncode,0,r.stdout+r.stderr)

    def test_power_id_reset_and_retention(self):
        src=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        src='\n'.join(l for l in src.splitlines() if not l.startswith('#include'))
        src=src.replace('return *(volatile uint32_t *)(base+off);','return checked_read(base,off);')
        src=src.replace('uint32_t value=*(volatile uint32_t *)(base+off);','uint32_t value=checked_read(base,off);')
        cases=['wf_success','wf_recorded_xaga52','wf_pos3_clocks','wf_pos3_remap','wf_unowned_all_ones','wf_bad_pos3_coex1','wf_override','wf_ip_delayed','wf_wrong_ip','wf_ip_invalid','wf_owned','wf_cpu_running','wf_unprotected','wf_invalid',
               'wf_map_rgu','wf_map_on','wf_map_clk','wf_map_host','wf_map_sleep','wf_map_cfg','wf_clock_fail','wf_on_timeout',
               'wf_release_timeout','wf_dma_tx_stuck','wf_dma_rx_stuck','wf_protect_timeout','wf_off_timeout','wf_clock_restore_fail','wf_power_lost']
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'wf.c').write_text(harness(src))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-Wno-parentheses','-fsanitize=address,undefined','-g',str(p/'wf.c'),'-o',str(p/'wf')],check=True)
            for case in cases:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'wf'),case],capture_output=True,text=True,timeout=10)
                    self.assertEqual(r.returncode,0,r.stdout+r.stderr)


if __name__=='__main__':unittest.main()
