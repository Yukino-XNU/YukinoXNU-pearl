#!/usr/bin/env python3
"""Encode Android sparse RAW/FILL0 chunks and verify the complete expanded SHA256."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import time
import zlib

MAGIC = 0xED26FF3A
BLOCK = 4096
RAW, FILL = 0xCAC1, 0xCAC2
ZERO = bytes(BLOCK)
ZERO_BIG = bytes(4 << 20)
MAX_RAW = 32 << 20


def expanded_hash(path):
    digest = hashlib.sha256()
    crc = 0
    with path.open('rb') as source:
        header = source.read(28)
        magic, major, minor, hsize, csize, block, total, chunks, checksum = struct.unpack('<I4H4I', header)
        if (magic, major, minor, hsize, csize, block) != (MAGIC, 1, 0, 28, 12, BLOCK):
            raise ValueError('unsupported sparse header')
        expanded = 0
        for _ in range(chunks):
            data = source.read(12)
            if len(data) != 12:
                raise ValueError('short chunk header')
            kind, reserved, count, length = struct.unpack('<2H2I', data)
            size = count * BLOCK
            if reserved or not count:
                raise ValueError('invalid chunk')
            if kind == RAW:
                if length != 12 + size:
                    raise ValueError('raw chunk length differs')
                remaining = size
                while remaining:
                    data = source.read(min(remaining, 4 << 20))
                    if not data:
                        raise ValueError('short raw chunk')
                    digest.update(data)
                    crc = zlib.crc32(data, crc)
                    remaining -= len(data)
            elif kind == FILL:
                if length != 16 or source.read(4) != bytes(4):
                    raise ValueError('only explicit zero fill is allowed')
                remaining = size
                while remaining:
                    data = ZERO_BIG[:min(remaining, len(ZERO_BIG))]
                    digest.update(data)
                    crc = zlib.crc32(data, crc)
                    remaining -= len(data)
            else:
                raise ValueError('DONT_CARE/unknown chunks are forbidden')
            expanded += size
        if source.read(1) or expanded != total * BLOCK or crc != checksum:
            raise ValueError('sparse expanded count/checksum differs')
    return digest.hexdigest(), expanded, chunks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--sha256', required=True)
    args = parser.parse_args()
    before = args.source.stat()
    if not before.st_size or before.st_size % BLOCK:
        raise SystemExit('input must have complete 4KiB blocks')
    if args.output.exists():
        raise SystemExit('output exists; inspect its receipt before replacing it')
    output = Path(str(args.output) + '.new')
    chunks = raw_chunks = fill_chunks = fill_bytes = 0
    raw = bytearray()
    zeros = 0
    digest = hashlib.sha256()
    crc = done = 0
    last = 0.0
    with output.open('xb') as destination:
        destination.write(bytes(28))

        def flush_raw():
            nonlocal chunks, raw_chunks
            if raw:
                destination.write(struct.pack('<2H2I', RAW, 0, len(raw) // BLOCK, 12 + len(raw)))
                destination.write(raw)
                chunks += 1
                raw_chunks += 1
                raw.clear()

        def flush_fill():
            nonlocal zeros, chunks, fill_chunks, fill_bytes
            if zeros:
                destination.write(struct.pack('<2H2I', FILL, 0, zeros, 16))
                destination.write(bytes(4))
                chunks += 1
                fill_chunks += 1
                fill_bytes += zeros * BLOCK
                zeros = 0

        with args.source.open('rb') as source:
            for data in iter(lambda: source.read(4 << 20), b''):
                if len(data) % BLOCK:
                    raise ValueError('input changed to a partial block')
                digest.update(data)
                crc = zlib.crc32(data, crc)
                if data == ZERO_BIG:
                    flush_raw()
                    zeros += len(data) // BLOCK
                else:
                    for at in range(0, len(data), BLOCK):
                        block = data[at:at + BLOCK]
                        if block == ZERO:
                            flush_raw()
                            zeros += 1
                        else:
                            flush_fill()
                            raw.extend(block)
                            if len(raw) >= MAX_RAW:
                                flush_raw()
                done += len(data)
                now = time.monotonic()
                if now - last >= 8:
                    print(f'sparse encode {done}/{before.st_size} bytes ({done * 100 / before.st_size:.1f}%)', flush=True)
                    last = now
        flush_raw()
        flush_fill()
        if digest.hexdigest() != args.sha256 or done != before.st_size:
            raise ValueError('source differs from verified disk image')
        after = args.source.stat()
        if (before.st_dev, before.st_ino, before.st_size, before.st_mtime_ns) != \
           (after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns):
            raise ValueError('source changed during sparse encoding')
        destination.seek(0)
        destination.write(struct.pack('<I4H4I', MAGIC, 1, 0, 28, 12, BLOCK,
                                      done // BLOCK, chunks, crc))
        destination.flush()
        os.fsync(destination.fileno())
    actual, size, checked_chunks = expanded_hash(output)
    if actual != args.sha256 or size != before.st_size or checked_chunks != chunks:
        raise ValueError('sparse reconstruction does not match verified disk image bytes')
    output.rename(args.output)
    record = {'source': str(args.source.resolve()), 'sparse_image': str(args.output.resolve()),
              'expanded_bytes': size, 'expanded_sha256': actual, 'expanded_crc32': crc,
              'sparse_bytes': args.output.stat().st_size, 'chunks': chunks,
              'raw_chunks': raw_chunks, 'explicit_zero_fill_chunks': fill_chunks,
              'explicit_zero_fill_bytes': fill_bytes, 'dont_care_chunks': 0,
              'reconstructed_complete_image_verified': True}
    Path(str(args.output) + '.json').write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record, indent=2), flush=True)


if __name__ == '__main__':
    main()
