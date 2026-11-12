/* Runs the production m3c test over a bounded ABI/CS model. No GPU MMIO. */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <lk/mali_uapi.h>
#include <lk/pearl_clear.h>
using IOReturn=unsigned;
constexpr unsigned kIOReturnSuccess=0,kShaderPresent=0;
static void *kernel_task;
static bool gPoisoned;
static std::string scenario;
static unsigned allocated,submits,destroyed,closed,unmapped;
static std::vector<uint32_t> storage[4];
struct Binding {uint64_t va,size;} bindings[4];
struct KMap {volatile uint32_t *p;};
struct IOUserClient {void clientClose(){++closed;for(auto &s:storage)s.clear();}void release(){}};
static IOUserClient client;
struct Service {unsigned newUserClient(void *,void *,unsigned,IOUserClient **out){*out=&client;return 0;}} service;
static Service *gService=&service;
static unsigned gpu(unsigned){return 0x130013;}
static bool kmapType(IOUserClient *,unsigned handle,KMap &m){assert(handle&&handle<=allocated);m.p=storage[handle-1].data();return true;}
static void kunmap(KMap &m){if(m.p)++unmapped;m.p=nullptr;}
static uint8_t *address(uint64_t va,unsigned bytes){
 for(unsigned i=0;i<allocated;++i)if(va>=bindings[i].va&&va+bytes<=bindings[i].va+bindings[i].size)
  return reinterpret_cast<uint8_t *>(storage[i].data())+va-bindings[i].va;
 assert(!"unmapped GPU address");return nullptr;
}
static void execute(const mali_group_submit_in &job){
 assert(!(job.cs_va&63));assert(job.cs_size==152);++submits;
 uint32_t r[96]={};bool rendered=false,fenced=false;
 for(unsigned off=0;off<job.cs_size;off+=8){
  uint64_t instruction;memcpy(&instruction,address(job.cs_va+off,8),8);
  unsigned op=instruction>>56,reg=(instruction>>48)&255;
  if(op==1){assert(reg+1<96);r[reg]=instruction;r[reg+1]=(instruction>>32)&65535;}
  else if(op==2){assert(reg<96);r[reg]=instruction;}
  else if(op==7){
   auto *fb=reinterpret_cast<uint32_t *>(address(r[40]&~63U,192));
   auto *rt=fb+32;unsigned w=(fb[8]&65535)+1,h=(fb[8]>>16)+1;
   assert(!r[41]&&fb[4]==0x10029000);assert(rt[8]&&rt[10]>=w*4);
   for(unsigned y=0;y<h;++y)for(unsigned x=0;x<w;++x)
    *reinterpret_cast<uint32_t *>(address(rt[8]+y*rt[10]+x*4,4))=rt[12];
   if(scenario=="pixel")*address(rt[8]+(h-1)*rt[10]+(w-1)*4,1)=0;
   if(scenario=="padding")*address(rt[8]+w*4,1)=0;
   if(scenario=="future")*address(0x10040000,1)=0;
   rendered=true;
  }else if(op==0x26){
   unsigned a=(instruction>>40)&255,v=(instruction>>32)&255;assert(rendered&&!r[a+1]);
   auto *sync=reinterpret_cast<uint32_t *>(address(r[a],8));sync[0]=r[v];sync[1]=0;
   if(scenario=="marker")sync[0]=0;
   if(scenario=="error")sync[1]=1;
   if(scenario=="sync_guard")*reinterpret_cast<uint32_t *>(address(r[a]+8,4))=0;
   fenced=true;
  }else assert(op==3||op==0x17||op==0x22||op==0x24);
 }
 assert(rendered&&fenced);
}
static unsigned kcall(IOUserClient *,unsigned selector,const void *in,unsigned,void *out,unsigned){
 switch(selector){
 case MALI_VM_CREATE:static_cast<mali_vm_create_out *>(out)->vm=1;break;
 case MALI_BO_CREATE:{assert(allocated<4);auto &i=*static_cast<const mali_bo_create_in *>(in);
  storage[allocated].resize(i.size/4);auto &o=*static_cast<mali_bo_create_out *>(out);o.handle=++allocated;o.size=i.size;break;}
 case MALI_VM_BIND:{auto &i=*static_cast<const mali_vm_bind_in *>(in);assert(i.bo&&i.bo<=allocated);
  bindings[i.bo-1]={i.va,i.size};break;}
 case MALI_GROUP_CREATE:static_cast<mali_group_create_out *>(out)->group=1;break;
 case MALI_GROUP_SUBMIT:execute(*static_cast<const mali_group_submit_in *>(in));static_cast<mali_group_submit_out *>(out)->seqno=submits;break;
 case MALI_FENCE_WAIT:if(scenario=="timeout")return 1;static_cast<mali_fence_wait_out *>(out)->done_seqno=submits;static_cast<mali_fence_wait_out *>(out)->signaled=1;break;
 case MALI_GROUP_DESTROY:++destroyed;break;
 default:assert(!"unexpected ABI call");
 }return 0;
}
#define KIN(c,s,i) kcall(c,s,&(i),sizeof(i),nullptr,0)
#define KINOUT(c,s,i,o) kcall(c,s,&(i),sizeof(i),&(o),sizeof(o))
ACTUAL_FRAGMENT
int main(int argc,char **argv){
 assert(argc==2);scenario=argv[1];bool result=m3c();
 assert(result==(scenario=="success"));assert(closed==1&&unmapped==4);
 assert(gPoisoned==(scenario=="timeout"));assert(destroyed==(scenario=="timeout"?0U:1U));
 assert(submits==(scenario=="success"?3U:1U));
}
