/*
MIT License

Copyright (c) 2026 dipa-studio

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

 * iOS 16.7 ABI selectors and DER state format adapted from ios-sweet
 * 45263bee51df, patch 0038 and 0055. This is an opt-in unprotected test
 * service, not SEP, persistent key storage or a cryptographic provider.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <lk/xnu_user_memory.h>
#include <lk/xnu_keybag_state.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

class AppleKeyStore : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore);
public:
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleKeyStore, IOService);
bool AppleKeyStore::start(IOService *provider)
{
    int ios=0,test=0;
    if(!PE_parse_boot_argn("yukino-ios-userland",&ios,sizeof(ios)) || ios!=1 ||
       !PE_parse_boot_argn("yukino-aks-test",&test,sizeof(test)) || test!=1 ||
       !IOService::start(provider))return false;
    setProperty(kIOUserClientClassKey,"AppleKeyStoreUserClient");
    registerService();
    IOLog("YukinoXNU: AppleKeyStore test service, no passcode (MKB=3); no SEP or protected keys\n");
    return true;
}
class AppleKeyStoreUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient);
    bool administrator,audit,state_logged;
public:
    bool initWithTask(task_t,void *,UInt32,OSDictionary *) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,
                           OSObject *,void *) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleKeyStoreUserClient,IOUserClient);
bool AppleKeyStoreUserClient::initWithTask(task_t task,void *security,UInt32 type,OSDictionary *props)
{
    if(type || !task || !IOUserClient::initWithTask(task,security,type,props))return false;
    char name[32]={0};proc_name(proc_selfpid(),name,sizeof(name));
    administrator=clientHasPrivilege(task,kIOClientPrivilegeAdministrator)==kIOReturnSuccess ||
        !strcmp(name,"securityd");
    int enabled=0;PE_parse_boot_argn("yukino-aks-audit",&enabled,sizeof(enabled));
    audit=enabled==1;state_logged=false;
    if(audit){
        IOLog("YukinoXNU: AKS client %s mode=%s\n",name,administrator ? "administrator":"state-only");
    }
    return true;
}
IOReturn AppleKeyStoreUserClient::clientClose(void)
{terminate();return kIOReturnSuccess;}
static IOReturn struct_out(IOExternalMethodArguments *a,const void *data,unsigned n)
{
    if(a->structureOutputDescriptor){
        if(a->structureOutputDescriptor->getLength()<n)return kIOReturnNoSpace;
        if(a->structureOutputDescriptor->getLength()>4096)return kIOReturnBadArgument;
        YukinoUserMemory output(a->structureOutputDescriptor,kIODirectionIn);
        if(output.status()!=kIOReturnSuccess)return output.status();
        if(a->structureOutputDescriptor->writeBytes(0,data,n)!=n)return kIOReturnVMError;
        a->structureOutputDescriptorSize=n;
    }else{
        if(!a->structureOutput || a->structureOutputSize<n)return kIOReturnNoSpace;
        memcpy(a->structureOutput,data,n);a->structureOutputSize=n;
    }
    return kIOReturnSuccess;
}
static IOReturn struct_in(IOExternalMethodArguments *a,void *data,unsigned capacity,unsigned *length)
{
    if(a->structureInputDescriptor){
        uint64_t n=a->structureInputDescriptor->getLength();
        if(!n || n>capacity)return kIOReturnBadArgument;
        YukinoUserMemory input(a->structureInputDescriptor,kIODirectionOut);
        if(input.status()!=kIOReturnSuccess)return input.status();
        if(a->structureInputDescriptor->readBytes(0,data,(IOByteCount)n)!=n)return kIOReturnVMError;
        *length=(unsigned)n;
        return kIOReturnSuccess;
    }
    if(!a->structureInput || !a->structureInputSize || a->structureInputSize>capacity)
        return kIOReturnBadArgument;
    memcpy(data,a->structureInput,a->structureInputSize);
    *length=(unsigned)a->structureInputSize;
    return kIOReturnSuccess;
}
static IOReturn state_out(IOExternalMethodArguments *a)
{
    uint8_t data[128];unsigned n=lk_xnu_test_keybag_state(data,sizeof(data));
    if(!n)return kIOReturnNoSpace;
    IOReturn ret=struct_out(a,data,n);
    if(ret==kIOReturnSuccess)a->scalarOutputCount=0;
    return ret;
}
static IOReturn test_wrap_key(IOExternalMethodArguments *a)
{
    if(a->scalarInputCount<2)return kIOReturnBadArgument;
    uint32_t keyclass=(uint32_t)a->scalarInput[1];
    uint8_t in[1024],out[1032];unsigned n=0;
    IOReturn ret=struct_in(a,in,sizeof(in),&n);
    if(ret!=kIOReturnSuccess)return ret;
    out[0]='Y';out[1]='K';out[2]='W';out[3]='1';
    out[4]=(uint8_t)(keyclass & 0xFFU);
    out[5]=(uint8_t)((keyclass >> 8) & 0xFFU);
    out[6]=(uint8_t)((keyclass >> 16) & 0xFFU);
    out[7]=(uint8_t)((keyclass >> 24) & 0xFFU);
    for(unsigned i=0;i<n;++i)
        out[8+i]=(uint8_t)(in[i] ^ (0xA5U ^ ((i*31U + keyclass) & 0xFFU)));
    ret=struct_out(a,out,n+8U);
    if(ret!=kIOReturnSuccess)return ret;
    if(a->scalarOutputCount>=1){a->scalarOutput[0]=keyclass;a->scalarOutputCount=1;}
    return kIOReturnSuccess;
}
static IOReturn test_unwrap_key(IOExternalMethodArguments *a)
{
    if(a->scalarInputCount<2)return kIOReturnBadArgument;
    uint8_t in[1032],out[1024];unsigned n=0;
    IOReturn ret=struct_in(a,in,sizeof(in),&n);
    if(ret!=kIOReturnSuccess)return ret;
    if(n<=8U || in[0]!='Y' || in[1]!='K' || in[2]!='W' || in[3]!='1')
        return kIOReturnInvalid;
    uint32_t keyclass=(uint32_t)in[4] | ((uint32_t)in[5] << 8) |
        ((uint32_t)in[6] << 16) | ((uint32_t)in[7] << 24);
    unsigned plain_len=n-8U;
    for(unsigned i=0;i<plain_len;++i)
        out[i]=(uint8_t)(in[8+i] ^ (0xA5U ^ ((i*31U + keyclass) & 0xFFU)));
    ret=struct_out(a,out,plain_len);
    if(ret==kIOReturnSuccess)a->scalarOutputCount=0;
    return ret;
}
IOReturn AppleKeyStoreUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *a,
        __unused IOExternalMethodDispatch *dispatch,__unused OSObject *target,__unused void *reference)
{
    if(!a || a->asyncWakePort || a->scalarInputCount>8 || a->scalarOutputCount>8 ||
       (a->scalarInputCount && !a->scalarInput) || (a->scalarOutputCount && !a->scalarOutput))
        return kIOReturnBadArgument;
    if(!administrator && !lk_xnu_test_keybag_public_selector(selector)){
        char name[32]={0};proc_name(proc_selfpid(),name,sizeof(name));
        IOLog("YukinoXNU: AKS client %s selector=%u denied (not privileged)\n",name,selector);
        return kIOReturnNotPrivileged;
    }
    switch(selector){
    case 14: // get system bag; handle zero is the test device bag
    case 7:  // lock state: unlocked since boot
    case 103: // notification state is set
        if(a->scalarOutputCount<1)return kIOReturnNoSpace;
        a->scalarOutput[0]=selector==7 ? LK_XNU_TEST_AKS_STATE:selector==103 ? 1:0;
        a->scalarOutputCount=1;a->structureOutputSize=0;return kIOReturnSuccess;
    case 6: // load bag; return non-zero deterministic test handle
        if(a->scalarOutputCount<1)return kIOReturnNoSpace;
        a->scalarOutput[0]=1;
        a->scalarOutputCount=1;a->structureOutputSize=0;return kIOReturnSuccess;
    case 4: // unload bag
        a->scalarOutputCount=0;a->structureOutputSize=0;return kIOReturnSuccess;
    case 10: // wrap key
        return test_wrap_key(a);
    case 11: // unwrap key
        return test_unwrap_key(a);
    case 23: { // get bag uuid (16 bytes, deterministic across reboots)
        static const uint8_t test_uuid[16]={
            0x59,0x55,0x4b,0x49,0x4e,0x4f,0x4b,0x42,
            0x80,0x01,0x50,0x45,0x41,0x52,0x4c,0x01
        };
        IOReturn ret=struct_out(a,test_uuid,sizeof(test_uuid));
        if(ret==kIOReturnSuccess)a->scalarOutputCount=0;
        return ret;
    }
    case 40: // get keyclass / device state
        if(a->scalarOutputCount<1)return kIOReturnNoSpace;
        a->scalarOutput[0]=0;
        a->scalarOutputCount=1;a->structureOutputSize=0;return kIOReturnSuccess;
    case 17:case 35:{
        IOReturn result=state_out(a);
        if(audit && !state_logged){
            state_logged=true;char name[32]={0};proc_name(proc_selfpid(),name,sizeof(name));
            IOLog("YukinoXNU: AKS query %s selector=%u result=0x%x ss=%u sls=%u\n",name,selector,result,
                LK_XNU_TEST_AKS_STATE,LK_XNU_TEST_MKB_NO_PASSCODE);
        }
        return result;
    }
    case 0:case 9:case 12: // open and unlock the unprotected test bag
    case 26:case 27:case 101:case 102:case 55: // volatile assertions/notifications
        a->scalarOutputCount=0;a->structureOutputSize=0;return kIOReturnSuccess;
    default:
        // No create/load/save/lock/wrap/unwrap success without implementation.
        IOLog("YukinoXNU: AKS test selector=%u unsupported\n",selector);
        return kIOReturnUnsupported;
    }
}
