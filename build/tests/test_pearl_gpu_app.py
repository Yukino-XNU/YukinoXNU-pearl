"""Finite GPU app: actual memory policy, POSIX asset installer and signed bundle."""
from pathlib import Path
import importlib.util
import hashlib
import json
import os
import plistlib
import subprocess
import tempfile
import unittest
from test_pearl_native import function
ROOT=Path(__file__).resolve().parents[2]

class AppTests(unittest.TestCase):
    def test_finite_self_memory_policy(self):
        spec=importlib.util.spec_from_file_location('gpu_prepare',ROOT/'build/prepare-pearl-gpu-test.py')
        m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
        header=(ROOT/'xnu/upstream/bsd/sys/kern_memorystatus.h').read_text()
        import re
        for name,value in [('MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES',7),('MEMORYSTATUS_CMD_GET_MEMLIMIT_PROPERTIES',8),('MEMORYSTATUS_MEMLIMIT_ATTR_FATAL',1)]:
            self.assertEqual(int(re.search(r'#define\s+'+name+r'\s+(0x[0-9a-fA-F]+|\d+)',header).group(1),0),value)
        policy=function(m.MAIN,'static int prepare_memory_limit(void)')
        source=r'''
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <assert.h>
struct pearl_memlimits {int32_t active;uint32_t active_attr;int32_t inactive;uint32_t inactive_attr;};
_Static_assert(sizeof(struct pearl_memlimits)==16,"ABI");
static unsigned calls,fail,mismatch;static int getpid(void){return 123;}
static void say(const char *fmt,...){(void)fmt;}
static int memorystatus_control(uint32_t cmd,int32_t pid,uint32_t flags,void *raw,size_t size){
 assert(pid==123&&!flags&&size==16);++calls;if(calls==fail){errno=EPERM;return -1;}
 struct pearl_memlimits *p=raw;
 if(calls==1){assert(cmd==8);*p=(struct pearl_memlimits){50,1,6,1};}
 else if(calls==2){assert(cmd==7&&p->active==512&&p->inactive==512&&p->active_attr==1&&p->inactive_attr==1);}
 else{assert(calls==3&&cmd==8);*p=(struct pearl_memlimits){512,1,512,1};if(mismatch==1)p->active=50;if(mismatch==2)p->inactive_attr=0;}
 return 0;
}
POLICY
int main(void){assert(!prepare_memory_limit()&&calls==3);for(unsigned i=1;i<=3;++i){calls=0;fail=i;assert(prepare_memory_limit()<0&&calls==i);}fail=0;for(mismatch=1;mismatch<=2;++mismatch){calls=0;assert(prepare_memory_limit()<0&&calls==3);}return 0;}
'''.replace('POLICY',policy)
        self.compile_run(source)

    def compile_run(self,source):
        with tempfile.TemporaryDirectory() as directory:
            p=Path(directory);(p/'test.c').write_text(source)
            subprocess.run([os.environ.get('HOST_CC','cc'),'-std=gnu11','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'test.c'),'-o',str(p/'test')],check=True)
            subprocess.run([str(p/'test')],check=True,cwd=p,timeout=30)

    def test_actual_app_file_install_conflicts(self):
        installer=(ROOT/'build/pearl-gpu-app/install.m').read_text()
        body=function(installer,'static int app_file(')
        source=r'''
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stddef.h>
#include <assert.h>
static int failure;
static ssize_t app_write(int fd,const void *p,size_t n){if(failure){errno=ENOSPC;return -1;}return write(fd,p,n);}
#define write app_write
BODY
#undef write
int main(void){
 const unsigned char data[]={1,2,3,4};assert(!app_file("good",data,4,0755));
 /* Host uid substitutes for root in this isolated POSIX test. */
 assert(!app_file("good",data,4,0755));
 unsigned char wrong[]={5,6,7,8};assert(app_file("good",wrong,4,0755)<0);
 int fd=open("good",O_RDONLY);unsigned char check[4];assert(read(fd,check,4)==4&&!memcmp(check,data,4));close(fd);
 assert(app_file("good",data,4,0644)<0);
 assert(!symlink("good","link"));assert(app_file("link",data,4,0755)<0);
 failure=1;assert(app_file("partial",data,4,0755)<0&&access("partial",F_OK)<0);return 0;
}
'''.replace('BODY',body.replace('st.st_uid==0','st.st_uid==getuid()'))
        self.compile_run(source)

    def test_signed_app_metadata_and_image_path(self):
        p=ROOT/'out/pearl/gpu-userspace';app=p/'PearlGPUTest.app'
        info=plistlib.loads((app/'Info.plist').read_bytes())
        self.assertEqual(info['CFBundleExecutable'],'gpu-test')
        self.assertEqual(info['CFBundleIdentifier'],'org.pearl.GPUTest')
        self.assertTrue(info['UIApplicationExitsOnSuspend'])
        binary=(app/'gpu-test').read_bytes();self.assertEqual(binary[:4],b'\xcf\xfa\xed\xfe')
        signer='/home/mytiantian/theos/toolchain/linux/iphone/bin/ldid'
        ent=plistlib.loads(subprocess.check_output([signer,'-e',str(app/'gpu-test')]))
        self.assertEqual(ent,plistlib.loads((p/'app-entitlements.plist').read_bytes()))
        self.assertTrue(ent['com.apple.private.memorystatus'])
        helper_ent=plistlib.loads(subprocess.check_output([signer,'-e',str(p/'gpu-test')]))
        self.assertEqual(helper_ent,plistlib.loads((p/'registrar-entitlements.plist').read_bytes()))
        self.assertEqual(helper_ent['com.apple.private.mobileinstall.allowedSPI'],['InstallForLaunchServices'])
        self.assertNotIn('com.apple.frontboard.shutdown',helper_ent)
        self.assertNotIn('com.apple.private.MobileContainerManager.delete',helper_ent)
        record=plistlib.loads((p/'app-registration.plist').read_bytes())
        self.assertEqual(record['CFBundleIdentifier'],info['CFBundleIdentifier'])
        self.assertEqual(record['Path'],'/Applications/PearlGPUTest.app')
        self.assertEqual(record['Entitlements'],ent)
        self.assertFalse(record['IsContainerized'])
        installer=(ROOT/'build/pearl-gpu-app/install.m').read_text()
        self.assertIn('registerApplicationDictionary:',installer)
        self.assertIn('if(registered&&verified)',installer)
        self.assertIn('LS attempt=',installer)
        gfx=(ROOT/'out/pearl/gpu-usertest-src/vk_gfx.c').read_text()
        self.assertIn('pearl_gpu_present((const void *)px,W,H)',gfx)
        # The launchd cache and helper library remain the accepted bytes.
        previous=ROOT/'out/pearl/gpu-userspace-before-xaga73'
        for name in ['launchd-gpu.plist','org.pearl.gpu-test.plist','libtiny.dylib']:
            self.assertEqual((p/name).read_bytes(),(previous/name).read_bytes(),name)
        # PanVK was rebuilt with build/pearl-mesa patches (xaga126+); it must match the manifest.
        manifest=json.loads((p/'manifest.json').read_text())
        panvk=(p/'libvulkan_panfrost.dylib').read_bytes()
        self.assertEqual(hashlib.sha256(panvk).hexdigest(),manifest['files']['libvulkan_panfrost.dylib']['sha256'])
        self.assertEqual(len(panvk),manifest['files']['libvulkan_panfrost.dylib']['bytes'])

if __name__=='__main__':unittest.main()
