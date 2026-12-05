/* Exercise actual groupSubmit, GROUP_SUBMIT dispatch and externalMethod together. */
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
using IOReturn=unsigned;
constexpr unsigned kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnNotAttached=2,kIOReturnNotReady=3,kIOReturnNoSpace=4,kIOReturnNoResources=5;
enum { MALI_DEV_QUERY=0,MALI_GROUP_DESTROY=7,MALI_GROUP_SUBMIT=8,MALI_FENCE_WAIT=9,MALI_LOG=13,MALI_GOP=14,MALI_SELECTOR_COUNT=15 };
constexpr unsigned kJobSlots=16,kJobBytes=128,kNoSlot=~0U,kDoorbell0=0x80000,kMmuIntRaw=0x2020,kAsFaultStatus=0x1c,kAsFaultAddress=0x20;
static unsigned doorbells,barriers,scenario,sleeps,dispatches,activations;
static int gLock;static bool locked,gPoisoned,no_cs;
struct IOExternalMethodArguments { const void *structureInput;uint32_t structureInputSize;void *structureOutput;uint32_t structureOutputSize; };
struct IOExternalMethodDispatch {};struct OSObject {};
struct mali_gop_in { unsigned x; };union mali_gop_out { unsigned x; };
struct mali_fence_wait_in { unsigned x; };struct mali_fence_wait_out { unsigned x; };
struct mali_group_submit_in { uint32_t group,queue;uint64_t cs_va;uint32_t cs_size,latest_flush; };
struct mali_group_submit_out { uint64_t seqno; };
struct Bo { uint64_t *pages;size_t size; };
struct MapRec { uint64_t va,size,boOffset;Bo *bo; };
struct Ctx { uint64_t userVaRange;unsigned as,mapCount;MapRec *maps; };
struct Mem { uint8_t *kva; };
struct RingInput { uint64_t insert,extract; };
struct RingOutput { uint64_t extract;uint32_t active; };
struct JobRec { uint64_t seq,va;uint32_t size,flush; };
struct Queue { Mem ring;uint32_t ringSize;uint64_t insert,seqno;JobRec rec[8]; };
struct Hw { Mem iface[4]; };
struct Group { unsigned id,queues,csg;Hw *hw;Queue q[4];uint64_t syncVa;Mem sync;Ctx *ctx; };
struct SlotView {};struct Control { uint32_t features; };struct CsView { Control *ctl; };
static Control control;
static Group *live_group;
static bool slotView(unsigned,SlotView &){return true;}
static bool csView(SlotView &,unsigned,CsView &c){c.ctl=&control;return !no_cs;}
static bool PE_parse_boot_argn(const char *,void *out,size_t){*static_cast<unsigned *>(out)=1;return true;}
static void gpuWrite(unsigned address,unsigned value){assert(address==kDoorbell0+0x10000&&value==1);++doorbells;}
static unsigned gpu(unsigned){return 0;}
static uint64_t gpu64(unsigned){return 0;}
static unsigned asReg(unsigned,unsigned){return 0;}
ACTUAL_FLUSH
ACTUAL_SUBMIT
class MaliClient {
 public:
 bool closed=false;unsigned boCap=0;Bo **bos=nullptr;uint64_t boSubmits=0;
 Group *groupFor(unsigned id){return id==1?live_group:nullptr;}
 void cpuViewProbe(Group &,const char *){}
 void boTraceFlush(){}
 IOReturn submitError(Group *,const mali_group_submit_in &,IOReturn,bool=false);
 IOReturn dispatch(uint32_t,const uint8_t *,uint32_t,uint8_t *,uint32_t,uint32_t *);
 IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *);
 IOReturn gopCall(const mali_gop_in &,mali_gop_out *,uint32_t *){return kIOReturnSuccess;}
 IOReturn fenceWait(const mali_fence_wait_in &,mali_fence_wait_out *out){out->x=0;return kIOReturnSuccess;}
};
static MaliClient *active;
static int groupActivate(Group &){++activations;return scenario==7&&activations==1?1:0;}
static uint64_t cntvct(){return 0;}
static void IOLockLock(int){assert(!locked);locked=true;}
static void IOLockUnlock(int){assert(locked);locked=false;}
static void IOSleep(unsigned n){
 assert(!locked&&n==1);++sleeps;
 if(scenario==5)active->closed=true;
 else reinterpret_cast<RingOutput *>(live_group->hw->iface[0].kva+4096)->extract=live_group->q[0].insert-128;
}
static void gpuFaultScan(const char *){assert(locked);if(scenario==4)gPoisoned=true;}
static void gpuStallScan(){assert(locked);}
static void armTilerPoll(){assert(locked);}
static void callStatRecord(uint32_t,uint64_t,uint64_t,uint64_t){assert(!locked);}
ACTUAL_MACROS
ACTUAL_ERROR
IOReturn MaliClient::dispatch(uint32_t selector,const uint8_t *in,uint32_t inSize,uint8_t *out,uint32_t outCap,uint32_t *outSize){
 ++dispatches;if(gPoisoned)return kIOReturnNotReady;
 switch(selector){ACTUAL_CASE default:return kIOReturnBadArgument;}
}
ACTUAL_EXTERNAL
int main(int argc,char **argv){
 assert(argc==2);scenario=unsigned(atoi(argv[1]));
 alignas(8) uint8_t ring[272],iface[8192]={},sync[64]={};memset(ring,0xcc,sizeof ring);
 Hw hw{};hw.iface[0].kva=iface;Ctx ctx{0x100000000,1,0,nullptr};Group g{};
 g.id=1;g.queues=1;g.csg=0;g.hw=&hw;g.q[0].ring={ring+8};g.q[0].ringSize=256;g.q[0].insert=256;g.sync={sync};g.syncVa=0x7ff000000000;g.ctx=&ctx;live_group=&g;
 control.features=95|(8<<8);auto *ro=reinterpret_cast<RingOutput *>(iface+4096);ro->extract=120;
 MaliClient c;active=&c;mali_group_submit_in in{1,0,0x20000000,64,0};mali_group_submit_out out{99};
 if(scenario==1)no_cs=true;
 if(scenario==2)gPoisoned=true;
 if(scenario==3)c.closed=true;
 if(scenario==6)in.cs_size=1;
 if(scenario==7)ro->extract=128;
 if(scenario>=8)ro->extract=128;
 uint8_t before[sizeof ring];memcpy(before,ring,sizeof ring);
 IOExternalMethodArguments a{&in,sizeof in,&out,sizeof out};
 if(scenario==8)a.structureOutput=nullptr;
 if(scenario==9)a.structureOutputSize=sizeof out-1;
 if(scenario==10)a.structureOutputSize=0;
 IOReturn r=c.externalMethod(MALI_GROUP_SUBMIT,&a,nullptr,nullptr,nullptr);
 if(scenario==0||scenario==7){
  assert(r==kIOReturnSuccess&&sleeps==1&&dispatches==2&&doorbells==1&&barriers==2);
  assert(g.q[0].seqno==1&&g.q[0].insert==384&&c.boSubmits==1&&out.seqno==1);
 }else{
  assert(r==((scenario==2||scenario==4)?kIOReturnNotReady:scenario==3||scenario==5?kIOReturnNotAttached:scenario==6||scenario>=8?kIOReturnBadArgument:kIOReturnNoSpace));
  assert(sleeps==(scenario==5?1U:0U)&&dispatches==(scenario==3?0U:1U));
  assert(!doorbells&&!barriers&&!g.q[0].seqno&&g.q[0].insert==256&&!c.boSubmits&&out.seqno==99);
  assert(!memcmp(before,ring,sizeof ring));
  if(scenario>=8)assert(!activations);
 }
 assert(!locked);for(unsigned n=0;n<8;++n)assert(ring[n]==0xcc&&ring[n+264]==0xcc);
 puts("PASS: actual ring producer/dispatch/externalMethod retry once after backpressure; invalid/poison/close never publish or overwrite");
}
