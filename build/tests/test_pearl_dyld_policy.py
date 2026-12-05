"""Test the actual scoped dyld query adapter with VFS and copy fault models."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]

class DyldPolicyTests(unittest.TestCase):
    def test_query_preserves_code_authorization_and_denies_other_callers(self):
        patch=(ROOT/'devices/mediatek/xiaomi-pearl/xnu/8796/0019-pearl-dyld-query.patch').read_text()
        self.assertFalse([line for line in patch.splitlines() if line.startswith('-') and not line.startswith('---')])
        added='\n'.join(line[1:] for line in patch.splitlines() if line.startswith('+') and not line.startswith('+++'))
        body=added[added.index('static int pearl_dyld_query('):added.index('static const struct mac_policy_ops pearl_dyld_ops')]
        model=r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <lk/pearl_dyld_policy.h>
#define ENOPOLICY 103
#define CS_VALID 1U
#define CS_PLATFORM_BINARY 0x04000000U
#define MNT_ROOTFS 1U
#define VREG 1
typedef uintptr_t user_addr_t;
struct mount {unsigned flags;};typedef struct mount *mount_t;
struct vnode {struct mount *mount;const char *path;unsigned uid,mode,type,support;int path_error,attr_error;};
typedef struct vnode *vnode_t;
struct proc {vnode_t p_textvp;unsigned csflags;};
struct vnode_attr {unsigned va_uid,va_mode,want,support;};
#define BIT_va_uid 1U
#define BIT_va_mode 2U
#define VATTR_INIT(p) memset((p),0,sizeof(*(p)))
#define VATTR_WANTED(p,n) ((p)->want|=BIT_##n)
#define VATTR_IS_SUPPORTED(p,n) ((p)->support&BIT_##n)
static int ios=1,enabled=1,input_fault,output_fault,copies;
static int yukino_ios_enabled(void){return ios;}
static int PE_parse_boot_argn(const char *n,void *out,size_t bytes){assert(!strcmp(n,"pearl-ui-inject")&&bytes==4);*(int*)out=enabled;return 1;}
static int copyin(user_addr_t src,void *out,size_t bytes){assert(bytes==16);if(input_fault)return EFAULT;memcpy(out,(void*)src,bytes);return 0;}
static int copyout(const void *src,user_addr_t out,size_t bytes){assert(bytes==8);++copies;if(output_fault)return EFAULT;memcpy((void*)out,src,bytes);return 0;}
static int vn_getpath(vnode_t v,char *path,int *n){if(v->path_error)return EIO;assert(*n>(int)strlen(v->path));strcpy(path,v->path);return 0;}
static uint64_t proc_getcsflags(struct proc *p){return p->csflags;}
static mount_t vnode_mount(vnode_t v){return v->mount;}
static unsigned vfs_flags(mount_t m){return m->flags;}
static unsigned vnode_vtype(vnode_t v){return v->type;}
static void *vfs_context_current(void){return NULL;}
static int vnode_getattr(vnode_t v,struct vnode_attr *a,void *ctx){(void)ctx;assert(a->want==3);a->va_uid=v->uid;a->va_mode=v->mode;a->support=v->support;return v->attr_error;}
static int quiet_log(const char *f,...){(void)f;return 0;}
#define printf quiet_log
ACTUAL
#undef printf
static uint64_t flags;
static int query(struct proc *p,unsigned input,int call){
 struct {uint64_t input,output_address;} args={input,(uintptr_t)&flags};
 flags=UINT64_C(0xaabbccdd);return pearl_dyld_query(p,call,(uintptr_t)&args);
}
int main(void){
 assert(pearl_dyld_insert_contains("DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY,PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 assert(pearl_dyld_insert_contains("DYLD_INSERT_LIBRARIES=/usr/lib/a.dylib:" PEARL_POSTER_DIAGNOSTIC_LIBRARY ":/usr/lib/b.dylib",PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 assert(!pearl_dyld_insert_contains("DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY "-extra",PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 assert(!pearl_dyld_insert_contains("DYLD_INSERT_LIBRARIES=/usr/lib/pearl/libpearl-wallpaper-h20.dylib",PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 assert(!pearl_dyld_insert_contains(NULL,PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 const char *paths[]={"/usr/sbin/mediaserverd","/Applications/PosterBoard.app/PosterBoard","/Applications/PaperBoard.app/PaperBoard","/System/Library/CoreServices/SpringBoard.app/SpringBoard"};
 struct mount m={MNT_ROOTFS};struct vnode v={&m,paths[0],0,0755,VREG,3,0,0};struct proc p={&v,CS_VALID|CS_PLATFORM_BINARY};
 for(unsigned i=0;i<4;++i){
  v.path=paths[i];p.csflags=CS_VALID|CS_PLATFORM_BINARY;
  assert(!query(&p,0,90)&&flags==0x42);assert(!query(&p,2,90)&&flags==0x42);
   p.csflags=0x22000301; /* live60: valid code without platform identity */
   assert(!(p.csflags&CS_PLATFORM_BINARY));assert(!query(&p,0,90)&&flags==0x42);
   p.csflags=CS_VALID;assert(!query(&p,2,90)&&flags==0x42);
   enabled=2;assert(!query(&p,0,90)&&flags==0x42&&p.csflags==CS_VALID);
   assert(!query(&p,4,90)&&!flags);enabled=1;
 }
 unsigned prior=p.csflags;
 enabled=0;assert(!query(&p,0,90)&&!flags);
 enabled=3;assert(!query(&p,0,90)&&!flags);enabled=1;
 ios=0;assert(!query(&p,0,90)&&!flags);ios=1;
 for(unsigned f=0;f<8;++f){p.csflags=f;assert(!query(&p,0,90)&&flags==((f&CS_VALID)?0x42:0));}
 p.csflags=CS_PLATFORM_BINARY;assert(!query(&p,0,90)&&!flags);p.csflags=prior;
 m.flags=0;assert(!query(&p,0,90)&&!flags);m.flags=MNT_ROOTFS;
 v.mount=NULL;assert(!query(&p,0,90)&&!flags);v.mount=&m;
 v.uid=501;assert(!query(&p,0,90)&&!flags);v.uid=0;
 v.mode=0775;assert(!query(&p,0,90)&&!flags);v.mode=0755;
 v.mode=0757;assert(!query(&p,0,90)&&!flags);v.mode=0755;
 v.support=1;assert(!query(&p,0,90)&&!flags);v.support=3;
 v.support=2;assert(!query(&p,0,90)&&!flags);v.support=3;
 v.type=2;assert(!query(&p,0,90)&&!flags);v.type=VREG;
 v.attr_error=EIO;assert(!query(&p,0,90)&&!flags);v.attr_error=0;
 v.path_error=EIO;assert(!query(&p,0,90)&&!flags);v.path_error=0;
 v.path="/usr/sbin/mediaserverd-extra";assert(!query(&p,0,90)&&!flags);
 v.path="/usr/sbin/unrelated";assert(!query(&p,0,90)&&!flags);
 v.path=paths[0];assert(!query(&p,4,90)&&!flags);assert(!query(&p,6,90)&&!flags);
 assert(query(&p,8,90)==EINVAL&&flags==UINT64_C(0xaabbccdd));
 int before=copies;assert(query(&p,0,91)==ENOPOLICY&&copies==before);
 input_fault=1;assert(query(&p,0,90)==EFAULT&&copies==before);input_fault=0;
 output_fault=1;assert(query(&p,0,90)==EFAULT&&flags==UINT64_C(0xaabbccdd));output_fault=0;
 p.p_textvp=NULL;assert(!query(&p,0,90)&&!flags);assert(!query(NULL,0,90)&&!flags);
 assert(p.csflags==prior);
 puts("Scoped dyld query: valid non-platform whitelist, invalid/encrypted callers, root attributes, ABI/copy faults, only 0x42, code flags unchanged PASS");
}
'''
        directory=ROOT/'out/tests/pearl-dyld';directory.mkdir(parents=True,exist_ok=True)
        with tempfile.TemporaryDirectory(dir=directory) as temporary:
            p=Path(temporary);(p/'policy.c').write_text(model.replace('ACTUAL',body))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),
                            str(p/'policy.c'),'-o',str(p/'policy')],check=True)
            subprocess.run([str(p/'policy')],check=True,timeout=15)

if __name__=='__main__':unittest.main()
