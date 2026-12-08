#!/usr/bin/env python3
"""Run actual AppleCLCD lifecycle methods against the host IOKit boundary."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def method(source, name):
    found = re.search(r'(?:void|bool)\s+AppleCLCD::' + name + r'\(', source)
    if not found:
        raise AssertionError('missing production method ' + name)
    end = source.index('{', found.start()) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[found.start():end]


class ScanoutLifetimeTests(unittest.TestCase):
    def test_actual_framebuffer_ownership(self):
        source = (ROOT / 'application/xnu/kernel_framebuffer.cpp').read_text()
        functions = '\n'.join(method(source, name) for name in (
            'scanoutBusy', 'canStageSpare', 'copyToBack', 'copyToSpare', 'prepareFlip', 'complete',
            'recoverScanout', 'retireFlip', 'scanoutFired', 'vsyncFired', 'free',
            'updateDisplayPeriod', 'scheduleScanoutPoll', 'scheduleVsync', 'pumpPending', 'presentFired', 'copyInput',
        ))
        harness = (ROOT / 'build/tests/pearl_scanout_lifetime_test.cpp').read_text()
        start = source.index('class PearlPresentEventSource :')
        at = source.index('{', start) + 1
        depth = 1
        while depth:
            depth += (source[at] == '{') - (source[at] == '}')
            at += 1
        harness = harness.replace('ACTUAL_PRESENT_SOURCE', source[start:at] + ';')
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'lifetime.cpp').write_text(harness.replace('ACTUAL_FUNCTIONS', functions))
            subprocess.run([
                os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra',
                '-Werror', '-g', '-fsanitize=address,undefined',
                '-I' + str(ROOT / 'application/include'),
                str(path / 'lifetime.cpp'), '-o', str(path / 'lifetime'),
            ], check=True)
            subprocess.run([str(path / 'lifetime')], check=True, timeout=20)


if __name__ == '__main__':
    unittest.main()
