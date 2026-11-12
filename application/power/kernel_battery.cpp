#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
extern "C" {
#include <lk/xnu_power.h>
}

/* Native IOPMPowerSource notifications, backed exclusively by actual I2C
 * measurements. The standard service class also serves iOS battery clients. */
class AppleSmartBattery:public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery);
    IOWorkLoop *loop;
    IOTimerEventSource *timer;
    unsigned errors;
    unsigned lastStatus,diagnosticPolls;
    bool hardwareOnline;
    static bool testRequested(void) {
        int enabled=0;DTEntry node;const void *value;unsigned length;
        return PE_parse_boot_argn("yukino-battery-selftest",&enabled,sizeof(enabled)) && enabled==1 &&
            SecureDTLookupEntry(NULL,"/yukino-framebuffer",&node)==kSuccess &&
            SecureDTGetProperty(node,"compatible",&value,&length)==kSuccess &&
            length==sizeof("yukino,ram-framebuffer") && !memcmp(value,"yukino,ram-framebuffer",length);
    }
    bool initialized(void) const {
        return properties && externalConnectedKey && externalChargeCapableKey && batteryInstalledKey &&
            chargingKey && warnLevelKey && criticalLevelKey && currentCapacityKey && maxCapacityKey &&
            timeRemainingKey && amperageKey && voltageKey && cycleCountKey;
    }
    void testInitialization(void) {
        if(!initialized() || !getProperty("IOClass"))panic("battery catalogue initialization failed");
        /* This catalogue instance is never registered as a power source.
         * Test the same dictionary and notification paths that faulted on the
         * phone, without accessing or substituting battery hardware. */
        boolean("YukinoInitTestFlag",true);number("YukinoInitTestNumber",42);
        setExternalConnected(false);setExternalChargeCapable(false);setBatteryInstalled(false);
        setIsCharging(false);setAtWarnLevel(false);setAtCriticalLevel(false);
        setCurrentCapacity(0);setMaxCapacity(100);setTimeRemaining(-1);
        setAmperage(-7);setVoltage(0);setCycleCount(0);updateStatus();
        OSNumber *n=OSDynamicCast(OSNumber,getProperty("YukinoInitTestNumber"));
        if(!n || n->unsigned32BitValue()!=42 || getProperty("YukinoInitTestFlag")!=kOSBooleanTrue ||
           currentCapacity()!=0 || maxCapacity()!=100 || amperage()!=-7 || isCharging())
            panic("battery property initialization regression");
        setExternalConnected(true);setExternalChargeCapable(true);setIsCharging(true);updateStatus();
        if(!externalConnected() || !externalChargeCapable() || !isCharging() || amperage()!=-7)
            panic("battery charging state notification regression");
        IOLog("YukinoXNU: battery catalogue init/property selftest PASS (unregistered, no hardware)\n");
    }
    void number(const char *name,unsigned value) {
        const OSSymbol *key=OSSymbol::withCString(name);OSNumber *n=OSNumber::withNumber(value,32);
        if(key && n)setPSProperty(key,n);
        if(key)key->release();if(n)n->release();
    }
    void boolean(const char *name,bool value) {
        const OSSymbol *key=OSSymbol::withCString(name);
        if(key){setPSProperty(key,value ? kOSBooleanTrue:kOSBooleanFalse);key->release();}
    }
    bool refresh(void) {
        struct lk_battery_sample s;
        if(!hardwareOnline && !yukino_power_open()){
            hardwareOnline=true;
            setProperty("YukinoBatteryBackend","measured gauge / MT6375 status");
            IOLog("YukinoXNU: battery recovered from startup fallback; measured data active\n");
        }
        if(!hardwareOnline || yukino_power_sample(&s)){
            boolean("YukinoDataValid",false);setIsCharging(false);setExternalConnected(false);
            setExternalChargeCapable(false);
            yukino_ui_power("POWER sample unavailable","");
            if(errors++<4)IOLog("YukinoXNU: battery sample unavailable; retry scheduled\n");
            updateStatus();return false;
        }
        errors=0;boolean("YukinoDataValid",true);
        setBatteryInstalled(true);setExternalConnected(s.external!=0);
        setExternalChargeCapable(s.external && !s.charge_inhibit);
        setIsCharging(s.charging!=0);boolean("FullyCharged",s.full!=0);
        /* iOS publishes percentage-facing capacity plus raw physical mAh. */
        setCurrentCapacity(s.soc);setMaxCapacity(100);
        number("AppleRawCurrentCapacity",s.remaining_mah);number("AppleRawMaxCapacity",s.full_mah);
        number("DesignCapacity",s.design_mah);setCycleCount(s.cycles);
        setVoltage(s.voltage_mv);setAmperage(s.current_ma);
        number("InstantAmperage",(unsigned)s.current_ma);number("AverageAmperage",(unsigned)s.average_ma);
        number("Temperature",(unsigned)(s.temperature_decic+2730));
        number("YukinoChargerState",s.charger_state);number("YukinoInputLimitMA",s.input_limit_ma);
        number("YukinoChargeLimitMA",s.charge_limit_ma);
        number("YukinoChargeInhibit",s.charge_inhibit);number("YukinoBC12Port",s.bc12_port);
        number("YukinoTypeCCurrentMA",s.typec_current_ma);boolean("YukinoChargeEnabled",s.charger_enabled!=0);
        char a[112],b[112];
        snprintf(a,sizeof(a),"POWER usb=%u chg=%u en=%u state=%u block=%02x %u%% %umV %dmA",
            s.external,s.charging,s.charger_enabled,s.charger_state,s.charge_inhibit,s.soc,s.voltage_mv,s.current_ma);
        snprintf(b,sizeof(b),"T=%d/10C in=%umA CC=%umA BC=%u Rp=%umA TOP=%02x AI=%02x",
            s.temperature_decic,s.input_limit_ma,s.charge_limit_ma,s.bc12_port,s.typec_current_ma,s.charger_top,s.charger_aicr);
        yukino_ui_power(a,b);
        unsigned status=s.external|(s.charging<<1)|(s.charger_enabled<<2)|(s.charger_state<<3)|
            (s.charge_inhibit<<7)|(s.bc12_port<<14)|(s.input_limit_ma<<18);
        if(!diagnosticPolls || status!=lastStatus || diagnosticPolls%30==0){
            IOLog("YukinoXNU: %s\nYukinoXNU: %s\n",a,b);lastStatus=status;
        }
        ++diagnosticPolls;
        setAtWarnLevel(s.soc<=10);setAtCriticalLevel(s.soc<=3);
        setTimeRemaining(s.current_ma<0 ? (int)((lk_u64)s.remaining_mah*60/(unsigned)-s.current_ma):-1);
        updateStatus();return true;
    }
    static void fired(OSObject *owner,IOTimerEventSource *sender) {
        ((AppleSmartBattery *)owner)->refresh();sender->setTimeoutMS(2000);
    }
public:
    bool init(OSDictionary *dictionary) APPLE_KEXT_OVERRIDE {
        /* IOCatalogue dispatches IOService::init(OSDictionary*). The separate
         * IOPMPowerSource::init(void) initializes its private property store
         * and setter keys; inheriting IOService's dictionary overload skips it. */
        if(!IOPMPowerSource::init())return false;
        loop=nullptr;timer=nullptr;errors=lastStatus=diagnosticPolls=0;hardwareOnline=false;
        if(dictionary && !getPropertyTable()->merge(dictionary))return false;
        return initialized();
    }
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        if(!initialized()){IOLog("YukinoXNU: refusing uninitialized battery service\n");return false;}
        if(testRequested()){testInitialization();return false;}
        hardwareOnline=yukino_power_open()==0;
        if(!hardwareOnline){
            int fallback=0;
            if(!PE_parse_boot_argn("yukino-battery-fallback",&fallback,sizeof(fallback)) ||
               fallback!=1)return false;
            /* Keep iOS clients alive when this port cannot yet read the gauge.
             * This is explicitly not a measured source: it is never marked
             * charging and all capacity/voltage values are conservative. */
            setBatteryInstalled(true);setExternalConnected(false);
            setExternalChargeCapable(false);setIsCharging(false);
            setAtWarnLevel(false);setAtCriticalLevel(false);
            setCurrentCapacity(50);setMaxCapacity(100);setTimeRemaining(-1);
            setAmperage(0);setVoltage(3800);setCycleCount(0);
            setProperty("YukinoBatteryBackend","fallback: no I2C power sample");
            setProperty("YukinoDataValid",kOSBooleanFalse);
            IOLog("YukinoXNU: battery hardware unavailable; fallback with2s hardware retry\n");
        }
        if(!IOPMPowerSource::start(provider))return false;
        loop=IOWorkLoop::workLoop();if(!loop)return false;
        timer=IOTimerEventSource::timerEventSource(this,&AppleSmartBattery::fired);
        if(!timer || loop->addEventSource(timer)!=kIOReturnSuccess)return false;
        if(hardwareOnline)setProperty("YukinoBatteryBackend","measured gauge / MT6375 status");
        (void)refresh();setName("AppleSmartBattery");
        timer->setTimeoutMS(2000);registerService();
        IOLog("YukinoXNU: battery service with measured charger observation and2s polling registered\n");return true;
    }
    void free(void) APPLE_KEXT_OVERRIDE {
        if(timer){timer->cancelTimeout();if(loop)loop->removeEventSource(timer);timer->release();}
        if(loop)loop->release();IOPMPowerSource::free();
    }
};
OSDefineMetaClassAndStructors(AppleSmartBattery,IOPMPowerSource);
