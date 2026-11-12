#!/usr/bin/env python3
"""Run the real LM36273 protocol against a checking/fault-injected I2C device."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
class BacklightTests(unittest.TestCase):
    def test_actual_iokit_service_requests_and_power(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            for header in ['IOKit/IOService.h', 'IOKit/IOLib.h', 'IOKit/IOLocks.h',
                'IOKit/IOWorkLoop.h', 'IOKit/IOTimerEventSource.h',
                'libkern/c++/OSDictionary.h', 'libkern/c++/OSNumber.h', 'kern/clock.h']:
                p = d/header
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text('#include "backlight_iokit_stubs.h"\n')
            flags = ['-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                '-I'+str(d), '-I'+str(ROOT/'build/tests'), '-I'+str(ROOT/'application/include')]
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', *flags, '-c',
                str(ROOT/'application/backlight/lm36273.c'), '-o', str(d/'lm.o')], check=True)
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', *flags,
                str(ROOT/'build/tests/pearl_backlight_service_test.cpp'), str(d/'lm.o'),
                '-o', str(d/'service')], check=True)
            subprocess.run([str(d/'service')], check=True, timeout=30)
    def test_hardware_protocol_and_android_curve(self):
        with tempfile.TemporaryDirectory() as d:
            binary, levels = Path(d)/'backlight', Path(d)/'levels'
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=c11', '-Wall', '-Wextra',
                '-Werror', '-g', '-fsanitize=address,undefined', '-I'+str(ROOT/'application/include'),
                str(ROOT/'build/tests/pearl_backlight_test.c'),
                str(ROOT/'application/backlight/lm36273.c'), '-o', str(binary)], check=True)
            subprocess.run([str(binary), str(levels)], check=True, timeout=30)
            # Frozen Android source hash is carried in the generated header.
            android = Path('/home/mytiantian/mt6896-oss/android_kernel_xiaomi_mt6895/drivers/gpu/drm/panel/leds-lm36273.c')
            if android.exists():
                table = re.search(r'bl_level_remap\s*\[.*?\]\s*=\s*\{(.*?)\}', android.read_text(), re.S)
                self.assertIsNotNone(table)
                expected = [int(x) for x in re.findall(r'\d+', table.group(1))]
                self.assertEqual(len(expected), 4096)
                self.assertEqual([int(x) for x in levels.read_text().split()], expected)
if __name__ == '__main__': unittest.main()
