#!/usr/bin/env python3
"""Convert a raw disk image into an Android sparse image.

This is a deliberately small, dependency-free writer.  It emits RAW chunks
for non-zero 4 KiB blocks and DONT_CARE chunks for zero blocks.  The output is
accepted by fastboot and by `simg2img`; no Android SDK tools are required.
"""
import argparse
import struct
from pathlib import Path

BLOCK = 4096
MAX_RAW = 16 * 1024 * 1024          # 16 MiB per RAW chunk
MAGIC = 0xED26FF3A
RAW = 0xCAC1
DONT_CARE = 0xCAC3
HEADER_SIZE = 28
CHUNK_HEADER_SIZE = 12


def _chunk_header(kind, blocks):
    total = CHUNK_HEADER_SIZE + (blocks * BLOCK if kind == RAW else 0)
    return struct.pack('<HHII', kind, 0, blocks, total)


def convert(source, output, block=BLOCK):
    if block != BLOCK:
        raise ValueError('Android sparse writer uses 4 KiB blocks')
    source = Path(source)
    output = Path(output)
    size = source.stat().st_size
    if size <= 0:
        raise ValueError('empty source image')
    blocks = (size + block - 1) // block
    if blocks <= 0:
        raise ValueError('invalid image size')

    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists() or output.is_symlink():
        raise ValueError('refusing to overwrite output')
    part = output.with_name(output.name + '.part')
    if part.exists() or part.is_symlink():
        raise ValueError('refusing to reuse partial output')

    chunks = 0
    raw = bytearray()
    zero_blocks = 0

    with source.open('rb') as src, part.open('xb') as dst:
        dst.write(struct.pack('<IHHHHIIII', MAGIC, 1, 0, HEADER_SIZE,
                              CHUNK_HEADER_SIZE, block, blocks, 0, 0))

        def flush_raw():
            nonlocal raw, chunks
            if not raw:
                return
            count = len(raw) // block
            dst.write(_chunk_header(RAW, count))
            dst.write(raw)
            chunks += 1
            raw = bytearray()

        def flush_zero():
            nonlocal zero_blocks, chunks
            if not zero_blocks:
                return
            dst.write(_chunk_header(DONT_CARE, zero_blocks))
            chunks += 1
            zero_blocks = 0

        while True:
            data = src.read(8 * 1024 * 1024)
            if not data:
                break
            if len(data) % block:
                data += b'\0' * (block - len(data) % block)
            for at in range(0, len(data), block):
                block_data = data[at:at + block]
                if block_data.count(0) == block:
                    flush_raw()
                    zero_blocks += 1
                else:
                    flush_zero()
                    raw += block_data
                    if len(raw) >= MAX_RAW:
                        flush_raw()
        flush_raw()
        flush_zero()

        dst.seek(20)
        dst.write(struct.pack('<I', chunks))
        dst.flush()
        os_fsync = getattr(__import__('os'), 'fsync')
        os_fsync(dst.fileno())

    part.replace(output)
    return {'input_bytes': size, 'blocks': blocks, 'image_bytes': output.stat().st_size,
            'chunks': chunks, 'block_size': block}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    report = convert(args.source, args.output)
    print(f"Android sparse image: {args.output} "
          f"({report['blocks']} blocks, {report['chunks']} chunks, "
          f"{report['image_bytes']} bytes)")


if __name__ == '__main__':
    main()
