/* SPDX-License-Identifier: MIT; host IOKit boundary for the real sensor driver. */
#pragma once
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

using UInt32 = uint32_t;
using SInt32 = int32_t;
using IOOptionBits = uint32_t;
using IOHIDEventType = uint32_t;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnUnsupported };
enum { kIOHIDEventTypeNULL = 0, kIOHIDEventTypeAmbientLightSensor = 12,
       kIOHIDEventTypeAccelerometer = 13, kIOHIDEventTypeTemperature = 15,
       kIOHIDEventTypeGyro = 20, kIOHIDEventTypeCompass = 21 };
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(C) public: C() = default; private:
#define OSDefineMetaClassAndStructors(C,B)
#define OSTypeAlloc(C) new C()
#define OSDynamicCast(C,p) dynamic_cast<C *>(p)
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p)=nullptr; } } while(0)
#define IOLog(...) std::printf(__VA_ARGS__)

class OSObject {
    unsigned refs = 1;
public:
    virtual ~OSObject() = default;
    virtual void free() {}
    virtual bool init() { return true; }
    void retain() { ++refs; }
    void release() { assert(refs); if (!--refs) { free(); delete this; } }
};
class OSNumber : public OSObject {
    uint64_t value;
public:
    explicit OSNumber(uint64_t n) : value(n) {}
    static OSNumber *withNumber(uint64_t n, unsigned) { return new OSNumber(n); }
    uint64_t unsigned64BitValue() const { return value; }
};
class OSString : public OSObject {
public:
    std::string value;
    explicit OSString(const char *s) : value(s) {}
    static OSString *withCString(const char *s) { return new OSString(s); }
};
class OSDictionary : public OSObject {
    std::map<std::string, OSObject *> contents;
public:
    ~OSDictionary() override { for (auto &p : contents) p.second->release(); }
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
    bool setObject(const char *key, OSObject *o) {
        assert(o); o->retain();
        auto p = contents.find(key);
        if (p != contents.end()) p->second->release();
        contents[key] = o; return true;
    }
    OSObject *getObject(const char *key) const {
        auto p = contents.find(key); return p == contents.end() ? nullptr : p->second;
    }
    unsigned getCount() const { return contents.size(); }
};
class OSArray : public OSObject {
    std::vector<OSObject *> contents;
public:
    ~OSArray() override { for (auto *p : contents) p->release(); }
    static OSArray *withCapacity(unsigned) { return new OSArray; }
    bool setObject(OSObject *object) { assert(object); object->retain(); contents.push_back(object); return true; }
    unsigned getCount() const { return contents.size(); }
    OSObject *getObject(unsigned index) { return contents.at(index); }
};
static OSObject booleanTrue;
static OSObject *kOSBooleanTrue = &booleanTrue;
using IOLock = std::mutex;
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *p) { delete p; }
inline void IOLockLock(IOLock *p) { p->lock(); }
inline void IOLockUnlock(IOLock *p) { p->unlock(); }

class IOService : public OSObject {
    OSDictionary *properties = OSDictionary::withCapacity(8);
protected:
    virtual bool handleOpen(IOService *, IOOptionBits, void *) { return true; }
    virtual void handleClose(IOService *, IOOptionBits) {}
    virtual bool handleIsOpen(const IOService *) const { return false; }
public:
    ~IOService() override { properties->release(); }
    virtual bool start(IOService *) { return true; }
    virtual IOReturn setProperties(OSObject *) { return kIOReturnUnsupported; }
    virtual bool matchPropertyTable(OSDictionary *, SInt32 *) { return true; }
    bool attach(IOService *) { return true; }
    void registerService() {}
    bool setProperty(const char *key, OSObject *value) { return properties->setObject(key, value); }
    bool setProperty(const char *key, const char *value) {
        auto *s = OSString::withCString(value); bool ok = setProperty(key, s); s->release(); return ok;
    }
    bool setProperty(const char *key, unsigned long long value, unsigned bits) {
        auto *n = OSNumber::withNumber(value, bits); bool ok = setProperty(key, n); n->release(); return ok;
    }
    OSObject *getProperty(const char *key) { return properties->getObject(key); }
    bool open(IOService *client) { return handleOpen(client, 0, nullptr); }
    void close(IOService *client) { handleClose(client, 0); }
    static IOService *getResourceService() { static IOService resources; return &resources; }
};

class IOHIDEvent : public OSObject {
    static IOHIDEvent *motion(uint32_t type, uint64_t time, int x, int y, int z, unsigned sequence) {
        auto *e = new IOHIDEvent; e->type=type; e->time=time; e->values[0]=x;
        e->values[1]=y; e->values[2]=z; e->sequence=sequence; return e;
    }
public:
    uint32_t type=0, sequence=0;
    uint64_t time=0;
    int values[3]={0};
    uint32_t level=0;
    IOHIDEventType getType() const { return type; }
    static IOHIDEvent *accelerometerEvent(uint64_t t,int x,int y,int z,unsigned,unsigned,unsigned s) {
        return motion(kIOHIDEventTypeAccelerometer,t,x,y,z,s);
    }
    static IOHIDEvent *gyroEvent(uint64_t t,int x,int y,int z,unsigned,unsigned,unsigned s) {
        return motion(kIOHIDEventTypeGyro,t,x,y,z,s);
    }
    static IOHIDEvent *compassEvent(uint64_t t,int x,int y,int z,unsigned,unsigned,unsigned s) {
        return motion(kIOHIDEventTypeCompass,t,x,y,z,s);
    }
    static IOHIDEvent *ambientLightSensorEvent(uint64_t t,unsigned level) {
        auto *e=motion(kIOHIDEventTypeAmbientLightSensor,t,0,0,0,0); e->level=level; return e;
    }
    static IOHIDEvent *temperatureEvent(uint64_t t,int temperature,unsigned) {
        auto *e=motion(kIOHIDEventTypeTemperature,t,temperature,0,0,0); e->level=(uint32_t)temperature; return e;
    }
};
struct SensorDelivery {
    uint64_t time;
    unsigned type, sequence;
    int values[3];
    uint32_t level;
};
class IOHIDEventService : public IOService {
    std::set<IOService *> clients;
protected:
    bool handleOpen(IOService *client, IOOptionBits, void *) override { return clients.insert(client).second; }
    void handleClose(IOService *client, IOOptionBits) override { clients.erase(client); }
    bool handleIsOpen(const IOService *client) const override { return client ? clients.count(const_cast<IOService *>(client)) : !clients.empty(); }
    virtual UInt32 getProductID() { return 0; }
    virtual OSString *getTransport() { return nullptr; }
    virtual OSString *getProduct() { return nullptr; }
    virtual UInt32 getReportInterval() { return 0; }
    void dispatchEvent(IOHIDEvent *event) {
        deliveries.push_back({event->time,event->type,event->sequence,
                              {event->values[0],event->values[1],event->values[2]},event->level});
    }
public:
    std::vector<SensorDelivery> deliveries;
    bool start(IOService *) override;
    virtual IOHIDEvent *copyEvent(IOHIDEventType, IOHIDEvent *, IOOptionBits) { return nullptr; }
    virtual IOHIDEvent *copyMatchingEvent(OSDictionary *) { return nullptr; }
    virtual UInt32 getPrimaryUsagePage() { return 0; }
    virtual UInt32 getPrimaryUsage() { return 0; }
};

/* Exercise ns/tick conversion with the device's 13 MHz timebase, rather than
 * an identity clock that would miss incorrect IOHID timestamp units. */
static uint64_t testClockTicks;
inline uint64_t mach_absolute_time() { return testClockTicks; }
inline void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) {
    *ns=ticks/13*1000+ticks%13*1000/13;
}
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks) {
    *ticks=ns/1000*13+ns%1000*13/1000;
}
