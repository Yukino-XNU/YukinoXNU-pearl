#!/usr/bin/env python3
"""Pack raw ARM64 Mach-O, optional RAM disk and arguments for lk, without addresses."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

HEADER = struct.Struct("<8sII10Q")


def pack(kernel, ramdisk=b"", command_line="-v keepsyms=1"):
    if not 32 <= len(kernel) <= 512 * 1024 * 1024:
        raise ValueError("bounded raw Mach-O required")
    magic, cpu, subtype, kind = struct.unpack_from("<4I", kernel)
    if (magic, cpu, subtype) != (0xfeedfacf, 0x0100000c, 0) or kind not in (2, 5):
        raise ValueError("plain ARM64 Mach-O required; compressed/arm64e/fileset inputs unsupported")
    if len(ramdisk) > 128 * 1024 * 1024:
        raise ValueError("RAM disk exceeds 128 MiB")
    command = command_line.encode("ascii")
    if len(command) >= 2048 or any(ch < 32 or ch > 126 for ch in command):
        raise ValueError("command line must be printable ASCII and at most 1023 bytes")
    command += b"\0"
    data = bytearray(HEADER.size)

    def append(blob):
        if not blob:
            return 0
        data.extend(bytes((-len(data)) % 16))
        offset = len(data)
        data.extend(blob)
        return offset

    ko = append(kernel); ro = append(ramdisk); co = append(command)
    HEADER.pack_into(data, 0, b"YUKXNU01", 1, HEADER.size, len(data), ko, len(kernel),
                     ro, len(ramdisk), co, len(command), 0, 0, 0)
    return bytes(data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--ramdisk", type=Path)
    parser.add_argument("--command-line", default="-v keepsyms=1")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    try:
        inputs = [args.kernel] + ([args.ramdisk] if args.ramdisk else [])
        outputs = [args.output] + ([args.report] if args.report else [])
        if len({p.resolve() for p in outputs}) != len(outputs) or any(
                p.resolve() == q.resolve() for p in inputs for q in outputs):
            raise ValueError("outputs must be distinct from each other and inputs")
        kernel = args.kernel.read_bytes()
        ramdisk = args.ramdisk.read_bytes() if args.ramdisk else b""
        payload = pack(kernel, ramdisk, args.command_line)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(payload)
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps({"format": "YUKXNU01", "version": 1,
                "size": len(payload), "sha256": hashlib.sha256(payload).hexdigest(),
                "kernel_sha256": hashlib.sha256(kernel).hexdigest(),
                "ramdisk_sha256": hashlib.sha256(ramdisk).hexdigest(),
                "command_line": args.command_line, "runtime_macho_validation_required": True,
                "device_tested": False}, indent=2) + "\n")
        print(f"XNU payload: {args.output} ({len(payload)} bytes)")
    except (OSError, ValueError, UnicodeError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
