"""Run an unmodified linked native kernel through its real early C entry.

Only the LK retained callback is replaced by semihosting output. No native
code, page tables, trace routines or pstore writes are patched. This is a
bootstrap relocation check, not an MT6895/peripheral emulator.
"""
from pathlib import Path
import struct,subprocess,json,sys,time,hashlib
batch=sys.argv[1] if len(sys.argv)>1 else '86'
p=Path('out/pearl/qemu-native-'+batch+'-'+(sys.argv[2] if len(sys.argv)>2 else 'default'));p.mkdir(exist_ok=True)
native=Path('out/pearl/candidates/gpu-g8-wifi-w3-display-xaga'+batch+'/native-kernel.macho') if batch!='current' else Path('out/xiaomi-pearl/xnu/linux/kernel')
k=native.read_bytes()
pos=32;segs=[]
for _ in range(struct.unpack_from('<I',k,16)[0]):
 c,n=struct.unpack_from('<II',k,pos)
 if c==0x19:
  name=k[pos+8:pos+24].split(b'\0')[0].decode();vm,sz,off,files=struct.unpack_from('<4Q',k,pos+24)
  if sz and name!='__PAGEZERO':segs.append((name,vm,sz,off,files))
 pos+=n
base=min(x[1] for x in segs)&~0x1ffffff
size=(max(x[1]+x[2] for x in segs)-base+16383)&~16383
raw=bytearray(size)
for _,vm,sz,off,files in segs:raw[vm-base:vm-base+files]=k[off:off+files]
(p/'kernel.raw').write_bytes(raw)
nm=subprocess.check_output(['build/tools/llvm/usr/lib/llvm-18/bin/llvm-nm','-n',str(native.parent/'native-kernel.unstripped.macho') if batch!='current' else 'out/xiaomi-pearl/xnu/linux/obj/RELEASE_ARM64_VMAPPLE/kernel.release.vmapple.unstripped'],text=True,stderr=subprocess.DEVNULL)
syms={s[2]:int(s[0],16) for ln in nm.splitlines() if len(s:=ln.split())==3 and all(c in '0123456789abcdef' for c in s[0])}
phys=int(sys.argv[2],0) if len(sys.argv)>2 else 0x4a000000;args=phys+size
buf=bytearray(65536)
struct.pack_into('<HH',buf,0,2,2)
struct.pack_into('<4Q',buf,8,base,phys,0x18000000,args+65536)
struct.pack_into('<6Q',buf,40,0x46000000,1,4352,1080,2460,32)
struct.pack_into('<QQQQQ',buf,3896,0x31524354584b5559,0x40081000,args+65536,0,3)
for i,(address,kind) in enumerate([(0x40000000,0),(0x46000000,1),(0x10000000,2)]):struct.pack_into('<QQ',buf,3896+40+i*16,address,kind)
(p/'args.bin').write_bytes(buf)
entry=phys+syms['_start_first_cpu']-base
source=r'''
.macro MOV64 reg,val
 movz \reg,#((\val)&65535)
 movk \reg,#(((\val)>>16)&65535),lsl #16
 movk \reg,#(((\val)>>32)&65535),lsl #32
 movk \reg,#(((\val)>>48)&65535),lsl #48
.endmacro
.text
.globl _start
_start:
 msr daifset,#15
 adr x0, vectors
 msr vbar_el1,x0
 MOV64 x0,ARGS
 MOV64 x1,ENTRY
 br x1
.balign 2048
vectors:
.rept 16
 b fault
 .balign 128
.endr
.org 4096
callback:
 // Emit each value independently; all registers x19..30 survive.
 mov x15,x0
 mov x5,x0
 mov x6,x1
 mov x7,x2
 mov x8,x3
 adr x1,message
 mov x0,#4
 hlt #0xf000
 adr x9,buffer
 mov x10,#4
next_value:
 mov x11,#16
next_digit:
 lsr x12,x5,#60
 cmp x12,#10
 add x13,x12,#48
 add x14,x12,#87
 csel x12,x13,x14,lo
 strb w12,[x9],#1
 lsl x5,x5,#4
 subs x11,x11,#1
 b.ne next_digit
 mov w12,#32
 strb w12,[x9],#1
 mov x5,x6
 mov x6,x7
 mov x7,x8
 subs x10,x10,#1
 b.ne next_value
 mov w12,#10
 strb w12,[x9],#1
 strb wzr,[x9]
 adr x1,buffer
 mov x0,#4
 hlt #0xf000
 cmp x15,#4
 b.ne return_callback
 adr x1,exit_block
 MOV64 x2,0x20026
 stp x2,xzr,[x1]
 mov x0,#0x20
 hlt #0xf000
return_callback:
 ret
exit_block:.quad 0,0
fault:
 mov x0,#255
 mrs x1,esr_el1
 mrs x2,elr_el1
 mrs x3,far_el1
 bl callback
 b .
message:.asciz "STAGE: "
.balign 16
buffer:.skip 80
'''.replace('ARGS',hex(args)).replace('ENTRY',hex(entry))
(p/'harness.S').write_text(source)
(p/'link.ld').write_text('ENTRY(_start)\nSECTIONS { . = 0x40080000; .text : { *(.text*) } }\n')
subprocess.run(['/usr/bin/clang-23','-target','aarch64-none-elf','-nostdlib','-fuse-ld=lld',str(p/'harness.S'),'-Wl,-T,'+str(p/'link.ld'),'-o',str(p/'harness.elf')],check=True)
cmd=['qemu-system-aarch64','-machine','virt,virtualization=off,secure=off','-cpu','max','-accel','tcg','-m','1024M','-nodefaults','-no-user-config','-nographic','-monitor','none','-serial','none','-net','none','-semihosting-config','enable=on,target=native','-no-reboot','-kernel',str(p/'harness.elf'),'-device','loader,file='+str(p/'kernel.raw')+',addr='+hex(phys)+',force-raw=on','-device','loader,file='+str(p/'args.bin')+',addr='+hex(args)+',force-raw=on','-d','int,guest_errors','-D',str(p/'qemu-debug.log')]
print(json.dumps({'batch':batch,'base':hex(base),'size':hex(size),'args':hex(args),'entry':hex(entry),'segments':[(x[0],hex(x[1]),hex(x[2])) for x in segs]}),flush=True)
(p/'qemu-debug.log').write_text('')
with (p/'output.txt').open('w') as log:
 proc=subprocess.Popen(cmd,stdout=log,stderr=subprocess.STDOUT)
 until=time.monotonic()+2
 while proc.poll() is None and time.monotonic()<until:
  time.sleep(.005)
  debug=p/'qemu-debug.log'
  if debug.exists() and debug.stat().st_size>60000:break
 proc.terminate()
 try:proc.wait(timeout=2)
 except subprocess.TimeoutExpired:proc.kill();proc.wait()
print((p/'output.txt').read_text()[:2300]);print('DEBUG HEAD:',(p/'qemu-debug.log').read_text()[:2500])

report={'native':str(native),'native_sha256':hashlib.sha256(k).hexdigest(),'physical_base':hex(phys),'virtual_base':hex(base),'entry':hex(entry),'args':hex(args),'returncode':proc.returncode,'stage04': 'STAGE: 0000000000000004 ' in (p/'output.txt').read_text(),'output':(p/'output.txt').read_text(),'first_exception':(p/'qemu-debug.log').read_text()[:8000]}
(p/'result.json').write_text(json.dumps(report,indent=2)+'\n')
