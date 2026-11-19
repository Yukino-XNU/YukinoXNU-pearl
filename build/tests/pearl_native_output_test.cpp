/* Exercise production resource-creation cases with malformed reply buffers. */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <lk/mali_uapi.h>
using IOReturn=unsigned;
constexpr unsigned kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnNoResources=2,
 kIOReturnNoMemory=3,kMaxBoHandles=2,kMaxQueues=MALI_MAX_QUEUES,
 kShaderPresent=0x100,kTilerPresent=0x110;
static unsigned creates,slots,added;
struct Ctx { uint32_t id;uint64_t userVaRange; };
struct Bo { uint64_t size; };
struct Group { uint32_t id; };
struct GroupParams {
 unsigned queues,ringSize[kMaxQueues],queuePriority[kMaxQueues];
 uint64_t computeMask,fragmentMask,tilerMask;
 unsigned maxCompute,maxFragment,maxTiler,priority;
};
static Ctx context{1,0x100000000};
static Bo buffer{16384};
static Group group{1};
static Ctx *ctxCreate(uint64_t,void *){++creates;return &context;}
static Bo *boCreate(size_t,void *){++creates;return &buffer;}
static Bo *boCreateHost(void *,uint64_t,uint64_t,void *){++creates;return &buffer;}
static uint64_t gpu64(unsigned){return 1;}
static Group *groupCreate(Ctx &,const GroupParams &,void *,bool){++creates;return &group;}
static int heapCreate(Ctx &,unsigned,unsigned,unsigned,void *,uint64_t *ctx,uint64_t *first){
 ++creates;*ctx=0x2000;*first=0x3000;return 0;
}
ACTUAL_MACROS
class MaliClient {
 public:
 char ownerName[17]="test";
 void *ownerTask=nullptr;
 Bo *bos[kMaxBoHandles]={};
 unsigned boLive=0;
 uint64_t boLiveBytes=0,boPeakBytes=0,boCreated=0,boHostBytes=0;
 unsigned boSlot(){++slots;return 0;}
 void boAdded(Bo *){++added;}
 Ctx *vmFor(unsigned id){return id==1?&context:nullptr;}
 IOReturn dispatch(uint32_t selector,const uint8_t *in,uint32_t inSize,
                   uint8_t *out,uint32_t outCap,uint32_t *outSize){
  switch(selector){ACTUAL_CASES default:return kIOReturnBadArgument;}
 }
};
template<class Input,class Output>
static void exercise(unsigned selector,const Input &input,bool bo=false){
 for(unsigned mode=0;mode<4;++mode){
  MaliClient c;
  creates=slots=added=0;
  Output output;memset(&output,0xa5,sizeof output);
  uint8_t before[sizeof output];memcpy(before,&output,sizeof output);
  uint32_t written=123;
  uint8_t *address=mode==0?nullptr:reinterpret_cast<uint8_t *>(&output);
  unsigned capacity=mode==1?0:mode==2?sizeof output-1:sizeof output;
  IOReturn status=c.dispatch(selector,reinterpret_cast<const uint8_t *>(&input),
                             sizeof input,address,capacity,&written);
  if(mode<3){
   assert(status==kIOReturnBadArgument&&!creates&&!slots&&!added);
   assert(!c.bos[0]&&!c.boCreated&&!c.boLiveBytes&&!c.boHostBytes);
   assert(written==123&&!memcmp(before,&output,sizeof output));
  }else{
   assert(status==kIOReturnSuccess&&creates==1&&written==sizeof output);
   assert(slots==(bo?1U:0U)&&added==(bo?1U:0U));
  }
 }
}
int main(){
 exercise<mali_vm_create_in,mali_vm_create_out>(MALI_VM_CREATE,{0});
 exercise<mali_bo_create_in,mali_bo_create_out>(MALI_BO_CREATE,{16384,0,0},true);
 exercise<mali_bo_create_host_in,mali_bo_create_out>(MALI_BO_CREATE_HOST,{0x10000,16384,0,0},true);
 mali_group_create_in input{};input.vm=1;input.queue_count=1;
 input.compute_core_mask=input.fragment_core_mask=input.tiler_core_mask=1;
 input.max_compute_cores=input.max_fragment_cores=input.max_tiler_cores=1;
 exercise<mali_group_create_in,mali_group_create_out>(MALI_GROUP_CREATE,input);
 mali_heap_create_in heap{};heap.vm=1;heap.initial_chunk_count=1;
 heap.chunk_size=4096;heap.max_chunks=2;
 exercise<mali_heap_create_in,mali_heap_create_out>(MALI_HEAP_CREATE,heap);
 puts("PASS: actual VM/BO/host-BO/group/heap creation rejects invalid replies before allocation or handle-table mutation");
}
