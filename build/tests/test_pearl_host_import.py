#!/usr/bin/env python3
"""Exercise actual host import paths, retained surface lookup and bounded diagnostics."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def function(source, name):
    found = re.search(r'(?:static\s+)?(?:void|IOReturn|YukinoSurface\s*\*)\s*' +
                      re.escape(name) + r'\([^;{}]*\)\s*\{', source)
    if not found:
        raise AssertionError(name)
    end, depth = found.end(), 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[found.start():end]


class HostImportTests(unittest.TestCase):
    def test_actual_import_errors_registry_snapshot_and_unlocked_report(self):
        gpu = Path(os.environ.get('PEARL_HOST_IMPORT_SOURCE', str(
            ROOT / 'devices/mediatek/xiaomi-pearl/pearl_gpu/pearl.mali610.cpp'))).read_text()
        surface = (ROOT / 'application/xnu/kernel_surface.cpp').read_text()
        header = (ROOT / 'application/include/lk/xnu_surface.h').read_text()
        structs = []
        for source, name in ((gpu, 'panthor_host_import_probe'),
                             (surface, 'yukino_surface_mapping'),
                             (header, 'yukino_surface_address_probe')):
            start = source.index('struct ' + name + ' {')
            structs.append(source[start:source.index('};', start) + 2])
        funcs = '\n'.join((function(surface, 'yukino_surface_for_address'),
                          function(surface, 'yukino_surface_probe_address'),
                          function(gpu, 'boCreateHostSurface'),
                          function(gpu, 'PearlMali610UserClient::boCreateHost'),
                          function(gpu, 'PearlMali610UserClient::freeBoLocked'),
                          function(gpu, 'panthor_host_import_vm_report'),
                          function(gpu, 'panthor_host_import_report')))
        start = gpu.index('uint32_t mflags = low_flags;')
        map_flags = gpu[start:gpu.index('uint64_t pas[64];', start)]
        funcs += '\nstatic uint32_t actual_map_flags(panthor_bo *b,uint32_t low_flags){' + map_flags + 'return mflags;}'
        # Production dispatch must invoke the reporter after its one lock release.
        dispatch = gpu[gpu.index('PearlMali610UserClient::externalMethod('):]
        self.assertEqual(dispatch.count('panthor_host_import_report('), 1)
        self.assertLess(dispatch.rindex('IOLockUnlock(gPanthorLock);'),
                        dispatch.index('panthor_host_import_report('))
        harness = (ROOT / 'build/tests/pearl_host_import_test.cpp').read_text()
        program = harness.replace('ACTUAL_STRUCTS', '\n'.join(structs)).replace('ACTUAL_FUNCTIONS', funcs)
        with tempfile.TemporaryDirectory() as directory:
            p = Path(directory)
            (p / 'test.cpp').write_text(program)
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-Wall',
                            '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
                            str(p / 'test.cpp'), '-o', str(p / 'test')], check=True)
            subprocess.run([str(p / 'test')], check=True, timeout=20)


if __name__ == '__main__':
    unittest.main()
