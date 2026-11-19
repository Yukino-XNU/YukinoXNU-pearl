#!/usr/bin/env python3
"""Check real APFS objects, every userland file hash, and fixed store extents."""
import argparse
import hashlib
import importlib.util
import json
import mmap
from pathlib import Path
import stat
import struct

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('pearl_apfs_reader', HERE/'vendor/apfs.py')
apfs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(apfs)


def file_hash(inode):
    h = hashlib.sha256()
    if inode.decmpfs is not None:
        h.update(inode.contents())
        return h.hexdigest()
    left = inode.size
    logical = 0
    for offset, length, physical in inode.vol.extents(inode.private_id):
        if offset >= inode.size:
            break
        if offset > logical:
            gap = offset-logical
            while gap:
                n = min(gap, 4 << 20)
                h.update(bytes(n))
                gap -= n
                left -= n
        n = min(length, inode.size-offset)
        at = 0
        while at < n:
            take = min(n-at, 4 << 20)
            data = (inode.vol.c.image.read(physical*inode.vol.c.block_size+at, take)
                    if physical else bytes(take))
            if len(data) != take:
                raise ValueError('short plain file extent')
            h.update(data)
            at += take
        logical = offset+n
        left -= n
    while left:
        n = min(left, 4 << 20)
        h.update(bytes(n))
        left -= n
    return h.hexdigest()


def slot_check(container, volume, slot_bytes):
    result = []
    for index in range(2):
        hit = volume.lookup('/slot'+str(index))
        if hit is None:
            raise ValueError('missing fixed APFS store slot')
        inode = volume.inode(hit[0])
        extents = volume.extents(inode.private_id)
        if not inode.is_reg or inode.size != slot_bytes or inode.decmpfs is not None:
            raise ValueError('store slot must be an uncompressed, exact-length regular file')
        if inode.owner != 0 or inode.group != 0 or stat.S_IMODE(inode.mode) != 0o600:
            raise ValueError('store slot permissions differ')
        if len(extents) != 1 or extents[0][0] != 0 or extents[0][1] < slot_bytes or extents[0][2] == 0:
            raise ValueError('store slot must have one complete physical extent')
        offset, length, physical = extents[0]
        start = physical*container.block_size
        if start+length > container.nx['block_count']*container.block_size:
            raise ValueError('store extent lies outside the APFS container')
        if container.image.read(start, 4096) != bytes(4096):
            raise ValueError('fresh store slot has a nonempty header')
        if container.image.read(start+slot_bytes-4096, 4096) != bytes(4096):
            raise ValueError('fresh store slot has a nonempty tail')
        result.append({'name': 'slot'+str(index), 'inode': hit[0], 'bytes': inode.size,
                       'physical_byte_offset': start, 'physical_extent_bytes': length,
                       'compression': None, 'initial_header_zero': True, 'initial_tail_zero': True})
    if not (result[0]['physical_byte_offset']+result[0]['physical_extent_bytes'] <= result[1]['physical_byte_offset'] or
            result[1]['physical_byte_offset']+result[1]['physical_extent_bytes'] <= result[0]['physical_byte_offset']):
        raise ValueError('store slots overlap')
    return result


def check(image, manifest, *, slot_bytes=256 << 20):
    expected = {}
    with Path(manifest).open() as f:
        for raw in f:
            row = json.loads(raw)
            if stat.S_ISDIR(row['mode']) or stat.S_ISREG(row['mode']) or stat.S_ISLNK(row['mode']):
                expected[row['path'].strip('/')] = row
    c = apfs.Container(str(image))
    try:
        if c.block_size != 4096 or c.nx['block_count']*c.block_size != Path(image).stat().st_size:
            raise ValueError('APFS block size/count does not describe the entire image')
        volumes = c.volumes()
        if c.nx['max_file_systems'] < len(volumes):
            raise ValueError('APFS NX maximum filesystem count omits an emitted volume')
        if [v.volname for v in volumes] != ['PearlSystem', 'HakiosStore']:
            raise ValueError('root/store APFS volume order differs from kernel boot arguments')
        if any(v.fs_flags & 1 == 0 for v in volumes):
            raise ValueError('APFS volumes are not explicitly unencrypted')
        system, store = volumes
        seen = {''}
        files, dirs, links, file_bytes, compressed = 0, 1, 0, 0, 0
        mmap_checks = []
        root = system.inode(apfs.ROOT_DIR_INO_NUM)
        if root is None or not root.is_dir:
            raise ValueError('APFS root inode is missing')
        with Path(image).open('rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as mapped:
            for path, _name, oid, _dtype in apfs.walk(system, apfs.ROOT_DIR_INO_NUM):
                name = path.strip('/')
                if name not in expected:
                    raise ValueError('unexpected APFS path: '+path)
                if name in seen:
                    raise ValueError('duplicate APFS directory record: '+path)
                seen.add(name)
                want = expected[name]
                inode = system.inode(oid)
                if inode is None:
                    raise ValueError('directory record has no inode: '+path)
                if (inode.mode, inode.owner, inode.group) != (want['mode'], want['uid'], want['gid']):
                    raise ValueError('APFS Darwin metadata differs: '+path)
                if inode.bsd_flags & ~0x20 != want.get('bsd_flags', 0) & ~0x20:
                    raise ValueError('APFS file flags differ: '+path)
                if inode.is_dir:
                    dirs += 1
                elif inode.is_link:
                    links += 1
                    if inode.symlink_target_bytes() != want['link'].encode('utf-8', 'surrogateescape'):
                        raise ValueError('APFS symlink target differs: '+path)
                elif inode.is_reg:
                    files += 1
                    if inode.size != want['size']:
                        raise ValueError('APFS logical file length differs: '+path)
                    if want.get('sha256') and file_hash(inode) != want['sha256']:
                        raise ValueError('APFS original file SHA256 differs: '+path)
                    file_bytes += inode.size
                    compressed += inode.decmpfs is not None
                    if want.get('plain') and inode.decmpfs is not None:
                        raise ValueError('file required for plain mmap was compressed: '+path)
                    if want.get('plain') and len(mmap_checks) < 16 and inode.size:
                        extents = system.extents(inode.private_id)
                        if len(extents) != 1 or extents[0][0] != 0 or extents[0][2] == 0:
                            raise ValueError('plain mmap file extent is fragmented/absent: '+path)
                        start = extents[0][2]*c.block_size
                        head = mapped[start:start+min(4096, inode.size)]
                        if head != c.image.read(start, len(head)):
                            raise ValueError('host raw extent mmap page differs')
                        mmap_checks.append({'path': path, 'plain_extent': True,
                                            'host_raw_extent_mmap_equal': True})
                    if files % 25000 == 0:
                        print('APFS checked %d complete file hashes' % files, flush=True)
                for attr in want.get('xattrs', []):
                    data = system.xattr_bytes(oid, attr['name'])
                    if data is None or len(data) != attr['bytes'] or hashlib.sha256(data).hexdigest() != attr['sha256']:
                        raise ValueError('APFS source xattr differs: '+path)
        missing = set(expected)-seen
        if missing:
            raise ValueError('original APFS paths missing: '+repr(sorted(missing)[:4]))
        slots = slot_check(c, store, slot_bytes)
        marker_hit = system.lookup('/usr/share/pearl/apfs-rebuild.json')
        marker = json.loads(system.inode(marker_hit[0]).contents()) if marker_hit else None
        if marker and (marker['filesystem'] != 'APFS' or marker['source_hfs_root_used'] or
                       marker['general_apfs_metadata_transactions']):
            raise ValueError('APFS capability marker is inaccurate')
        report = {'verified': True, 'filesystem': 'APFS', 'image_bytes': Path(image).stat().st_size,
                  'nxsb_magic': 'NXSB', 'checkpoint_xid': c.xid, 'block_size': c.block_size,
                  'volume_order': [v.volname for v in volumes], 'entries': len(seen),
                  'regular_files_sha256_checked': files, 'directories': dirs, 'symlinks': links,
                  'file_bytes_checked': file_bytes, 'compressed_files_decoded_checked': compressed,
                  'metadata_blocks_checksum_checked': c.blocks.cksum_checked,
                  'metadata_blocks_checksum_bad': c.blocks.cksum_bad, 'store_slots': slots,
                  'mmap_checks': mmap_checks, 'host_apfs_parser_verified': True,
                  'darwin_vfs_mmap_on_hardware_verified': False,
                  'general_apfs_metadata_transactions': False,
                  'fresh_slot_archive_not_yet_written': True,
                  'manifest_file_hashes_all_checked': True,
                  'full_original_app_bundle_hashes_checked': bool(marker)}
        if marker:
            report['staged_apps_deployed'] = len(marker['staged_apps_deployed_complete'])
            report['original_launchd_jobs'] = marker['original_launchd_jobs']
        return report
    finally:
        c.close()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('image', type=Path)
    p.add_argument('--manifest', type=Path, required=True)
    p.add_argument('--report', type=Path, required=True)
    p.add_argument('--slot-bytes', type=int, default=256 << 20)
    a = p.parse_args()
    report = check(a.image, a.manifest, slot_bytes=a.slot_bytes)
    a.report.write_text(json.dumps(report, indent=2, sort_keys=True)+'\n')
    print('APFS preflight passed: %d files, %d store slots' % (
        report['regular_files_sha256_checked'], len(report['store_slots'])), flush=True)


if __name__ == '__main__':
    main()
