#!/usr/bin/env python3
"""Build/sign live61 diagnostics and a scoped, exact-cache VFS installation asset."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import zlib

ROOT = Path(__file__).resolve().parents[2]
LIBRARY = '/usr/lib/pearl/libpearl-wallpaper-live61.dylib'
PREVIOUS_LIBRARY = '/usr/lib/pearl/libpearl-wallpaper-h20.dylib'
CACHE = '/System/Library/xpc/launchd.plist'
POSTER_JOBS = {
    '/System/Library/LaunchAngels/com.apple.PosterBoard.plist',
    '/System/Library/LaunchAngels/com.apple.PaperBoard.plist',
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def decode_include(source, name):
    found = re.search(r'static const unsigned char ' + name +
                      r'_data\[\].*?=\s*\{(.*?)\};', source, re.S)
    if not found:
        raise ValueError('missing baseline asset ' + name)
    data = bytes(int(v, 16) for v in re.findall(r'0x([0-9a-fA-F]{2})', found[1]))
    stream = zlib.decompressobj()
    raw = stream.decompress(data, 16 * 1024 * 1024)
    if not stream.eof or stream.unused_data or stream.unconsumed_tail:
        raise ValueError('invalid/oversized baseline asset ' + name)
    return raw


def update_cache(original):
    base = plistlib.loads(original)
    updated = copy.deepcopy(base)
    if base.get('VersionNumber') != 7 or not isinstance(base.get('LaunchDaemons'), dict):
        raise ValueError('expected the captured Version7 launchd cache')
    changed = []
    for key in sorted(POSTER_JOBS):
        job = updated['LaunchDaemons'].get(key)
        if not isinstance(job, dict):
            raise ValueError('missing captured poster job ' + key)
        environment = job.setdefault('EnvironmentVariables', {})
        libraries = environment.get('DYLD_INSERT_LIBRARIES', '').split(':')
        if any(v and v not in (PREVIOUS_LIBRARY, LIBRARY) for v in libraries):
            raise ValueError('unexpected poster insertion setting ' + key)
        environment['DYLD_INSERT_LIBRARIES'] = LIBRARY
        if job != base['LaunchDaemons'][key]:
            changed.append(key)
    restored = copy.deepcopy(updated)
    for key in POSTER_JOBS:
        restored['LaunchDaemons'][key] = base['LaunchDaemons'][key]
    if restored != base:
        raise ValueError('cache changes escaped the two poster jobs')
    data = plistlib.dumps(updated, fmt=plistlib.FMT_BINARY, sort_keys=False)
    if plistlib.loads(data) != updated:
        raise ValueError('launchd cache round trip failed')
    return data, changed


def interpose_bytes(data):
    if struct.unpack_from('<I', data)[0] != 0xfeedfacf:
        raise ValueError('expected a thin native Mach-O')
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<II', data, at)
        if command == 0x19:  # LC_SEGMENT_64
            for i in range(struct.unpack_from('<I', data, at + 64)[0]):
                section = at + 72 + i * 80
                if data[section:section+16].rstrip(b'\0') == b'__interpose':
                    return struct.unpack_from('<Q', data, section + 40)[0]
        at += size
    raise ValueError('missing diagnostic interposition table')


def encode_asset(name, path, data, mode):
    packed = zlib.compress(data, 9)
    if zlib.decompress(packed) != data:
        raise ValueError('asset compression mismatch')
    lines = [f'static const unsigned char {name}_data[] __attribute__((section("__DATA,__pearl_install"))) = {{']
    lines += ['    ' + ','.join(f'0x{v:02x}' for v in packed[i:i+24]) + ','
              for i in range(0, len(packed), 24)]
    lines += ['};', f'static const struct pearl_gpu_asset {name} = {{',
              f'    "{path}", {name}_data, sizeof({name}_data), {len(data)}, {mode},', '};']
    return '\n'.join(lines) + '\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline-include', type=Path, required=True,
                        help='immutable live60 media include, retained separately from the output')
    parser.add_argument('--sdk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--include', type=Path, required=True,
                        help='generated device include; updated only after signing/validation')
    provider_mode = parser.add_mutually_exclusive_group()
    provider_mode.add_argument('--register-providers', action='store_true',
                               help='include the scoped SpringBoard poster registration probe')
    provider_mode.add_argument('--probe-poster-host', action='store_true',
                               help='observe PosterBoard discovery and its signed host entitlement')
    provider_mode.add_argument('--repair-poster-descriptor', action='store_true',
                               help='repair the known unflattened stock PosterKit extension point')
    parser.add_argument('--seed-legacy-poster', action='store_true',
                        help='allow first-time LegacyPoster selection when the poster store is empty')
    parser.add_argument('--probe-wallpaper-rebuild', action='store_true',
                        help='inspect the stock wallpaper inventory without rebuilding')
    parser.add_argument('--retry-poster-discovery', action='store_true',
                        help='retry an empty PosterBoard query through native ExtensionKit discovery')
    args = parser.parse_args()
    if args.seed_legacy_poster and not (args.register_providers or args.repair_poster_descriptor):
        parser.error('--seed-legacy-poster requires --register-providers or --repair-poster-descriptor')
    if args.probe_wallpaper_rebuild and not args.repair_poster_descriptor:
        parser.error('--probe-wallpaper-rebuild requires --repair-poster-descriptor')
    if args.retry_poster_discovery and not args.register_providers:
        parser.error('--retry-poster-discovery requires --register-providers')
    if args.baseline_include.resolve() == args.include.resolve():
        parser.error('baseline include must be a separately retained file')
    source = args.baseline_include.read_text()
    if '#define PEARL_WALLPAPER_MEDIA_FALLBACK 1' in source:
        previous = decode_include(source, 'wallpaper_media_cache_original')
        fallback = decode_include(source, 'wallpaper_media_cache_fallback')
    else:
        previous = decode_include(source, 'wallpaper_media_cache_update')
        fallback = decode_include(source, 'wallpaper_media_cache_original')
    # Both accepted originals are exact live60 inputs, without broader VFS rules.
    if sha(previous) != 'c7ff0c0d0132f6140507b28c4d57e8984a89d9536f8ed37f78347153b89a4651':
        raise ValueError('unexpected live60 prepared cache')
    if sha(fallback) != '810070302b5c4d7c5f00bdc8df20aaea2dd33cd8342d2402fcdf7ff6397d374c':
        raise ValueError('unexpected live60 captured cache')
    updated, changed = update_cache(previous)
    # Compare the fallback semantically as well: only poster jobs may differ.
    expected = plistlib.loads(updated)
    captured = plistlib.loads(fallback)
    for key in POSTER_JOBS:
        expected['LaunchDaemons'][key] = captured['LaunchDaemons'][key]
    if expected != captured:
        raise ValueError('fallback cache differs outside poster jobs')
    args.output.mkdir(parents=True, exist_ok=True)
    binary = args.output / 'libpearl-wallpaper-live61.dylib'
    sources = [ROOT / 'build/pearl-wallpaper/mediaserver-prewarm.m',
               ROOT / 'build/pearl-wallpaper/poster-diagnostics.m']
    probe_flags = []
    observe_poster_host = args.probe_poster_host or args.repair_poster_descriptor
    if args.register_providers or observe_poster_host:
        sources.append(ROOT / 'build/pearl-wallpaper/springboard-diag.m')
        probe_flags = ['-framework', 'UIKit']
    if args.register_providers:
        probe_flags.append('-DPEARL_RESTORE_POSTER_POINT=1')
    if observe_poster_host:
        probe_flags.extend(['-DPEARL_PROBE_POSTER_HOST=1', '-framework', 'Security'])
    if args.repair_poster_descriptor:
        probe_flags.extend(['-DPEARL_REPAIR_POSTER_DESCRIPTOR=1',
                            '-framework', 'CoreGraphics', '-framework', 'IOSurface'])
    if args.seed_legacy_poster:
        probe_flags.append('-DPEARL_SEED_LEGACY_POSTER=1')
    if args.probe_wallpaper_rebuild:
        probe_flags.append('-DPEARL_PROBE_WALLPAPER_REBUILD=1')
    if args.retry_poster_discovery:
        probe_flags.append('-DPEARL_RETRY_POSTER_DISCOVERY=1')
    command = ['/usr/bin/clang-23', '-target', 'arm64-apple-ios16.0',
               '-isysroot', str(args.sdk.resolve()), '-dynamiclib', '-O2', '-g0',
               '-fobjc-arc', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror',
               '-fuse-ld=lld', '-B/usr/bin', '-I' + str(ROOT / 'application/include'),
               '-Wl,-adhoc_codesign', '-Wl,-install_name,' + LIBRARY,
               *map(str, sources), '-framework', 'Foundation', '-framework', 'IOKit', *probe_flags,
               '-lobjc', '-o', str(binary)]
    subprocess.run(command, check=True, cwd=ROOT)
    entitlements = args.output / 'empty-entitlements.plist'
    entitlements.write_bytes(plistlib.dumps({}))
    subprocess.run(['/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid',
                    '-S' + str(entitlements), str(binary)], check=True, cwd=ROOT)
    spec = importlib.util.spec_from_file_location('pearl_verify', ROOT / 'build/pearl-statusbar/prepare.py')
    verifier = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(verifier)
    verifier.LIBRARY = LIBRARY
    signature = verifier.verify_macho(binary)
    data = binary.read_bytes()
    if interpose_bytes(data) != 5 * 16:
        raise ValueError('expected three os_log hooks plus assert/exception chaining')
    for marker in [b'poster diagnostics loaded live61', b'assert line=', b'NSException name=']:
        if marker not in data:
            raise ValueError('missing diagnostic evidence ' + repr(marker))
    if observe_poster_host and b'poster host entitlement:' not in data:
        raise ValueError('missing PosterBoard host entitlement probe')
    if args.repair_poster_descriptor and b'poster descriptor repair: accepted=' not in data:
        raise ValueError('missing PosterKit descriptor repair')
    if args.repair_poster_descriptor and b'wallpaper snapshot: encoder repair enabled' not in data:
        raise ValueError('missing wallpaper snapshot encoder repair')
    if args.repair_poster_descriptor and b'legacy wallpaper migration: cleanup repair enabled' not in data:
        raise ValueError('missing legacy wallpaper migration cleanup repair')
    if args.repair_poster_descriptor and b'wallpaper editor: preview deadline enabled' not in data:
        raise ValueError('missing wallpaper editor preview deadline')
    if args.probe_wallpaper_rebuild and b'wallpaper rebuild preflight: native system inventory started' not in data:
        raise ValueError('missing wallpaper rebuild preflight')
    include = '/* Generated by build/pearl-wallpaper/prepare-diagnostics.py: live61. */\n'
    include += '#define PEARL_WALLPAPER_MEDIA_FALLBACK 1\n'
    for name, path, raw, mode in [
        ('wallpaper_media_binary', LIBRARY, data, 0o755),
        ('wallpaper_media_cache_original', CACHE, previous, 0o644),
        ('wallpaper_media_cache_fallback', CACHE, fallback, 0o644),
        ('wallpaper_media_cache_update', CACHE + '.pearl-wallpaper-live61-stage', updated, 0o644),
    ]:
        include += encode_asset(name, path, raw, mode)
    args.include.parent.mkdir(parents=True, exist_ok=True)
    args.include.write_text(include)
    (args.output / 'launchd-live60.plist').write_bytes(previous)
    (args.output / 'launchd-live61.plist').write_bytes(updated)
    (args.output / 'compile-command.json').write_text(json.dumps(command, indent=2) + '\n')
    receipt = {
        'candidate': 'live61', 'library': LIBRARY, 'bytes': len(data), 'sha256': sha(data),
        'signature': signature, 'interpose_entries': 5, 'changed_jobs': changed,
        'cache_original_sha256': sha(previous), 'cache_fallback_sha256': sha(fallback),
        'cache_updated_sha256': sha(updated), 'only_poster_jobs_changed': True,
        'include_sha256': sha(include.encode()),
        'sources': {str(p.relative_to(ROOT)): sha(p.read_bytes()) for p in sources},
        'constructor_marker': 'poster diagnostics loaded live61',
        'normal_log_limit_per_process': 100, 'critical_log_limit_per_process': 64,
        'constructor_limit_per_process': 1,
        'repairs_stock_poster_point': args.register_providers,
        'probes_poster_host_entitlement': observe_poster_host,
        'repairs_poster_descriptor': args.repair_poster_descriptor,
        'probes_wallpaper_rebuild': args.probe_wallpaper_rebuild,
        'seeds_empty_legacy_poster_store': args.seed_legacy_poster,
        'retries_empty_poster_discovery': args.retry_poster_discovery,
        'suppresses_assertions_or_exceptions': False, 'loaded_on_hardware': False,
    }
    (args.output / 'verification.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps({k: receipt[k] for k in ('candidate', 'library', 'bytes', 'sha256',
                                            'interpose_entries', 'changed_jobs')}, indent=2))


if __name__ == '__main__':
    main()
