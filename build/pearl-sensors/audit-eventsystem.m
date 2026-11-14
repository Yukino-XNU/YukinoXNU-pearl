/* SPDX-License-Identifier: MIT
 * Finite observation of Apple's user-space HID event system. No injected
 * events, interval changes or device property writes.
 *
 * API shapes and client types are taken from IOHIDFamily-1915.140.3:
 * HID/HIDEventSystemClient.{h,m}, HID/HIDServiceClient.m and
 * tools/IOHIDEventSystemMonitor.c. Monitor access requires the documented
 * com.apple.private.hid.client.event-monitor entitlement. A passive query
 * runs separately so a monitor permission failure cannot masquerade as
 * service discovery failure.
 */
#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef PEARL_EVENTSYSTEM_AUDIT_MAIN
extern void say(const char *, ...) __attribute__((format(printf, 1, 2)));
#endif

typedef struct __IOHIDEventSystemClient *EventSystemRef;
typedef struct __IOHIDServiceClient *ServiceRef;
typedef struct __IOHIDEvent *EventRef;
typedef void (*EventCallback)(void *, void *, void *, EventRef);

struct event_system_api {
    EventSystemRef (*create)(CFAllocatorRef, int, CFDictionaryRef);
    CFArrayRef (*services)(EventSystemRef);
    CFTypeRef (*property)(ServiceRef, CFStringRef);
    CFTypeRef (*registry_id)(ServiceRef);
    Boolean (*conforms)(ServiceRef, uint32_t, uint32_t);
    void (*schedule)(EventSystemRef, CFRunLoopRef, CFStringRef);
    void (*unschedule)(EventSystemRef, CFRunLoopRef, CFStringRef);
    void (*register_callback)(EventSystemRef, EventCallback, void *, void *);
    void (*unregister_callback)(EventSystemRef, EventCallback, void *, void *);
    uint32_t (*event_type)(EventRef);
    uint64_t (*event_time)(EventRef);
    uint64_t (*event_sender)(EventRef);
};

struct observation {
    struct event_system_api *api;
    unsigned counts[5], errors[5];
    uint64_t previous[5];
};

static const unsigned event_types[5] = {13, 20, 21, 12, 15};
static const unsigned sensor_usages[5] = {0x73, 0x76, 0x83, 0x41, 0x33};
static const char *sensor_names[5] = {"accelerometer", "gyro", "compass", "light", "temperature"};

static void audit_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void audit_log(const char *format, ...)
{
    char buffer[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
#ifdef PEARL_EVENTSYSTEM_AUDIT_MAIN
    fprintf(stderr, "%s\n", buffer);
#else
    say("%s", buffer);
#endif
}

static bool load_api(struct event_system_api *api)
{
    memset(api, 0, sizeof(*api));
#define LOAD(field, name) do { \
    api->field = (__typeof__(api->field))dlsym(RTLD_DEFAULT, name); \
    if (!api->field) { audit_log("Pearl EventSystem: missing API %s", name); return false; } \
} while (0)
    LOAD(create, "IOHIDEventSystemClientCreateWithType");
    LOAD(services, "IOHIDEventSystemClientCopyServices");
    LOAD(property, "IOHIDServiceClientCopyProperty");
    LOAD(registry_id, "IOHIDServiceClientGetRegistryID");
    LOAD(conforms, "IOHIDServiceClientConformsTo");
    LOAD(schedule, "IOHIDEventSystemClientScheduleWithRunLoop");
    LOAD(unschedule, "IOHIDEventSystemClientUnscheduleWithRunLoop");
    LOAD(register_callback, "IOHIDEventSystemClientRegisterEventCallback");
    LOAD(unregister_callback, "IOHIDEventSystemClientUnregisterEventCallback");
    LOAD(event_type, "IOHIDEventGetType");
    LOAD(event_time, "IOHIDEventGetTimeStamp");
    LOAD(event_sender, "IOHIDEventGetSenderID");
#undef LOAD
    return true;
}

static uint64_t number(CFTypeRef value)
{
    int64_t result = 0;
    if (value && CFGetTypeID(value) == CFNumberGetTypeID())
        CFNumberGetValue(value, kCFNumberSInt64Type, &result);
    return result < 0 ? 0 : (uint64_t)result;
}

static uint64_t copy_number(struct event_system_api *api, ServiceRef service, CFStringRef key)
{
    CFTypeRef value = api->property(service, key);
    uint64_t result = number(value);
    if (value) CFRelease(value);
    return result;
}

static unsigned list_sensors(struct event_system_api *api, EventSystemRef client, const char *kind)
{
    CFArrayRef services = api->services(client);
    if (!services) {
        audit_log("Pearl EventSystem: %s services unavailable", kind);
        return 0;
    }
    unsigned mask = 0;
    CFIndex count = CFArrayGetCount(services);
    audit_log("Pearl EventSystem: %s service_count=%ld", kind, (long)count);
    for (CFIndex i = 0; i < count && i < 256; ++i) {
        ServiceRef service = (ServiceRef)CFArrayGetValueAtIndex(services, i);
        uint64_t page = copy_number(api, service, CFSTR("PrimaryUsagePage"));
        uint64_t usage = copy_number(api, service, CFSTR("PrimaryUsage"));
        unsigned conformance = 0;
        for (unsigned s = 0; s < 5; ++s)
            if (api->conforms(service, 0x20, sensor_usages[s])) conformance |= 1u << s;
        if (!conformance) continue;
        uint64_t id = number(api->registry_id(service)); /* Get is borrowed. */
        mask |= conformance;
        uint64_t caps = copy_number(api, service, CFSTR("SensorPropertySupported"));
        uint64_t sample = copy_number(api, service, CFSTR("SampleInterval"));
        uint64_t report = copy_number(api, service, CFSTR("ReportInterval"));
        const CFStringRef keys[] = {CFSTR("Accel"), CFSTR("Gyro"), CFSTR("Compass"), CFSTR("SensorProperties")};
        unsigned metadata = 0;
        for (unsigned k = 0; k < 4; ++k) {
            CFTypeRef value = api->property(service, keys[k]);
            if (value) { metadata |= 1u << k; CFRelease(value); }
        }
        audit_log("Pearl EventSystem: %s sensor id=%llu primary=%llx/%llx standard_mask=%x caps=%llx sample=%llu report=%llu metadata=%x",
                  kind, (unsigned long long)id, (unsigned long long)page,
                  (unsigned long long)usage, conformance, (unsigned long long)caps,
                  (unsigned long long)sample, (unsigned long long)report, metadata);
    }
    CFRelease(services);
    return mask;
}

static void observed_event(void *target, void *context, void *sender, EventRef event)
{
    (void)context; (void)sender;
    struct observation *result = target;
    uint32_t type = result->api->event_type(event);
    for (unsigned i = 0; i < 5; ++i) if (type == event_types[i]) {
        uint64_t time = result->api->event_time(event);
        uint64_t source = result->api->event_sender(event);
        if (!time || !source || time <= result->previous[i]) {
            result->errors[i]++;
            return;
        }
        result->previous[i] = time;
        if (++result->counts[i] <= 3)
            audit_log("Pearl EventSystem: event %s type=%u sender=%llu time=%llu count=%u",
                      sensor_names[i], type, (unsigned long long)source,
                      (unsigned long long)time, result->counts[i]);
        return;
    }
}

int pearl_audit_eventsystem(void)
{
    struct event_system_api api;
    if (!load_api(&api)) return 1;
    /* Client types 2=passive and 1=monitor are defined by Apple's HID wrapper. */
    EventSystemRef passive = api.create(kCFAllocatorDefault, 2, NULL);
    unsigned discovered = passive ? list_sensors(&api, passive, "passive") : 0;
    audit_log("Pearl EventSystem: passive created=%u sensor_mask=%x", passive != NULL, discovered);
    if (passive) CFRelease(passive);

    EventSystemRef monitor = api.create(kCFAllocatorDefault, 1, NULL);
    if (!monitor) {
        audit_log("Pearl EventSystem: monitor creation failed; verify documented event-monitor entitlement");
        return 2;
    }
    struct observation observation = {.api = &api};
    CFRunLoopRef loop = CFRunLoopGetCurrent();
    api.register_callback(monitor, observed_event, &observation, NULL);
    api.schedule(monitor, loop, kCFRunLoopCommonModes);
    mach_timebase_info_data_t scale;
    if (mach_timebase_info(&scale) || !scale.denom) {
        api.unschedule(monitor, loop, kCFRunLoopCommonModes);
        api.unregister_callback(monitor, observed_event, &observation, NULL);
        CFRelease(monitor);
        return 1;
    }
    double start = (double)mach_absolute_time() * scale.numer / scale.denom / 1e9;
    for (unsigned tick = 0; tick < 2000; ++tick) {
        double now = (double)mach_absolute_time() * scale.numer / scale.denom / 1e9;
        if (now - start >= 10.0) break;
        SInt32 state = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
        if (state == kCFRunLoopRunFinished) usleep(10000);
    }
    unsigned monitored = list_sensors(&api, monitor, "monitor");
    api.unschedule(monitor, loop, kCFRunLoopCommonModes);
    api.unregister_callback(monitor, observed_event, &observation, NULL);
    CFRelease(monitor);
    unsigned failure = (discovered & 7) != 7 || (monitored & 7) != 7;
    for (unsigned i = 0; i < 5; ++i) {
        audit_log("Pearl EventSystem: result %s count=%u errors=%u", sensor_names[i], observation.counts[i], observation.errors[i]);
        if (observation.errors[i] || (i < 3 && observation.counts[i] < 2)) failure++;
    }
    audit_log("Pearl EventSystem: finite result=%u", failure);
    return failure ? 3 : 0;
}

#ifdef PEARL_EVENTSYSTEM_AUDIT_MAIN
int main(void)
{
    @autoreleasepool {
        alarm(20);
        return pearl_audit_eventsystem();
    }
}
#endif
