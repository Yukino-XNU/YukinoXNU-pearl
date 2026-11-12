#!/usr/bin/env python3
"""Keep selected modules registered after device source overlays are copied."""
import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

ROOT=Path(__file__).resolve().parents[2]
spec=importlib.util.spec_from_file_location('xnu_builder',ROOT/'build/xnu-linux.py')
builder=importlib.util.module_from_spec(spec);spec.loader.exec_module(builder)

class RegistryTests(unittest.TestCase):
    def test_selected_board_overlays_change_build_fingerprint(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);device=p/'devices/selected/device.mk'
            files=['build/xnu-linux.py','build/xnu-linux.json','xnu/source.json',
                   'devices/selected/device.mk','build/xnu.mk','build/config.mk',
                   'build/config.py','platform/test/platform.mk',
                   'devices/selected/xnu/source/bsd/dev/pearl_usb.c']
            for f in files:
                path=p/f;path.parent.mkdir(parents=True,exist_ok=True);path.write_text(f)
            with patch.multiple(builder,ROOT=p,MANIFEST=p/'build/xnu-linux.json',
                __file__=str(p/'build/xnu-linux.py'),selected_device=lambda:device,
                native_configuration=lambda _:dict(PLATFORM_CONFIG='platform/test/platform.mk'),
                patch_series=lambda:[],pthread_patches=lambda:[],crypto_patches=lambda:[],
                hfs_patches=lambda:[],hid_patches=lambda:[],bootstrap_sources=lambda:[]):
                first=builder.build_fingerprint()
                overlay=p/files[-1];overlay.write_text('changed USB implementation')
                second=builder.build_fingerprint();self.assertNotEqual(first,second)
                other=p/'devices/other/xnu/source/file.c';other.parent.mkdir(parents=True)
                other.write_text('unselected board');self.assertEqual(second,builder.build_fingerprint())
                overlay.unlink();self.assertNotEqual(second,builder.build_fingerprint())
    def test_overlay_registry_and_optional_asset_removal(self):
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)
            for folder in ['iokit/conf','libkern/conf']:(p/folder).mkdir(parents=True)
            registry=p/'iokit/conf/files.arm64'
            registry.write_text('iokit/Kernel/Device.cpp optional iokitcpp\nlibkern/yukino/base.c optional iokitcpp\n')
            (p/'libkern/conf/files').write_text('libkern/yukino/obsolete.c optional iokitcpp\n')
            sources=[Path('base.c'),Path('assets.c'),Path('header.h')]
            with patch.object(builder,'bootstrap_sources',return_value=sources),patch.object(builder,'stage_target',side_effect=lambda f:Path('libkern/yukino')/f):
                builder.register_bootstrap_sources(p);builder.register_bootstrap_sources(p)
            text=registry.read_text()
            self.assertEqual(text.count('libkern/yukino/assets.c'),1)
            self.assertEqual(text.count('libkern/yukino/base.c'),1)
            self.assertIn('iokit/Kernel/Device.cpp',text);self.assertNotIn('header.h',text)
            self.assertNotIn('obsolete.c',(p/'libkern/conf/files').read_text())
            with patch.object(builder,'bootstrap_sources',return_value=[Path('base.c')]),patch.object(builder,'stage_target',side_effect=lambda f:Path('libkern/yukino')/f):builder.register_bootstrap_sources(p)
            self.assertNotIn('assets.c',registry.read_text())

if __name__=='__main__':unittest.main()
