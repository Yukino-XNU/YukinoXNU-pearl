#!/usr/bin/env python3
"""Build the bounded wallpaper discovery probe without legacy repair options."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import subprocess

ROOT = Path(__file__).resolve().parents[2]
LIBRARY = '/usr/lib/pearl/libpearl-wallpaper-live61.dylib'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--sdk', type=Path, default=Path('/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk'))
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    source = ROOT / 'build/pearl-wallpaper/discovery-only.m'
    binary = args.output.resolve() / Path(LIBRARY).name
    command = ['/usr/bin/clang-23', '-target', 'arm64-apple-ios16.0',
               '-isysroot', str(args.sdk.resolve()), '-dynamiclib', '-O2', '-g0',
               '-fobjc-arc', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror',
               '-fuse-ld=lld', '-B/usr/bin', '-Wl,-adhoc_codesign',
               '-Wl,-install_name,' + LIBRARY, str(source),
               '-framework', 'Foundation', '-lobjc', '-o', str(binary)]
    subprocess.run(command, check=True, cwd=ROOT)
    entitlements = args.output / 'empty-entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({}))
    signer = '/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid'
    subprocess.run([signer, '-S' + str(entitlements.resolve()), str(binary)], check=True)
    assert plistlib.loads(subprocess.check_output([signer, '-e', str(binary)])) == {}
    spec = importlib.util.spec_from_file_location('verify', ROOT / 'build/pearl-statusbar/prepare.py')
    verifier = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(verifier)
    verifier.LIBRARY = LIBRARY
    signature = verifier.verify_macho(binary)
    data = binary.read_bytes()
    assert b'discovery-only v1 loaded' in data
    for forbidden in (b'fetchActivePosterConfiguration:', b'registerExtensionPoint:',
                      b'registerPlugin:', b'method_setImplementation',
                      b'_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:'):
        assert forbidden not in data, forbidden
    receipt = dict(library=LIBRARY, sha256=hashlib.sha256(data).hexdigest(), bytes=len(data),
                   sources={str(source.relative_to(ROOT)): hashlib.sha256(source.read_bytes()).hexdigest()},
                   command=command, signature=signature, entitlements={},
                   scope='two registry samples and gallery discovery queries; diagnostic log writes only',
                   changes_wallpaper_or_registry=False, deployed=False, hardware_verified=False)
    (args.output / 'verification.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps(receipt, indent=2))


if __name__ == '__main__':
    main()
