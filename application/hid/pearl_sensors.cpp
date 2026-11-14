/* SPDX-License-Identifier: MIT */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <lk/pearl_sensors.h>
#include <kern/clock.h>
#include "IOHIDEventService.h"
#include "IOHIDEvent.h"
#include "IOHIDKeys.h"
#include "IOHIDEventServiceKeys_Private.h"
#include "IOHIDUsageTables.h"

class PearlSensor : public IOHIDEventService {
    OSDeclareDefaultStructors(PearlSensor);
    struct pearl_sensor_metadata metadata;
    IOLock *sampleLock;
    IOHIDEvent *lastEvent;
    uint64_t lastRemote;
    unsigned interval, sequence;
public:
    bool configure(const struct pearl_sensor_metadata *);
    bool start(IOService *) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
    IOHIDEvent *copyEvent(IOHIDEventType, IOHIDEvent *, IOOptionBits) APPLE_KEXT_OVERRIDE;
    IOHIDEvent *copyMatchingEvent(OSDictionary *) APPLE_KEXT_OVERRIDE;
    bool matchPropertyTable(OSDictionary *, SInt32 *) APPLE_KEXT_OVERRIDE;
    IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE;
    void sample(const struct pearl_sensor_sample *);
protected:
    bool handleOpen(IOService *, IOOptionBits, void *) APPLE_KEXT_OVERRIDE;
    void handleClose(IOService *, IOOptionBits) APPLE_KEXT_OVERRIDE;
    UInt32 getPrimaryUsagePage() APPLE_KEXT_OVERRIDE {
        return metadata.type == 1 || metadata.type == 4 || metadata.type == 2
            ? 0xff00 : kHIDPage_Sensor;
    }
    UInt32 getPrimaryUsage() APPLE_KEXT_OVERRIDE;
    UInt32 getProductID() APPLE_KEXT_OVERRIDE { return 0x100 + metadata.type; }
    OSString *getTransport() APPLE_KEXT_OVERRIDE { return OSString::withCString("SCP"); }
    OSString *getProduct() APPLE_KEXT_OVERRIDE { return OSString::withCString(metadata.name); }
    UInt32 getReportInterval() APPLE_KEXT_OVERRIDE { return __atomic_load_n(&interval, __ATOMIC_ACQUIRE); }
};
OSDefineMetaClassAndStructors(PearlSensor, IOHIDEventService);
static PearlSensor *sensors[PEARL_SENSOR_COUNT];
static IOLock *clockLock;
static struct pearl_sensor_clock sensorClock;

bool PearlSensor::configure(const struct pearl_sensor_metadata *m)
{
    metadata = *m;
    interval = m->type == 5 ? 500000 : m->type == 2 ? 100000 : m->type == 71 ? 1000000 : 20000;
    sampleLock = IOLockAlloc();
    lastEvent = NULL; lastRemote = sequence = 0;
    return sampleLock != NULL;
}

UInt32 PearlSensor::getPrimaryUsage()
{
    switch (metadata.type) {
    /* CoreMotion and locationd in the actual iOS16.7 cache construct these
     * usage pairs. They carry the ordinary accelerometer/gyro/compass event
     * payloads below; the service still identifies its real SCP backend. */
    case 1: return 3;
    case 4: return 9;
    case 2: return 10;
    case 5: return kHIDUsage_Snsr_Light_AmbientLight;
    case 71: return kHIDUsage_Snsr_Environmental_Temperature;
    default: return 0;
    }
}

static UInt32 sensor_standard_usage(unsigned type)
{
    switch (type) {
    case 1: return kHIDUsage_Snsr_Motion_Accelerometer3D;
    case 4: return kHIDUsage_Snsr_Motion_Gyrometer3D;
    case 2: return kHIDUsage_Snsr_Orientation_Compass3D;
    case 5: return kHIDUsage_Snsr_Light_AmbientLight;
    case 71: return kHIDUsage_Snsr_Environmental_Temperature;
    default: return 0;
    }
}

static bool sensor_add_usage(OSArray *pairs, UInt32 page, UInt32 usage)
{
    OSDictionary *pair = OSDictionary::withCapacity(2);
    OSNumber *pageNumber = OSNumber::withNumber(page, 32);
    OSNumber *usageNumber = OSNumber::withNumber(usage, 32);
    bool result = pair && pageNumber && usageNumber &&
        pair->setObject(kIOHIDDeviceUsagePageKey, pageNumber) &&
        pair->setObject(kIOHIDDeviceUsageKey, usageNumber) && pairs->setObject(pair);
    OSSafeReleaseNULL(pair);
    OSSafeReleaseNULL(pageNumber);
    OSSafeReleaseNULL(usageNumber);
    return result;
}

static bool sensor_usage_matches(OSDictionary *table, const char *key, UInt32 expected)
{
    OSObject *value = table->getObject(key);
    if (!value) return true;
    OSNumber *number = OSDynamicCast(OSNumber, value);
    return number && number->unsigned64BitValue() == expected;
}

bool PearlSensor::matchPropertyTable(OSDictionary *table, SInt32 *score)
{
    if (!table || !IOHIDEventService::matchPropertyTable(table, score)) return false;
    /* Primary keys name the consumer-facing identity. Device usage matching
     * may also select the standard Sensor alias advertised in UsagePairs. */
    bool matches = sensor_usage_matches(table, kIOHIDPrimaryUsagePageKey, getPrimaryUsagePage()) &&
                   sensor_usage_matches(table, kIOHIDPrimaryUsageKey, getPrimaryUsage());
    UInt32 standard = sensor_standard_usage(metadata.type);
    bool primaryPair = sensor_usage_matches(table, kIOHIDDeviceUsagePageKey, getPrimaryUsagePage()) &&
                       sensor_usage_matches(table, kIOHIDDeviceUsageKey, getPrimaryUsage());
    bool standardPair = sensor_usage_matches(table, kIOHIDDeviceUsagePageKey, kHIDPage_Sensor) &&
                        sensor_usage_matches(table, kIOHIDDeviceUsageKey, standard);
    matches = matches && (primaryPair || standardPair);
    OSObject *pairsObject = table->getObject(kIOHIDDeviceUsagePairsKey);
    if (matches && pairsObject) {
        OSArray *pairs = OSDynamicCast(OSArray, pairsObject);
        matches = pairs != NULL;
        if (pairs && pairs->getCount()) {
            matches = false;
            for (unsigned i = 0; i < pairs->getCount(); ++i) {
                OSDictionary *pair = OSDynamicCast(OSDictionary, pairs->getObject(i));
                if (pair &&
                    ((sensor_usage_matches(pair, kIOHIDDeviceUsagePageKey, getPrimaryUsagePage()) &&
                      sensor_usage_matches(pair, kIOHIDDeviceUsageKey, getPrimaryUsage())) ||
                     (sensor_usage_matches(pair, kIOHIDDeviceUsagePageKey, kHIDPage_Sensor) &&
                      sensor_usage_matches(pair, kIOHIDDeviceUsageKey, standard)))) {
                    matches = true; break;
                }
            }
        }
    }
    if (!matches && score) *score = 0;
    return matches;
}

bool PearlSensor::start(IOService *provider)
{
    if (!IOHIDEventService::start(provider)) return false;
    /* The minimal base publishes its one primary pair during start(). Add
     * the standard Sensor conformance before registration, when clients
     * first copy the service's properties. */
    OSArray *pairs = OSArray::withCapacity(2);
    bool usagesReady = pairs && sensor_add_usage(pairs, getPrimaryUsagePage(), getPrimaryUsage());
    if (usagesReady && getPrimaryUsagePage() != kHIDPage_Sensor)
        usagesReady = sensor_add_usage(pairs, kHIDPage_Sensor, sensor_standard_usage(metadata.type));
    if (usagesReady) usagesReady = setProperty(kIOHIDDeviceUsagePairsKey, pairs);
    OSSafeReleaseNULL(pairs);
    if (!usagesReady) return false;
    setProperty(kIOHIDManufacturerKey, metadata.vendor);
    setProperty("YukinoInputBackend", "MT6895 SCP sensorhub, measured physical samples");
    setProperty("PearlSensorType", metadata.type, 32);
    setProperty("PearlSensorGain", metadata.gain, 32);
    setProperty(kIOHIDSampleIntervalKey, interval, 32);
    setProperty(kIOHIDBatchIntervalKey, (unsigned long long)0, 32);
    setProperty(kIOHIDEventServiceSensorPropertySupportedKey,
                kSensorPropertyReportInterval | kSensorPropertySampleInterval, 32);
    registerService();
    IOLog("Pearl sensor: published %s type=%u primary=%x/%x standard=20/%x interval=%u\n",
          metadata.name, metadata.type, getPrimaryUsagePage(), getPrimaryUsage(),
          sensor_standard_usage(metadata.type), interval);
    return true;
}

bool PearlSensor::handleOpen(IOService *client, IOOptionBits options, void *argument)
{
    IOLockLock(sampleLock);
    bool result = IOHIDEventService::handleOpen(client, options, argument);
    if (result) pearl_scp_sensor_request(metadata.type, interval, 1);
    IOLog("Pearl sensor: open type=%u result=%u interval=%u\n", metadata.type, result, interval);
    IOLockUnlock(sampleLock);
    return result;
}

void PearlSensor::handleClose(IOService *client, IOOptionBits options)
{
    IOLockLock(sampleLock);
    IOHIDEventService::handleClose(client, options);
    bool enabled = handleIsOpen(NULL);
    if (!enabled) pearl_scp_sensor_request(metadata.type, interval, 0);
    IOLog("Pearl sensor: close type=%u still_open=%u\n", metadata.type, enabled);
    IOLockUnlock(sampleLock);
}

IOReturn PearlSensor::setProperties(OSObject *object)
{
    OSDictionary *d = OSDynamicCast(OSDictionary, object);
    if (!d) return kIOReturnBadArgument;
    OSObject *sample = d->getObject(kIOHIDSampleIntervalKey);
    OSObject *report = d->getObject(kIOHIDReportIntervalKey);
    OSNumber *sampleNumber = OSDynamicCast(OSNumber, sample);
    OSNumber *reportNumber = OSDynamicCast(OSNumber, report);
    if ((sample && !sampleNumber) || (report && !reportNumber) ||
        (sampleNumber && reportNumber && sampleNumber->unsigned64BitValue() != reportNumber->unsigned64BitValue()))
        return kIOReturnBadArgument;
    OSNumber *n = sampleNumber ? sampleNumber : reportNumber;
    if (n) {
        uint64_t requested = n->unsigned64BitValue();
        if (requested < 10000 || requested > 1000000) return kIOReturnBadArgument;
        IOLockLock(sampleLock);
        __atomic_store_n(&interval, (unsigned)requested, __ATOMIC_RELEASE);
        setProperty(kIOHIDSampleIntervalKey, interval, 32);
        setProperty(kIOHIDReportIntervalKey, interval, 32);
        pearl_scp_sensor_request(metadata.type, interval, handleIsOpen(NULL));
        IOLog("Pearl sensor: interval type=%u us=%u key=%s\n", metadata.type, interval,
              sampleNumber ? kIOHIDSampleIntervalKey : kIOHIDReportIntervalKey);
        IOLockUnlock(sampleLock);
    }
    return kIOReturnSuccess;
}

void PearlSensor::sample(const struct pearl_sensor_sample *s)
{
    int value[3];
    if (s->type != metadata.type || !s->timestamp_ns || pearl_sensor_fixed(&metadata, s->raw, value)) return;
    IOLockLock(sampleLock);
    if (lastRemote && s->timestamp_ns <= lastRemote) { IOLockUnlock(sampleLock); return; }
    uint64_t received, host_ns, time;
    absolutetime_to_nanoseconds(mach_absolute_time(), &received);
    IOLockLock(clockLock);
    int invalid = pearl_sensor_time_ns(&sensorClock, s->timestamp_ns, received, &host_ns);
    IOLockUnlock(clockLock);
    if (invalid) { IOLockUnlock(sampleLock); return; }
    nanoseconds_to_absolutetime(host_ns, &time);
    lastRemote = s->timestamp_ns;
    unsigned count = ++sequence;
    IOLockUnlock(sampleLock);
    IOHIDEvent *event = NULL;
    switch (metadata.type) {
    case 1: event = IOHIDEvent::accelerometerEvent(time,value[0],value[1],value[2],0,0,count); break;
    case 4: event = IOHIDEvent::gyroEvent(time,value[0],value[1],value[2],0,0,count); break;
    case 2: event = IOHIDEvent::compassEvent(time,value[0],value[1],value[2],0,0,count); break;
    case 5: event = IOHIDEvent::ambientLightSensorEvent(time, s->raw[0] < 0 ? 0 : (unsigned)s->raw[0]/metadata.gain); break;
    case 71: event = IOHIDEvent::temperatureEvent(time, value[0], 0); break;
    }
    if (!event) return;
    IOLockLock(sampleLock);
    OSSafeReleaseNULL(lastEvent); lastEvent = event; lastEvent->retain();
    IOLockUnlock(sampleLock);
    dispatchEvent(event);
    event->release();
    if (count <= 3 || !(count % 500))
        IOLog("Pearl sensor: HID type=%u events=%u value=%d/%d/%d time=%llu\n",
              metadata.type,count,value[0],value[1],value[2],(unsigned long long)time);
}

IOHIDEvent *PearlSensor::copyEvent(IOHIDEventType type, IOHIDEvent *, IOOptionBits)
{
    IOLockLock(sampleLock);
    IOHIDEvent *event = lastEvent;
    if (event && (type == kIOHIDEventTypeNULL || event->getType() == type)) event->retain();
    else event = NULL;
    IOLockUnlock(sampleLock);
    return event;
}

IOHIDEvent *PearlSensor::copyMatchingEvent(OSDictionary *matching)
{
    /* The type-only dictionary contract is defined by IOHIDEventTypeKey.
     * Do not silently ignore additional event-field predicates. */
    if (!matching || matching->getCount() != 1) return NULL;
    OSNumber *type = OSDynamicCast(OSNumber, matching->getObject(kIOHIDEventTypeKey));
    if (!type || type->unsigned64BitValue() > UINT32_MAX) return NULL;
    return copyEvent((IOHIDEventType)type->unsigned64BitValue(), NULL, 0);
}

void PearlSensor::free(void)
{
    OSSafeReleaseNULL(lastEvent);
    if (sampleLock) { IOLockFree(sampleLock); sampleLock = NULL; }
    IOHIDEventService::free();
}

extern "C" int pearl_sensor_publish(const struct pearl_sensor_metadata *m)
{
    int slot = m ? pearl_sensor_slot(m->type) : -1;
    if (slot < 0 || !m->gain || sensors[slot]) return 0;
    /* Publishing and sampling are owned by the SCP worker. The lock also
     * protects the shared clock if dispatch gains another producer later. */
    if (!clockLock) clockLock = IOLockAlloc();
    if (!clockLock) return 0;
    PearlSensor *sensor = OSTypeAlloc(PearlSensor);
    if (!sensor || !sensor->init() || !sensor->configure(m) ||
        !sensor->attach(IOService::getResourceService()) || !sensor->start(IOService::getResourceService())) {
        OSSafeReleaseNULL(sensor); return 0;
    }
    sensors[slot] = sensor;
    return 1;
}

extern "C" void pearl_sensor_dispatch(const struct pearl_sensor_sample *s)
{
    int slot = s ? pearl_sensor_slot(s->type) : -1;
    if (slot >= 0 && sensors[slot]) sensors[slot]->sample(s);
}
