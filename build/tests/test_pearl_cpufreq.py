"""Exercise the Pearl CPU diagnostic against a model of the three MMIO windows."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'devices/mediatek/xiaomi-pearl/xnu_cpufreq.c'

HEADERS = {
    'mach/vm_types.h': '''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uintptr_t vm_offset_t;
typedef uintptr_t vm_map_offset_t;
typedef size_t vm_size_t;
''',
    'mach/vm_prot.h': 'typedef int vm_prot_t;\n#define VM_PROT_READ 1\n',
    'libkern/libkern.h': '#include <stdio.h>\n',
    'pexpert/pexpert.h': 'bool PE_parse_boot_argn(const char *, void *, int);\n',
    'vm/memory_types.h': '#define VM_WIMG_IO 0x80U\n',
}

MODEL = r'''
#include <mach/vm_types.h>
#include <mach/vm_prot.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <assert.h>
#include <string.h>

extern void pearl_cpufreq_probe(void);
extern unsigned pearl_cpufreq_target_opp(unsigned domain, unsigned opp_count,
    unsigned cur_opp, unsigned load_pct, unsigned max_pri, unsigned *hold_ticks);

static uint32_t registers[0x4000 / sizeof(uint32_t)];
static int option = -1;
static unsigned maps, unmaps;
static bool fail_map;

bool PE_parse_boot_argn(const char *name, void *value, int bytes)
{
    assert((!strcmp(name, "hw-freq-log") || !strcmp(name, "freqlog")) && bytes == sizeof(option));
    if (option < 0) {
        return false;
    }
    *(int *)value = option;
    return true;
}

vm_offset_t io_map(vm_map_offset_t address, vm_size_t size, unsigned flags,
    vm_prot_t protection, bool unmappable)
{
    assert(address == 0x118000 && size == sizeof(registers));
    assert(flags == VM_WIMG_IO && protection == VM_PROT_READ && unmappable);
    ++maps;
    return fail_map ? 0 : (vm_offset_t)registers;
}

void ml_io_unmap(vm_offset_t page, vm_size_t size)
{
    assert(page == (vm_offset_t)registers && size == sizeof(registers));
    ++unmaps;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    fail_map = !strcmp(argv[1], "map-failure");
    uint32_t *little = &registers[0x3c10 / 4];
    uint32_t *big = &registers[0x3d30 / 4];
    uint32_t *prime = &registers[0x3e50 / 4];
    little[0] = 0x80000000 | 2000;
    little[1] = 1900;
    little[2] = 0x80000000 | 1900;
    little[0x84 / 4] = 1;
    little[0x88 / 4] = 1;
    little[0x8c / 4] = 3;
    for (unsigned i = 0; i < 32; ++i) {
        big[i] = 3000 - 50 * i;
    }
    big[0x84 / 4] = 1;
    big[0x88 / 4] = 32;
    big[0x8c / 4] = 1;
    if (!strcmp(argv[1], "unavailable-registers")) {
        prime[0x8c / 4] = UINT32_MAX;
    } else if (!strcmp(argv[1], "empty-lut")) {
        prime[0] = 3100;
    } else {
        prime[0] = prime[1] = 3100;
    }

    pearl_cpufreq_probe();
    option = 2;
    pearl_cpufreq_probe();
    assert(maps == 0 && unmaps == 0);
    option = 1;
    pearl_cpufreq_probe();
    pearl_cpufreq_probe();
    assert(maps == 1 && unmaps == (fail_map ? 0 : 1));
    unsigned hold = 0;
    /* Prime domain boosts immediately on foreground priority (47) and holds before ramp-down. */
    assert(pearl_cpufreq_target_opp(2, 16, 15, 10, 47, &hold) == 0 && hold == 6);
    assert(pearl_cpufreq_target_opp(2, 16, 0, 0, 0, &hold) == 0 && hold == 5);
    hold = 0;
    assert(pearl_cpufreq_target_opp(2, 16, 0, 0, 0, &hold) == 2);
    /* Big domain boosts immediately on user-initiated priority (37). */
    assert(pearl_cpufreq_target_opp(1, 16, 15, 20, 37, &hold) == 0 && hold == 6);
    /* Little domain scales proportionally with load. */
    hold = 0;
    assert(pearl_cpufreq_target_opp(0, 16, 15, 80, 20, &hold) == 0);
    hold = 0;
    assert(pearl_cpufreq_target_opp(0, 16, 15, 0, 20, &hold) == 15);
    return 0;
}
'''


class PearlCpuFrequencyTest(unittest.TestCase):
    def test_boot_probe_decodes_hardware_lut_and_requested_opp(self):
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            for name, contents in HEADERS.items():
                path = tmp / name
                path.parent.mkdir(exist_ok=True)
                path.write_text(contents)
            (tmp / 'model.c').write_text(MODEL)
            executable = tmp / 'probe'
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall',
                            '-Wextra', '-Werror', '-fsanitize=undefined',
                            '-fno-sanitize-recover=undefined', '-I', directory,
                            str(SOURCE), str(tmp / 'model.c'), '-o', str(executable)], check=True)

            def run(mode):
                return subprocess.check_output([str(executable), mode], text=True, timeout=10)

            log = run('ok')
            self.assertIn('domain=0 enable=00000001 status=00000003 request-opp=1 request-mhz=1900', log)
            self.assertIn('domain=0 opp-count=2 lut-mhz=2000 1900\n', log)
            self.assertIn('domain=1 enable=00000001 status=00000001 request-raw=00000020 request unavailable', log)
            table = ' '.join(str(3000 - 50 * i) for i in range(32))
            self.assertIn(f'domain=1 opp-count=32 lut-mhz={table}\n', log)
            self.assertIn('domain=2 enable=00000000 status=00000000 request-raw=00000000 request unavailable', log)
            self.assertIn('domain=2 opp-count=1 lut-mhz=3100\n', log)
            self.assertIn('domain=2 LUT unavailable row=1 raw=00000000', run('empty-lut'))
            self.assertIn('domain=2 registers unavailable', run('unavailable-registers'))
            self.assertEqual(run('map-failure'), 'PearlCPUFreq: controller mapping failed\n')
