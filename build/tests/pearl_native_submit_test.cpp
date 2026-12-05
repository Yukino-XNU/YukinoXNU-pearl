/* Exercise the production wrapper: ring wrap, reserved registers, cache-before-fence ordering. */
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
constexpr unsigned kJobSlots=16,kJobBytes=128,kNoSlot=~0u;
static unsigned post_mode,post_argument,short_queries,doorbells,barriers;static bool no_slot,no_cs;
struct Mem{uint8_t *kva;};
struct RingInput{uint64_t insert,extract;};struct RingOutput{uint64_t extract;uint32_t active;};
struct JobRec{uint64_t seq,va;uint32_t size,flush;};
struct Queue{Mem ring;uint32_t ringSize;uint64_t insert,seqno;JobRec rec[8];};
struct Hw{Mem iface[4];};struct Group{unsigned queues,csg;Hw *hw;Queue q[4];uint64_t syncVa;};
struct SlotView{};struct Control{uint32_t features;};struct CsView{Control *ctl;};
static Control control;
static bool slotView(unsigned,SlotView &){return !no_slot;}
static bool csView(SlotView &,unsigned,CsView &c){c.ctl=&control;return !no_cs;}
static bool PE_parse_boot_argn(const char *name,void *out,size_t n){
 assert(n==sizeof(unsigned));
 auto *value=static_cast<unsigned *>(out);
 if(!strcmp(name,"mali-pre"))return false;
 if(!strcmp(name,"mali-postflush")){
  if(post_argument!=1&&post_argument!=3)return false;
  *value=post_argument==1;
  return true;
 }
 assert(!strcmp(name,"mpf"));++short_queries;
 if(post_argument==0)return false;
 *value=post_argument!=4;
 return true;
}
constexpr unsigned kDoorbell0=0x80000;
static void gpuWrite(unsigned address,unsigned value){assert(address==kDoorbell0+0x10000&&value==1);++doorbells;}
ACTUAL_FLUSH
ACTUAL_SUBMIT
static void execute(const uint64_t *stream,unsigned regs){
 uint32_t r[256];for(unsigned i=0;i<256;++i)r[i]=0xa5a50000+i;
 uint32_t cpu[1024],dirty[1024];for(unsigned i=0;i<1024;++i)cpu[i]=0xdeadbeef;
 bool called=false,work_done=false,flush_pending=false,post_wait=false,fence=false;
 unsigned post_flushes=0;
 for(unsigned i=0;i<kJobSlots;++i){uint64_t ins=stream[i];unsigned op=ins>>56,dst=(ins>>48)&255;
  if(op==1||op==2){assert(dst>=regs-4&&dst<regs);r[dst]=uint32_t(ins);if(op==1){assert(dst+1<regs);r[dst+1]=(ins>>32)&0xffff;}}
  else if(op==32){called=true;for(unsigned j=0;j<1024;++j)dirty[j]=j*j+7;}
  else if(op==3){unsigned mask=(ins>>16)&0xffff;if(called&&mask==255)work_done=true;if(flush_pending&&(mask&1)){memcpy(cpu,dirty,sizeof(cpu));flush_pending=false;post_wait=true;}}
  else if(op==36){unsigned id=(ins>>40)&255;assert(id>=regs-4&&id<regs);if(called){assert(work_done&&(ins&0xfff)==0x11&&r[id]==0);assert(((ins>>48)&15)==0);flush_pending=true;++post_flushes;}}
  else if(op==51){unsigned address=(ins>>40)&255,value=(ins>>32)&255;assert(address==regs-4&&value==regs-2&&r[value]==1&&r[value+1]==0&&called&&work_done);fence=true;if(post_mode){assert(post_wait&&!flush_pending&&post_flushes==1);for(unsigned j=0;j<1024;++j)assert(cpu[j]==j*j+7);}else{assert(!post_wait&&!post_flushes);for(unsigned j=0;j<1024;++j)assert(cpu[j]==0xdeadbeef);}}
  else assert(op==0||op==47);
 }
 assert(fence);for(unsigned i=0;i<regs-4;++i)assert(r[i]==0xa5a50000+i);
}
int main(int argc,char **argv){
 assert(argc==2);post_argument=unsigned(atoi(argv[1]));assert(post_argument<=4);
 post_mode=post_argument==1||post_argument==2;
 alignas(8) uint8_t ring[272],iface[8192]={};memset(ring,0xcc,sizeof(ring));
 Hw hw{};hw.iface[0].kva=iface;Group g{};g.queues=1;g.csg=0;g.hw=&hw;g.syncVa=0x7ff000000000;g.q[0].ring={ring+8};g.q[0].ringSize=256;
 auto *out=reinterpret_cast<RingOutput *>(iface+4096);auto *in=reinterpret_cast<RingInput *>(iface);
 for(unsigned regs:{8U,16U,96U}){
  control.features=(regs-1)|(8U<<8);g.q[0].insert=192;out->extract=192;
  for(unsigned n=0;n<20;++n){uint64_t before=g.q[0].insert,seq=0;unsigned bell=doorbells,barrier=barriers;assert(groupSubmit(g,0,0x20000000,64,123,&seq));assert(seq==g.q[0].seqno&&doorbells==bell+1&&barriers==barrier+2&&in->insert==before+128);
   uint64_t stream[16];for(unsigned j=0;j<16;++j)memcpy(&stream[j],g.q[0].ring.kva+((before+j*8)&255),8);execute(stream,regs);out->extract=in->insert;
  }
 }
 for(unsigned i=0;i<8;++i)assert(ring[i]==0xcc&&ring[264+i]==0xcc);
 uint64_t seq=99;unsigned bell=doorbells;assert(!groupSubmit(g,1,0,64,0,&seq));g.csg=kNoSlot;assert(!groupSubmit(g,0,0,64,0,&seq));g.csg=0;
 no_slot=true;assert(!groupSubmit(g,0,0,64,0,&seq));no_slot=false;no_cs=true;assert(!groupSubmit(g,0,0,64,0,&seq));no_cs=false;
 control.features=6|(8<<8);assert(!groupSubmit(g,0,0,64,0,&seq));control.features=95|(8<<8);out->extract=g.q[0].insert-256;assert(!groupSubmit(g,0,0,64,0,&seq));assert(seq==99&&doorbells==bell);
 // A partially consumed wrapper leaves only 120 free bytes: distinguish
 // genuine backpressure without modifying sequence, ring or doorbell state.
 uint8_t before[sizeof ring];memcpy(before,ring,sizeof ring);unsigned prior_barriers=barriers;
 bool full=false;out->extract=g.q[0].insert-136;
 assert(!groupSubmit(g,0,0x20000000,64,0,&seq,&full)&&full&&seq==99);
 assert(!memcmp(before,ring,sizeof ring)&&doorbells==bell&&barriers==prior_barriers);
 out->extract+=8;
 uint64_t prior_seq=g.q[0].seqno;
 assert(groupSubmit(g,0,0x20000000,64,0,&seq,&full)&&!full&&seq==prior_seq+1&&doorbells==bell+1);
 memcpy(before,ring,sizeof ring);bell=doorbells;prior_barriers=barriers;seq=99;full=true;
 out->extract=g.q[0].insert+8;
 assert(!groupSubmit(g,0,0x20000000,64,0,&seq,&full)&&!full&&seq==99);
 assert(!memcmp(before,ring,sizeof ring)&&doorbells==bell&&barriers==prior_barriers);
 out->extract=g.q[0].insert-256;control.features=6|(8<<8);full=true;
 assert(!groupSubmit(g,0,0x20000000,64,0,&seq,&full)&&!full);
 assert(short_queries==(post_argument!=1&&post_argument!=3));
 puts("PASS: actual groupSubmit 60 wrapped jobs,8/16/96 registers, only last4 clobbered, cache clean+wait before system fence, increment restored1, no-flush control retains stale data; rejected paths/ring guards");
}
