#!/usr/bin/env python3
"""Exercise the kernel's unchanged APFS decoder/store code on a disposable host fixture."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess

HERE = Path(__file__).resolve().parent


def load_reader():
    spec = importlib.util.spec_from_file_location('pearl_native_check_reader', HERE/'vendor/apfs.py')
    reader = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(reader)
    return reader


def run(tool, arguments, volume=0, *, success=True):
    env = {**os.environ, 'APFS_TOOL_VOLUME': str(volume)}
    result = subprocess.run([str(tool), *map(str, arguments)], capture_output=True, env=env)
    if success and result.returncode:
        raise ValueError(result.stderr.decode(errors='replace')[-2000:])
    if not success and result.returncode == 0:
        raise ValueError('APFS native operation was expected to fail')
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--tool', type=Path, required=True)
    p.add_argument('--fixture', type=Path, required=True)
    p.add_argument('--work', type=Path, required=True)
    a = p.parse_args()
    if a.fixture.stat().st_size > 16 << 20:
        raise ValueError('native checks only accept a bounded fixture, never the production root')
    if a.work.exists():
        raise ValueError('native-check output directory already exists')
    a.work.mkdir(parents=True)
    image = a.work/'store-test.apfs'
    shutil.copyfile(a.fixture, image)
    reader = load_reader()
    c = reader.Container(str(image))
    system, store = c.volumes()
    extents = []
    for index in range(2):
        oid = store.lookup('/slot'+str(index))[0]
        ino = store.inode(oid)
        extent = store.extents(ino.private_id)[0]
        extents.append((extent[2]*c.block_size, ino.size))
    paths = ('/compressed-inline', '/compressed-rsrc', '/plain/mmap-file')
    decoded = {}
    for path in paths:
        oid = system.lookup(path)[0]
        want = system.inode(oid).contents()
        actual = run(a.tool, ['cat', image, path]).stdout
        if actual != want:
            raise ValueError('kernel APFS decoder differs from independent parser: '+path)
        decoded[path] = {'bytes': len(actual), 'sha256': hashlib.sha256(actual).hexdigest()}
    c.close()
    initial = image.read_bytes()
    info = run(a.tool, ['store', 'info', image], volume=1)
    (a.work/'store-empty.txt').write_bytes(info.stdout+info.stderr)
    payload_a, payload_b = a.work/'first.tar', a.work/'second.tar'
    payload_a.write_bytes(b'bounded persistent payload generation one\n'*101)
    payload_b.write_bytes(b'bounded persistent payload generation two\n'*199)
    for index, payload in enumerate((payload_a, payload_b)):
        saved = run(a.tool, ['store', 'save', image, payload, str(index+1)], volume=1)
        (a.work/('save-'+str(index)+'.txt')).write_bytes(saved.stdout+saved.stderr)
        output = a.work/('load-'+str(index)+'.tar')
        run(a.tool, ['store', 'load', image, output], volume=1)
        if output.read_bytes() != payload.read_bytes():
            raise ValueError('APFS fixed slot archive did not read back')
    with image.open('rb') as f:
        headers = []
        for start, length in extents:
            f.seek(start)
            header = f.read(64)
            if header[:8] != b'RDWSTOR\0':
                raise ValueError('native store did not publish the expected RDWSTOR v1 header')
            headers.append((int.from_bytes(header[16:24], 'little'), start, length))
    newest = max(headers)
    with image.open('r+b') as f:
        f.seek(newest[1]+4096+13)
        byte = f.read(1)
        f.seek(-1, 1)
        f.write(bytes([byte[0] ^ 0x80]))
    output = a.work/'fallback.tar'
    run(a.tool, ['store', 'load', image, output], volume=1)
    if output.read_bytes() != payload_a.read_bytes():
        raise ValueError('a torn/corrupt newest APFS slot did not fall back to the earlier good archive')
    overflow = a.work/'overflow.bin'
    with overflow.open('wb') as f:
        f.truncate(extents[0][1]+4096)
    run(a.tool, ['store', 'save', image, overflow], volume=1, success=False)
    output = a.work/'after-overflow.tar'
    run(a.tool, ['store', 'load', image, output], volume=1)
    if output.read_bytes() != payload_a.read_bytes():
        raise ValueError('oversized archive changed the earlier good slot')
    changed = image.read_bytes()
    cursor = 0
    for start, length in sorted(extents):
        if initial[cursor:start] != changed[cursor:start]:
            raise ValueError('store save changed APFS metadata or system file bytes')
        cursor = start+length
    if initial[cursor:] != changed[cursor:]:
        raise ValueError('store save changed bytes outside its fixed extents')
    report = {'verified': True, 'native_kernel_apfs_decoder': True,
              'native_kernel_fixed_slot_store': True, 'decoded_files': decoded,
              'slot_extents': extents, 'rdwstor_version': 1,
              'payload_checksum': 'FNV-1a-64', 'both_generations_read_back': True,
              'corrupt_newest_falls_back': True, 'oversized_archive_rejected': True,
              'earlier_good_archive_survives_overflow': True,
              'no_apfs_metadata_changed_by_save': True,
              'fixture_only': True, 'hardware_reboot_persistence_verified': False}
    (a.work/'verification.json').write_text(json.dumps(report, indent=2, sort_keys=True)+'\n')
    print('Native kernel APFS fixture passed: zlib/plain bytes, real two-slot saves, torn-save fallback, bounded writes')


if __name__ == '__main__':
    main()
