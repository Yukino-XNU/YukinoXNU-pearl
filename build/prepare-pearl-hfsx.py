#!/usr/bin/env python3
"""Assemble and verify a clean Pearl HFSX root from the pinned iOS IPSW."""

import argparse
from collections import Counter
import hashlib
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path, PurePosixPath
import plistlib
import stat
import subprocess
import sys


BUILD = Path(__file__).resolve().parent
ROOT = BUILD.parent
VAR = 'private/var'
SKELETON = 'private/etc/var.skel'
STAGED_APPS = VAR + '/staged_system_apps'
GPU_MARKER = 'private/etc/pearl-hfsx-gpu-v1'
GPU_BUNDLE = 'System/Library/Extensions/PearlMetal.bundle'
GPU_LIBS = {
    'libtiny.dylib': 'usr/lib/libpearl-tiny.dylib',
    'libvulkan_panfrost.dylib': 'usr/lib/libpearl-panvk.dylib',
}
POSTERS = {
    'System/Library/PrivateFrameworks/WallpaperKit.framework/PlugIns/CollectionsPoster.appex':
        'com.apple.WallpaperKit.CollectionsPoster',
    'System/Library/PrivateFrameworks/GradientPoster.framework/PlugIns/GradientPosterExtension.appex':
        'com.apple.GradientPoster.GradientPosterExtension',
    'Applications/PaperBoard.app/PlugIns/LegacyPoster.appex': 'com.apple.PaperBoard.LegacyPoster',
}
WALLPAPER = 'Library/Wallpaper/Collections'
PORTRAIT_FILTER = 'System/Library/CoreImage/PortraitFilters.cifilter'


def load(name, path):
    spec = spec_from_file_location(name, BUILD/path)
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


apfs = load('pearl_ipsw', 'prepare-ios-root-apfs.py')
hfs = load('pearl_hfs', 'mk-hfs-root.py')
check = load('pearl_hfs_check', 'check-ios-root.py')


def read_json(path):
    return json.loads(path.read_text())


def subtree(path, parent):
    return path == parent or path.startswith(parent + '/')


def runtime_cache(path):
    name = PurePosixPath(path).name.casefold()
    return (name.startswith('com.apple.launchservices') and '.csstore' in name or
            name == 'com.apple.mobilegestalt.plist')


def load_originals(extracts):
    originals = read_json(extracts/'originals.json')
    prefixes = {'OS': '', 'SystemOS': 'private/preboot/Cryptexes/OS',
                'AppOS': 'private/preboot/Cryptexes/App'}
    if set(originals) != set(prefixes):
        raise ValueError('expected exactly the OS, SystemOS and AppOS inventories')
    nodes = {}
    for role, prefix in prefixes.items():
        source = extracts/('original-' + role)
        inventory = source/'inventory.jsonl'
        record = originals[role]
        if (record != read_json(source/'extraction.json') or record['role'] != role or
                apfs.digest(inventory) != record['inventory_sha256']):
            raise ValueError('APFS export inventory differs from its receipt: ' + role)
        count = 0
        for row in apfs.jsonlines(inventory):
            name = row['path']
            if name != apfs.canonical(name):
                raise ValueError('unsafe original path: ' + name)
            path = '/'.join(part for part in (prefix, name) if part)
            count += 1
            if stat.S_ISREG(row['mode']):
                file = source/'root'/name
                if file.is_symlink() or apfs.digest(file) != row['sha256']:
                    raise ValueError('APFS export file differs from its inventory: ' + path)
                row['source_file'] = str(file)
            apfs.add(nodes, path, {**row, 'origin_role': role, 'origin_path': name})
        if count != record['entries']:
            raise ValueError('APFS export entry count differs from its receipt: ' + role)
        print(f'Verified {role} export ({count:,} entries)', flush=True)
    return nodes, originals


def add_system_layout(nodes, identity):
    aliases = 0
    for role in ('OS', 'App'):
        prefix = f'private/preboot/Cryptexes/{role}/'
        for path, row in list(nodes.items()):
            if not path.startswith(prefix) or stat.S_ISDIR(row['mode']):
                continue
            alias = path.removeprefix(prefix)
            if alias not in nodes and all(
                    str(parent) not in nodes or stat.S_ISDIR(nodes[str(parent)]['mode'])
                    for parent in PurePosixPath(alias).parents):
                apfs.add(nodes, alias, row)
                aliases += 1

    apps = []
    prefix = STAGED_APPS + '/'
    for path, row in list(nodes.items()):
        if path.startswith(prefix):
            relative = path.removeprefix(prefix)
            apfs.add(nodes, 'Applications/' + relative, row)
            if '/' not in relative and stat.S_ISDIR(row['mode']):
                apps.append(relative)
        if subtree(path, 'usr/standalone/firmware'):
            apfs.add(nodes, f'private/preboot/{identity.upper()}/{path}', row)
    if len(apps) != 32:
        raise ValueError(f'expected 32 staged 20H392 apps, found {len(apps)}')
    return aliases, apfs.normalize_deployed_system_apps(nodes, apps)


def seed_var(nodes, work, verified):
    # Keep IPSW-provided state such as factory MobileAssets and preferences.
    discarded = [path for path in nodes if subtree(path, VAR) and runtime_cache(path)]
    for path in discarded:
        del nodes[path]
    apfs.add_directory(nodes, 'dev')
    apfs.add_container_seed(nodes)
    migration = apfs.add_gui_seed(nodes, work, verified)
    keybag = apfs.generated(work, 'hfsx-systembag.kb',
                           plistlib.dumps({'KeyBagKeys': b'YukinoXNU unprotected test bag'}))
    apfs.add_file(nodes, VAR+'/keybags/systembag.kb', keybag, mode=0o600, replace=True)

    if SKELETON in nodes:
        raise ValueError('stock firmware already contains a var.skel')
    seed = [(path, row) for path, row in nodes.items() if subtree(path, VAR)
            and not subtree(path, STAGED_APPS)]
    for path, row in sorted(seed, key=lambda item: (item[0].count('/'), item[0])):
        apfs.add(nodes, SKELETON + path.removeprefix(VAR), row)
    return {'skeleton': '/' + SKELETON, 'installed_at': '/' + VAR,
            'entries': len(seed), 'excluded_runtime_caches': sorted(discarded),
            'mount_layout': 'single HFSX volume with persistent var',
            'migration': migration}


def add_gpu_runtime(nodes, work, gpu, metal):
    manifest = read_json(gpu/'manifest.json')
    metal_records = {PurePosixPath(entry['path']).name: entry
                     for entry in manifest['metal_vfs_bundle']}
    assets = [(gpu/name, dest, 0o644, manifest['files'][name]) for name, dest in GPU_LIBS.items()]
    for name, mode in (('PearlMetal', 0o755), ('Info.plist', 0o644)):
        assets.append((metal/name, GPU_BUNDLE+'/'+name, mode, metal_records[name]))

    records = {}
    for source, dest, mode, pin in assets:
        if source.is_symlink() or source.stat().st_size != pin['bytes']:
            raise ValueError('GPU asset differs from its manifest: ' + str(source))
        apfs.add_file(nodes, dest, source, mode=mode, expected_sha256=pin['sha256'])
        records[dest] = {'bytes': pin['bytes'], 'sha256': pin['sha256'], 'mode': mode}
    plugin = plistlib.loads((metal/'Info.plist').read_bytes())
    if (plugin.get('CFBundleIdentifier'), plugin.get('CFBundleExecutable')) != (
            'org.pearl.PearlMetal', 'PearlMetal'):
        raise ValueError('Metal bundle identity does not match Pearl')
    marker = apfs.generated(work, 'pearl-hfsx-gpu-v1', b'pearl-hfsx-gpu-v1\n')
    apfs.add_file(nodes, GPU_MARKER, marker)
    return records


def configure_wallpaper(nodes):
    aliases = WALLPAPER + '/Collections'
    apfs.add(nodes, aliases + '.plist', nodes[aliases + '~iphone.plist'])
    for name in ('PosterBoard', 'PaperBoard'):
        executable = f'Applications/{name}.app/{name}'
        row = nodes[executable]
        if row['uid'] != 0 or not row['plain'] or not row['mode'] & 0o111:
            raise ValueError('unexpected stock wallpaper executable: ' + executable)
        nodes[executable] = {**row, 'mode': row['mode'] & ~0o022}

    # Retain the boot profile's compatibility workaround for this GPU
    # runtime, whose CoreImage bridge cannot load the compiled portrait kernels.
    if not stat.S_ISDIR(nodes[PORTRAIT_FILTER]['mode']):
        raise ValueError('unexpected CoreImage portrait filter')
    portrait_paths = sorted(path for path in nodes if subtree(path, PORTRAIT_FILTER))
    for path in portrait_paths:
        archived = PORTRAIT_FILTER + '.disabled' + path.removeprefix(PORTRAIT_FILTER)
        apfs.add(nodes, archived, nodes.pop(path))


def hfs_items(nodes):
    entries, data = [], 0
    image_names = set()
    for path in sorted(nodes, key=lambda name: (name.count('/'), name)):
        row = nodes[path]
        name = '/' + ('/'.join(map(hfs.hfs_name, path.split('/'))) if path else '')
        if name in image_names:
            raise ValueError('HFSX filename normalization collision: ' + name)
        image_names.add(name)
        mode = row['mode']
        if stat.S_ISDIR(mode):
            kind, source = 1, ''
        elif stat.S_ISREG(mode):
            kind, source = 2, row['source_file']
            data += (row['size'] + 4095) // 4096 * 4096
        elif stat.S_ISLNK(mode):
            kind, source = 3, row['link']
            data += 4096
        else:
            raise ValueError('unsupported HFSX entry type: ' + name)
        mtime = min(0xffffffff, max(0, row['mtime_ns'] // 10**9 + hfs.HFS_EPOCH))
        entries.append((kind, row['uid'], row['gid'], stat.S_IMODE(mode), name, source, mtime))
    return entries, data


def verify_root(image, nodes, gpu, seed):
    report = check.check(image, gui=True, migration=True, desktop=True, camera=True)

    def read(path, option=None):
        options = [option] if option is not None else []
        return subprocess.check_output([check.TOOL, image, '/' + path, *options])

    def verify_file(path):
        row = nodes[path]
        metadata = json.loads(read(path, '--stat'))
        if (metadata['uid'], metadata['gid'], metadata['mode']) != (
                row['uid'], row['gid'], row['mode']):
            raise ValueError('HFSX metadata changed: ' + path)
        data = read(path)
        if hashlib.sha256(data).hexdigest() != row['sha256']:
            raise ValueError('HFSX file bytes changed: ' + path)
        return data

    for path in (*gpu, GPU_MARKER, WALLPAPER+'/Collections.plist', 'System/Library/xpc/launchd.plist'):
        verify_file(path)
    for parent, identifier in POSTERS.items():
        info = plistlib.loads(verify_file(parent + '/Info.plist'))
        if info.get('CFBundleIdentifier') != identifier:
            raise ValueError('unexpected wallpaper extension identity: ' + parent)
        executable = parent + '/' + info['CFBundleExecutable']
        if not nodes[executable]['plain'] or not nodes[executable]['mode'] & 0o111:
            raise ValueError('wallpaper extension is not executable: ' + executable)
        verify_file(executable)
    for path in seed['migration']['preference_paths']:
        verify_file(SKELETON + path.removeprefix(VAR))
    archived_filter = PORTRAIT_FILTER + '.disabled'
    if not stat.S_ISDIR(json.loads(read(archived_filter, '--stat'))['mode']):
        raise ValueError('archived CoreImage portrait filter is missing')
    if any(subtree(name, VAR) and runtime_cache(name) for name in nodes):
        raise ValueError('a runtime cache was included in the final var')
    report.update(gpu_assets_verified=len(gpu), wallpaper_extensions=sorted(POSTERS.values()),
                  data_skeleton_verified=True, stock_launchd_cache_preserved=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', required=True, type=Path, help='new output directory')
    parser.add_argument('--extracts', type=Path, help='reuse verified APFS exports from an earlier build')
    parser.add_argument('--gpu-userspace', required=True, type=Path)
    parser.add_argument('--metal-bundle', required=True, type=Path)
    parser.add_argument('--size-mib', default=24576, type=int, help='HFSX volume size (default 24 GiB)')
    parser.add_argument('--sparse', action='store_true', help='produce verified Android sparse image')
    parser.add_argument('--keep-raw', action='store_true',
                        help='retain the raw HFSX alongside the verified sparse image')
    parser.add_argument('--resume', action='store_true', help='verify an already populated, fsck-checked image')
    args = parser.parse_args()
    if args.size_mib <= 0:
        parser.error('--size-mib must be positive')
    if args.keep_raw and not args.sparse:
        parser.error('--keep-raw applies to --sparse')
    work = args.work.resolve()
    image = work/'ios-20H392-pearl.hfs'
    receipt_path = image.with_name(image.name + '.json')
    if args.resume:
        if not image.is_file() or not receipt_path.is_file():
            parser.error('--resume requires a completed HFSX volume and its receipt')
    else:
        work.mkdir(parents=True, exist_ok=False)
    pin_file = ROOT/'ipsw/source.json'
    if args.extracts is None:
        verified = apfs.extract(work, pin_file)
        extracts = work
    else:
        verified, _ = apfs.verify_source(pin_file, work)
        extracts = args.extracts.resolve()
        source_receipt = extracts/'verified-source.json'
        if source_receipt.is_file():
            source_report = read_json(source_receipt)
        else:
            source_report = read_json(extracts/'ipsw-components/components.json')
        source_firmware = source_report.get('firmware', source_report.get('source'))
        if source_firmware != verified['firmware'] or source_report['components'] != verified['components']:
            raise ValueError('APFS exports do not match the pinned firmware components')
    nodes, originals = load_originals(extracts)
    aliases, apps = add_system_layout(nodes, verified['boot_identity_sha384'])
    seed = seed_var(nodes, work, verified)
    gpu = add_gpu_runtime(nodes, work, args.gpu_userspace.resolve(), args.metal_bundle.resolve())
    configure_wallpaper(nodes)
    entries, data_bytes = hfs_items(nodes)
    provenance = {'firmware': verified['firmware'], 'originals': originals, 'var': seed,
                  'gpu_route': ['Metal', 'metal2vulkan', 'PanVK', 'Mali-G610'], 'gpu_assets': gpu,
                  'cryptex_aliases': aliases, 'system_apps': apps,
                  'entry_types': dict(Counter(str(entry[0]) for entry in entries))}
    if args.resume:
        receipt = read_json(receipt_path)
        if (receipt['provenance'] != provenance or
                receipt['image_bytes'] != image.stat().st_size or
                receipt['sha256'] != apfs.digest(image)):
            raise ValueError('existing HFSX image or provenance differs from its receipt')
    else:
        print(f'Assembling {len(entries):,} HFSX entries', flush=True)
        hfs.create_items(entries, data_bytes, image, args.size_mib, provenance, journaled=True)
    report = verify_root(image, nodes, gpu, seed)
    apfs.write_json(work/'preflight.json', report)
    if args.sparse:
        receipt = read_json(receipt_path)
        sparse = work/'ios-20H392-pearl.fastboot.sparse.img'
        subprocess.run([sys.executable, BUILD/'pearl-apfs/sparse.py', image,
                        sparse, '--sha256', receipt['sha256']], check=True)
        encoded = read_json(sparse.with_name(sparse.name + '.json'))
        if (not encoded['reconstructed_complete_image_verified'] or
                encoded['expanded_sha256'] != receipt['sha256'] or
                encoded['expanded_bytes'] != image.stat().st_size or
                encoded['sparse_bytes'] != sparse.stat().st_size):
            raise ValueError('sparse receipt does not match the verified HFSX image')
        if not args.keep_raw:
            image.unlink()
        image = sparse
    print('Pearl HFSX verified: ' + str(image), flush=True)


if __name__ == '__main__':
    try:
        main()
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
