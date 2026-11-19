#!/usr/bin/env python3
"""Linux-native cross compiler for the experimental source-only ARM64 profile."""
import os
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]


def arguments(args, root=ROOT):
    result = [arg for arg in args
              if arg != "-enable-trivial-auto-var-init-zero-knowing-it-will-be-removed-from-clang"]
    if not any(flag in result for flag in ("-c", "-E", "-S", "-fsyntax-only")):
        result += ["--ld-path=" + str(root / "build/tools/xnu-linux/bin/arm64-apple-darwin22-ld")]
    # Bootstrap hardware/console helpers can run before SIMD ownership and
    # normal exception handling are established. Ordinary structure copies
    # must not silently become FP/NEON instructions or unaligned wide accesses.
    sources = [Path(arg) for arg in args if arg.endswith(".c")]
    # The framebuffer's audited SIMD leaf runs on an ordinary workloop after
    # full exception state saving is established. Only this explicit native
    # source/define pair may opt out; bootstrap, IRQ and sampler TUs cannot.
    xr10_vector = (len(sources) == 1 and
                   sources[0].parts[-3:] == ("libkern", "yukino", "blit.c") and
                   "-DLK_XR10_NEON=1" in result)
    if any("/libkern/yukino/" in str(path) or
           ("/osfmk/arm64/" in str(path) and path.name.startswith("yukino_")) for path in sources):
        result += ["-mstrict-align"]
        if xr10_vector:
            result += ["-fno-vectorize", "-fno-slp-vectorize"]
        else:
            result += ["-mgeneral-regs-only"]
    # LLVM otherwise lowers Mach-O global destructors to userspace __cxa_atexit.
    # The kernel uses its own __mod_term_func lifecycle, including kext unload.
    if any(arg.endswith((".cpp", ".cc", ".cxx")) for arg in result):
        result += ["-mllvm", "-disable-atexit-based-global-dtor-lowering"]
    # Pin the ISA baseline to the target core instead of patching individual
    # features out of XNU's VMAPPLE profile. Cortex-A55 (and the A78 in the
    # same cluster) are ARMv8.2: no PAuth, no LRCPC, no TLBIRANGE, no SSBS2.
    # With this baseline clang refuses to emit them, so unsupported
    # instructions fail at build time rather than trapping on the device.
    filtered = []
    skip = False
    for arg in result:
        if skip:
            skip = False
            continue
        if arg == "-arch":
            skip = True
            continue
        if arg.startswith("-march=") or arg.startswith("-mcpu="):
            continue
        filtered.append(arg)
    filtered += ["-arch", "arm64"]
    if not any(arg.endswith((".s", ".S")) for arg in result):
        filtered += ["-march=armv8.2-a", "-mcpu=cortex-a55"]

    return ["--target=arm64-apple-macos13.5", "-DYUKINO_EXPERIMENTAL_CLANG=1",
            "-include", str(root / "build/linux/compiler-compat.h"), *filtered]


if __name__ == "__main__":
    cc = ROOT / "build/tools/llvm/usr/lib/llvm-18/bin/clang"
    os.execv(str(cc), [str(cc), *arguments(sys.argv[1:])])
