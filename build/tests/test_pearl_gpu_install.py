#!/usr/bin/env python3
"""Exercise the production VFS installer, failure ordering and bundle bytes."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
import zlib
import hashlib
import importlib.util
import plistlib
from test_pearl_native import function
ROOT=Path(__file__).resolve().parents[2]

class InstallTests(unittest.TestCase):
    def test_vfs_install_and_failures(self):
        source=(ROOT/'application/gpu/pearl_gpu_install.c').read_text()
        model=(ROOT/'build/tests/pearl_gpu_install_test.cpp').read_text()
        for token,signature in [('ACTUAL_ZALLOC','static voidpf asset_zalloc('),('ACTUAL_ZFREE','static void asset_zfree('),('ACTUAL_DECODE','static int decode_asset(')]:model=model.replace(token,function(source,signature))
        model=model.replace('ACTUAL_INSTALL_FILE',function(source,'static int install_file(')).replace('ACTUAL_INSTALL',function(source,'void pearl_gpu_install(void)'))
        model=model.replace('ACTUAL_ACTIVATE_FILE',function(source,'static int activate_file(')).replace('ACTUAL_UPGRADE_TEST',function(source,'static int upgrade_test('))
        model=model.replace('ACTUAL_CHECK_FILE',function(source,'static int check_file(')).replace('ACTUAL_ACTIVATE_CACHE',function(source,'static int activate_cache('))
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'install.cpp').write_text(model)
            # Same Apple inflate implementation and NO_ZCFUNCS contract as XNU,
            # rather than the host zlib's automatic malloc fallback.
            (p/'os').mkdir();(p/'os/base.h').write_text('#define OS_FALLTHROUGH ((void)0)\n')
            zsrc=ROOT/'xnu/upstream/libkern/zlib';objects=[]
            for name in ['inflate','inffast','inftrees']:
                obj=p/(name+'.o');objects.append(str(obj))
                subprocess.run([os.environ.get('HOST_CC','cc'),'-O2','-std=gnu11','-DNO_ZCFUNCS','-DNO_GZIP','-fsanitize=address,undefined','-I'+str(p),'-I'+str(ROOT/'xnu/upstream/libkern'),'-I'+str(ROOT/'xnu/upstream/libkern/libkern'),'-c',str(zsrc/(name+'.c')),'-o',str(obj)],check=True)
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-O2','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),'-I'+str(ROOT/'xnu/upstream/libkern/libkern'),str(p/'install.cpp'),*objects,'-lz','-o',str(p/'install')],check=True)
            for case in ['success','disabled','readonly','wrong_probe','missing','bad_path','bad_mode','bad_bound','corrupt','conflict','symlink','alloc_fail','inflate_alloc_fail','trailing','truncated','bad_size','write_fail','short_write','sync_fail','cache_success','cache_active','cache_unknown','cache_symlink','cache_stage_conflict','cache_backup_conflict','cache_bad_lastpath','cache_exchange_fail','upgrade_success','upgrade_active','upgrade_unknown','upgrade_symlink','upgrade_backup_conflict','upgrade_stage_conflict','upgrade_exchange_fail','upgrade_mode','upgrade_cross_mount','upgrade_bad_lastpath','registrar_success','registrar_active','registrar_unknown','registrar_symlink','registrar_backup_conflict','registrar_stage_conflict','registrar_exchange_fail','registrar_mode','registrar_cross_mount','registrar_bad_lastpath','v3_success','v3_active','v3_unknown','v3_symlink','v3_backup_conflict','v3_stage_conflict','v3_exchange_fail','v3_mode','v3_cross_mount','v3_bad_lastpath','v4_success','v4_active','v4_unknown','v4_symlink','v4_backup_conflict','v4_stage_conflict','v4_exchange_fail','v4_mode','v4_cross_mount','v4_bad_lastpath','v5_success','v5_active','v5_unknown','v5_symlink','v5_backup_conflict','v5_stage_conflict','v5_exchange_fail','v5_mode','v5_cross_mount','v5_bad_lastpath','v6_success','v6_active','v6_unknown','v6_symlink','v6_backup_conflict','v6_stage_conflict','v6_exchange_fail','v6_mode','v6_cross_mount','v6_bad_lastpath','v7_success','v7_active','v7_unknown','v7_symlink','v7_backup_conflict','v7_stage_conflict','v7_exchange_fail','v7_mode','v7_cross_mount','v7_bad_lastpath','v8_success','v8_active','v8_unknown','v8_symlink','v8_backup_conflict','v8_stage_conflict','v8_exchange_fail','v8_mode','v8_cross_mount','v8_bad_lastpath','v9_success','v9_active','v9_unknown','v9_symlink','v9_backup_conflict','v9_stage_conflict','v9_exchange_fail','v9_mode','v9_cross_mount','v9_bad_lastpath']:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'install'),case],capture_output=True,text=True,timeout=15)
                    self.assertEqual(r.returncode,0,r.stdout+r.stderr)
            source=(ROOT/'out/pearl/gpu-userspace/pearl_gpu_bundle.c').read_text()
            for i,array in enumerate(re.findall(r'static const unsigned char asset\d\[\] = \{(.*?)\};',source,re.S)):
                packed=bytes(int(x,16) for x in re.findall(r'0x([0-9a-f]{2})',array))
                (p/'packed').write_bytes(packed);(p/'raw').write_bytes(zlib.decompress(packed))
                with self.subTest(real_asset=i):subprocess.run([str(p/'install'),'real_asset',str(p/'packed'),str(p/'raw')],check=True,timeout=30)

    def test_prepared_bundle_matches_signed_files(self):
        p=ROOT/'out/pearl/gpu-userspace';source=(p/'pearl_gpu_bundle.c').read_text();manifest=json.loads((p/'manifest.json').read_text())
        arrays=re.findall(r'static const unsigned char asset\d\[\] = \{(.*?)\};',source,re.S)
        self.assertEqual(len(arrays),len(manifest['vfs_bundle']))
        for array,entry in zip(arrays,manifest['vfs_bundle']):
            packed=bytes(int(x,16) for x in re.findall(r'0x([0-9a-f]{2})',array));raw=zlib.decompress(packed)
            self.assertEqual(len(raw),entry['bytes']);self.assertEqual(hashlib.sha256(raw).hexdigest(),entry['sha256'])
            self.assertEqual(len(packed),entry['compressed_bytes'])
        self.assertFalse(manifest['deployed']);self.assertFalse(manifest['hardware_verified'])

    def test_launchd_cache_preserves_all_existing_services(self):
        spec=importlib.util.spec_from_file_location('gpu_prepare',ROOT/'build/prepare-pearl-gpu-test.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        p=ROOT/'out/pearl/gpu-userspace';original=(p/'launchd-original.plist').read_bytes();job=plistlib.loads((p/'org.pearl.gpu-test.plist').read_bytes())
        merged=module.augment_launchd_cache(original,job);before=plistlib.loads(original);after=plistlib.loads(merged)
        self.assertEqual(after['LaunchDaemons'].pop('/System/Library/LaunchDaemons/org.pearl.gpu-test.plist'),job)
        self.assertEqual(before,after)
        self.assertEqual(module.augment_launchd_cache(merged,job),merged)
        with self.assertRaises(ValueError):module.augment_launchd_cache(merged,{**job,'RunAtLoad':False})
        with self.assertRaises(ValueError):module.augment_launchd_cache(plistlib.dumps({'VersionNumber':8,'LaunchDaemons':{}}),job)

if __name__=='__main__':unittest.main()
