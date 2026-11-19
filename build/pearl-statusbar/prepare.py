#!/usr/bin/env python3
"""Build a signed iOS battery offset shim; merge only the SpringBoard job."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import plistlib
import re
import struct
import subprocess

SOURCE = Path(__file__).resolve().parent
ROOT = SOURCE.parent.parent
LIBRARY = '/usr/lib/pearl/libpearl-statusbar.dylib'
JOB = '/System/Library/LaunchDaemons/com.apple.SpringBoard.plist'
PROGRAM = '/System/Library/CoreServices/SpringBoard.app/SpringBoard'


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def augment_launchd_cache(original):
    """Preserve every other job/field, including an already merged GPU job."""
    cache = plistlib.loads(original)
    if not isinstance(cache, dict) or cache.get('VersionNumber') != 7:
        raise ValueError('expected the original iOS Version7 launchd cache')
    jobs = cache.get('LaunchDaemons')
    if not isinstance(jobs, dict) or JOB not in jobs:
        raise ValueError('original SpringBoard launch job is missing')
    job = jobs[JOB]
    if not isinstance(job, dict) or job.get('Label') != 'com.apple.SpringBoard' or job.get('ProgramArguments') != [PROGRAM]:
        raise ValueError('unexpected SpringBoard launch job identity')
    before = copy.deepcopy(cache)
    had_environment = 'EnvironmentVariables' in job
    environment = job.setdefault('EnvironmentVariables', {})
    if not isinstance(environment, dict):
        raise ValueError('SpringBoard environment is not a dictionary')
    previous = environment.get('DYLD_INSERT_LIBRARIES', '')
    if not isinstance(previous, str):
        raise ValueError('SpringBoard DYLD_INSERT_LIBRARIES is not a string')
    if LIBRARY in previous.split(':'):
        return original
    environment['DYLD_INSERT_LIBRARIES'] = previous + (':' if previous else '') + LIBRARY
    restored = copy.deepcopy(cache)
    if had_environment:
        restored['LaunchDaemons'][JOB]['EnvironmentVariables'] = before['LaunchDaemons'][JOB]['EnvironmentVariables']
    else:
        del restored['LaunchDaemons'][JOB]['EnvironmentVariables']
    if restored != before:
        raise ValueError('cache merge changed unrelated content')
    return plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False)


def verify_macho(binary):
    """Verify ARM64/iOS dylib identity and every native SHA256 code page."""
    data = binary.read_bytes()
    if len(data) < 32:
        raise ValueError('truncated Mach-O')
    magic, cpu, subtype, kind, count, commands = struct.unpack_from('<6I', data)
    if (magic, cpu, subtype, kind) != (0xfeedfacf, 0x100000c, 0, 6):
        raise ValueError('expected a plain ARM64 dylib')
    at, signatures, install_names, platforms, dependencies = 32, [], [], [], []
    if commands > len(data) - at:
        raise ValueError('load commands exceed file')
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, at)
        if size < 8 or size % 8 or at + size > 32 + commands:
            raise ValueError('invalid Mach-O load command')
        if cmd == 0x1d:
            signatures.append(struct.unpack_from('<II', data, at + 8))
        elif cmd == 0x32:
            platforms.append(struct.unpack_from('<III', data, at + 8))
        elif cmd in (0xd, 0xc, 0x80000018):
            offset = struct.unpack_from('<I', data, at + 8)[0]
            if not 24 <= offset < size:
                raise ValueError('invalid dylib name offset')
            name = data[at + offset:at + size].split(b'\0', 1)[0].decode()
            (install_names if cmd == 0xd else dependencies).append(name)
        at += size
    if at != 32 + commands or install_names != [LIBRARY] or len(signatures) != 1:
        raise ValueError('unexpected dylib identity/signature commands')
    if len(platforms) != 1 or platforms[0][0] != 2 or platforms[0][1] != 0x100000:
        raise ValueError('expected iOS 16.0 deployment target')
    offset, length = signatures[0]
    if offset + length > len(data) or length < 12:
        raise ValueError('invalid signature range')
    signature = data[offset:offset + length]
    magic, total, slots = struct.unpack_from('>III', signature)
    if magic != 0xfade0cc0 or total > length or 12 + slots * 8 > total:
        raise ValueError('invalid signature superblob')
    directories = []
    for i in range(slots):
        slot, start = struct.unpack_from('>II', signature, 12 + 8 * i)
        if start + 8 > total:
            raise ValueError('invalid signature slot offset')
        blob_magic, blob_length = struct.unpack_from('>II', signature, start)
        if blob_length < 8 or start + blob_length > total:
            raise ValueError('invalid signature slot size')
        if blob_magic != 0xfade0c02 or not (slot == 0 or 0x1000 <= slot <= 0x1005):
            continue
        cd = signature[start:start + blob_length]
        if len(cd) < 44 or cd[36:38] != bytes((32, 2)):
            continue
        hash_offset, _, specials, pages, limit = struct.unpack_from('>IIIII', cd, 16)
        page_bytes = 1 << cd[39]
        if not 4096 <= page_bytes <= 65536 or limit != offset or pages != (limit + page_bytes - 1) // page_bytes:
            raise ValueError('unexpected CodeDirectory coverage')
        if hash_offset < specials * 32 or hash_offset + pages * 32 > len(cd):
            raise ValueError('invalid CodeDirectory hashes')
        for page in range(pages):
            digest = hashlib.sha256(data[page * page_bytes:min((page + 1) * page_bytes, limit)]).digest()
            if digest != cd[hash_offset + page * 32:hash_offset + (page + 1) * 32]:
                raise ValueError('code page signature mismatch')
        directories.append({'cdhash': hashlib.sha256(cd).digest()[:20].hex(),
                            'verified_code_pages': pages, 'page_bytes': page_bytes})
    if not directories:
        raise ValueError('native SHA256 CodeDirectory required')
    return {'architecture': 'arm64', 'file_type': 'MH_DYLIB', 'install_name': LIBRARY,
            'platform': 'iOS', 'minimum_os': '16.0', 'sdk_version_raw': platforms[0][2],
            'dependencies': dependencies, 'code_signatures': directories}


def prepare(output, sdk, launchd_cache=None):
    output.mkdir(parents=True, exist_ok=True)
    if not (sdk / 'SDKSettings.json').is_file():
        raise ValueError('iPhoneOS SDK required')
    binary = output / 'libpearl-statusbar.dylib'
    entitlements = output / 'entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({}))
    command = ['/usr/bin/clang-23', '-target', 'arm64-apple-ios16.0', '-isysroot', str(sdk),
               '-dynamiclib', '-O2', '-g0', '-fobjc-arc', '-fvisibility=hidden',
               '-Wall', '-Wextra', '-Werror', '-fuse-ld=lld', '-B/usr/bin',
               '-I' + str(ROOT / 'application/include'),
               '-Wl,-adhoc_codesign', '-Wl,-install_name,' + LIBRARY,
               str(SOURCE / 'shim.m'), '-framework', 'UIKit', '-framework', 'QuartzCore',
               '-framework', 'Foundation', '-framework', 'CoreGraphics', '-framework', 'IOKit',
               '-lobjc', '-o', str(binary)]
    subprocess.run(command, check=True)
    signer = '/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid'
    subprocess.run([signer, '-S' + str(entitlements), str(binary)], check=True)
    if plistlib.loads(subprocess.check_output([signer, '-e', str(binary)])) != {}:
        raise ValueError('unexpected shim entitlements')
    checked = verify_macho(binary)
    files = [{'source': str(binary), 'path': LIBRARY, 'uid': 0, 'gid': 0, 'mode': 0o755,
              'sha256': sha(binary), 'bytes': binary.stat().st_size}]
    policy = dict(re.findall(r'^#define PEARL_STATUSBAR_([A-Z_]+) (\d+(?:\.\d+)?)$',
                             (SOURCE / 'policy.h').read_text(), re.M))
    offset = -float(policy['PIXELS'])
    manifest = {'firmware_version': '16.7.16', 'firmware_build': '20H392', 'device_class': 'd22ap',
                'sdk': str(sdk), 'raster_pixel_offset_x': offset,
                'point_offset_formula': f'{offset:g} / window.screen.scale',
                'physical_pixel_offset_x_1125x2436_to_1080x2460':
                    offset * float(policy['VIEWPORT_WIDTH']) / float(policy['RASTER_WIDTH']),
                'minimum_physical_right_inset_pixels': float(policy['MIN_RIGHT_PIXELS']),
                'process': 'SpringBoard', 'class_priority': ['_UIStatusBarBatteryItemView', 'UIStatusBarBatteryItemView'],
                'animation_key': 'org.pearl.statusbar.battery.offset.v1',
                'animation': 'constant paused additive transform.translation.x; same key per layer',
                'model_layout_modified': False, 'original_apple_binaries_modified': False,
                'app_process_injection': False, 'hardware_verified': False,
                'runtime_confirmation': 'syslog: PearlStatusBar: loaded in SpringBoard; PearlStatusBar: hooked <class>',
                'files': files, 'macho': checked, 'signed_entitlements': {},
                'sources': {p.name: sha(p) for p in sorted(SOURCE.iterdir()) if p.suffix in ('.m', '.h', '.py', '.c')},
                'compile_command': command}
    if launchd_cache:
        original = launchd_cache.read_bytes()
        updated = augment_launchd_cache(original)
        (output / 'launchd-input.plist').write_bytes(original)
        target = output / 'launchd-statusbar.plist'
        target.write_bytes(updated)
        files.append({'source': str(target), 'path': '/System/Library/xpc/launchd.plist',
                      'uid': 0, 'gid': 0, 'mode': 0o644, 'sha256': sha(target), 'bytes': len(updated)})
        manifest['cache_merge'] = {'job': JOB, 'field': 'EnvironmentVariables.DYLD_INSERT_LIBRARIES',
                                   'input_sha256': hashlib.sha256(original).hexdigest(),
                                   'output_sha256': sha(target), 'unrelated_fields_preserved': True,
                                   'job_count': len(plistlib.loads(updated)['LaunchDaemons'])}
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print('Prepared signed ARM64 battery shim:', binary, 'sha256=' + sha(binary), flush=True)
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=ROOT / 'out/pearl/statusbar-userspace')
    parser.add_argument('--sdk', type=Path, default=Path('/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk'))
    parser.add_argument('--launchd-cache', type=Path)
    args = parser.parse_args()
    prepare(args.out.resolve(), args.sdk.resolve(), args.launchd_cache)


if __name__ == '__main__':
    main()
