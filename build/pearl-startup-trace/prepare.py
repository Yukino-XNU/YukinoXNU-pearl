#!/usr/bin/env python3
"""Build a signed fatal logger and update only the selected service environments."""
import argparse
import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
LIBRARY = '/usr/lib/pearl/libpearl-startup-trace.dylib'
JOBS = {
    '/System/Library/LaunchDaemons/com.apple.backboardd.plist': ('com.apple.backboardd', '/usr/libexec/backboardd'),
    '/System/Library/LaunchDaemons/com.apple.lsd.plist': ('com.apple.lsd', '/usr/libexec/lsd'),
    '/System/Library/LaunchDaemons/org.pearl.system-apps.plist': ('org.pearl.system-apps', '/usr/libexec/pearl-system-apps'),
}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def augment_launchd_cache(original):
    cache = plistlib.loads(original)
    if not isinstance(cache, dict) or cache.get('VersionNumber') != 7 or not isinstance(cache.get('LaunchDaemons'), dict):
        raise ValueError('original Version7 launchd cache required')
    before = copy.deepcopy(cache)
    for path, (label, executable) in JOBS.items():
        job = cache['LaunchDaemons'].get(path)
        if not isinstance(job, dict) or job.get('Label') != label or job.get('ProgramArguments', [])[:1] != [executable]:
            raise ValueError('selected service identity differs: ' + path)
        environment = job.setdefault('EnvironmentVariables', {})
        if not isinstance(environment, dict):
            raise ValueError('service environment must be a dictionary')
        previous = environment.get('DYLD_INSERT_LIBRARIES', '')
        if not isinstance(previous, str):
            raise ValueError('invalid existing dylib list')
        if LIBRARY not in previous.split(':'):
            environment['DYLD_INSERT_LIBRARIES'] = previous + (':' if previous else '') + LIBRARY
        job['StandardErrorPath'] = '/dev/console'
        job['StandardOutPath'] = '/dev/console'
    restored = copy.deepcopy(cache)
    for path in JOBS:
        restored['LaunchDaemons'][path] = before['LaunchDaemons'][path]
    if restored != before:
        raise ValueError('unrelated launchd content changed')
    return plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False)


def prepare(output, sdk):
    output.mkdir(parents=True, exist_ok=True)
    if not (sdk / 'SDKSettings.json').is_file():
        raise ValueError('iPhoneOS SDK required')
    temporary = output / 'compiler-temp'
    temporary.mkdir(exist_ok=True)
    environment = {**os.environ, 'TMPDIR': str(temporary)}
    binary = output / 'libpearl-startup-trace.dylib'
    command = ['/usr/bin/clang-23', '-target', 'arm64-apple-ios16.0', '-isysroot', str(sdk),
               '-dynamiclib', '-O2', '-g0', '-fobjc-arc', '-fvisibility=hidden',
               '-Wall', '-Wextra', '-Werror', '-fuse-ld=lld', '-B/usr/bin',
               '-Wl,-adhoc_codesign', '-Wl,-install_name,' + LIBRARY,
               str(HERE / 'trace.m'), '-framework', 'Foundation', '-lobjc', '-o', str(binary)]
    subprocess.run(command, check=True, env=environment)
    entitlements = output / 'entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({}))
    signer = '/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid'
    subprocess.run([signer, '-S' + str(entitlements), str(binary)], check=True, env=environment)
    spec = importlib.util.spec_from_file_location('pearl_trace_macho', ROOT / 'build/pearl-statusbar/prepare.py')
    checker = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(checker)
    checker.LIBRARY = LIBRARY
    checked = checker.verify_macho(binary)
    record = {'file': binary.name, 'path': LIBRARY, 'mode': '0755', 'uid': 0, 'gid': 0,
              'bytes': binary.stat().st_size, 'sha256': sha(binary)}
    manifest = {'files': [record], 'jobs': list(JOBS), 'macho': checked,
                'behavior': 'fatal assertions and uncaught exceptions logged, original termination retained',
                'original_apple_binaries_modified': False, 'hardware_verified': False,
                'sources': {p.name: sha(p) for p in HERE.iterdir() if p.suffix in ('.py', '.m')},
                'compile_command': command}
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print('Signed startup logger:', binary, record['sha256'], flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=ROOT / 'out/pearl/apfs-a4-startup-trace')
    parser.add_argument('--sdk', type=Path, default=Path('/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk'))
    args = parser.parse_args()
    prepare(args.out.resolve(), args.sdk.resolve())
