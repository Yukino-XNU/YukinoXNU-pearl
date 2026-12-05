/* SPDX-License-Identifier: MIT */
/* IOKit boundary model; lifecycle/serialization methods come from production. */
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>
using IOReturn=int;using task_t=void *;using mach_vm_address_t=uint64_t;
using user_addr_t=uint64_t;using IOOptionBits=unsigned;
enum {kIOReturnSuccess=0,kIOReturnNoMemory=-1,kIOReturnVMError=-2,
      kIOReturnNoSpace=-3,kIOReturnNotFound=-4};
enum {YUKINO_SURFACE_RESULT_SIZE=0xa68,YUKINO_SURFACE_TIMESTAMPS=0x800,
      kIOMapAnywhere=1,kIOMapReadOnly=2};
struct IOLock {bool locked=false;};
static void IOLockLock(IOLock *l){assert(!l->locked);l->locked=true;}
static void IOLockUnlock(IOLock *l){assert(l->locked);l->locked=false;}
struct OSObject {
    unsigned refs=1;
    virtual ~OSObject()=default;
    virtual bool init(){return true;}
    virtual void free(){}
    void retain(){assert(refs);++refs;}
    void release(){assert(refs);if(!--refs){free();delete this;}}
};
#define OSSafeReleaseNULL(p) do{if(p){(p)->release();(p)=nullptr;}}while(0)
#define OSTypeAlloc(t) new t
static bool failAllocation,failMapping,failArray;
static void *IOMallocZeroData(size_t n){if(failAllocation){failAllocation=false;return nullptr;}return calloc(1,n);}
static void IOFreeData(void *p,size_t){std::free(p);}
static void IOLog(const char *,...){}
static std::set<uint64_t> liveMaps;
struct IOMemoryMap:OSObject {
    std::vector<uint8_t> bytes;
    IOMemoryMap():bytes(4096,0xa5){liveMaps.insert(getAddress());}
    uint64_t getAddress(){return reinterpret_cast<uint64_t>(bytes.data());}
    void free() override {assert(liveMaps.erase(getAddress())==1);}
};
struct IOMemoryDescriptor {
    uint8_t bytes[4096]{};
    IOMemoryMap *createMappingInTask(task_t,unsigned,IOOptionBits){
        if(failMapping){failMapping=false;return nullptr;}return new IOMemoryMap;
    }
    void *getBytesNoCopy(){return bytes;}
    size_t getLength(){return sizeof(bytes);}
    size_t writeBytes(unsigned,const void *,size_t n){return n;}
};
struct OSArray {
    std::vector<OSObject *> objects;
    unsigned getCount(){return objects.size();}
    OSObject *getObject(unsigned n){return objects.at(n);}
    bool setObject(OSObject *o){if(failArray){failArray=false;return false;}o->retain();objects.push_back(o);return true;}
    void removeObject(unsigned n){OSObject *o=objects.at(n);objects.erase(objects.begin()+n);o->release();}
};
struct yukino_surface_plane {uint32_t width,height,bytesPerRow,offset,size;uint16_t bytesPerElement;uint8_t elementWidth,elementHeight;};
struct YukinoSurface:OSObject {
    uint32_t id=7,width=16,height=16,bytesPerRow=64,offset=0,pixelFormat=0x42475241,allocSize=4096;
    uint16_t bytesPerElement=4;uint8_t elementWidth=1,elementHeight=1;
    uint32_t cacheMode=0,planeCount=0,parentID=0;
    yukino_surface_plane planes[20]{};IOOptionBits mapCache=0;
    IOMemoryDescriptor storage,shared;IOMemoryDescriptor *memory=&storage,*state=&shared;
};
static uint32_t *yukino_surface_use(YukinoSurface *s){return reinterpret_cast<uint32_t *>(s->shared.bytes+0x18);}
static int lk_surface_use_adjust(uint32_t *,unsigned,int){return 0;}
struct YukinoSurfaceRef:OSObject {
    YukinoSurface *surface=nullptr;IOMemoryMap *data=nullptr,*state=nullptr;
    bool detached=false;uint8_t useCategories=0;
    void free() override;
};
static std::set<YukinoSurfaceRef *> reverseMaps;
static void yukino_surface_mapping_add(YukinoSurfaceRef *r,task_t){assert(reverseMaps.insert(r).second);}
static void yukino_surface_mapping_remove(YukinoSurfaceRef *r){reverseMaps.erase(r);}
struct IOExternalMethodArguments {
    void *structureOutput=nullptr;uint32_t structureOutputSize=0;
    IOMemoryDescriptor *structureOutputDescriptor=nullptr;uint32_t structureOutputDescriptorSize=0;
};
struct IOSurfaceRootUserClient {
    IOLock lock;OSArray array;IOLock *fLock=&lock;OSArray *fRefs=&array;task_t fTask=nullptr;
    YukinoSurfaceRef *findRef(uint32_t,unsigned *,bool=false);
    IOReturn addRef(YukinoSurface *,YukinoSurfaceRef **,bool *);
    IOReturn returnSurface(YukinoSurface *,IOExternalMethodArguments *);
    IOReturn trapDetach(void *,void *,void *,void *,void *,void *);
    IOReturn trapRelease(void *,void *,void *,void *,void *,void *);
    IOReturn trapIncrementUse(void *,void *,void *,void *,void *,void *){return 0;}
    IOReturn trapDecrementUse(void *,void *,void *,void *,void *,void *){return 0;}
    IOReturn trapLock(void *,void *,void *,void *,void *,void *){return 0;}
    IOReturn trapUnlock(void *,void *,void *,void *,void *,void *){return 0;}
};
using IOTrap=IOReturn(IOSurfaceRootUserClient::*)(void *,void *,void *,void *,void *,void *);
struct IOExternalTrap {void *target;IOTrap func;};
ACTUAL_FUNCTIONS
ACTUAL_TRAPS
static IOReturn trap(IOSurfaceRootUserClient &c,unsigned index,uint32_t id=7){
    return (c.*yukino_surface_traps[index].func)(reinterpret_cast<void *>(uintptr_t(id)),nullptr,nullptr,nullptr,nullptr,nullptr);
}
struct Result {
    uint8_t bytes[YUKINO_SURFACE_RESULT_SIZE]{};
    IOExternalMethodArguments args{bytes,sizeof(bytes),nullptr,0};
    uint64_t at(unsigned n){uint64_t v;memcpy(&v,bytes+n,8);return v;}
};
static void bulkRead(uint64_t state){
    assert(liveMaps.count(state));uint8_t attachments[0x70];
    memcpy(attachments,reinterpret_cast<void *>(state+0x30),sizeof(attachments));
    assert(attachments[0]==0xa5);
}
static void empty(IOSurfaceRootUserClient &c,YukinoSurface *s){
    assert(!c.fRefs->getCount()&&liveMaps.empty()&&reverseMaps.empty()&&s->refs==1);
}
int main(){
    auto *s=new YukinoSurface;
    IOSurfaceRootUserClient c;
    // Stock framework: a port reply of -1 increments its cached client. Only
    // the last userspace reference runs the detach/release pair.
    for(unsigned round=0;round<300;++round){
        Result a,b;assert(!c.returnSurface(s,&a.args));
        assert(a.at(0)!=~0ULL&&liveMaps.size()==2);
        assert(!c.returnSurface(s,&b.args));assert(b.at(0)==~0ULL);
        assert(c.fRefs->getCount()==1&&liveMaps.size()==2);
        unsigned clientReferences=2;--clientReferences;
        assert(clientReferences==1);bulkRead(a.at(8));
        assert(!--clientReferences);assert(!trap(c,4));
        // Cleanup callbacks still run before trap 5.
        bulkRead(a.at(8));assert(liveMaps.count(a.at(0)));
        assert(!trap(c,5));empty(c,s);
    }
    // Lookup between detach and release gets its own data AND state mappings.
    Result old,fresh,reused;assert(!c.returnSurface(s,&old.args));
    assert(!trap(c,4));bulkRead(old.at(8));
    assert(!c.returnSurface(s,&fresh.args));
    assert(fresh.at(0)!=~0ULL&&fresh.at(0)!=old.at(0)&&fresh.at(8)!=old.at(8));
    assert(c.fRefs->getCount()==2&&liveMaps.size()==4);
    assert(!trap(c,5));bulkRead(fresh.at(8));
    assert(!c.returnSurface(s,&reused.args)&&reused.at(0)==~0ULL);
    assert(!trap(c,4)&&!trap(c,5));empty(c,s);
    // Failed new serialization must remove its own mapping, leaving an older
    // detached mapping valid for its outstanding cleanup callback.
    Result before,failed;assert(!c.returnSurface(s,&before.args));assert(!trap(c,4));
    failAllocation=true;assert(c.returnSurface(s,&failed.args)==kIOReturnNoMemory);
    assert(c.fRefs->getCount()==1);bulkRead(before.at(8));
    assert(!trap(c,5));empty(c,s);
    failMapping=true;Result noMap;assert(c.returnSurface(s,&noMap.args)==kIOReturnVMError);empty(c,s);
    failArray=true;Result noSlot;assert(c.returnSurface(s,&noSlot.args)==kIOReturnNoMemory);empty(c,s);
    // Constructor failure may send only trap 5; duplicate release is refused.
    Result constructor;assert(!c.returnSurface(s,&constructor.args));
    assert(!trap(c,5));empty(c,s);assert(trap(c,5)==kIOReturnNotFound);
    s->release();return 0;
}
