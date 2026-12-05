"""Execute the real cold-CONN A-die preparation against faulted MMIO/PMIC."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class ConnAdieTests(unittest.TestCase):
    def test_failed_adie_stops_before_wfsys_and_restores_conn(self):
        from test_pearl_wifi_power import HARNESS
        source = (ROOT / 'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        source = '\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
        # Isolate the outer owner: A-die fails, and any WFSYS start aborts.
        begin = source.index('static int wifi_adie_prep(')
        end = source.index('/* SOC7 WFSYS digital power test', begin)
        source = source[:begin] + 'static int wifi_adie_prep(struct wifi_power *p){(void)p;return 0;}\n' + source[end:]
        begin = source.index('static int wifi_identify(')
        end = source.index('/* MT6368 VCN33_2 supplies', begin)
        source = source[:begin] + 'static int wifi_identify(struct wifi_power *p){(void)p;return 1;}\n' + source[end:]
        begin = source.index('static int wifi_wfsys_probe(')
        end = source.index('static int wifi_power_cleanup(', begin)
        source = source[:begin] + 'static int wifi_wfsys_probe(struct wifi_power *p,int s,int l){(void)p;(void)s;(void)l;abort();}\n' + source[end:]
        harness = HARNESS[:HARNESS.index('int main(int argc,char **argv)')]
        harness += r'''
int main(void){
 memset(&live_gate,0,sizeof(live_gate));
 scenario="success";spm[0]=0x8004;spm[0xe04/4]=0x12;top[0x150/4]=0x12345678;
 infra[0xc90/4]=infra[0xc9c/4]=0xa0000003;
 infra[0xc50/4]=infra[0xc5c/4]=0xb0001000;
 infra[0xc40/4]=infra[0xc4c/4]=0xc0000100;
 wifi_adie_enabled=1;assert(!wifi_power_run(12,1));
 assert(on==1&&off==1&&clocks==2&&spm[0xe04/4]==0x12);
 assert(spm[0]==0x8004&&top[0x150/4]==0x12345678);
 assert(strstr(text,"ADIE prep=0"));return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            (folder / 'owner.c').write_text(harness.replace('ACTUAL_SOURCE', source))
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-function', '-Wno-misleading-indentation',
                            '-fsanitize=address,undefined', '-g',
                            str(folder / 'owner.c'), '-o', str(folder / 'owner')], check=True)
            subprocess.run([str(folder / 'owner')], check=True, timeout=5)

    def test_production_preparation_and_failure_handoff(self):
        source = (ROOT / 'devices/mediatek/xiaomi-pearl/xnu_wifi_power.c').read_text()
        begin = source.index('/* MT6368 VCN33_2 supplies')
        end = source.index('/* SOC7 WFSYS digital power test', begin)
        harness = (ROOT / 'build/tests/pearl_conn_adie_test.c').read_text()
        cases = ('success', 'legacy-clocks', 'id-zero', 'id-foreign', 'id-busy',
                 'spi-write-timeout', 'sema-timeout', 'cal-sema-timeout',
                 'pmif-open', 'pmic-snapshot', 'pmic-write', 'pmic-readback',
                 'monitor-off', 'map-rf', 'bgf-active', 'pos3-readback',
                 'clock-timeout', 'clock-release-timeout', 'gpio-handoff',
                 'shared-monitor-off', 'shared-vsel-write', 'shared-enable-write',
                 'shared-vsel-readback', 'shared-enable-readback', 'shared-preenabled', 'shared-lowpower')
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            (folder / 'probe.c').write_text(harness.replace('ACTUAL_SOURCE', source[begin:end]))
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-function', '-fsanitize=address,undefined', '-g',
                            str(folder / 'probe.c'), '-o', str(folder / 'probe')], check=True)
            for case in cases:
                with self.subTest(case=case):
                    result = subprocess.run([str(folder / 'probe'), case],
                                            capture_output=True, text=True, timeout=5)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
