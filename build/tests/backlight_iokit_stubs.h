/* SPDX-License-Identifier: MIT; minimal host IOKit harness, not a hardware model. */
#pragma once
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnUnsupported, kIOReturnNotReady };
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
    static OSNumber *withNumber(unsigned long long n, unsigned) { return new OSNumber(n); }
    uint32_t unsigned32BitValue() { return (uint32_t)value; }
    uint64_t unsigned64BitValue() { return value; }
};
class OSDictionary : public OSObject {
    std::map<std::string, OSObject *> contents;
public:
    ~OSDictionary() override { for (auto &p : contents) p.second->release(); }
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
    bool setObject(const char *key, OSObject *o) {
        if (!o) return false;
        o->retain();
        auto p = contents.find(key);
        if (p != contents.end()) p->second->release();
        contents[key] = o; return true;
    }
    OSObject *getObject(const char *key) {
        auto p = contents.find(key); return p == contents.end() ? nullptr : p->second;
    }
};
static OSObject trueObject;
static OSObject *kOSBooleanTrue = &trueObject;
static void (*testPropertyHook)();
class IOService : public OSObject {
    OSDictionary *properties = OSDictionary::withCapacity(4);
public:
    ~IOService() override { properties->release(); }
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    virtual IOReturn setProperties(OSObject *) { return kIOReturnUnsupported; }
    bool attach(IOService *) { retain(); return true; }
    void detach(IOService *) { release(); }
    void registerService() {}
    bool setProperty(const char *k, OSObject *v) {
        if(testPropertyHook){auto fn=testPropertyHook;testPropertyHook=nullptr;fn();}
        return properties->setObject(k, v);
    }
    OSObject *getProperty(const char *k) { return properties->getObject(k); }
};
using IOLock = std::mutex;
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *p) { delete p; }
inline void IOLockLock(IOLock *p) { p->lock(); }
inline void IOLockUnlock(IOLock *p) { p->unlock(); }
class IOTimerEventSource;
static IOTimerEventSource *testTimer;
class IOTimerEventSource : public OSObject {
    OSObject *owner;
    void (*action)(OSObject *, IOTimerEventSource *);
public:
    bool pending = false;
    unsigned delay = 0;
    static IOTimerEventSource *timerEventSource(OSObject *o, void (*a)(OSObject *, IOTimerEventSource *)) {
        auto *t = new IOTimerEventSource; t->owner = o; t->action = a; testTimer = t; return t;
    }
    void setTimeoutMS(unsigned ms) { pending = true; delay = ms; }
    void cancelTimeout() { pending = false; }
    void fire() { assert(pending); pending = false; action(owner, this); }
};
class IOWorkLoop : public OSObject {
public:
    static IOWorkLoop *workLoop() { return new IOWorkLoop; }
    int addEventSource(IOTimerEventSource *) { return kIOReturnSuccess; }
    void removeEventSource(IOTimerEventSource *) {}
};
static uint64_t testTime = 0;
inline uint64_t mach_absolute_time() { return testTime * 1000000; }
inline void absolutetime_to_nanoseconds(uint64_t n, uint64_t *out) { *out = n; }
