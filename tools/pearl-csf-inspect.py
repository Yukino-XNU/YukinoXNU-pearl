#!/usr/bin/env python3
"""Validate a Mali CSF image and produce a bounded, allocation-free load plan.

Format reference: mt6895-mainline 904c3ce, panthor_fw.c. This does not load
firmware, select physical addresses or grant GPU access to host memory.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct

MAGIC = 0xC3F13A6E
PAGE = 4096
SHARED = 0x04000000
SUPPORTED_FLAGS = 0xC000003F
MAX_MEMORY = 16 << 20


def inspect(data):
    def fail(reason):
        raise ValueError(reason)

    def word(offset):
        if offset < 0 or offset + 4 > len(data):
            fail("truncated word")
        return struct.unpack_from("<I", data, offset)[0]

    if len(data) < 20 or word(0) != MAGIC:
        fail("invalid CSF header")
    if data[5] != 0 or data[6:8] != b"\0\0" or word(12):
        fail("unsupported CSF version/padding")
    end = word(16)
    if end < 20 or end > len(data) or end % 4:
        fail("invalid entry table bounds")
    sections, entries = [], []
    offset, memory = 20, 0
    while offset < end:
        header = word(offset)
        kind, size = header & 255, (header >> 8) & 255
        if size < 4 or size % 4 or size > end - offset:
            fail(f"invalid entry size at {offset:#x}")
        entries.append({"offset": offset, "type": kind, "bytes": size,
                        "optional": bool(header & (1 << 31))})
        if kind == 0:
            if size < 24:
                fail("short interface entry")
            flags, start, stop, first, last = struct.unpack_from("<5I", data, offset + 4)
            if flags & ~SUPPORTED_FLAGS:
                fail("unsupported section flags")
            if start >= stop or (start | stop) % PAGE or last < first or last > len(data):
                fail("invalid section bounds/alignment")
            if last - first > stop - start or (last > first and first < end):
                fail("section data exceeds section or overlaps metadata")
            protected = bool(flags & 32)
            if start == SHARED and (protected or not flags & (1 << 30)):
                fail("invalid shared interface")
            name = data[offset + 24:offset + size].split(b"\0", 1)[0].decode("ascii", "replace")
            section = {"flags": flags, "va_start": start, "va_end": stop,
                       "data_start": first, "data_end": last, "name": name,
                       "protected_skipped": protected, "pages_4k": (stop - start) // PAGE,
                       "permissions": "".join(c for bit, c in [(1, "r"), (2, "w"), (4, "x")] if flags & bit),
                       "cache_mode": (flags >> 3) & 3}
            if not protected:
                if any(not s["protected_skipped"] and start < s["va_end"] and s["va_start"] < stop for s in sections):
                    fail("overlapping MCU virtual sections")
                memory += stop - start
                if memory > MAX_MEMORY or len(sections) >= 32:
                    fail("firmware allocation budget exceeded")
            sections.append(section)
        elif not header & (1 << 31):
            fail(f"unsupported required entry type {kind}")
        offset += size
    shared = [s for s in sections if not s["protected_skipped"] and s["va_start"] == SHARED]
    if len(shared) != 1 or shared[0]["data_end"] - shared[0]["data_start"] < 32:
        fail("missing/truncated global interface")
    if not any(not s["protected_skipped"] and s["flags"] & 4 for s in sections):
        fail("no executable firmware section")
    return {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest(),
            "header_version": [data[5], data[4]], "version_hash": word(8),
            "entries_end": end, "entries": entries, "sections": sections,
            "nonprotected_bytes": memory, "gpu_page_size": PAGE,
            "global_interface_va": SHARED, "device_loaded": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    try:
        result = inspect(args.firmware.read_bytes())
    except (OSError, ValueError) as error:
        parser.exit(1, f"CSF validation failed: {error}\n")
    report = json.dumps(result, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(report)
    print(f"CSF {result['header_version']}: {result['bytes']} bytes, "
          f"{len(result['sections'])} sections, {result['nonprotected_bytes']} bytes of MCU memory")
    print(f"sha256={result['sha256']}; validated offline; device_loaded=false")


if __name__ == "__main__":
    main()
