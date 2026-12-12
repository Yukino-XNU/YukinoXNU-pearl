#!/usr/bin/env python3
"""Exercise production discovery callbacks under a simulated device-open lock."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class BluetoothBridgeTest(unittest.TestCase):
    def test_open_is_immediate_and_socket_wait_is_bounded(self):
        source=(ROOT/'devices/mediatek/xiaomi-pearl/xnu_bluetooth_bridge.c').read_text()
        pieces=[]
        for start,end in [('static int authorized(', 'static errno_t domain_init('),
                          ('static errno_t ctl_setopt(', 'static errno_t ctl_getopt('),
                          ('static int dev_open(', 'static int dev_close(')]:
            pieces.append(source[source.index(start):source.index(end)])
        harness=r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#define __unused __attribute__((unused))
#define minor(d) ((unsigned)(d)&255)
typedef int errno_t;
typedef void *kern_ctl_ref;
struct proc;
static unsigned uid,ready,sleeps,become_ready,locked,pipe_ready;
static unsigned kauth_cred_get(void){return uid;}
static unsigned kauth_cred_getuid(unsigned c){return c;}
static int pearl_bluetooth_transport_ready(void){return ready;}
static int proc_selfpid(void){return 42;}
static int pearl_wifi_log(const char *f,...){(void)f;return 0;}
static void IOSleep(unsigned ms){
    assert(!locked&&ms==100);++sleeps;
    if(become_ready&&sleeps==become_ready){ready=1;pipe_ready=1;}
}
'''+''.join(pieces)+r'''
int main(void){
    uid=501;locked=1;
    assert(!dev_open(0,0,0,0)&&!sleeps&&!ready);
    uid=0;assert(!dev_open(0,0,0,0)&&!sleeps);
    uid=502;assert(dev_open(0,0,0,0)==EPERM&&!sleeps);
    locked=0;assert(wait_ready()==EPERM&&!sleeps);
    uid=501;become_ready=3;assert(!wait_ready()&&sleeps==3);
    ready=pipe_ready=0;become_ready=sleeps=0;
    assert(wait_ready()==ETIMEDOUT&&sleeps==900);
    uint32_t spec[]={1024,63,63};
    assert(!ctl_setopt(0,0,0,0x800c5414,spec,sizeof(spec)));
    assert(ctl_setopt(0,0,0,0x800c5414,spec,8)==EINVAL);
    assert(ctl_setopt(0,0,0,0x800c5414,0,sizeof(spec))==EINVAL);
    spec[1]=64;assert(ctl_setopt(0,0,0,0x800c5414,spec,sizeof(spec))==EINVAL);
    assert(ctl_setopt(0,0,0,0x800c5411,spec,sizeof(spec))==ENOPROTOOPT);
}
'''
        with tempfile.TemporaryDirectory() as folder:
            code=Path(folder)/'bridge.c';binary=Path(folder)/'bridge'
            code.write_text(harness)
            subprocess.run([os.environ.get('CC','clang'),'-std=c11','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined','-g',str(code),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True)

if __name__=='__main__':unittest.main()
