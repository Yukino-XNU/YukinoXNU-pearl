/* SPDX-License-Identifier: MIT */
#include "backlight_iokit_stubs.h"
#include "../../application/backlight/kernel_backlight.cpp"
static unsigned char regs[256];
static unsigned calls, writes;
static bool failIO, retarget;
static IOReturn requestLevel(uint64_t level, unsigned fade = 0) {
    OSDictionary *p = OSDictionary::withCapacity(2);
    OSNumber *v = OSNumber::withNumber(level, 64), *f = OSNumber::withNumber(fade, 32);
    p->setObject("brightness", v); p->setObject("FadePeriod", f);
    IOReturn r = active->setProperties(p);
    v->release(); f->release(); p->release(); return r;
}
static int transfer(void *, unsigned address, const unsigned char *tx, unsigned nt,
                     unsigned char *rx, unsigned nr) {
    assert(address == 0x11); ++calls;
    if (failIO) return -1;
    if (retarget) { retarget = false; assert(requestLevel(777) == kIOReturnSuccess); }
    if (nt == 1 && nr == 1) { *rx = regs[*tx]; return 0; }
    assert(nt == 2 && !nr && (tx[0] == 4 || tx[0] == 5));
    regs[tx[0]] = tx[1]; ++writes; return 0;
}
extern "C" int pearl_backlight_open(struct pearl_backlight *out) {
    struct lk_power_bus b = {nullptr, transfer}; return pearl_bl_init(out, &b);
}
static unsigned published() {
    auto *p = OSDynamicCast(OSDictionary, active->getProperty("IODisplayParameters"));
    assert(p);
    auto *b = OSDynamicCast(OSDictionary, p->getObject("brightness")); assert(b);
    assert(OSDynamicCast(OSNumber, b->getObject("min"))->unsigned32BitValue() == 0);
    assert(OSDynamicCast(OSNumber, b->getObject("max"))->unsigned32BitValue() == 4095);
    return OSDynamicCast(OSNumber, b->getObject("value"))->unsigned32BitValue();
}
static void finishFade() {
    unsigned guard = 0;
    while (testTimer->pending) { testTime += 16; testTimer->fire(); assert(++guard < 320); }
}
static void registryRequest(){assert(requestLevel(888)==kIOReturnSuccess);}
int main() {
    IOService provider;
    /* No published service for a wrong/missing device, and no writes at probe. */
    assert(pearl_backlight_start(&provider) != 0 && active == nullptr && writes == 0);
    regs[1] = 0x32; regs[2] = 0x30; regs[3] = 0xcd; regs[8] = 0x17;
    regs[4] = 0xa8; regs[5] = 0;
    assert(pearl_backlight_start(&provider) == 0 && active && published() == 0 && writes == 0);
    assert(active->getProperty("backlight-control") == kOSBooleanTrue);
    unsigned before = calls;
    assert(requestLevel(3000, 65536) == kIOReturnSuccess && calls == before);
    testTimer->fire(); assert(published() == 0);
    testTime += 500; testTimer->fire(); assert(published() == 1500);
    assert(requestLevel(1000) == kIOReturnSuccess && published() == 1500);
    testTimer->fire(); assert(published() == 1000 && !testTimer->pending);
    /* A request made during a real driver transfer must supersede that I/O. */
    assert(requestLevel(2000) == kIOReturnSuccess); retarget = true;
    testTimer->fire(); assert(published() == 2000 && testTimer->pending);
    testTimer->fire(); assert(published() == 777 && !testTimer->pending);
    assert(requestLevel(2000)==kIOReturnSuccess);testPropertyHook=registryRequest;
    testTimer->fire();assert(published()==2000&&testTimer->pending);
    testTimer->fire();assert(published()==888&&!testTimer->pending);
    pearl_backlight_power(0);testTimer->fire();assert(published()==0&&!testTimer->pending);
    assert(requestLevel(1234) == kIOReturnSuccess); finishFade(); assert(published() == 0);
    pearl_backlight_power(1); finishFade(); assert(published() == 1234);
    /* CoreBrightness fades to zero before RequestPowerChange(0). */
    assert(requestLevel(0, 65536) == kIOReturnSuccess); finishFade(); assert(published() == 0);
    pearl_backlight_power(0); finishFade(); assert(published() == 0);
    pearl_backlight_power(1); finishFade(); assert(published() == 1234);
    assert(requestLevel(0xffffffff) == kIOReturnSuccess); finishFade(); assert(published() == 0);
    assert(requestLevel(9000) == kIOReturnSuccess); finishFade(); assert(published() == 4095);
    assert(requestLevel(10, 0xffffffff) == kIOReturnSuccess); finishFade(); assert(published() == 10);
    OSDictionary *empty = OSDictionary::withCapacity(1);
    assert(active->setProperties(empty) == kIOReturnUnsupported); empty->release();
    failIO = true; assert(requestLevel(2000) == kIOReturnSuccess); testTimer->fire();
    assert(published() == 10 && !testTimer->pending);
    before = calls;
    assert(requestLevel(20) == kIOReturnNotReady); pearl_backlight_power(1);
    assert(calls == before && !testTimer->pending);
    auto *s = active; s->stop(&provider); assert(active == nullptr); s->detach(&provider);
    pearl_backlight_power(1); IOLockFree(activeLock); activeLock = nullptr;
    std::puts("PASS: real service properties, asynchronous I/O, fades, retarget during I/O, off/change/wake restore, clamps, failure quarantine and teardown");
}
