#!/usr/bin/env python3
"""Exercise the production InterfaceNamer bridge with typed registry objects."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
MODEL=r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
using UInt32=uint32_t;using task_t=void *;using IOReturn=int;
enum {kIOReturnSuccess=0,kIOReturnNotReady=1,kIOReturnNotPrivileged=2,
      kIOReturnBadArgument=3,kIOReturnUnsupported=4,kIOReturnNotFound=5,kIOReturnExclusiveAccess=6};
static const char *kIOClientPrivilegeAdministrator="administrator";
static bool privileged=true,fail_attach=false,fail_start=false;
static task_t current_task(){return (void *)1;}
#define IOLog std::printf
#define OSDeclareDefaultStructors(T)
#define OSDefineMetaClassAndStructors(T,B)
#define OSDynamicCast(T,O) dynamic_cast<T *>(O)
struct OSObject {virtual ~OSObject()=default;void release(){delete this;}};
struct OSNumber:OSObject {uint64_t n;explicit OSNumber(uint64_t value):n(value){}uint64_t unsigned64BitValue(){return n;}};
struct OSData:OSObject {std::vector<unsigned char> b;OSData(const void *p,unsigned n):b((const unsigned char *)p,(const unsigned char *)p+n){}
    unsigned getLength(){return b.size();}const void *getBytesNoCopy(){return b.data();}};
struct OSDictionary:OSObject {std::map<std::string,OSObject *> values;
    unsigned getCount(){return values.size();}OSObject *getObject(const char *key){auto p=values.find(key);return p==values.end()?nullptr:p->second;}};
class IOService:public OSObject {
    IOService *provider=nullptr;
public:
    bool published=false;std::map<std::string,std::string> properties;
    virtual bool init(){return true;}
    virtual bool start(IOService *){return !fail_start;}
    virtual void stop(IOService *){}
    virtual IOReturn setProperties(OSObject *){return kIOReturnUnsupported;}
    bool attach(IOService *p){if(fail_attach)return false;provider=p;return true;}
    void detach(IOService *){provider=nullptr;}IOService *getProvider(){return provider;}
    void registerService(){published=true;}void terminate(){published=false;}
    bool setProperty(const char *key,const char *value){properties[key]=value;return true;}
};
class IOUserClient:public IOService {
public:
    virtual bool initWithTask(task_t,void *,UInt32,OSDictionary *){return true;}
    virtual IOReturn clientClose(){return 0;}
    static IOReturn clientHasPrivilege(void *,const char *){return privileged?0:kIOReturnNotPrivileged;}
};
ACTUAL_SOURCE
int main(){
    IOService provider;
    const uint64_t id=0x1122334455667788ULL;
    assert(yukino_wifi_stack_start(nullptr,id,0)==-1);
    assert(yukino_wifi_stack_start(&provider,0,0)==-1);
    fail_attach=true;assert(yukino_wifi_stack_start(&provider,id,0)==-1&&!networkStack);fail_attach=false;
    fail_start=true;assert(yukino_wifi_stack_start(&provider,id,0)==-1&&!networkStack);fail_start=false;
    assert(yukino_wifi_stack_start(&provider,id,0)==0&&networkStack->published);
    assert(networkStack->properties["IOUserClientClass"]=="YukinoNetworkStackUserClient");
    assert(yukino_wifi_stack_start(&provider,id,0)==-1);
    OSNumber command(0),unit(0);OSData identity(&id,8);OSDictionary request;
    request.values={{"IONetworkStackUserCommand",&command},{"IOInterfaceUnit",&unit},{"IORegistryEntryID",&identity}};
    YukinoNetworkStackUserClient client;
    assert(client.initWithTask((void *)1,(void *)1,0,nullptr));
    assert(!client.initWithTask((void *)1,(void *)1,1,nullptr));
    privileged=false;assert(!client.initWithTask((void *)1,(void *)1,0,nullptr));privileged=true;
    assert(client.setProperties(&request)==kIOReturnNotReady);
    assert(client.attach(networkStack));
    assert(client.setProperties(&request)==kIOReturnSuccess);
    command.n=1;assert(client.setProperties(&request)==kIOReturnSuccess);
    unit.n=1;assert(client.setProperties(&request)==kIOReturnExclusiveAccess);unit.n=0;
    command.n=2;assert(client.setProperties(&request)==kIOReturnUnsupported);command.n=0;
    unit.n=UINT64_MAX;assert(client.setProperties(&request)==kIOReturnUnsupported);unit.n=0;
    uint64_t foreign=id+1;OSData bad_id(&foreign,8);request.values["IORegistryEntryID"]=&bad_id;
    assert(client.setProperties(&request)==kIOReturnNotFound);
    OSData short_id(&id,7);request.values["IORegistryEntryID"]=&short_id;
    assert(client.setProperties(&request)==kIOReturnBadArgument);
    request.values["IORegistryEntryID"]=&identity;
    request.values["IOInterfaceUnit"]=&identity;assert(client.setProperties(&request)==kIOReturnBadArgument);
    request.values["IOInterfaceUnit"]=&unit;
    request.values["unrelated"]=&unit;assert(client.setProperties(&request)==kIOReturnBadArgument);request.values.erase("unrelated");
    privileged=false;assert(client.setProperties(&request)==kIOReturnNotPrivileged);privileged=true;
    networkStack->stop(&provider);assert(client.setProperties(&request)==kIOReturnNotReady);
    client.detach(networkStack);client.clientClose();yukino_wifi_stack_stop();assert(!networkStack);
    yukino_wifi_stack_stop();
    puts("PASS: real naming dictionary, existing BSD identity/unit, privilege/type/bounds gates and bridge lifecycle");
}
'''

class StackTests(unittest.TestCase):
    def test_naming_protocol_and_lifetime(self):
        source=(ROOT/'application/wifi/kernel_stack.cpp').read_text()
        source='\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
        with tempfile.TemporaryDirectory() as tmp:
            path=Path(tmp);(path/'stack.cpp').write_text(MODEL.replace('ACTUAL_SOURCE',source))
            subprocess.run([os.environ.get('HOST_CXX','c++'),'-std=c++17','-Wall','-Wextra','-Werror',
                            '-fsanitize=address,undefined','-g',str(path/'stack.cpp'),'-o',str(path/'stack')],check=True)
            subprocess.run([str(path/'stack')],check=True,timeout=10,
                           env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})

if __name__=='__main__':unittest.main()
