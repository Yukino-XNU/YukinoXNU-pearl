#!/usr/bin/env python3
"""Run the production APFS iobuf adapters with XNU's real write-count rules.

The adapters, buf_reset, vnode_startwrite/vnode_writedone and biodone's
counter guard are extracted unchanged. Allocation and synchronous device
I/O are modeled; this verifies host bookkeeping, not hardware timing.
An old-code mutant must reproduce the actual vnode_writedone panic.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[2]
ADAPTER = ROOT / 'devices/mediatek/xiaomi-pearl/xnu/source/bsd/miscfs/apfs/apfs_vfsops.c'
XNU = ROOT / 'out/xiaomi-pearl/xnu/linux/source/bsd'
WORK = ROOT / 'out/pearl/apfs-work/io-counter-check'


def function(source, name):
    match = re.search(r'^(?:static[ \t]+)?(?:int|void)[ \t]*\n' + re.escape(name)
                      + r'\([^;]*?\)\n\{', source, re.M)
    if match is None:
        raise AssertionError('missing production function: ' + name)
    return source[match.start():source.index('\n}', match.end()) + 2]


PRELUDE = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
typedef int64_t daddr64_t;
typedef char *caddr_t;
struct vnode { _Atomic int32_t v_numoutput; uint32_t v_flag; };
typedef struct vnode *vnode_t;
struct buf {
    vnode_t b_vp; int32_t b_flags; int b_error;
    daddr64_t blkno, lblkno; uint32_t count, resid; uintptr_t data;
};
typedef struct buf *buf_t;
#define SET(V,F) ((V)|=(F))
#define CLR(V,F) ((V)&=~(F))
#define ISSET(V,F) ((V)&(F))
static unsigned starts, ends, wakeups;
static int32_t OSAddAtomic(int32_t amount, _Atomic int32_t *value) {
    if(amount==1)starts++;else if(amount==-1)ends++;else assert(0);
    return atomic_fetch_add(value,amount)+amount;
}
static void vnode_lock_spin(vnode_t vp) { (void)vp; }
static void vnode_unlock(vnode_t vp) { (void)vp; }
static void wakeup(void *p) { (void)p; wakeups++; }
__attribute__((noreturn,format(printf,1,2)))
static void panic(const char *format,...) {
    va_list args;va_start(args,format);vfprintf(stderr,format,args);va_end(args);
    fputc('\n',stderr);exit(86);
}
'''

MODEL = r'''
static unsigned allocations,live,requests,completions,waits;
static unsigned fail_alloc_at,fail_io_at,short_at,count_change_at;
static vnode_t device;
static uint8_t disk[1024*1024],data[2*APFS_DATA_MAX+4096],out[sizeof(data)];
static buf_t buf_alloc(vnode_t vp) {
    allocations++;
    if(allocations==fail_alloc_at)return NULL;
    buf_t bp=calloc(1,sizeof(*bp));assert(bp);bp->b_vp=vp;live++;return bp;
}
static void buf_setblkno(buf_t bp,daddr64_t n){bp->blkno=n;}
static void buf_setlblkno(buf_t bp,daddr64_t n){bp->lblkno=n;}
static void buf_setcount(buf_t bp,uint32_t n){bp->count=n;}
static void buf_setdataptr(buf_t bp,uintptr_t p){bp->data=p;}
static uint32_t buf_count(buf_t bp){return bp->count;}
static uint32_t buf_resid(buf_t bp){return bp->resid;}
static void buf_biodone(buf_t bp) {
    assert(!(bp->b_flags&B_DONE));
    ACTUAL_COMPLETION_GUARD
    bp->b_flags|=B_DONE;completions++;
}
static int VNOP_STRATEGY(buf_t bp) {
    /* Pearl spec_strategy returns0; the driver completes errors in biodone. */
    requests++;assert(bp->b_vp==device && !(bp->b_flags&B_RAW));
    assert(bp->blkno==bp->lblkno && bp->blkno>=0 && bp->count<=APFS_DATA_MAX);
    uint64_t off=(uint64_t)bp->blkno*512;
    assert(off<=sizeof(disk) && bp->count<=sizeof(disk)-off);
    bp->resid=bp->count;
    if(requests==fail_io_at) {
        bp->b_error=EIO;bp->b_flags|=B_ERROR;
    } else {
        if(requests==count_change_at)bp->count-=512;
        bp->resid=requests==short_at ? 512:0;
        size_t n=bp->count-bp->resid;
        if(bp->b_flags&B_READ)memcpy((void *)bp->data,disk+off,n);
        else memcpy(disk+off,(const void *)bp->data,n);
    }
    buf_biodone(bp);return 0;
}
static int buf_biowait(buf_t bp) {
    assert(bp->b_flags&B_DONE);waits++;return bp->b_error;
}
static void buf_free(buf_t bp) {
    assert(bp->b_flags&B_DONE);assert(live);live--;free(bp);
}
'''

TESTS = r'''
static unsigned cases;
static void reset(vnode_t vp) {
    assert(live==0);device=vp;atomic_store(&vp->v_numoutput,0);vp->v_flag=0;
    starts=ends=wakeups=allocations=live=requests=completions=waits=0;
    fail_alloc_at=fail_io_at=short_at=count_change_at=0;
    memset(disk,0x5a,sizeof(disk));memset(out,0,sizeof(out));
    for(size_t i=0;i<sizeof(data);i++)data[i]=(uint8_t)(i*13+7);
}
static void settled(vnode_t vp,unsigned writes,unsigned ios) {
    assert(atomic_load(&vp->v_numoutput)==0 && !live);
    assert(starts==writes && ends==writes && requests==ios);
    assert(completions==ios && waits==ios);cases++;
}
int main(void) {
    struct vnode vp={0};
    struct apfs_devctx dc={.dc_devvp=&vp,.dc_devblock=512,
                          .dc_base=4096,.dc_size=sizeof(disk)-4096};
    reset(&vp);vp.v_flag=VBWAIT|VTHROTTLED;
    assert(apfs_dev_write(&dc,8192,data,4096)==0);
    assert(!memcmp(disk+dc.dc_base+8192,data,4096));
    assert(!vp.v_flag && wakeups==1);settled(&vp,1,1);

    reset(&vp);fail_io_at=1;
    assert(apfs_dev_write(&dc,0,data,4096)==EIO);settled(&vp,1,1);
    reset(&vp);short_at=1;
    assert(apfs_dev_write(&dc,0,data,4096)==EIO);settled(&vp,1,1);
    reset(&vp);count_change_at=1;
    assert(apfs_dev_write(&dc,0,data,4096)==EIO);settled(&vp,1,1);

    reset(&vp);assert(apfs_dev_write(&dc,4096,data,sizeof(data))==0);
    assert(!memcmp(disk+dc.dc_base+4096,data,sizeof(data)));settled(&vp,3,3);
    reset(&vp);fail_alloc_at=1;
    assert(apfs_dev_write(&dc,0,data,4096)==ENOMEM);settled(&vp,0,0);
    reset(&vp);fail_alloc_at=2;
    assert(apfs_dev_write(&dc,0,data,sizeof(data))==ENOMEM);
    assert(!memcmp(disk+dc.dc_base,data,APFS_DATA_MAX));settled(&vp,1,1);
    reset(&vp);fail_io_at=2;
    assert(apfs_dev_write(&dc,0,data,sizeof(data))==EIO);settled(&vp,2,2);

    reset(&vp);assert(apfs_dev_write(&dc,1,data,4096)==EINVAL);settled(&vp,0,0);
    reset(&vp);assert(apfs_dev_write(&dc,0,data,4097)==EINVAL);settled(&vp,0,0);
    reset(&vp);assert(apfs_dev_write(&dc,dc.dc_size,data,4096)==EINVAL);settled(&vp,0,0);
    reset(&vp);assert(apfs_dev_write(&dc,0,data,0)==0);settled(&vp,0,0);
    reset(&vp);struct apfs_devctx overflow=dc;overflow.dc_base=UINT64_MAX-511;
    assert(apfs_dev_write(&overflow,512,data,4096)==EINVAL);settled(&vp,0,0);

    reset(&vp);memcpy(disk+dc.dc_base+4096,data,sizeof(data));
    assert(apfs_dev_read_data(&dc,4096,out,sizeof(out))==0);
    assert(!memcmp(out,data,sizeof(out)));settled(&vp,0,3);
    reset(&vp);fail_io_at=1;
    assert(apfs_dev_read_data(&dc,0,out,4096)==EIO);settled(&vp,0,1);
    reset(&vp);short_at=1;
    assert(apfs_dev_read_data(&dc,0,out,4096)==EIO);settled(&vp,0,1);
    printf("PASS: %u actual APFS adapter cases; XNU write counts settle to zero\n",cases);
    return 0;
}
'''


def main():
    paths = [ADAPTER, XNU / 'vfs/vfs_subr.c', XNU / 'vfs/vfs_bio.c',
             XNU / 'sys/buf.h', XNU / 'sys/buf_internal.h', XNU / 'sys/vnode_internal.h']
    sources = {p: p.read_text() for p in paths}
    adapter, subr, bio = (sources[p] for p in paths[:3])
    structs = re.search(r'^struct apfs_devctx \{.*?^\};',adapter,re.M|re.S).group()
    data_max = re.search(r'^#define APFS_DATA_MAX.*$',adapter,re.M).group()
    guard = re.search(r'\tif \(!ISSET\(bp->b_flags, B_READ\) && !ISSET\(bp->b_flags, B_RAW\)\) \{.*?\n\t\}',
                      bio,re.S).group()
    flag_source = '\n'.join(sources[p] for p in paths[3:])
    flags = '\n'.join(re.search(r'^#define '+name+r'\b[^\n]*',flag_source,re.M).group()
                      for name in ('B_WRITE','B_READ','B_RAW','B_DONE','B_ERROR','B_INVAL',
                                   'B_ASYNC','B_NOCACHE','B_FUA','VBWAIT','VTHROTTLED'))
    write = function(adapter,'apfs_dev_write')
    read = function(adapter,'apfs_dev_read_data')
    count_functions = '\n'.join(function(subr,n) for n in ('vnode_startwrite','vnode_writedone'))
    prefix = PRELUDE + flags + '\n' + structs + '\n' + data_max + '\n'
    model = MODEL.replace('ACTUAL_COMPLETION_GUARD',guard)
    compiled = prefix+count_functions+'\n'+function(bio,'buf_reset')+'\n'+model+write+'\n'+read+'\n'+TESTS
    old_write, mutations = re.subn(r'^\s*vnode_startwrite\(dc->dc_devvp\);\n','',write,count=1,flags=re.M)
    if mutations != 1:
        raise AssertionError('write-start fix missing; no valid old-code mutant can be built')
    mutant = compiled.replace(write,old_write,1)
    WORK.mkdir(parents=True,exist_ok=True)
    compiler_tmp = WORK / 'compiler-tmp';compiler_tmp.mkdir(exist_ok=True)
    environment = dict(os.environ,TMPDIR=str(compiler_tmp),ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
                       UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    results = {}
    for name,text in (('production',compiled),('old-counter-mutant',mutant)):
        source = WORK / (name+'.c');source.write_text(text)
        executable = WORK / name
        command = ['cc','-std=c11','-O1','-g','-Wall','-Wextra','-Werror',
                   '-fsanitize=address,undefined','-fno-omit-frame-pointer',str(source),'-o',str(executable)]
        built = subprocess.run(command,cwd=ROOT,env=environment,capture_output=True,text=True,timeout=60)
        (WORK/(name+'-build.log')).write_text(built.stdout+built.stderr)
        if built.returncode:
            raise SystemExit(built.stdout+built.stderr)
        env = environment if name=='production' else dict(environment,ASAN_OPTIONS='detect_leaks=0:abort_on_error=1')
        run = subprocess.run([str(executable)],cwd=ROOT,env=env,capture_output=True,text=True,timeout=30)
        output = run.stdout+run.stderr
        (WORK/(name+'.log')).write_text(output)
        results[name] = {'exit':run.returncode,'output':output.strip()}
        if name=='production':
            assert run.returncode==0 and 'PASS: 16 actual APFS adapter cases' in output, output
        else:
            assert run.returncode==86 and 'vnode_writedone: numoutput < 0' in output, output
    report = {'passed':True,'sanitizers':'ASan+UBSan','cases':16,'negative_mutant_reproduced_panic':True,
              'model_scope':'synchronous device completion; production APFS adapters and XNU counter primitives/guard',
              'source_sha256':{str(p.relative_to(ROOT)):hashlib.sha256(sources[p].encode()).hexdigest() for p in paths},
              'results':results,'hardware_verified':False}
    (WORK/'verification.json').write_text(json.dumps(report,indent=2)+'\n')
    print(results['production']['output'])
    print('PASS: removing the production startwrite call reproduces vnode_writedone underflow')
    print('receipt:',WORK/'verification.json')


if __name__=='__main__':
    main()
