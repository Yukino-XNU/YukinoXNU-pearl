#!/usr/bin/env python3
"""Exercise the actual APFS formatter/parser on a bounded host-only fixture."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import stat
import sys

HERE = Path(__file__).resolve().parent


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    sys.modules[name] = m
    spec.loader.exec_module(m)
    return m


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def inventory(tree, out):
    rows = []
    for current, dirs, files in os.walk(tree, followlinks=False):
        for path in [Path(current)]+[Path(current)/name for name in sorted(files)]:
            name = path.relative_to(tree).as_posix()
            name = '' if name == '.' else name
            info = path.lstat()
            row = {'path': name, 'mode': info.st_mode, 'uid': 0, 'gid': 0,
                   'mtime_ns': 1777507200*10**9, 'size': info.st_size if path.is_file() else 0,
                   'bsd_flags': 0, 'xattrs': [], 'link': os.readlink(path) if path.is_symlink() else ''}
            if stat.S_ISREG(info.st_mode):
                row['sha256'] = sha(path)
                row['plain'] = name.startswith('plain/') or name.startswith('slot')
            if name == 'mobile':
                row['uid'], row['gid'] = 501, 501
            rows.append(row)
        # Directory symlinks are not walked, and must still get a record.
        for name in dirs[:]:
            path = Path(current)/name
            if path.is_symlink():
                rows.append({'path': path.relative_to(tree).as_posix(), 'mode': path.lstat().st_mode,
                    'uid': 0, 'gid': 0, 'mtime_ns': 1777507200*10**9, 'size': 0,
                    'link': os.readlink(path), 'bsd_flags': 0, 'xattrs': []})
                dirs.remove(name)
    rows.sort(key=lambda row: (row['path'].count('/'), row['path']))
    out.write_text(''.join(json.dumps(row, sort_keys=True)+'\n' for row in rows))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--work', type=Path, required=True)
    a = p.parse_args()
    if a.work.exists():
        raise ValueError('demo work already exists; select a fresh directory')
    system, store = a.work/'system', a.work/'store'
    (system/'mobile').mkdir(parents=True)
    (system/'plain').mkdir()
    (system/'compressed-inline').write_bytes(b'APFS inline fixture\n'*5)
    (system/'compressed-rsrc').write_bytes(bytes(range(256))*2048)
    (system/'plain/mmap-file').write_bytes(b'\xcf\xfa\xed\xfe'+bytes(range(256))*256)
    (system/'mobile/pref').write_bytes(b'the mobile uid and group are metadata, not host chown\n')
    (system/'var-link').symlink_to('mobile')
    (system/'plain/mmap-file').chmod(0o755)
    store.mkdir()
    for index in range(2):
        path = store/('slot'+str(index))
        with path.open('wb') as f:
            f.truncate(2 << 20)
        path.chmod(0o600)
    sm, tm = a.work/'system.jsonl', a.work/'store.jsonl'
    inventory(system, sm)
    inventory(store, tm)
    formatter = module('pearl_demo_formatter', HERE/'format.py')
    checker = module('pearl_demo_checker', HERE/'check.py')
    configs = [{'name': 'PearlSystem', 'root': str(system), 'manifest': str(sm), 'compress': True},
               {'name': 'HakiosStore', 'root': str(store), 'manifest': str(tm), 'compress': False}]
    first, second = a.work/'first.apfs', a.work/'second.apfs'
    formatter.create(first, configs, jobs=2)
    report = checker.check(first, sm, slot_bytes=2 << 20)
    formatter.create(second, configs, jobs=2)
    if sha(first) != sha(second):
        raise ValueError('APFS formatter output is not byte-for-byte deterministic')
    reader = checker.apfs.Container(str(first))
    volume = reader.volumes()[0]
    compressed = {}
    for name in ('compressed-inline', 'compressed-rsrc'):
        oid = volume.lookup('/'+name)[0]
        compressed[name] = int.from_bytes(volume.inode(oid).decmpfs[4:8], 'little')
    if compressed != {'compressed-inline': 3, 'compressed-rsrc': 4}:
        raise ValueError('fixture did not exercise both actual APFS zlib representations')
    metadata_block = volume.addr
    reader.close()
    corrupt = a.work/'corrupt.apfs'
    corrupt.write_bytes(first.read_bytes())
    with corrupt.open('r+b') as f:
        f.seek(metadata_block*4096+40)
        original = f.read(1)
        f.seek(-1, 1)
        f.write(bytes([original[0] ^ 1]))
    rejected = False
    try:
        checker.check(corrupt, sm, slot_bytes=2 << 20)
    except (ValueError, checker.apfs.ApfsError):
        rejected = True
    if not rejected:
        raise ValueError('corrupt APFS volume metadata was accepted')
    report.update({'deterministic_sha256': sha(first), 'metadata_corruption_rejected': True,
                   'compression_types_exercised': compressed,
                   'bounded_fixture_only': True, 'hardware_runtime_verified': False})
    (a.work/'verification.json').write_text(json.dumps(report, indent=2, sort_keys=True)+'\n')
    print('APFS bounded demo passed: deterministic container, real zlib3/4, plain mmap, store mapping, corrupt metadata rejected')


if __name__ == '__main__':
    main()
