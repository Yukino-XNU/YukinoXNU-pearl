#!/usr/bin/env python3
"""Original system-app restoration: real deployment, verification and policy."""
from pathlib import Path
import copy
import hashlib
import importlib.util
import json
import os
import plistlib
import subprocess
import stat
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
if os.environ.get('TMPDIR'):
    requested_temp = Path(os.environ['TMPDIR']).resolve()
    if not requested_temp.is_dir():
        raise RuntimeError('requested test TMPDIR does not exist: '+str(requested_temp))
    # Python otherwise silently falls back to /tmp if the requested path is
    # unavailable, hiding that the caller's explicit work directory was lost.
    tempfile.tempdir = str(requested_temp)

CRYPTO_STUB = r'''
#pragma once
#include <openssl/evp.h>
#include <stdint.h>
typedef EVP_MD_CTX *CC_SHA256_CTX;
typedef uint32_t CC_LONG;
static void CC_SHA256_Init(CC_SHA256_CTX *c){*c=EVP_MD_CTX_new();EVP_DigestInit_ex(*c,EVP_sha256(),NULL);}
static void CC_SHA256_Update(CC_SHA256_CTX *c,const void *data,CC_LONG n){EVP_DigestUpdate(*c,data,n);}
static void CC_SHA256_Final(unsigned char out[32],CC_SHA256_CTX *c){EVP_DigestFinal_ex(*c,out,NULL);EVP_MD_CTX_free(*c);}
static void CC_SHA256(const void *data,CC_LONG n,unsigned char out[32]){CC_SHA256_CTX c;CC_SHA256_Init(&c);CC_SHA256_Update(&c,data,n);CC_SHA256_Final(out,&c);}
'''


class SystemAppTests(unittest.TestCase):
    def test_root_job_is_opt_in_and_preserves_restore_failure(self):
        spec = importlib.util.spec_from_file_location('gpu_prepare_system_apps', ROOT / 'build/prepare-pearl-gpu-test.py')
        module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
        body = module.MAIN[module.MAIN.index('int main(void)'):]
        body = body.replace('int main(void)', 'static int original_root_main(void)', 1)
        fixture = r'''
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
typedef int io_service_t;
#define MACH_PORT_NULL 0
static int console,restore_calls,restore_result,metal_calls,app_calls;
static int fixture_open(const char *p,int flags,...){(void)p;(void)flags;return -1;}
#define open fixture_open
static int getpid(void){return 123;}
static void alarm(unsigned n){(void)n;}
static int close(int fd){(void)fd;return 0;}
static void sleep(unsigned n){(void)n;}
static void say(const char *format,...){(void)format;}
static int prepare_memory_limit(void){return 0;}
int pearl_check_sensors(void){return 0;}
int pearl_install_metal(void){metal_calls++;return 0;}
int pearl_install_app(void){app_calls++;return 0;}
int pearl_restore_system_apps(void){restore_calls++;return restore_result;}
static const char *IOServiceMatching(const char *name){return name;}
static io_service_t IOServiceGetMatchingService(int port,const char *name){(void)port;(void)name;return 1;}
static void IOObjectRelease(io_service_t service){(void)service;}
BODY
int main(void){
 assert(original_root_main()==0 && metal_calls==1 && app_calls==1);
#ifdef PEARL_RESTORE_SYSTEM_APPS
 assert(restore_calls==1);restore_result=-1;
 assert(original_root_main()==128 && restore_calls==2 && app_calls==2);
#else
 assert(restore_calls==0);restore_result=-1;
 assert(original_root_main()==0 && restore_calls==0 && app_calls==2);
#endif
}
'''.replace('BODY', body)
        with tempfile.TemporaryDirectory(prefix='pearl-system-app-root-') as folder:
            p = Path(folder); (p / 'main.c').write_text(fixture)
            for flag in [False, True]:
                command = [os.environ.get('HOST_CC', 'cc'), '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror']
                if flag: command.append('-DPEARL_RESTORE_SYSTEM_APPS=1')
                binary = p / ('enabled' if flag else 'legacy')
                subprocess.run(command + [str(p / 'main.c'), '-o', str(binary)], check=True)
                subprocess.run([str(binary)], check=True, timeout=5)

    def test_actual_posix_verification_and_registration_policy(self):
        source = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <CommonCrypto/CommonDigest.h>
static void file(const char *name,const void *data,size_t bytes,mode_t mode) {
    int fd=open(name,O_WRONLY|O_CREAT|O_TRUNC,mode);assert(fd>=0);
    assert(write(fd,data,bytes)==(ssize_t)bytes);assert(!fchmod(fd,mode));assert(!close(fd));
}
static int swap_name;
static ssize_t fixture_read(int fd,void *data,size_t bytes) {
    ssize_t got=read(fd,data,bytes);
    if(swap_name && got>0) {
        swap_name=0;assert(!rename("Info.plist","Info.old"));
        file("Info.plist","changed",7,0644);
    }
    return got;
}
#define read fixture_read
#include "validation.h"
#undef read
#include "policy.h"
int main(void) {
    char why[192]={0};unsigned char hash[32];
    assert(pearl_sa_original_stage_path("/private/var/staged_system_apps/Fixture.app"));
    assert(!pearl_sa_original_stage_path("/private/var/staged_system_apps_other/Fixture.app"));
    const char data[]="authored original source fixture";
    CC_SHA256(data,sizeof data,hash);
    int directory=open(".",O_RDONLY|O_DIRECTORY);assert(directory>=0);
    file("Info.plist",data,sizeof data,0644);file("Executable",data,sizeof data,0755);
    int fd=pearl_sa_file(directory,"Info.plist",getuid(),sizeof data,hash,0,why,sizeof why);
    assert(fd>=0);char copied[sizeof data];assert(read(fd,copied,sizeof copied)==sizeof copied);
    assert(!memcmp(copied,data,sizeof data));close(fd);
    fd=pearl_sa_file(directory,"Executable",getuid(),sizeof data,hash,1,why,sizeof why);assert(fd>=0);close(fd);
    unsigned char wrong[32];memcpy(wrong,hash,32);wrong[0]^=1;
    assert(pearl_sa_file(directory,"Info.plist",getuid(),sizeof data,wrong,0,why,sizeof why)<0);
    assert(pearl_sa_file(directory,"Info.plist",getuid(),sizeof data+1,hash,0,why,sizeof why)<0);
    assert(pearl_sa_file(directory,"Info.plist",getuid()+1,sizeof data,hash,0,why,sizeof why)<0);
    assert(pearl_sa_file(directory,"../Info.plist",getuid(),sizeof data,hash,0,why,sizeof why)<0);
    assert(!symlink("Info.plist","Info.link"));
    assert(pearl_sa_file(directory,"Info.link",getuid(),sizeof data,hash,0,why,sizeof why)<0);
    assert(!mkfifo("Info.fifo",0600));
    assert(pearl_sa_file(directory,"Info.fifo",getuid(),sizeof data,hash,0,why,sizeof why)<0);
    assert(!chmod("Executable",0644));
    assert(pearl_sa_file(directory,"Executable",getuid(),sizeof data,hash,1,why,sizeof why)<0);
    assert(!chmod("Info.plist",0666));
    assert(pearl_sa_file(directory,"Info.plist",getuid(),sizeof data,hash,0,why,sizeof why)<0);
    assert(!chmod("Info.plist",0644));
    /* The descriptor still names the good old bytes; LS would open the new
     * path. The final directory-entry identity check must reject that race. */
    swap_name=1;
    assert(pearl_sa_file(directory,"Info.plist",getuid(),sizeof data,hash,0,why,sizeof why)<0);
    assert(!mkdir("Bundle.app",0755));
    fd=pearl_sa_directory(directory,"Bundle.app",getuid(),why,sizeof why);assert(fd>=0);close(fd);
    assert(pearl_sa_directory(directory,"Bundle.app",getuid()+1,why,sizeof why)<0);
    assert(!symlink("Bundle.app","Bundle.link"));
    assert(pearl_sa_directory(directory,"Bundle.link",getuid(),why,sizeof why)<0);
    assert(pearl_sa_directory(directory,"..",getuid(),why,sizeof why)<0);
    assert(!chmod("Bundle.app",0777));
    assert(pearl_sa_directory(directory,"Bundle.app",getuid(),why,sizeof why)<0);
    assert(pearl_sa_action(0,0,0,0,0,0)==PEARL_SA_REGISTER); /* no proxy */
    assert(pearl_sa_action(1,1,1,1,0,1)==PEARL_SA_PRESERVE); /* complete existing app */
    assert(pearl_sa_action(1,1,1,1,0,0)==PEARL_SA_UNKNOWN); /* corrupted existing record is not silently replaced */
    assert(pearl_sa_action(1,1,0,1,0,1)==PEARL_SA_REGISTER); /* confirmed uninstalled */
    assert(pearl_sa_action(1,1,1,1,1,1)==PEARL_SA_REGISTER); /* placeholder */
    assert(pearl_sa_action(1,0,0,1,1,0)==PEARL_SA_REGISTER); /* placeholder alone is confirmed */
    assert(pearl_sa_action(1,0,0,0,0,1)==PEARL_SA_UNKNOWN); /* unknown state cannot overwrite a record */
    assert(pearl_sa_action(1,1,1,0,0,1)==PEARL_SA_UNKNOWN);
    assert(pearl_sa_action(1,0,0,1,0,1)==PEARL_SA_UNKNOWN);
    close(directory);puts("SystemApps real file ownership/hash/identity checks and conservative state policy PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix='pearl-system-app-test-') as folder:
            p = Path(folder)
            (p / 'CommonCrypto').mkdir()
            (p / 'CommonCrypto/CommonDigest.h').write_text(r'''
#pragma once
#include <openssl/evp.h>
#include <stdint.h>
typedef EVP_MD_CTX *CC_SHA256_CTX;
typedef uint32_t CC_LONG;
static void CC_SHA256_Init(CC_SHA256_CTX *c){*c=EVP_MD_CTX_new();EVP_DigestInit_ex(*c,EVP_sha256(),NULL);}
static void CC_SHA256_Update(CC_SHA256_CTX *c,const void *data,CC_LONG n){EVP_DigestUpdate(*c,data,n);}
static void CC_SHA256_Final(unsigned char out[32],CC_SHA256_CTX *c){EVP_DigestFinal_ex(*c,out,NULL);EVP_MD_CTX_free(*c);}
static void CC_SHA256(const void *data,CC_LONG n,unsigned char out[32]){CC_SHA256_CTX c;CC_SHA256_Init(&c);CC_SHA256_Update(&c,data,n);CC_SHA256_Final(out,&c);}
''')
            (p / 'test.c').write_text(source)
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=gnu11', '-O2', '-g',
                '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                '-I' + str(p), '-I' + str(ROOT / 'build/pearl-system-apps'),
                str(p / 'test.c'), '-lcrypto', '-o', str(p / 'test')], check=True)
            subprocess.run([str(p / 'test')], cwd=p, check=True, timeout=20)

    def test_mobile_original_stage_owner_and_actual_absolute_directory(self):
        spec = importlib.util.spec_from_file_location('apfs_system_app_assembly', ROOT / 'build/prepare-ios-root-apfs.py')
        assembly = importlib.util.module_from_spec(spec); spec.loader.exec_module(assembly)
        app_rows = [
            ('MobileCal.app', stat.S_IFDIR | 0o755),
            ('MobileCal.app/Info.plist', stat.S_IFREG | 0o644),
            ('MobileCal.app/MobileCal', stat.S_IFREG | 0o755),
            ('MobileCal.app/PlugIns', stat.S_IFDIR | 0o755),
            ('MobileCal.app/PlugIns/Widget.appex', stat.S_IFDIR | 0o755),
            ('MobileCal.app/PlugIns/Widget.appex/Info.plist', stat.S_IFREG | 0o644),
            ('MobileCal.app/PlugIns/Widget.appex/Widget', stat.S_IFREG | 0o755),
        ]
        nodes = {'Applications': {'path': 'Applications', 'mode': stat.S_IFDIR | 0o775, 'uid': 0, 'gid': 80}}
        for path, mode in app_rows:
            source = {'mode': mode, 'uid': 501, 'gid': 501, 'origin_role': 'OS',
                      'origin_path': 'private/var/staged_system_apps/'+path,
                      'sha256': 'pinned fixture bytes', 'source_file': 'immutable original',
                      'xattrs': [{'name': 'fixture', 'source': 'original attribute'}]}
            for prefix in ('Applications/', 'private/var/staged_system_apps/',
                           'usr/share/pearl/original-staged-system-apps/'):
                name = prefix+path
                nodes[name] = {**source, 'path': name}
        original = copy.deepcopy(nodes)
        overlay = assembly.normalize_deployed_system_apps(nodes, ['MobileCal.app'])
        self.assertEqual(overlay['root_owned_staged_bundles'], ['MobileCal.app'])
        self.assertEqual(overlay['deployed_entries'], len(app_rows))
        for path, before in original.items():
            if path.startswith('Applications/'):
                self.assertEqual(nodes[path], {**before, 'uid': 0, 'gid': 0})
            elif path != 'Applications':
                self.assertEqual(nodes[path], before)
        applied_metadata = ['assert(!chmod("Applications",%#o));' % stat.S_IMODE(nodes['Applications']['mode'])]
        for path, _ in app_rows:
            row = nodes['Applications/'+path]
            applied_metadata.append('own("Applications/%s",%d);assert(!chmod("Applications/%s",%#o));' %
                                    (path, row['uid'], path, stat.S_IMODE(row['mode'])))
        registrar = (ROOT / 'build/pearl-system-apps/register.m').read_text()
        start = registrar.index('static int absolute_directory(')
        absolute_directory = registrar[start:registrar.index('\n}', start) + 2]
        source = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <CommonCrypto/CommonDigest.h>

struct owner_record {dev_t device;ino_t inode;uid_t owner;};
static struct owner_record owners[64];
static unsigned owner_count;
static char root_path[2048],info_path[2048],old_info_path[2048];
static const char data[]="pinned original stage source bytes";
static int replace_info;

/* Override only ownership; keep real type/mode, dev/inode, timestamps, size
 * and pathname/descriptor operations. No host chown or global policy bypass. */
static void own(const char *path,uid_t owner) {
    struct stat st;assert(!lstat(path,&st));
    for(unsigned i=0;i<owner_count;i++)if(owners[i].device==st.st_dev && owners[i].inode==st.st_ino) {
        owners[i].owner=owner;return;
    }
    assert(owner_count<sizeof(owners)/sizeof(owners[0]));
    owners[owner_count++]=(struct owner_record){st.st_dev,st.st_ino,owner};
}
static void virtual_owner(struct stat *st) {
    st->st_uid=st->st_gid=0;
    for(unsigned i=0;i<owner_count;i++)if(owners[i].device==st->st_dev && owners[i].inode==st->st_ino) {
        st->st_uid=st->st_gid=owners[i].owner;return;
    }
}
static int fixture_fstat(int fd,struct stat *st) {
    int result=fstat(fd,st);if(!result)virtual_owner(st);return result;
}
static int fixture_fstatat(int dir,const char *name,struct stat *st,int flags) {
    int result=fstatat(dir,name,st,flags);if(!result)virtual_owner(st);return result;
}
static void file(const char *path,mode_t mode) {
    int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC,mode);assert(fd>=0);
    assert(write(fd,data,sizeof(data))==(ssize_t)sizeof(data));
    assert(!fchmod(fd,mode));assert(!close(fd));
}
static ssize_t fixture_read(int fd,void *buffer,size_t size) {
    ssize_t count=read(fd,buffer,size);
    if(replace_info && count>0) {
        replace_info=0;
        assert(!rename(info_path,old_info_path));
        file(info_path,0644);own(info_path,501);
    }
    return count;
}
static int fixture_open(const char *path,int flags) {
    assert(!(flags&O_CREAT));
    return open(!strcmp(path,"/") ? root_path:path,flags);
}
static size_t fixture_strlcpy(char *dest,const char *src,size_t size) {
    size_t n=strlen(src);
    if(size){size_t copied=n<size-1 ? n:size-1;memcpy(dest,src,copied);dest[copied]=0;}
    return n;
}
#define fstat fixture_fstat
#define fstatat fixture_fstatat
#define read fixture_read
#include "validation.h"
#define open fixture_open
#define strlcpy fixture_strlcpy
ABSOLUTE_DIRECTORY
#undef open
#undef read
#undef fstat
#undef fstatat

static void directory(const char *path) {assert(!mkdir(path,0755));}
static int verified_file(int dir,const char *name,uid_t owner,
                         const unsigned char hash[32],int executable) {
    char why[192]={0};int fd=pearl_sa_file(dir,name,owner,sizeof(data),hash,executable,why,sizeof(why));
    if(fd>=0)close(fd);
    return fd;
}
int main(void) {
    assert(getcwd(root_path,sizeof(root_path)));
    directory("private");directory("private/var");
    directory("private/var/staged_system_apps");
    directory("private/var/staged_system_apps/MobileCal.app");
    directory("private/var/staged_system_apps/MobileCal.app/PlugIns");
    directory("private/var/staged_system_apps/MobileCal.app/PlugIns/Widget.appex");
    directory("private/var/staged_system_apps_alias");
    directory("private/var/other");
    file("private/var/staged_system_apps/MobileCal.app/Info.plist",0644);
    file("private/var/staged_system_apps/MobileCal.app/MobileCal",0755);
    file("private/var/staged_system_apps/MobileCal.app/PlugIns/Widget.appex/Info.plist",0644);
    file("private/var/staged_system_apps/MobileCal.app/PlugIns/Widget.appex/Widget",0755);
    const char *stage="private/var/staged_system_apps";
    const char *bundle="private/var/staged_system_apps/MobileCal.app";
    const char *info="private/var/staged_system_apps/MobileCal.app/Info.plist";
    const char *exe="private/var/staged_system_apps/MobileCal.app/MobileCal";
    const char *plugin="private/var/staged_system_apps/MobileCal.app/PlugIns/Widget.appex";
    for(const char **p=(const char *[]){stage,bundle,info,exe,
        "private/var/staged_system_apps/MobileCal.app/PlugIns",plugin,
        "private/var/staged_system_apps/MobileCal.app/PlugIns/Widget.appex/Info.plist",
        "private/var/staged_system_apps/MobileCal.app/PlugIns/Widget.appex/Widget",NULL};*p;p++)own(*p,501);
    char why[192]={0};unsigned char hash[32],bad[32];CC_SHA256(data,sizeof(data),hash);
    memcpy(bad,hash,sizeof(bad));bad[0]^=1;
    assert(pearl_sa_original_stage_path("/private/var/staged_system_apps"));
    assert(pearl_sa_original_stage_path("/private/var/staged_system_apps/MobileCal.app"));
    assert(!pearl_sa_original_stage_path(NULL));
    assert(!pearl_sa_original_stage_path("/private/var/staged_system_apps_alias"));
    assert(!pearl_sa_original_stage_path("//private/var/staged_system_apps"));
    assert(!pearl_sa_original_stage_path("private/var/staged_system_apps"));

    int fd=absolute_directory("/private/var/staged_system_apps/MobileCal.app",why,sizeof(why));
    assert(fd>=0);
    assert(verified_file(fd,"Info.plist",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,0)>=0);
    assert(verified_file(fd,"MobileCal",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,1)>=0);
    assert(verified_file(fd,"Info.plist",0,hash,0)<0); /* strict root requirement persists */
    assert(verified_file(fd,"Info.plist",PEARL_SA_ORIGINAL_STAGE_OWNER,bad,0)<0);
    assert(verified_file(fd,"../Info.plist",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,0)<0);
    own(info,502);assert(verified_file(fd,"Info.plist",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,0)<0);
    own(info,501);assert(!chmod(info,0666));
    assert(verified_file(fd,"Info.plist",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,0)<0);
    assert(!chmod(info,0644));assert(!chmod(exe,0644));
    assert(verified_file(fd,"MobileCal",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,1)<0);
    assert(!chmod(exe,0755));
    assert(!symlink("Info.plist","private/var/staged_system_apps/MobileCal.app/Info.link"));
    assert(verified_file(fd,"Info.link",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,0)<0);
    strcpy(info_path,info);strcpy(old_info_path,"private/var/staged_system_apps/MobileCal.app/Info.old");
    replace_info=1;
    assert(verified_file(fd,"Info.plist",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,0)<0);
    close(fd);

    fd=absolute_directory("/private/var/staged_system_apps/MobileCal.app/PlugIns/Widget.appex",why,sizeof(why));
    assert(fd>=0 && verified_file(fd,"Widget",PEARL_SA_ORIGINAL_STAGE_OWNER,hash,1)>=0);close(fd);
    own(stage,0); /* policy permits the captured original layout and root-owned originals */
    fd=absolute_directory("/private/var/staged_system_apps/MobileCal.app",why,sizeof(why));assert(fd>=0);close(fd);
    own(stage,502);assert(absolute_directory("/private/var/staged_system_apps/MobileCal.app",why,sizeof(why))<0);
    own(stage,501);own(bundle,502);
    assert(absolute_directory("/private/var/staged_system_apps/MobileCal.app",why,sizeof(why))<0);
    own(bundle,501);assert(!chmod(bundle,0777));
    assert(absolute_directory("/private/var/staged_system_apps/MobileCal.app",why,sizeof(why))<0);
    assert(!chmod(bundle,0755));
    own(root_path,501);assert(absolute_directory("/private/var/staged_system_apps/MobileCal.app",why,sizeof(why))<0);
    own(root_path,0);own("private",501);
    assert(absolute_directory("/private/var/staged_system_apps/MobileCal.app",why,sizeof(why))<0);
    own("private",0);own("private/var",501);
    assert(absolute_directory("/private/var/staged_system_apps/MobileCal.app",why,sizeof(why))<0);
    own("private/var",0);own("private/var/other",501);
    assert(absolute_directory("/private/var/other",why,sizeof(why))<0);
    own("private/var/staged_system_apps_alias",501);
    assert(absolute_directory("/private/var/staged_system_apps_alias",why,sizeof(why))<0);
    assert(absolute_directory("/private/var/staged_system_apps/../other",why,sizeof(why))<0);
    assert(!symlink("MobileCal.app","private/var/staged_system_apps/Bundle.link"));
    assert(absolute_directory("/private/var/staged_system_apps/Bundle.link",why,sizeof(why))<0);

    /* The exact a1 combination is rejected: stock /Applications is0775,
     * and a staged original copied there still has mobile's UID501. Feed
     * the assembly overlay into the real POSIX verifier to prove both
     * metadata changes are needed without weakening directory policy. */
    directory("Applications");assert(!chmod("Applications",0775));
    directory("Applications/MobileCal.app");
    directory("Applications/MobileCal.app/PlugIns");
    directory("Applications/MobileCal.app/PlugIns/Widget.appex");
    file("Applications/MobileCal.app/Info.plist",0644);
    file("Applications/MobileCal.app/MobileCal",0755);
    file("Applications/MobileCal.app/PlugIns/Widget.appex/Info.plist",0644);
    file("Applications/MobileCal.app/PlugIns/Widget.appex/Widget",0755);
    for(const char **p=(const char *[]){"Applications/MobileCal.app",
        "Applications/MobileCal.app/Info.plist","Applications/MobileCal.app/MobileCal",
        "Applications/MobileCal.app/PlugIns","Applications/MobileCal.app/PlugIns/Widget.appex",
        "Applications/MobileCal.app/PlugIns/Widget.appex/Info.plist",
        "Applications/MobileCal.app/PlugIns/Widget.appex/Widget",NULL};*p;p++)own(*p,501);
    assert(absolute_directory("/Applications/MobileCal.app",why,sizeof(why))<0);
    assert(strstr(why,"directory Applications "));
    assert(!chmod("Applications",0755));
    assert(absolute_directory("/Applications/MobileCal.app",why,sizeof(why))<0);
    assert(strstr(why,"uid=501"));
    APPLY_DEPLOYED_METADATA
    fd=absolute_directory("/Applications/MobileCal.app",why,sizeof(why));assert(fd>=0);
    assert(verified_file(fd,"Info.plist",0,hash,0)>=0);
    assert(verified_file(fd,"MobileCal",0,hash,1)>=0);
    assert(verified_file(fd,"Info.plist",0,bad,0)<0);
    assert(verified_file(fd,"Info.plist",501,hash,0)<0);
    close(fd);
    fd=absolute_directory("/Applications/MobileCal.app/PlugIns/Widget.appex",why,sizeof(why));
    assert(fd>=0 && verified_file(fd,"Widget",0,hash,1)>=0);close(fd);
    directory("Applications/PearlGPUTest.app");
    fd=absolute_directory("/Applications/PearlGPUTest.app",why,sizeof(why));assert(fd>=0);close(fd);
    directory("Applications/Unselected.app");own("Applications/Unselected.app",501);
    assert(absolute_directory("/Applications/Unselected.app",why,sizeof(why))<0);
    assert(!chmod("Applications",0775));
    assert(absolute_directory("/Applications/MobileCal.app",why,sizeof(why))<0);
    assert(!chmod("Applications",0755));
    assert(!symlink("MobileCal.app","Applications/Bundle.link"));
    assert(absolute_directory("/Applications/Bundle.link",why,sizeof(why))<0);
    fd=absolute_directory("/",why,sizeof(why));assert(fd>=0);close(fd);
    puts("SystemApps UID501 stage/root strict/source identity and actual absolute_directory PASS");
}
'''.replace('ABSOLUTE_DIRECTORY', absolute_directory).replace('APPLY_DEPLOYED_METADATA', '\n'.join(applied_metadata))
        with tempfile.TemporaryDirectory(prefix='pearl-system-app-owner-') as folder:
            p = Path(folder)
            (p / 'CommonCrypto').mkdir()
            (p / 'CommonCrypto/CommonDigest.h').write_text(r'''
#pragma once
#include <openssl/evp.h>
#include <stdint.h>
typedef EVP_MD_CTX *CC_SHA256_CTX;
typedef uint32_t CC_LONG;
static void CC_SHA256_Init(CC_SHA256_CTX *c){*c=EVP_MD_CTX_new();EVP_DigestInit_ex(*c,EVP_sha256(),NULL);}
static void CC_SHA256_Update(CC_SHA256_CTX *c,const void *data,CC_LONG n){EVP_DigestUpdate(*c,data,n);}
static void CC_SHA256_Final(unsigned char out[32],CC_SHA256_CTX *c){EVP_DigestFinal_ex(*c,out,NULL);EVP_MD_CTX_free(*c);}
static void CC_SHA256(const void *data,CC_LONG n,unsigned char out[32]){CC_SHA256_CTX c;CC_SHA256_Init(&c);CC_SHA256_Update(&c,data,n);CC_SHA256_Final(out,&c);}
''')
            (p / 'test.c').write_text(source)
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=gnu11', '-O2', '-g',
                '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                '-I' + str(p), '-I' + str(ROOT / 'build/pearl-system-apps'),
                str(p / 'test.c'), '-lcrypto', '-o', str(p / 'test')], check=True)
            result = subprocess.run([str(p / 'test')], cwd=p, timeout=20,
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('actual absolute_directory PASS', result.stdout)

    def test_pinned_manifest_generation_and_conflicts(self):
        spec = importlib.util.spec_from_file_location('system_app_prepare', ROOT / 'build/pearl-system-apps/prepare.py')
        module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
        with tempfile.TemporaryDirectory(prefix='pearl-system-app-plan-') as folder:
            p = Path(folder); module.ROOT = p
            fixture_sources = p / 'build/pearl-system-apps'
            fixture_sources.mkdir(parents=True)
            for actual in (ROOT / 'build/pearl-system-apps').iterdir():
                if actual.suffix in ('.m', '.h', '.py'):
                    (fixture_sources / actual.name).write_bytes(actual.read_bytes())
            (p / 'ipsw').mkdir(); pin = {'version': module.VERSION, 'build': module.BUILD}
            (p / 'ipsw/source.json').write_text(json.dumps(pin))
            info_dir = p / 'out/pearl/userland-audit/source-info'; info_dir.mkdir(parents=True)
            rows = []
            for name in sorted(module.NAMES):
                identifier = 'com.apple.fixture.' + name
                info = plistlib.dumps({'CFBundleIdentifier': identifier, 'CFBundleExecutable': name})
                file = info_dir / (name + '.plist'); file.write_bytes(info)
                rows.append({'name': name + '.app', 'id': identifier, 'executable': name,
                    'source_info_plist': str(file.relative_to(p)), 'source_info_sha256': hashlib.sha256(info).hexdigest(),
                    'executable_bytes': 100, 'executable_sha256': '11' * 32,
                    'executable_magic': 'cffaedfe', 'cpu': 0x100000c, 'subtype': 0,
                    'encrypted_text': False, 'code_directories': [{'bad_code_slots': 0}], 'plugins': [],
                    'files': 2, 'bytes': len(info) + 100})
            inventory = p / 'inventory.json'
            document = {'firmware': pin, 'os_sha256_verified': True, 'staged_apps': rows}
            inventory.write_text(json.dumps(document)); specs = module.load_specs(inventory)
            self.assertEqual(len(specs), 32)
            text = module.header(specs)
            self.assertIn('#define PEARL_SYSTEM_APPS_COUNT 32', text)
            self.assertEqual(sum(s['files'] for s in specs), 64)
            self.assertEqual(specs[0]['bytes'], rows[0]['bytes'])
            record = module.prepare(inventory, p / 'prepared', p / 'missing-sdk', False)
            self.assertEqual(record['deployment_path'], '/Applications/<original>.app')
            self.assertEqual(record['total_package_files'], 64)
            self.assertEqual(record['total_package_bytes'], sum(r['bytes'] for r in rows))
            self.assertFalse(record['original_packages_modified'])
            self.assertFalse(record['user_data_moved'])
            for mutation in ['version', 'missing-app', 'encrypted', 'unverified-signature', 'bad-info', 'missing-plugin-inventory', 'unsafe-executable', 'missing-tree-inventory', 'too-few-files', 'too-few-bytes', 'tree-overflow']:
                altered = json.loads(json.dumps(document))
                if mutation == 'version': altered['firmware']['version'] = '17.0'
                if mutation == 'missing-app': altered['staged_apps'].pop()
                if mutation == 'encrypted': altered['staged_apps'][0]['encrypted_text'] = True
                if mutation == 'unverified-signature': altered['staged_apps'][0]['code_directories'][0]['bad_code_slots'] = 1
                if mutation == 'bad-info': altered['staged_apps'][0]['source_info_sha256'] = '00' * 32
                if mutation == 'missing-plugin-inventory': del altered['staged_apps'][0]['plugins']
                if mutation == 'unsafe-executable': altered['staged_apps'][0]['executable'] = '../payload'
                if mutation == 'missing-tree-inventory': del altered['staged_apps'][0]['files']
                if mutation == 'too-few-files': altered['staged_apps'][0]['files'] = 1
                if mutation == 'too-few-bytes': altered['staged_apps'][0]['bytes'] = 10
                if mutation == 'tree-overflow': altered['staged_apps'][0]['bytes'] = 1 << 40
                inventory.write_text(json.dumps(altered))
                with self.subTest(mutation=mutation), self.assertRaises(ValueError): module.load_specs(inventory)

    def test_actual_full_package_deployment_and_failure_preservation(self):
        source = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <CommonCrypto/CommonDigest.h>

/* Only virtualize ownership and injected syscall failures. All descriptors,
 * directory traversal, byte copies, symlinks, fsync and atomic collision
 * handling run on the actual host filesystem, without requiring host root. */
struct ownership {dev_t device;ino_t inode;uid_t uid;gid_t gid;};
static struct ownership owners[8192];
static unsigned owner_count,chown_calls;
static int low_space,space_overflow,write_failure,sync_failure,short_writes,swap_info;
static dev_t info_device,apps_device;
static ino_t info_inode,apps_inode;
static const char original[]="original signed payload, Info and plugin fixture bytes";
static const char resource[]="all original localized and signature resources";
static const char sentinel[]="existing installed app, user container or unknown stage";
static uint64_t expected_bytes;

static void assign(const struct stat *st,uid_t uid,gid_t gid) {
    for(unsigned i=0;i<owner_count;i++)if(owners[i].device==st->st_dev && owners[i].inode==st->st_ino) {
        owners[i].uid=uid;owners[i].gid=gid;return;
    }
    assert(owner_count<sizeof(owners)/sizeof(owners[0]));
    owners[owner_count++]=(struct ownership){st->st_dev,st->st_ino,uid,gid};
}
static void own(const char *path,uid_t uid,gid_t gid) {
    struct stat st;assert(!lstat(path,&st));assign(&st,uid,gid);
}
static void virtual_owner(struct stat *st) {
    st->st_uid=st->st_gid=0;
    for(unsigned i=0;i<owner_count;i++)if(owners[i].device==st->st_dev && owners[i].inode==st->st_ino) {
        st->st_uid=owners[i].uid;st->st_gid=owners[i].gid;return;
    }
}
static int fixture_fstat(int fd,struct stat *st) {int r=fstat(fd,st);if(!r)virtual_owner(st);return r;}
static int fixture_fstatat(int fd,const char *name,struct stat *st,int flags) {
    int r=fstatat(fd,name,st,flags);if(!r)virtual_owner(st);return r;
}
static int fixture_fchown(int fd,uid_t uid,gid_t gid) {
    assert(uid==0 && gid==0);struct stat st;assert(!fstat(fd,&st));assign(&st,uid,gid);chown_calls++;return 0;
}
static int fixture_fchownat(int fd,const char *name,uid_t uid,gid_t gid,int flags) {
    assert(uid==0 && gid==0 && flags==AT_SYMLINK_NOFOLLOW);
    struct stat st;assert(!fstatat(fd,name,&st,flags));assert(S_ISLNK(st.st_mode));
    assign(&st,uid,gid);chown_calls++;return 0;
}
static int fixture_statvfs(int fd,struct statvfs *volume) {
    if(!low_space && !space_overflow)return fstatvfs(fd,volume);
    memset(volume,0,sizeof(*volume));volume->f_bsize=volume->f_frsize=4096;
    volume->f_bavail=space_overflow ? (fsblkcnt_t)UINT64_MAX:8;return 0;
}
static void file(const char *path,const char *data,size_t bytes,mode_t mode) {
    int fd=open(path,O_WRONLY|O_CREAT|O_TRUNC,mode);assert(fd>=0);
    assert(write(fd,data,bytes)==(ssize_t)bytes);assert(!fchmod(fd,mode));assert(!close(fd));
}
static ssize_t fixture_read(int fd,void *data,size_t size) {
    ssize_t n=read(fd,data,size);
    struct stat st;assert(!fstat(fd,&st));
    if(swap_info && n>0 && st.st_dev==info_device && st.st_ino==info_inode) {
        swap_info=0;assert(!rename("Source.app/Info.plist","Source.app/Info.original"));
        file("Source.app/Info.plist",resource,sizeof(resource),0644);own("Source.app/Info.plist",501,501);
    }
    return n;
}
static ssize_t fixture_write(int fd,const void *data,size_t size) {
    if(write_failure){write_failure=0;errno=EIO;return -1;}
    if(short_writes && size>7)size=7;
    return write(fd,data,size);
}
static int fixture_fsync(int fd) {
    struct stat st;assert(!fstat(fd,&st));
    if(sync_failure==1 || (sync_failure==2 && st.st_dev==apps_device && st.st_ino==apps_inode)) {
        sync_failure=0;errno=EIO;return -1;
    }
    return fsync(fd);
}
#define fstat fixture_fstat
#define fstatat fixture_fstatat
#define fchown fixture_fchown
#define fchownat fixture_fchownat
#define fstatvfs fixture_statvfs
#define read fixture_read
#define write fixture_write
#define fsync fixture_fsync
#include "deployment.h"
#include "policy.h"
#undef fstat
#undef fstatat
#undef fchown
#undef fchownat
#undef fstatvfs
#undef read
#undef write
#undef fsync

static void directory(const char *path) {assert(!mkdir(path,0755));}
static void source_file(const char *path,const char *data,size_t bytes,mode_t mode) {
    file(path,data,bytes,mode);own(path,501,501);expected_bytes+=bytes;
}
static int descriptor(const char *path) {int fd=open(path,O_RDONLY|O_DIRECTORY|O_NOFOLLOW);assert(fd>=0);return fd;}
static void unchanged(const char *path,const char *data,size_t bytes) {
    int fd=open(path,O_RDONLY|O_NOFOLLOW);assert(fd>=0);char buffer[256];assert(bytes<=sizeof(buffer));
    assert(read(fd,buffer,sizeof(buffer))==(ssize_t)bytes);assert(!memcmp(buffer,data,bytes));close(fd);
}
static void no_current_stage(void) {
    DIR *stream=opendir("Applications");assert(stream);unsigned old=0;
    for(struct dirent *e;(e=readdir(stream));)if(!strncmp(e->d_name,".pearl-system-apps-",19)) {
        assert(!strcmp(e->d_name,".pearl-system-apps-old"));old++;
    }
    closedir(stream);assert(old==1);
}
static void no_final(void) {
    struct stat st;assert(lstat("Applications/Fixture.app",&st) && errno==ENOENT);no_current_stage();
}
static void preserved(void) {
    unchanged("Data/container",sentinel,sizeof(sentinel));
    unchanged("Applications/Existing.app/Info.plist",sentinel,sizeof(sentinel));
    unchanged("Applications/.pearl-system-apps-old/unknown",sentinel,sizeof(sentinel));
    unchanged("external",sentinel,sizeof(sentinel));
    unchanged("Source.app/Fixture",original,sizeof(original));
    unchanged("Source.app/PlugIns/Widget.appex/Widget",original,sizeof(original));
    unchanged("Source.app/Extensions/Shortcut.appex/Shortcut",original,sizeof(original));
    unchanged("Source.app/Assets.car",resource,sizeof(resource));
    struct stat st;assert(!fixture_fstatat(AT_FDCWD,"Source.app",&st,AT_SYMLINK_NOFOLLOW));
    assert(st.st_uid==501 && st.st_gid==501 && (st.st_mode&0777)==0755);
}
static int pins(int bundle,uid_t owner) {
    unsigned char hash[32];CC_SHA256(original,sizeof(original),hash);
    char why[192]={0};int fd=pearl_sa_file(bundle,"Info.plist",owner,sizeof(original),hash,0,why,sizeof(why));
    if(fd<0)return 0;
    close(fd);
    fd=pearl_sa_file(bundle,"Fixture",owner,sizeof(original),hash,1,why,sizeof(why));
    if(fd<0)return 0;
    close(fd);
    int plugins=pearl_sa_directory(bundle,"PlugIns",owner,why,sizeof(why));if(plugins<0)return 0;
    int widget=pearl_sa_directory(plugins,"Widget.appex",owner,why,sizeof(why));close(plugins);if(widget<0)return 0;
    fd=pearl_sa_file(widget,"Info.plist",owner,sizeof(original),hash,0,why,sizeof(why));if(fd>=0)close(fd);
    int exe=pearl_sa_file(widget,"Widget",owner,sizeof(original),hash,1,why,sizeof(why));if(exe>=0)close(exe);
    close(widget);return fd>=0 && exe>=0;
}
int main(int argc,char **argv) {
    assert(argc==2);const char *scenario=argv[1];char why[256]={0};struct pearl_sa_tree tree;
    assert(pearl_sa_original_stage_path("/private/var/staged_system_apps/Fixture.app"));
    assert(!pearl_sa_original_stage_path("/Applications/Fixture.app"));
    directory("Applications");directory("Data");directory("Applications/Existing.app");
    directory("Applications/.pearl-system-apps-old");
    file("Applications/Existing.app/Info.plist",sentinel,sizeof(sentinel),0644);
    file("Applications/.pearl-system-apps-old/unknown",sentinel,sizeof(sentinel),0644);
    file("Data/container",sentinel,sizeof(sentinel),0600);file("external",sentinel,sizeof(sentinel),0644);
    directory("Source.app");directory("Source.app/en.lproj");directory("Source.app/PlugIns");
    directory("Source.app/PlugIns/Widget.appex");directory("Source.app/Extensions");directory("Source.app/Extensions/Shortcut.appex");
    const char *dirs[]={"Source.app","Source.app/en.lproj","Source.app/PlugIns","Source.app/PlugIns/Widget.appex",
        "Source.app/Extensions","Source.app/Extensions/Shortcut.appex",NULL};
    for(const char **p=dirs;*p;p++)own(*p,501,501);
    source_file("Source.app/Info.plist",original,sizeof(original),0644);
    source_file("Source.app/Fixture",original,sizeof(original),0755);
    source_file("Source.app/Assets.car",resource,sizeof(resource),0644);
    source_file("Source.app/en.lproj/Localizable.strings",resource,sizeof(resource),0644);
    source_file("Source.app/PlugIns/Widget.appex/Info.plist",original,sizeof(original),0644);
    source_file("Source.app/PlugIns/Widget.appex/Widget",original,sizeof(original),0755);
    source_file("Source.app/PlugIns/Widget.appex/resource",resource,sizeof(resource),0644);
    source_file("Source.app/Extensions/Shortcut.appex/Info.plist",original,sizeof(original),0644);
    source_file("Source.app/Extensions/Shortcut.appex/Shortcut",original,sizeof(original),0755);
    assert(!symlink("../external","Source.app/External.link"));own("Source.app/External.link",501,501);
    assert(!symlink("/missing/original/target","Source.app/Dangling.link"));own("Source.app/Dangling.link",501,501);
    assert(!symlink("PlugIns","Source.app/Directory.link"));own("Source.app/Directory.link",501,501);
    int source=descriptor("Source.app"),applications=descriptor("Applications");
    struct stat st;assert(!fstat(source,&st));assert(!lstat("Source.app/Info.plist",&st));info_device=st.st_dev;info_inode=st.st_ino;
    assert(!fstat(applications,&st));apps_device=st.st_dev;apps_inode=st.st_ino;
    assert(pins(source,PEARL_SA_ORIGINAL_STAGE_OWNER));
    assert(!pearl_sa_tree_check(source,-1,PEARL_SA_ORIGINAL_STAGE_OWNER,9,expected_bytes,&tree,why,sizeof(why)));
    assert(tree.files==9 && tree.links==3 && tree.directories==6);
    struct pearl_sa_deployment deployment;pearl_sa_deployment_init(&deployment);
    if(!strcmp(scenario,"native-policy")) {
        /* A valid later version is preserved before any source copy or LS
         * mutation; unresolved native state must not be turned into absence. */
        assert(pearl_sa_action(1,1,1,1,0,1)==PEARL_SA_PRESERVE);
        assert(pearl_sa_action(1,1,1,1,0,0)==PEARL_SA_UNKNOWN);
        assert(pearl_sa_action(1,0,0,0,0,1)==PEARL_SA_UNKNOWN);
        assert(pearl_sa_action(1,1,0,1,0,1)==PEARL_SA_REGISTER);
        no_final();preserved();goto done;
    }
    if(!strcmp(scenario,"audit")) {
        assert(!pearl_sa_space(applications,&tree,why,sizeof(why)));no_final();preserved();goto done;
    }
    if(!strcmp(scenario,"low-space"))low_space=1;
    if(!strcmp(scenario,"space-overflow"))space_overflow=1;
    if(!strcmp(scenario,"write-failure"))write_failure=1;
    if(!strcmp(scenario,"sync-failure"))sync_failure=1;
    if(!strcmp(scenario,"source-race"))swap_info=1;
    if(!strcmp(scenario,"special-file")){assert(!mkfifo("Source.app/FIFO",0600));own("Source.app/FIFO",501,501);}
    if(!strcmp(scenario,"unsafe-owner"))own("Source.app/en.lproj/Localizable.strings",502,502);
    if(!strcmp(scenario,"unsafe-mode"))assert(!chmod("Source.app/Assets.car",0666));
    if(!strcmp(scenario,"directory-symlink")) {
        assert(!rename("Source.app/en.lproj","Source.app/en.saved"));
        assert(!symlink("../Data","Source.app/en.lproj"));own("Source.app/en.lproj",501,501);
    }
    if(!strcmp(scenario,"missing-resource"))assert(!unlink("Source.app/en.lproj/Localizable.strings"));
    if(!strcmp(scenario,"byte-budget"))expected_bytes++;
    if(!strcmp(scenario,"early-collision")) {
        directory("Applications/Fixture.app");file("Applications/Fixture.app/unknown",sentinel,sizeof(sentinel),0644);
    }
    if(!strcmp(scenario,"symlink-collision"))assert(!symlink("/missing/target","Applications/Fixture.app"));
    if(!strcmp(scenario,"bad-name")) {
        assert(pearl_sa_deployment_prepare(source,applications,"../Fixture.app",PEARL_SA_ORIGINAL_STAGE_OWNER,
            9,expected_bytes,&deployment,&tree,why,sizeof(why))<0);
        assert(!pearl_sa_deployment_dispose(&deployment,why,sizeof(why)));no_final();preserved();goto done;
    }
    short_writes=1;
    int prepared=pearl_sa_deployment_prepare(source,applications,"Fixture.app",PEARL_SA_ORIGINAL_STAGE_OWNER,
        9,expected_bytes,&deployment,&tree,why,sizeof(why));
    if(prepared<0) {
        assert(!strcmp(scenario,"low-space") || !strcmp(scenario,"space-overflow") || !strcmp(scenario,"write-failure") ||
            !strcmp(scenario,"sync-failure") || !strcmp(scenario,"source-race") || !strcmp(scenario,"special-file") ||
            !strcmp(scenario,"unsafe-owner") || !strcmp(scenario,"unsafe-mode") || !strcmp(scenario,"directory-symlink") ||
            !strcmp(scenario,"missing-resource") || !strcmp(scenario,"byte-budget") || !strcmp(scenario,"early-collision") ||
            !strcmp(scenario,"symlink-collision"));
        assert(*why);assert(!pearl_sa_deployment_dispose(&deployment,why,sizeof(why)));
        if(!strcmp(scenario,"early-collision")) {unchanged("Applications/Fixture.app/unknown",sentinel,sizeof(sentinel));no_current_stage();}
        else if(!strcmp(scenario,"symlink-collision")) {assert(!lstat("Applications/Fixture.app",&st) && S_ISLNK(st.st_mode));no_current_stage();}
        else no_final();
        if(!strcmp(scenario,"source-race"))unchanged("Source.app/Info.original",original,sizeof(original));
        else unchanged("Source.app/Info.plist",original,sizeof(original));
        preserved();goto done;
    }
    assert(chown_calls==tree.entries+1); /* root-own all nodes plus enclosing stage */
    assert(pins(deployment.bundle,0));
    assert(!pearl_sa_tree_check(source,deployment.bundle,PEARL_SA_ORIGINAL_STAGE_OWNER,
        9,expected_bytes,&tree,why,sizeof(why)));
    assert(!fstatat(deployment.applications,deployment.stage_name,&st,AT_SYMLINK_NOFOLLOW));assert((st.st_mode&0777)==0700);
    assert(!lstat("Source.app/External.link",&st) && S_ISLNK(st.st_mode));
    if(!strcmp(scenario,"copied-resource-tamper") || !strcmp(scenario,"copied-pin-tamper")) {
        const char *name=!strcmp(scenario,"copied-pin-tamper") ? "Info.plist":"Assets.car";
        int fd=openat(deployment.bundle,name,O_WRONLY|O_NOFOLLOW);assert(fd>=0);assert(write(fd,"X",1)==1);close(fd);
        if(!strcmp(scenario,"copied-pin-tamper"))assert(!pins(deployment.bundle,0));
        assert(pearl_sa_tree_check(source,deployment.bundle,PEARL_SA_ORIGINAL_STAGE_OWNER,
            9,expected_bytes,&tree,why,sizeof(why))<0);
        assert(!pearl_sa_deployment_dispose(&deployment,why,sizeof(why)));no_final();preserved();goto done;
    }
    if(!strcmp(scenario,"collision-at-commit")) {
        directory("Applications/Fixture.app");file("Applications/Fixture.app/unknown",sentinel,sizeof(sentinel),0644);
        assert(pearl_sa_deployment_publish(&deployment,why,sizeof(why))<0);
        assert(!deployment.published);assert(strstr(why,"atomic publish refused"));
        assert(!pearl_sa_deployment_dispose(&deployment,why,sizeof(why)));
        unchanged("Applications/Fixture.app/unknown",sentinel,sizeof(sentinel));no_current_stage();preserved();goto done;
    }
    if(!strcmp(scenario,"sync-before-publish")) {
        sync_failure=1;assert(pearl_sa_deployment_publish(&deployment,why,sizeof(why))<0);
        assert(!deployment.published);assert(!pearl_sa_deployment_dispose(&deployment,why,sizeof(why)));no_final();preserved();goto done;
    }
    if(!strcmp(scenario,"sync-after-publish"))sync_failure=2;
    int published=pearl_sa_deployment_publish(&deployment,why,sizeof(why));
    assert(deployment.published);
    if(!strcmp(scenario,"sync-after-publish"))assert(published<0 && strstr(why,"bundle retained"));else assert(!published);
    assert(!pearl_sa_deployment_dispose(&deployment,why,sizeof(why)));no_current_stage();preserved();
    unchanged("Source.app/Info.plist",original,sizeof(original));
    int installed=descriptor("Applications/Fixture.app");assert(pins(installed,0));
    assert(!pearl_sa_tree_check(source,installed,PEARL_SA_ORIGINAL_STAGE_OWNER,9,expected_bytes,&tree,why,sizeof(why)));
    char target[128];ssize_t n=readlink("Applications/Fixture.app/External.link",target,sizeof(target));assert(n==11 && !memcmp(target,"../external",11));
    n=readlink("Applications/Fixture.app/Dangling.link",target,sizeof(target));assert(n==24 && !memcmp(target,"/missing/original/target",24));
    n=readlink("Applications/Fixture.app/Directory.link",target,sizeof(target));assert(n==7 && !memcmp(target,"PlugIns",7));
    assert(!fixture_fstatat(installed,"Info.plist",&st,AT_SYMLINK_NOFOLLOW) && st.st_uid==0 && st.st_gid==0 && (st.st_mode&0777)==0644);
    assert(!fixture_fstatat(installed,"Fixture",&st,AT_SYMLINK_NOFOLLOW) && st.st_uid==0 && st.st_gid==0 && (st.st_mode&0777)==0755);
    /* A committed package is a valid retry candidate after native rejection;
     * neither disposal nor another prepare can delete or replace it. */
    assert(pearl_sa_deployment_prepare(source,applications,"Fixture.app",PEARL_SA_ORIGINAL_STAGE_OWNER,
        9,expected_bytes,&deployment,&tree,why,sizeof(why))<0);
    assert(!pearl_sa_deployment_dispose(&deployment,why,sizeof(why)));
    unchanged("Applications/Fixture.app/Info.plist",original,sizeof(original));
    if(!strcmp(scenario,"existing-wrong-gid")) {
        own("Applications/Fixture.app/Assets.car",0,501);
        assert(pearl_sa_tree_check(source,installed,PEARL_SA_ORIGINAL_STAGE_OWNER,
            9,expected_bytes,&tree,why,sizeof(why))<0);
    }
    if(!strcmp(scenario,"existing-extra-entry")) {
        directory("Applications/Fixture.app/unrecognized");
        assert(pearl_sa_tree_check(source,installed,PEARL_SA_ORIGINAL_STAGE_OWNER,
            9,expected_bytes,&tree,why,sizeof(why))<0);
    }
    close(installed);no_current_stage();
done:
    close(source);close(applications);printf("SystemApps actual deployment %s PASS\n",scenario);return 0;
}
'''
        scenarios = ['success', 'audit', 'native-policy', 'low-space', 'space-overflow',
                     'write-failure', 'sync-failure', 'source-race', 'special-file',
                     'unsafe-owner', 'unsafe-mode', 'directory-symlink', 'missing-resource',
                     'byte-budget', 'early-collision', 'symlink-collision', 'bad-name',
                     'copied-resource-tamper', 'copied-pin-tamper', 'collision-at-commit',
                     'sync-before-publish', 'sync-after-publish', 'existing-wrong-gid',
                     'existing-extra-entry']
        with tempfile.TemporaryDirectory(prefix='pearl-system-app-deploy-') as folder:
            p = Path(folder); (p / 'CommonCrypto').mkdir()
            (p / 'CommonCrypto/CommonDigest.h').write_text(CRYPTO_STUB)
            (p / 'test.c').write_text(source)
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=gnu11', '-O2', '-g',
                '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                '-I' + str(p), '-I' + str(ROOT / 'build/pearl-system-apps'),
                str(p / 'test.c'), '-lcrypto', '-o', str(p / 'test')], check=True)
            for scenario in scenarios:
                case = p / scenario; case.mkdir()
                with self.subTest(scenario=scenario):
                    result = subprocess.run([str(p / 'test'), scenario], cwd=case, timeout=20,
                                            capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn(scenario + ' PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
