#!/usr/bin/env python3
"""Exercise the production IOSurface mapping and two-stage release ABI."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def function(source, name):
    match = re.search(r'(?:static\s+)?(?:void|IOReturn|YukinoSurfaceRef\s*\*)\s+' +
                      re.escape(name) + r'\(', source)
    if not match:
        raise AssertionError('missing production function ' + name)
    end = source.index('{', match.start()) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]


def program(source):
    functions = '\n'.join(function(source, name) for name in (
        'put32', 'put64', 'yukino_surface_fill_result', 'yukino_struct_out',
        'YukinoSurfaceRef::free', 'IOSurfaceRootUserClient::findRef',
        'IOSurfaceRootUserClient::addRef', 'IOSurfaceRootUserClient::returnSurface',
        'IOSurfaceRootUserClient::trapDetach', 'IOSurfaceRootUserClient::trapRelease',
    ))
    start = source.index('static IOExternalTrap yukino_surface_traps[]')
    traps = source[start:source.index('};', start)+2]
    start = source.index('enum {\n\tkYukinoSurfaceTrapIncrementUse')
    enums = source[start:source.index('};', start)+2]
    harness = (ROOT / 'build/tests/pearl_surface_lifetime_test.cpp').read_text()
    return harness.replace('ACTUAL_FUNCTIONS', functions).replace(
        'ACTUAL_TRAPS', enums+'\n'+traps)


class SurfaceLifetimeTests(unittest.TestCase):
    def test_actual_mapping_and_framework_cache_lifecycle(self):
        source = (ROOT / 'application/xnu/kernel_surface.cpp').read_text()
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path/'surface.cpp').write_text(program(source))
            subprocess.run([
                os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra',
                '-Werror', '-g', '-fsanitize=address,undefined',
                str(path/'surface.cpp'), '-o', str(path/'surface'),
            ], check=True)
            subprocess.run([str(path/'surface')], check=True, timeout=20)


if __name__ == '__main__':
    unittest.main()
