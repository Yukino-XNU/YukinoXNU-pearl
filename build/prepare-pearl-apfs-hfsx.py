#!/usr/bin/env python3
"""Assemble and verify a xaga-style split RO-APFS (/) + RW-HFSX (/private/var) iosroot image."""

import argparse
from collections import Counter
import hashlib
from importlib.util import module_from_spec, spec_from_file_location
import json
import os
from pathlib import Path, PurePosixPath
import plistlib
import stat
import struct
import subprocess
import sys
import time
import zlib

BUILD = Path(__file__).resolve().parent
ROOT = BUILD.parent
VAR = 'private/var'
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
ORIGINAL_LAUNCHD_SHA = '12370e5ee35bf28ae479b6c4b4455f4f4693ab803e37c5eb3032537c18cac61c'

BLOCK = 4096
SPARSE_MAGIC = 0xED26FF3A
SPARSE_RAW = 0xCAC1
SPARSE_FILL = 0xCAC2
ZERO_BLOCK = bytes(BLOCK)
ZERO_BIG = bytes(4 << 20)
MAX_RAW = 32 << 20


def load(name, path):
    spec = spec_from_file_location(name, BUILD / path)
    module = module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


apfs_mod = load('pearl_ipsw', 'prepare-ios-root-apfs.py')
hfs_mod = load('pearl_hfs', 'mk-hfs-root.py')
apfs_fmt = load('pearl_apfs_format', 'pearl-apfs/format.py')
sparse_mod = load('pearl_sparse', 'pearl-apfs/sparse.py')
hfs_check = load('pearl_hfs_check', 'check-ios-root.py')


def read_json(path):
    return json.loads(path.read_text())


def subtree(path, parent):
    return path == parent or path.startswith(parent + '/')


def runtime_cache(path):
    name = PurePosixPath(path).name.casefold()
    return (name.startswith('com.apple.launchservices') and '.csstore' in name or
            name == 'com.apple.mobilegestalt.plist')


def load_originals(extracts):
    originals = read_json(extracts / 'originals.json')
    prefixes = {'OS': '', 'SystemOS': 'private/preboot/Cryptexes/OS',
                'AppOS': 'private/preboot/Cryptexes/App'}
    if set(originals) != set(prefixes):
        raise ValueError('expected exactly OS, SystemOS, AppOS inventories')
    nodes = {}
    for role, prefix in prefixes.items():
        source = extracts / ('original-' + role)
        inventory = source / 'inventory.jsonl'
        record = originals[role]
        if (record != read_json(source / 'extraction.json') or record['role'] != role or
                apfs_mod.digest(inventory) != record['inventory_sha256']):
            raise ValueError('APFS export inventory differs from its receipt: ' + role)
        count = 0
        for row in apfs_mod.jsonlines(inventory):
            name = row['path']
            if name != apfs_mod.canonical(name):
                raise ValueError('unsafe original path: ' + name)
            path = '/'.join(part for part in (prefix, name) if part)
            count += 1
            if stat.S_ISREG(row['mode']):
                file = source / 'root' / name
                if file.is_symlink() or apfs_mod.digest(file) != row['sha256']:
                    raise ValueError('APFS export file differs from its inventory: ' + path)
                row['source_file'] = str(file)
            row['xattrs'] = [{**a, 'source': str(source / 'xattrs' / a['file'])}
                             for a in row.get('xattrs', [])]
            apfs_mod.add(nodes, path, {**row, 'origin_role': role, 'origin_path': name})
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
                apfs_mod.add(nodes, alias, row)
                aliases += 1

    apps = []
    prefix = STAGED_APPS + '/'
    for path, row in list(nodes.items()):
        if path.startswith(prefix):
            relative = path.removeprefix(prefix)
            apfs_mod.add(nodes, 'Applications/' + relative, row)
            if '/' not in relative and stat.S_ISDIR(row['mode']):
                apps.append(relative)
        if subtree(path, 'usr/standalone/firmware'):
            apfs_mod.add(nodes, f'private/preboot/{identity.upper()}/{path}', row)
    if len(apps) != 32:
        raise ValueError(f'expected 32 staged 20H392 apps, found {len(apps)}')
    app_meta = apfs_mod.normalize_deployed_system_apps(nodes, apps)
    return aliases, apps, app_meta


def build_var_nodes(all_nodes, work, verified):
    """Extract private/var seed into a standalone root tree for the RW HFSX /private/var slice."""
    seed_pool = {}
    discarded = []
    for path, row in all_nodes.items():
        if not subtree(path, VAR) or subtree(path, STAGED_APPS):
            continue
        if runtime_cache(path):
            discarded.append(path)
            continue
        seed_pool[path] = dict(row)

    apfs_mod.add_container_seed(seed_pool)
    migration = apfs_mod.add_gui_seed(seed_pool, work, verified)
    keybag = apfs_mod.generated(work, 'hfsx-systembag.kb',
                                plistlib.dumps({'KeyBagKeys': b'YukinoXNU unprotected test bag'}))
    apfs_mod.add_file(seed_pool, VAR + '/keybags/systembag.kb', keybag, mode=0o600, replace=True)

    # Re-root under '' (the HFSX root IS /private/var).
    var_nodes = {'': {'path': '', 'mode': stat.S_IFDIR | 0o755, 'uid': 0, 'gid': 0,
                      'mtime_ns': apfs_mod.STAMP * 10**9, 'size': 0, 'bsd_flags': 0,
                      'link': '', 'xattrs': []}}
    for path, row in sorted(seed_pool.items(), key=lambda item: (item[0].count('/'), item[0])):
        if not subtree(path, VAR) or path == VAR:
            continue
        rel = path.removeprefix(VAR + '/')
        apfs_mod.add(var_nodes, rel, row, replace=True)

    entries, data_bytes = [], 0
    image_names = set()
    for path in sorted(var_nodes, key=lambda name: (name.count('/'), name)):
        row = var_nodes[path]
        name = '/' + ('/'.join(map(hfs_mod.hfs_name, path.split('/'))) if path else '')
        if name in image_names:
            raise ValueError('HFSX var filename collision: ' + name)
        image_names.add(name)
        mode = row['mode']
        if stat.S_ISDIR(mode):
            kind, source = 1, ''
        elif stat.S_ISREG(mode):
            kind, source = 2, row['source_file']
            data_bytes += (row['size'] + 4095) // 4096 * 4096
        elif stat.S_ISLNK(mode):
            kind, source = 3, row['link']
            data_bytes += 4096
        else:
            raise ValueError('unsupported HFSX var entry type: ' + name)
        mtime = min(0xffffffff, max(0, row['mtime_ns'] // 10**9 + hfs_mod.HFS_EPOCH))
        entries.append((kind, row['uid'], row['gid'], stat.S_IMODE(mode), name, source, mtime))

    meta = {
        'entries': len(entries),
        'data_bytes': data_bytes,
        'excluded_runtime_caches': sorted(discarded),
        'migration': migration,
    }
    return var_nodes, entries, data_bytes, meta


def prepare_system_nodes(nodes, work, gpu_dir, metal_dir, init_launchd):
    """Prepare the read-only APFS system tree with xaga permissions, GPU runtime, and init wrapper."""
    # Remove private/var children; keep private/var as an empty 0755 mount point.
    for path in [p for p in nodes if p.startswith(VAR + '/')]:
        del nodes[path]
    apfs_mod.add_directory(nodes, VAR, uid=0, gid=0, mode=0o755)
    apfs_mod.add_directory(nodes, 'dev', uid=0, gid=0, mode=0o755)

    # Preserve original Apple launchd byte-identically and install the signed HFS-var wrapper.
    orig_launchd = nodes['sbin/launchd']
    if orig_launchd['sha256'] != ORIGINAL_LAUNCHD_SHA:
        raise ValueError('unexpected stock /sbin/launchd sha256: ' + orig_launchd['sha256'])
    apfs_mod.add(nodes, 'usr/libexec/pearl-original/launchd', orig_launchd, replace=True)
    apfs_mod.add_file(nodes, 'sbin/launchd', init_launchd, mode=0o755, uid=0, gid=0, replace=True)

    # Install latest GPU userspace + fixed PearlMetal.bundle.
    gpu_records = {}
    assets = [(gpu_dir / name, dest, 0o644) for name, dest in GPU_LIBS.items()]
    assets.append((metal_dir / 'PearlMetal', GPU_BUNDLE + '/PearlMetal', 0o755))
    assets.append((metal_dir / 'Info.plist', GPU_BUNDLE + '/Info.plist', 0o644))
    for source, dest, mode in assets:
        if source.is_symlink() or not source.is_file():
            raise ValueError('missing GPU asset: ' + str(source))
        apfs_mod.add_file(nodes, dest, source, mode=mode, replace=True)
        gpu_records[dest] = {'bytes': source.stat().st_size,
                             'sha256': apfs_mod.digest(source), 'mode': mode}
    plugin = plistlib.loads((metal_dir / 'Info.plist').read_bytes())
    if (plugin.get('CFBundleIdentifier'), plugin.get('CFBundleExecutable')) != (
            'org.pearl.PearlMetal', 'PearlMetal'):
        raise ValueError('Metal bundle identity mismatch')
    marker = apfs_mod.generated(work, 'pearl-hfsx-gpu-v1', b'pearl-hfsx-gpu-v1\n')
    apfs_mod.add_file(nodes, GPU_MARKER, marker, mode=0o644, replace=True)

    # Wallpaper Collections.plist alias + PortraitFilters disabled.
    aliases = WALLPAPER + '/Collections'
    apfs_mod.add(nodes, aliases + '.plist', nodes[aliases + '~iphone.plist'], replace=True)
    if not stat.S_ISDIR(nodes[PORTRAIT_FILTER]['mode']):
        raise ValueError('unexpected CoreImage portrait filter')
    for path in sorted(p for p in nodes if subtree(p, PORTRAIT_FILTER)):
        archived = PORTRAIT_FILTER + '.disabled' + path.removeprefix(PORTRAIT_FILTER)
        apfs_mod.add(nodes, archived, nodes.pop(path), replace=True)

    # Strip group/other write bits (0o022) across the entire RO system volume (xaga rule).
    stripped = 0
    for path, row in nodes.items():
        mode = row['mode']
        if not stat.S_ISLNK(mode) and (mode & 0o022):
            row['mode'] = mode & ~0o022
            stripped += 1

    # Verify wallpaper providers exist and are executable.
    for parent, identifier in POSTERS.items():
        info = plistlib.loads(Path(nodes[parent + '/Info.plist']['source_file']).read_bytes())
        if info.get('CFBundleIdentifier') != identifier:
            raise ValueError('unexpected wallpaper extension identity: ' + parent)
        exe = parent + '/' + info['CFBundleExecutable']
        if not nodes[exe]['plain'] or not (nodes[exe]['mode'] & 0o111):
            raise ValueError('wallpaper extension not executable: ' + exe)

    print(f'System tree ready: {len(nodes):,} entries (stripped 0o022 from {stripped:,} entries)', flush=True)
    return gpu_records, stripped


def encode_split_sparse(apfs_img, var_img, split_offset_bytes, output_sparse):
    """Stream [apfs_img, zero_pad -> split_offset_bytes, var_img] directly into an Android sparse image."""
    apfs_size = apfs_img.stat().st_size
    var_size = var_img.stat().st_size
    if apfs_size % BLOCK or var_size % BLOCK or split_offset_bytes % BLOCK:
        raise ValueError('all slice sizes and offsets must be 4 KiB aligned')
    if apfs_size > split_offset_bytes:
        raise ValueError(f'APFS image ({apfs_size}) exceeds split offset ({split_offset_bytes})')
    pad_bytes = split_offset_bytes - apfs_size
    total_bytes = split_offset_bytes + var_size

    tmp = Path(str(output_sparse) + '.new')
    chunks = raw_chunks = fill_chunks = fill_bytes = 0
    raw = bytearray()
    zeros = 0
    digest = hashlib.sha256()
    crc = done = 0
    last = 0.0

    with tmp.open('xb') as dest:
        dest.write(bytes(28))

        def flush_raw():
            nonlocal chunks, raw_chunks
            if raw:
                dest.write(struct.pack('<2H2I', SPARSE_RAW, 0, len(raw) // BLOCK, 12 + len(raw)))
                dest.write(raw)
                chunks += 1
                raw_chunks += 1
                raw.clear()

        def flush_fill():
            nonlocal zeros, chunks, fill_chunks, fill_bytes
            max_fill = (1 << 30) // BLOCK  # MTK LK 32-bit sparse fill limit (<4 GiB)
            while zeros:
                take = min(zeros, max_fill)
                dest.write(struct.pack('<2H2I', SPARSE_FILL, 0, take, 16))
                dest.write(bytes(4))
                chunks += 1
                fill_chunks += 1
                fill_bytes += take * BLOCK
                zeros -= take

        def stream_file(path, label):
            nonlocal zeros, crc, done, last
            with path.open('rb') as src:
                for data in iter(lambda: src.read(4 << 20), b''):
                    if len(data) % BLOCK:
                        raise ValueError('partial block in ' + str(path))
                    digest.update(data)
                    crc = zlib.crc32(data, crc)
                    if data == ZERO_BIG:
                        flush_raw()
                        zeros += len(data) // BLOCK
                    else:
                        for at in range(0, len(data), BLOCK):
                            blk = data[at:at + BLOCK]
                            if blk == ZERO_BLOCK:
                                flush_raw()
                                zeros += 1
                            else:
                                flush_fill()
                                raw.extend(blk)
                                if len(raw) >= MAX_RAW:
                                    flush_raw()
                    done += len(data)
                    now = time.monotonic()
                    if now - last >= 8:
                        print(f'sparse [{label}] {done}/{total_bytes} ({done * 100 / total_bytes:.1f}%)', flush=True)
                        last = now

        stream_file(apfs_img, 'apfs')
        if pad_bytes:
            flush_raw()
            rem = pad_bytes
            while rem:
                chunk = ZERO_BIG[:min(rem, len(ZERO_BIG))]
                digest.update(chunk)
                crc = zlib.crc32(chunk, crc)
                zeros += len(chunk) // BLOCK
                done += len(chunk)
                rem -= len(chunk)
        stream_file(var_img, 'hfsx-var')
        flush_raw()
        flush_fill()
        assert done == total_bytes
        expected_sha = digest.hexdigest()
        dest.seek(0)
        dest.write(struct.pack('<I4H4I', SPARSE_MAGIC, 1, 0, 28, 12, BLOCK,
                               total_bytes // BLOCK, chunks, crc))
        dest.flush()
        os.fsync(dest.fileno())

    print('Verifying split sparse image expanded SHA256...', flush=True)
    actual_sha, actual_size, actual_chunks = sparse_mod.expanded_hash(tmp)
    if actual_sha != expected_sha or actual_size != total_bytes or actual_chunks != chunks:
        raise ValueError('split sparse verification mismatch')
    tmp.rename(output_sparse)
    record = {
        'layout': 'xaga-split-ro-apfs-rw-hfsx',
        'apfs_slice_offset_bytes': 0,
        'apfs_slice_bytes': apfs_size,
        'var_slice_offset_bytes': split_offset_bytes,
        'var_slice_bytes': var_size,
        'expanded_bytes': total_bytes,
        'expanded_sha256': actual_sha,
        'expanded_crc32': crc,
        'sparse_image': str(output_sparse.resolve()),
        'sparse_bytes': output_sparse.stat().st_size,
        'chunks': chunks,
        'raw_chunks': raw_chunks,
        'explicit_zero_fill_chunks': fill_chunks,
        'explicit_zero_fill_bytes': fill_bytes,
        'reconstructed_complete_image_verified': True,
    }
    Path(str(output_sparse) + '.json').write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record, indent=2), flush=True)
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', required=True, type=Path)
    parser.add_argument('--extracts', type=Path)
    parser.add_argument('--gpu-userspace', required=True, type=Path)
    parser.add_argument('--metal-bundle', required=True, type=Path)
    parser.add_argument('--init-launchd', required=True, type=Path)
    parser.add_argument('--split-mib', default=16384, type=int, help='Offset of HFSX /private/var slice in MiB')
    parser.add_argument('--var-mib', default=16384, type=int, help='Size of HFSX /private/var slice in MiB')
    parser.add_argument('--jobs', default=12, type=int)
    args = parser.parse_args()

    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    pin_file = ROOT / 'ipsw/source.json'

    if args.extracts is None:
        verified = apfs_mod.extract(work, pin_file)
        extracts = work
    else:
        verified, _ = apfs_mod.verify_source(pin_file, work)
        extracts = args.extracts.resolve()

    nodes, originals = load_originals(extracts)
    aliases, apps, app_meta = add_system_layout(nodes, verified['boot_identity_sha384'])

    # 1. Build RW HFSX /private/var image
    var_nodes, var_entries, var_data_bytes, var_meta = build_var_nodes(nodes, work, verified)
    var_img = work / 'ios-20H392-pearl-var.hfs'
    if not var_img.exists():
        print(f'Formatting {args.var_mib} MiB journaled HFSX /private/var ({len(var_entries):,} entries)...', flush=True)
        hfs_mod.create_items(var_entries, var_data_bytes, var_img, args.var_mib,
                             {'role': 'pearl-var-hfsx', 'firmware': verified['firmware'], 'var': var_meta},
                             journaled=True)
    # Spot-check key migration plist inside var HFSX
    mig = subprocess.check_output([hfs_check.TOOL, str(var_img),
                                   '/mobile/Library/Preferences/com.apple.migration.plist'])
    assert plistlib.loads(mig)['LastSystemVersion'] == '20H392'
    print('Verified HFSX /private/var image:', var_img, flush=True)

    # 2. Prepare RO APFS system tree and format compressed APFS volume
    gpu_records, stripped = prepare_system_nodes(
        nodes, work, args.gpu_userspace.resolve(), args.metal_bundle.resolve(),
        args.init_launchd.resolve())
    ordered = sorted(nodes.values(), key=lambda n: (n['path'].count('/'), n['path']))
    manifest_path = work / 'system-manifest.jsonl'
    apfs_mod.write_lines(manifest_path, ordered)
    sys_tree = work / 'system'
    if not sys_tree.exists():
        print(f'Materializing {len(ordered):,} system entries via hardlinks...', flush=True)
        apfs_mod.materialize(nodes, sys_tree)

    apfs_img = work / 'ios-20H392-pearl-system.apfs'
    if not apfs_img.exists():
        print(f'Formatting compressed RO APFS PearlSystem (jobs={args.jobs})...', flush=True)
        fmt_report = apfs_fmt.create(
            apfs_img,
            [{'name': 'PearlSystem', 'root': str(sys_tree), 'manifest': str(manifest_path), 'compress': True}],
            jobs=args.jobs, timestamp=apfs_mod.STAMP, plain=['usr/standalone/firmware'])
        fmt_report['sha256'] = apfs_mod.digest(apfs_img)
        fmt_report['bytes'] = apfs_img.stat().st_size
        apfs_mod.write_json(work / 'ios-20H392-pearl-system.apfs.format.json', fmt_report)
    print(f'APFS image ready: {apfs_img} ({apfs_img.stat().st_size / (1024**3):.2f} GiB)', flush=True)

    # Verify APFS structure and every file hash in single-volume PearlSystem
    print('Verifying APFS PearlSystem container, metadata, and file hashes...', flush=True)
    apfs_check_mod = load('pearl_apfs_check', 'pearl-apfs/check.py')
    expected = {}
    with manifest_path.open() as mf:
        for raw in mf:
            row = json.loads(raw)
            if stat.S_ISDIR(row['mode']) or stat.S_ISREG(row['mode']) or stat.S_ISLNK(row['mode']):
                expected[row['path'].strip('/')] = row
    container = apfs_check_mod.apfs.Container(str(apfs_img))
    try:
        assert container.block_size == 4096
        assert container.nx['block_count'] * 4096 == apfs_img.stat().st_size
        volumes = container.volumes()
        assert [v.volname for v in volumes] == ['PearlSystem'], [v.volname for v in volumes]
        system = volumes[0]
        seen = {''}
        files = dirs = links = compressed = 0
        for path, _name, oid, _dtype in apfs_check_mod.apfs.walk(system, apfs_check_mod.apfs.ROOT_DIR_INO_NUM):
            name = path.strip('/')
            if name not in expected:
                raise ValueError('unexpected APFS path: ' + path)
            seen.add(name)
            want = expected[name]
            inode = system.inode(oid)
            assert inode is not None
            assert (inode.owner, inode.group, stat.S_IMODE(inode.mode)) == (
                want['uid'], want['gid'], stat.S_IMODE(want['mode'])), (name, inode.mode, want['mode'])
            if stat.S_ISREG(want['mode']):
                files += 1
                if inode.decmpfs is not None:
                    compressed += 1
                actual_hash = apfs_check_mod.file_hash(inode)
                if actual_hash != want['sha256']:
                    raise ValueError('APFS file hash mismatch: ' + name)
            elif stat.S_ISDIR(want['mode']):
                dirs += 1
            elif stat.S_ISLNK(want['mode']):
                links += 1
        missing = set(expected) - seen
        if missing:
            raise ValueError(f'missing {len(missing)} APFS entries, e.g. {sorted(missing)[:5]}')
        apfs_preflight = {
            'volume': 'PearlSystem', 'blocks': container.nx['block_count'],
            'bytes': apfs_img.stat().st_size, 'files': files, 'dirs': dirs,
            'links': links, 'compressed_files': compressed, 'all_hashes_verified': True,
        }
        apfs_mod.write_json(work / 'apfs-preflight.json', apfs_preflight)
        print('APFS preflight PASS:', json.dumps(apfs_preflight), flush=True)
    finally:
        container.close()

    # 3. Stream combined 32 GiB sparse image ([0..16 GiB) RO APFS + [16..32 GiB) RW HFSX)
    sparse_out = work / 'ios-20H392-pearl-xaga-split.fastboot.sparse.img'
    if not sparse_out.exists():
        encode_split_sparse(apfs_img, var_img, args.split_mib << 20, sparse_out)

    summary = {
        'architecture': 'xaga-split-ro-apfs-rw-hfsx',
        'firmware': verified['firmware'],
        'split_mib': args.split_mib,
        'var_mib': args.var_mib,
        'bootargs_needed': f'vhfs={args.split_mib} vhfs_sz={args.var_mib} var_hfs=yukino1',
        'gpu_assets': gpu_records,
        'permissions_stripped_022': stripped,
        'cryptex_aliases': aliases,
        'staged_apps': len(apps),
        'var_seed': var_meta,
        'sparse_image': str(sparse_out),
    }
    apfs_mod.write_json(work / 'split-summary.json', summary)
    print('DONE! Split image verified:', sparse_out, flush=True)


if __name__ == '__main__':
    main()
