#!/usr/bin/env python3
"""Build the APFS PID1 wrapper and bounded /var archive daemon locally."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import macho

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
ABI = ROOT / 'devices/mediatek/xiaomi-pearl/xnu/source/bsd/miscfs/apfs/apfs_pearl_store.h'
COMMON = ['archive.c', 'restore.c', 'common.c', 'backend.c', 'platform.c']
ORIGINAL = ROOT / 'out/pearl/apfs-work/original-OS/root/sbin/launchd'
ORIGINAL_SHA = '12370e5ee35bf28ae479b6c4b4455f4f4693ab803e37c5eb3032537c18cac61c'


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build(output, sdk, original=ORIGINAL):
    output.mkdir(parents=True, exist_ok=True)
    if not (sdk / 'SDKSettings.json').is_file() or not ABI.is_file():
        raise ValueError('iPhoneOS SDK and fixed kernel store ABI required')
    if original.stat().st_size != 541600 or sha(original) != ORIGINAL_SHA:
        raise ValueError('original iOS 16.7.16 launchd identity changed')
    entitlements = output / 'entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({}))
    signer = '/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid'
    files, binaries = [], {}
    compiler_temp = output / 'compiler-temp'
    compiler_temp.mkdir(exist_ok=True)
    compiler_environment = os.environ.copy()
    compiler_environment['TMPDIR'] = str(compiler_temp)
    for name, extra, destination in [
            ('launchd', ['init.c'], '/sbin/launchd'),
            ('pearl-varstore', ['watch.c', 'varstore.c'], '/usr/libexec/pearl-varstore')]:
        binary = output / name
        command = ['/usr/bin/clang-23', '-target', 'arm64-apple-ios16.0', '-isysroot', str(sdk),
                   '-std=gnu11', '-O2', '-g0', '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
                   '-fuse-ld=lld', '-B/usr/bin', '-Wl,-adhoc_codesign', '-I' + str(ABI.parent),
                   *[str(HERE / file) for file in COMMON + extra], '-larchive', '-o', str(binary)]
        subprocess.run(command, check=True, env=compiler_environment)
        subprocess.run([signer, '-S' + str(entitlements), str(binary)], check=True)
        if plistlib.loads(subprocess.check_output([signer, '-e', str(binary)])) != {}:
            raise ValueError('unexpected helper entitlements')
        binary.chmod(0o755)
        record = {'file': name, 'path': destination, 'mode': '0755', 'uid': 0, 'gid': 0,
                  'bytes': binary.stat().st_size, 'sha256': sha(binary)}
        record['replace'] = True
        files.append(record)
        binaries[name] = {'macho': macho.verify(binary), 'compile_command': command, 'entitlements': {}}
    job_name = 'org.pearl.varstore.plist'
    job = {'Label': 'org.pearl.varstore',
           'ProgramArguments': ['/usr/libexec/pearl-varstore', 'watch', '60'],
           'RunAtLoad': True, 'KeepAlive': True, 'UserName': 'root',
           'ThrottleInterval': 30, 'ExitTimeOut': 30,
           'StandardOutPath': '/dev/console', 'StandardErrorPath': '/dev/console'}
    target = output / job_name
    target.write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_BINARY, sort_keys=False))
    files.append({'file': job_name, 'path': '/System/Library/LaunchDaemons/' + job_name,
                  'mode': '0644', 'uid': 0, 'gid': 0, 'bytes': target.stat().st_size, 'sha256': sha(target)})
    license_file = output / 'LICENSE.libarchive'
    shutil.copyfile(HERE / 'LICENSE.libarchive', license_file)
    files.append({'file': license_file.name, 'path': '/usr/share/pearl/licenses/libarchive.txt',
                  'mode': '0644', 'uid': 0, 'gid': 0, 'bytes': license_file.stat().st_size, 'sha256': sha(license_file)})
    shutil.copyfile(ABI, output / 'apfs_pearl_store.h')
    manifest = {'firmware_version': '16.7.16', 'firmware_build': '20H392', 'device_class': 'd22ap',
                'files': files, 'launch_jobs': [job_name], 'binaries': binaries,
                'original_launchd': {'source': str(original), 'path': '/usr/libexec/pearl-original/launchd',
                                    'sha256': ORIGINAL_SHA, 'bytes': 541600, 'modified': False},
                'store_abi_version': 1, 'store_abi_sha256': sha(ABI),
                'root_mount': 'APFS read-only', 'var_mount': 'ramfs nosuid,nodev',
                'seed': '/usr/share/pearl/var_seed.tar', 'archive': 'PVARTAR1 v1 / bounded PAX / SHA256 envelope',
                'restore': 'NEWEST kernel checksum; full SHA256; tar structural/semantic preflight; replace fresh RAM var',
                'empty_store': 'retain validated seed; only NEWEST ENOENT is empty',
                'payload_max': (256 << 20) - 4096, 'file_bytes_max': 192 << 20,
                'entries_max': 65536, 'path_bytes_max': 1023, 'depth_max': 32,
                'xattr_value_max': 256 << 10, 'xattrs_per_entry_max': 512 << 10,
                'metadata_max': 16 << 20, 'sysctl_chunk_max': 65536,
                'temporary_archive_files_on_device': False, 'save_budget_seconds': 25,
                'restore_budget_seconds': 90, 'watch_interval_seconds': 60, 'shutdown_poll_seconds': 1,
                'shutdown_handshake': 'registered same PID BEGIN/PUT/COMMIT then DONE; FAILED on save error',
                'kernel_shutdown_budget_seconds': 30, 'hardware_verified': False,
                'reference_revision': '63fc2b4633bac3af8e57dadab9f5a8d4cb940438',
                'legacy_raw_offsets_or_handshake_used': False,
                'sources': {p.name: sha(p) for p in sorted(HERE.iterdir()) if p.suffix in ('.c', '.h', '.py')}}
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print('Prepared signed APFS init/varstore bundle:', output, flush=True)
    for record in files[:2]:
        print(record['file'], record['bytes'], record['sha256'], flush=True)
    return manifest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=ROOT / 'out/pearl/apfs-init-bundle')
    parser.add_argument('--sdk', type=Path, default=Path('/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk'))
    parser.add_argument('--original-launchd', type=Path, default=ORIGINAL)
    args = parser.parse_args()
    build(args.out.resolve(), args.sdk.resolve(), args.original_launchd.resolve())
