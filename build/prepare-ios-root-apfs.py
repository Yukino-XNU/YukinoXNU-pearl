#!/usr/bin/env python3
"""Rebuild Pearl's iOS userland as APFS from the pinned original IPSW.

This host tool never writes a phone or a block device. PearlSystem is immutable
APFS content. /private/var is seeded into ramfs, with persistence provided only by
the fixed, preallocated files in the second YukinoStore APFS volume. This is not a
general APFS metadata writer and does not claim transaction-complete APFS RW.
"""
import argparse
import copy
from contextlib import contextmanager
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import uuid

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_WORK = ROOT/'out/pearl/apfs-work'
DEFAULT_ASSETS = ROOT/'out/pearl/checkpoints/apfs-clean-rebuild-u13-gpu-assets'
PARTS = ('OS', 'SystemOS', 'AppOS')
FORMAT_VERSION = 1
STAMP = 1777507200                       # stock source's 2026-04-30 timestamp
MACHO_MAGICS = (b'\xcf\xfa\xed\xfe', b'\xce\xfa\xed\xfe', b'\xca\xfe\xba\xbe')


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    sys.modules[name] = result
    spec.loader.exec_module(result)
    return result


def digest(path):
    h = hashlib.sha256()
    with Path(path).open('rb') as f:
        for data in iter(lambda: f.read(4 << 20), b''):
            h.update(data)
    return h.hexdigest()


def c_tokens(text):
    # Keep C literals intact while ignoring comments and layout. The source generator's
    # identity must match the boot header even when local comments have been edited.
    tokens = re.findall(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*.*?\*/|//[^\n]*|\s+|[A-Za-z_]\w*|0[xX][0-9a-fA-F]+|[0-9]+|.',
                        text, flags=re.DOTALL)
    return [t for t in tokens if not t.isspace() and not t.startswith('/*') and not t.startswith('//')]


def write_json(path, value):
    Path(path).write_text(json.dumps(value, indent=2, sort_keys=True)+'\n')


def jsonlines(path):
    with Path(path).open() as f:
        for raw in f:
            yield json.loads(raw)


def write_lines(path, rows):
    with Path(path).open('w') as f:
        for row in rows:
            f.write(json.dumps(row, sort_keys=True, ensure_ascii=True)+'\n')


@contextmanager
def locked(work):
    work.mkdir(parents=True, exist_ok=True)
    with (work/'.builder.lock').open('w') as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        yield


def verify_source(pin_path, work):
    pin = json.loads(pin_path.read_text())
    if (pin['product'], pin['board'], pin['version'], pin['build']) != (
            'iPhone10,3', 'd22ap', '16.7.16', '20H392'):
        raise ValueError('Pearl APFS rebuild requires the selected original 20H392 IPSW')
    package = pin_path.parent/pin['filename']
    if package.stat().st_size != pin['size'] or digest(package) != pin['sha256']:
        raise ValueError('IPSW bytes differ from the source pin')
    directory = pin_path.parent/'extracted'/pin['build']
    report = json.loads((directory/'components.json').read_text())
    if report['source'] != pin:
        raise ValueError('component report differs from the firmware pin')
    for role in PARTS:
        record = report['components'][role]
        if Path(record['file']).name != record['file']:
            raise ValueError('unsafe extracted component path')
        path = directory/record['file']
        if path.is_symlink() or path.stat().st_size != record['size'] or digest(path) != record['sha256']:
            raise ValueError('original APFS component bytes changed: '+role)
        print('Verified original '+role, flush=True)
    identity = module('pearl_ios_identity', ROOT/'build/ios-identity.py')
    manifest = directory/'BuildManifest.plist'
    expected_header, boot_identity = identity.identity(manifest, pin, identity.pinned_product(manifest, pin))
    actual_header = identity.HEADER.read_text()
    if c_tokens(actual_header) != c_tokens(expected_header):
        raise ValueError('kernel boot identity C tokens differ from the pinned firmware identity')
    host_uuid = identity.platform_uuid(manifest, pin)
    verified = {'firmware': pin, 'components': report['components'],
                'boot_identity_sha384': boot_identity, 'platform_uuid': host_uuid,
                'source_kind': 'original Apple IPSW APFS components',
                'source_hfs_root_used': False,
                'kernel_identity_header_matches_stock_generator': actual_header == expected_header,
                'kernel_identity_header_c_tokens_match_stock_generator': True}
    write_json(work/'verified-source.json', verified)
    return verified, directory


def build_exporter(work):
    src = ROOT/'build/pearl-apfs/export.cpp'
    base = ROOT/'build/tools/apfs-fuse-source'
    obj = ROOT/'out/ios-tools/apfs-obj'
    out = work/'apfs-export'
    if not (obj/'libapfs.a').is_file():
        raise ValueError('bootstrap-ios-tools.py must build the pinned APFS host library first')
    command = ['c++', '-std=c++17', '-O2', '-include', 'cstdint', '-include', 'cstring',
               '-I', str(base), str(src), str(obj/'libapfs.a'), str(obj/'liblzfse.a'),
               str(obj/'libcrypto.a'), '-lz', '-lbz2', '-o', str(out)]
    compiler_temp = work/'compiler-temp'
    compiler_temp.mkdir(exist_ok=True)
    subprocess.run(command, check=True, env={**os.environ, 'TMPDIR': str(compiler_temp)})
    return out


def finalize_original(directory, role):
    metadata = directory/'metadata.jsonl'
    output = directory/'inventory.jsonl'
    complete = directory/'extraction.json'
    if complete.exists():
        report = json.loads(complete.read_text())
        if report['metadata_sha256'] == digest(metadata) and report['inventory_sha256'] == digest(output):
            return report
        raise ValueError('immutable original extraction audit changed: '+role)
    count, files, dirs, links, size = 0, 0, 0, 0, 0
    with output.open('w') as f:
        for item in jsonlines(metadata):
            path = directory/'root'/item['path']
            kind = stat.S_IFMT(item['mode'])
            if kind == stat.S_IFREG:
                if path.is_symlink() or path.stat().st_size != item['size']:
                    raise ValueError('extracted original file missing/changed: '+str(path))
                item['sha256'] = digest(path)
                with path.open('rb') as source:
                    head = source.read(8)
                item['plain'] = head[:4] in MACHO_MAGICS or head.startswith(b'dyld')
                files += 1
                size += item['size']
            elif kind == stat.S_IFDIR:
                if not path.is_dir() or path.is_symlink():
                    raise ValueError('extracted source directory changed')
                dirs += 1
            elif kind == stat.S_IFLNK:
                if not path.is_symlink() or os.readlink(path) != item['link']:
                    raise ValueError('extracted source symlink changed')
                links += 1
            for a in item.get('xattrs', []):
                source = directory/'xattrs'/a['file']
                if source.stat().st_size != a['bytes']:
                    raise ValueError('extracted original xattr changed')
                a['sha256'] = digest(source)
            f.write(json.dumps(item, sort_keys=True)+'\n')
            count += 1
            if count % 50000 == 0:
                print('Audited original %s: %d entries' % (role, count), flush=True)
    report = {'role': role, 'entries': count, 'regular_files': files, 'directories': dirs,
              'symlinks': links, 'file_bytes': size, 'metadata_sha256': digest(metadata),
              'inventory_sha256': digest(output), 'decoded_from_original_apfs': True,
              'apple_file_bytes_modified': False, 'original_host_files_read_only': True,
              'hardlinks_expanded': True, 'compression_representation_regenerated': True}
    write_json(complete, report)
    output.chmod(0o444)
    metadata.chmod(0o444)
    return report


def extract(work, pin_path):
    verified, directory = verify_source(pin_path, work)
    exporter = build_exporter(work)
    reports = {}
    for role in PARTS:
        target = work/('original-'+role)
        if not target.exists():
            log = work/('export-'+role+'.log')
            with log.open('wb') as f:
                subprocess.run([str(exporter), str(directory/verified['components'][role]['file']),
                                str(target)], stdout=f, stderr=subprocess.STDOUT, check=True)
        if not (target/'metadata.jsonl').exists():
            raise ValueError('incomplete extraction: '+str(target))
        reports[role] = finalize_original(target, role)
        print('Original %s: %d entries, %d bytes' % (role, reports[role]['entries'],
                                                  reports[role]['file_bytes']), flush=True)
    write_json(work/'originals.json', reports)
    return verified


def canonical(path):
    name = path.strip('/')
    if name and any(p in ('', '.', '..') for p in name.split('/')):
        raise ValueError('unsafe image path: '+path)
    return name


def ensure_parent(nodes, name):
    parent = str(PurePosixPath(name).parent)
    if parent == '.':
        parent = ''
    if parent in nodes:
        if not stat.S_ISDIR(nodes[parent]['mode']):
            raise ValueError('image crosses a file/symlink: '+name)
        return
    ensure_parent(nodes, parent)
    nodes[parent] = {'path': parent, 'mode': stat.S_IFDIR | 0o755, 'uid': 0, 'gid': 0,
                     'mtime_ns': STAMP*10**9, 'size': 0, 'bsd_flags': 0, 'link': '', 'xattrs': []}


def add(nodes, path, meta, *, replace=False):
    path = canonical(path)
    meta = {**meta, 'path': path}
    if path:
        ensure_parent(nodes, path)
    previous = nodes.get(path)
    if previous and not replace:
        if stat.S_ISDIR(meta['mode']) and stat.S_ISDIR(previous['mode']):
            return
        if meta.get('sha256') == previous.get('sha256') and meta['mode'] == previous['mode'] and (
                not stat.S_ISLNK(meta['mode']) or meta['link'] == previous['link']):
            return
        raise ValueError('image collision: '+path)
    nodes[path] = meta


def add_file(nodes, destination, source, *, mode=0o644, uid=0, gid=0, replace=False,
             expected_sha256=None):
    source = Path(source)
    sha = digest(source)
    if expected_sha256 and sha != expected_sha256:
        raise ValueError('pinned asset hash changed: '+str(source))
    with source.open('rb') as f:
        magic = f.read(8)
    add(nodes, destination, {'mode': stat.S_IFREG | mode, 'uid': uid, 'gid': gid,
        'mtime_ns': STAMP*10**9, 'size': source.stat().st_size, 'sha256': sha,
        'source_file': str(source), 'plain': magic[:4] in MACHO_MAGICS or magic.startswith(b'dyld'),
        'bsd_flags': 0, 'link': '', 'xattrs': []}, replace=replace)


def bundle_mode(value):
    return value if isinstance(value, int) else int(value, 8)


def generated(work, filename, data):
    path = work/'generated'/filename
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return path


def add_directory(nodes, name, uid=0, gid=0, mode=0o755):
    add(nodes, name, {'mode': stat.S_IFDIR | mode, 'uid': uid, 'gid': gid,
        'mtime_ns': STAMP*10**9, 'size': 0, 'bsd_flags': 0, 'link': '', 'xattrs': []}, replace=True)


def copy_local_tree(nodes, source, destination):
    source = Path(source)
    for current, dirs, files in os.walk(source, followlinks=False):
        relative = Path(current).relative_to(source).as_posix()
        target = destination if relative == '.' else destination+'/'+relative
        add_directory(nodes, target)
        for name in sorted(files+dirs):
            path = Path(current)/name
            if path.is_symlink():
                add(nodes, target+'/'+name, {'mode': stat.S_IFLNK | 0o777, 'uid': 0, 'gid': 0,
                    'mtime_ns': STAMP*10**9, 'size': len(os.fsencode(os.readlink(path))),
                    'link': os.readlink(path), 'bsd_flags': 0, 'xattrs': []})
            elif path.is_file():
                add_file(nodes, target+'/'+name, path, mode=stat.S_IMODE(path.stat().st_mode))


def normalize_deployed_system_apps(nodes, apps):
    """Give only the pinned staged apps' System copies the registrar's metadata.

    The stock staging tree belongs to mobile; the immutable /Applications
    deployment belongs to root. Copies in the original staging/audit paths
    keep their original metadata and all Apple file contents stay unchanged.
    """
    parent = nodes['Applications']
    if not stat.S_ISDIR(parent['mode']) or parent['uid'] != 0:
        raise ValueError('original /Applications directory is not root-owned')
    # Stock /Applications is root:admin 0775. The registrar deliberately does
    # not traverse group-writable directories, including on a read-only root.
    updates = {'Applications': {**parent, 'mode': parent['mode'] & ~0o022}}
    names = sorted(set(apps))
    if any(not name.endswith('.app') or '/' in name or canonical(name) != name for name in names):
        raise ValueError('unsafe staged system app name')
    prefixes = {name: 'Applications/'+name for name in names}
    for name, prefix in prefixes.items():
        if prefix not in nodes or not stat.S_ISDIR(nodes[prefix]['mode']):
            raise ValueError('missing complete staged system app: '+name)
    changed = 0
    for path, meta in list(nodes.items()):
        parts = path.split('/', 2)
        if len(parts) < 2 or parts[0] != 'Applications' or parts[1] not in prefixes:
            continue
        expected = 'private/var/staged_system_apps/'+path[len('Applications/'):]
        if meta.get('origin_role') != 'OS' or meta.get('origin_path') != expected:
            raise ValueError('deployed bundle is not the pinned original stage: '+path)
        if not (stat.S_ISDIR(meta['mode']) or stat.S_ISREG(meta['mode']) or stat.S_ISLNK(meta['mode'])):
            raise ValueError('unsupported original staged app node: '+path)
        mode = meta['mode']
        if not stat.S_ISLNK(mode):
            mode &= ~(0o022 | stat.S_ISUID | stat.S_ISGID | stat.S_ISVTX)
        updates[path] = {**meta, 'uid': 0, 'gid': 0, 'mode': mode}
        changed += 1
    nodes.update(updates)
    return {'applications_directory_original_mode': parent['mode'],
            'applications_directory_mode': nodes['Applications']['mode'],
            'root_owned_staged_bundles': names, 'deployed_entries': changed,
            'original_staging_and_audit_metadata_preserved': True,
            'apple_file_contents_modified': False}


CONTAINER_SEED_DIRECTORIES = (
    ('private/var/containers', 0, 0, 0o755),
    ('private/var/containers/Bundle', 33, 33, 0o755),
    ('private/var/containers/Bundle/Application', 33, 33, 0o755),
    ('private/var/containers/Data', 0, 0, 0o755),
    ('private/var/containers/Data/System', 0, 0, 0o755),
    ('private/var/containers/Shared', 0, 0, 0o755),
    ('private/var/containers/Shared/SystemGroup', 0, 0, 0o755),
    ('private/var/containers/Temp', 0, 0, 0o755),
)


def add_container_seed(nodes):
    """Supply MCM's parent directories, leaving container identities to MCM.

    These roots are also created by the existing restore flow. The stock
    containermanagerd job specifies _installd (33) for bundle ownership and
    root for system containers. A fresh RAM var has no factory Data volume
    from which these directories could otherwise appear.
    """
    for name, _uid, _gid, _mode in CONTAINER_SEED_DIRECTORIES:
        parts = name.split('/')
        for length in range(1, len(parts) + 1):
            parent = '/'.join(parts[:length])
            row = nodes.get(parent)
            if row is not None and (row.get('path') != parent or
                                    not stat.S_ISDIR(row.get('mode', 0))):
                raise ValueError('container seed path crosses a file or symlink: ' + parent)
    for name, uid, gid, mode in CONTAINER_SEED_DIRECTORIES:
        add_directory(nodes, name, uid, gid, mode)
    return {name: {'uid': uid, 'gid': gid, 'mode': '%04o' % mode}
            for name, uid, gid, mode in CONTAINER_SEED_DIRECTORIES}


def add_migration_seed(nodes, work, verified):
    """Use the working HFS same-build AnyHost/CurrentHost migration state."""
    build = verified['firmware']['build']
    host_uuid = str(uuid.UUID(verified['platform_uuid'])).upper()
    if not re.fullmatch(r'[0-9A-Za-z]{3,32}', build):
        raise ValueError('invalid migration build')
    prefs = 'private/var/mobile/Library/Preferences'
    add_directory(nodes, prefs+'/ByHost', 501, 501, 0o755)
    values = {'LastSystemVersion': build,
              'DMUserDataDisposition': {'SyntheticDidUpgrade': False, 'buildVersion': build}}
    names = [prefs+'/com.apple.migration.plist']
    names += [prefs+'/ByHost/com.apple.migration.'+value+'.plist'
              for value in (host_uuid, host_uuid.lower())]
    for index, name in enumerate(names):
        source = generated(work, 'migration-same-build-%d.plist' % index,
                           plistlib.dumps(values, fmt=plistlib.FMT_BINARY))
        add_file(nodes, name, source, mode=0o600, uid=501, gid=501, replace=True)
    return {'build': build, 'platform_uuid': host_uuid, 'preference_paths': names,
            'same_build_completion_prepared': True, 'hardware_runtime_verified': False}


def add_gui_seed(nodes, work, verified):
    for name, uid, gid, mode in (
            ('private/var/root', 0, 0, 0o700), ('private/var/root/Library', 0, 0, 0o700),
            ('private/var/mobile', 501, 501, 0o755),
            ('private/var/mobile/Library', 501, 501, 0o755),
            ('private/var/mobile/Library/Preferences', 501, 501, 0o755),
            ('private/var/mobile/Library/Logs', 501, 501, 0o755),
            ('private/var/mobile/Media', 501, 501, 0o755),
            ('private/var/mobile/Containers', 501, 501, 0o755),
            ('private/var/mobile/Containers/Data', 501, 501, 0o755),
            ('private/var/mobile/Containers/Data/Application', 501, 501, 0o755),
            ('private/var/mobile/Containers/Shared', 501, 501, 0o755),
            ('private/var/mobile/Containers/Shared/AppGroup', 501, 501, 0o755),
            ('private/var/run', 0, 0, 0o755), ('private/var/tmp', 0, 0, 0o1777),
            ('private/var/keybags', 0, 0, 0o700),
            ('private/var/db/diagnostics', 272, 272, 0o751),
            ('private/var/db/diagnostics/timesync', 272, 272, 0o755),
            ('private/var/db/uuidtext', 272, 272, 0o755),
            ('private/var/db/pearl', 0, 0, 0o755)):
        add_directory(nodes, name, uid, gid, mode)
    for name in ('diagnostics', 'diagnostics/timesync', 'uuidtext'):
        source = generated(work, 'empty', b'')
        add_file(nodes, 'private/var/db/'+name+'/.migrated', source, uid=272, gid=272, replace=True)
    seed_prefs = {
        'com.apple.purplebuddy': {'SetupDone': True, 'SetupFinishedAllSteps': True,
            'SetupVersion': 11, 'daemonizeNeedsToRun': False},
        'com.apple.purplebuddy.notbackedup': {k: False for k in (
            'ShouldRunDiagnosticsMiniBuddy', 'ShouldRunHSA2MiniBuddy', 'ShouldRunKeychainSyncMiniBuddy',
            'ShouldRunMesaMiniBuddy', 'ShouldRunPaymentMiniBuddy', 'ShouldRunStandardMiniBuddy',
            'SilentICDPUpgrade')},
        'com.apple.managedconfiguration.notbackedup': {
            'LockdownActivationIndicatesCloudConfigurationAvailable': False},
        'com.apple.springboard': {'MCForceShowCloudConfigurationUI': False},
    }
    for name, prefs in seed_prefs.items():
        source = generated(work, name+'.plist', plistlib.dumps(prefs, fmt=plistlib.FMT_BINARY))
        add_file(nodes, 'private/var/mobile/Library/Preferences/'+name+'.plist', source,
                 mode=0o600, uid=501, gid=501, replace=True)
    migration = add_migration_seed(nodes, work, verified)
    bag = generated(work, 'systembag.kb', plistlib.dumps(
        {'KeyBagKeys': b'Pearl APFS unprotected development bag; no SEP keys'}))
    add_file(nodes, 'private/var/keybags/systembag.kb', bag, mode=0o600, replace=True)
    state = {'firmware_build': verified['firmware']['build'], 'clean_rebuild': True,
             'old_personal_data_imported': False, 'experimental_no_sep': True}
    source = generated(work, 'fresh-data.json', (json.dumps(state, sort_keys=True)+'\n').encode())
    add_file(nodes, 'private/var/db/pearl/fresh-data.json', source, replace=True)
    return migration


def seed_tar(nodes, work, filename='var_seed.tar'):
    boot_policy = module('pearl_launchd_boot_policy', ROOT/'build/pearl-apfs/boot-policy.py')
    disabled_policy = boot_policy.apply_commcenter_boot_policy(nodes, work)
    container_roots = add_container_seed(nodes)
    prefix = 'private/var/'
    target = work/'generated'/filename
    target.parent.mkdir(parents=True, exist_ok=True)
    count, size = 0, 0
    with tarfile.open(target, 'w', format=tarfile.USTAR_FORMAT) as tar:
        for name, meta in sorted(nodes.items(), key=lambda pair: (pair[0].count('/'), pair[0])):
            if not name.startswith(prefix) or name.startswith(prefix+'staged_system_apps/') or name == prefix+'staged_system_apps':
                continue
            info = tarfile.TarInfo(name[len(prefix):])
            info.uid, info.gid = meta['uid'], meta['gid']
            info.mode = stat.S_IMODE(meta['mode'])
            info.mtime = meta.get('mtime_ns', STAMP*10**9)//10**9
            info.uname, info.gname = '', ''
            if stat.S_ISDIR(meta['mode']):
                info.type = tarfile.DIRTYPE
                tar.addfile(info)
            elif stat.S_ISLNK(meta['mode']):
                info.type, info.linkname = tarfile.SYMTYPE, meta['link']
                tar.addfile(info)
            elif stat.S_ISREG(meta['mode']):
                info.size = meta['size']
                with Path(meta['source_file']).open('rb') as f:
                    tar.addfile(info, f)
                size += info.size
            else:
                continue
            count += 1
    return target, {'format': 'ustar', 'entries': count, 'file_bytes': size,
                    'sha256': digest(target), 'staged_system_apps_seeded_into_ram': False,
                    'launchd_boot_policy': disabled_policy, 'container_parent_directories': container_roots}


def materialize(nodes, output):
    if output.exists():
        raise ValueError('assembled tree already exists; choose a fresh --work directory')
    output.mkdir(parents=True)
    for index, (name, item) in enumerate(sorted(nodes.items(), key=lambda p: (p[0].count('/'), p[0]))):
        if not name:
            continue
        target = output/name
        if stat.S_ISDIR(item['mode']):
            target.mkdir(exist_ok=True)
        elif stat.S_ISLNK(item['mode']):
            target.symlink_to(item['link'])
        elif stat.S_ISREG(item['mode']):
            # The immutable originals never get written through: generated overlays have separate sources.
            os.link(item['source_file'], target)
        if index and index % 50000 == 0:
            print('Assembled %d entries' % index, flush=True)


def assemble(work, assets, registrar_bundle=None, varstore_bundle=None, statusbar=None):
    verified = json.loads((work/'verified-source.json').read_text())
    originals = json.loads((work/'originals.json').read_text())
    nodes = {'': {'path': '', 'mode': stat.S_IFDIR | 0o755, 'uid': 0, 'gid': 0,
                  'mtime_ns': STAMP*10**9, 'size': 0, 'link': '', 'bsd_flags': 0, 'xattrs': []}}
    source_rows = {}
    for role, prefix in (('OS', ''), ('SystemOS', 'private/preboot/Cryptexes/OS'),
                         ('AppOS', 'private/preboot/Cryptexes/App')):
        source_rows[role] = {}
        original = work/('original-'+role)
        for row in jsonlines(original/'inventory.jsonl'):
            source_rows[role][row['path']] = row
            name = prefix+'/'+row['path'] if prefix and row['path'] else prefix or row['path']
            meta = {**row, 'origin_role': role, 'origin_path': row['path']}
            if stat.S_ISREG(meta['mode']):
                meta['source_file'] = str(original/'root'/row['path'])
            meta['xattrs'] = [{**a, 'source': str(original/'xattrs'/a['file'])}
                              for a in row.get('xattrs', [])]
            add(nodes, name, meta)
    aliases = 0
    for role in ('OS', 'App'):
        prefix = 'private/preboot/Cryptexes/'+role+'/'
        for name, meta in list(nodes.items()):
            if name.startswith(prefix) and not stat.S_ISDIR(meta['mode']):
                target = name[len(prefix):]
                if target in nodes:
                    continue
                parent = PurePosixPath(target).parent
                blocked = False
                while str(parent) != '.':
                    if str(parent) in nodes and not stat.S_ISDIR(nodes[str(parent)]['mode']):
                        blocked = True
                        break
                    parent = parent.parent
                if not blocked:
                    add(nodes, target, meta)
                    aliases += 1
    # Keep the complete original stage in immutable APFS content. /private/var is overlaid at boot;
    # this separately reachable copy remains auditable without mounting the base volume again.
    staged = 'private/var/staged_system_apps/'
    apps = []
    for name, meta in source_rows['OS'].items():
        if not name.startswith(staged):
            continue
        tail = name[len(staged):]
        if '/' not in tail and stat.S_ISDIR(meta['mode']):
            apps.append(tail)
        actual = nodes[name]
        add(nodes, 'Applications/'+tail, actual)
        add(nodes, 'usr/share/pearl/original-staged-system-apps/'+tail, actual)
    if len(apps) != 32 or any(not name.endswith('.app') for name in apps):
        raise ValueError('expected all 32 complete staged applications from original 20H392')
    app_metadata = normalize_deployed_system_apps(nodes, apps)
    firmware = 'usr/standalone/firmware'
    preboot = 'private/preboot/'+verified['boot_identity_sha384'].upper()+'/'
    for name, meta in list(nodes.items()):
        if name == firmware or name.startswith(firmware+'/'):
            add(nodes, preboot+name, meta)
    migration = add_gui_seed(nodes, work, verified)
    asset_hashes = json.loads((assets/'asset-hashes.json').read_text())
    for name, pin in asset_hashes.items():
        path = assets/name
        if path.stat().st_size != pin['bytes'] or digest(path) != pin['sha256']:
            raise ValueError('GPU checkpoint asset changed: '+name)
    gpu = assets/'gpu-userspace'
    gpu_manifest = json.loads((gpu/'manifest.json').read_text())
    for src, dest in (('libtiny.dylib', 'usr/lib/libpearl-tiny.dylib'),
                      ('libvulkan_panfrost.dylib', 'usr/lib/libpearl-panvk.dylib')):
        add_file(nodes, dest, gpu/src, expected_sha256=gpu_manifest['files'][src]['sha256'])
    copy_local_tree(nodes, gpu/'PearlGPUTest.app', 'Applications/PearlGPUTest.app')
    copy_local_tree(nodes, assets/'PearlMetal.bundle', 'System/Library/Extensions/PearlMetal.bundle')
    # Wallpaper Collections.plist alias + PortraitFilters disabled + poster checks.
    wallpaper_base = 'Library/Wallpaper/Collections/Collections'
    if wallpaper_base+'~iphone.plist' in nodes:
        add(nodes, wallpaper_base+'.plist', nodes[wallpaper_base+'~iphone.plist'], replace=True)
    portrait_filter = 'System/Library/CoreImage/PortraitFilters.cifilter'
    if portrait_filter in nodes and stat.S_ISDIR(nodes[portrait_filter]['mode']):
        for p in sorted(k for k in nodes if k == portrait_filter or k.startswith(portrait_filter+'/')):
            add(nodes, portrait_filter+'.disabled'+p[len(portrait_filter):], nodes.pop(p), replace=True)
    for parent, identifier in (
            ('System/Library/PrivateFrameworks/WallpaperKit.framework/PlugIns/CollectionsPoster.appex',
             'com.apple.WallpaperKit.CollectionsPoster'),
            ('System/Library/PrivateFrameworks/GradientPoster.framework/PlugIns/GradientPosterExtension.appex',
             'com.apple.GradientPoster.GradientPosterExtension'),
            ('Applications/PaperBoard.app/PlugIns/LegacyPoster.appex',
             'com.apple.PaperBoard.LegacyPoster')):
        info = plistlib.loads(Path(nodes[parent+'/Info.plist']['source_file']).read_bytes())
        if info.get('CFBundleIdentifier') != identifier:
            raise ValueError('unexpected wallpaper extension identity: '+parent)
        exe = parent+'/'+info['CFBundleExecutable']
        if not nodes[exe].get('plain') or not (nodes[exe]['mode'] & 0o111):
            raise ValueError('wallpaper extension not executable: '+exe)
    # Retain the previously approved installer bytes and history as inert audit material. Its mutable
    # RootVFS deploy path must never be a startup job against this immutable APFS root.
    for name in ('gpu-test', 'manifest.json', 'app-registration.plist', 'app-entitlements.plist'):
        add_file(nodes, 'usr/share/pearl/rebuild-history/u13/'+name, gpu/name)
    for name in ('metal-build.json', 'asset-hashes.json'):
        add_file(nodes, 'usr/share/pearl/rebuild-history/u13/'+name, assets/name)
    cache_path = 'System/Library/xpc/launchd.plist'
    original_cache = Path(nodes[cache_path]['source_file']).read_bytes()
    cache = plistlib.loads(original_cache)
    old_jobs = copy.deepcopy(cache.get('LaunchDaemons'))
    if cache.get('VersionNumber') != 7 or not isinstance(old_jobs, dict):
        raise ValueError('original firmware launchd cache is not Version7')
    original_job_count = len(old_jobs)
    added_jobs = []
    for bundle in (registrar_bundle, varstore_bundle):
        if bundle is None:
            continue
        bundle = Path(bundle)
        manifest = json.loads((bundle/'manifest.json').read_text())
        for record in manifest['files']:
            source = bundle/record['file']
            if 'bytes' in record and source.stat().st_size != record['bytes']:
                raise ValueError('pinned launch bundle asset size changed: '+str(source))
            if canonical(record['path']) == 'sbin/launchd':
                add(nodes, 'usr/libexec/pearl-original/launchd', nodes['sbin/launchd'])
            add_file(nodes, record['path'], source, mode=bundle_mode(record.get('mode', '0644')),
                     expected_sha256=record['sha256'], replace=record.get('replace', False))
        for file in manifest.get('launch_jobs', []):
            job = plistlib.loads((bundle/file).read_bytes())
            target = '/System/Library/LaunchDaemons/'+Path(file).name
            if target in cache['LaunchDaemons']:
                raise ValueError('new launch job collides with original firmware job')
            cache['LaunchDaemons'][target] = job
            added_jobs.append(job['Label'])
    if registrar_bundle is None:
        print('No existing-application registrar bundle supplied; no mutable installer job added', flush=True)
    if statusbar:
        helper = module('pearl_statusbar_prepare', ROOT/'build/pearl-statusbar/prepare.py')
        sb = Path(statusbar)
        sb_manifest = json.loads((sb/'manifest.json').read_text())
        library = sb/'libpearl-statusbar.dylib'
        sb_pin = next(f for f in sb_manifest['files'] if f['path'] == '/usr/lib/pearl/libpearl-statusbar.dylib')
        add_file(nodes, 'usr/lib/pearl/libpearl-statusbar.dylib', library, mode=0o755,
                 expected_sha256=sb_pin['sha256'])
        cache_bytes = helper.augment_launchd_cache(plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False))
        cache = plistlib.loads(cache_bytes)
    cache_bytes = plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False)
    # Every original job survives with its original values, apart from the intentional SpringBoard env.
    if not set(old_jobs).issubset(cache['LaunchDaemons']):
        raise ValueError('original launchd services removed')
    for name, job in old_jobs.items():
        actual = cache['LaunchDaemons'][name]
        if statusbar and name == '/System/Library/LaunchDaemons/com.apple.SpringBoard.plist':
            actual = copy.deepcopy(actual)
            if 'EnvironmentVariables' not in job:
                actual.pop('EnvironmentVariables', None)
            else:
                actual['EnvironmentVariables'] = copy.deepcopy(job['EnvironmentVariables'])
        if actual != job:
            raise ValueError('original launchd service fields changed: '+name)
    clean = generated(work, 'launchd-original.plist', original_cache)
    merged = generated(work, 'launchd-apfs.plist', cache_bytes)
    add_file(nodes, 'usr/share/pearl/rebuild-history/launchd-original.plist', clean)
    add_file(nodes, cache_path, merged, replace=True)
    tar, seed = seed_tar(nodes, work)
    add_file(nodes, 'usr/share/pearl/var_seed.tar', tar)
    marker = {'format_version': FORMAT_VERSION, 'reconstructed_from': verified['firmware'],
        'source_hfs_root_used': False, 'clean_rebuild': True, 'old_personal_data_imported': False,
        'filesystem': 'APFS', 'system_volume': 'PearlSystem', 'store_volume': 'YukinoStore',
        'system_mount': 'read-only', 'writable_var': 'ramfs seeded from USTAR',
        'persistence': 'two fixed preallocated APFS archive files, 256MiB each',
        'general_apfs_metadata_transactions': False, 'snapshot_transactions': False,
        'encryption_or_sep_data_protection': False, 'apple_binaries_modified': False,
        'staged_apps_deployed_complete': sorted(apps), 'immutable_staged_originals':
        '/usr/share/pearl/original-staged-system-apps', 'cryptex_aliases': aliases,
        'system_app_metadata_overlay': app_metadata,
        'original_launchd_jobs': original_job_count, 'added_launch_jobs': added_jobs,
        'gpu_assets_checkpoint': {k: v for k, v in asset_hashes.items() if not k.endswith('.c')},
        'var_seed': seed, 'original_extractions': originals, 'migration_state': migration,
        'disabled_mutable_root_installer': True, 'kernel_bootarg_requirement': 'mali-test=0',
        'hardware_runtime_verified': False}
    if varstore_bundle is not None:
        marker['init_store_bundle'] = json.loads((Path(varstore_bundle)/'manifest.json').read_text())
    marker_file = generated(work, 'apfs-rebuild.json', (json.dumps(marker, sort_keys=True, indent=2)+'\n').encode())
    add_file(nodes, 'usr/share/pearl/apfs-rebuild.json', marker_file)
    ordered = sorted(nodes.values(), key=lambda n: (n['path'].count('/'), n['path']))
    write_lines(work/'system-manifest.jsonl', ordered)
    write_json(work/'assembly.json', {**marker, 'entries': len(nodes),
        'logical_file_bytes': sum(n['size'] for n in ordered if stat.S_ISREG(n['mode'])),
        'applications': sum(n['path'].startswith('Applications/') and n['path'].count('/') == 1 and
                            stat.S_ISDIR(n['mode']) and n['path'].endswith('.app') for n in ordered),
        'applications_top_level_entries': sum(n['path'].startswith('Applications/') and
                                              n['path'].count('/') == 1 for n in ordered)})
    materialize(nodes, work/'system')
    store = work/'store'
    if store.exists():
        raise ValueError('store tree already exists')
    store.mkdir()
    rows = [{'path': '', 'mode': stat.S_IFDIR | 0o700, 'uid': 0, 'gid': 0,
             'mtime_ns': STAMP*10**9, 'size': 0, 'link': '', 'bsd_flags': 0, 'xattrs': []}]
    for index in range(2):
        path = store/('slot'+str(index))
        with path.open('wb') as f:
            f.truncate(256 << 20)
        rows.append({'path': path.name, 'mode': stat.S_IFREG | 0o600, 'uid': 0, 'gid': 0,
            'mtime_ns': STAMP*10**9, 'size': 256 << 20, 'plain': True,
            'link': '', 'bsd_flags': 0, 'xattrs': []})
    write_lines(work/'store-manifest.jsonl', rows)
    config = {'timestamp': STAMP, 'plain': ['usr/standalone/firmware'], 'volumes': [
        {'name': 'PearlSystem', 'root': str(work/'system'), 'manifest': str(work/'system-manifest.jsonl'), 'compress': True},
        {'name': 'YukinoStore', 'root': str(store), 'manifest': str(work/'store-manifest.jsonl'), 'compress': False}]}
    write_json(work/'format-config.json', config)
    print('APFS assembly: %d entries; %d complete staged apps; %d original launchd jobs' % (
        len(nodes), len(apps), original_job_count), flush=True)


def image(work, output, jobs, limit):
    assembly = json.loads((work/'assembly.json').read_text())
    if not assembly.get('init_store_bundle') or not (work/'system/usr/libexec/pearl-original/launchd').is_file():
        raise ValueError('production APFS needs the verified init/store bundle and preserved original launchd')
    if not {'org.pearl.system-apps', 'org.pearl.varstore'}.issubset(assembly['added_launch_jobs']):
        raise ValueError('production APFS needs the finite native registrar and var persistence job')
    adapter = module('pearl_apfs_format', ROOT/'build/pearl-apfs/format.py')
    config = json.loads((work/'format-config.json').read_text())
    report = adapter.create(output, config['volumes'], jobs=jobs, timestamp=config['timestamp'], plain=config['plain'])
    report['sha256'] = digest(output)
    report['bytes'] = output.stat().st_size
    report['partition_capacity_bytes'] = limit
    report['fits_partition'] = report['bytes'] <= limit if limit else None
    write_json(Path(str(output)+'.format.json'), report)
    if limit and not report['fits_partition']:
        raise ValueError('APFS image exceeds the explicitly supplied partition capacity; never flash it')
    return report


def attach_bundle(work, bundle):
    """Finish an already assembled tree with a separately verified init/store bundle."""
    if (work/'ios-20H392.apfs').exists():
        raise ValueError('attach the init bundle before formatting the final image')
    bundle = Path(bundle)
    nodes = {row['path']: row for row in jsonlines(work/'system-manifest.jsonl')}
    before_paths = set(nodes)
    changed = set()
    assembly = json.loads((work/'assembly.json').read_text())
    manifest = json.loads((bundle/'manifest.json').read_text())
    cache_name = 'System/Library/xpc/launchd.plist'
    cache = plistlib.loads((work/'system'/cache_name).read_bytes())
    previous_jobs = copy.deepcopy(cache['LaunchDaemons'])
    for record in manifest['files']:
        source = bundle/record['file']
        if 'bytes' in record and source.stat().st_size != record['bytes']:
            raise ValueError('pinned init bundle asset size changed')
        name = canonical(record['path'])
        if name == 'sbin/launchd':
            saved = 'usr/libexec/pearl-original/launchd'
            if saved not in nodes:
                add(nodes, saved, nodes[name])
                changed.add(saved)
        add_file(nodes, name, source, mode=bundle_mode(record.get('mode', '0644')),
                 expected_sha256=record['sha256'], replace=record.get('replace', False))
        changed.add(name)
    added = []
    for file in manifest.get('launch_jobs', []):
        job = plistlib.loads((bundle/file).read_bytes())
        target = '/System/Library/LaunchDaemons/'+Path(file).name
        if target in cache['LaunchDaemons']:
            if cache['LaunchDaemons'][target] == job:
                continue
            raise ValueError('init launch job collides with an existing job')
        cache['LaunchDaemons'][target] = job
        added.append(job['Label'])
    if any(cache['LaunchDaemons'][name] != value for name, value in previous_jobs.items()):
        raise ValueError('init bundle changed an existing launchd service')
    merged = generated(work, 'launchd-final.plist', plistlib.dumps(cache, fmt=plistlib.FMT_BINARY, sort_keys=False))
    add_file(nodes, cache_name, merged, replace=True)
    changed.add(cache_name)
    tar, seed = seed_tar(nodes, work, filename='var_seed-final.tar')
    add_file(nodes, 'usr/share/pearl/var_seed.tar', tar, replace=True)
    changed.add('usr/share/pearl/var_seed.tar')
    assembly['added_launch_jobs'] += added
    assembly['var_seed'] = seed
    assembly['init_store_bundle'] = manifest
    marker_path = generated(work, 'apfs-rebuild-final.json',
                            (json.dumps(assembly, sort_keys=True, indent=2)+'\n').encode())
    add_file(nodes, 'usr/share/pearl/apfs-rebuild.json', marker_path, replace=True)
    changed.add('usr/share/pearl/apfs-rebuild.json')
    changed |= set(nodes)-before_paths
    root = work/'system'
    for name in sorted(changed, key=lambda p: (p.count('/'), p)):
        row, target = nodes[name], root/name
        if stat.S_ISDIR(row['mode']):
            target.mkdir(exist_ok=True)
        elif stat.S_ISREG(row['mode']):
            temporary = target.with_name(target.name+'.pearl-new-'+str(os.getpid()))
            os.link(row['source_file'], temporary)
            os.replace(temporary, target)
        elif stat.S_ISLNK(row['mode']):
            temporary = target.with_name(target.name+'.pearl-new-'+str(os.getpid()))
            temporary.symlink_to(row['link'])
            os.replace(temporary, target)
    ordered = sorted(nodes.values(), key=lambda n: (n['path'].count('/'), n['path']))
    write_lines(work/'system-manifest.jsonl', ordered)
    assembly['entries'] = len(nodes)
    assembly['logical_file_bytes'] = sum(n['size'] for n in ordered if stat.S_ISREG(n['mode']))
    write_json(work/'assembly.json', assembly)
    print('Final APFS assembly includes init/store bundle: %d files, %d new launch jobs' % (
        len(manifest['files']), len(added)), flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('phase', choices=('extract', 'assemble', 'attach-bundle', 'image', 'check', 'demo', 'build'))
    p.add_argument('--work', type=Path, default=DEFAULT_WORK)
    p.add_argument('--source-pin', type=Path, default=ROOT/'ipsw/source.json')
    p.add_argument('--output', type=Path)
    p.add_argument('--asset-snapshot', type=Path, default=DEFAULT_ASSETS)
    p.add_argument('--registrar-bundle', type=Path)
    p.add_argument('--varstore-bundle', type=Path)
    p.add_argument('--statusbar-bundle', type=Path, default=ROOT/'out/pearl/statusbar-userspace')
    p.add_argument('--jobs', type=int, default=2)
    p.add_argument('--partition-capacity-bytes', type=int)
    a = p.parse_args()
    if not 1 <= a.jobs <= 16:
        p.error('--jobs must be between 1 and 16')
    work = a.work.resolve()
    output = (a.output or work/'ios-20H392.apfs').resolve()
    with locked(work):
        if a.phase in ('extract', 'build'):
            extract(work, a.source_pin.resolve())
        if a.phase in ('assemble', 'build'):
            assemble(work, a.asset_snapshot.resolve(), a.registrar_bundle, a.varstore_bundle,
                     a.statusbar_bundle if a.statusbar_bundle.exists() else None)
        if a.phase == 'attach-bundle':
            if a.varstore_bundle is None:
                p.error('attach-bundle requires --varstore-bundle')
            attach_bundle(work, a.varstore_bundle)
        if a.phase in ('image', 'build'):
            image(work, output, a.jobs, a.partition_capacity_bytes)
        if a.phase in ('check', 'build'):
            subprocess.run([sys.executable, str(ROOT/'build/pearl-apfs/check.py'), str(output),
                '--manifest', str(work/'system-manifest.jsonl'), '--report', str(output)+'.preflight.json'], check=True)
        if a.phase == 'demo':
            subprocess.run([sys.executable, str(ROOT/'build/pearl-apfs/demo.py'), '--work', str(work/'demo')], check=True)


if __name__ == '__main__':
    main()
