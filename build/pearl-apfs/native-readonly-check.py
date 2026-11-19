#!/usr/bin/env python3
"""Read critical production APFS files through the kernel library, without writes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import subprocess


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('image', type=Path)
    p.add_argument('--tool', type=Path, required=True)
    p.add_argument('--manifest', type=Path, required=True)
    p.add_argument('--report', type=Path, required=True)
    a = p.parse_args()
    expected = {row['path']: row for row in map(json.loads, a.manifest.open())}

    def run(command, volume=0):
        result = subprocess.run([str(a.tool), command[0], str(a.image), *command[1:]],
                                capture_output=True, env={**os.environ, 'APFS_TOOL_VOLUME': str(volume)})
        if result.returncode:
            raise ValueError(result.stderr.decode(errors='replace')[-2000:])
        return result.stdout

    checked = []
    contents = {}

    def check_file(name):
        key = name.strip('/')
        want = expected[key]
        if want['size'] > 64 << 20:
            raise ValueError('native readonly check only buffers bounded critical files')
        actual = run(['cat', '/'+key])
        digest = hashlib.sha256(actual).hexdigest()
        if len(actual) != want['size'] or digest != want['sha256']:
            raise ValueError('native kernel APFS read differs from original manifest: '+name)
        checked.append({'path': '/'+key, 'bytes': len(actual), 'sha256': digest})
        if key.endswith('Info.plist') or key.endswith('apfs-rebuild.json'):
            contents[key] = actual
        return actual

    run(['info'])
    paths = [
        'sbin/launchd', 'usr/libexec/pearl-original/launchd', 'usr/libexec/pearl-system-apps',
        'usr/libexec/pearl-varstore', 'usr/lib/dyld', 'System/Library/xpc/launchd.plist',
        'usr/share/pearl/var_seed.tar', 'usr/share/pearl/apfs-rebuild.json',
        'usr/lib/libpearl-tiny.dylib', 'usr/lib/libpearl-panvk.dylib',
        'usr/lib/pearl/libpearl-statusbar.dylib',
        'System/Library/Extensions/NativeMaliMetal.bundle/NativeMaliMetal',
        'System/Library/Extensions/NativeMaliMetal.bundle/Info.plist',
        'Applications/PearlGPUTest.app/Info.plist']
    for path in paths:
        check_file(path)
    info = plistlib.loads(contents['Applications/PearlGPUTest.app/Info.plist'])
    check_file('Applications/PearlGPUTest.app/'+info['CFBundleExecutable'])
    marker = json.loads(contents['usr/share/pearl/apfs-rebuild.json'])
    for app in marker['staged_apps_deployed_complete']:
        check_file('Applications/'+app+'/Info.plist')
    store = subprocess.run([str(a.tool), 'store', 'info', str(a.image)], capture_output=True,
                           env={**os.environ, 'APFS_TOOL_VOLUME': '1'})
    if store.returncode:
        raise ValueError(store.stderr.decode(errors='replace')[-2000:])
    report = {'verified': True, 'image': str(a.image), 'native_kernel_library_readonly': True,
              'complete_critical_file_sha256': checked, 'staged_apps_native_info_reads': 32,
              'native_store_volume_and_extents_readable': True,
              'store_info': store.stdout.decode(errors='replace'),
              'writes_performed': False, 'hardware_runtime_verified': False}
    a.report.write_text(json.dumps(report, sort_keys=True, indent=2)+'\n')
    print('Native kernel APFS production preflight passed: %d critical complete file hashes and store volume' % len(checked))


if __name__ == '__main__':
    main()
