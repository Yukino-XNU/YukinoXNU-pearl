#!/usr/bin/env python3
"""Check that the real console mirror preserves tty writes, errors and uio state."""
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / 'out/pearl/console-mirror-tests'
SOURCE = ROOT / 'out/pearl/xnu/apfs-a7/source'
# The console hook was withdrawn from the active kernel after a8/a9 regression.
PATCH = ROOT / 'out/pearl/diagnostic-history/0013-a9-console-spawn.patch'


def function(source, name):
    match = re.search(r'^(?:static\s+)?(?:void|int|dev_t)\s+' + name + r'\([^;]*?\)\n\{', source, re.M)
    assert match, name
    at, depth = match.end(), 1
    while depth:
        if source[at] == '{': depth += 1
        elif source[at] == '}': depth -= 1
        at += 1
    return source[match.start():at]


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, 'TMPDIR': str(WORK)}
    for rel in ('bsd/dev/arm/cons.c', 'bsd/kern/kern_exec.c', 'bsd/vfs/vfs_syscalls.c'):
        p = WORK / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(SOURCE / rel, p)
    subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', str(PATCH)],
                   cwd=WORK, env=env, check=True)
    source = (WORK / 'bsd/dev/arm/cons.c').read_text()
    prelude = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int dev_t;
typedef long user_ssize_t;
#define __unused __attribute__((unused))
#define UIO_WRITE 1
#define UIO_READ 0
#define MIN(a,b) ((a)<(b)?(a):(b))
#define major(d) (d)
struct proc { char p_comm[32]; } caller;
typedef struct proc *proc_t;
#define PROC_NULL ((proc_t)0)
static bool process_missing;
static int mirror_enabled=1;
static int PE_parse_boot_argn(const char *name,void *out,int size){
    assert(!strcmp(name,"pearl-console-mirror") && size==(int)sizeof(int));
    *(int *)out=mirror_enabled;return mirror_enabled!=0;
}
static struct proc *current_proc(void){return process_missing ? NULL:&caller;}
struct tty { dev_t t_dev; } main_tty={2},other_tty={7};
struct tty *km_tty[1]={&main_tty},*constty;
struct uio { const char *data;size_t bytes,offset;int rw,fault; };
typedef struct uio *uio_t;
static bool allocation_failure;
static unsigned allocations,frees,writes,mirrors;
static int backend_error,seen_dev,seen_flag;
static size_t tty_bytes,mirror_bytes;
static char tty_data[4096],mirror_data[4096];
static int uio_rw(uio_t u){return u->rw;}
static user_ssize_t uio_resid(uio_t u){return (user_ssize_t)(u->bytes-u->offset);}
static uio_t uio_duplicate(uio_t u){
    if(allocation_failure)return NULL;
    uio_t p=malloc(sizeof(*p));assert(p);*p=*u;++allocations;return p;
}
static void uio_free(uio_t u){++frees;free(u);}
static int uiomove(void *out,int n,uio_t u){
    if(u->fault)return EFAULT;
    assert(n>=0 && (size_t)n<=u->bytes-u->offset);
    memcpy(out,u->data+u->offset,(size_t)n);u->offset+=(size_t)n;return 0;
}
extern void pearl_usb_console_write(const char *,int) __attribute__((weak));
static int tty_write(dev_t dev,struct uio *u,int flag){
    ++writes;seen_dev=dev;seen_flag=flag;
    if(u->fault)return EFAULT;
    tty_bytes=u->bytes-u->offset;assert(tty_bytes<=sizeof(tty_data));
    memcpy(tty_data,u->data+u->offset,tty_bytes);u->offset=u->bytes;return backend_error;
}
struct cdev {int (*d_write)(dev_t,struct uio *,int);} cdevsw[8];
'''
    callbacks = r'''
void pearl_usb_console_write(const char *p,int n){
    ++mirrors;assert(n>0 && mirror_bytes+(size_t)n<=sizeof(mirror_data));
    memcpy(mirror_data+mirror_bytes,p,(size_t)n);mirror_bytes+=(size_t)n;
}
static void reset(const char *name){
    strcpy(caller.p_comm,name);allocation_failure=false;backend_error=0;process_missing=false;
    tty_bytes=mirror_bytes=0;
}
int main(void){
    for(unsigned i=0;i<8;i++)cdevsw[i].d_write=tty_write;
    const char text[]="PearlVar: periodic start\n";
    reset("pearl-varstore");struct uio u={text,sizeof(text)-1,0,UIO_WRITE,0};
    assert(!cnwrite(0,&u,123) && u.offset==u.bytes && seen_dev==2 && seen_flag==123);
    assert(tty_bytes==sizeof(text)-1 && mirror_bytes==tty_bytes && !memcmp(tty_data,mirror_data,tty_bytes));
    reset("other-service");constty=&other_tty;backend_error=EIO;u=(struct uio){text,sizeof(text)-1,0,UIO_WRITE,0};
    unsigned before=allocations;assert(cnwrite(0,&u,9)==EIO && seen_dev==7 && seen_flag==9);
    assert(allocations==before && !mirror_bytes && tty_bytes==sizeof(text)-1);
    reset("pearl-varstore");allocation_failure=true;u=(struct uio){text,sizeof(text)-1,0,UIO_WRITE,0};
    assert(!cnwrite(0,&u,3) && !mirror_bytes && tty_bytes==sizeof(text)-1);
    reset("pearl-varstore");u=(struct uio){text,sizeof(text)-1,0,UIO_WRITE,1};
    assert(cnwrite(0,&u,3)==EFAULT && !u.offset && !mirror_bytes);
    char large[2048];memset(large,'x',sizeof(large));reset("pearl-varstore");
    u=(struct uio){large,sizeof(large),0,UIO_WRITE,0};
    assert(!cnwrite(0,&u,7) && tty_bytes==2048 && mirror_bytes==1024 && u.offset==2048);
    assert(!memcmp(tty_data,large,2048) && !memcmp(mirror_data,large,1024));
    reset("pearl-varstore");u=(struct uio){text,sizeof(text)-1,0,UIO_READ,0};before=allocations;
    assert(!cnwrite(0,&u,0) && allocations==before && !mirror_bytes);
    for(unsigned i=0;i<512;i++){
        reset("pearl-varstore");u=(struct uio){text,sizeof(text)-1,0,UIO_WRITE,0};
        unsigned old=mirrors;assert(!cnwrite(0,&u,0) && tty_bytes==sizeof(text)-1);
        if(i>300)assert(mirrors==old);
    }
    reset("pearl-varstore");mirror_enabled=0;u=(struct uio){text,sizeof(text)-1,0,UIO_WRITE,0};
    before=allocations;assert(!cnwrite(0,&u,0) && !mirror_bytes && allocations==before && tty_bytes==sizeof(text)-1);
    reset("pearl-varstore");mirror_enabled=1;process_missing=true;u=(struct uio){text,sizeof(text)-1,0,UIO_WRITE,0};
    before=allocations;assert(!cnwrite(0,&u,0) && !mirror_bytes && allocations==before && tty_bytes==sizeof(text)-1);
    assert(allocations==frees && writes==520);
    puts("PASS: production console mirror preserves full tty writes, redirection, flags/errors; fault/allocation and byte/report limits checked");
}
'''
    body = prelude + '\n'.join(function(source, n) for n in ('cndev', 'pearl_console_mirror', 'cnwrite')) + callbacks
    p, binary = WORK / 'mirror.c', WORK / 'mirror'
    p.write_text(body)
    subprocess.run(['/usr/bin/clang-23', '-std=c11', '-DYUKINO_EXPERIMENTAL_CLANG', '-O2',
                    '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    str(p), '-o', str(binary)], env=env, check=True)
    subprocess.run([str(binary)], env=env, check=True)


if __name__ == '__main__': main()
