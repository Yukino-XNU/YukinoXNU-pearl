/* Mounted VFS failure model for the production finite-test installer. */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <map>
#include <string>
#include <vector>
#include <fstream>
#include <iterator>
#include <zlib.h>
#include <lk/pearl_gpu_assets.h>
constexpr int FREAD=1,FWRITE=2,O_CREAT=4,O_EXCL=8,O_NOFOLLOW=16;
constexpr int VREG=1,UIO_READ=0,UIO_WRITE=1,UIO_SYSSPACE=0,IO_NOAUTH=1,IO_SYNC=2,MNT_WAIT=1,Z_WAITOK=1,Z_ZERO=2;
struct File {std::vector<unsigned char> bytes;unsigned mode=0644,uid=0,gid=0;int type=VREG,refs=0,mount=0;};
using vnode_t=File *;using vfs_context_t=void *;
struct vnode_attr {uint64_t va_data_size=0;unsigned va_uid=0,va_gid=0,va_mode=0;};
#define VATTR_INIT(v) (*(v)=vnode_attr{})
#define VATTR_WANTED(v,k) ((void)(v))
#define VATTR_SET(v,k,x) ((v)->k=(x))
static std::map<std::string,File> fs;static std::map<void *,size_t> live;
static std::string scenario;static unsigned writes,closes,opens,exchanges;static int enabled=1,writable=1,probe=9;
static vfs_context_t vfs_context_current(){return nullptr;}
static void *vfs_context_ucred(void *){return nullptr;}static void *current_proc(){return nullptr;}
static unsigned char *kalloc_data(size_t bytes,int flags){if(scenario=="alloc_fail"||(scenario=="inflate_alloc_fail"&&(flags&Z_ZERO)))return nullptr;auto *p=static_cast<unsigned char *>(malloc(bytes));assert(p);if(flags&Z_ZERO)memset(p,0,bytes);live[p]=bytes;return p;}
static void kfree_data(void *p,size_t bytes){assert(live.at(p)==bytes);live.erase(p);free(p);}
static void PE_parse_boot_argn(const char *name,void *p,size_t size){assert(size==sizeof(int));*static_cast<int *>(p)=!strcmp(name,"mali-test")?enabled:!strcmp(name,"yukino-root-rw")?writable:probe;}
static int vnode_open(const char *path,int flags,int mode,int,vnode_t *out,void *){
 assert(flags&O_NOFOLLOW);auto i=fs.find(path);
 if(i!=fs.end()){
  if(flags&O_EXCL)return EEXIST;
  if(i->second.type!=VREG)return ELOOP;
 }else{if(!(flags&O_CREAT))return ENOENT;i=fs.emplace(path,File{}).first;i->second.mode=mode;}
 *out=&i->second;++(*out)->refs;++opens;return 0;
}
static int vnode_close(vnode_t vp,int,void *){assert(vp->refs==1);--vp->refs;++closes;return 0;}
static int vnode_vtype(vnode_t vp){return vp->type;}
static int vnode_mount(vnode_t vp){return vp->mount;}
static int VNOP_EXCHANGE(vnode_t target,vnode_t stage,int,void *){
 if((scenario=="cache_exchange_fail"||scenario=="upgrade_exchange_fail"))return EIO;
 ++exchanges;target->bytes.swap(stage->bytes);std::swap(target->mode,stage->mode);std::swap(target->uid,stage->uid);std::swap(target->gid,stage->gid);return 0;
}
static int vnode_getattr(vnode_t vp,vnode_attr *a,void *){a->va_data_size=vp->bytes.size();a->va_uid=vp->uid;a->va_mode=vp->mode;return 0;}
static int vnode_setattr(vnode_t vp,vnode_attr *a,void *){vp->uid=a->va_uid;vp->gid=a->va_gid;vp->mode=a->va_mode;return 0;}
static int VNOP_FSYNC(vnode_t,int,void *){return scenario=="sync_fail"?EIO:0;}
static int vn_rdwr(int rw,vnode_t vp,char *bytes,int n,uint64_t offset,int,int flags,void *,int *resid,void *){
 assert(flags&IO_NOAUTH);*resid=0;
 if(rw==UIO_READ){assert(offset+n<=vp->bytes.size());memcpy(bytes,vp->bytes.data()+offset,n);return 0;}
 assert(flags&IO_SYNC);++writes;if(scenario=="write_fail")return EIO;
 if(scenario=="short_write"){*resid=1;--n;}
 vp->bytes.resize(offset+n);memcpy(vp->bytes.data()+offset,bytes,n);return 0;
}
static pearl_gpu_asset assets[8];static std::vector<unsigned char> compressed[8],raw[8];static unsigned asset_count=4;
unsigned pearl_gpu_bundle(const pearl_gpu_asset **out){*out=assets;return scenario=="missing"?0:asset_count;}
ACTUAL_ZALLOC
ACTUAL_ZFREE
ACTUAL_DECODE
ACTUAL_INSTALL_FILE
ACTUAL_CHECK_FILE
ACTUAL_ACTIVATE_FILE
ACTUAL_ACTIVATE_CACHE
ACTUAL_UPGRADE_TEST
ACTUAL_INSTALL
int main(int argc,char **argv){
 assert(argc==2||argc==4);scenario=argv[1];
 if(argc==4){
  std::ifstream packed_file(argv[2],std::ios::binary),raw_file(argv[3],std::ios::binary);
  std::vector<unsigned char> packed{std::istreambuf_iterator<char>(packed_file),{}},expected{std::istreambuf_iterator<char>(raw_file),{}},decoded(expected.size());
  assert(!packed.empty()&&!expected.empty());
  pearl_gpu_asset a{"",packed.data(),unsigned(packed.size()),unsigned(expected.size()),0644};
  assert(!decode_asset(&a,decoded.data())&&decoded==expected&&live.empty());return 0;
 }
 bool v9=scenario.rfind("v9_",0)==0;if(v9)scenario="v8_"+scenario.substr(3);
 bool v8=scenario.rfind("v8_",0)==0;if(v8)scenario="v7_"+scenario.substr(3);
 bool v7=scenario.rfind("v7_",0)==0;if(v7)scenario="v6_"+scenario.substr(3);
 bool v6=scenario.rfind("v6_",0)==0;if(v6)scenario="v5_"+scenario.substr(3);
 bool v5=scenario.rfind("v5_",0)==0;if(v5)scenario="v4_"+scenario.substr(3);
 bool v4=scenario.rfind("v4_",0)==0;if(v4)scenario="v3_"+scenario.substr(3);
 bool v3=scenario.rfind("v3_",0)==0;if(v3)scenario="registrar_"+scenario.substr(3);
 bool cache=scenario.rfind("cache_",0)==0;if(cache)asset_count=6;bool upgrade=scenario.rfind("upgrade_",0)==0;if(upgrade)asset_count=7;bool registrar=scenario.rfind("registrar_",0)==0;if(registrar){upgrade=true;asset_count=8;scenario="upgrade_"+scenario.substr(10);}
 const char *target="/System/Library/xpc/launchd.plist";
 const char *paths[]={"/usr/lib/libpearl-tiny.dylib","/usr/lib/libpearl-panvk.dylib","/usr/libexec/gpu-test","/System/Library/LaunchDaemons/org.pearl.gpu-test.plist","/System/Library/xpc/launchd.plist.pearl-original","/System/Library/xpc/launchd.plist.pearl-gpu","/usr/libexec/gpu-test.pearl-original","/usr/libexec/gpu-test.pearl-v2-original"};
 if(v3)paths[7]=v9?"/usr/libexec/gpu-test.pearl-v9-original":v8?"/usr/libexec/gpu-test.pearl-v8-original":v7?"/usr/libexec/gpu-test.pearl-v7-original":v6?"/usr/libexec/gpu-test.pearl-v6-original":v5?"/usr/libexec/gpu-test.pearl-v5-original":v4?"/usr/libexec/gpu-test.pearl-v4-original":"/usr/libexec/gpu-test.pearl-v3-original";
 for(unsigned i=0;i<asset_count;++i){
  raw[i].resize(i==1?131075:123+i,static_cast<unsigned char>(0x40+i));
  uLongf n=compressBound(raw[i].size());compressed[i].resize(n);
  assert(compress2(compressed[i].data(),&n,raw[i].data(),raw[i].size(),9)==Z_OK);compressed[i].resize(n);
  assets[i]={paths[i],compressed[i].data(),unsigned(n),unsigned(raw[i].size()),i==2||i>=6?0755U:0644U};
 }
 if(cache){
  fs[target].bytes=raw[4];
  if(scenario=="cache_active"){fs[target].bytes=raw[5];fs[paths[5]].bytes=raw[4];}
  if(scenario=="cache_unknown")fs[target].bytes={1,2,3};
  if(scenario=="cache_symlink")fs[target].type=2;
  if(scenario=="cache_stage_conflict")fs[paths[5]].bytes={1,2};
  if(scenario=="cache_backup_conflict")fs[paths[4]].bytes={1,2};
  if(scenario=="cache_bad_lastpath")assets[5].path="/sbin/launchd";
 }
 const unsigned previous=registrar?7:6;const char *upgrade_stage=v9?"/usr/libexec/gpu-test.pearl-stage-v10":v8?"/usr/libexec/gpu-test.pearl-stage-v9":v7?"/usr/libexec/gpu-test.pearl-stage-v8":v6?"/usr/libexec/gpu-test.pearl-stage-v7":v5?"/usr/libexec/gpu-test.pearl-stage-v6":v4?"/usr/libexec/gpu-test.pearl-stage-v5":v3?"/usr/libexec/gpu-test.pearl-stage-v4":registrar?"/usr/libexec/gpu-test.pearl-stage-v3":"/usr/libexec/gpu-test.pearl-stage-v2";
 if(upgrade){
  fs[target].bytes=raw[5];fs[paths[2]].bytes=raw[previous];fs[paths[2]].mode=0755;
  if(scenario=="upgrade_active")fs[paths[2]].bytes=raw[2];
  if(scenario=="upgrade_unknown")fs[paths[2]].bytes={1,2,3};
  if(scenario=="upgrade_symlink")fs[paths[2]].type=2;
  if(scenario=="upgrade_mode")fs[paths[2]].mode=04755;
  if(scenario=="upgrade_backup_conflict")fs[paths[previous]].bytes={1,2};
  if(scenario=="upgrade_stage_conflict")fs[upgrade_stage].bytes={1,2};
  if(scenario=="upgrade_cross_mount")fs[upgrade_stage].mount=1;
  if(scenario=="upgrade_bad_lastpath")assets[previous].path="/sbin/launchd";
 }
 if(scenario=="disabled")enabled=0;
 if(scenario=="readonly")writable=0;
 if(scenario=="wrong_probe")probe=8;
 if(scenario=="bad_path")assets[3].path="/sbin/launchd";
 if(scenario=="bad_mode")assets[2].mode=04755;
 if(scenario=="bad_bound")assets[1].raw_bytes=25*1024*1024;
 if(scenario=="corrupt")compressed[1][0]^=0xff;
 if(scenario=="trailing"){compressed[0].push_back(0);assets[0].compressed=compressed[0].data();++assets[0].compressed_bytes;}
 if(scenario=="truncated")--assets[0].compressed_bytes;
 if(scenario=="bad_size")--assets[0].raw_bytes;
 if(scenario=="conflict")fs[paths[1]].bytes={1,2,3};
 if(scenario=="symlink")fs[paths[0]].type=2;
 pearl_gpu_install();
 if(upgrade){
  assert(fs.at(target).bytes==raw[5]);
  if(scenario=="upgrade_success"||scenario=="upgrade_active"){
   assert(fs.at(paths[2]).bytes==raw[2]&&fs.at(paths[2]).mode==0755);
   unsigned expected=scenario=="upgrade_success"?1:0;assert(exchanges==expected);
   if(expected)assert(fs.at(paths[previous]).bytes==raw[previous]&&fs.at(upgrade_stage).bytes==raw[previous]);
   pearl_gpu_install();assert(exchanges==expected&&fs.at(paths[2]).bytes==raw[2]);
  }else{
   assert(!exchanges&&!fs.count(paths[3]));
   if(scenario=="upgrade_unknown")assert((fs.at(paths[2]).bytes==std::vector<unsigned char>{1,2,3}));
   else assert(fs.at(paths[2]).bytes==raw[previous]);
   if(scenario=="upgrade_bad_lastpath")assert(!writes);
  }
 }else if(cache){
  if(scenario=="cache_success"||scenario=="cache_active"){
   assert(fs.at(target).bytes==raw[5]&&fs.at(paths[4]).bytes==raw[4]);
   assert(exchanges==(scenario=="cache_success"?1U:0U));
   assert(fs.at(paths[5]).bytes==raw[4]);
   pearl_gpu_install();assert(fs.at(target).bytes==raw[5]&&exchanges==(scenario=="cache_success"?1U:0U));
  }else{
   assert(!exchanges);
   if(scenario=="cache_unknown")assert((fs.at(target).bytes==std::vector<unsigned char>{1,2,3}));
   else assert(fs.at(target).bytes==raw[4]);
   if(scenario=="cache_bad_lastpath")assert(!writes&&fs.size()==1);
  }
 }else if(scenario=="success"){
  assert(fs.size()==4&&writes==4);
  for(unsigned i=0;i<4;++i)assert(fs.at(paths[i]).bytes==raw[i]&&fs.at(paths[i]).mode==assets[i].mode&&!fs.at(paths[i]).uid);
  pearl_gpu_install();assert(writes==4); // Exact existing assets are read, never overwritten.
 }else{
  assert(!fs.count(paths[3]));
  if(scenario=="conflict")assert((fs.at(paths[1]).bytes==std::vector<unsigned char>{1,2,3}));
  if(scenario=="bad_path"||scenario=="bad_mode"||scenario=="bad_bound"||scenario=="missing"||scenario=="disabled"||scenario=="readonly"||scenario=="wrong_probe"||scenario=="alloc_fail"||scenario=="inflate_alloc_fail")assert(!writes&&fs.empty());
 }
 assert(opens==closes&&live.empty());for(auto &f:fs)assert(!f.second.refs);
}
