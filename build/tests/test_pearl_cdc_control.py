#!/usr/bin/env python3
"""Exercise Pearl's real control transactions without performing any device I/O."""
import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
HARNESS=r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <setjmp.h>
#include <stdlib.h>
#include <sys/types.h>
#include <zlib.h>
#include <lk/pearl_control_codec.h>
#include <lk/pearl_display_stats.h>
typedef uintptr_t vm_offset_t;typedef size_t vm_size_t;typedef void *DTEntry;
typedef void *thread_t;typedef int wait_result_t;
typedef void *vfs_context_t;
typedef void *vnode_t;
typedef char *caddr_t;
struct vnode_attr { uint64_t va_data_size; unsigned va_mode; int va_type; };
#define VATTR_INIT(a) memset((a),0,sizeof(*(a)))
#define VATTR_WANTED(a,k) ((void)(a))
#define UIO_READ 0
#define UIO_SYSSPACE 0
#define IO_NOAUTH 0
#define __unused __attribute__((unused))
#define kSuccess 0
#define KERN_SUCCESS 0
static uint64_t resource[2]={0x1c007000,0x100},ticks=100;
static uint32_t regs[64];
static unsigned missing,creates,maps,shutdowns;
static unsigned captures;
static void (*worker)(void *,int);
static jmp_buf reset_return;
static uint64_t mach_absolute_time(void){return ++ticks;}
static void absolutetime_to_nanoseconds(uint64_t time,uint64_t *ns){*ns=time;}
static char *PE_boot_args(void){return NULL;}
const char version[]="test kernel";
uint64_t max_mem_actual=0x200000000ULL;
static int kdp_available;
int pearl_usb_kdp_available(void){return kdp_available;}
unsigned int debug_boot_arg;
unsigned pearl_usb_kdp_debug_state(void){return 0;}
static vfs_context_t vfs_context_current(void){return NULL;}
static void *vfs_context_ucred(vfs_context_t ctx){return ctx;}
static void *current_proc(void){return NULL;}
static int vnode_lookup(const char *path,int flags,vnode_t *vp,vfs_context_t ctx){
    (void)path;(void)flags;(void)vp;(void)ctx;return -1;
}
static int vnode_getattr(vnode_t vp,struct vnode_attr *va,vfs_context_t ctx){
    (void)vp;(void)va;(void)ctx;assert(0);return -1;
}
static void vnode_put(vnode_t vp){(void)vp;assert(0);}
static int vn_rdwr(int rw,vnode_t vp,char *buf,int len,off_t off,int seg,
                   int flags,void *cred,int *resid,void *proc){
    (void)rw;(void)vp;(void)buf;(void)len;(void)off;(void)seg;
    (void)flags;(void)cred;(void)resid;(void)proc;assert(0);return -1;
}
static int pstore_available;
static int SecureDTLookupEntry(DTEntry a,const char *b,DTEntry *c){
    (void)a;
    if(pstore_available&&!strcmp(b,"/yukino-wifi-memory")){*c=(void *)2;return 0;}
    *c=(void *)1;return missing||strcmp(b,"/yukino-power")?-1:0;
}
static int SecureDTGetProperty(DTEntry a,const char *b,const void **c,unsigned *n){
    static const unsigned char pstore[]={1,2,3,4};
    if(a==(void *)2){assert(!strcmp(b,"previous-pstore-tail"));*c=pstore;*n=sizeof(pstore);return 0;}
    *c=resource;*n=sizeof(resource);return 0;
}
vm_offset_t ml_io_map(vm_offset_t p,vm_size_t n){assert(p==0x1c007000&&n==0x100);++maps;return (uintptr_t)regs;}
static int kernel_thread_start(void (*fn)(void *,int),void *arg,thread_t *t){(void)arg;if(!worker)worker=fn;*t=(void *)1;++creates;return 0;}
#define Z_WAITOK 1
#define Z_ZERO 2
#define RB_HALT 8
#define RB_UPSDELAY 0x200
#define RB_PANIC 0x800
static void *kalloc_data(size_t n,unsigned flags){return flags&Z_ZERO?calloc(1,n):malloc(n);}
static void kfree_data(void *p,size_t n){(void)n;free(p);}
static void thread_deallocate(thread_t t){(void)t;}
static void IOSleep(unsigned ms){assert(ms==20||ms==100);}
static int reboot_kernel(int options,char *message){
    assert(!options&&!message);++shutdowns;
    assert(regs[1]==((8*64<<5)|8)&&regs[2]==0x1971);
    assert((regs[0]&0x49)==1&&(regs[0]&4)); /* reset mode, IRQ/dual disabled */
    longjmp(reset_return,1);return 0;
}
int pearl_wifi_log(const char *fmt,...){(void)fmt;return 0;}
void pearl_usb_console_write(const char *p,int n){(void)p;(void)n;assert(0);}
unsigned long long pearl_wifi_progress_get(void){return 0x0000000718000120ULL;}
void pearl_ui_inventory_start(void){}
static int display_available;
int pearl_display_stats(struct pearl_display_stats *out){
    if(!display_available)return -1;
    memset(out,0xff,sizeof(*out));return 0;
}
int pearl_screen_capture(unsigned char *out,unsigned capacity,unsigned *w,unsigned *h,unsigned *off){
    ++captures;if(captures==1)return -1;
    assert(capacity>=252);for(unsigned i=0;i<252;++i)out[i]=(unsigned char)i;
    *w=84;*h=1;*off=0;return 0;
}
static unsigned input_captures;
int pearl_screen_capture_input(unsigned char *out,unsigned capacity,unsigned *w,unsigned *h,unsigned *off,unsigned layer){
    assert(layer==2);++input_captures;
    return pearl_screen_capture(out,capacity,w,h,off);
}
ACTUAL_SOURCE
static unsigned request(uint64_t session,uint32_t sequence,const char *verb,char *out){
    int n=snprintf(out,128,"SXNU1 %016llx %08x %s",(unsigned long long)session,sequence,verb);
    return (unsigned)(n+snprintf(out+n,128-n," %08x\n",sxnu_control_crc32(out,n)));
}
int main(void){
    missing=1;pearl_cdc_control_start();assert(!worker_ready&&!maps);missing=0;
    resource[0]=0x1c008000;pearl_cdc_control_start();assert(!worker_ready&&!maps);resource[0]=0x1c007000;
    resource[1]=0x80;pearl_cdc_control_start();assert(!worker_ready&&!maps);resource[1]=0x100;
    pearl_cdc_control_start();assert(worker_ready&&shot_ready&&maps==1&&creates==2&&!regs[0]);
    pearl_cdc_control_start();assert(maps==1&&creates==2); /* no arming at startup */
    assert(!pearl_cdc_restart_guard(RB_HALT)&&!regs[0]);
    assert(!pearl_cdc_restart_guard(RB_UPSDELAY)&&!regs[0]);
    assert(!pearl_cdc_restart_guard(RB_PANIC)&&!regs[0]);
    regs[0]=1;assert(pearl_cdc_restart_guard(0)<0&&regs[0]==1&&!reboot_armed);
    regs[0]=0;watchdog_gate=1;assert(pearl_cdc_restart_guard(0)<0&&!regs[0]);watchdog_gate=0;
    assert(!pearl_cdc_guard_start(10));
    assert(!pearl_cdc_debugger_begin()&&guard_owned&&(regs[0]&1));
    assert(!pearl_cdc_restart_guard(0)&&reboot_armed==2&&!guard_owned);
    assert(!pearl_cdc_debugger_begin());
    assert(regs[1]==((30*64<<5)|8));regs[2]=0;
    pearl_cdc_guard_pet();pearl_cdc_guard_stop();assert((regs[0]&1)&&!regs[2]);
    pearl_cdc_control_reset();assert(reboot_armed==2); /* link reset cannot cancel restart */
    assert(!pearl_cdc_restart_guard(0)&&!regs[2]); /* no refresh of deadline */
    reboot_armed=1;regs[1]=((8*64<<5)|8);
    assert(!pearl_cdc_restart_guard(0)&&reboot_armed==1&&regs[1]==((8*64<<5)|8));
    reboot_armed=0;regs[0]=0;
    assert(pearl_cdc_guard_start(0)<0&&pearl_cdc_guard_start(32)<0&&!regs[0]);
    regs[0]=1;assert(pearl_cdc_guard_start(10)<0&&regs[0]==1); /* foreign watchdog */
    assert(!pearl_cdc_debugger_begin()&&regs[0]==1);
    regs[0]=0;assert(pearl_cdc_debugger_begin()&&!pearl_cdc_debugger_begin());
    assert(pearl_cdc_guard_start(10)<0&&pearl_cdc_restart_guard(0)<0&&!regs[0]);
    pearl_cdc_debugger_end();
    regs[0]=0;assert(!pearl_cdc_guard_start(10)&&guard_owned&&(regs[0]&1));
    assert(regs[1]==((10*64<<5)|8));regs[2]=0;
    pearl_cdc_guard_pet();assert(regs[2]==0x1971);
    pearl_cdc_guard_stop();assert(!(regs[0]&1)&&!guard_owned);
    assert(!pearl_cdc_guard_start(10));reboot_armed=1;
    pearl_cdc_guard_stop();assert(regs[0]&1); /* acknowledged reset wins */
    reboot_armed=0;pearl_cdc_guard_stop();regs[0]=0;
    pearl_cdc_control_reset();uint64_t session=control.session;assert(session&&control.last_seq==0);
    unsigned bytes;const unsigned char *hello=pearl_cdc_control_reply(&bytes);
    assert(bytes&&strstr((const char *)hello,"default=android"));
    char frame[128];unsigned n=request(0,0,"HELLO",frame);
    assert(!pearl_cdc_control_request(frame,n)&&!control.last_seq);
    n=request(session,1,"STATUS",frame);frame[n-3]^=1;
    assert(pearl_cdc_control_request(frame,n)<0&&!control.last_seq&&!reboot_armed);
    n=request(session+1,1,"REBOOT",frame);assert(pearl_cdc_control_request(frame,n)<0&&!control.last_seq);
    n=request(session,2,"REBOOT",frame);assert(pearl_cdc_control_request(frame,n)<0&&!control.last_seq);
    n=request(session,1,"STATUS",frame);assert(!pearl_cdc_control_request(frame,n)&&control.last_seq==1);
    assert(strstr((char *)reply,"progress=0000000718000120"));
    assert(pearl_cdc_control_request(frame,n)<0&&control.last_seq==1); /* replay */
    n=request(session,2,"SCREENSHOT",frame);assert(!pearl_cdc_control_request(frame,n)&&!captures&&shot_state==1);
    n=request(session,3,"SHOTNEXT",frame);assert(!pearl_cdc_control_request(frame,n)&&strstr((char *)reply,"state=pending"));
    screenshot_poll();assert(captures==1&&shot_state==1&&!shot_worker);
    screenshot_poll();assert(captures==2&&shot_state==2&&shot_raw_bytes==252&&shot_crc==sxnu_control_crc32(shot_pixels,shot_bytes));
    n=request(session,4,"SHOTNEXT",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(reply_bytes<512&&strstr((char *)reply,"format=rgb888z")&&strstr((char *)reply,"width=84 height=1"));
    unsigned count;const unsigned char *block=pearl_cdc_control_shot_reply(0,&count);
    assert(block==shot_pixels&&count==shot_bytes);
    unsigned again;assert(pearl_cdc_control_shot_reply(0,&again)==block&&again==count); /* idempotent/aborted reads */
    assert(!pearl_cdc_control_shot_reply(0xffffffffU,&again)&&!again);
    unsigned char decoded[252];uLongf decoded_bytes=sizeof(decoded);
    assert(!uncompress(decoded,&decoded_bytes,block,count)&&decoded_bytes==252);
    for(unsigned i=0;i<252;++i)assert(decoded[i]==(unsigned char)i);
    n=request(session,5,"SCREENSHOT input4",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"state=args")&&!input_captures&&shot_state==2);
    n=request(session,6,"SCREENSHOT input2",frame);assert(!pearl_cdc_control_request(frame,n)&&shot_state==1);
    screenshot_poll();assert(input_captures==1&&shot_state==2);
    pearl_cdc_control_reset();session=control.session;
    n=request(session,1,"DEBUGGER",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"state=disabled")&&!pearl_cdc_control_take_debugger());
    kdp_available=1;
    n=request(session,2,"DEBUGGER",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"framing=kdpf")&&!pearl_cdc_control_take_debugger());
    n=request(session,3,"PING",frame);assert(!pearl_cdc_control_request(frame,n));
    pearl_cdc_control_reply_complete();assert(!pearl_cdc_control_take_debugger());
    n=request(session,4,"DEBUGGER",frame);assert(!pearl_cdc_control_request(frame,n));
    pearl_cdc_control_reply_complete();assert(pearl_cdc_control_take_debugger());
    pearl_cdc_control_reply_complete();assert(!pearl_cdc_control_take_debugger());
    n=request(session,5,"SYSCTL hw.memsize",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"bytes=8589934592 data=0000000002000000"));
    n=request(session,6,"DISPREGS",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"state=nodisplay"));
    n=request(session,7,"PANICDUMP info",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"state=nolog"));
    pstore_available=1;
    n=request(session,8,"PANICDUMP log 2 80",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"bytes=4 off=2 len=2 data=0304"));
    n=request(session,9,"PANICDUMP log ffffffffffffffff 1",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"state=eof"));
    display_available=1;
    n=request(session,10,"DISPREGS pace",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"swaps=18446744073709551615 gpu_waits=18446744073709551615"));
    assert(strstr((char *)reply,"vskip=18446744073709551615")&&reply_bytes<512);
    n=request(session,11,"DISPREGS blit",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"jobs=18446744073709551615 blit_ns=18446744073709551615"));
    assert(strstr((char *)reply,"slice_max_us=18446744073709551")&&reply_bytes<512);
    n=request(session,12,"DISPREGS unknown",frame);assert(!pearl_cdc_control_request(frame,n));
    assert(strstr((char *)reply,"state=args"));
    pearl_cdc_control_reset();session=control.session;
    n=request(session,1,"STATUS",frame);assert(!pearl_cdc_control_request(frame,n));
    n=request(session,2,"PING",frame);assert(!pearl_cdc_control_request(frame,n));
    n=request(session,3,"REBOOT",frame);assert(!pearl_cdc_control_request(frame,n)&&reboot_queued&&!reboot_armed&&!shutdowns);
    n=request(0,0,"HELLO",frame);assert(!pearl_cdc_control_request(frame,n));
    pearl_cdc_control_reply_complete();assert(!reboot_armed); /* different response cannot arm reset */
    pearl_cdc_control_reset();assert(control.session!=session&&!reboot_queued&&!reboot_armed);
    n=request(session,1,"REBOOT",frame);assert(pearl_cdc_control_request(frame,n)<0); /* old link session */
    n=request(control.session,1,"REBOOT",frame);assert(!pearl_cdc_control_request(frame,n));
    pearl_cdc_control_reply_complete();assert(reboot_armed==1&&!shutdowns);
    pearl_cdc_control_reply_complete();assert(reboot_armed==1); /* exactly one queued action */
    regs[0]=0x48; /* inherited IRQ/dual bits */
    if(!setjmp(reset_return))worker(NULL,0);
    assert(shutdowns==1&&reboot_armed==2);
    puts("PASS: strict CRC/session/sequence, malformed/replay rejection, no startup writes, EP0 ACK before reset, MTK watchdog before normal shutdown");
    return 0;
}
'''

class ControlTests(unittest.TestCase):
    def test_native_transactions_and_watchdog(self):
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_cdc_control.c').read_text()
        source='\n'.join(line for line in source.splitlines() if not line.startswith(('#include <libkern/','#include <pexpert/','#include <kern/','#include <IOKit/','#include <sys/')))
        source=source.replace('__asm__ volatile("dsb sy":::"memory");','__atomic_thread_fence(__ATOMIC_SEQ_CST);')
        with tempfile.TemporaryDirectory() as tmp:
            p=Path(tmp);(p/'control.c').write_text(HARNESS.replace('ACTUAL_SOURCE',source))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-g',
                '-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),
                str(p/'control.c'),'-lz','-o',str(p/'control')],check=True)
            subprocess.run([str(p/'control')],check=True,timeout=10,
                env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

    def test_host_codec(self):
        spec=importlib.util.spec_from_file_location('pearl_control',ROOT/'build/pearl-cdc-control.py')
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        import zlib
        body=b'SXNU1R 0000000000000042 00000001 REBOOT OK state=queued default=android'
        line=body+b' '+f'{zlib.crc32(body):08x}'.encode()+b'\n'
        self.assertEqual(module.decode(line)['default'],'android')
        self.assertEqual(module.decode(line)['session'],0x42)
        with self.assertRaises(ValueError):module.decode(line[:-3]+b'00\n')
        self.assertLessEqual(len(module.encode(0x42,1,'REBOOT')),128)

if __name__=='__main__':unittest.main()
