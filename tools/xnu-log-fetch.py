#!/usr/bin/env python3
"""Fetch the latest XNU boot log from Pearl's raw console ring.

The XNU USB console keeps a 200 MiB circular text area at the end of the
selected root partition (iosroot after the Android/iOS partition swap):

  base = partition_size - 200 MiB
  header: magic "YUKILOG1", version, text_size, committed, write_pos
  text:   base + 0x1000, length text_size, circular modulo text_size

Only the bytes belonging to the current boot (`committed`, ending at
`write_pos`) are copied.  Works from Android with adb root or from TWRP.
"""
import argparse
import struct
import subprocess
from pathlib import Path

AREA = 200 << 20
HEADER = 0x1000
MAGIC = b"YUKILOG1"


def adb(serial, *args, binary=False):
    command = ["adb"]
    if serial:
        command += ["-s", serial]
    command += list(args)
    return subprocess.check_output(command)


def shell(serial, command):
    return adb(serial, "shell", command).decode("utf-8", "replace").strip()


def read_bytes(serial, path, offset, length):
    # Align down and trim, so dd never uses a non-block offset.
    start = offset & ~4095
    trim = offset - start
    blocks = (trim + length + 4095) // 4096
    out = adb(serial, "exec-out",
              f"dd if={path} bs=4096 skip={start // 4096} count={blocks} 2>/dev/null")
    return out[trim:trim + length]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", default="")
    parser.add_argument("--partition", default="/dev/block/by-name/iosroot")
    parser.add_argument("--output", type=Path,
                        default=Path("/tmp/opencode/xnu-last-boot.log"))
    args = parser.parse_args()
    serial = args.serial or None

    size = int(shell(serial, f"blockdev --getsize64 {args.partition}"))
    if size < AREA + HEADER:
        raise SystemExit("partition is smaller than the console ring")
    base = size - AREA
    header = read_bytes(serial, args.partition, base, HEADER)
    magic, version, text_size, committed, write_pos = struct.unpack_from(
        "<8sIIQQ", header, 0)
    if magic != MAGIC or version != 1 or text_size != AREA - HEADER:
        raise SystemExit(f"no valid XNU ring header: {magic!r} v{version} "
                         f"size={text_size} expected={AREA - HEADER}")
    if committed > text_size:
        raise SystemExit("committed larger than ring")
    text_base = base + HEADER
    start = (write_pos - committed) % text_size
    first = min(committed, text_size - start)
    chunks = [read_bytes(serial, args.partition, text_base + start, first)]
    if first < committed:
        chunks.append(read_bytes(serial, args.partition, text_base,
                                 committed - first))
    data = b"".join(chunks)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(data)
    print(f"ring=0x{base:x} committed={committed} write_pos={write_pos} "
          f"latest={len(data)} -> {args.output}")


if __name__ == "__main__":
    main()
