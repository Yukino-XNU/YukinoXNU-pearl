#!/usr/bin/env python3
"""Execute the shared cold EL2 handoff with poisoned firmware state in QEMU.

This checks architectural state only; it does not emulate MT6895 PSCI, GIC
redistributor power, or prove that physical secondary CPUs come online.
"""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

ASM = r'''
#include <lk/arm64_el2.h>
.global _start
_start:
    mrs x1, CurrentEL
    cmp x1, #8
    b.ne fail
    adr x1, vectors
    msr vbar_el2, x1
    msr vbar_el1, x1
    mrs x19, mpidr_el1
    mrs x20, midr_el1
    /* Inject inherited state that must not leak into EL1. */
    mov x1, #0x77
    msr vmpidr_el2, x1
    msr vpidr_el2, x1
    msr cntvoff_el2, x1
    msr cnthctl_el2, xzr
    mov x1, #0x37ff
    msr cptr_el2, x1
    mov x1, #0xffff
    msr hstr_el2, x1
    mov x0, #0x1234
    mov x16, #0x5678
    lk_el2_prepare x4, x5
    mov x1, #0x1234
    cmp x0, x1
    b.ne fail
    mov x1, #0x5678
    cmp x16, x1
    b.ne fail
    mrs x1, hcr_el2
    mov x2, #(1 << 31)
    mrs x3, id_aa64isar1_el1
    tst x3, #0xff0
    b.eq 2f
    orr x2, x2, #(1 << 40)
    orr x2, x2, #(1 << 41)
2:
    cmp x1, x2
    b.ne fail
    mrs x1, cptr_el2
    mov x2, #0x33ff
    cmp x1, x2
    b.ne fail
    mrs x1, vttbr_el2
    cbnz x1, fail
    mrs x1, hstr_el2
    cbnz x1, fail
    mrs x1, mdcr_el2
    cbnz x1, fail
    mrs x1, cntvoff_el2
    cbnz x1, fail
    mrs x1, cnthctl_el2
    and x1, x1, #3
    cmp x1, #3
    b.ne fail
    mov x1, #0x800
    movk x1, #0x30d0, lsl #16
    msr sctlr_el1, x1
    mov x1, #(3 << 20)
    msr cpacr_el1, x1
    adr x1, el1
    msr elr_el2, x1
    mov x1, #0x3c5
    msr spsr_el2, x1
    isb
    eret
el1:
    mrs x1, CurrentEL
    cmp x1, #4
    b.ne fail
    mrs x1, mpidr_el1
    cmp x1, x19
    b.ne fail
    mrs x1, midr_el1
    cmp x1, x20
    b.ne fail
    mrs x1, cntpct_el0
    mrs x2, cntvct_el0
    /* EL2 must allow EL1 to use SIMD after EL1 enables CPACR. */
    movi v0.16b, #7
    add v0.16b, v0.16b, v0.16b
    umov w1, v0.b[0]
    cmp w1, #14
    b.ne fail
    adr x2, passed
    mov x21, #0
    b print
fail:
    adr x2, failed
    mov x21, #1
print:
    mov x3, #0x09000000
1:  ldrb w1, [x2], #1
    cbz w1, exit_test
    str w1, [x3]
    b 1b
exit_test:
    adr x1, exit_block
    str x21, [x1, #8]
    mov x0, #0x20
    hlt #0xf000
    b .
passed: .asciz "EL2 PASS\n"
failed: .asciz "EL2 FAIL\n"
.balign 8
exit_block: .quad 0x20026, 1
.balign 2048
vectors:
.rept 16
    b fail
    .balign 128
.endr
'''


class ColdEl2Tests(unittest.TestCase):
    def test_actual_secondary_entry_ignores_firmware_context(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu/source/osfmk/arm64/start.s").read_text()
        entry = source[source.index("LEXT(yukino_secondary_entry)"):
                       source.index("#endif /* YUKINO_EXPERIMENTAL_CLANG */",
                                    source.index("LEXT(yukino_secondary_entry)"))]
        stage = source[source.index(".macro YSTAGE n"):source.index(".endm", source.index(".macro YSTAGE n")) + 6]
        entry = re.sub(r"LEXT\((\w+)\)", r"\1:", entry)
        entry = re.sub(r"EXT\((\w+)\)", r"\1", entry)
        entry = re.sub(r"(\w+)@pageoff", r":lo12:\1", entry).replace("@page", "")
        # Stop hooks only replace terminal parking instructions, after the
        # production identity/bounds checks and their real record writes.
        entry = entry.replace("Lyukino_secondary_bad_el:\n\tb\t\t.",
                              "Lyukino_secondary_bad_el:\n\tb test_bad_slot")
        entry = entry.replace("1:\twfe\n\tb 1b", "1:\tb test_rejected")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            for level, slot, affinity, context in (
                    (8, 1, 0, 0), (8, 7, 0, 0x123),
                    (4, 1, 0, 0), (4, 7, 0, 0x123),
                    (8, 1, 0x100, 0), (4, 1, 0x100, 0),
                    (8, 8, 0, 0), (4, 8, 0, 0)):
                with self.subTest(entry_el=level, slot=slot, affinity=affinity, context=context):
                    fixture = r'''
#include <lk/arm64_el2.h>
#define MAX_CPUS 8
.macro MOV64 reg, val
    movz \reg, #((\val) & 0xffff)
    movk \reg, #(((\val) >> 16) & 0xffff), lsl #16
    movk \reg, #(((\val) >> 32) & 0xffff), lsl #32
    movk \reg, #(((\val) >> 48) & 0xffff), lsl #48
.endm
STAGE
.global _start
_start:
    adr x1, LowExceptionVectorBase
    msr vbar_el2, x1
    msr vbar_el1, x1
    adr x1, yukino_cpu_boot_records
    add x1, x1, #(SLOT * 192)
    mov x2, #AFFINITY
    str x2, [x1, #88]
#if ENTRY_EL == 4
    lk_el2_prepare x4, x5
    MOV64 x1, 0x30d00800
    msr sctlr_el1, x1
    adr x1, launch
    msr elr_el2, x1
    mov x1, #0x3c5
    msr spsr_el2, x1
    eret
#else
    mov x1, #0x777
    msr vmpidr_el2, x1
#endif
launch:
    mov x0, #CONTEXT
    b yukino_secondary_entry
ENTRY
LowResetVectorBase:
#if AFFINITY != 0 || SLOT >= 8
    b fail
#endif
    adr x1, yukino_cpu_boot_records
    add x1, x1, #(SLOT * 192)
    cmp x28, x1
    b.ne fail
    ldr x2, [x1]
    cmp x2, #3
    b.ne fail
    ldr x2, [x1, #80]
    cmp x2, #1
    b.ne fail
    ldr x2, [x1, #96]
    cmp x2, #CONTEXT
    b.ne fail
    ldr x2, [x1, #104]
    cmp x2, #ENTRY_EL
    b.ne fail
    mrs x2, CurrentEL
    cmp x2, #4
    b.ne fail
    mrs x2, mpidr_el1
    ldr x3, [x1, #112]
    cmp x2, x3
    b.ne fail
    b pass
test_rejected:
#if AFFINITY == 0 || SLOT >= 8
    b fail
#endif
    ldr x1, [x28]
    cmp x1, #225
    b.ne fail
    ldr x1, [x28, #80]
    cmp x1, #5
    b.ne fail
    b pass
test_bad_slot:
#if SLOT < 8
    b fail
#endif
    cbnz x28, fail
    b pass
pass:
    adr x2, passed
    mov x21, #0
    b print
fail:
    adr x2, failed
    mov x21, #1
print:
    mov x3, #0x09000000
1:  ldrb w1, [x2], #1
    cbz w1, exit_test
    str w1, [x3]
    b 1b
exit_test:
    adr x1, exit_block
    str x21, [x1, #8]
    mov x0, #0x20
    hlt #0xf000
    b .
passed: .asciz "ENTRY PASS\n"
failed: .asciz "ENTRY FAIL\n"
.balign 8
exit_block: .quad 0x20026, 1
.balign 2048
LowExceptionVectorBase:
.rept 16
    b fail
    .balign 128
.endr
.data
.balign 64
yukino_secondary_stage_target: .word SLOT
.balign 64
yukino_cpu_boot_records: .space (9 * 192)
'''.replace("STAGE", stage).replace("ENTRY\n", entry + "\n")
                    definitions = f"#define SLOT {slot}\n#define AFFINITY {affinity}\n#define ENTRY_EL {level}\n#define CONTEXT {context}\n"
                    (path / "entry.S").write_text(definitions + fixture)
                    subprocess.run(["clang", "--target=aarch64-none-elf", "-march=armv8.2-a",
                                    "-I" + str(ROOT / "application/include"), "-c",
                                    str(path / "entry.S"), "-o", str(path / "entry.o")], check=True)
                    subprocess.run(["ld.lld", "-Ttext=0x40080000", "-e", "_start",
                                    str(path / "entry.o"), "-o", str(path / "entry.elf")], check=True)
                    result = subprocess.run([
                        "qemu-system-aarch64", "-machine", "virt,virtualization=on,gic-version=3",
                        "-cpu", "cortex-a55", "-m", "128M", "-display", "none", "-monitor", "none",
                        "-serial", "stdio", "-nic", "none", "-no-reboot",
                        "-semihosting-config", "enable=on,target=native",
                        "-kernel", str(path / "entry.elf")], capture_output=True, text=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("ENTRY PASS", result.stdout)

    def test_identity_timer_simd_and_preserved_context(self):
        for binary in ("clang", "ld.lld", "qemu-system-aarch64"):
            self.assertIsNotNone(shutil.which(binary), binary + " required")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "entry.S").write_text(ASM)
            subprocess.run(["clang", "--target=aarch64-none-elf", "-march=armv8.2-a",
                            "-I" + str(ROOT / "application/include"), "-c",
                            str(path / "entry.S"), "-o", str(path / "entry.o")], check=True)
            subprocess.run(["ld.lld", "-Ttext=0x40080000", "-e", "_start",
                            str(path / "entry.o"), "-o", str(path / "entry.elf")], check=True)
            # A78AE is listed by QEMU but has no TCG implementation here.
            # A76 exercises the big-core path without claiming an A78 model.
            for cpu in ("cortex-a55", "cortex-a76"):
                with self.subTest(cpu=cpu):
                    result = subprocess.run([
                        "qemu-system-aarch64", "-machine", "virt,virtualization=on,gic-version=3",
                        "-cpu", cpu, "-m", "128M", "-display", "none", "-monitor", "none",
                        "-serial", "stdio", "-nic", "none", "-no-reboot",
                        "-semihosting-config", "enable=on,target=native",
                        "-kernel", str(path / "entry.elf")],
                        capture_output=True, text=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("EL2 PASS", result.stdout)


if __name__ == "__main__":
    unittest.main()
