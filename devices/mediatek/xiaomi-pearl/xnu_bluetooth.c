/* SPDX-License-Identifier: MIT */
#include <lk/pearl_bluetooth.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <lk/pearl_cdc_control.h>
#include <lk/pearl_wifi_memory.h>
#include <lk/pearl_bt_firmware.h>
#include <libkern/libkern.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/device_tree.h>
#include <vm/memory_types.h>
extern vm_offset_t ml_io_map_unmappable(vm_offset_t,vm_size_t,unsigned int);
extern void ml_io_unmap(vm_offset_t,vm_size_t);
extern void delay(int);
struct bt_native {
    void *owner;int (*gate)(void *);
    struct {lk_u32 pa;vm_offset_t va;} maps[96];unsigned count;
    struct pearl_bt_report report;
};
static struct bt_native native;
static int ready(void *context)
{struct bt_native *n=context;return n->gate&&n->gate(n->owner);}
static int allowed(lk_u32 address)
{
    if((address>=0x8e500000U&&address<0x8e600000U)||
       (address>=0x18050000U&&address<0x18055000U))return 1;
    const lk_u32 blocks[]={0x18000000,0x18001000,0x18003000,0x18011000,0x18060000,
        0x18023000,0x1804b000,0x18042000,0x18070000,0x18071000,0x18072000,0x18800000,0x18812000,0x18820000,
        0x1803f000,0x10001000,0x11036000,0x1c00d000,0x1100c000};
    for(unsigned i=0;i<sizeof(blocks)/sizeof(blocks[0]);++i)if((address&~4095U)==blocks[i])return 1;
    return 0;
}
static vm_offset_t mapping(struct bt_native *n,lk_u32 a)
{
    if((a&3)||!allowed(a)||!ready(n))return 0;
    lk_u32 pa=a&~16383U;
    for(unsigned i=0;i<n->count;++i)if(n->maps[i].pa==pa)return n->maps[i].va+(a-pa);
    if(n->count==96)return 0;
    vm_offset_t va=ml_io_map_unmappable(pa,16384,VM_WIMG_IO);
    if(!va)return 0;
    n->maps[n->count].pa=pa;n->maps[n->count++].va=va;return va+(a-pa);
}
static int read32(void *context,lk_u32 a,lk_u32 *v)
{
    vm_offset_t va=mapping(context,a);if(!va)return -1;
    __asm__ volatile("dsb sy":::"memory");*v=*(volatile uint32_t *)va;return 0;
}
static unsigned bt_mmio_writes;
static int write32(void *context,lk_u32 a,lk_u32 v)
{
    vm_offset_t va=mapping(context,a);if(!va)return -1;
    *(volatile uint32_t *)va=v;__asm__ volatile("dsb sy":::"memory");
    if((++bt_mmio_writes&4095U)==0U)pearl_cdc_guard_pet();
    return 0;
}
static void pause_us(void *context,unsigned us)
{(void)context;pearl_cdc_guard_pet();delay((int)us);}
static void progress(void *context,unsigned stage,int error)
{
    struct bt_native *n=context;
    pearl_cdc_guard_pet();
    pearl_wifi_log("YukinoXNU: BT probe stage=%u error=%d firmware=%u BGF=%08x idle=%08x WMT=%u reset=%u version=%u BLE=%u restored=%u failed=%08x value=%08x pc=%08x\n",
        stage,error,n->report.fw_bytes,n->report.bgf_ip,n->report.mcu_idle,n->report.wmt,n->report.reset,
        n->report.version,n->report.ble_reports,n->report.restored,n->report.failed_address,n->report.failed_value,n->report.mcu_pc);
}
static int property(DTEntry node,const char *name,void *out,unsigned size)
{
    const void *v;unsigned n;if(SecureDTGetProperty(node,name,&v,&n)!=kSuccess||n!=size)return -1;
    memcpy(out,v,n);return 0;
}
static int ranges(DTEntry node,const char *name,struct lk_memory_range *out,unsigned cap,lk_u32 *count)
{
    const void *v;unsigned n;if(SecureDTGetProperty(node,name,&v,&n)!=kSuccess||n%sizeof(*out)||n/sizeof(*out)>cap)return -1;
    *count=n/sizeof(*out);memcpy(out,v,n);return 0;
}
static int owned(void)
{
    DTEntry node;lk_u64 r[9];struct lk_memory_map map={0};
    char compatible[sizeof("xiaomi,pearl-wifi-emi-v1")];
    if(SecureDTLookupEntry(NULL,"/yukino-wifi-memory",&node)!=kSuccess||
       property(node,"compatible",compatible,sizeof(compatible))||strcmp(compatible,"xiaomi,pearl-wifi-emi-v1")||
       property(node,"ranges",r,sizeof(r))||r[0]!=1||
       ranges(node,"ram-banks",map.banks,LK_MEMORY_MAX_BANKS,&map.bank_count)||
       ranges(node,"reserved-ranges",map.reserved,LK_MEMORY_MAX_RESERVED,&map.reserved_count)||
       ranges(node,"usable-ranges",map.usable,LK_MEMORY_MAX_USABLE,&map.usable_count))return 0;
    struct pearl_wifi_memory memory={{r[1],r[2]},{r[3],r[4]},{r[5],r[6]},{r[7],r[8]}};
    return !pearl_wifi_memory_owned(&map,&memory)&&memory.emi.base==0x8e500000&&memory.emi.size>=0x100000;
}
static int hash(const void *p,unsigned bytes,const unsigned char digest[32])
{
    SHA256_CTX c;unsigned char actual[32];SHA256_Init(&c);SHA256_Update(&c,p,bytes);SHA256_Final(actual,&c);
    return !memcmp(actual,digest,32);
}
int pearl_bluetooth_probe(void *owner,int (*gate)(void *))
{
    struct bt_native *n=&native;
    if(n->count||!owner||!gate||!gate(owner))return -1;
    if(!owned()||!hash(pearl_bt_mcu_payload,sizeof(pearl_bt_mcu_payload),pearl_bt_mcu_digest)||
       !hash(pearl_bt_bt_payload,sizeof(pearl_bt_bt_payload),pearl_bt_bt_digest)){
        pearl_wifi_log("YukinoXNU: BT ownership/firmware rejected; controller untouched\n");return 0;
    }
    n->owner=owner;n->gate=gate;
    const struct pearl_bt_firmware fw={pearl_bt_mcu_payload,pearl_bt_bt_payload,sizeof(pearl_bt_mcu_payload),sizeof(pearl_bt_bt_payload)};
    const struct pearl_bt_io io={n,ready,read32,write32,pause_us,progress};
    if(pearl_cdc_guard_start(30))return -1;
    int e=pearl_bt_diagnose(&io,&fw,&n->report);pearl_cdc_guard_stop();
    pearl_wifi_log("YukinoXNU: BT diagnostic result=%d controller_error=%d HCI_version=%u manufacturer=%u subversion=%u BLE_reports=%u restored=%u failed=%08x value=%08x pc=%08x; Apple HCI bridge pending\n",
        e,n->report.error,n->report.hci_version,n->report.manufacturer,n->report.subversion,n->report.ble_reports,n->report.restored,n->report.failed_address,n->report.failed_value,n->report.mcu_pc);
    if(!e){while(n->count)ml_io_unmap(n->maps[--n->count].va,16384);n->owner=NULL;n->gate=NULL;}
    return e;
}
