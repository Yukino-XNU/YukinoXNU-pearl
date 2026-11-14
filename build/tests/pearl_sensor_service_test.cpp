/* SPDX-License-Identifier: MIT */
#include "sensor_iokit_stubs.h"
#include "../../application/hid/pearl_sensors.cpp"
#include <cstring>

bool IOHIDEventService::start(IOService *) {
    setProperty(kIOHIDReportIntervalKey,getReportInterval(),32);
    setProperty(kIOHIDPrimaryUsagePageKey,getPrimaryUsagePage(),32);
    setProperty(kIOHIDPrimaryUsageKey,getPrimaryUsage(),32);
    setProperty(kIOHIDBuiltInKey,kOSBooleanTrue);
    auto *pairs=OSArray::withCapacity(1);
    auto *pair=OSDictionary::withCapacity(2);
    auto *page=OSNumber::withNumber(getPrimaryUsagePage(),32),*usage=OSNumber::withNumber(getPrimaryUsage(),32);
    pair->setObject(kIOHIDDeviceUsagePageKey,page);pair->setObject(kIOHIDDeviceUsageKey,usage);
    pairs->setObject(pair);setProperty(kIOHIDDeviceUsagePairsKey,pairs);
    page->release();usage->release();pair->release();pairs->release();
    return true;
}
struct SensorRequest { unsigned type, interval; int enabled; };
static std::vector<SensorRequest> requests;
extern "C" void pearl_scp_sensor_request(unsigned type,unsigned interval,int enabled) {
    requests.push_back({type,interval,enabled});
}
static IOReturn setInterval(PearlSensor *sensor,const char *key,uint64_t interval) {
    auto *properties=OSDictionary::withCapacity(1);
    auto *number=OSNumber::withNumber(interval,64); properties->setObject(key,number);
    auto status=sensor->setProperties(properties); number->release(); properties->release(); return status;
}
static uint64_t numberProperty(PearlSensor *sensor,const char *key) {
    auto *n=OSDynamicCast(OSNumber,sensor->getProperty(key)); assert(n); return n->unsigned64BitValue();
}
static void send(unsigned type,uint64_t remote,int x,int y,int z) {
    pearl_sensor_sample sample={type,3,remote,{x,y,z}}; pearl_sensor_dispatch(&sample);
}
static void putNumber(OSDictionary *table,const char *key,uint64_t value) {
    auto *n=OSNumber::withNumber(value,64); table->setObject(key,n); n->release();
}

int main() {
    const unsigned types[]={1,4,2,5,71},gains[]={1000,1000000,1000,1,1000};
    const unsigned pages[]={0xff00,0xff00,0xff00,0x20,0x20};
    const unsigned primary[]={3,9,10,0x41,0x33},usages[]={0x73,0x76,0x83,0x41,0x33};
    for(unsigned i=0;i<5;++i) {
        pearl_sensor_metadata metadata={}; metadata.type=types[i]; metadata.gain=gains[i];
        std::strcpy(metadata.name,"physical-sensor"); std::strcpy(metadata.vendor,"measured-vendor");
        assert(pearl_sensor_publish(&metadata)==1); assert(pearl_sensor_publish(&metadata)==0);
        IOHIDEventService *service=sensors[i];
        assert(service->getPrimaryUsagePage()==pages[i] && service->getPrimaryUsage()==primary[i]);
        assert(numberProperty(sensors[i],kIOHIDPrimaryUsagePageKey)==pages[i]);
        assert(numberProperty(sensors[i],kIOHIDPrimaryUsageKey)==primary[i]);
        auto *pairs=OSDynamicCast(OSArray,service->getProperty(kIOHIDDeviceUsagePairsKey));
        assert(pairs && pairs->getCount()==(i<3?2:1));
        auto *pair=OSDynamicCast(OSDictionary,pairs->getObject(0));assert(pair);
        assert(OSDynamicCast(OSNumber,pair->getObject(kIOHIDDeviceUsagePageKey))->unsigned64BitValue()==pages[i]);
        assert(OSDynamicCast(OSNumber,pair->getObject(kIOHIDDeviceUsageKey))->unsigned64BitValue()==primary[i]);
        if(i<3){
            pair=OSDynamicCast(OSDictionary,pairs->getObject(1));assert(pair);
            assert(OSDynamicCast(OSNumber,pair->getObject(kIOHIDDeviceUsagePageKey))->unsigned64BitValue()==0x20);
            assert(OSDynamicCast(OSNumber,pair->getObject(kIOHIDDeviceUsageKey))->unsigned64BitValue()==usages[i]);
        }
        assert(numberProperty(sensors[i],"SensorPropertySupported")==9);
        assert(sensors[i]->getProperty("MaxFIFOEvents")==nullptr);
    }
    for(unsigned wanted=0;wanted<5;++wanted) {
        auto *matching=OSDictionary::withCapacity(2);
        putNumber(matching,kIOHIDPrimaryUsagePageKey,pages[wanted]); putNumber(matching,kIOHIDPrimaryUsageKey,primary[wanted]);
        for(unsigned i=0;i<5;++i) assert(sensors[i]->matchPropertyTable(matching,nullptr)==(i==wanted));
        if(wanted<3){
            putNumber(matching,kIOHIDPrimaryUsagePageKey,0x20);putNumber(matching,kIOHIDPrimaryUsageKey,usages[wanted]);
            assert(!sensors[wanted]->matchPropertyTable(matching,nullptr)); /* alias is not the primary property */
        }
        matching->release(); matching=OSDictionary::withCapacity(2);
        putNumber(matching,kIOHIDDeviceUsagePageKey,0x20); putNumber(matching,kIOHIDDeviceUsageKey,usages[wanted]);
        for(unsigned i=0;i<5;++i) assert(sensors[i]->matchPropertyTable(matching,nullptr)==(i==wanted));
        auto *pairs=OSArray::withCapacity(1); pairs->setObject(matching); matching->release();
        matching=OSDictionary::withCapacity(1); matching->setObject(kIOHIDDeviceUsagePairsKey,pairs); pairs->release();
        for(unsigned i=0;i<5;++i) assert(sensors[i]->matchPropertyTable(matching,nullptr)==(i==wanted));
        matching->release();
        matching=OSDictionary::withCapacity(2);
        putNumber(matching,kIOHIDDeviceUsagePageKey,pages[wanted]);putNumber(matching,kIOHIDDeviceUsageKey,primary[wanted]);
        for(unsigned i=0;i<5;++i) assert(sensors[i]->matchPropertyTable(matching,nullptr)==(i==wanted));
        if(wanted<3){
            putNumber(matching,kIOHIDDeviceUsageKey,usages[wanted]);
            assert(!sensors[wanted]->matchPropertyTable(matching,nullptr)); /* do not mix unrelated usage/page */
        }
        matching->release();
    }
    auto *bad=OSDictionary::withCapacity(1);bad->setObject(kIOHIDDeviceUsagePageKey,kOSBooleanTrue);
    for(unsigned i=0;i<5;++i){SInt32 score=9;assert(!sensors[i]->matchPropertyTable(bad,&score)&&!score);}
    bad->release();bad=OSDictionary::withCapacity(1);bad->setObject(kIOHIDDeviceUsagePairsKey,kOSBooleanTrue);
    for(unsigned i=0;i<5;++i)assert(!sensors[i]->matchPropertyTable(bad,nullptr));
    bad->release();

    auto *accel=sensors[0]; IOService firstClient,secondClient;
    assert(accel->open(&firstClient)); assert(requests.back().enabled && requests.back().interval==20000);
    assert(accel->open(&secondClient));
    assert(setInterval(accel,kIOHIDSampleIntervalKey,40000)==kIOReturnSuccess);
    assert(requests.back().type==1 && requests.back().interval==40000 && requests.back().enabled);
    assert(numberProperty(accel,kIOHIDSampleIntervalKey)==40000 && numberProperty(accel,kIOHIDReportIntervalKey)==40000);
    unsigned count=requests.size();
    for(uint64_t invalid : {uint64_t(0),uint64_t(9999),uint64_t(1000001),UINT64_MAX})
        assert(setInterval(accel,kIOHIDReportIntervalKey,invalid)==kIOReturnBadArgument);
    auto *properties=OSDictionary::withCapacity(2);
    properties->setObject(kIOHIDSampleIntervalKey,kOSBooleanTrue);
    assert(accel->setProperties(properties)==kIOReturnBadArgument); properties->release();
    properties=OSDictionary::withCapacity(2);
    auto *sample=OSNumber::withNumber(20000,32),*report=OSNumber::withNumber(40000,32);
    properties->setObject(kIOHIDSampleIntervalKey,sample); properties->setObject(kIOHIDReportIntervalKey,report);
    assert(accel->setProperties(properties)==kIOReturnBadArgument);
    sample->release(); report->release(); properties->release();
    assert(requests.size()==count && numberProperty(accel,kIOHIDReportIntervalKey)==40000);
    accel->close(&firstClient); assert(requests.size()==count);
    accel->close(&secondClient); assert(!requests.back().enabled);
    assert(setInterval(accel,kIOHIDReportIntervalKey,50000)==kIOReturnSuccess && !requests.back().enabled);
    assert(accel->open(&firstClient) && requests.back().enabled && requests.back().interval==50000);

    /* A later-opened accelerometer must retain its physical sample time, even
     * when an earlier sample is delivered after the first gyro sample. */
    testClockTicks=1300000000; send(4,9000000000,1000000,-2000000,500000);
    testClockTicks=1560000000; send(1,8980000000,0,0,9807);
    testClockTicks=1820000000; send(2,9100000000,25000,-15000,0);
    testClockTicks=1950000000; send(5,9500000000,12,0,0);
    assert(sensors[1]->deliveries[0].time==1300000000);
    assert(sensors[0]->deliveries[0].time==1299740000);
    assert(sensors[2]->deliveries[0].time==1301300000);
    assert(sensors[3]->deliveries[0].time==1306500000 && sensors[3]->deliveries[0].level==12);
    assert(sensors[1]->deliveries[0].values[0]==65536 && sensors[1]->deliveries[0].values[1]==-131072);
    assert(std::abs(sensors[0]->deliveries[0].values[2]+65536)<4);
    assert(sensors[2]->deliveries[0].values[0]==25*65536 && sensors[2]->deliveries[0].values[1]==-15*65536);
    for(unsigned type : types) send(type,10000000000,0,0,0);
    for(unsigned i=0;i<5;++i) assert(sensors[i]->deliveries.back().time==1313000000);
    send(1,10000000000,0,0,0); send(1,9999999999,0,0,0); send(1,0,0,0,0);
    assert(accel->deliveries.size()==2);
    auto *last=accel->copyEvent(kIOHIDEventTypeAccelerometer,nullptr,0); assert(last && last->time==1313000000); last->release();
    assert(accel->copyEvent(kIOHIDEventTypeGyro,nullptr,0)==nullptr);
    last=accel->copyEvent(kIOHIDEventTypeNULL,nullptr,0); assert(last); last->release();
    properties=OSDictionary::withCapacity(1); putNumber(properties,"EventType",13);
    last=accel->copyMatchingEvent(properties); assert(last && last->time==1313000000); last->release();
    putNumber(properties,"EventType",20); assert(!accel->copyMatchingEvent(properties));
    putNumber(properties,"EventType",13); putNumber(properties,"UnsupportedField",1);
    assert(!accel->copyMatchingEvent(properties)); properties->release();
    assert(!accel->copyMatchingEvent(nullptr));
    accel->close(&firstClient); assert(!requests.back().enabled);
    for(unsigned i=0;i<5;++i) { sensors[i]->release(); sensors[i]=nullptr; }
    IOLockFree(clockLock); clockLock=nullptr;
    std::puts("PASS: production motion vendor primary and standard Sensor aliases, light/temperature identity, properties and HID matching, two-client open/close, interval validation, reopen, shared 13MHz clock, physical units, timestamp rejection and retained copy/matching events");
}
