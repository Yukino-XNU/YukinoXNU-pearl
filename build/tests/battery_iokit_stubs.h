#pragma once
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name,base)
#define OSDynamicCast(type,obj) dynamic_cast<type *>(obj)
class OSObject {mutable unsigned refs=1;public:virtual ~OSObject()=default;void retain()const{++refs;}void release()const{if(!--refs)delete this;}};
class OSBoolean:public OSObject {};
inline OSBoolean trueValue,falseValue;
inline auto kOSBooleanTrue=&trueValue;
inline auto kOSBooleanFalse=&falseValue;
class OSSymbol:public OSObject {public:std::string value;explicit OSSymbol(const char *s):value(s){}static OSSymbol *withCString(const char *s){return new OSSymbol(s);}};
class OSNumber:public OSObject {unsigned value;public:explicit OSNumber(unsigned v):value(v){}static OSNumber *withNumber(unsigned v,unsigned bits){assert(bits==32);return new OSNumber(v);}unsigned unsigned32BitValue(){return value;}};
class OSDictionary:public OSObject {public:bool merge(OSDictionary *){return true;}};
class IOService:public OSObject {
    std::map<std::string,OSObject *> entries;OSDictionary dictionary;
public:
    unsigned registrations=0;
    virtual bool init(OSDictionary *){return true;}
    virtual bool start(IOService *){return true;}
    virtual void free(){}
    OSDictionary *getPropertyTable(){return &dictionary;}
    void setProperty(const char *n,OSObject *v){auto i=entries.find(n);if(i!=entries.end())i->second->release();v->retain();entries[n]=v;}
    void setProperty(const char *,const char *){}
    OSObject *getProperty(const char *n){auto i=entries.find(n);return i==entries.end()?nullptr:i->second;}
    void setName(const char *){}
    void registerService(){++registrations;}
    ~IOService(){for(auto &e:entries)e.second->release();}
};
class IOPMPowerSource:public IOService {
public:
    using IOService::init;
    void *properties=nullptr;
    unsigned externalConnectedKey=0,externalChargeCapableKey=0,batteryInstalledKey=0,chargingKey=0,
        warnLevelKey=0,criticalLevelKey=0,currentCapacityKey=0,maxCapacityKey=0,timeRemainingKey=0,
        amperageKey=0,voltageKey=0,cycleCountKey=0;
    bool connected=false,capable=false,charging=false,installed=false,warn=false,critical=false;
    int current=0,maximum=0,amps=0,volts=0,time=0,cycles=0;unsigned updates=0;
    bool init(){properties=this;externalConnectedKey=externalChargeCapableKey=batteryInstalledKey=chargingKey=
        warnLevelKey=criticalLevelKey=currentCapacityKey=maxCapacityKey=timeRemainingKey=
        amperageKey=voltageKey=cycleCountKey=1;return true;}
    void setPSProperty(const OSSymbol *k,OSObject *v){setProperty(k->value.c_str(),v);}
    void setExternalConnected(bool v){connected=v;}bool externalConnected(){return connected;}
    void setExternalChargeCapable(bool v){capable=v;}bool externalChargeCapable(){return capable;}
    void setBatteryInstalled(bool v){installed=v;}
    void setIsCharging(bool v){charging=v;}bool isCharging(){return charging;}
    void setAtWarnLevel(bool v){warn=v;}void setAtCriticalLevel(bool v){critical=v;}
    void setCurrentCapacity(int v){current=v;}int currentCapacity(){return current;}
    void setMaxCapacity(int v){maximum=v;}int maxCapacity(){return maximum;}
    void setTimeRemaining(int v){time=v;}
    void setAmperage(int v){amps=v;}int amperage(){return amps;}
    void setVoltage(int v){volts=v;}void setCycleCount(int v){cycles=v;}
    void updateStatus(){++updates;}
};
class IOTimerEventSource;
class IOWorkLoop:public OSObject {public:static IOWorkLoop *workLoop(){return new IOWorkLoop;}int addEventSource(IOTimerEventSource *){return 0;}void removeEventSource(IOTimerEventSource *){}};
inline IOTimerEventSource *lastTimer;
class IOTimerEventSource:public OSObject {
    OSObject *owner;void (*action)(OSObject *,IOTimerEventSource *);
public:unsigned timeout=0;
    IOTimerEventSource(OSObject *o,void (*f)(OSObject *,IOTimerEventSource *)):owner(o),action(f){}
    static IOTimerEventSource *timerEventSource(OSObject *o,void (*f)(OSObject *,IOTimerEventSource *)){return lastTimer=new IOTimerEventSource(o,f);}
    void setTimeoutMS(unsigned ms){assert(ms==2000);timeout=ms;}
    void cancelTimeout(){timeout=0;}
    void fire(){assert(timeout==2000);action(owner,this);}
};
using DTEntry=void *;
inline constexpr int kSuccess=0,kIOReturnSuccess=0;
inline bool allowFallback=true;
inline bool PE_parse_boot_argn(const char *name,void *out,unsigned size){assert(size==sizeof(int));if(!strcmp(name,"yukino-battery-fallback")){*(int *)out=allowFallback;return true;}return false;}
inline int SecureDTLookupEntry(DTEntry,const char *,DTEntry *){return -1;}
inline int SecureDTGetProperty(DTEntry,const char *,const void **,unsigned *){return -1;}
inline void IOLog(const char *,...){}
[[noreturn]] inline void panic(const char *){std::abort();}
