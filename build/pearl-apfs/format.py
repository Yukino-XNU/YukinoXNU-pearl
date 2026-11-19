#!/usr/bin/env python3
"""Deterministic APFS formatting with bounded compression and Darwin metadata.

The pinned formatter emits the APFS checkpoint and trees. This adapter bounds the
compression queue, keeps Mach-O/cache/firmware bytes plain for mmap and device use,
and applies metadata independently of the host filesystem's uid namespace.
"""
import argparse
from collections import deque
from concurrent.futures import ProcessPoolExecutor
import importlib.util
import json
import multiprocessing
import os
from pathlib import Path
import stat
import struct
import sys

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('pearl_mkapfs', HERE/'vendor/mkapfs.py')
mk = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = mk
spec.loader.exec_module(mk)


def bounded_map(pool, function, items, width):
    pending = deque()
    iterator = iter(items)
    for _ in range(width):
        try:
            pending.append(pool.submit(function, next(iterator)))
        except StopIteration:
            break
    while pending:
        result = pending.popleft().result()
        try:
            pending.append(pool.submit(function, next(iterator)))
        except StopIteration:
            pass
        yield result


def input_tree(root, manifest):
    node = mk.Node('', stat.S_IFDIR | 0o755)
    node.meta = {}
    for raw in Path(manifest).open():
        meta = json.loads(raw)
        name = meta['path'].strip('/')
        if any(p in ('', '.', '..') for p in name.split('/')) and name:
            raise ValueError('unsafe image path: '+name)
        if not name:
            node.mode, node.uid, node.gid = meta['mode'], meta['uid'], meta['gid']
            node.meta = meta
            continue
        parent = node
        parts = name.split('/')
        for part in parts[:-1]:
            if part not in parent.children or not stat.S_ISDIR(parent.children[part].mode):
                raise ValueError('image parent missing or not a directory: '+name)
            parent = parent.children[part]
        mode = meta['mode']
        if not (stat.S_ISDIR(mode) or stat.S_ISREG(mode) or stat.S_ISLNK(mode)):
            # Device nodes and sockets belong to devfs/runtime and remain in the source audit.
            continue
        source = str(Path(root)/name) if stat.S_ISREG(mode) else None
        target = os.fsencode(meta.get('link', '')) if stat.S_ISLNK(mode) else None
        child = mk.Node(parts[-1], mode, source, target)
        child.uid, child.gid, child.meta = meta['uid'], meta['gid'], meta
        parent.children[parts[-1]] = child
    return node


class Volume(mk.Volume):
    def __init__(self, *args, jobs=2, **kwargs):
        super().__init__(*args, **kwargs)
        self.jobs = jobs

    def is_plain(self, node):
        return (node.meta.get('plain', False) or node.size > (64 << 20) or
                any(node.path == p.rstrip('/') or node.path.startswith(p) for p in self.plain))

    def collect(self):
        self.items = []
        self.root.oid = mk.ROOT_DIR_INO

        def walk(node, path):
            for name in sorted(node.children):
                child = node.children[name]
                child.oid = self.new_oid()
                child.path = path+name
                self.items.append((child, node.oid))
                if stat.S_ISDIR(child.mode):
                    walk(child, child.path+'/')
        walk(self.root, '')
        self.data, self.decmpfs, self.inline = {}, {}, {}
        self.attribute_streams = []
        files = [n for n, _ in self.items if stat.S_ISREG(n.mode)]
        for n in files:
            n.size = os.path.getsize(n.source)
            if n.size != n.meta.get('size', n.size):
                raise ValueError('source size changed: '+n.source)
        candidates = [n.source for n in files if n.size and not self.is_plain(n)]
        # Linux fork also keeps the dynamically loaded, pinned formatter available to workers.
        # Python 3.14's forkserver would require an unrelated Unix socket and module import path.
        pool = ProcessPoolExecutor(max_workers=self.jobs, mp_context=multiprocessing.get_context('fork')) if self.compress else None
        forks = bounded_map(pool, mk.compressed_fork, candidates, 2*self.jobs) if pool else iter(())
        try:
            for index, n in enumerate(files):
                if not n.size:
                    continue
                if self.compress and not self.is_plain(n):
                    kind, content = next(forks)
                    if kind == 'inline':
                        self.inline[n.oid] = struct.pack('<IIQ', mk.DECMPFS_MAGIC,
                                                         mk.DECMPFS_ZLIB_ATTR, n.size)+content
                        continue
                    if kind == 'rsrc':
                        sid = self.new_oid()
                        self.spool.seek(0, 2)
                        self.data[sid] = ('spool', self.spool.tell(), len(content))
                        self.spool.write(content)
                        self.decmpfs[n.oid] = (struct.pack('<IIQ', mk.DECMPFS_MAGIC,
                                                         mk.DECMPFS_ZLIB_RSRC, n.size), sid)
                        continue
                self.data[n.oid] = ('file', n.source, n.size)
                if index and index % 25000 == 0:
                    print('APFS %s: collected %d files' % (self.name, index), flush=True)
        finally:
            if pool:
                pool.shutdown(cancel_futures=True)
        for n in [self.root]+[n for n, _ in self.items]:
            for a in n.meta.get('xattrs', []):
                if a['bytes'] > mk.XATTR_MAX_EMBEDDED:
                    sid = self.new_oid()
                    self.data[sid] = ('file', a['source'], a['bytes'])
                    self.attribute_streams.append((n.oid, a, sid))

    def fs_records(self):
        records = super().fs_records()
        nodes = {n.oid: n for n, _ in self.items}
        nodes[self.root.oid] = self.root
        for index, (key, value) in enumerate(records):
            packed = struct.unpack_from('<Q', key)[0]
            oid, kind = packed & ((1 << 60)-1), packed >> 60
            if kind == mk.J_INODE and oid in nodes:
                meta = nodes[oid].meta
                value = bytearray(value)
                # Compression records are regenerated from decoded content. Keep other source flags.
                source_flags = meta.get('bsd_flags', 0) & ~mk.UF_COMPRESSED
                generated_flags = struct.unpack_from('<I', value, 68)[0]
                struct.pack_into('<I', value, 68, source_flags | generated_flags)
                for offset, field in ((16, 'create_time_ns'), (24, 'mtime_ns'),
                                      (32, 'change_time_ns'), (40, 'access_time_ns')):
                    struct.pack_into('<Q', value, offset, meta.get(field, meta.get('mtime_ns', self.when)))
                records[index] = (key, bytes(value))
        streamed = {(oid, a['name']): sid for oid, a, sid in self.attribute_streams}
        for oid, n in nodes.items():
            for a in n.meta.get('xattrs', []):
                name = a['name'].encode()+b'\0'
                key = mk.jkey(oid, mk.J_XATTR)+struct.pack('<H', len(name))+name
                sid = streamed.get((oid, a['name']))
                if sid is None:
                    data = Path(a['source']).read_bytes()
                    if len(data) != a['bytes']:
                        raise ValueError('source xattr size changed')
                    flags = mk.XATTR_DATA_EMBEDDED
                else:
                    start, blocks = self.extents[sid]
                    data = struct.pack('<QQQQQQ', sid, a['bytes'], blocks*mk.BS, 0, 0, 0)
                    flags = mk.XATTR_DATA_STREAM
                    records.append((mk.jkey(sid, mk.J_FILE_EXTENT)+struct.pack('<Q', 0),
                                    struct.pack('<QQQ', blocks*mk.BS, start, 0)))
                records.append((key, struct.pack('<HH', flags, len(data))+data))
        records.sort(key=lambda r: (struct.unpack_from('<Q', r[0])[0] & ((1 << 60)-1),
                                   self.sort_key(r)))
        return records


class Container(mk.Container):
    def write(self, path):
        free = super().write(path)
        # The upstream size-based maximum can be 1 for a small image containing two volumes.
        # Both real NXSB copies must advertise all emitted fs_oid entries to native readers.
        with open(path, 'r+b') as f:
            for block in (0, self.desc_base+1):
                f.seek(block*mk.BS)
                nx = bytearray(f.read(mk.BS))
                if nx[32:36] != b'NXSB':
                    raise ValueError('missing formatter NX superblock')
                maximum = struct.unpack_from('<I', nx, 180)[0]
                if maximum < len(self.vols):
                    struct.pack_into('<I', nx, 180, len(self.vols))
                    struct.pack_into('<Q', nx, 0, mk.fletcher64(nx))
                    f.seek(block*mk.BS)
                    f.write(nx)
        return free


def create(output, volumes, *, jobs=2, timestamp=1777507200, slack_blocks=256, plain=()):
    output = Path(output)
    if output.exists() or output.with_name(output.name+'.spool').exists():
        raise ValueError('output or spool already exists: '+str(output))
    output.parent.mkdir(parents=True, exist_ok=True)
    spool_path = output.with_name(output.name+'.spool')
    result = []
    with spool_path.open('w+b') as spool:
        formatted = []
        for index, config in enumerate(volumes):
            root = input_tree(config['root'], config['manifest'])
            v = Volume(index, config['name'], root, config.get('compress', True),
                       timestamp*1000000000, spool, plain, jobs=jobs)
            formatted.append(v)
        seed = 'Pearl-20H392-APFS-v1:'+','.join(v.name for v in formatted)
        container = Container(formatted, slack_blocks, seed)
        container.layout()
        free = container.write(str(output))
        for v in formatted:
            result.append({'name': v.name, 'index': v.index, **v.counts,
                           'compressed_resource_files': len(v.decmpfs),
                           'compressed_inline_files': len(v.inline), 'data_blocks': v.data_blocks})
        print('APFS complete: %d bytes, %d free blocks' % (container.block_count*mk.BS, free), flush=True)
    spool_path.unlink()
    return {'block_size': mk.BS, 'block_count': container.block_count,
            'free_blocks': free, 'volumes': result}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('-o', '--output', type=Path, required=True)
    p.add_argument('--jobs', type=int, default=2)
    p.add_argument('--config', type=Path, required=True)
    a = p.parse_args()
    if not 1 <= a.jobs <= 16:
        p.error('--jobs must be between 1 and 16')
    config = json.loads(a.config.read_text())
    report = create(a.output, config['volumes'], jobs=a.jobs,
                    timestamp=config.get('timestamp', 1777507200), plain=config.get('plain', []))
    Path(str(a.output)+'.format.json').write_text(json.dumps(report, indent=2)+'\n')


if __name__ == '__main__':
    main()
