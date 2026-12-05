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
CAPTURE=ROOT/'out/pearl/candidates/gpu-g8-wifi-w3-display-xaga119/logs/20261113-185735-codex-handoff'
CURRENT_CAPTURE=Path(os.environ.get('PEARL_GPU_UPGRADE_CAPTURE',str(ROOT/'out/pearl/u10-preflight/20261115-113209')))
SYSAPPS_PREVIOUS_ROOT=Path(os.environ.get('PEARL_SYSAPPS_PREVIOUS_ROOT',str(ROOT/'out/pearl/candidates/gpu-g8-wifi-w3-display-usb-gpu-u11/gpu-userspace/gpu-test')))
SYSAPPS_U12_PREVIOUS_ROOT=Path(os.environ.get('PEARL_SYSAPPS_U12_PREVIOUS_ROOT',str(ROOT/'out/pearl/candidates/gpu-g8-wifi-w3-display-usb-gpu-apps-u12/gpu-userspace/gpu-test')))
PANVK_CASES=[
    'success','active','active_marker_missing','active_missing_keep_backup','resume','missing','fresh_install',
    'unknown','symlink','mode','uid','gid','stage_conflict','stage_hash','stage_symlink','stage_mode','stage_uid','stage_gid','cross_mount',
    'backup_conflict','backup_hash','backup_symlink','backup_mode','backup_uid','backup_gid','backup_cross_mount','backup_fresh_conflict',
    'marker_conflict','marker_symlink','marker_mode','marker_uid','marker_gid','marker_old_target',
    'active_marker_conflict','active_marker_symlink','active_marker_mode','active_marker_uid','active_marker_gid','active_stage_conflict','active_backup_conflict',
    'install_active','install_marker_conflict','previous_read_fail','previous_short_read','unlink_fail',
    'parent_before_fail','parent_target_fail','parent_marker_fail','rollback_write_fail',
]+[f'{part}_{op}_fail' for part in ['stage','backup','target','marker'] for op in ['create','read','write','getattr','setattr','fsync','close']]+[
    f'{part}_{op}' for part in ['stage','backup','target','marker'] for op in ['short_write','short_read','corrupt']
]
ROOT_CASES=[
    'success','active','resume','unknown','symlink','mode','uid','gid',
    'stage_conflict','stage_hash','stage_symlink','stage_mode','stage_uid','stage_gid','cross_mount','exchange_fail',
    'stage_create_fail','stage_read_fail','stage_write_fail','stage_setattr_fail','stage_fsync_fail','stage_close_fail',
    'stage_short_write','stage_corrupt','previous_read_fail','previous_short_read',
]

class InstallTests(unittest.TestCase):
    def test_vfs_install_and_failures(self):
        source=(ROOT/'application/gpu/pearl_gpu_install.c').read_text()
        model=(ROOT/'build/tests/pearl_gpu_install_test.cpp').read_text()
        for token,signature in [('ACTUAL_ZALLOC','static voidpf asset_zalloc('),('ACTUAL_ZFREE','static void asset_zfree('),('ACTUAL_DECODE','static int decode_asset(')]:model=model.replace(token,function(source,signature))
        model=model.replace('ACTUAL_SHA256_CORE',source[source.index('struct pearl_sha256 {'):source.index('static int pearl_sha256_file(')])
        model=model.replace('ACTUAL_SHA256_FILE_FN',function(source,'static int pearl_sha256_file('))
        model=model.replace('ACTUAL_ROOT_CONSTANTS',source[source.index('/* The root registrar this build replaces.'):source.index('/* XNU zlib')])
        model=model.replace('ACTUAL_INSTALL_FILE',function(source,'static int install_file(')).replace('ACTUAL_INSTALL_LAUNCHD',function(source,'static void install_launchd_cache(')).replace('ACTUAL_INSTALL_METAL',function(source,'static void install_metal_bundle(')).replace('ACTUAL_INSTALL',function(source,'void pearl_gpu_install(void)'))
        for token,name in [
            ('ACTUAL_CHECK_ASSET_FILE','check_asset_file'),('ACTUAL_WRITE_ASSET_FILE','write_asset_file'),
            ('ACTUAL_CREATE_FRESH_FILE','create_fresh_file'),('ACTUAL_CHECK_ASSET_PATH','check_asset_path'),
            ('ACTUAL_CHECK_PANVK_BACKUP','check_panvk_backup'),('ACTUAL_SYNC_PARENT','sync_parent'),
        ]:
            model=model.replace(token,function(source,f'static int {name}('))
        activation = '\n'.join(function(source, signature) for signature in (
            'static int activate_checked_file(', 'static int activate_file('))
        model=model.replace('ACTUAL_ACTIVATE_FILE',activation).replace('ACTUAL_UPGRADE_TEST',function(source,'static int upgrade_test('))
        model=model.replace('ACTUAL_UPGRADE_ROOT',function(source,'static int upgrade_root('))
        model=model.replace('ACTUAL_UNLINK_PATH',function(source,'static int unlink_path(const char *path, vnode_t expected)'))
        model=model.replace('ACTUAL_UPGRADE_PANVK',function(source,'static int upgrade_panvk('))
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
            for case in ('digest_success', 'digest_appended', 'digest_wrong', 'digest_owner'):
                with self.subTest(case=case):
                    subprocess.run([str(p/'install'),case],check=True,timeout=15)
            for case in ('prebuilt_present', 'prebuilt_missing', 'prebuilt_wrong_owner'):
                with self.subTest(case=case):
                    subprocess.run([str(p/'install'),case],check=True,timeout=15)
            for case in ['success','disabled','readonly','wrong_probe','missing','bad_path','bad_mode','bad_bound','corrupt','conflict','symlink','alloc_fail','inflate_alloc_fail','trailing','truncated','bad_size','write_fail','short_write','sync_fail','cache_success','cache_active','cache_unknown','cache_symlink','cache_stage_conflict','cache_backup_conflict','cache_bad_lastpath','cache_exchange_fail','upgrade_success','upgrade_active','upgrade_unknown','upgrade_symlink','upgrade_backup_conflict','upgrade_stage_conflict','upgrade_exchange_fail','upgrade_mode','upgrade_cross_mount','upgrade_bad_lastpath','registrar_success','registrar_active','registrar_unknown','registrar_symlink','registrar_backup_conflict','registrar_stage_conflict','registrar_exchange_fail','registrar_mode','registrar_cross_mount','registrar_bad_lastpath','v3_success','v3_active','v3_unknown','v3_symlink','v3_backup_conflict','v3_stage_conflict','v3_exchange_fail','v3_mode','v3_cross_mount','v3_bad_lastpath','v4_success','v4_active','v4_unknown','v4_symlink','v4_backup_conflict','v4_stage_conflict','v4_exchange_fail','v4_mode','v4_cross_mount','v4_bad_lastpath','v5_success','v5_active','v5_unknown','v5_symlink','v5_backup_conflict','v5_stage_conflict','v5_exchange_fail','v5_mode','v5_cross_mount','v5_bad_lastpath','v6_success','v6_active','v6_unknown','v6_symlink','v6_backup_conflict','v6_stage_conflict','v6_exchange_fail','v6_mode','v6_cross_mount','v6_bad_lastpath','v7_success','v7_active','v7_unknown','v7_symlink','v7_backup_conflict','v7_stage_conflict','v7_exchange_fail','v7_mode','v7_cross_mount','v7_bad_lastpath','v8_success','v8_active','v8_unknown','v8_symlink','v8_backup_conflict','v8_stage_conflict','v8_exchange_fail','v8_mode','v8_cross_mount','v8_bad_lastpath','v9_success','v9_active','v9_unknown','v9_symlink','v9_backup_conflict','v9_stage_conflict','v9_exchange_fail','v9_mode','v9_cross_mount','v9_bad_lastpath','v10_success','v10_active','v10_unknown','v10_symlink','v10_backup_conflict','v10_stage_conflict','v10_exchange_fail','v10_mode','v10_cross_mount','v10_bad_lastpath','v11_success','v11_active','v11_unknown','v11_symlink','v11_backup_conflict','v11_stage_conflict','v11_exchange_fail','v11_mode','v11_cross_mount','v11_bad_lastpath','v12_success','v12_active','v12_unknown','v12_symlink','v12_backup_conflict','v12_stage_conflict','v12_exchange_fail','v12_mode','v12_cross_mount','v12_bad_lastpath','v13_success','v13_active','v13_unknown','v13_symlink','v13_backup_conflict','v13_stage_conflict','v13_exchange_fail','v13_mode','v13_cross_mount','v13_bad_lastpath','v15_success','v15_active','v15_unknown','v15_symlink','v15_backup_conflict','v15_stage_conflict','v15_exchange_fail','v15_mode','v15_cross_mount','v15_bad_lastpath','v16_success','v16_active','v16_unknown','v16_symlink','v16_backup_conflict','v16_stage_conflict','v16_exchange_fail','v16_mode','v16_cross_mount','v16_bad_lastpath']:
                with self.subTest(case=case):
                    r=subprocess.run([str(p/'install'),case],capture_output=True,text=True,timeout=15)
                    self.assertEqual(r.returncode,0,r.stdout+r.stderr)
            source=(ROOT/'out/pearl/gpu-userspace/pearl_gpu_bundle.c').read_text()
            captures=[]
            if (CAPTURE/'handoff-installed-assets.json').is_file():
                captures.append((CAPTURE,{entry['path']:entry for entry in json.loads((CAPTURE/'handoff-installed-assets.json').read_text())},True))
            if (CURRENT_CAPTURE/'installed-assets.json').is_file():
                captures.append((CURRENT_CAPTURE,{entry['remote']:entry for entry in json.loads((CURRENT_CAPTURE/'installed-assets.json').read_text())},False))
            for i,array in enumerate(re.findall(r'static const unsigned char asset\d\[\] = \{(.*?)\};',source,re.S)):
                packed=bytes(int(x,16) for x in re.findall(r'0x([0-9a-f]{2})',array))
                decoded=zlib.decompress(packed)
                (p/'packed').write_bytes(packed);(p/'raw').write_bytes(decoded)
                with self.subTest(real_asset=i):subprocess.run([str(p/'install'),'real_asset',str(p/'packed'),str(p/'raw')],check=True,timeout=30)
                if i in (1,2):
                    prefix='panvk_' if i==1 else 'root_'
                    upgrade_captures=captures
                    if i==2:
                        for prior_path,prior_bytes,prior_digest in (
                            (SYSAPPS_PREVIOUS_ROOT,16706624,'eb9bfc32db04f8635c6d6f88c468799a168f3cb7f9c61054f4bd66a00bc3af97'),
                            (SYSAPPS_U12_PREVIOUS_ROOT,16760448,'e8e7b5f62156dcb2dd40e51492f55652f39a26f73f1ea64c92823fc89645488e'),
                        ):
                            if not prior_path.is_file():continue
                            prior=prior_path.read_bytes()
                            self.assertEqual(len(prior),prior_bytes)
                            self.assertEqual(hashlib.sha256(prior).hexdigest(),prior_digest)
                            # Exact archived signed predecessors. The u12
                            # hash also matches the complete recovery read.
                            entry={'local':prior_path.name,'complete':True,'bytes':len(prior),
                                   'sha256':prior_digest,'stat':{'uid':0,'gid':0}}
                            if prior!=decoded and not any(items.get('/usr/libexec/gpu-test',{}).get('sha256')==entry['sha256'] for _,items,_ in upgrade_captures):
                                upgrade_captures=[*upgrade_captures,(prior_path.parent,{'/usr/libexec/gpu-test':entry},False)]
                    for capture,captured,full in upgrade_captures:
                        entry=captured['/usr/lib/libpearl-panvk.dylib' if i==1 else '/usr/libexec/gpu-test']
                        previous=capture/entry['local'];old=previous.read_bytes()
                        self.assertTrue(entry['whole_file'] if full else entry['complete']);self.assertEqual(len(old),entry['bytes'])
                        self.assertEqual(hashlib.sha256(old).hexdigest(),entry['sha256'])
                        self.assertEqual(entry['stat']['uid'],0);self.assertEqual(entry['stat']['gid'],0)
                        self.assertNotEqual(old,decoded,'New bundle must differ from the installed captured predecessor')
                        suffixes=(PANVK_CASES if i==1 else ROOT_CASES) if full else [
                            'success','active','resume','unknown','stage_hash','stage_symlink','stage_mode','stage_uid','stage_gid',
                            'previous_read_fail','previous_short_read',
                        ]+(['backup_hash','backup_mode','backup_uid','backup_gid','marker_old_target'] if i==1 else [])
                        if i==1 and len(captures)>1:suffixes=[*suffixes,'backup_previous_mismatch']
                        for suffix in suffixes:
                            case=prefix+suffix
                            arguments=[str(p/'install'),case,str(p/'packed'),str(previous),str(len(decoded))]
                            if suffix=='backup_previous_mismatch':
                                other_dir,other_entries,_=next(item for item in captures if item[0]!=capture)
                                arguments.append(str(other_dir/other_entries['/usr/lib/libpearl-panvk.dylib']['local']))
                            with self.subTest(atomic_upgrade=case,capture=str(capture)):
                                r=subprocess.run(arguments,capture_output=True,text=True,timeout=30)
                                self.assertEqual(r.returncode,0,r.stdout+r.stderr)

    def test_prepared_bundle_matches_signed_files(self):
        p=ROOT/'out/pearl/gpu-userspace';source=(p/'pearl_gpu_bundle.c').read_text();manifest=json.loads((p/'manifest.json').read_text())
        arrays=re.findall(r'static const unsigned char asset\d\[\] = \{(.*?)\};',source,re.S)
        self.assertEqual(len(arrays),len(manifest['vfs_bundle']))
        for array,entry in zip(arrays,manifest['vfs_bundle']):
            packed=bytes(int(x,16) for x in re.findall(r'0x([0-9a-f]{2})',array));raw=zlib.decompress(packed)
            self.assertEqual(len(raw),entry['bytes']);self.assertEqual(hashlib.sha256(raw).hexdigest(),entry['sha256'])
            self.assertEqual(len(packed),entry['compressed_bytes'])
            self.assertLessEqual(len(raw),24*1024*1024);self.assertLessEqual(len(packed),8*1024*1024)
        self.assertFalse(manifest['deployed']);self.assertFalse(manifest['hardware_verified'])

    def test_registrar_signature_and_optional_system_apps_manifest(self):
        import math,struct
        p=ROOT/'out/pearl/gpu-userspace';manifest=json.loads((p/'manifest.json').read_text())
        entry=next(e for e in manifest['vfs_bundle'] if e['path']=='/usr/libexec/gpu-test')
        data=(p/'gpu-test').read_bytes()
        self.assertEqual(len(data),entry['bytes']);self.assertEqual(hashlib.sha256(data).hexdigest(),entry['sha256'])
        magic,cpu,subtype,kind,count,size,flags,reserved=struct.unpack_from('<8I',data)
        self.assertEqual((magic,cpu,kind),(0xfeedfacf,0x100000c,2))
        pos=32;signature=None
        for _ in range(count):
            cmd,length=struct.unpack_from('<II',data,pos)
            self.assertGreaterEqual(length,8);self.assertLessEqual(pos+length,32+size)
            if cmd==0x1d:signature=struct.unpack_from('<II',data,pos+8)
            pos+=length
        self.assertEqual(pos,32+size);self.assertIsNotNone(signature)
        offset,length=signature;self.assertLessEqual(offset+length,len(data));blob=data[offset:offset+length]
        tag,total,slots=struct.unpack_from('>III',blob)
        self.assertEqual(tag,0xfade0cc0);self.assertLessEqual(total,length)
        pieces={}
        for i in range(slots):
            slot,at=struct.unpack_from('>II',blob,12+i*8);_,n=struct.unpack_from('>II',blob,at)
            self.assertLessEqual(at+n,total);pieces[slot]=blob[at:at+n]
        directory=pieces[0]
        tag,total,version,flags,hash_at,identifier,special,nslots,limit=struct.unpack_from('>9I',directory)
        self.assertEqual(tag,0xfade0c02);self.assertLessEqual(total,len(directory))
        hashsize,hashtype,platform,shift=struct.unpack_from('4B',directory,36)
        self.assertEqual((hashsize,hashtype),(32,2));self.assertEqual(limit,offset)
        self.assertEqual(nslots,math.ceil(limit/(1<<shift)))
        self.assertLessEqual(hash_at+nslots*hashsize,total);self.assertGreaterEqual(hash_at,special*hashsize)
        for i in range(nslots):
            self.assertEqual(hashlib.sha256(data[i*(1<<shift):min((i+1)*(1<<shift),limit)]).digest(),directory[hash_at+i*hashsize:hash_at+(i+1)*hashsize])
        for slot,piece in pieces.items():
            if 0<slot<=special:
                self.assertEqual(hashlib.sha256(piece).digest(),directory[hash_at-slot*hashsize:hash_at-(slot-1)*hashsize])
        if 'system_apps_restore' in manifest:
            restore=manifest['system_apps_restore']
            self.assertEqual((restore['apps'],restore['plugins'],restore['firmware_build']),(32,102,'20H392'))
            self.assertTrue(restore['native_registration_only']);self.assertTrue(restore['existing_launchd_job_reused'])
            self.assertFalse(restore['original_packages_modified']);self.assertFalse(restore['user_data_moved']);self.assertFalse(restore['hardware_verified'])
            self.assertIn(5,pieces)
            self.assertEqual(plistlib.loads(pieces[5][8:]),plistlib.loads((p/'registrar-entitlements.plist').read_bytes()))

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
