#!/usr/bin/env python3
"""Exercise the actual exact-code poster metadata repair before launchd."""
from pathlib import Path
import os,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class WallpaperModeTests(unittest.TestCase):
    def test_exact_program_identity_and_metadata_only(self):
        s=(ROOT/'application/gpu/pearl_gpu_install.c').read_text();a=s.index('static void repair_wallpaper_executable_modes(');b=s.index('\n}\n',a)+3
        model=r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#define FREAD 1
#define O_NOFOLLOW 2
#define VREG 1
#define MNT_ROOTFS 1
#define MNT_WAIT 1
struct mount {int flags;};typedef struct mount *mount_t;
struct node {struct mount m;unsigned uid,gid,mode;uint64_t bytes;int type;};typedef struct node *vnode_t;
typedef void *vfs_context_t;
struct vnode_attr {unsigned va_uid,va_mode,want,support;off_t va_data_size;};
#define BIT_va_uid 1
#define BIT_va_mode 2
#define BIT_va_data_size 4
#define VATTR_INIT(p) memset((p),0,sizeof(*(p)))
#define VATTR_WANTED(p,f) ((p)->want|=BIT_##f)
#define VATTR_SET(p,f,v) ((p)->want|=BIT_##f,(p)->f=(v))
#define VATTR_IS_SUPPORTED(p,f) ((p)->support&BIT_##f)
static struct node n[2];static unsigned support,sets,hashes,closes;static int open_error,hash_error,bad_hash,set_error;
static void *vfs_context_current(void){return NULL;}
static int vnode_open(const char *p,int flags,int mode,int options,vnode_t *v,void *c){
 assert(flags==(FREAD|O_NOFOLLOW)&&!mode&&!options&&!c);
 unsigned i=strstr(p,"PosterBoard")?0:1;
 assert(!strcmp(p,i?"/Applications/PaperBoard.app/PaperBoard":"/Applications/PosterBoard.app/PosterBoard"));
 if(open_error)return open_error;*v=&n[i];return 0;
}
static int vnode_vtype(vnode_t v){return v->type;}
static mount_t vnode_mount(vnode_t v){return &v->m;}
static int vfs_flags(mount_t m){return m->flags;}
static int vnode_getattr(vnode_t v,struct vnode_attr *a,void *c){assert(!c);a->va_uid=v->uid;a->va_mode=v->mode;a->va_data_size=v->bytes;a->support=support;return 0;}
static int vnode_setattr(vnode_t v,struct vnode_attr *a,void *c){assert(!c && a->want==BIT_va_mode && a->va_mode==0755);if(set_error)return set_error;v->mode=a->va_mode;++sets;return 0;}
static int VNOP_FSYNC(vnode_t v,int wait,void *c){(void)v;assert(wait==MNT_WAIT&&!c);return 0;}
static int vnode_close(vnode_t v,int flags,void *c){(void)v;assert(flags==(FREAD|O_NOFOLLOW)&&!c);++closes;return 0;}
static int pearl_sha256_file(vnode_t v,uint64_t bytes,unsigned char out[32]){
 const unsigned char digests[2][32]={
 {0x64,0x46,0x56,0xcf,0x6f,0x6d,0xa0,0x7d,0xc8,0xa4,0x2b,0x49,0xf9,0x5b,0x18,0x8a,0xa1,0x97,0x3a,0x7d,0x5a,0x1f,0xd1,0x2f,0x5c,0x1e,0x8d,0x40,0xce,0xa3,0x15,0xbe},
 {0xd1,0xda,0xcb,0x55,0xf0,0xc8,0xa8,0x81,0x01,0x1c,0xcf,0xf8,0x5c,0xce,0x00,0x36,0xe5,0x81,0xf9,0xc0,0xfd,0xa8,0x1d,0x59,0xcc,0x58,0x0f,0x45,0xbe,0xc9,0x36,0x05}};
 assert(bytes==v->bytes);++hashes;if(hash_error)return hash_error;memcpy(out,digests[v==&n[1]],32);if(bad_hash)out[0]^=1;return 0;
}
static int quiet_log(const char *f,...){(void)f;return 0;}
#define printf quiet_log
ACTUAL
#undef printf
static void setup(void){n[0]=(struct node){{1},0,80,0777,119520,1};n[1]=(struct node){{1},0,80,0775,110432,1};support=7;sets=hashes=closes=0;open_error=hash_error=bad_hash=set_error=0;}
int main(void){
 setup();repair_wallpaper_executable_modes();assert(sets==2&&hashes==2&&closes==2);
 for(unsigned i=0;i<2;++i)assert(n[i].mode==0755&&n[i].uid==0&&n[i].gid==80);
 sets=hashes=0;repair_wallpaper_executable_modes();assert(!sets&&!hashes);
 setup();bad_hash=1;repair_wallpaper_executable_modes();assert(!sets&&hashes==2&&n[0].mode==0777);
 setup();n[0].uid=n[1].uid=501;repair_wallpaper_executable_modes();assert(!sets&&!hashes);
 setup();n[0].m.flags=n[1].m.flags=0;repair_wallpaper_executable_modes();assert(!sets&&!hashes);
 setup();n[0].type=n[1].type=2;repair_wallpaper_executable_modes();assert(!sets&&!hashes);
 setup();++n[0].bytes;++n[1].bytes;repair_wallpaper_executable_modes();assert(!sets&&!hashes);
 setup();support=3;repair_wallpaper_executable_modes();assert(!sets&&!hashes);
 setup();open_error=ELOOP;repair_wallpaper_executable_modes();assert(!sets&&!hashes&&!closes);
 setup();hash_error=EIO;repair_wallpaper_executable_modes();assert(!sets&&closes==2);
 setup();set_error=EIO;repair_wallpaper_executable_modes();assert(!sets&&n[0].mode==0777);
 puts("Poster mode repair: exact bytes/hash/root/owner only, mode-only setter, preserved gid/data, denied unknown files and idempotent boots PASS");
}
'''
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'mode.c').write_text(model.replace('ACTUAL',s[a:b]))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-fsanitize=address,undefined',str(p/'mode.c'),'-o',str(p/'mode')],check=True)
            subprocess.run([str(p/'mode')],check=True,timeout=15)
if __name__=='__main__':unittest.main()
