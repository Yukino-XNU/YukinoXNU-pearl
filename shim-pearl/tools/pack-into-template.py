#!/usr/bin/env python3
"""把 pearl-shim 的裸二进制和 XNU payload 合成一个 Android boot image。

pearl 的 LK 只接受现成的 v4 模板（`PEARL-shim-v6.img`）：kernel 区放
`gzip(shim + payload)`，ramdisk 与签名沿用模板，不动 cmdline/header。
本脚本只替换 kernel 区并更新两个长度字段。

    pack-into-template.py --template PEARL-shim-v6.img \
        --shim pearl-shim/out/Image --payload payload.bin -o PEARL-shim-new.img

payload 由 tools/mkpayload.py 生成（内核 + ADT + boot_args + cmdline）。
"""
import argparse
import gzip
import hashlib
import struct
import sys

PAGE = 4096


def align(x: int) -> int:
    return (x + PAGE - 1) & ~(PAGE - 1)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--template", required=True, help="现有的 v4 boot image（原样保留 ramdisk/签名）")
    ap.add_argument("--shim", required=True, help="shim 裸二进制（shim/out/Image）")
    ap.add_argument("--payload", required=True, help="mkpayload.py 生成的 payload.bin")
    ap.add_argument("-o", "--out", required=True, help="输出 boot image")
    ap.add_argument("--level", type=int, default=9, help="gzip 压缩级别（默认 9）")
    args = ap.parse_args()

    tpl = open(args.template, "rb").read()
    if len(tpl) < PAGE or tpl[:8] != b"ANDROID!":
        print(f"{args.template}: 不是 Android boot image", file=sys.stderr)
        return 1

    kernel_size, ramdisk_size = struct.unpack_from("<II", tpl, 8)
    header_size = struct.unpack_from("<I", tpl, 20)[0]
    header_version = struct.unpack_from("<I", tpl, 40)[0]
    sig_size = struct.unpack_from("<I", tpl, 1580)[0] if header_version >= 3 else 0

    rd_off = align(PAGE + kernel_size)
    sig_off = align(rd_off + ramdisk_size)
    if sig_off + sig_size > len(tpl):
        print(f"{args.template}: 头部声明超出文件大小（template 被截断？）", file=sys.stderr)
        return 1
    ramdisk = tpl[rd_off:rd_off + ramdisk_size]
    signature = tpl[sig_off:sig_off + sig_size]

    shim = open(args.shim, "rb").read()
    payload = open(args.payload, "rb").read()
    kernel = gzip.compress(shim + payload, compresslevel=args.level, mtime=0)

    hdr = bytearray(tpl[:header_size])
    struct.pack_into("<I", hdr, 8, len(kernel))
    struct.pack_into("<I", hdr, 12, len(ramdisk))

    img = bytes(hdr).ljust(PAGE, b"\0") + kernel
    img += bytes(align(len(img)) - len(img)) + ramdisk
    img += bytes(align(len(img)) - len(img)) + signature

    with open(args.out, "wb") as fp:
        fp.write(img)

    print(f"template      : {args.template} (header v{header_version})")
    print(f"shim          : {len(shim):>10} bytes")
    print(f"payload       : {len(payload):>10} bytes")
    print(f"kernel (gzip) : {len(kernel):>10} bytes")
    print(f"ramdisk       : {len(ramdisk):>10} bytes (沿用模板)")
    print(f"signature     : {len(signature):>10} bytes (沿用模板)")
    print(f"output        : {args.out}  {len(img)} bytes")
    print(f"sha256        : {hashlib.sha256(img).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
