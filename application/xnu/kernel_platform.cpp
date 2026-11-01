/* Native ADT platform glue. Device identity and resources remain in the ADT. */
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <kern/thread.h>
extern "C" int yukino_psci_system(int);

class YukinoPlatformExpert : public IODTPlatformExpert {
    OSDeclareDefaultStructors(YukinoPlatformExpert);
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
    const char *deleteList(void) APPLE_KEXT_OVERRIDE;
    const char *excludeList(void) APPLE_KEXT_OVERRIDE;
    int haltRestart(unsigned int type) APPLE_KEXT_OVERRIDE;
    static void restartTest(void *,wait_result_t);
};

OSDefineMetaClassAndStructors(YukinoPlatformExpert, IODTPlatformExpert);

bool YukinoPlatformExpert::start(IOService *provider)
{
    if (!IODTPlatformExpert::start(provider)) return false;
    registerService();
    IOLog("YukinoXNU: native ADT platform registered\n");
    /* Explicit QEMU RAM-canvas fixture only. Never arm a physical-phone
     * restart from a test argument, and never install a pretend reset hook. */
    int test=0;DTEntry node;const void *value;unsigned length;
    if(PE_parse_boot_argn("yukino-restart-selftest",&test,sizeof(test)) && (test>=1 && test<=3) &&
       SecureDTLookupEntry(NULL,"/yukino-framebuffer",&node)==kSuccess &&
       SecureDTGetProperty(node,"compatible",&value,&length)==kSuccess &&
       length==sizeof("yukino,ram-framebuffer") && !memcmp(value,"yukino,ram-framebuffer",length)){
        thread_t thread;
        if(kernel_thread_start(restartTest,(void *)(uintptr_t)test,&thread)!=KERN_SUCCESS)
            panic("YukinoXNU: reset test thread unavailable");
        thread_deallocate(thread);
    }
    return true;
}

void YukinoPlatformExpert::restartTest(void *arg,wait_result_t)
{
    IOSleep(5000);
    if((uintptr_t)arg==3)panic("YukinoXNU: deliberate panic-halt selftest (QEMU only)");
    unsigned type=(uintptr_t)arg==2 ? kPEHaltCPU:kPERestartCPU;
    IOLog("YukinoXNU: native PEHaltRestart selftest request type=%u\n",type);
    int error=PEHaltRestart(type);
    panic("YukinoXNU: reset selftest unexpectedly returned %d",error);
}

int YukinoPlatformExpert::haltRestart(unsigned int type)
{
    if(type==kPEPanicRestartCPU || type==kPEPanicRestartCPUNoCallouts){
        int hold=0;
        if(PE_parse_boot_argn("yukino-panic-halt",&hold,sizeof(hold)) && hold==1){
            /* Diagnostic stop after XNU collected its panic log. Never return
             * into a damaged kernel or invoke the firmware reset operation. */
            kprintf("YukinoXNU: PANIC HALTED; automatic panic reset blocked\n");
            printf("YukinoXNU: PANIC HALTED; automatic panic reset blocked\n");
            __asm__ volatile("msr daifset, #0xf" ::: "memory");
            for(;;)__asm__ volatile("wfe" ::: "memory");
        }
    }
    switch(type){
    case kPEHaltCPU:case kPEUPSDelayHaltCPU:
    case kPERestartCPU:case kPEPanicRestartCPU:case kPEPanicRestartCPUNoCallouts:{
        int off=type==kPEHaltCPU || type==kPEUPSDelayHaltCPU;
        IOLog("YukinoXNU: PSCI system %s requested type=%u\n",off ? "off":"reset",type);
        int error=yukino_psci_system(off);
        IOLog("YukinoXNU: PSCI system call returned %d; firmware did not complete %s\n",error,off ? "off":"reset");
        return -1;
    }
    default:return IODTPlatformExpert::haltRestart(type);
    }
}

const char *YukinoPlatformExpert::deleteList(void) { return "()"; }
const char *YukinoPlatformExpert::excludeList(void)
{
    return "('chosen', 'defaults', 'cpus', 'options')";
}

void YukinoPlatformExpert::processTopLevel(IORegistryEntry *root)
{
    /* Publish actual CPU nubs without requiring Apple's NVRAM /options node. */
    IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
    if (cpus) {
        createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, NULL));
        cpus->release();
    }
    createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));
    IORegistryEntry *armio=root->childFromPath("arm-io",gIODTPlane);
    if(armio){
        createNubs(this,IODTFindMatchingEntries(armio,kIODTExclusive,"('gic', 'uart0')"));
        armio->release();
    }
}
