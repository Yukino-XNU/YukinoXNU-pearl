"""Run the real optional POSIX installer and load a real bounded host selftest."""
from pathlib import Path
import os,subprocess,tempfile,unittest,json,hashlib
from test_pearl_native import function
ROOT=Path(__file__).resolve().parents[2]
class MetalInstallTests(unittest.TestCase):
 def test_captured_executable_upgrade_rollback_and_retry(self):
  capture=Path(os.environ.get('PEARL_GPU_UPGRADE_CAPTURE',str(ROOT/'out/pearl/u10-preflight/20261115-113209')))
  entries=json.loads((capture/'installed-assets.json').read_text())
  entry=next(e for e in entries if e['remote'].endswith('/NativeMaliMetal'))
  previous=capture/entry['local'];old=previous.read_bytes()
  self.assertTrue(entry['complete']);self.assertEqual(len(old),16219600)
  self.assertEqual(hashlib.sha256(old).hexdigest(),'5141e8681214affb66874f7a320236e6daf38d900bd979da948fff82cbccb754')
  current=Path(os.environ.get('PEARL_METAL_CURRENT_PREDECESSOR',str(ROOT/'out/pearl/checkpoints/20261115-160328-u12-before-owner-fix/NativeMaliMetal.bundle/NativeMaliMetal')))
  self.assertEqual(len(current.read_bytes()),16219600)
  self.assertEqual(hashlib.sha256(current.read_bytes()).hexdigest(),'dfc5de9d6813f159226c85193f2f470d074cebbd2a5f8ea77e53a2be1117610c')
  installer=(ROOT/'build/pearl-gpu-app/install.m').read_text();body=function(installer,'static int app_file(')
  header=(ROOT/'build/pearl-metal/install.h').read_text().replace('#pragma once','')
  core=(ROOT/'application/gpu/pearl_gpu_install.c').read_text()
  core=core[core.index('struct pearl_sha256 {'):core.index('static int pearl_sha256_file(')]
  common=core+'''
#define CC_SHA256_DIGEST_LENGTH 32
typedef uint32_t CC_LONG;
typedef struct pearl_sha256 CC_SHA256_CTX;
static inline int CC_SHA256_Init(CC_SHA256_CTX *s){pearl_sha256_init(s);return 1;}
static inline int CC_SHA256_Update(CC_SHA256_CTX *s,const void *p,CC_LONG n){pearl_sha256_update(s,p,n);return 1;}
static inline int CC_SHA256_Final(unsigned char out[32],CC_SHA256_CTX *s){pearl_sha256_final(s,out);return 1;}
'''
  model=r'''
#define _GNU_SOURCE
#define PEARL_METAL_HAS_BUNDLE 1
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
static const char *scenario;
static unsigned promotions;
static int injected;
static void say(const char *format,...){(void)format;}
static const unsigned char pearl_metal_executable[]={7,5,3,1,9,8,6};
static const unsigned char pearl_metal_info[]={1,2,3,4};
static int test_rename(const char *a,const char *b){
 if(strstr(a,"pearl-stage-u13")){
  if(!strcmp(scenario,"rename_fail")){errno=EIO;return -1;}
  int r=rename(a,b);if(!r)++promotions;return r;
 }
 if(!strcmp(scenario,"rollback_fail")){errno=EIO;return -1;}
 return rename(a,b);
}
static ssize_t test_read(int fd,void *p,size_t n){
 if(promotions&&!injected&&(!strcmp(scenario,"readback_fail")||!strcmp(scenario,"rollback_fail")||!strncmp(scenario,"restore_",8))){injected=1;errno=EIO;return -1;}
 return read(fd,p,n);
}
static int test_fsync(int fd){
 struct stat st;assert(!fstat(fd,&st));
 if(S_ISDIR(st.st_mode)&&promotions&&!injected&&!strcmp(scenario,"parent_after_fail")){injected=1;errno=EIO;return -1;}
 return fsync(fd);
}
static ssize_t test_write(int fd,const void *p,size_t n){
 char link[64],path[1024];snprintf(link,sizeof link,"/proc/self/fd/%d",fd);
 ssize_t len=readlink(link,path,sizeof path-1);assert(len>=0);path[len]=0;
 if((!strcmp(scenario,"stage_write_fail")&&strstr(path,"pearl-stage-u13"))||
    (!strcmp(scenario,"backup_write_fail")&&strstr(path,"pearl-backup-u13"))||
    (!strcmp(scenario,"restore_write_fail")&&strstr(path,"pearl-restore-u13"))){errno=EIO;return -1;}
 return write(fd,p,n);
}
#define rename test_rename
#define read test_read
#define write test_write
#define fsync test_fsync
#define __APPLE__ 1
BODY
HEADER
static unsigned char *load(const char *path,size_t *n){
 FILE *f=fopen(path,"rb");assert(f);assert(!fseek(f,0,SEEK_END));long length=ftell(f);assert(length>0);
 *n=(size_t)length;unsigned char *p=(unsigned char *)malloc(*n);assert(p);
 rewind(f);assert(fread(p,1,*n,f)==*n&&!fclose(f));return p;
}
int main(int argc,char **argv){
 assert(argc==4);scenario="setup";const char *which=argv[1];size_t oldbytes,foreignbytes;
 unsigned char *old=load(argv[2],&oldbytes);
 unsigned char *foreign=load(argv[3],&foreignbytes);
 const char *target="bundle/NativeMaliMetal",*backup="bundle/NativeMaliMetal.pearl-backup-u13",*stage="bundle/NativeMaliMetal.pearl-stage-u13",*restore="bundle/NativeMaliMetal.pearl-restore-u13";
 assert(!metal_directory("bundle"));
 int missing=!strcmp(which,"missing")||!strcmp(which,"resume_missing");
 if(!missing)assert(!app_file(target,old,oldbytes,0755));
 const unsigned char legacy[]={0xaa,0xbb,0xcc};
 const char *history[]={"bundle/NativeMaliMetal.pearl-previous","bundle/NativeMaliMetal.pearl-stage",
  "bundle/NativeMaliMetal.pearl-backup-u10","bundle/NativeMaliMetal.pearl-stage-u10","bundle/NativeMaliMetal.pearl-restore-u10"};
 struct stat history_stat[5];
 for(unsigned i=0;i<5;++i){assert(!app_file(history[i],legacy,sizeof legacy,0755));assert(!lstat(history[i],&history_stat[i]));}
 if(!strcmp(which,"resume")||!strcmp(which,"resume_missing")||!strcmp(which,"backup_existing")||!strcmp(which,"unknown_with_backup")){
  assert(!app_file(backup,old,oldbytes,0755));
  if(!strcmp(which,"resume")||!strcmp(which,"resume_missing"))assert(!app_file(stage,pearl_metal_executable,sizeof pearl_metal_executable,0755));
 }
 if(!strcmp(which,"active")){
  assert(!unlink(target));assert(!app_file(target,pearl_metal_executable,sizeof pearl_metal_executable,0755));
  assert(!app_file(backup,old,oldbytes,0755));
 }
 int stage_case=!strncmp(which,"stage_",6),backup_case=!strncmp(which,"backup_",7),restore_case=!strncmp(which,"restore_",8);
 const char *conflict=stage_case?stage:restore_case?restore:backup;
 if((stage_case||backup_case||restore_case)&&strcmp(which,"stage_write_fail")&&strcmp(which,"backup_write_fail")&&strcmp(which,"restore_write_fail")&&strcmp(which,"backup_existing")){
  if(strstr(which,"symlink"))assert(!symlink(target,conflict));
  else{
   const unsigned char wrong[]={0x41,0x42};
   if(strstr(which,"cross"))assert(!app_file(conflict,foreign,foreignbytes,0755));
   else if(strstr(which,"unknown"))assert(!app_file(conflict,wrong,sizeof wrong,0755));
   else assert(!app_file(conflict,stage_case?pearl_metal_executable:old,stage_case?sizeof pearl_metal_executable:oldbytes,0755));
   if(strstr(which,"mode"))assert(!chmod(conflict,0777));
  }
 }
 if(!strncmp(which,"unknown",7)){
  int fd=open(target,O_WRONLY);assert(fd>=0);unsigned char corrupt=(unsigned char)(old[0]^1);
  assert(write(fd,&corrupt,1)==1&&!close(fd));
 }
 struct stat before={0},backup_before={0},stage_before={0},restore_before={0},hash_stat;
 if(!missing)assert(!lstat(target,&before));
 int had_backup=!lstat(backup,&backup_before),had_stage=!lstat(stage,&stage_before),had_restore=!lstat(restore,&restore_before);
 unsigned char before_digest[32];
 if(!missing)assert(metal_read_file(target,NULL,&hash_stat,before_digest)==1);
 scenario=which;
 int rc=metal_upgrade(target,pearl_metal_executable,sizeof pearl_metal_executable);
 int success=!strcmp(which,"success")||!strcmp(which,"active")||!strcmp(which,"resume")||
   !strcmp(which,"missing")||!strcmp(which,"resume_missing")||!strcmp(which,"backup_existing");
 if(success){
  assert(!rc&&!app_file(target,pearl_metal_executable,sizeof pearl_metal_executable,0755));
  struct stat after;assert(!lstat(target,&after));
  if(!missing&&strcmp(which,"active"))assert(after.st_ino!=before.st_ino);
  scenario="none";unsigned promoted=promotions;
  assert(!metal_upgrade(target,pearl_metal_executable,sizeof pearl_metal_executable)&&promotions==promoted);
 }else{
  assert(rc<0);
  if(!strcmp(which,"rollback_fail")||restore_case){
   assert(!app_file(backup,old,oldbytes,0755));
   assert(!app_file(target,pearl_metal_executable,sizeof pearl_metal_executable,0755));
  }else if(strncmp(which,"unknown",7))assert(!app_file(target,old,oldbytes,0755));
  if(!promotions&&!missing){
   unsigned char after_digest[32];assert(metal_read_file(target,NULL,&hash_stat,after_digest)==1);
   assert(!memcmp(before_digest,after_digest,32)&&hash_stat.st_ino==before.st_ino);
  }
  if(!strcmp(which,"rename_fail")||!strcmp(which,"readback_fail")||!strcmp(which,"parent_after_fail")||
     !strcmp(which,"stage_write_fail")||!strcmp(which,"backup_write_fail")){
   scenario="none";
   assert(!metal_upgrade(target,pearl_metal_executable,sizeof pearl_metal_executable));
   assert(!app_file(target,pearl_metal_executable,sizeof pearl_metal_executable,0755));
  }
 }
 struct stat after;
 if(had_backup){assert(!lstat(backup,&after));assert(after.st_ino==backup_before.st_ino&&after.st_mode==backup_before.st_mode);}
 if(had_stage&&!success){assert(!lstat(stage,&after));assert(after.st_ino==stage_before.st_ino&&after.st_mode==stage_before.st_mode);}
 if(had_restore){assert(!lstat(restore,&after));assert(after.st_ino==restore_before.st_ino&&after.st_mode==restore_before.st_mode);}
 if(!strcmp(which,"backup_cross"))assert(!app_file(backup,foreign,foreignbytes,0755));
 for(unsigned i=0;i<5;++i){assert(!lstat(history[i],&after)&&after.st_ino==history_stat[i].st_ino&&after.st_mode==history_stat[i].st_mode);assert(!app_file(history[i],legacy,sizeof legacy,0755));}
 free(old);free(foreign);return 0;
}
'''.replace('BODY',body).replace('HEADER',header).replace('st.st_uid==0','st.st_uid==getuid()').replace('st.st_gid==0','st.st_gid==getgid()').replace('st->st_uid==0','st->st_uid==getuid()').replace('st->st_gid==0','st->st_gid==getgid()')
  with tempfile.TemporaryDirectory() as d:
   p=Path(d);(p/'CommonCrypto').mkdir();(p/'CommonCrypto/CommonDigest.h').write_text(common)
   (p/'test.c').write_text(model)
   subprocess.run(['cc','-std=gnu11','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I'+str(p),str(p/'test.c'),'-ldl','-o',str(p/'test')],check=True)
   cases=['success','active','resume','missing','resume_missing','backup_existing','unknown','unknown_with_backup',
          'stage_unknown','stage_symlink','stage_mode','backup_unknown','backup_symlink','backup_mode','backup_cross',
          'rename_fail','readback_fail','parent_after_fail','rollback_fail','stage_write_fail','backup_write_fail',
          'restore_unknown','restore_symlink','restore_mode','restore_write_fail']
   for label,predecessor,foreign in [('5141',previous,current),('dfc5',current,previous)]:
    for case in cases:
     with tempfile.TemporaryDirectory(prefix=label+'-'+case+'-',dir=p) as folder:
      r=subprocess.run([str(p/'test'),case,str(predecessor),str(foreign)],cwd=folder,capture_output=True,text=True,timeout=30)
      self.assertEqual(r.returncode,0,label+'/'+case+': '+r.stdout+r.stderr)
  print('PASS:both actual 5141/dfc5 predecessors;u13 fresh-vnode upgrade,unknown/cross-backup refusal,rollback/retry/conflicts and all historical u10 vnodes preserved')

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
  self.assertEqual(hashlib.sha256((ROOT/'build/pearl-metal/phase.h').read_bytes()).hexdigest(),record['plugin_phase_header_sha256'])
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
