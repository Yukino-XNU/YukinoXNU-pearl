#!/usr/bin/env python3
"""Run actual Pearl kernel APFS code against a disposable two-volume image.

The image is copied to out/pearl/apfs-work/kernel-smoke. This never opens a
physical device. Generate the fixture with build/pearl-apfs/demo.py first, or
provide --image with any compatible PearlSystem + YukinoStore regular file.
"""
from pathlib import Path
import argparse
import hashlib
import json
import os
import shutil
import stat
import subprocess

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "devices/mediatek/xiaomi-pearl/xnu/source/bsd/miscfs/apfs"
SHIM = ROOT / "build/tests/pearl_apfs_host_shim"


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def run(command, log):
    compiler_tmp = log.parent / "compiler-tmp"
    compiler_tmp.mkdir(parents=True, exist_ok=True)
    environment = os.environ.copy()
    environment["TMPDIR"] = str(compiler_tmp)
    with log.open("w") as output:
        result = subprocess.run(command, cwd=ROOT, stdout=output,
                                stderr=subprocess.STDOUT, env=environment)
    if result.returncode:
        tail = "\n".join(log.read_text(errors="replace").splitlines()[-5:])
        raise SystemExit(f"APFS smoke failed ({result.returncode}); {log}\n{tail}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT /
                        "out/pearl/apfs-work/demo-v3/first.apfs")
    args = parser.parse_args()
    image = args.image.resolve()
    if not image.exists() or not stat.S_ISREG(image.stat().st_mode):
        parser.error("--image must be a regular APFS fixture file")
    work = ROOT / "out/pearl/apfs-work/kernel-smoke"
    work.mkdir(parents=True, exist_ok=True)
    before = digest(image)
    disposable = work / "disposable.apfs"
    if image == disposable:
        parser.error("input image must be separate from the disposable output")
    shutil.copyfile(image, disposable)
    cflags = ["cc", "-std=c11", "-D_DEFAULT_SOURCE", "-O2", "-Wall", "-Wextra",
              "-Wno-sign-compare", "-Wno-unused-parameter", "-I" + str(SRC)]
    deflate = work / "apfs_deflate.o"
    run(cflags + ["-I" + str(SHIM), "-c", str(SRC / "apfs_deflate.c"),
                  "-o", str(deflate)], work / "host-deflate-build.log")
    executable = work / "pearl-apfs-smoke"
    sources = [ROOT / "build/tests/pearl_apfs_smoke.c"] + [SRC / (name + ".c") for name in
               ("apfs_lib", "apfs_write", "apfs_store", "apfs_zbitmap")]
    run(cflags + [str(s) for s in sources] + [str(deflate), "-lz", "-lcrypto", "-o", str(executable)],
        work / "host-smoke-build.log")
    run([str(executable), str(disposable)], work / "host-smoke.log")
    assert digest(image) == before, "original fixture changed"
    result = {"success": True, "input": str(image.relative_to(ROOT)) if image.is_relative_to(ROOT) else str(image),
              "input_sha256": before, "original_unchanged": True,
              "disposable": str(disposable.relative_to(ROOT)),
              "library_sources": {str(p.relative_to(ROOT)): digest(p) for p in sources[1:]},
              "result": (work / "host-smoke.log").read_text().strip().splitlines()[-1]}
    (work / "verification.json").write_text(json.dumps(result, indent=2) + "\n")
    print(result["result"])
    print("original image SHA256 unchanged; receipt:", work / "verification.json")


if __name__ == "__main__":
    main()
