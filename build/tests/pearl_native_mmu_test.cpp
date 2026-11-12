/* Actual allocator, mapping and MMU-publication routines with 16 KiB CPU pages. */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using IOOptionBits=unsigned;using IOByteCount=size_t;
constexpr unsigned kIODirectionInOut=1,kIOMemoryMapperNone=2,kIOMemoryPhysicallyContiguous=4,kIOMapInhibitCache=8,kIOReturnSuccess=0;
constexpr size_t PAGE_MASK=16383;constexpr unsigned PAGE_SHIFT=14;
constexpr unsigned kIOMapAnywhere=16,kIOMapWriteCombineCache=32;
static void *kernel_task;static uint64_t nextPa=0x50000000;
struct IOMemoryMap {uint8_t *p;size_t size;uintptr_t getVirtualAddress(){return reinterpret_cast<uintptr_t>(p);}size_t getLength(){return size;}void release(){assert(!"fixture releases mappings at end");}};
static std::vector<IOMemoryMap *> maps;
struct IOBufferMemoryDescriptor;
static std::vector<IOBufferMemoryDescriptor *> allocations;
struct IOBufferMemoryDescriptor {
 uint8_t *p,*backing;size_t size;uint64_t pa;bool dirty=true;
 static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *,IOOptionBits flags,size_t bytes,uint64_t){
  assert(!(flags&kIOMapInhibitCache));
  assert(!(bytes&16383));auto *m=new IOBufferMemoryDescriptor;
  m->p=static_cast<uint8_t *>(aligned_alloc(16384,bytes));assert(m->p);m->size=bytes;m->pa=nextPa;nextPa+=bytes;
  m->backing=static_cast<uint8_t *>(aligned_alloc(16384,bytes));assert(m->backing);memset(m->backing,0xdd,bytes);memset(m->p,0xcc,bytes);allocations.push_back(m);return m;
 }
 unsigned prepare(){return 0;}unsigned complete(){return 0;}
 uint64_t getPhysicalSegment(unsigned,IOByteCount *len,unsigned){*len=size;return pa;}
 void *getBytesNoCopy(){return p;}
 IOMemoryMap *createMappingInTask(void *,unsigned,unsigned flags){assert(flags==(kIOMapAnywhere|kIOMapWriteCombineCache));auto *m=new IOMemoryMap{backing,size};maps.push_back(m);return m;}
 void release(){assert(!"all live descriptors released by fixture at end");}
};
static void cpuDmaDrain(void *p,size_t size){
 for(auto *m:allocations)if(m->p==p){assert(size==m->size);memcpy(m->backing,m->p,size);m->dirty=false;return;}
 assert(!"drain must cover the original WB allocation");
}
static void pmap_set_cache_attributes(unsigned ppn,unsigned attr){
 assert(attr==6&&ppn>=(0x50000000>>14));
 for(auto *m:allocations)if((uint64_t(ppn)<<14)>=m->pa&&(uint64_t(ppn)<<14)<m->pa+m->size){assert(!m->dirty);return;}
 assert(!"page is not owned");
}
struct Mem {IOBufferMemoryDescriptor *md;uint8_t *kva;uint64_t pa;size_t size;IOMemoryMap *mapping=nullptr;};
constexpr unsigned kPtMore=4;constexpr size_t kPtChunk=65536;
struct Vm {Mem pool;size_t used;Mem more[kPtMore];unsigned moreCount;};
constexpr uint64_t kPtePage=3,kPteTable=3;
struct Ctx {Vm pt;uint64_t kernelNext;};
static bool ctxFlush(Ctx &){return true;}
ALLOCATE
VM_INIT
TABLE_KVA
PT_NEW
PT_MAP
VM_MAP
CTX_BIND
KERNEL_VA
static uint64_t walk(Vm &vm,uint64_t va){
 uint64_t *table=reinterpret_cast<uint64_t *>(vm.pool.kva);
 for(unsigned level=0;level<4;++level){
  uint64_t entry=table[(va>>(39-level*9))&511];if(!(entry&1))return 0;
  if(level==3)return (entry&0x0000fffffffff000ULL)+(va&4095);
  assert((entry&3)==3);table=reinterpret_cast<uint64_t *>(tableKva(vm,entry&0x0000fffffffff000ULL));assert(table);
 }return 0;
}
static bool dirtyTables;static unsigned publications,mmioWrites;
static void publishTables(){assert(dirtyTables);dirtyTables=false;++publications;}
constexpr unsigned kAsLockaddr=0x10,kAsCommand=0x18,kAsTranstab=0,kAsMemattr=8,kAsTranscfg=0x30;
constexpr unsigned kAsCmdLock=2,kAsCmdFlushMem=5,kAsCmdUpdate=1;
constexpr uint64_t kMemAttr=0x4c4c4c4c9c4c9f4cULL;
static unsigned asReg(unsigned as,unsigned off){return 0x2400+as*64+off;}
static bool asReady(unsigned){assert(!dirtyTables);return true;}
static bool asCommand(unsigned,unsigned){assert(!dirtyTables);++mmioWrites;return true;}
static void gpuWrite64(unsigned,uint64_t){assert(!dirtyTables);++mmioWrites;}
AS_ENABLE
AS_FLUSH
int main(){
 Ctx a{};a.kernelNext=0x7ff000000000ULL;assert(vmInit(a.pt,16));
 Mem code{},sync{},rings[3]{};assert(memAlloc(code,8192)&&code.size==8192&&code.md->size==16384);
 assert(ctxBind(a,0x20020000,code,0x440));
 assert(walk(a.pt,0x20021900)==code.pa+0x1900);assert(!walk(a.pt,0x20022000));
 assert(memAlloc(sync,4096)&&sync.size==4096&&sync.md->size==16384);
 uint64_t sv=ctxKernelVa(a,4096);assert(ctxBind(a,sv,sync,0x440));
 assert(walk(a.pt,sv)==sync.pa&&!walk(a.pt,sv+4096));
 for(unsigned i=0;i<3;++i){
  assert(memAlloc(rings[i],4096));uint64_t va=ctxKernelVa(a,4096);assert(va==sv+(i+1)*8192);
  assert(ctxBind(a,va,rings[i],0x440));assert(walk(a.pt,va+4095)==rings[i].pa+4095);
  assert(!walk(a.pt,va+4096));assert(walk(a.pt,sv)==sync.pa);
 }
 assert(!ptMap(a.pt,sv,code.pa,0x440));assert(walk(a.pt,sv)==sync.pa);
 Ctx b{};b.kernelNext=sv;assert(vmInit(b.pt,16));Mem other{};assert(memAlloc(other,8192));
 assert(ctxBind(b,0x20020000,other,0x440));
 assert(walk(b.pt,0x20021900)==other.pa+0x1900&&walk(a.pt,0x20021900)==code.pa+0x1900);
 dirtyTables=true;assert(asEnable(1,a.pt.pool.pa));assert(!dirtyTables&&publications==1&&mmioWrites);
 dirtyTables=true;assert(asFlushAll(1));assert(!dirtyTables&&publications==2);
 // Delayed eviction of allocator WB contents must not erase a live root.
 for(auto *m:allocations)if(m->dirty)memcpy(m->backing,m->p,m->size);
 assert(walk(a.pt,0x20021900)==code.pa+0x1900&&walk(b.pt,0x20021900)==other.pa+0x1900);
 for(auto *m:maps)delete m;
 for(auto *m:allocations){free(m->p);free(m->backing);delete m;}
 puts("Native MMU: CPU16KiB/GPU4KiB bounds, unmapped guards, overlap refusal, distinct roots, publication-before-MMIO PASS");
}
