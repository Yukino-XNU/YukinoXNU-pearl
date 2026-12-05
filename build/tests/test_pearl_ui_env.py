#!/usr/bin/env python3
"""Run the actual exec insertion block with present/missing library models."""
from pathlib import Path
import os,subprocess,tempfile,unittest
ROOT=Path(__file__).resolve().parents[2]
class UIEnvTests(unittest.TestCase):
    def test_optional_library_presence_before_insert(self):
        patch=(ROOT/'devices/mediatek/xiaomi-pearl/xnu/8796/0018-pearl-ui-env-trace.patch').read_text()
        added='\n'.join(x[1:] for x in patch.splitlines() if x.startswith('+') and not x.startswith('+++'))
        body=added[added.index('#if defined(YUKINO_EXPERIMENTAL_CLANG)'):]
        model=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <lk/pearl_dyld_policy.h>
#define YUKINO_EXPERIMENTAL_CLANG 1
#define EXECUTABLE_KEY "executable_path="
#define IMGPF_INTERPRET 1
#define VNODE_LOOKUP_NOFOLLOW 1
#define VREG 1
#define UIO_SYSSPACE 0
#define TRUE 1
#define CAST_USER_ADDR_T(p) ((uintptr_t)(p))
struct image {unsigned ip_flags;char *ip_strings,*ip_endargv,*ip_strendp;int ip_argspace,ip_envc;};
struct vnode {int type;};typedef struct vnode *vnode_t;
static struct vnode statusbar,poster,diagnostic;
static int probe_type,springboard_poster_type,requested,insertions,puts_count,checks,error_add;
static char setting[256];
static void *vfs_context_current(void){return NULL;}
static int vnode_lookup(const char *path,int flags,vnode_t *out,void *ctx){
 assert(flags==VNODE_LOOKUP_NOFOLLOW && !ctx);assert(!strncmp(path,"/usr/lib/pearl/",15));++checks;
 struct vnode *file=NULL;
 if(!strcmp(path,"/usr/lib/pearl/libpearl-statusbar.dylib"))file=&statusbar;
 else if(!strcmp(path,PEARL_POSTER_DIAGNOSTIC_LIBRARY))file=&poster;
 else if(!strcmp(path,PEARL_WALLPAPER_DIAGNOSTIC_LIBRARY))file=&diagnostic;
 assert(file);
 if(!file->type)return ENOENT;
 *out=file;
 return 0;
}
static int vnode_vtype(vnode_t v){assert(v==&statusbar||v==&poster||v==&diagnostic);return v->type;}
static void vnode_put(vnode_t v){assert(v==&statusbar||v==&poster||v==&diagnostic);++puts_count;}
static int PE_parse_boot_argn(const char *name,int *value,unsigned bytes){assert(!strcmp(name,"pearl-ui-inject")&&bytes==4);*value=requested;return 1;}
static int exec_add_user_string(struct image *imgp,uintptr_t p,int source,bool env){
 (void)imgp;assert(source==UIO_SYSSPACE&&env);++insertions;strcpy(setting,(const char *)p);return error_add;
}
static int quiet_log(const char *f,...){(void)f;return 0;}
#define printf quiet_log
static int run(struct image *imgp){int new_ptr_size=8,error=0;
ACTUAL
bad:return error;
}
#undef printf
static int check(const char *program,const char *env,int has_file,int type,int optin,int room){
 char strings[512],environment[512];strcpy(strings,EXECUTABLE_KEY);strcat(strings,program);strcpy(environment,env);
 struct image i={0,strings,environment,environment+strlen(environment)+1,room,0};
 int sb=!strcmp(program,"/System/Library/CoreServices/SpringBoard.app/SpringBoard");
 statusbar.type=sb&&has_file?type:0;
 poster.type=sb?springboard_poster_type:has_file?type:0;
 diagnostic.type=probe_type;
 requested=optin;insertions=puts_count=checks=0;setting[0]=0;
 int wallpaper=!strcmp(program,"/Applications/PosterBoard.app/PosterBoard")||
               !strcmp(program,"/Applications/PaperBoard.app/PaperBoard");
 int dual_room=sizeof("DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY ":" PEARL_WALLPAPER_DIAGNOSTIC_LIBRARY)+23;
 int primary=has_file&&type==VREG;
 int check_probe=(optin==1||optin==2)&&!*env&&((wallpaper&&primary&&room>=dual_room)||(sb&&optin==2&&!primary));
 int extra_file=sb?springboard_poster_type:probe_type;
 assert(!run(&i));assert(checks==1+check_probe&&puts_count==(!!has_file)+(check_probe&&extra_file));return insertions;
}
int main(void){
 assert(check("/System/Library/CoreServices/SpringBoard.app/SpringBoard","",0,VREG,1,2048)==0);
 assert(!setting[0]); /* live61 regression: no optional statusbar file */
 assert(check("/Applications/PosterBoard.app/PosterBoard","",1,VREG,1,2048)==1);
 assert(!strcmp(setting,"DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 assert(check("/Applications/PosterBoard.app/PosterBoard","",0,VREG,1,2048)==0);
 assert(check("/Applications/PosterBoard.app/PosterBoard","",1,2,1,2048)==0);
 assert(check("/Applications/PosterBoard.app/PosterBoard","",1,VREG,0,2048)==0);
 assert(check("/Applications/PosterBoard.app/PosterBoard","",1,VREG,1,0)==0);
 assert(check("/Applications/PosterBoard.app/PosterBoard","DYLD_INSERT_LIBRARIES=/existing.dylib",1,VREG,1,2048)==0);
 probe_type=2;
 assert(check("/Applications/PosterBoard.app/PosterBoard","",1,VREG,1,2048)==1);
 assert(!strcmp(setting,"DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 probe_type=VREG;
 assert(check("/Applications/PosterBoard.app/PosterBoard","",1,VREG,1,2048)==1);
 assert(!strcmp(setting,"DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY ":" PEARL_WALLPAPER_DIAGNOSTIC_LIBRARY));
 assert(check("/Applications/PaperBoard.app/PaperBoard","",1,VREG,1,2048)==1);
 assert(!strcmp(setting,"DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY ":" PEARL_WALLPAPER_DIAGNOSTIC_LIBRARY));
 assert(check("/usr/sbin/mediaserverd","",1,VREG,1,2048)==1);
 assert(!strcmp(setting,"DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 assert(check("/Applications/PosterBoard.app/PosterBoard","",1,VREG,1,
              sizeof("DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY)+23)==1);
 assert(!strcmp(setting,"DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 assert(check("/Applications/PosterBoard.app/PosterBoard","",0,VREG,1,2048)==0);
  const char *sb="/System/Library/CoreServices/SpringBoard.app/SpringBoard";
  assert(check(sb,"",0,VREG,1,2048)==0);
  assert(check(sb,"",0,VREG,2,2048)==0); /* The lsd diagnostic alone is insufficient. */
  springboard_poster_type=VREG;
  assert(check(sb,"",0,VREG,2,2048)==1);
  assert(!strcmp(setting,"DYLD_INSERT_LIBRARIES=" PEARL_POSTER_DIAGNOSTIC_LIBRARY));
 assert(check(sb,"",1,VREG,2,2048)==1);
 assert(!strcmp(setting,"DYLD_INSERT_LIBRARIES=/usr/lib/pearl/libpearl-statusbar.dylib"));
 assert(check(sb,"",0,VREG,0,2048)==0);
 assert(check(sb,"DYLD_INSERT_LIBRARIES=/existing.dylib",0,VREG,2,2048)==0);
 assert(check(sb,"",0,VREG,2,0)==0);
  springboard_poster_type=2;
  assert(check(sb,"",0,VREG,2,2048)==0);
  springboard_poster_type=0;
 assert(check(sb,"",0,VREG,2,2048)==0);
 assert(check(sb,"",0,VREG,3,2048)==0);
 puts("Exec UI insertion: exact optional wallpaper probe, missing/non-file safe, opt-in/bounds and supplied env preserved PASS");
}
'''
        with tempfile.TemporaryDirectory() as d:
            p=Path(d);(p/'env.c').write_text(model.replace('ACTUAL',body))
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=c11','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-fsanitize=address,undefined','-I'+str(ROOT/'application/include'),str(p/'env.c'),'-o',str(p/'env')],check=True)
            subprocess.run([str(p/'env')],check=True,timeout=15)
if __name__=='__main__':unittest.main()
