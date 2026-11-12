#include "battery_iokit_stubs.h"
#include "../../application/power/kernel_battery.cpp"
static unsigned opens,samples,failOpens;
static bool failSample;
static lk_battery_sample measured;
extern "C" int yukino_power_open(){return ++opens<=failOpens?-1:0;}
extern "C" int yukino_power_sample(lk_battery_sample *s){++samples;if(failSample)return -1;*s=measured;return 0;}
extern "C" void yukino_ui_power(const char *,const char *){}
int main(){
    AppleSmartBattery b;assert(b.init(nullptr));
    measured={};measured.soc=89;measured.voltage_mv=4200;measured.current_ma=-500;
    measured.remaining_mah=4400;measured.full_mah=4900;measured.design_mah=5080;
    measured.temperature_decic=227;measured.cycles=492;
    failOpens=2;
    assert(b.start(nullptr)&&b.registrations==1&&b.currentCapacity()==50);
    assert(b.getProperty("YukinoDataValid")==kOSBooleanFalse&&lastTimer->timeout==2000&&!samples);
    lastTimer->fire();
    assert(opens==3&&samples==1&&b.currentCapacity()==89&&b.volts==4200&&b.amps==-500&&b.time==528);
    assert(b.getProperty("YukinoDataValid")==kOSBooleanTrue&&!b.charging&&!b.connected);
    measured.external=1;measured.charging=1;measured.current_ma=600;measured.soc=90;
    lastTimer->fire();assert(b.connected&&b.capable&&b.charging&&b.currentCapacity()==90&&b.amps==600);
    measured.soc=100;measured.charging=0;measured.full=1;
    lastTimer->fire();assert(b.connected&&b.capable&&!b.charging&&b.currentCapacity()==100&&b.getProperty("FullyCharged")==kOSBooleanTrue);
    measured.external=0;measured.full=0;measured.current_ma=-900;
    lastTimer->fire();assert(!b.connected&&!b.charging&&b.amps==-900);
    failSample=true;lastTimer->fire();assert(b.getProperty("YukinoDataValid")==kOSBooleanFalse&&!b.charging&&!b.connected);
    failSample=false;measured.soc=99;lastTimer->fire();assert(b.currentCapacity()==99&&b.getProperty("YukinoDataValid")==kOSBooleanTrue);
    b.free();lastTimer=nullptr;
    AppleSmartBattery absent;assert(absent.init(nullptr));opens=0;failOpens=99;allowFallback=false;
    assert(!absent.start(nullptr)&&!lastTimer&&!absent.registrations);absent.free();
    puts("PASS: actual battery service, startup fallback retries, real SOC transition, cable/charge/full/discharge, failed sample recovery, timer cleanup");
}
