#!/usr/bin/env python3
"""Build Pearl3DBench with timing diagnostics, preserving its installed identity."""
import hashlib
import json
import plistlib
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SDK = Path('/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk')
LDID = Path('/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid')
SOURCE = Path(__file__).with_name('main.mm')
BASE = ROOT / 'out/pearl/staging/Pearl3DBench.app'
OUT = ROOT / 'out/pearl/bench3d-timing'
APP = OUT / 'Pearl3DBench.app'


def main():
    APP.mkdir(parents=True, exist_ok=True)
    for name in ('Info.plist', 'AppIcon60x60@2x.png'):
        shutil.copy2(BASE / name, APP / name)
    entitlements = subprocess.check_output([str(LDID), '-e', str(BASE / 'Pearl3DBench')])
    plistlib.loads(entitlements)
    ent = OUT / 'entitlements.plist'
    ent.write_bytes(entitlements)
    binary = APP / 'Pearl3DBench'
    subprocess.run([
        '/usr/bin/clang-23', '-target', 'arm64-apple-ios16.0', '-isysroot', str(SDK),
        '-O2', '-g0', '-std=c++17', '-nostdinc++', '-isystem', str(SDK / 'usr/include/c++/v1'),
        '-fobjc-arc', '-Wall', '-Wextra', '-Wno-unused-parameter',
        '-fuse-ld=lld', '-B/usr/bin', '-Wl,-adhoc_codesign',
        str(SOURCE), str(SOURCE.with_name('padding-probe.mm')),
        '-lobjc', '-lc++', '-framework', 'UIKit', '-framework', 'Foundation',
        '-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'CoreGraphics',
        '-framework', 'IOSurface',
        '-o', str(binary),
    ], check=True)
    subprocess.run([str(LDID), '-Cadhoc', '-S' + str(ent), str(binary)], check=True)
    receipt = {
        'source_sha256': hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
        'probe_source_sha256': hashlib.sha256(SOURCE.with_name('padding-probe.mm').read_bytes()).hexdigest(),
        'executable_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
        'executable_bytes': binary.stat().st_size,
        'log_path': '/private/var/tmp/pearl-bench3d-timing.jsonl',
    }
    (OUT / 'build.json').write_text(json.dumps(receipt, indent=2) + chr(10))
    print(json.dumps(receipt, indent=2))


if __name__ == '__main__':
    main()
