/* SPDX-License-Identifier: MIT */
/* Publish the nvdata identity on the exact registry paths consumed by
 * MobileGestalt and the radio drivers. The bootloader development MACs remain
 * a fallback; this runs after storage is available and overrides them. */
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
extern "C" {
#include <lk/pearl_nv.h>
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
