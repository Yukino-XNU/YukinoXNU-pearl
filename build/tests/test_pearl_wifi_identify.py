#!/usr/bin/env python3
"""Exercise actual W2 power/clock/IP gates and cleanup, including failed reads."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_pearl_wifi_power import HARNESS, ROOT

EXT = r'''
static uint32_t debug_regs[1024],cfg_regs[1024];
static unsigned debug_maps,config_maps,detectors,ip_reads,conn_reads;
static uint32_t checked_read(vm_offset_t base,unsigned off){
    if(base==(uintptr_t)debug_regs||base==(uintptr_t)cfg_regs){
        ++conn_reads;
        assert((spm[0xe04/4]&0xc000001fU)==0xc000000dU);
        assert(!(infra[0xc9c/4]&1)&&!(infra[0xc5c/4]&(1U<<12)));
        if(base==(uintptr_t)cfg_regs){
            assert((debug_regs[0]&6)==6&&!(debug_regs[0x400/4]&7));
            ++ip_reads;assert(off==0);
            if(is("ip_delayed")&&ip_reads<3)return 0;
        }
    }
    return *(volatile uint32_t *)(base+off);
}
static vm_offset_t conn_map(vm_offset_t pa,vm_size_t n){
    assert(n==4096);
    assert((spm[0xe04/4]&0xc000001fU)==0xc000000dU);
    assert(!(infra[0xc9c/4]&1)&&!(infra[0xc5c/4]&(1U<<12)));
    assert((top[0x150/4]&15)==1);
    if(pa==0x18023000){++debug_maps;return is("map_debug")?0:(uintptr_t)debug_regs;}
    /* Physical contract from MT6895 CODA conn_cfg.h, IP_VERSION comment.
     * Reject RGU_ON (0x18000000), which returned 0x72 on xaga50 hardware.
     */
    assert(pa==0x18011000&&(debug_regs[0]&6)==6&&!(debug_regs[0x400/4]&7));
    ++config_maps;return is("map_cfg")?0:(uintptr_t)cfg_regs;
}
static void conn_tick(void){
    if(debug_maps&&debug_regs[0]!=UINT32_MAX&&(debug_regs[0]&1)){
        ++detectors;assert(ever_on&&!closing);debug_regs[0]&=~1U;
        if(!is("bus_clock_missing")&&!is("clocks_missing"))debug_regs[0]|=2;
        if(!is("osc_missing")&&!is("clocks_missing"))debug_regs[0]|=4;
        if(is("power_lost_before_ip"))spm[0xe04/4]=0x12;
        if(is("protect_changed_before_ip"))infra[0xc9c/4]|=1;
    }
}
int main(int argc,char **argv){
    assert(argc==2);scenario=argv[1];spm[0]=1;spm[0xe04/4]=0x12;spm[0xebc/4]=0x1112;
    top[0x150/4]=0x01020101;
    infra[0xc90/4]=0;infra[0xc9c/4]=0xe000fffe;
    infra[0xc50/4]=0;infra[0xc5c/4]=0xfbf81080;
    infra[0xc40/4]=0;infra[0xc4c/4]=0xefff1900;
    cfg_regs[0]=is("wrong_ip")?0x12345678:is("ip_all_ones")?UINT32_MAX:0x02050100;
    if(is("debug_all_ones"))debug_regs[0]=UINT32_MAX;
    if(is("bus_irq"))debug_regs[0x400/4]=1;
    if(is("irq_all_ones"))debug_regs[0x400/4]=UINT32_MAX;
    pearl_wifi_power_probe();pearl_wifi_power_probe();
    int success=is("success")||is("ip_delayed");
    int retained=is("cleanup_protect_timeout")||is("off_timeout");
    if(success){assert(strstr(text,"W2 identify=1")&&strstr(text,"W2 result=1"));assert(config_maps==1&&ip_reads>0);}
    else if(retained){assert(strstr(text,"W1 result=-1"));}
    else assert(strstr(text,"W2 result=0")||strstr(text,"initial power ownership gate rejected"));
    if(!retained){assert(spm[0xe04/4]==0x12&&spm[0]==1&&top[0x150/4]==0x01020101);
        assert((infra[0xc9c/4]&3)==3&&(infra[0xc5c/4]&(1U<<12))&&(infra[0xc4c/4]&(1U<<8)));}
    if(is("clocks_missing")||is("bus_clock_missing")||is("osc_missing")||is("debug_all_ones")||is("bus_irq")||is("irq_all_ones")||is("map_debug")||is("power_lost_before_ip")||is("protect_changed_before_ip"))assert(!config_maps&&!ip_reads);
    if(is("primary_timeout")||is("secondary_timeout")||is("clock_timeout")||is("release_infra1_timeout"))assert(!debug_maps&&!config_maps&&!conn_reads);
    return 0;
}
'''


def harness(source):
    h = HARNESS[:HARNESS.index('int main(')]
    h = h.replace('ACTUAL_SOURCE', 'static uint32_t checked_read(vm_offset_t,unsigned);\n'+source)
    h = h.replace('*(int *)v=is("disabled")?1:2;', '*(int *)v=3;')
    h = h.replace('static char text[12000];', 'static void conn_tick(void);\nstatic vm_offset_t conn_map(vm_offset_t,vm_size_t);\nstatic char text[12000];')
    h = h.replace('assert(pa==0x10000000);return', 'if(pa!=0x10000000)return conn_map(pa,n);\n    assert(pa==0x10000000);return')
    h = h.replace('static void model_tick(void){', 'static void model_tick(void){\n    conn_tick();')
    return h+EXT


class IdentifyTests(unittest.TestCase):
    def test_clock_ip_gates_and_restoration(self):
        source = (ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        source = '\n'.join(l for l in source.splitlines() if not l.startswith('#include'))
        source = source.replace('return *(volatile uint32_t *)(base+off);', 'return checked_read(base,off);')
        source = source.replace('uint32_t value=*(volatile uint32_t *)(base+off);', 'uint32_t value=checked_read(base,off);')
        cases = ['success','ip_delayed','wrong_ip','ip_all_ones','bus_clock_missing','osc_missing',
                 'clocks_missing','debug_all_ones','bus_irq','irq_all_ones','map_debug','map_cfg',
                 'power_lost_before_ip','protect_changed_before_ip','primary_timeout','secondary_timeout',
                 'clock_timeout','release_infra1_timeout','cleanup_protect_timeout','off_timeout']
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'identify.c').write_text(harness(source))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-Wno-misleading-indentation','-fsanitize=address,undefined','-g',
                            str(p/'identify.c'),'-o',str(p/'identify')],check=True)
            for case in cases:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'identify'),case],capture_output=True,text=True,timeout=10)
                    self.assertEqual(r.returncode,0,r.stdout+r.stderr)


if __name__ == '__main__': unittest.main()
