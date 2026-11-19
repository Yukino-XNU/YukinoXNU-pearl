#!/usr/bin/env python3
"""PearlAudio.driver: HAL core, bundle validation, installer wiring."""
import os
import plistlib
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
CC = os.environ.get('HOST_CC', 'cc')
FLAGS = ['-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-pthread']


def build_and_run(sources, extra=(), framework_stubs=False):
    directory = ROOT / 'out/tests/pearl-audio-hal'
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        binary = Path(tmp) / 't'
        includes = []
        if framework_stubs:
            for name in ('CoreFoundation/CoreFoundation.h', 'CoreFoundation/CFPlugInCOM.h',
                         'CoreAudioTypes/CoreAudioTypes.h', 'mach/mach_time.h'):
                header = Path(tmp) / name
                header.parent.mkdir(parents=True, exist_ok=True)
                header.write_text('#include "pearl_audio_hal_framework_stubs.h"\n')
            includes = ['-I', tmp, '-I', str(ROOT / 'build/tests')]
        subprocess.run([CC, *FLAGS, *extra, '-I', str(ROOT / 'application/include'),
                        *includes,
                        *map(str, sources), '-o', str(binary)], check=True,
                       capture_output=True, text=True)
        return subprocess.run([str(binary)], capture_output=True, text=True)


class AudioHalTests(unittest.TestCase):
    def test_driver_accepts_public_writemix_and_writes_pcm(self):
        r = build_and_run([ROOT / 'build/tests/pearl_audio_driver_test.c'],
                          ['-O1', '-fsanitize=address,undefined'], framework_stubs=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('public rite -> production HAL -> s16 device write ok', r.stdout)

    def test_core_ring_clock_and_conversion(self):
        for sanitize in ('-fsanitize=address,undefined', '-fsanitize=thread'):
            with self.subTest(sanitize=sanitize):
                r = build_and_run([ROOT / 'build/tests/pearl_audio_hal_test.c'], ['-O1', sanitize])
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertNotIn('ThreadSanitizer', r.stderr)

    def test_validate(self):
        r = build_and_run([ROOT / 'build/tests/pearl_audio_hal_validate_test.c',
                           ROOT / 'application/audio/pearl_audio_hal_validate.c'],
                          ['-fsanitize=address,undefined'])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_generated_bundle_is_valid(self):
        bundle = ROOT / 'out/pearl/audio-hal/pearl_audio_bundle.c'
        if not bundle.exists():
            self.skipTest('run build/pearl-audio/build.py first')
        r = build_and_run([ROOT / 'build/tests/pearl_audio_hal_validate_test.c',
                           ROOT / 'application/audio/pearl_audio_hal_validate.c', bundle],
                          ['-DBUNDLE'])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        info = plistlib.loads((ROOT / 'out/pearl/audio-hal/PearlAudio.driver/Info.plist').read_bytes())
        factories = info['CFPlugInFactories']
        self.assertEqual(list(factories.values()), ['PearlAudioFactory'])
        self.assertEqual(info['CFPlugInTypes'],
                         {'443ABAB8-E7B3-491A-B985-BEB9187030DB': list(factories)})
        self.assertEqual(info['CFBundleExecutable'], 'PearlAudio')

    def test_driver_vtable_matches_published_order(self):
        hal = (ROOT / 'build/pearl-audio/hal.h').read_text()
        body = hal.split('struct AudioServerPlugInDriverInterface {', 1)[1].split('};', 1)[0]
        names = re.findall(r'\(\*(\w+)\)', body)
        self.assertEqual(names, [
            'QueryInterface', 'AddRef', 'Release', 'Initialize', 'CreateDevice',
            'DestroyDevice', 'AddDeviceClient', 'RemoveDeviceClient',
            'PerformDeviceConfigurationChange', 'AbortDeviceConfigurationChange',
            'HasProperty', 'IsPropertySettable', 'GetPropertyDataSize', 'GetPropertyData',
            'SetPropertyData', 'StartIO', 'StopIO', 'GetZeroTimeStamp', 'WillDoIOOperation',
            'BeginIOOperation', 'DoIOOperation', 'EndIOOperation'])
        self.assertIn('0x44, 0x3A, 0xBA, 0xB8', hal)  # plug-in type
        self.assertIn('0xEE, 0xA5, 0x77, 0x3D', hal)  # driver interface

    def test_installer_wiring(self):
        dev = (ROOT / 'devices/mediatek/xiaomi-pearl/xnu/source/bsd/dev/pearl_audio.c').read_text()
        init = dev.split('pearl_audio_devfs_init(void)\n{', 1)[1]
        # Installed only after the audio-probe gate and the nodes exist.
        self.assertLess(init.index('level > 3'), init.index('pearl_audio_hal_install();'))
        self.assertLess(init.index('devfs_make_node'), init.index('pearl_audio_hal_install();'))
        mk = (ROOT / 'devices/mediatek/xiaomi-pearl/device.mk').read_text()
        for f in ('application/audio/pearl_audio_install.c',
                  'application/audio/pearl_audio_hal_validate.c',
                  'out/pearl/audio-hal/pearl_audio_bundle.c'):
            self.assertIn(f, mk)
        inst = (ROOT / 'application/audio/pearl_audio_install.c').read_text()
        self.assertIn('O_CREAT | O_EXCL | O_NOFOLLOW', inst)
        self.assertIn('yukino-root-rw', inst)
        self.assertIn('pearl_audio_hal_validate(files, count)', inst)

    def test_virtual_audio_switch(self):
        inst = (ROOT / 'application/audio/pearl_audio_install.c').read_text()
        hdr = (ROOT / 'application/include/lk/pearl_audio_hal.h').read_text()
        body = inst.split('void pearl_audio_hal_install(void)\n{', 1)[1]
        # Only after the writable-root gate; never deletes, only renames.
        self.assertLess(body.index('writable != 1'), body.index('virtual_audio_select();'))
        move = inst.split('static int move_virtual_audio', 1)[1].split('\n}\n', 1)[0]
        self.assertIn('VNOP_RENAME(fdvp, fvp, &fcn, tdvp, NULL, &tcn, ctx)', move)
        self.assertNotIn('VNOP_REMOVE', move)
        self.assertNotIn('VNOP_RMDIR', move)
        self.assertIn('error = EEXIST; /* both exist', move)
        self.assertIn('EXDEV', move)
        self.assertIn('enable == 1 ? PEARL_AUDIO_VA_OFF_DIR : PEARL_AUDIO_VA_ON_DIR', inst)
        self.assertIn('"/Library/Audio/Plug-Ins/HAL.disabled"', hdr)
        # Must match the directory prepare-ios-root.py parks it in.
        prep = (ROOT / 'build/prepare-ios-root.py').read_text()
        self.assertIn("audio='/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin'", prep)
        self.assertIn("name.replace('/HAL/','/HAL.disabled/',1)", prep)

    def test_driver_traces_queries(self):
        drv = (ROOT / 'build/pearl-audio/Driver.c').read_text()
        for line in ('trace("has", o, a, known);', 'say("StartIO', 'say("StopIO',
                     'say("AddDeviceClient', 'say("first WriteMix'):
            self.assertIn(line, drv)


if __name__ == '__main__':
    unittest.main()
