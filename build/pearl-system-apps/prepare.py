#!/usr/bin/env python3
"""Build a pinned original-system-app deployment/registration tool locally."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import subprocess

ROOT = Path(__file__).resolve().parents[2]
NAMES = frozenset('AppleTV Books Bridge Calculator Compass Contacts FaceTime Files FindMy Fitness Freeform Health Home Magnifier Maps Measure MobileCal MobileMail MobileNotes MobileStore MobileTimer Music News Passbook Podcasts Reminders SequoiaTranslator Shortcuts Stocks Tips VoiceMemos Weather'.split())
VERSION = '16.7.16'
BUILD = '20H392'


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def safe_name(value):
    return isinstance(value, str) and bool(value) and len(value) <= 255 and value.isascii() and '/' not in value and value not in ('.', '..')


def identity(value):
    return isinstance(value, str) and bool(re.fullmatch(r'com\.apple\.[A-Za-z0-9_.-]+', value))


def read_info(row):
    path = ROOT / row['source_info_plist']
    if path.is_symlink() or not path.resolve().is_relative_to(ROOT / 'out/pearl/userland-audit/source-info'):
        raise ValueError('unsafe original Info path')
    data = path.read_bytes()
    expected = row.get('source_info_sha256', row.get('info_sha256'))
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError('original Info changed: ' + str(path))
    info = plistlib.loads(data)
    if info.get('CFBundleIdentifier') != row['id'] or info.get('CFBundleExecutable') != row['executable']:
        raise ValueError('original Info identity differs')
    return data, info


def asset(row):
    data, _ = read_info(row)
    if not identity(row['id']) or not safe_name(row['executable']):
        raise ValueError('invalid original app identity')
    if row['executable_magic'] != 'cffaedfe' or not 0 < row['executable_bytes'] <= 256 << 20:
        raise ValueError('native ARM64 executable required')
    if not 0 < len(data) <= 4 << 20:
        raise ValueError('invalid Info size')
    if not re.fullmatch('[0-9a-f]{64}', row['executable_sha256']):
        raise ValueError('invalid executable digest')
    return {'identifier': row['id'], 'executable': row['executable'],
            'info_bytes': len(data), 'info_sha256': hashlib.sha256(data).hexdigest(),
            'executable_bytes': row['executable_bytes'], 'executable_sha256': row['executable_sha256']}


def load_specs(inventory):
    pin = json.loads((ROOT / 'ipsw/source.json').read_text())
    data = json.loads(inventory.read_text())
    if pin['build'] != BUILD or pin['version'] != VERSION or data['firmware'] != pin or not data.get('os_sha256_verified'):
        raise ValueError('verified original 20H392 firmware inventory required')
    rows = data['staged_apps']
    if len(rows) != 32 or {r['name'] for r in rows} != {n + '.app' for n in NAMES}:
        raise ValueError('exact original staged app set required')
    specs = []
    identifiers = set()
    for row in sorted(rows, key=lambda r: r['name']):
        if not safe_name(row['name']) or row.get('encrypted_text') or row.get('cpu') != 0x100000c or row.get('subtype') != 0:
            raise ValueError('original plain ARM64 app required')
        if not row.get('code_directories') or any(cd['bad_code_slots'] != 0 for cd in row['code_directories']):
            raise ValueError('original code slots not verified')
        if (type(row.get('files')) is not int or not 0 < row['files'] <= 20000 or
                type(row.get('bytes')) is not int or not 0 < row['bytes'] <= 1 << 30):
            raise ValueError('verified original full-package file/byte inventory required')
        main = asset(row)
        if main['identifier'] in identifiers:
            raise ValueError('duplicate app identifier')
        identifiers.add(main['identifier'])
        if 'plugins' not in row:
            raise ValueError('original embedded-plugin inventory required')
        plugins = []
        seen = set()
        for plugin in row['plugins']:
            parts = plugin['path'].split('/')
            if len(parts) != 2 or parts[0] not in ('PlugIns', 'Extensions') or not safe_name(parts[1]) or not parts[1].endswith('.appex'):
                raise ValueError('invalid original plugin path')
            value = asset(plugin)
            if value['identifier'] in seen:
                raise ValueError('duplicate plugin identifier')
            seen.add(value['identifier'])
            plugins.append({'path': plugin['path'], 'asset': value})
        minimum_files = 2 + 2 * len(plugins)
        minimum_bytes = main['info_bytes'] + main['executable_bytes'] + sum(
            p['asset']['info_bytes'] + p['asset']['executable_bytes'] for p in plugins)
        if row['files'] < minimum_files or row['bytes'] < minimum_bytes:
            raise ValueError('full-package inventory cannot omit pinned assets')
        specs.append({'name': row['name'], 'asset': main, 'plugins': plugins,
                      'files': row['files'], 'bytes': row['bytes']})
    return specs


def initializer(value):
    def digest_values(text):
        return '{' + ','.join(str(x) for x in bytes.fromhex(text)) + '}'
    return '{' + ','.join([json.dumps(value['identifier']), json.dumps(value['executable']),
                          str(value['info_bytes']), digest_values(value['info_sha256']),
                          str(value['executable_bytes']), digest_values(value['executable_sha256'])]) + '}'


def header(specs):
    lines = ['/* Generated from verified original 20H392 packages. */', '#pragma once', '#include <stddef.h>', '#include <stdint.h>',
             'struct pearl_sa_asset { const char *identifier,*executable; size_t info_bytes; unsigned char info_sha256[32]; size_t executable_bytes; unsigned char executable_sha256[32]; };',
             'struct pearl_sa_plugin { const char *path; struct pearl_sa_asset asset; };',
             'struct pearl_sa_spec { const char *name; struct pearl_sa_asset asset; const struct pearl_sa_plugin *plugins; unsigned plugin_count,files; uint64_t bytes; };',
             '#define PEARL_SYSTEM_APPS_VERSION ' + json.dumps(VERSION), '#define PEARL_SYSTEM_APPS_BUILD ' + json.dumps(BUILD), '#define PEARL_SYSTEM_APPS_COUNT 32']
    for i, spec in enumerate(specs):
        if spec['plugins']:
            lines.append('static const struct pearl_sa_plugin pearl_sa_plugins_%d[]={' % i)
            lines.extend('{' + json.dumps(p['path']) + ',' + initializer(p['asset']) + '},' for p in spec['plugins'])
            lines.append('};')
    lines.append('static const struct pearl_sa_spec pearl_system_apps[PEARL_SYSTEM_APPS_COUNT]={')
    for i, spec in enumerate(specs):
        plugins = 'pearl_sa_plugins_%d' % i if spec['plugins'] else 'NULL'
        lines.append('{' + json.dumps(spec['name']) + ',' + initializer(spec['asset']) + ',' + plugins + ',' +
                     str(len(spec['plugins'])) + ',' + str(spec['files']) + ',' + str(spec['bytes']) + 'ULL},')
    lines.append('};')
    return '\n'.join(lines) + '\n'


def prepare(inventory, output, sdk, compile_tool=True):
    specs = load_specs(inventory)
    output.mkdir(parents=True, exist_ok=True)
    (output / 'pearl-system-apps-assets.h').write_text(header(specs))
    entitlements = {'platform-application': True,
        'com.apple.private.mobileinstall.allowedSPI': ['InstallForLaunchServices'],
        'com.apple.private.coreservices.can-register-install-results': True,
        'com.apple.private.coreservices.can-send-install-notifications': True,
        'com.apple.private.coreservices.canmapbundleidtouuid': True,
        'com.apple.private.coreservices.canmaplsdatabase': True,
        'com.apple.private.coreservices.lsaw': True}
    entitlement_file = output / 'registrar-entitlements.plist'
    entitlement_file.write_bytes(plistlib.dumps(entitlements))
    sources = {str(p.relative_to(ROOT)): sha(p) for p in (ROOT / 'build/pearl-system-apps').iterdir() if p.suffix in ('.m', '.h', '.py')}
    record = {'firmware_version': VERSION, 'firmware_build': BUILD, 'inventory_sha256': sha(inventory),
              'sources': sources, 'apps': specs, 'default_mode': 'read-only audit',
              'registration_mode': '--register or pearl_restore_system_apps()',
              'source_package_path': '/private/var/staged_system_apps/<original>.app',
              'deployment_path': '/Applications/<original>.app',
              'deployment_policy': 'full nofollow copy in fresh root-owned stage; original pins and full-tree compare; synced atomic no-replace publish',
              'destination_collision_policy': 'reuse only a complete root-owned byte-for-byte original; otherwise preserve and fail',
              'native_failure_policy': 'retain complete published package and original source for native retry',
              'total_package_files': sum(s['files'] for s in specs),
              'total_package_bytes': sum(s['bytes'] for s in specs),
              'original_packages_modified': False, 'user_data_moved': False,
              'device_deployed': False, 'hardware_verified': False,
              'header_sha256': sha(output / 'pearl-system-apps-assets.h')}
    if compile_tool:
        if not (sdk / 'SDKSettings.json').is_file():
            raise ValueError('iPhoneOS SDK required')
        binary = output / 'pearl-system-apps'
        subprocess.run(['/usr/bin/clang-23', '-target', 'arm64-apple-ios16.0', '-isysroot', str(sdk),
            '-O2', '-g0', '-fobjc-arc', '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
            '-fuse-ld=lld', '-B/usr/bin', '-Wl,-adhoc_codesign',
            '-DPEARL_SYSTEM_APPS_STANDALONE=1', '-I' + str(output), str(ROOT / 'build/pearl-system-apps/register.m'),
            '-framework', 'Foundation', '-framework', 'MobileCoreServices', '-lobjc', '-o', str(binary)], check=True)
        signer = '/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid'
        subprocess.run([signer, '-S' + str(entitlement_file), str(binary)], check=True)
        signed = plistlib.loads(subprocess.check_output([signer, '-e', str(binary)]))
        if signed != entitlements:
            raise ValueError('registrar entitlements differ')
        record['binary_bytes'] = binary.stat().st_size
        record['binary_sha256'] = sha(binary)
        record['signed_entitlements_verified'] = True
    (output / 'manifest.json').write_text(json.dumps(record, indent=2) + '\n')
    print('Prepared %d original apps / %d embedded plugins: %s' %
          (len(specs), sum(len(s['plugins']) for s in specs), output), flush=True)
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--inventory', type=Path, default=ROOT / 'out/pearl/userland-audit/staged-app-inventory.json')
    parser.add_argument('--output', type=Path, default=ROOT / 'out/pearl/system-apps-restore')
    parser.add_argument('--sdk', type=Path, default=Path('/home/mytiantian/theos/sdks/iPhoneOS16.5.sdk'))
    parser.add_argument('--prepare-only', action='store_true')
    args = parser.parse_args()
    prepare(args.inventory, args.output.resolve(), args.sdk.resolve(), not args.prepare_only)


if __name__ == '__main__':
    main()
