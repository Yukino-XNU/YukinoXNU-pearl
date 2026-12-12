/* SPDX-License-Identifier: MIT */
/* Publish the nvdata identity on the exact registry paths consumed by
 * MobileGestalt and the radio drivers. The bootloader development MACs remain
 * a fallback; this runs after storage is available and overrides them. */
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/libkern.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <lk/pearl_nv.h>
}
static void pearl_bluetooth_registry_verify_thread(void *,wait_result_t)
{
    const struct pearl_nv_identity *id=pearl_nv_identity();
    unsigned attempts=0,name_match=0,tree_match=0,mac_length=0,mac_match=0;
    for(attempts=1;attempts<=50;++attempts){
        OSDictionary *matching=IOService::nameMatching("bluetooth");
        IOService *service=matching?IOService::copyMatchingService(matching):NULL;
        if(matching)matching->release();
        IORegistryEntry *tree=IORegistryEntry::fromPath("/bluetooth",gIODTPlane);
        OSData *address=tree?OSDynamicCast(OSData,tree->getProperty("local-mac-address")):NULL;
        name_match=service!=NULL;
        tree_match=tree!=NULL;
        mac_length=address?address->getLength():0;
        mac_match=id&&id->bt_valid&&address&&mac_length==6&&
            !memcmp(address->getBytesNoCopy(),id->bt_mac,6);
        if(tree)tree->release();
        if(service)service->release();
        if(name_match&&tree_match)break;
        IOSleep(100);
    }
    IOLog("YukinoXNU: BT registry verify name_match=%u tree_match=%u mac_len=%u factory_match=%u attempts=%u\n",
        name_match,tree_match,mac_length,mac_match,attempts);
}
static void publish_mac(const char *path,const char *key,const unsigned char *mac)
{
    if(!path || !key || !mac)return;
    IORegistryEntry *entry=IORegistryEntry::fromPath(path,gIODTPlane);
    if(!entry)return;
    OSData *value=OSData::withBytes(mac,6);
    if(value){entry->setProperty(key,value);value->release();}
    entry->release();
}
extern "C" void pearl_nv_publish(void)
{
    const struct pearl_nv_identity *id=pearl_nv_identity();
    if(!id)return;
    if(id->wifi_valid){
        publish_mac("/chosen","mac-address-wifi0",id->wifi_mac);
        publish_mac("/wlan","local-mac-address",id->wifi_mac);
    }
    if(id->bt_valid){
        publish_mac("/chosen","mac-address-bluetooth0",id->bt_mac);
        publish_mac("/bluetooth","local-mac-address",id->bt_mac);
        publish_mac("/bt","local-mac-address",id->bt_mac);
    }
    IOLog("YukinoXNU: NV identity published wifi=%u bt=%u\n",
        id->wifi_valid,id->bt_valid);
}
extern "C" void pearl_bluetooth_registry_prepare(void)
{
    static IOService *bluetooth;
    int mode=0;
    if(bluetooth||!PE_parse_boot_argn("btp",&mode,sizeof(mode))||mode!=2)return;
    const struct pearl_nv_identity *id=pearl_nv_identity();
    if(!id||!id->bt_valid)return;
    pearl_nv_publish();
    /* 20H392 bluetoothd matches an IOService named bluetooth, then searches
     * its IODeviceTree local-mac-address before attempting any H4 connection.
     * Chosen properties alone do not satisfy that contract. */
    IORegistryEntry *tree=IORegistryEntry::fromPath("/",gIODTPlane);
    IOService *parent=IOService::getServiceRoot();
    IOService *service=new IOService;
    OSData *address=OSData::withBytes(id->bt_mac,6);
    /* 20H392 bluetoothd reads transport-encoding (u32, 1 = H4 over
     * com.apple.uart.sk.bluetooth, matching hakios-xaga) and transport-speed
     * (u32) via CFDataGetBytes on IODeviceTree. Without transport-encoding it
     * defaults to USB (0) and never opens /dev/uart.bluetooth or Skywalk. */
    const uint32_t transport_encoding=1U;
    const uint32_t transport_speed=3000000U;
    const char device_type[]="bluetooth";
    const char compatible[]="mediatek,mt6637-bluetooth";
    OSData *encoding=OSData::withBytes(&transport_encoding,sizeof(transport_encoding));
    OSData *speed=OSData::withBytes(&transport_speed,sizeof(transport_speed));
    OSData *dtype=OSData::withBytes(device_type,sizeof(device_type));
    OSData *compat=OSData::withBytes(compatible,sizeof(compatible));
    if(!tree||!parent||!service||!address||!encoding||!speed||!dtype||!compat){
        if(tree)tree->release();if(service)service->release();
        if(address)address->release();if(encoding)encoding->release();
        if(speed)speed->release();if(dtype)dtype->release();
        if(compat)compat->release();return;
    }
    if(!service->init()){
        address->release();encoding->release();speed->release();dtype->release();compat->release();
        service->release();tree->release();return;
    }
    service->setName("bluetooth");
    bool property=service->setProperty("local-mac-address",address) &&
        service->setProperty("transport-encoding",encoding) &&
        service->setProperty("transport-speed",speed) &&
        service->setProperty("device_type",dtype) &&
        service->setProperty("compatible",compat);
    address->release();encoding->release();speed->release();dtype->release();compat->release();
    if(!property||!service->attach(parent)){
        service->release();tree->release();return;
    }
    if(!service->attachToParent(tree,gIODTPlane)){
        service->detach(parent);service->release();tree->release();return;
    }
    service->setName("bluetooth",gIODTPlane);
    tree->release();bluetooth=service;
    /* Do not synchronously wait for personalities during PID 1 bootstrap. */
    service->registerService();
    IOLog("YukinoXNU: BT registry service published factory=1\n");
    thread_t verify_thread;
    kern_return_t verify_rc=kernel_thread_start(pearl_bluetooth_registry_verify_thread,NULL,&verify_thread);
    if(verify_rc==KERN_SUCCESS)thread_deallocate(verify_thread);
    else IOLog("YukinoXNU: BT registry verify thread failed rc=%d\n",verify_rc);
}
