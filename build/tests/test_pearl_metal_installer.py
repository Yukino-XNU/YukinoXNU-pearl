"""Run the real optional POSIX installer and load a real bounded host selftest."""
from pathlib import Path
import os,subprocess,tempfile,unittest
from test_pearl_native import function
ROOT=Path(__file__).resolve().parents[2]
class MetalInstallTests(unittest.TestCase):
 def test_bundle_conflicts_modes_and_selftest_results(self):
  installer=(ROOT/'build/pearl-gpu-app/install.m').read_text()
  body=function(installer,'static int app_file(')
  header=(ROOT/'build/pearl-metal/install.h').read_text()
  with tempfile.TemporaryDirectory() as d:
   p=Path(d)
   (p/'fixture.c').write_text('#include <stdlib.h>\n#include <stdio.h>\nint pearl_metal_selftest(void){FILE *f=fopen("executed","a");if(!f)return 99;fputs("called\\n",f);fclose(f);return getenv("PEARL_TEST_FAIL")?17:0;}\n')
   subprocess.run(['cc','-shared','-fPIC',str(p/'fixture.c'),'-o',str(p/'fixture.so')],check=True)
   data=(p/'fixture.so').read_bytes()
   source=r'''
#define _GNU_SOURCE
#define PEARL_METAL_HAS_BUNDLE 1
#include <assert.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
static void say(const char *format,...){(void)format;}
static const unsigned char pearl_metal_executable[]={DATA};
static const unsigned char pearl_metal_info[]={1,2,3,4};
BODY
HEADER
int main(int argc,char **argv){assert(argc==2);const char *mode=argv[1];
 if(!strcmp(mode,"symlink")){assert(!mkdir("real",0755)&&!symlink("real","bundle"));}
 if(!strcmp(mode,"filedir")){int fd=open("bundle",O_CREAT|O_EXCL|O_WRONLY,0755);assert(fd>=0);close(fd);}
 if(!strcmp(mode,"mode")){assert(!mkdir("bundle",0750));}
 if(!strcmp(mode,"info")||!strcmp(mode,"executable")){
  assert(!mkdir("bundle",0755));const unsigned char wrong[]={8,9};
  assert(!app_file(!strcmp(mode,"info")?"bundle/Info.plist":"bundle/NativeMaliMetal",wrong,2,!strcmp(mode,"info")?0644:0755));}
 if(!strcmp(mode,"testfails"))assert(!setenv("PEARL_TEST_FAIL","1",1));
 int rc=pearl_install_metal();
 if(!strcmp(mode,"success")){
  assert(!rc&&access("executed",F_OK)==0);assert(!app_file("bundle/NativeMaliMetal",pearl_metal_executable,sizeof(pearl_metal_executable),0755));assert(!pearl_install_metal());

 }else if(!strcmp(mode,"testfails"))assert(rc<0&&access("executed",F_OK)==0);
 else assert(rc<0&&access("executed",F_OK)<0);
 return 0;
}
'''.replace('DATA',','.join(map(str,data))).replace('BODY',body).replace('HEADER',header.replace('#pragma once','').replace('/System/Library/Extensions/NativeMaliMetal.bundle','bundle')).replace('st.st_uid==0','st.st_uid==getuid()')
   (p/'test.c').write_text(source)
   subprocess.run(['cc','-std=gnu11','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'test.c'),'-ldl','-o',str(p/'test')],check=True)
   for case in ['success','symlink','filedir','mode','info','executable','testfails']:
    folder=p/case;folder.mkdir()
    subprocess.run([str(p/'test'),case],cwd=folder,check=True,timeout=15)
  print('PASS:real bundle writes/idempotence/conflicts/symlinks/modes and real dlopen selftest success/failure;no publication')
 def test_actual_signed_ios_bundle_and_exports(self):
  import json,hashlib,struct,math
  folder=ROOT/'out/pearl/metal';record=json.loads((folder/'build.json').read_text());bundle=folder/'NativeMaliMetal.bundle'
  self.assertTrue(record['success']);self.assertFalse(record['deployed']);self.assertFalse(record['hardware_verified'])
  for name,entry in record['plugin'].items():
   raw=(bundle/name).read_bytes();self.assertEqual(len(raw),entry['bytes']);self.assertEqual(hashlib.sha256(raw).hexdigest(),entry['sha256'])
  self.assertEqual(hashlib.sha256((ROOT/'build/pearl-metal/Plugin.mm').read_bytes()).hexdigest(),record['plugin_adapter_sha256'])
  data=(bundle/'NativeMaliMetal').read_bytes();magic,cpu,subtype,kind,count,size,flags,reserved=struct.unpack_from('<8I',data)
  self.assertEqual((magic,cpu,kind),(0xfeedfacf,0x100000c,8));self.assertTrue(flags&0x80)
  pos=32;signature=None;platform=None
  for _ in range(count):
   cmd,length=struct.unpack_from('<II',data,pos);self.assertGreaterEqual(length,8);self.assertLessEqual(pos+length,32+size)
   if cmd==0x1d:signature=struct.unpack_from('<II',data,pos+8)
   if cmd==0x32:platform=struct.unpack_from('<III',data,pos+8)
   pos+=length
  self.assertEqual(pos,32+size);self.assertIsNotNone(platform);self.assertEqual(platform[:2],(2,16<<16));self.assertIsNotNone(signature)
  offset,length=signature;self.assertLessEqual(offset+length,len(data));blob=data[offset:offset+length]
  tag,total,slots=struct.unpack_from('>III',blob);self.assertEqual(tag,0xfade0cc0);self.assertLessEqual(total,length)
  directory=None
  for i in range(slots):
   kind,at=struct.unpack_from('>II',blob,12+i*8)
   if kind==0:directory=blob[at:]
  self.assertIsNotNone(directory)
  tag,total,version,flags,hashoffset,identifier,special,nslots,limit=struct.unpack_from('>9I',directory)
  self.assertEqual(tag,0xfade0c02);hashsize,hashtype,platform,shift=struct.unpack_from('4B',directory,36)
  self.assertEqual((hashsize,hashtype),(32,2));self.assertEqual(limit,offset);self.assertEqual(nslots,math.ceil(limit/(1<<shift)))
  self.assertLessEqual(hashoffset+nslots*hashsize,total)
  for i in range(nslots):
   self.assertEqual(hashlib.sha256(data[i*(1<<shift):min((i+1)*(1<<shift),limit)]).digest(),directory[hashoffset+i*hashsize:hashoffset+(i+1)*hashsize])
  exports=subprocess.check_output(['llvm-nm','-gU',str(bundle/'NativeMaliMetal')],text=True)
  self.assertEqual(sum(line.endswith(' _pearl_metal_selftest') for line in exports.splitlines()),1)
  self.assertIn('_OBJC_CLASS_$_NativeMaliMetalDevice',exports)
  print('PASS:actual arm64 iOS16 Metal bundle,all code-signature pages,manifest hashes and discovery/selftest exports')
if __name__=='__main__':unittest.main()
