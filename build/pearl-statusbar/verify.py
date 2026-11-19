#!/usr/bin/env python3
"""Verify production helpers, cache scoping and the built ARM64 signature."""
import argparse
import copy
import importlib.util
import json
from pathlib import Path
import plistlib
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
spec = importlib.util.spec_from_file_location('pearl_statusbar_prepare', HERE / 'prepare.py')
prepare = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prepare)


def verify(cache_path, output):
    with tempfile.TemporaryDirectory(prefix='pearl-statusbar-verify-') as temporary:
        binary = Path(temporary) / 'policy-hook'
        subprocess.run(['/usr/bin/clang-23', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                        str(HERE / 'verify.c'), '-lm', '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
    original = cache_path.read_bytes()
    before = plistlib.loads(original)
    updated = prepare.augment_launchd_cache(original)
    after = plistlib.loads(updated)
    restored = copy.deepcopy(after)
    restored['LaunchDaemons'][prepare.JOB] = before['LaunchDaemons'][prepare.JOB]
    assert restored == before
    assert prepare.augment_launchd_cache(updated) == updated
    assert after['LaunchDaemons'][prepare.JOB]['EnvironmentVariables']['DYLD_INSERT_LIBRARIES'] == prepare.LIBRARY
    previous = copy.deepcopy(before)
    previous['LaunchDaemons'][prepare.JOB]['EnvironmentVariables']['DYLD_INSERT_LIBRARIES'] = '/usr/lib/other.dylib'
    merged = plistlib.loads(prepare.augment_launchd_cache(plistlib.dumps(previous)))
    assert merged['LaunchDaemons'][prepare.JOB]['EnvironmentVariables']['DYLD_INSERT_LIBRARIES'] == '/usr/lib/other.dylib:' + prepare.LIBRARY
    invalid = copy.deepcopy(previous)
    invalid['LaunchDaemons'][prepare.JOB]['ProgramArguments'] = ['/sbin/launchd']
    try:
        prepare.augment_launchd_cache(plistlib.dumps(invalid))
    except ValueError:
        pass
    else:
        raise AssertionError('invalid SpringBoard identity accepted')
    binary = output / 'libpearl-statusbar.dylib'
    macho = prepare.verify_macho(binary)
    manifest = json.loads((output / 'manifest.json').read_text())
    assert manifest['files'][0]['sha256'] == prepare.sha(binary)
    assert manifest['macho'] == macho
    with tempfile.TemporaryDirectory(prefix='pearl-statusbar-signature-') as temporary:
        corrupt = bytearray(binary.read_bytes())
        corrupt[4096] ^= 1
        bad = Path(temporary) / 'corrupt.dylib'
        bad.write_bytes(corrupt)
        try:
            prepare.verify_macho(bad)
        except ValueError as error:
            assert 'signature mismatch' in str(error)
        else:
            raise AssertionError('modified code page accepted')
    record = {'production_helpers_passed': True, 'original_launchd_jobs': len(before['LaunchDaemons']),
              'only_springboard_job_changed': True, 'cache_merge_idempotent': True,
              'existing_dyld_insertion_preserved': True, 'signature_tamper_rejected': True,
              'dylib_sha256': prepare.sha(binary), 'macho': macho,
              'hardware_verified': False}
    (output / 'verification.json').write_text(json.dumps(record, indent=2) + '\n')
    print('Original %d launch jobs preserved; cache scoping and ARM64 signature passed' % len(before['LaunchDaemons']))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--launchd-cache', type=Path, default=ROOT / 'out/pearl/gpu-userspace/launchd-original.plist')
    parser.add_argument('--out', type=Path, default=ROOT / 'out/pearl/statusbar-userspace')
    args = parser.parse_args()
    verify(args.launchd_cache, args.out)
