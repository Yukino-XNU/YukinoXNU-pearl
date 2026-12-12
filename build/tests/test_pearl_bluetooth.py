#!/usr/bin/env python3
import os,subprocess,tempfile,unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
class BluetoothTests(unittest.TestCase):
    def test_live_reference_prevents_parent_poweroff(self):
        from test_pearl_wifi_power import HARNESS
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        source='\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
        model=HARNESS[:HARNESS.index('int main(int argc,char **argv)')]
        model+=r"""
int pearl_bluetooth_live_busy(void){return 1;}
int main(void){
    struct wifi_power p={.spm=(vm_offset_t)spm,.infra=(vm_offset_t)infra,
        .top=(vm_offset_t)top,.touched=1};
    scenario="success";live_active=1;
    assert(!wifi_power_cleanup(&p)&&!off);
    assert(pearl_wifi_power_end_live()==-1&&!off&&live_active==1);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'reference.c').write_text(model.replace('ACTUAL_SOURCE',source))
            subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-Wno-unused-function',
                '-Wno-misleading-indentation','-fsanitize=address,undefined','-g',str(p/'reference.c'),
                '-o',str(p/'reference')],check=True)
            subprocess.run([str(p/'reference')],check=True,timeout=5)

    def test_bounded_controller_and_failure_restoration(self):
        cases=('success','rc-mode','off-isolation','remap-readback','wrong-firmware-size','wfsys-active','snapshot-fault','owner-loss',
               'emi-corrupt','sema-timeout','conn-ready-timeout','wrong-bgf-ip','protection-timeout',
               'cmdbt-timeout','mcu-timeout','dma-busy','tx-timeout','bad-wmt','hci-status','wrong-opcode','off-timeout',
               'bad-wmt-off','wmt-off-timeout','btif-restore-fault',
               'factory-mac','factory-set-error','factory-mismatch','factory-invalid','live','live-wifi',
               'live-close-fault','live-off-timeout')
        with tempfile.TemporaryDirectory() as tmp:
            exe=Path(tmp)/'bt'
            subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g',
                '-I'+str(ROOT/'application/include'),str(ROOT/'application/bluetooth/pearl_bt.c'),
                str(ROOT/'build/tests/pearl_bluetooth_test.c'),'-o',str(exe)],check=True)
            for case in cases:
                with self.subTest(case=case):
                    p=subprocess.run([str(exe),case],capture_output=True,text=True,timeout=10,
                        env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})
                    self.assertEqual(p.returncode,0,p.stdout+p.stderr)

    def test_uncertain_bluetooth_shutdown_blocks_wifi_owner(self):
        from test_pearl_wifi_power import HARNESS
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        source='\n'.join(x for x in source.splitlines() if not x.startswith('#include'))
        for first,last,body in [
            ('static int wifi_adie_prep(', '/* SOC7 WFSYS digital power test',
             'static int wifi_adie_prep(struct wifi_power *p){assert(wifi_conn_ready(p));return 1;}\n'),
            ('static int wifi_identify(', '/* MT6368 VCN33_2 supplies',
             'static int wifi_identify(struct wifi_power *p){assert(wifi_conn_ready(p));return 1;}\n'),
            ('static int wifi_wfsys_probe(', 'static int wifi_power_cleanup(',
             'static int wifi_wfsys_probe(struct wifi_power *p,int s,int l){assert(wifi_conn_ready(p));assert(s==12&&l==1);++wfsys_calls;assert(bt_calls==1&&!bt_error);return 0;}\n')]:
            begin=source.index(first);end=source.index(last,begin);source=source[:begin]+body+source[end:]
        model=HARNESS[:HARNESS.index('int main(int argc,char **argv)')]
        model=model.replace('ACTUAL_SOURCE','static unsigned bt_calls,wfsys_calls;static int bt_error;\nACTUAL_SOURCE')
        old='int pearl_bluetooth_probe(void *owner,int (*gate)(void *)){(void)owner;(void)gate;assert(0);return -1;}'
        assert model.count(old)==1
        model=model.replace(old,'int pearl_bluetooth_probe(void *owner,int (*gate)(void *)){assert(gate(owner));++bt_calls;return bt_error;}')
        model=model.replace('if(!strcmp(n,"wfadie"))','if(!strcmp(n,"btp")){*(int *)v=1;return 1;}\n    if(!strcmp(n,"wfadie"))')
        model+=r"""
int main(int argc,char **argv){
 assert(argc==2);memset(&live_gate,0,sizeof(live_gate));bt_error=atoi(argv[1]);scenario="success";
 spm[0]=0x8004;spm[0xe04/4]=0x12;top[0x150/4]=0x12345678;
 infra[0xc90/4]=infra[0xc9c/4]=0xa0000003;
 infra[0xc50/4]=infra[0xc5c/4]=0xb0001000;
 infra[0xc40/4]=infra[0xc4c/4]=0xc0000100;
 wifi_adie_enabled=1;assert(!wifi_power_run(12,1));assert(bt_calls==1&&on==1);
 if(bt_error){assert(!wfsys_calls&&!off);assert((spm[0xe04/4]&0xc000001fU)==0xc000000dU);assert(strstr(text,"BT cleanup uncertain"));}
 else {assert(wfsys_calls==1&&off==1&&spm[0xe04/4]==0x12);}
 return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'owner.c').write_text(model.replace('ACTUAL_SOURCE',source))
            subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-Wno-unused-function',
                '-Wno-misleading-indentation','-fsanitize=address,undefined','-g',str(p/'owner.c'),'-o',str(p/'owner')],check=True)
            for outcome in ('0','-1'):
                subprocess.run([str(p/'owner'),outcome],check=True,timeout=5)

    def test_live_bluetooth_starts_before_wfsys(self):
        from test_pearl_wifi_power import HARNESS
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        source='\n'.join(x for x in source.splitlines() if not x.startswith('#include'))
        for first,last,body in [
            ('static int wifi_adie_prep(', '/* SOC7 WFSYS digital power test',
             'static int wifi_adie_prep(struct wifi_power *p){assert(wifi_conn_ready(p));return 1;}\n'),
            ('static int wifi_identify(', '/* MT6368 VCN33_2 supplies',
             'static int wifi_identify(struct wifi_power *p){assert(wifi_conn_ready(p));return 1;}\n'),
            ('static int wifi_wfsys_probe(', 'static int wifi_power_cleanup(',
             'static int wifi_wfsys_probe(struct wifi_power *p,int s,int l){assert(wifi_conn_ready(p));assert(s==12&&l==1);assert(bt_live_calls==1);++wfsys_calls;live_active=1;return 1;}\n')]:
            begin=source.index(first);end=source.index(last,begin);source=source[:begin]+body+source[end:]
        model=HARNESS[:HARNESS.index('int main(int argc,char **argv)')]
        model=model.replace('ACTUAL_SOURCE','static unsigned bt_live_calls,wfsys_calls;\nACTUAL_SOURCE')
        old='int pearl_bluetooth_probe(void *owner,int (*gate)(void *)){(void)owner;(void)gate;assert(0);return -1;}'
        assert model.count(old)==1
        model=model.replace(old,
            old+'\nint pearl_bluetooth_live_start(void *owner,int (*gate)(void *)){assert(gate(owner));assert(wfsys_calls==0);++bt_live_calls;return 0;}')
        model=model.replace('if(!strcmp(n,"wfadie"))','if(!strcmp(n,"btp")){*(int *)v=2;return 1;}\n    if(!strcmp(n,"wfadie"))')
        model+=r"""
int main(void){
 memset(&live_gate,0,sizeof(live_gate));scenario="success";
 spm[0]=0x8004;spm[0xe04/4]=0x12;top[0x150/4]=0x12345678;
 infra[0xc90/4]=infra[0xc9c/4]=0xa0000003;
 infra[0xc50/4]=infra[0xc5c/4]=0xb0001000;
 infra[0xc40/4]=infra[0xc4c/4]=0xc0000100;
 wifi_adie_enabled=1;assert(wifi_power_run(12,1)==1);
 assert(bt_live_calls==1&&wfsys_calls==1&&on==1&&!off);
 return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'live_order.c').write_text(model.replace('ACTUAL_SOURCE',source))
            subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-Wno-unused-function',
                '-Wno-misleading-indentation','-fsanitize=address,undefined','-g',str(p/'live_order.c'),'-o',str(p/'live_order')],check=True)
            subprocess.run([str(p/'live_order')],check=True,timeout=5)

if __name__=='__main__':unittest.main()
