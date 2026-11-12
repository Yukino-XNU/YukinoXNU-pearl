"""Execute the real fatal selector/vector in QEMU across the EL1 MMU handoff."""
from pathlib import Path
import re,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class EarlyFaultTests(unittest.TestCase):
 def run_case(self,scenario,old=False):
  source=(ROOT/('out/pearl/candidates/gpu-g8-wifi-w3-display-xaga85/source-snapshot/devices/mediatek/xiaomi-pearl/xnu/source/osfmk/arm64/start.s' if old else 'devices/mediatek/xiaomi-pearl/xnu/source/osfmk/arm64/start.s')).read_text()
  route=source[source.index('Lyukino_early_fault:'):source.index('Lyukino_secondary_fault:')]
  route=re.sub(r'EXT\((\w+)\)',r'_\1',route).replace('@pageoff',':LO12:')
  route=re.sub(r'(_\w+):LO12:',r':lo12:\1',route).replace('@page','')
  vectors=re.sub(r'(?m)^(\s*)b Lyukino_console_fault$',r'\1b Lyukino_early_fault',(ROOT/'application/xnu/kernel_trace_vectors.S').read_text()).replace('_yukino_trace_fault_capsule@pageoff',':lo12:_yukino_trace_fault_capsule').replace('@page','')
  header=(ROOT/'application/include/lk/xnu_trace_asm.h').read_text()
  macro=header[header.index('.macro yukino_trace_fault_prepare'):header.index('.endmacro')+len('.endmacro')]
  macro=re.sub(r'EXT\((\w+)\)',r'_\1',macro).replace('_yukino_trace_fault_capsule@pageoff',':lo12:_yukino_trace_fault_capsule').replace('@page','')
  program=r'''
#define LK_XNU_TRACE_OFFSET 3896
#define LK_XNU_TRACE_MAGIC 0x31524354584b5559
.macro MOV64 reg, value
 movz \reg, #((\value)&65535)
 movk \reg, #(((\value)>>16)&65535), lsl #16
 movk \reg, #(((\value)>>32)&65535), lsl #32
 movk \reg, #(((\value)>>48)&65535), lsl #48
.endmacro
.macro yukino_trace_mark value
 b failure
.endmacro
MACRO
.text
.globl _start
_start:
 mrs x0, CurrentEL
 cmp x0, #4
 b.ne failure
 adrp x20, boot_args
 add x20, x20, :lo12:boot_args
 add x0, x20, #LK_XNU_TRACE_OFFSET
 MOV64 x1, LK_XNU_TRACE_MAGIC
#if SCENARIO==3
 mov x1, xzr
#endif
 str x1, [x0]
 adr x1, callback
 str x1, [x0,#8]
 adrp x1, fault_stack_top
 add x1, x1, :lo12:fault_stack_top
 str x1, [x0,#16]
 adrp x0, _yukino_trace_fault_capsule
 add x0, x0, :lo12:_yukino_trace_fault_capsule
 mov x1, #123
 stp x1, x1, [x0]
 yukino_trace_fault_prepare
 ldp x1,x2,[x0]
#if SCENARIO==3
 orr x1,x1,x2
 cbnz x1,failure
 b success
#else
 cbz x1,failure
 cbz x2,failure
#endif
#if SCENARIO==2
 mov x1,#1
 str x1,[x0,#16]
#endif
 // Both the identity mapping and a high canonical alias use the same tables.
 adrp x0, level0
 add x0,x0,:lo12:level0
 adrp x1, level1
 add x1,x1,:lo12:level1
 orr x1,x1,#3
 str x1,[x0]
 adrp x1, level1
 add x1,x1,:lo12:level1
 MOV64 x2, 0x40000701
 str x2,[x1,#8]
 dsb sy
 msr ttbr0_el1,x0
 msr ttbr1_el1,x0
 MOV64 x0, 0x2b5103510
 msr tcr_el1,x0
 mov x0,#255
 msr mair_el1,x0
 tlbi vmalle1
 dsb sy
 isb
 adrp x0,_yukino_trace_vectors
 add x0,x0,:lo12:_yukino_trace_vectors
 MOV64 x1,0xffff000000000000
 orr x0,x0,x1
 msr vbar_el1,x0
 isb
 mrs x0,sctlr_el1
 orr x0,x0,#1
 orr x0,x0,#4
 orr x0,x0,#4096
 msr sctlr_el1,x0
 isb
 adr x0,high_alias
 orr x0,x0,x1
 br x0
high_alias:
 // No stack, boot_args pointer, cold flag or secondary record can be trusted.
 mov x0,#0x10000
 mov sp,x0
 mov x20,#0x789
 mov x21,#0x1234
 MOV64 x28,0xdeadbeef
 MOV64 x16,0xdead0000
fault_site:
 ldr x0,[x16]
 b failure
callback:
 cmp x0,#255
 b.ne failure
 lsr x4,x1,#26
 cmp x4,#0x25
 b.ne failure
 adr x4,fault_site
 MOV64 x5,0xffff000000000000
 orr x4,x4,x5
 cmp x2,x4
 b.ne failure
 MOV64 x4,0xdead0000
 cmp x3,x4
 b.ne failure
 mov x4,sp
 adrp x5,fault_stack_top
 add x5,x5,:lo12:fault_stack_top
 cmp x4,x5
 b.ne failure
 b success
Lyukino_secondary_fault:
#if SCENARIO==2
 b success
#else
 b failure
#endif
ROUTE
VECTORS
success:
 mov x0,#4
 adr x1,pass_message
 hlt #0xf000
 adr x1,exit_block
 mov x2,#0
 b quit
failure:
 mov x0,#4
 adr x1,fail_message
 hlt #0xf000
 adr x1,exit_block
 mov x2,#1
quit:
 MOV64 x3,0x20026
 stp x3,x2,[x1]
 mov x0,#0x20
 hlt #0xf000
 b .
pass_message:.asciz "PASS:actual early-fault path\n"
fail_message:.asciz "FAIL:actual early-fault path\n"
.data
.balign 16
exit_block:.quad 0,0
.bss
.balign 4096
level0:.skip 4096
level1:.skip 4096
boot_args:.skip 4096
_yukino_trace_fault_capsule:.skip 24
.balign 16
fault_stack:.skip 16384
fault_stack_top:
'''.replace('MACRO',macro).replace('ROUTE',route).replace('VECTORS',vectors)
  with tempfile.TemporaryDirectory() as d:
   p=Path(d);(p/'test.S').write_text(program);(p/'link.ld').write_text('ENTRY(_start)\nSECTIONS { . = 0x40080000; .text : { *(.text*) } . = ALIGN(4096); .data : { *(.data*) } .bss (NOLOAD) : { *(.bss*) } }\n')
   subprocess.run(['/usr/bin/clang-23','-target','aarch64-none-elf','-nostdlib','-fuse-ld=lld','-DSCENARIO='+str(scenario),str(p/'test.S'),'-Wl,-T,'+str(p/'link.ld'),'-o',str(p/'test.elf')],check=True,timeout=30)
   return subprocess.run(['qemu-system-aarch64','-machine','virt,virtualization=off,secure=off','-cpu','max','-accel','tcg','-m','128M','-nodefaults','-no-user-config','-nographic','-monitor','none','-serial','none','-net','none','-semihosting-config','enable=on,target=native','-no-reboot','-kernel',str(p/'test.elf')],capture_output=True,text=True,timeout=10)
 def test_boot_cpu_virtual_pc_bad_stack_and_clobbered_c_registers(self):
  result=self.run_case(1);self.assertEqual(result.returncode,0,result.stdout+result.stderr)
  old=self.run_case(1,old=True);self.assertNotEqual(old.returncode,0,old.stdout+old.stderr)
  print('PASS:QEMU actual EL1 high-VA data abort,unmapped stack,clobbered C registers;ESR/ELR/FAR preserved;old selector fails')
 def test_secondary_affinity_and_absent_capsule(self):
  for scenario in [2,3]:
   result=self.run_case(scenario);self.assertEqual(result.returncode,0,result.stdout+result.stderr)
  print('PASS:QEMU hardware affinity routes secondary;invalid capsule clears stale callbacks before C')
if __name__=='__main__':unittest.main()
