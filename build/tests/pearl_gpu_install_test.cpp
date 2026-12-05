/* Mounted VFS failure model for the production finite-test installer. */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <fstream>
#include <iterator>
#include <zlib.h>
#include <lk/pearl_gpu_assets.h>
#ifndef __DECONST
#define __DECONST(type,var) ((type)(uintptr_t)(const void *)(var))
#endif
constexpr int FREAD=1,FWRITE=2,O_CREAT=4,O_EXCL=8,O_NOFOLLOW=16;
constexpr int VREG=1,UIO_READ=0,UIO_WRITE=1,UIO_SYSSPACE=0,IO_NOAUTH=1,IO_SYNC=2,MNT_WAIT=1,Z_WAITOK=1,Z_ZERO=2,VNODE_LOOKUP_NOFOLLOW=1;
struct File {
 std::vector<unsigned char> bytes;
 unsigned mode=0644,uid=0,gid=0;
 int type=VREG,refs=0,mount=0;
 uint64_t inode=0;
 bool signature_cached=false,created=false;
 std::string path;
};
struct componentname {char *cn_nameptr;unsigned cn_namelen;};
using vnode_t=File *;using vfs_context_t=void *;
struct vnode_attr {uint64_t va_data_size=0;unsigned va_uid=0,va_gid=0,va_mode=0;};
#define VATTR_INIT(v) (*(v)=vnode_attr{})
#define VATTR_WANTED(v,k) ((void)(v))
#define VATTR_SET(v,k,x) ((v)->k=(x))
#define VATTR_IS_SUPPORTED(v,k) ((void)(v), true)
/* Directory entries and vnode storage are separate. Unlinking an open vnode
 * does not change it, and recreating the pathname always gets a new vnode. */
struct Filesystem {
 std::map<std::string,File *> names;
 std::vector<std::unique_ptr<File>> nodes;
 File &operator[](const std::string &path){
  auto i=names.find(path);if(i!=names.end())return *i->second;
  auto node=std::make_unique<File>();node->inode=nodes.size()+1;node->path=path;
  auto *vp=node.get();nodes.push_back(std::move(node));names.emplace(path,vp);return *vp;
 }
 File &at(const std::string &path){return *names.at(path);}
 size_t count(const std::string &path)const{return names.count(path);}
 size_t size()const{return names.size();}
 bool empty()const{return names.empty();}
 auto begin(){return names.begin();}auto end(){return names.end();}
};
static Filesystem fs;static std::map<void *,size_t> live;
struct Fault {std::string op,path;unsigned nth=1,seen=0;bool new_only=false;};
struct Event {std::string op,path;uint64_t inode;};
static std::vector<Fault> faults;
static std::vector<Event> events;
static std::string scenario;static unsigned writes,closes,opens,exchanges,removes;static int enabled=1,writable=1,probe=9;
static bool fail(const char *op,const std::string &path,File *vp=nullptr){
 bool hit=false;
 for(auto &f:faults)if(f.op==op&&f.path==path&&(!f.new_only||(vp&&vp->created))){
  ++f.seen;if(f.seen==f.nth)hit=true;
 }
 return hit;
}
static void record(const char *op,File *vp){events.push_back({op,vp->path,vp->inode});}
static vfs_context_t vfs_context_current(){return nullptr;}
static void *vfs_context_ucred(void *){return nullptr;}static void *current_proc(){return nullptr;}
static unsigned char *kalloc_data(size_t bytes,int flags){if(scenario=="alloc_fail"||(scenario=="inflate_alloc_fail"&&(flags&Z_ZERO)))return nullptr;auto *p=static_cast<unsigned char *>(malloc(bytes));assert(p);if(flags&Z_ZERO)memset(p,0,bytes);live[p]=bytes;return p;}
static void kfree_data(void *p,size_t bytes){assert(live.at(p)==bytes);live.erase(p);free(p);}
static void PE_parse_boot_argn(const char *name,void *p,size_t size){
 assert(size==sizeof(int));
 if(!strcmp(name,"yukino-hfsx-gpu")){
  *static_cast<int *>(p)=scenario.rfind("prebuilt_",0)==0;
  return;
 }
 *static_cast<int *>(p)=!strcmp(name,"mali-test")?enabled:!strcmp(name,"yukino-root-rw")?writable:probe;
}
static int vnode_open(const char *path,int flags,int mode,int,vnode_t *out,void *){
 assert(flags&O_NOFOLLOW);*out=nullptr;auto i=fs.names.find(path);
 if(i!=fs.names.end()){
  if(i->second->type!=VREG)return ELOOP;
  if(flags&O_EXCL)return EEXIST;
 }else{
  if(!(flags&O_CREAT))return ENOENT;
  if(fail("create",path))return EIO;
  auto &node=fs[path];node.mode=mode;node.created=true;i=fs.names.find(path);
 }
 *out=i->second;++(*out)->refs;++opens;record("open",*out);return 0;
}
static int vnode_close(vnode_t vp,int,void *){assert(vp->refs>=1);--vp->refs;++closes;record("close",vp);return fail("close",vp->path,vp)?EIO:0;}
static File rootdir;
static int vnode_lookup(const char *path,int flags,vnode_t *out,void *){
 assert(flags&VNODE_LOOKUP_NOFOLLOW);auto i=fs.names.find(path);if(i==fs.names.end())return ENOENT;
 *out=i->second;++(*out)->refs;record("lookup",*out);return 0;
}
static int vnode_get(vnode_t vp){assert(vp->refs>=1);++vp->refs;return 0;}
static vnode_t vnode_getparent(vnode_t){rootdir.path="/usr/lib";++rootdir.refs;return &rootdir;}
static void vnode_put(vnode_t vp){assert(vp->refs>=1);--vp->refs;}
static int VNOP_REMOVE(vnode_t,vnode_t vp,struct componentname *cn,int,void *){
 std::string path="/usr/lib/"+std::string(cn->cn_nameptr,cn->cn_namelen);
 auto i=fs.names.find(path);if(i==fs.names.end()||i->second!=vp)return ENOENT;
 if(fail("remove",path,vp))return EIO;
 record("remove",vp);++removes;fs.names.erase(i);return 0;
}
static int vnode_vtype(vnode_t vp){return vp->type;}
static int vnode_mount(vnode_t vp){return vp->mount;}
static int VNOP_EXCHANGE(vnode_t target,vnode_t stage,int,void *){
 if((scenario=="cache_exchange_fail"||scenario=="upgrade_exchange_fail"||scenario=="panvk_exchange_fail"))return EIO;
 assert(target->path!="/usr/lib/libpearl-panvk.dylib");
 ++exchanges;target->bytes.swap(stage->bytes);std::swap(target->mode,stage->mode);std::swap(target->uid,stage->uid);std::swap(target->gid,stage->gid);return 0;
}
static int vnode_getattr(vnode_t vp,vnode_attr *a,void *){if(fail("getattr",vp->path,vp))return EIO;a->va_data_size=vp->bytes.size();a->va_uid=vp->uid;a->va_gid=vp->gid;a->va_mode=vp->mode;record("getattr",vp);return 0;}
static int vnode_setattr(vnode_t vp,vnode_attr *a,void *){if(fail("setattr",vp->path,vp))return EIO;vp->uid=a->va_uid;vp->gid=a->va_gid;vp->mode=a->va_mode;record("setattr",vp);return 0;}
static int VNOP_FSYNC(vnode_t vp,int,void *){if(scenario=="sync_fail"||fail("fsync",vp->path,vp))return EIO;record("fsync",vp);return 0;}
static int vn_rdwr(int rw,vnode_t vp,char *bytes,int n,uint64_t offset,int,int flags,void *,int *resid,void *){
 assert(flags&IO_NOAUTH);*resid=0;
 if(rw==UIO_READ){
  if(fail("read",vp->path,vp))return EIO;
  assert(offset+n<=vp->bytes.size());memcpy(bytes,vp->bytes.data()+offset,n);
  if(fail("short_read",vp->path,vp))*resid=1;
  record("read",vp);return 0;
 }
 assert(flags&IO_SYNC);++writes;if(scenario=="write_fail")return EIO;
 if(fail("write",vp->path,vp))return EIO;
 if(scenario=="short_write"||fail("short_write",vp->path,vp)){*resid=1;--n;}
 vp->bytes.resize(offset+n);memcpy(vp->bytes.data()+offset,bytes,n);
 if(fail("corrupt",vp->path,vp))vp->bytes.at(n/2)^=1;
 record("write",vp);return 0;
}
static pearl_gpu_asset assets[8];static std::vector<unsigned char> compressed[8],raw[8];static unsigned asset_count=4;
unsigned pearl_gpu_bundle(const pearl_gpu_asset **out){*out=assets;return scenario=="missing"?0:asset_count;}
unsigned pearl_metal_bundle(const pearl_gpu_asset **out){*out=nullptr;return 0;}
unsigned pearl_launchd_cache(const pearl_gpu_asset **out){*out=nullptr;return 0;}
ACTUAL_ZALLOC
ACTUAL_ZFREE
ACTUAL_DECODE
ACTUAL_SHA256_CORE
ACTUAL_SHA256_FILE_FN
ACTUAL_ROOT_CONSTANTS
ACTUAL_CHECK_FILE
ACTUAL_CHECK_ASSET_FILE
ACTUAL_WRITE_ASSET_FILE
ACTUAL_INSTALL_FILE
ACTUAL_CREATE_FRESH_FILE
ACTUAL_ACTIVATE_FILE
ACTUAL_ACTIVATE_CACHE
ACTUAL_UPGRADE_TEST
ACTUAL_UPGRADE_ROOT
ACTUAL_UNLINK_PATH
ACTUAL_CHECK_ASSET_PATH
ACTUAL_CHECK_PANVK_BACKUP
ACTUAL_SYNC_PARENT
ACTUAL_UPGRADE_PANVK
/* Keep both replacement paths linked even when a scenario does not call them. */
static const void *const pearl_installer_references[]={(const void *)&pearl_sha256_file,(const void *)&upgrade_root};
/* The one-shot replacement and portrait paths are device-only; the model stubs them. */
static void remove_previous_gpu_files(void){}
static void disable_portrait_filters(void){}
static void restore_peakpowermanagerd(void){}
static void install_wallpaper_collections(void){}
static int force_write_file(const pearl_gpu_asset*,const unsigned char*){return 0;}
static int replace_fresh_executable(const pearl_gpu_asset*,const char*,const char*){return 0;}
static int restore_launchd_cache(const pearl_gpu_asset*,const unsigned char*){
 assert(false);
 return EINVAL;
}
ACTUAL_INSTALL_LAUNCHD
/* The test filesystem starts with the Metal parent directories available.
 * Directory creation has its own boundary tests; this model exercises file
 * validation/exchange ordering rather than XNU mkdir operations. */
static int ensure_directory_path(const char *path)
{
    assert(!strcmp(path,"/System/Library/Extensions") ||
        !strcmp(path,"/System/Library/Extensions/PearlMetal.bundle"));
    return 0;
}
ACTUAL_INSTALL_METAL
ACTUAL_INSTALL
static std::vector<unsigned char> sha256(const std::vector<unsigned char> &bytes){
 pearl_sha256 sha;unsigned char digest[32];pearl_sha256_init(&sha);
 pearl_sha256_update(&sha,bytes.data(),bytes.size());pearl_sha256_final(&sha,digest);
 return {digest,digest+sizeof(digest)};
}
static void assert_same_file(const File &a,const File &b){
 assert(a.bytes==b.bytes&&a.mode==b.mode&&a.uid==b.uid&&a.gid==b.gid&&a.type==b.type&&a.inode==b.inode);
}
static void assert_balanced(){
 assert(opens==closes&&live.empty()&&!rootdir.refs);
 for(const auto &node:fs.nodes)assert(!node->refs);
}
static size_t first_event(const char *op,const char *path){
 for(size_t i=0;i<events.size();++i)if(events[i].op==op&&events[i].path==path)return i;
 return events.size();
}
static void make_small_bundle(const pearl_gpu_asset &panvk){
 const char *paths[]={"/usr/lib/libpearl-tiny.dylib","/usr/lib/libpearl-panvk.dylib","/usr/libexec/gpu-test","/System/Library/LaunchDaemons/org.pearl.gpu-test.plist"};
 for(unsigned i=0;i<4;++i){
  raw[i].resize(123+i,static_cast<unsigned char>(0x40+i));
  uLongf n=compressBound(raw[i].size());compressed[i].resize(n);
  assert(compress2(compressed[i].data(),&n,raw[i].data(),raw[i].size(),9)==Z_OK);compressed[i].resize(n);
  assets[i]={paths[i],compressed[i].data(),unsigned(n),unsigned(raw[i].size()),i==2?0755U:0644U};
 }
 assets[1]=panvk;asset_count=4;
}
static void exercise_upgrade(bool root,pearl_gpu_asset a,const std::vector<unsigned char> &previous,
 const std::vector<unsigned char> &fresh,const std::string &suffix,const std::vector<unsigned char> &other={}){
 a.path=root?"/usr/libexec/gpu-test":"/usr/lib/libpearl-panvk.dylib";a.mode=root?0755:0644;
 const char *stage=root?PEARL_ROOT_STAGE_PATH:PEARL_PANVK_STAGE_PATH;
 const char *backup=PEARL_PANVK_BACKUP_PATH,*marker=PEARL_PANVK_MARKER_PATH;
 bool via_installer=suffix.rfind("install_",0)==0;
 bool active=suffix.rfind("active",0)==0||via_installer;
 bool missing=suffix=="missing"||suffix=="fresh_install";
 bool success=suffix=="success"||suffix=="active"||suffix=="active_marker_missing"||
  suffix=="active_missing_keep_backup"||suffix=="resume"||suffix=="missing"||suffix=="fresh_install"||suffix=="install_active";
 if(!missing){auto &target=fs[a.path];target.bytes=active?fresh:previous;target.mode=a.mode;target.signature_cached=true;}
 if(suffix=="unknown")fs[a.path].bytes.at(100)^=1;
 if(suffix=="symlink")fs[a.path].type=2;
 if(suffix=="mode")fs[a.path].mode=04755;
 if(suffix=="uid")fs[a.path].uid=501;
 if(suffix=="gid")fs[a.path].gid=20;
 std::map<std::string,File> legacy;
 for(const char *path:{"/usr/lib/libpearl-panvk.dylib.pearl-stage-ra2","/usr/lib/libpearl-panvk.dylib.pearl-backup-ra2","/usr/lib/.pearl-panvk-ra2","/usr/libexec/gpu-test.pearl-stage-v22",
  "/usr/lib/libpearl-panvk.dylib.pearl-stage-ra3","/usr/lib/libpearl-panvk.dylib.pearl-backup-ra3","/usr/lib/.pearl-panvk-ra3","/usr/libexec/gpu-test.pearl-stage-v23",
  "/usr/libexec/gpu-test.pearl-stage-v24","/usr/libexec/gpu-test.pearl-stage-v25-sysapps"}){
  auto &file=fs[path];file.bytes={0x91,0x72,0x53};file.mode=0600;legacy.emplace(path,file);
 }
 if(root){
  if(suffix.rfind("stage_",0)==0||suffix=="cross_mount"||suffix=="resume"){
   if(suffix=="stage_conflict")fs[stage].bytes={1,2,3};
   else if(suffix=="stage_hash"||suffix=="stage_symlink"||suffix=="stage_mode"||suffix=="stage_uid"||suffix=="stage_gid"||suffix=="cross_mount"||suffix=="resume"){
    fs[stage].bytes=fresh;fs[stage].mode=a.mode;
   }
  }
  if(suffix=="exchange_fail")scenario="upgrade_exchange_fail";
 }else{
  if((active&&suffix!="active_marker_missing"&&suffix!="active_missing_keep_backup")||suffix=="marker_old_target"||suffix.rfind("marker_",0)==0){
   fs[marker].bytes=sha256(fresh);fs[marker].mode=0600;
   if(active)fs[a.path].signature_cached=false;
  }
  if(suffix=="active"||suffix=="active_missing_keep_backup"||suffix=="resume"||suffix=="missing"||suffix=="active_stage_conflict"||suffix=="active_backup_conflict"){
   fs[stage].bytes=fresh;fs[stage].mode=0644;fs[backup].bytes=previous;
  }
  if(suffix=="stage_conflict"||suffix=="active_stage_conflict")fs[stage].bytes={1,2,3};
  if(suffix=="backup_conflict"||suffix=="active_backup_conflict")fs[backup].bytes={1,2,3};
  if(suffix=="stage_hash"||suffix=="stage_symlink"||suffix=="stage_mode"||suffix=="stage_uid"||suffix=="stage_gid"||suffix=="cross_mount")fs[stage].bytes=fresh;
  if(suffix=="backup_hash"||suffix=="backup_symlink"||suffix=="backup_mode"||suffix=="backup_uid"||suffix=="backup_gid"||suffix=="backup_cross_mount")fs[backup].bytes=previous;
  if(suffix=="backup_fresh_conflict")fs[backup].bytes=fresh;
  if(suffix=="backup_previous_mismatch"){assert(!other.empty());fs[backup].bytes=other;}
 }
 if(suffix=="stage_hash")fs[stage].bytes.at(100)^=1;
 if(suffix=="stage_symlink")fs[stage].type=2;
 if(suffix=="stage_mode")fs[stage].mode=0666;
 if(suffix=="stage_uid")fs[stage].uid=501;
 if(suffix=="stage_gid")fs[stage].gid=20;
 if(suffix=="cross_mount")fs[stage].mount=1;
 if(suffix=="backup_hash")fs[backup].bytes.at(100)^=1;
 if(suffix=="backup_symlink")fs[backup].type=2;
 if(suffix=="backup_mode")fs[backup].mode=0666;
 if(suffix=="backup_uid")fs[backup].uid=501;
 if(suffix=="backup_gid")fs[backup].gid=20;
 if(suffix=="backup_cross_mount")fs[backup].mount=1;
 if(suffix=="marker_conflict"||suffix=="active_marker_conflict"||suffix=="install_marker_conflict")fs[marker].bytes.at(0)^=1;
 if(suffix=="marker_symlink"||suffix=="active_marker_symlink")fs[marker].type=2;
 if(suffix=="marker_mode"||suffix=="active_marker_mode")fs[marker].mode=0644;
 if(suffix=="marker_uid"||suffix=="active_marker_uid")fs[marker].uid=501;
 if(suffix=="marker_gid"||suffix=="active_marker_gid")fs[marker].gid=20;
 auto add_fault=[&](const char *op,const char *path,unsigned nth=1,bool new_only=false){faults.push_back({op,path,nth,0,new_only});};
 for(const auto &part:std::vector<std::pair<std::string,const char *>>{{"stage",stage},{"backup",backup},{"target",a.path},{"marker",marker}}){
  for(const auto &op:std::vector<std::string>{"create","read","write","getattr","setattr","fsync","close"}){
   if(suffix==part.first+"_"+op+"_fail")add_fault(op.c_str(),part.second,1,part.first=="target"&&op!="create");
  }
  if(suffix==part.first+"_short_write")add_fault("short_write",part.second);
  if(suffix==part.first+"_short_read")add_fault("short_read",part.second,1,part.first=="target");
  if(suffix==part.first+"_corrupt")add_fault("corrupt",part.second);
 }
 if(suffix=="previous_read_fail")add_fault("read",a.path);
 if(suffix=="previous_short_read")add_fault("short_read",a.path);
 if(suffix=="unlink_fail")add_fault("remove",a.path);
 if(suffix=="parent_before_fail")add_fault("fsync","/usr/lib",1);
 if(suffix=="parent_target_fail")add_fault("fsync","/usr/lib",2);
 if(suffix=="parent_marker_fail")add_fault("fsync","/usr/lib",3);
 if(suffix=="rollback_write_fail"){
  add_fault("write",a.path,1,true);add_fault("write",a.path,2,true);
 }
 std::map<std::string,File> seeded;
 for(const auto &entry:fs.names)if(entry.first!=a.path)seeded.emplace(entry.first,*entry.second);
 File before;if(!missing)before=fs.at(a.path);
 int result;
 if(via_installer){
  make_small_bundle(a);pearl_gpu_install();
  result=fs.count("/System/Library/LaunchDaemons/org.pearl.gpu-test.plist")?0:EEXIST;
 }else result=root?upgrade_root(&a):upgrade_panvk(&a,fresh.data());
 if(success){
  assert(!result&&fs.at(a.path).bytes==fresh&&fs.at(a.path).mode==a.mode&&!fs.at(a.path).uid&&!fs.at(a.path).gid);
  if(root){
   assert(exchanges==(active?0U:1U));if(exchanges)assert(fs.at(stage).bytes==previous);
  }else{
   assert(!exchanges&&!fs.at(a.path).signature_cached&&fs.at(marker).bytes==sha256(fresh)&&fs.at(marker).mode==0600);
   if(!active||suffix=="active_marker_missing"||suffix=="active_missing_keep_backup"){
    assert(fs.at(a.path).inode!=before.inode&&fs.at(stage).bytes==fresh);
    if(!missing)assert(fs.at(backup).bytes==(suffix=="active_marker_missing"?fresh:previous));
   }else assert(fs.at(a.path).inode==before.inode);
   if(removes){
    auto removed=first_event("remove",a.path);
    assert(first_event("read",stage)<removed&&first_event("fsync",stage)<removed);
    assert(first_event("read",backup)<removed&&first_event("fsync",backup)<removed);
    assert_same_file(*fs.nodes.at(before.inode-1),before);
    assert(fs.nodes.at(before.inode-1)->signature_cached);
   }
  }
  auto inode=fs.at(a.path).inode;auto written=writes,removed=removes,exchanged=exchanges;
  assert(!(root?upgrade_root(&a):upgrade_panvk(&a,fresh.data())));
  assert(fs.at(a.path).bytes==fresh&&fs.at(a.path).inode==inode&&writes==written&&removes==removed&&exchanges==exchanged);
 }else{
  assert(result&&!exchanges);
  if(suffix=="rollback_write_fail"){
   assert(removes&&fs.at(backup).bytes==previous&&!fs.count(marker));
  }else{
   assert(!missing&&fs.at(a.path).bytes==before.bytes&&fs.at(a.path).mode==before.mode&&fs.at(a.path).uid==before.uid&&fs.at(a.path).gid==before.gid);
   if(!removes)assert(fs.at(a.path).inode==before.inode);
   else assert(fs.at(backup).bytes==before.bytes&&fs.at(backup).mode==0644&&!fs.at(backup).uid&&!fs.at(backup).gid&&!fs.count(marker));
  }
  for(const auto &entry:seeded)assert_same_file(fs.at(entry.first),entry.second);
  if(!root&&removes&&suffix!="rollback_write_fail"){
   auto retained=fs.at(backup);faults.clear();
   assert(!upgrade_panvk(&a,fresh.data())&&fs.at(a.path).bytes==fresh&&fs.at(marker).bytes==sha256(fresh));
   assert_same_file(fs.at(backup),retained);
  }
 }
 for(const auto &entry:legacy)assert_same_file(fs.at(entry.first),entry.second);
 assert_balanced();
}
int main(int argc,char **argv){
 assert(argc==2||argc==4||argc==5||argc==6);scenario=argv[1];
 if(scenario.rfind("digest_",0)==0){
  const char *path="/System/Library/Extensions/PearlMetal.bundle/PearlMetal";
  const char *stage="/System/Library/Extensions/PearlMetal.bundle/PearlMetal.stage";
  const std::vector<unsigned char> old={1,2,3}, fresh={4,5,6};
  auto digest=sha256(old);
  std::vector<unsigned char> packed(compressBound(fresh.size()));
  uLongf size=packed.size();
  assert(compress2(packed.data(),&size,fresh.data(),fresh.size(),9)==Z_OK);
  const pearl_gpu_asset original={path,nullptr,0,unsigned(old.size()),0755};
  const pearl_gpu_asset updated={stage,packed.data(),unsigned(size),unsigned(fresh.size()),0755};
  auto &target=fs[path];
  target.mode=0755;
  target.bytes=old;
  if(scenario=="digest_appended")target.bytes.push_back(0);
  if(scenario=="digest_wrong")target.bytes[0]=9;
  if(scenario=="digest_owner")target.uid=501;
  const auto previous=target.bytes;
  int error=activate_checked_file(path,&original,&updated,digest.data());
  if(scenario=="digest_success"){
   assert(!error&&target.bytes==fresh&&fs.at(stage).bytes==old&&exchanges==1);
   assert(!activate_checked_file(path,&original,&updated,digest.data())&&exchanges==1);
  }else{
   assert(error==EEXIST&&target.bytes==previous&&!fs.count(stage)&&!exchanges&&!writes);
  }
  assert_balanced();
  return 0;
 }
 if(argc>=4){
  std::ifstream packed_file(argv[2],std::ios::binary),raw_file(argv[3],std::ios::binary);
  std::vector<unsigned char> packed{std::istreambuf_iterator<char>(packed_file),{}},expected{std::istreambuf_iterator<char>(raw_file),{}},decoded(expected.size());
  assert(!packed.empty()&&!expected.empty());
  if(argc>=5)decoded.resize(std::stoul(argv[4]));
  pearl_gpu_asset a{"",packed.data(),unsigned(packed.size()),unsigned(decoded.size()),0644};
  if(scenario.rfind("panvk_",0)==0||scenario.rfind("root_",0)==0){
   bool root=scenario.rfind("root_",0)==0;
   assert(!decode_asset(&a,decoded.data()));
   std::vector<unsigned char> other;
   if(argc==6){std::ifstream f(argv[5],std::ios::binary);other.assign(std::istreambuf_iterator<char>(f),{});}
   exercise_upgrade(root,a,expected,decoded,scenario.substr(root?5:6),other);return 0;
  }
  assert(!decode_asset(&a,decoded.data())&&decoded==expected&&live.empty());return 0;
 }
 bool v16=scenario.rfind("v16_",0)==0;if(v16)scenario="v15_"+scenario.substr(4);
 bool v15=scenario.rfind("v15_",0)==0;if(v15)scenario="v13_"+scenario.substr(4);
 bool v13=scenario.rfind("v13_",0)==0;if(v13)scenario="v12_"+scenario.substr(4);
 bool v12=scenario.rfind("v12_",0)==0;if(v12)scenario="v11_"+scenario.substr(4);
 bool v11=scenario.rfind("v11_",0)==0;if(v11)scenario="v10_"+scenario.substr(4);
 bool v10=scenario.rfind("v10_",0)==0;if(v10)scenario="v9_"+scenario.substr(4);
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
 if(v3)paths[7]=v16?"/usr/libexec/gpu-test.pearl-v16-original":v15?"/usr/libexec/gpu-test.pearl-v15-original":v13?"/usr/libexec/gpu-test.pearl-v13-original":v12?"/usr/libexec/gpu-test.pearl-v12-original":v11?"/usr/libexec/gpu-test.pearl-v11-original":v10?"/usr/libexec/gpu-test.pearl-v10-original":v9?"/usr/libexec/gpu-test.pearl-v9-original":v8?"/usr/libexec/gpu-test.pearl-v8-original":v7?"/usr/libexec/gpu-test.pearl-v7-original":v6?"/usr/libexec/gpu-test.pearl-v6-original":v5?"/usr/libexec/gpu-test.pearl-v5-original":v4?"/usr/libexec/gpu-test.pearl-v4-original":"/usr/libexec/gpu-test.pearl-v3-original";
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
 const unsigned previous=registrar?7:6;const char *upgrade_stage=v16?"/usr/libexec/gpu-test.pearl-stage-v17":v15?"/usr/libexec/gpu-test.pearl-stage-v16":v13?"/usr/libexec/gpu-test.pearl-stage-v14":v12?"/usr/libexec/gpu-test.pearl-stage-v13":v11?"/usr/libexec/gpu-test.pearl-stage-v12":v10?"/usr/libexec/gpu-test.pearl-stage-v11":v9?"/usr/libexec/gpu-test.pearl-stage-v10":v8?"/usr/libexec/gpu-test.pearl-stage-v9":v7?"/usr/libexec/gpu-test.pearl-stage-v8":v6?"/usr/libexec/gpu-test.pearl-stage-v7":v5?"/usr/libexec/gpu-test.pearl-stage-v6":v4?"/usr/libexec/gpu-test.pearl-stage-v5":v3?"/usr/libexec/gpu-test.pearl-stage-v4":registrar?"/usr/libexec/gpu-test.pearl-stage-v3":"/usr/libexec/gpu-test.pearl-stage-v2";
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
 if(scenario=="prebuilt_present"||scenario=="prebuilt_wrong_owner"){
  File &marker=fs["/private/etc/pearl-hfsx-gpu-v1"];
  marker.mode=0644;
  if(scenario=="prebuilt_wrong_owner")marker.uid=501;
 }
 pearl_gpu_install();
 if(scenario.rfind("prebuilt_",0)==0){
  const bool bypass=scenario=="prebuilt_present";
  assert(bool(fs.count(paths[0]))!=bypass);
  assert((writes==0)==bypass);
  assert_balanced();
  return 0;
 }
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
  assert(fs.size()==6&&writes==6);
  for(unsigned i=0;i<4;++i)assert(fs.at(paths[i]).bytes==raw[i]&&fs.at(paths[i]).mode==assets[i].mode&&!fs.at(paths[i]).uid);
  assert(fs.at(PEARL_PANVK_STAGE_PATH).bytes==raw[1]&&fs.at(PEARL_PANVK_MARKER_PATH).bytes==sha256(raw[1]));
  pearl_gpu_install();assert(writes==6); // Exact existing assets and marker are read, never overwritten.
 }else{
  assert(!fs.count(paths[3]));
  if(scenario=="conflict")assert((fs.at(paths[1]).bytes==std::vector<unsigned char>{1,2,3}));
  if(scenario=="bad_path"||scenario=="bad_mode"||scenario=="bad_bound"||scenario=="missing"||scenario=="disabled"||scenario=="readonly"||scenario=="wrong_probe"||scenario=="alloc_fail"||scenario=="inflate_alloc_fail")assert(!writes&&fs.empty());
 }
 assert(opens==closes&&live.empty()&&!rootdir.refs);for(auto &f:fs.nodes)assert(!f->refs);
}
