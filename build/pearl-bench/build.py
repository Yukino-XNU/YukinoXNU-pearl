#!/usr/bin/env python3
"""Build the Pearl benchmark / animation app."""
import hashlib
import json
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SDK = Path('/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk')
CLANG = Path('/usr/bin/clang-23')
LDID = Path('/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid')
SRC = ROOT / 'build/pearl-bench'
OUT = ROOT / 'out/pearl/pearl-bench'
APP = OUT / 'PearlBench.app'

SOURCES = [
    'main.m',
    'AppDelegate.m',
    'BenchViewController.m',
    'PearlTelemetry.m',
    'PearlBenchmarks.m',
    'HUDView.m',
    'Pelican2DScene.m',
    'Pelican2DViewController.m',
    'SceneKitHelpers.m',
    'Pelican3DViewController.m',
    'Carousel3DViewController.m',
]

ENTITLEMENTS = {
    'application-identifier': 'org.pearl.PearlBench',
    'com.apple.private.security.no-container': True,
    'com.apple.private.memorystatus': True,
    'com.apple.security.exception.files.absolute-path.read-write': [
        '/var/tmp/', '/private/var/tmp/', '/var/mobile/',
    ],
    'com.apple.security.exception.files.absolute-path.read-only': [
        '/System/Library/Extensions/',
    ],
    'com.apple.security.iokit-user-client-class': [
        'AGXCommandQueue', 'AGXDevice', 'AGXDeviceUserClient',
        'AGXSharedUserClient', 'MaliClient',
    ],
    'com.apple.security.exception.mach-lookup.global-name': [
        'com.apple.MTLCompilerService',
    ],
}


def main():
    if not SDK.is_dir():
        sys.exit('iOS SDK missing: ' + str(SDK))
    OUT.mkdir(parents=True, exist_ok=True)
    if APP.exists():
        shutil.rmtree(APP)
    APP.mkdir(parents=True)

    command = [
        str(CLANG), '-target', 'arm64-apple-ios16.0', '-isysroot', str(SDK),
        '-O2', '-g0', '-fobjc-arc', '-Wall', '-Wextra',
        '-Wno-unused-parameter', '-Wno-deprecated-declarations',
        '-fuse-ld=lld', '-B/usr/bin', '-Wl,-adhoc_codesign',
        '-I' + str(SRC), '-I' + str(OUT),
        *[str(SRC / name) for name in SOURCES],
        '-framework', 'UIKit', '-framework', 'Foundation',
        '-framework', 'CoreGraphics', '-framework', 'QuartzCore',
        '-framework', 'SceneKit', '-framework', 'SpriteKit',
        '-framework', 'Metal', '-framework', 'MetalPerformanceShaders',
        '-framework', 'IOKit', '-lobjc',
        '-o', str(APP / 'UnityPosterExten'),
    ]
    print(' '.join(command), flush=True)
    subprocess.run(command, check=True)

    shutil.copy2(SRC / 'Info.plist', APP / 'Info.plist')
    ent = OUT / 'PearlBench.entitlements'
    ent.write_bytes(plistlib.dumps(ENTITLEMENTS))
    subprocess.run([str(LDID), '-Cadhoc', '-S' + str(ent), str(APP / 'UnityPosterExten')], check=True)

    binary = APP / 'UnityPosterExten'
    receipt = {
        'app': str(APP.relative_to(ROOT)),
        'bundle_id': 'org.pearl.PearlBench',
        'executable_bytes': binary.stat().st_size,
        'executable_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
        'sources': {name: hashlib.sha256((SRC / name).read_bytes()).hexdigest() for name in SOURCES},
        'entitlements': ENTITLEMENTS,
    }
    (OUT / 'build.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps(receipt, indent=2), flush=True)


if __name__ == '__main__':
    main()
