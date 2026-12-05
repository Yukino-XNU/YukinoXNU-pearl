// Actual host import methods are inserted by test_pearl_host_import.py.
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
using IOReturn=uint32_t;using IOByteCount=uint64_t;using IOOptionBits=uint32_t;
using SInt64=int64_t;using SInt32=int32_t;using task_t=uintptr_t;
using mach_vm_address_t=uint64_t;using mach_vm_size_t=uint64_t;
using vm_map_offset_t=uint64_t;using vm_map_size_t=uint64_t;
using vm_address_t=uintptr_t;using vm_size_t=uintptr_t;using vm_region_recurse_info_t=int *;
using natural_t=uint32_t;using mach_msg_type_number_t=uint32_t;using kern_return_t=uint32_t;
static constexpr IOReturn kIOReturnSuccess=0,kIOReturnNoMemory=0xe00002bd,
 kIOReturnNotReady=0xe00002d8,kIOReturnNotFound=0xe00002f0,
 kIOReturnBadArgument=0xe00002c2,kIOReturnNoResources=0xe00002be;
static constexpr uint32_t kIODirectionInOut=3,kIODirectionIn=1,kIODirectionOut=2,DRM_PANTHOR_BO_WB_MMAP=2;
static constexpr uint32_t DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED=0x10000,DRM_PANTHOR_VM_BIND_OP_MAP_READONLY=0x20000;
static constexpr uint64_t PANTHOR_MAX_BO_SIZE=1ULL<<30;
static constexpr unsigned PANTHOR_MAX_BOS=4,YUKINO_SURFACE_MAP_LIMIT=8;
static constexpr task_t TASK_NULL=0;
static constexpr kern_return_t KERN_SUCCESS=0;
static constexpr unsigned VM_REGION_SUBMAP_INFO_COUNT_64=32;
static unsigned gpuLock,registryLock,rangeNews,prepareCalls,releases,completes,flushes,vmQueries,miniRefs;
static bool failRwNew,failRoNew,failSubrange;
static IOReturn rwError,roError;
static std::vector<std::string> output;
static task_t current_task(){return 1;}
static int proc_selfpid(){return 58;}
static void *get_task_map(task_t t){assert(t==1);return (void *)1;}
static void IOLockLock(unsigned *lock){assert(!*lock);++*lock;}
static void IOLockUnlock(unsigned *lock){assert(*lock==1);--*lock;}
static void OSAddAtomic(unsigned n,volatile SInt32 *p){*p+=n;}
static void OSAddAtomic64(SInt64 n,volatile SInt64 *p){*p+=n;}
static uint32_t gHostBoSurface,gHostBoWritable,gHostBoReadonly;
static uint64_t gHostBoWritableBytes,gPearlBoBytes,gHostImportFailureReports,gHostImportReadonlyReports;
static uint64_t round_page_64(uint64_t n){return (n+4095)&~4095ULL;}
static void pearl_mali610_flush_dcache(void *,size_t){++flushes;}
struct IOMemoryDescriptor {
 unsigned direction=kIODirectionInOut,released=0,completed=0;
 static IOMemoryDescriptor *withAddressRange(uint64_t,uint64_t,unsigned,task_t);
 // wireVirtual grants DMA read access only for Out; In still requests writes.
 IOReturn prepare(unsigned d){assert(gpuLock==1&&direction==d);++prepareCalls;return d==kIODirectionOut?roError:rwError;}
 void complete(unsigned d){assert(gpuLock==1&&d==direction&&!completed);++completed;++completes;}
 void release(){assert(!released);++released;++releases;}
};
static IOMemoryDescriptor rwMemory,roMemory,subMemory,surfaceMemory;
IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t,uint64_t,unsigned direction,task_t task){
 assert(gpuLock==1&&task==1);++rangeNews;
 if(direction==kIODirectionInOut)return failRwNew?nullptr:&rwMemory;
 assert(direction==kIODirectionIn||direction==kIODirectionOut);roMemory.direction=direction;return failRoNew?nullptr:&roMemory;
}
struct IOSubMemoryDescriptor {
 static IOMemoryDescriptor *withSubRange(IOMemoryDescriptor *md,uint64_t offset,uint64_t size,unsigned direction){
  assert(gpuLock==1&&md==&surfaceMemory&&offset==4096&&size==4096&&direction==kIODirectionInOut);
  return failSubrange?nullptr:&subMemory;
 }
};
struct YukinoSurface {
 unsigned refs=1;uint32_t id=101,allocSize=8192,pixelFormat=0x42475241,cacheMode=2;
 IOMemoryDescriptor *memory=&surfaceMemory;
 bool taggedTryRetain(void *){++refs;return true;}
 void release(){assert(refs>1);--refs;}
};
struct YukinoSurfaceRef {};
ACTUAL_STRUCTS
static unsigned *yukino_surface_lock=&registryLock;
static yukino_surface_mapping gSurfaceMappings[YUKINO_SURFACE_MAP_LIMIT];
struct MiniIOSurface {
 YukinoSurface *yukino=nullptr;uint8_t *kpixels=(uint8_t *)0x10000;void *kbase=(void *)1;
 struct State{uint32_t seed=7;} state;
 State *shared(){return &state;}
};
static MiniIOSurface mini;
static MiniIOSurface *MiniIOSurfaceCopy(uint32_t id){assert(id==101);++miniRefs;return &mini;}
static void MiniIOSurfaceDrop(MiniIOSurface *s){if(s){assert(s==&mini&&miniRefs);--miniRefs;}}
struct panthor_bo {
 IOMemoryDescriptor *memory;void *kva;MiniIOSurface *surface;
 uint64_t size;uint32_t create_flags,last_clean_seed;
 bool imported,host,host_readonly,seed_valid;
};
struct drm_panthor_bo_create_host {uint64_t ptr,size;uint32_t flags=0,pad=0,handle=0;};
struct PearlMali610UserClient {
 panthor_bo slots[PANTHOR_MAX_BOS]={};panthor_bo *fBos=slots;uint32_t fNextBo=0;
 uint32_t fSurfaceBoCount=0,fSurfaceBoHandles[PANTHOR_MAX_BOS]={};
 IOReturn boCreateHost(drm_panthor_bo_create_host *,panthor_host_import_probe *);
 void freeBoLocked(panthor_bo *);
};
#define OSSafeReleaseNULL(p) do{if(p){p->release();p=nullptr;}}while(0)
struct vm_region_submap_info_data_64_t {
 uint32_t protection=3,max_protection=3,user_tag=1,external_pager=0,share_mode=0,
 is_submap=0,user_wired_count=0,pages_resident=1;
};
static kern_return_t vm_region_recurse_64(void *map,vm_address_t *address,vm_size_t *length,
 natural_t *depth,vm_region_recurse_info_t,mach_msg_type_number_t *count){
 assert(!gpuLock&&!registryLock&&map==(void *)1&&*depth==16&&*count==32);++vmQueries;
 *address&=~4095ULL;*length=4096;*depth=0;return 0;
}
static int test_printf(const char *format,...){
 assert(!gpuLock&&!registryLock);char text[1024];va_list args;va_start(args,format);
 int n=vsnprintf(text,sizeof(text),format,args);va_end(args);assert(n>0&&n<(int)sizeof(text));output.emplace_back(text);return n;
}
#define printf test_printf
ACTUAL_FUNCTIONS
#undef printf
int main(){
 YukinoSurface y;YukinoSurfaceRef ref;
 auto reset=[&](){
  gpuLock=registryLock=rangeNews=prepareCalls=releases=completes=flushes=vmQueries=miniRefs=0;
  rwMemory={};roMemory={};subMemory={};failRwNew=failRoNew=failSubrange=false;
  rwError=roError=0;gHostBoSurface=gHostBoWritable=gHostBoReadonly=0;gHostBoWritableBytes=gPearlBoBytes=0;
  gHostImportFailureReports=gHostImportReadonlyReports=0;output.clear();memset(gSurfaceMappings,0,sizeof(gSurfaceMappings));mini.yukino=&y;y.refs=1;
 };
 panthor_host_import_probe probe={};
 auto call=[&](PearlMali610UserClient &c,drm_panthor_bo_create_host &r){gpuLock=1;IOReturn ret=c.boCreateHost(&r,&probe);gpuLock=0;return ret;};
 reset();
 // The IOSurface path still uses the same descriptor pages and skips generic wiring.
 gSurfaceMappings[0]={&ref,1,0x10000,8192,&y};
 {PearlMali610UserClient c;drm_panthor_bo_create_host r{0x11000,4096};
  assert(call(c,r)==0&&r.handle==1&&c.slots[0].memory==&subMemory&&c.slots[0].surface==&mini);
  assert(!rangeNews&&!prepareCalls&&probe.surface_status==0&&y.refs==1&&miniRefs==1&&flushes==1);
  gpuLock=1;c.freeBoLocked(&c.slots[0]);gpuLock=0;assert(!miniRefs&&!gPearlBoBytes&&!completes);
 }
 reset();
 {PearlMali610UserClient c;drm_panthor_bo_create_host r{0x20000,4096};
  assert(call(c,r)==0&&c.slots[0].memory==&rwMemory&&c.slots[0].host&&!c.slots[0].host_readonly);
  assert(probe.surface_status==kIOReturnNotFound&&probe.writable_descriptor&&probe.writable_status==0);
  assert(probe.readonly_status==kIOReturnNotReady&&!probe.readonly_descriptor&&prepareCalls==1);
  assert(!(actual_map_flags(&c.slots[0],0)&DRM_PANTHOR_VM_BIND_OP_MAP_READONLY));
  gpuLock=1;c.freeBoLocked(&c.slots[0]);gpuLock=0;assert(completes==1&&releases==1&&!gPearlBoBytes);
 }
 reset();rwError=2;
 {PearlMali610UserClient c;drm_panthor_bo_create_host r{0x20000,4096};
  assert(call(c,r)==0&&c.slots[0].memory==&roMemory&&c.slots[0].host_readonly);
  assert(probe.writable_status==2&&probe.readonly_status==0&&releases==1&&prepareCalls==2);
  assert(roMemory.direction==kIODirectionOut&&(actual_map_flags(&c.slots[0],0)&DRM_PANTHOR_VM_BIND_OP_MAP_READONLY));
  for(unsigned i=0;i<1000;++i)panthor_host_import_report(&r,&probe,kIOReturnSuccess);
  assert(!vmQueries&&output.size()==16&&gHostImportReadonlyReports==1000&&!gHostImportFailureReports);
  gpuLock=1;c.freeBoLocked(&c.slots[0]);gpuLock=0;assert(completes==1&&releases==2&&!gPearlBoBytes);
 }
 reset();rwError=1;roError=0xe00002e2;
 {PearlMali610UserClient c;drm_panthor_bo_create_host r{0x20000,4096};
  assert(call(c,r)==kIOReturnNoMemory&&!r.handle&&!c.slots[0].memory&&releases==2);
  assert(probe.writable_status==1&&probe.readonly_status==0xe00002e2&&probe.writable_descriptor&&probe.readonly_descriptor);
  for(unsigned i=0;i<1000;++i)panthor_host_import_report(&r,&probe,kIOReturnNoMemory);
  assert(vmQueries==32&&output.size()==64&&gHostImportFailureReports==1000);
  assert(output[0].find("rw=0x1 ro-new=1 ro=0xe00002e2")!=std::string::npos);
 }
 reset();rwError=1;failRoNew=true;
 {PearlMali610UserClient c;drm_panthor_bo_create_host r{0x20000,4096};
  assert(call(c,r)==kIOReturnNoMemory&&releases==1&&prepareCalls==1&&!probe.readonly_descriptor&&probe.readonly_status==kIOReturnNoMemory);
 }
 reset();failRwNew=true;
 {PearlMali610UserClient c;drm_panthor_bo_create_host r{0x20000,4096};
  assert(call(c,r)==kIOReturnNoMemory&&!prepareCalls&&!probe.writable_descriptor&&probe.writable_status==kIOReturnNoMemory);
 }
 reset();
 {PearlMali610UserClient c;drm_panthor_bo_create_host r{~0ULL-4095,4096};
  assert(call(c,r)==kIOReturnBadArgument&&!rangeNews);
  panthor_host_import_report(&r,&probe,kIOReturnBadArgument);assert(!vmQueries);
 }
 reset();
 // Partial overlap must not be reported as a covering mapping, nor count other tasks.
 gSurfaceMappings[0]={&ref,2,0x20000,8192,&y};
 gSurfaceMappings[1]={&ref,1,0x20000,4096,&y};
 gSurfaceMappings[2]={&ref,1,0x24000,8192,&y};
 yukino_surface_address_probe a={};yukino_surface_probe_address(1,0x20000,8192,&a);
 assert(a.occupied==3&&a.task_entries==2&&a.overlapping==1&&!a.covering&&a.surface_id==101&&a.length==4096&&y.refs==1);
 gSurfaceMappings[3]={&ref,1,0x20000,8192,&y};
 yukino_surface_probe_address(1,0x20000,8192,&a);assert(a.overlapping==2&&a.covering==1&&a.length==8192);
 yukino_surface_probe_address(1,~0ULL-4095,4096,&a);assert(!a.occupied&&!a.overlapping);
 assert(!registryLock&&!gpuLock&&output.empty());
 puts("Host import: Out-only source wire, matching completion, real read-only bind flags, exact errors, descriptor cleanup and bounded unlocked reports PASS");
}
