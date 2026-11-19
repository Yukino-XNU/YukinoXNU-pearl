#!/usr/bin/env python3
"""Exercise the real RAMFS rename/sync operations, including concurrent swaps."""
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / 'out/pearl/ramfs-atomic-tests'
SOURCE = ROOT / 'devices/mediatek/xiaomi-pearl/xnu/source/bsd/miscfs/ramfs/ramfs.c'


def function(text, name):
    m = re.search(r'^static\s+(?:int|void|struct ramfs_dirent \*)\s*\n' + name + r'\([^;]*?\)\n\{', text, re.M)
    if not m: raise AssertionError('production function missing: ' + name)
    return text[m.start():text.index('\n}', m.end()) + 2]


PRELUDE = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
enum vtype { VREG, VDIR, VLNK };
struct ramfs_mount;
struct vnode;
struct ramfs_node {
    struct ramfs_mount *rn_mount; enum vtype rn_type; uint32_t rn_nlink;
    struct ramfs_node *rn_parent; uint32_t rn_nentries;
    TAILQ_HEAD(, ramfs_dirent) rn_entries;
    uint64_t rn_ino, rn_size; const char *data; bool rn_mapped_write;
};
struct ramfs_dirent { TAILQ_ENTRY(ramfs_dirent) rd_link; struct ramfs_node *rd_node; char *rd_name;uint32_t rd_namelen; };
struct ramfs_mount { pthread_mutex_t rm_lock;struct ramfs_node *rm_root; };
struct vnode { struct ramfs_node *node; };
typedef struct vnode *vnode_t;
struct componentname { char *cn_nameptr;unsigned cn_namelen,cn_hash; };
struct vnop_renamex_args { void *a_desc;vnode_t a_fdvp,a_fvp;struct componentname *a_fcnp;vnode_t a_tdvp,a_tvp;struct componentname *a_tcnp;void *a_vap;unsigned a_flags;void *a_context; };
struct vnop_rename_args { void *a_desc;vnode_t a_fdvp,a_fvp;struct componentname *a_fcnp;vnode_t a_tdvp,a_tvp;struct componentname *a_tcnp;void *a_context; };
struct vnop_ioctl_args { vnode_t a_vp;unsigned a_command; };
struct vnop_fsync_args { vnode_t a_vp; };
#define RAMFS_NODE(vp) ((vp)->node)
#define NULLVP NULL
#define RAMFS_MAX_NAME 255
#define VFS_RENAME_SWAP 2
#define VFS_RENAME_EXCL 4
#define VNODE_UPDATE_PARENT 1
#define VNODE_UPDATE_NAME 2
#define F_FULLFSYNC 51
#define F_BARRIERFSYNC 85
#define UBC_PUSHDIRTY 1
#define UBC_SYNC 2
#define Z_WAITOK 0
#define Z_ZERO 0
#define Z_NOFAIL 0
static unsigned live_entries;
static _Atomic unsigned identities;
#define kalloc_type(T,F) (live_entries++, calloc(1,sizeof(T)))
#define kalloc_data(N,F) malloc(N)
#define kfree_type(T,P) (live_entries--, free(P))
#define kfree_data(P,N) free(P)
static void lck_mtx_lock(pthread_mutex_t *p){assert(!pthread_mutex_lock(p));}
static void lck_mtx_unlock(pthread_mutex_t *p){assert(!pthread_mutex_unlock(p));}
static void ramfs_touch(struct ramfs_node *n,bool directory){assert(n);(void)directory;}
static void vnode_update_identity(vnode_t vp,vnode_t parent,const char *name,unsigned size,unsigned hash,unsigned flags){
    assert(vp && parent && name && size && flags==3);(void)hash;atomic_fetch_add(&identities,1);
}
static int sync_error;static unsigned syncs;
static uint64_t ubc_getsize(vnode_t vp){return vp->node->rn_size;}
static int ubc_msync(vnode_t vp,uint64_t start,uint64_t end,void *resid,int flags){
    assert(start==0 && end==vp->node->rn_size && resid==NULL && flags==3);syncs++;return sync_error;
}
'''

TEST = r'''
static struct ramfs_mount mount;
static struct ramfs_node root, left, right, a, b;
static struct vnode vl,vr,va,vb;
static struct componentname from={"new",3,0},to={"old",3,0};
static unsigned cases;
static void clear(struct ramfs_node *n){
    struct ramfs_dirent *de;
    while((de=TAILQ_FIRST(&n->rn_entries))){TAILQ_REMOVE(&n->rn_entries,de,rd_link);ramfs_dirent_free(de);}
}
static void node(struct ramfs_node *n,enum vtype type,uint64_t ino){
    memset(n,0,sizeof(*n));n->rn_mount=&mount;n->rn_type=type;n->rn_ino=ino;n->rn_nlink=type==VDIR ? 2:1;TAILQ_INIT(&n->rn_entries);
}
static void setup(enum vtype atype,enum vtype btype){
    clear(&left);clear(&right);assert(!live_entries);
    node(&root,VDIR,2);node(&left,VDIR,3);node(&right,VDIR,4);
    left.rn_parent=right.rn_parent=&root;mount.rm_root=&root;
    node(&a,atype,10);node(&b,btype,11);a.data="new bytes";b.data="original bytes";a.rn_size=900;b.rn_size=700;
    if(atype==VDIR){a.rn_parent=&left;left.rn_nlink++;}
    if(btype==VDIR){b.rn_parent=&right;right.rn_nlink++;}
    ramfs_dir_add(&left,ramfs_dirent_alloc("new",3),&a);
    ramfs_dir_add(&right,ramfs_dirent_alloc("old",3),&b);
    vl.node=&left;vr.node=&right;va.node=&a;vb.node=&b;atomic_store(&identities,0);
}
static int rename_flags(unsigned flags,vnode_t target){
    struct vnop_renamex_args op={.a_fdvp=&vl,.a_fvp=&va,.a_fcnp=&from,.a_tdvp=&vr,.a_tvp=target,.a_tcnp=&to,.a_flags=flags};
    return ramfs_renamex(&op);
}
static void unchanged(void){assert(ramfs_dir_find(&left,"new",3)->rd_node==&a && ramfs_dir_find(&right,"old",3)->rd_node==&b);cases++;}
static void *swapper(void *arg){
    (void)arg;
    for(unsigned i=0;i<3000;i++){
        lck_mtx_lock(&mount.rm_lock);
        struct vnode x={ramfs_dir_find(&left,"new",3)->rd_node},y={ramfs_dir_find(&right,"old",3)->rd_node};
        lck_mtx_unlock(&mount.rm_lock);
        struct vnop_renamex_args op={.a_fdvp=&vl,.a_fvp=&x,.a_fcnp=&from,.a_tdvp=&vr,.a_tvp=&y,.a_tcnp=&to,.a_flags=VFS_RENAME_SWAP};
        int e=ramfs_renamex(&op);assert(e==0 || e==ENOENT);
    }return NULL;
}
static void *reader(void *arg){
    (void)arg;
    for(unsigned i=0;i<20000;i++){
        lck_mtx_lock(&mount.rm_lock);
        struct ramfs_node *x=ramfs_dir_find(&left,"new",3)->rd_node,*y=ramfs_dir_find(&right,"old",3)->rd_node;
        assert(x!=y && ((x==&a && y==&b)||(x==&b && y==&a)));
        assert(left.rn_nentries==1 && right.rn_nentries==1);
        lck_mtx_unlock(&mount.rm_lock);
    }return NULL;
}
int main(void){
    TAILQ_INIT(&left.rn_entries);TAILQ_INIT(&right.rn_entries);assert(!pthread_mutex_init(&mount.rm_lock,NULL));
    setup(VREG,VREG);assert(!rename_flags(VFS_RENAME_SWAP,&vb));
    assert(ramfs_dir_find(&left,"new",3)->rd_node==&b && ramfs_dir_find(&right,"old",3)->rd_node==&a);
    assert(a.rn_ino==10 && b.rn_ino==11 && a.rn_nlink==1 && b.rn_nlink==1 && identities==2);
    assert(!strcmp(a.data,"new bytes") && !strcmp(b.data,"original bytes"));cases++;
    setup(VREG,VREG);assert(rename_flags(VFS_RENAME_EXCL,&vb)==EEXIST);unchanged();
    assert(rename_flags(6,&vb)==EINVAL);unchanged();
    assert(rename_flags(1,&vb)==ENOTSUP);unchanged();
    assert(rename_flags(VFS_RENAME_SWAP,&va)==ENOENT);unchanged();
    clear(&right);right.rn_nentries=0;assert(rename_flags(VFS_RENAME_SWAP,NULL)==ENOENT);cases++;
    setup(VREG,VREG);struct vnop_rename_args plain={.a_fdvp=&vl,.a_fvp=&va,.a_fcnp=&from,.a_tdvp=&vr,.a_tvp=&vb,.a_tcnp=&to};
    assert(!ramfs_rename(&plain) && left.rn_nentries==0 && right.rn_nentries==1 && b.rn_nlink==0);cases++;
    setup(VREG,VREG);clear(&right);right.rn_nentries=0;assert(!rename_flags(VFS_RENAME_EXCL,NULL));assert(!left.rn_nentries && right.rn_nentries==1);cases++;
    setup(VDIR,VDIR);a.rn_nentries=8;b.rn_nentries=5;
    assert(!rename_flags(VFS_RENAME_SWAP,&vb));assert(a.rn_parent==&right && b.rn_parent==&left && left.rn_nlink==3 && right.rn_nlink==3);cases++;
    setup(VDIR,VREG);assert(!rename_flags(VFS_RENAME_SWAP,&vb));assert(a.rn_parent==&right && left.rn_nlink==2 && right.rn_nlink==3);cases++;
    setup(VDIR,VREG);right.rn_parent=&a;assert(rename_flags(VFS_RENAME_SWAP,&vb)==EINVAL);unchanged();
    setup(VREG,VDIR);left.rn_parent=&b;assert(rename_flags(VFS_RENAME_SWAP,&vb)==EINVAL);unchanged();
    setup(VREG,VREG);ramfs_dir_find(&right,"old",3)->rd_node=&a;a.rn_nlink=2;
    assert(!rename_flags(VFS_RENAME_SWAP,&va) && identities==0 && a.rn_nlink==2);cases++;
    setup(VREG,VREG);pthread_t t[3];assert(!pthread_create(t,NULL,swapper,NULL));assert(!pthread_create(t+1,NULL,swapper,NULL));assert(!pthread_create(t+2,NULL,reader,NULL));
    for(unsigned i=0;i<3;i++)assert(!pthread_join(t[i],NULL));assert(a.rn_nlink==1 && b.rn_nlink==1);cases++;
    struct vnop_ioctl_args ctl={.a_vp=&va,.a_command=F_BARRIERFSYNC};syncs=0;sync_error=0;
    assert(!ramfs_ioctl(&ctl) && syncs==0);a.rn_mapped_write=true;
    assert(!ramfs_ioctl(&ctl) && syncs==1);ctl.a_command=F_FULLFSYNC;assert(!ramfs_ioctl(&ctl) && syncs==2);
    sync_error=EIO;assert(ramfs_ioctl(&ctl)==EIO);struct vnop_fsync_args fs={.a_vp=&va};assert(ramfs_fsync(&fs)==EIO);
    ctl.a_command=999;assert(ramfs_ioctl(&ctl)==ENOTTY);cases++;
    clear(&left);clear(&right);assert(!live_entries);assert(!pthread_mutex_destroy(&mount.rm_lock));
    printf("RAMFS production atomic/sync operations: %u cases plus concurrent swap/read passed\n",cases);return 0;
}
'''


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    source = SOURCE.read_text()
    names = ('ramfs_dirent_alloc', 'ramfs_dirent_free', 'ramfs_dir_find', 'ramfs_dir_add',
             'ramfs_dir_remove', 'ramfs_renamex', 'ramfs_rename', 'ramfs_flush', 'ramfs_fsync', 'ramfs_ioctl')
    text = PRELUDE + '\n'.join(function(source, name) for name in names) + TEST
    path = WORK / 'atomic.c'
    path.write_text(text)
    binary = WORK / 'atomic'
    environment = {**os.environ, 'TMPDIR': str(WORK)}
    subprocess.run(['/usr/bin/clang-23', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-pthread', str(path), '-o', str(binary)],
                   check=True, env=environment)
    subprocess.run([str(binary)], check=True, env=environment)


if __name__ == '__main__': main()
