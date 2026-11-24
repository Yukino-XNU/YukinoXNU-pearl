/* InterfaceNamer registry adapter for our already attached BSD Wi-Fi ifnet. */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>

class IONetworkStack : public IOService {
    OSDeclareDefaultStructors(IONetworkStack);
    uint64_t interfaceID;
    unsigned interfaceUnit;
    bool active;
public:
    bool initialize(uint64_t id,unsigned unit) {
        interfaceID=id;interfaceUnit=unit;active=false;return id&&init();
    }
    bool start(IOService *provider) override {
        if(!IOService::start(provider))return false;
        setProperty("IOUserClientClass","YukinoNetworkStackUserClient");
        active=true;registerService();return true;
    }
    void stop(IOService *provider) override {active=false;IOService::stop(provider);}
    IOReturn setProperties(OSObject *object) override {
        if(!active)return kIOReturnNotReady;
        if(IOUserClient::clientHasPrivilege(current_task(),kIOClientPrivilegeAdministrator)!=kIOReturnSuccess)
            return kIOReturnNotPrivileged;
        OSDictionary *dict=OSDynamicCast(OSDictionary,object);
        if(!dict||dict->getCount()!=3)return kIOReturnBadArgument;
        OSNumber *command=OSDynamicCast(OSNumber,dict->getObject("IONetworkStackUserCommand"));
        OSNumber *unit=OSDynamicCast(OSNumber,dict->getObject("IOInterfaceUnit"));
        OSData *identity=OSDynamicCast(OSData,dict->getObject("IORegistryEntryID"));
        if(!command||!unit||!identity||identity->getLength()!=sizeof(uint64_t))return kIOReturnBadArgument;
        uint64_t id=0;__builtin_memcpy(&id,identity->getBytesNoCopy(),sizeof(id));
        uint64_t opcode=command->unsigned64BitValue(),requested=unit->unsigned64BitValue();
        if(opcode>1||requested>0xffffU)return kIOReturnUnsupported;
        if(id!=interfaceID)return kIOReturnNotFound;
        /* Commands 0/1 request a fixed or lowest available unit. BSD owns
         * the existing name; acknowledge only requests that name this ifnet. */
        if((opcode==0&&requested!=interfaceUnit)||(opcode==1&&requested>interfaceUnit))
            return kIOReturnExclusiveAccess;
        IOLog("YukinoXNU: IONetworkStack named existing interface id=%llu unit=%u command=%llu\n",
            (unsigned long long)id,interfaceUnit,(unsigned long long)opcode);
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(IONetworkStack,IOService);

class YukinoNetworkStackUserClient : public IOUserClient {
    OSDeclareDefaultStructors(YukinoNetworkStackUserClient);
public:
    bool initWithTask(task_t task,void *security,UInt32 type,OSDictionary *properties) override {
        return type==0&&task&&clientHasPrivilege(security,kIOClientPrivilegeAdministrator)==kIOReturnSuccess&&
            IOUserClient::initWithTask(task,security,type,properties);
    }
    IOReturn setProperties(OSObject *object) override {
        IONetworkStack *owner=OSDynamicCast(IONetworkStack,getProvider());
        return owner?owner->setProperties(object):kIOReturnNotReady;
    }
    IOReturn clientClose(void) override {terminate();return kIOReturnSuccess;}
};
OSDefineMetaClassAndStructors(YukinoNetworkStackUserClient,IOUserClient);

static IONetworkStack *networkStack;
extern "C" int yukino_wifi_stack_start(void *provider,uint64_t id,unsigned unit)
{
    if(networkStack||!provider||!id)return -1;
    IONetworkStack *service=new IONetworkStack;
    if(!service)return -1;
    if(!service->initialize(id,unit)||!service->attach((IOService *)provider)){
        service->release();return -1;
    }
    if(!service->start((IOService *)provider)){
        service->detach((IOService *)provider);service->release();return -1;
    }
    networkStack=service;
    IOLog("YukinoXNU: IONetworkStack published for existing BSD interface unit=%u\n",unit);
    return 0;
}
extern "C" void yukino_wifi_stack_stop(void)
{
    if(!networkStack)return;
    IOService *provider=networkStack->getProvider();
    networkStack->stop(provider);networkStack->terminate();
    networkStack->detach(provider);networkStack->release();networkStack=NULL;
}
