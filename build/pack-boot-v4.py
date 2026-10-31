#!/usr/bin/env python3
"""Build a boot v4 image from pearl's captured stock header and vendor_boot.

The stock v4 header page is preserved (os_version, cmdline, reserved fields);
only kernel_size, ramdisk_size, header_version/header_size and signature_size
are rewritten. No AVB signature is copied or forged. The vendor_boot DT table
is kept unchanged and a live FDT, when supplied, is used for compatibility
checks only.
"""
import argparse
import hashlib
import json
from pathlib import Path
from boot_image import pack_v4


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--header", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--vendor-boot", type=Path, required=True)
    parser.add_argument("--live-fdt", type=Path)
    parser.add_argument("--ramdisk", type=Path, help="optional lk payload; defaults to an empty gzip cpio")
    parser.add_argument("--partition-size", type=int, help="captured device boot partition size in bytes")
    parser.add_argument("--compression", choices=("gzip", "none"), default="gzip")
    parser.add_argument("--pad", action="store_true",
                        help="zero-pad the image to the captured partition size")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    try:
        inputs = (args.header, args.kernel, args.vendor_boot, args.live_fdt, args.ramdisk)
        outputs = (args.output, args.report)
        if any(out.resolve() == source.resolve() for out in outputs if out for source in inputs if source):
            raise ValueError("output must not overwrite an input")
        if args.report and args.report.resolve() == args.output.resolve():
            raise ValueError("image and report need different paths")
        data = {"header": args.header.read_bytes(), "kernel": args.kernel.read_bytes(),
                "vendor": args.vendor_boot.read_bytes()}
        live = args.live_fdt.read_bytes() if args.live_fdt else None
        image, source = pack_v4(**data, live_fdt=live,
                                ramdisk=args.ramdisk.read_bytes() if args.ramdisk else None,
                                compression=args.compression,
                                partition_size=args.partition_size,
                                pad_to_partition=args.pad)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(image)
        report = {
            "header_version": 4,
            "size": len(image),
            "sha256": hashlib.sha256(image).hexdigest(),
            "inputs": {key: hashlib.sha256(value).hexdigest() for key, value in data.items()},
            "vendor_layout": source,
            "kernel_compression": args.compression,
            "kernel_text_offset": 0,
            "live_fdt_sha256": hashlib.sha256(live).hexdigest() if live else None,
            "ramdisk": "provided" if args.ramdisk else "empty-gzip-cpio",
            "partition_size": args.partition_size,
            "avb_signature": False,
            "device_acceptance": "not tested",
        }
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(report, indent=2) + "\n")
        print(f"Boot v4 image: {args.output} ({len(image)} bytes)")
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
