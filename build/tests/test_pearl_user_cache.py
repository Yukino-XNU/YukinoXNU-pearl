#!/usr/bin/env python3
"""Execute the Pearl startup policy and EL0 CTR/cache ops in QEMU.

Checks architectural access controls,not physical DMA coherency or A78 TCG.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
ASM=r'''
#include <lk/arm64_el2.h>
#include <lk/arm64_user_cache.h>
.global _start
_start:
    adr x1, vectors
    msr vbar_el2, x1
    msr vbar_el1, x1
    lk_el2_prepare x4, x5
    mov x0, #0x800
    movk x0, #0x34d0, lsl #16 /* UCI=1,UCT=0,MMU/cache disabled. */
    mov x20, x0
    mov x23, #0x765
#if TEST_CASE != 2
    lk_el1_user_cache x0
    eor x1, x0, x20
    cmp x1, #0x8000
    b.ne fail
    cmp x23, #0x765
    b.ne fail
#endif
#if TEST_CASE == 3
    bic x0, x0, #(1 << 26) /* Negative control: UCI=0. */
#endif
    msr sctlr_el1, x0
    adr x1, el1
    msr elr_el2, x1
    mov x1, #0x3c5
    msr spsr_el2, x1
    isb
    eret
el1:
    mrs x19, ctr_el0
    adr x1, stack_end
    msr sp_el0, x1
    adr x1, user
    msr elr_el1, x1
    mov x1, #0x3c0
    msr spsr_el1, x1
    mov x22, #1
    isb
    eret
user:
    mrs x0, ctr_el0
    cmp x0, x19
    b.ne fail
    adr x0, cache_line
    mov x1, #0x123
    str x1, [x0]
    mov x22, #2
    dc civac, x0
    dsb sy
    ldr x1, [x0]
    cmp x1, #0x123
    b.ne fail
    mov x22, #3
    svc #0
    b fail
exception:
    mrs x0, esr_el1
    lsr x0, x0, #26
#if TEST_CASE == 1
    cmp x22, #3
    b.ne fail
    cmp x0, #0x15 /* Completed user operations,now SVC. */
#elif TEST_CASE == 2
    cmp x22, #1
    b.ne fail
    cmp x0, #0x18 /* MRS CTR trapped with UCT=0. */
#else
    cmp x22, #2
    b.ne fail
    cmp x0, #0x18 /* Cache op trapped with UCI=0. */
#endif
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
passed: .asciz "USER CACHE PASS\n"
failed: .asciz "USER CACHE FAIL\n"
.balign 8
exit_block: .quad 0x20026,1
.balign 2048
vectors:
.rept 16
    b exception
    .balign 128
.endr
.balign 64
cache_line: .space 64
.space 4096
stack_end:
'''

class UserCacheTests(unittest.TestCase):
    def test_ctr_and_cache_instructions_and_negative_controls(self):
        for tool in ['clang','ld.lld','qemu-system-aarch64']:self.assertIsNotNone(shutil.which(tool))
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'entry.S').write_text(ASM)
            for case in [1,2,3]:
                subprocess.run(['clang','--target=aarch64-none-elf','-march=armv8.2-a','-DTEST_CASE='+str(case),'-I'+str(ROOT/'application/include'),'-c',str(p/'entry.S'),'-o',str(p/'entry.o')],check=True)
                subprocess.run(['ld.lld','-Ttext=0x40080000','-e','_start',str(p/'entry.o'),'-o',str(p/'entry.elf')],check=True)
                for cpu in ['cortex-a55','cortex-a76']:
                    with self.subTest(case=case,cpu=cpu):
                        r=subprocess.run(['qemu-system-aarch64','-machine','virt,virtualization=on,gic-version=3','-cpu',cpu,'-m','128M','-display','none','-monitor','none','-serial','stdio','-nic','none','-no-reboot','-semihosting-config','enable=on,target=native','-kernel',str(p/'entry.elf')],capture_output=True,text=True,timeout=10)
                        self.assertEqual(r.returncode,0,r.stdout+r.stderr);self.assertIn('USER CACHE PASS',r.stdout)

if __name__=='__main__':unittest.main()
