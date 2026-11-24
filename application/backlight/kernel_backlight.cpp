/* SPDX-License-Identifier: MIT */
/* CoreBrightness's AppleARMBacklight property interface. Hardware I/O runs
 * solely on this service's timer, never on backboardd's request thread. */
#include <lk/pearl_backlight.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>

class AppleARMBacklight : public IOService {
    OSDeclareDefaultStructors(AppleARMBacklight);
    struct pearl_backlight fHardware;
    IOLock *fLock;
    IOWorkLoop *fLoop;
    IOTimerEventSource *fTimer;
    unsigned fUser, fLastLit, fActual, fFrom, fTarget, fDuration;
    uint64_t fStart, fGeneration;
    bool fOff, fFailed, fStopping;
    bool publishLevel(unsigned value);
    void request(unsigned level, unsigned duration, bool power, bool on);
    static void tick(OSObject *, IOTimerEventSource *);
public:
    bool start(IOService *) APPLE_KEXT_OVERRIDE;
    void stop(IOService *) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE;
    void power(bool on) { request(0, on ? 128 : 0, true, on); }
};
OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);
static IOLock *activeLock;
static AppleARMBacklight *active;

static uint64_t nowMS()
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

bool AppleARMBacklight::publishLevel(unsigned value)
{
    OSDictionary *b = OSDictionary::withCapacity(3);
    OSDictionary *p = OSDictionary::withCapacity(1);
    OSNumber *lo = OSNumber::withNumber(0ULL, 32);
    OSNumber *hi = OSNumber::withNumber((unsigned long long)PEARL_BL_MAX, 32);
    OSNumber *v = OSNumber::withNumber((unsigned long long)value, 32);
    bool ok = b && p && lo && hi && v && b->setObject("min", lo) &&
        b->setObject("max", hi) && b->setObject("value", v) &&
        p->setObject("brightness", b) && setProperty("IODisplayParameters", p);
    OSSafeReleaseNULL(lo); OSSafeReleaseNULL(hi); OSSafeReleaseNULL(v);
    OSSafeReleaseNULL(b); OSSafeReleaseNULL(p);
    return ok;
}

bool AppleARMBacklight::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    if (pearl_backlight_open(&fHardware)) return false;
    fUser = fLastLit = fActual = fFrom = fTarget = fHardware.level;
    fLock = IOLockAlloc();
    fLoop = IOWorkLoop::workLoop();
    fTimer = IOTimerEventSource::timerEventSource(this, &AppleARMBacklight::tick);
    if (!fLock || !fLoop || !fTimer ||
        fLoop->addEventSource(fTimer) != kIOReturnSuccess || !publishLevel(fActual) ||
        !setProperty("backlight-control", kOSBooleanTrue)) return false;
    if (!activeLock) activeLock = IOLockAlloc();
    if (!activeLock) return false;
    IOLockLock(activeLock);
    if (active) { IOLockUnlock(activeLock); return false; }
    active = this;
    IOLockUnlock(activeLock);
    registerService();
    IOLog("YukinoXNU: BL AppleARMBacklight published 0..%u initial=%u\n", PEARL_BL_MAX, fActual);
    return true;
}

void AppleARMBacklight::request(unsigned level, unsigned duration, bool power, bool on)
{
    bool restore=false;unsigned restored=0;
    IOLockLock(fLock);
    if (fFailed || fStopping) { IOLockUnlock(fLock); return; }
    if (power) {
        /* CoreBrightness can fade to zero before the framebuffer goes off.
         * Restore the last requested lit level on the next wake. */
        if (on && fOff && !fUser) {
            fUser = fLastLit;
            restore=true;restored=fUser;
        }
        fOff = !on;
    } else {
        fUser = level;
        if (level) fLastLit = level;
    }
    fFrom = fActual;
    fTarget = fOff ? 0 : fUser;
    fDuration = duration > 5000 ? 5000 : duration;
    fStart = nowMS();
    ++fGeneration;
    fTimer->setTimeoutMS(0);
    IOLockUnlock(fLock);
    if(restore)IOLog("YukinoXNU: BL wake restore=%u\n", restored);
}

IOReturn AppleARMBacklight::setProperties(OSObject *properties)
{
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (!d) return kIOReturnBadArgument;
    OSNumber *b = OSDynamicCast(OSNumber, d->getObject("brightness"));
    if (!b) return kIOReturnUnsupported;
    /* The raw range is advertised above. Negative/out-of-range requests must
     * never wrap into an unexpectedly bright unsigned level. */
    int64_t raw = (int32_t)b->unsigned32BitValue();
    unsigned level = raw < 0 ? 0 : raw > PEARL_BL_MAX ? PEARL_BL_MAX : (unsigned)raw;
    OSNumber *fade = OSDynamicCast(OSNumber, d->getObject("FadePeriod"));
    uint64_t ms = fade ? ((uint64_t)fade->unsigned32BitValue() * 1000) >> 16 : 0;
    IOLockLock(fLock);
    bool failed = fFailed || fStopping;
    IOLockUnlock(fLock);
    if (failed) return kIOReturnNotReady;
    IOLog("YukinoXNU: BL request=%u fade=%u ms\n", level, (unsigned)(ms > 5000 ? 5000 : ms));
    request(level, (unsigned)(ms > 5000 ? 5000 : ms), false, true);
    return kIOReturnSuccess;
}

void AppleARMBacklight::tick(OSObject *owner, IOTimerEventSource *)
{
    AppleARMBacklight *s = OSDynamicCast(AppleARMBacklight, owner);
    if (!s) return;
    IOLockLock(s->fLock);
    if (s->fFailed || s->fStopping) { IOLockUnlock(s->fLock); return; }
    uint64_t generation = s->fGeneration;
    unsigned level = pearl_bl_fade(s->fFrom, s->fTarget, nowMS() - s->fStart, s->fDuration);
    IOLockUnlock(s->fLock);
    int error = pearl_bl_set(&s->fHardware, level);
    bool finished=false,off=false;
    unsigned actual,code;
    IOLockLock(s->fLock);
    if (error) {
        s->fFailed = true;
    } else {
        s->fActual = level;
        if (generation != s->fGeneration) {
            /* A request arrived during I/O: retarget from the value actually
             * committed, not the stale level visible on the request thread. */
            s->fFrom = level; s->fStart = nowMS();
            s->fTimer->setTimeoutMS(0);
        } else if (level != s->fTarget) s->fTimer->setTimeoutMS(16);
        else {finished=true;off=s->fOff;}
    }
    actual=s->fActual;code=s->fHardware.code;
    IOLockUnlock(s->fLock);
    /* Registry publication and console output can wait. Brightness/power
     * request threads must be able to acquire the state lock meanwhile. */
    if(error)IOLog("YukinoXNU: BL I2C/readback failed; updates stopped, last verified=%u\n",actual);
    else {
        s->publishLevel(level);
        if(finished)IOLog("YukinoXNU: BL verified=%u code=%u power=%s\n",level,code,off?"off":"on");
    }
}

void AppleARMBacklight::stop(IOService *provider)
{
    if (activeLock) {
        IOLockLock(activeLock);
        if (active == this) active = NULL;
        IOLockUnlock(activeLock);
    }
    if (fLock) {
        IOLockLock(fLock); fStopping = true; IOLockUnlock(fLock);
    }
    if (fTimer) fTimer->cancelTimeout();
    if (fTimer && fLoop) fLoop->removeEventSource(fTimer);
    IOService::stop(provider);
}

void AppleARMBacklight::free()
{
    if (fTimer) { fTimer->cancelTimeout(); if (fLoop) fLoop->removeEventSource(fTimer); }
    OSSafeReleaseNULL(fTimer); OSSafeReleaseNULL(fLoop);
    if (fLock) { IOLockFree(fLock); fLock = NULL; }
    IOService::free();
}

extern "C" int pearl_backlight_start(void *provider)
{
    AppleARMBacklight *s = OSTypeAlloc(AppleARMBacklight);
    if (!s) return -1;
    bool attached = s->init() && s->attach((IOService *)provider);
    bool ok = attached && s->start((IOService *)provider);
    if (!ok && attached) s->detach((IOService *)provider);
    s->release();
    return ok ? 0 : -1;
}

extern "C" void pearl_backlight_power(int on)
{
    if (!activeLock) return;
    IOLockLock(activeLock);
    AppleARMBacklight *s = active;
    if (s) s->retain();
    IOLockUnlock(activeLock);
    if (s) { s->power(on != 0); s->release(); }
}
