/* SPDX-License-Identifier: MIT */
#include <lk/pearl_bluetooth.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <lk/pearl_cdc_control.h>
#include <lk/pearl_wifi_memory.h>
#include <lk/pearl_bt_firmware.h>
#include <lk/pearl_nv.h>
#include <libkern/libkern.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/device_tree.h>
#include <vm/memory_types.h>
#include <mach/mach_time.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
extern vm_offset_t ml_io_map_unmappable(vm_offset_t,vm_size_t,unsigned int);
extern void ml_io_unmap(vm_offset_t,vm_size_t);
extern void delay(int);
extern kern_return_t thread_terminate(thread_t);
struct bt_native {
    void *owner;int (*gate)(void *);
    struct {lk_u32 pa;vm_offset_t va;} maps[96];unsigned count;
    struct pearl_bt_report report;
    volatile unsigned io_kind,io_address,io_done,running;
    struct pearl_bt_options options;
    struct pearl_bt_io io;
    unsigned char factory_mac[6];
    unsigned factory_valid;
};
static struct bt_native native;
static LCK_GRP_DECLARE(bt_tx_group,"pearl-bt-tx");
static LCK_MTX_DECLARE(bt_tx_lock,&bt_tx_group);
#define BT_STREAM_BYTES 65536U
static unsigned char tx_stream[BT_STREAM_BYTES];
static unsigned tx_head,tx_bytes;
static volatile unsigned stop_requested,worker_live;
static unsigned live_tx,live_rx,live_error;

int pearl_bluetooth_enqueue(const unsigned char *p,unsigned n)
{
    if(!p||!n||n>BT_STREAM_BYTES)return -1;
    int error=-1;
    lck_mtx_lock(&bt_tx_lock);
    if(worker_live&&!stop_requested&&native.report.live&&n<=BT_STREAM_BYTES-tx_bytes){
        for(unsigned i=0;i<n;++i)tx_stream[(tx_head+tx_bytes+i)%BT_STREAM_BYTES]=p[i];
        tx_bytes+=n;error=0;
    }
    lck_mtx_unlock(&bt_tx_lock);
    return error;
}
/* Complete H4 packets only. A fragmented stream stays queued until its final
 * bytes arrive; invalid or oversized frames stop this controller session. */
static int take_tx(unsigned char *out,unsigned cap)
{
    int result=0;lck_mtx_lock(&bt_tx_lock);
    if(tx_bytes){
        unsigned char h[5]={0};
        for(unsigned i=0;i<5&&i<tx_bytes;++i)h[i]=tx_stream[(tx_head+i)%BT_STREAM_BYTES];
        unsigned hdr=h[0]==1||h[0]==3?4:h[0]==2||h[0]==5?5:0;
        if(!hdr)result=-1;
        else if(tx_bytes>=hdr){
            unsigned length=hdr+(h[0]==1||h[0]==3?h[3]:(h[3]|(unsigned)h[4]<<8)&(h[0]==5?0x3fff:0xffff));
            if(length>cap)result=-1;
            else if(tx_bytes>=length){
                for(unsigned i=0;i<length;++i)out[i]=tx_stream[(tx_head+i)%BT_STREAM_BYTES];
                tx_head=(tx_head+length)%BT_STREAM_BYTES;tx_bytes-=length;result=(int)length;
            }
        }
    }
    lck_mtx_unlock(&bt_tx_lock);return result;
}
void pearl_bluetooth_request_stop(void)
{__atomic_store_n(&stop_requested,1,__ATOMIC_RELEASE);}
int pearl_bluetooth_live_busy(void){return native.report.live!=0;}
int pearl_bluetooth_transport_ready(void)
{return worker_live&&native.report.live&&!stop_requested&&!live_error;}
static uint16_t bt_vsc_op[16];
static unsigned char bt_vsc_p0[16];
static unsigned bt_vsc_n;
static void bt_vsc_note(const unsigned char *p,unsigned n)
{
    if(n<5U||p[0]!=1U||p[2]<0xFCU)return;
    uint16_t op=(uint16_t)((unsigned)p[1]|((unsigned)p[2]<<8));
    for(unsigned i=0;i<bt_vsc_n;++i){
        if(bt_vsc_op[i]==op){bt_vsc_p0[i]=p[4];return;}
    }
    if(bt_vsc_n<16U){bt_vsc_op[bt_vsc_n]=op;bt_vsc_p0[bt_vsc_n]=p[4];++bt_vsc_n;}
}
static void bt_worker(void *arg,wait_result_t result)
{
    (void)arg;(void)result;static unsigned char packet[4096];
    while(!__atomic_load_n(&stop_requested,__ATOMIC_ACQUIRE)){
        int n=take_tx(packet,sizeof(packet));
        if(n<0){live_error=1;break;}
        if(n>0){
            unsigned opcode=packet[0]==1U?((unsigned)packet[1]|((unsigned)packet[2]<<8)):0U;
            ++live_tx;
            pearl_wifi_log("YukinoXNU: BT TX type=%u len=%d opcode=%04x\n",packet[0],n,opcode);
            if(n>=4&&packet[0]==1U&&opcode==0x204AU){
                /* Keep MT6637 in Legacy LE Mode (BT 5.0 Vol 4 Part E 3.1.1). */
                static const unsigned char rep[8]={0x04,0x0E,0x05,0x01,0x4A,0x20,0x00,0x00};
                ++live_rx;
                pearl_bluetooth_bridge_rx(rep,sizeof(rep));
                continue;
            }
            if(n>=10&&packet[0]==1U&&packet[2]==0x20U){
                unsigned at=opcode==0x200BU||opcode==0x2006U?9U:(opcode==0x200DU&&n>=17?16U:0U);
                if(at&&at<(unsigned)n&&packet[at]!=0U)packet[at]=0U;
            }
            bt_vsc_note(packet,(unsigned)n);
            if(pearl_bt_tx(packet,(unsigned)n)){live_error=1;break;}
        }
        n=pearl_bt_rx(packet,sizeof(packet),200);
        if(n<0){live_error=2;break;}
        if(n>0){
            ++live_rx;
            if(n>=7&&packet[0]==4U&&packet[1]==0x0FU){
                unsigned opc=(unsigned)packet[5]|((unsigned)packet[6]<<8);
                if(opc==0x0C5BU||packet[6]>=0xFCU){
                    unsigned char st=packet[3],ncmd=packet[4],olo=packet[5],ohi=packet[6];
                    packet[1]=0x0E;packet[2]=0x04;packet[3]=ncmd;packet[4]=olo;packet[5]=ohi;packet[6]=st;
                }
            }
            if(n>=7&&packet[0]==4U&&packet[1]==0x0EU){
                unsigned opc=(unsigned)packet[4]|((unsigned)packet[5]<<8);
                if(opc==0x0C03U&&!packet[6]){
                    if(pearl_bt_reapply_address()){live_error=3;break;}
                }else if(opc==0x1002U&&n>=71&&!packet[6]){
                    packet[7+18]|=0x0C;
                    packet[7+36]&=0x01;packet[7+37]=0x00;packet[7+38]&=0x80;
                }else if(opc==0x2003U&&n>=15&&!packet[6]){
                    packet[7+1]&=(unsigned char)~0x30U;
                }else if(packet[5]==0x20U&&n==7&&packet[6]==0x0CU){
                    packet[6]=0x00;
                }else if(opc==0x0C5BU&&n==7&&packet[6]!=0U){
                    packet[6]=0x00;
                }else if(packet[5]>=0xFCU&&n==7&&packet[6]!=0U){
                    packet[6]=0x00;
                    if((unsigned)n+8U<=sizeof(packet)){
                        memset(packet+n,0,8);
                        for(unsigned i=0;i<bt_vsc_n;++i){
                            if(bt_vsc_op[i]==opc){packet[n]=bt_vsc_p0[i];break;}
                        }
                        n+=8;packet[2]=(unsigned char)(packet[2]+8U);
                    }
                }
            }
            pearl_bluetooth_bridge_rx(packet,(unsigned)n);
        }
        delay_for_interval(2,NSEC_PER_MSEC);
    }
    if(stop_requested){
        if(pearl_cdc_guard_start(30)==0){
            int e=pearl_bt_close();pearl_cdc_guard_stop();
            if(e)live_error=4;
        }else live_error=5;
    }
    worker_live=0;
    pearl_wifi_log("YukinoXNU: BT worker stopped error=%u live=%u (parent retained if live)\n",
                   live_error,native.report.live);
    thread_terminate(current_thread());
}
static unsigned long long bt_time(void)
{
    uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000000U;
}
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
    struct bt_native *n=context;n->io_address=a;n->io_kind=1;n->io_done=0;
    pearl_wifi_progress_mark(PEARL_WIFI_READ_BEGIN,a);
    vm_offset_t va=mapping(context,a);if(!va)return -1;
    __asm__ volatile("dsb sy":::"memory");*v=*(volatile uint32_t *)va;
    __asm__ volatile("dsb sy":::"memory");n->io_done=1;
    pearl_wifi_progress_mark(PEARL_WIFI_READ_END,a);return 0;
}
static unsigned bt_mmio_writes;
static int write32(void *context,lk_u32 a,lk_u32 v)
{
    struct bt_native *n=context;n->io_address=a;n->io_kind=2;n->io_done=0;
    pearl_wifi_progress_mark(PEARL_WIFI_WRITE_BEGIN,a);
    vm_offset_t va=mapping(context,a);if(!va)return -1;
    *(volatile uint32_t *)va=v;__asm__ volatile("dsb sy":::"memory");
    n->io_done=1;pearl_wifi_progress_mark(PEARL_WIFI_WRITE_END,a);
    if((++bt_mmio_writes&4095U)==0U)pearl_cdc_guard_pet();
    return 0;
}
static void pause_us(void *context,unsigned us)
{(void)context;pearl_cdc_guard_pet();delay((int)us);}
static void progress(void *context,unsigned stage,int error)
{
    struct bt_native *n=context;
    pearl_cdc_guard_pet();
    pearl_wifi_log("YukinoXNU: BT probe stage=%u error=%d firmware=%u BGF=%08x idle=%08x WMT=%u reset=%u version=%u BLE=%u restored=%u failed=%08x value=%08x pc=%08x WMT_off=%u at=%llums\n",
        stage,error,n->report.fw_bytes,n->report.bgf_ip,n->report.mcu_idle,n->report.wmt,n->report.reset,
        n->report.version,n->report.ble_reports,n->report.restored,n->report.failed_address,n->report.failed_value,n->report.mcu_pc,
        n->report.wmt_off,bt_time());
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
static int start_controller(void *owner,int (*gate)(void *),unsigned live)
{
    struct bt_native *n=&native;
    if(n->count||!owner||!gate||!gate(owner))return -1;
    if(!owned()||!hash(pearl_bt_mcu_payload,sizeof(pearl_bt_mcu_payload),pearl_bt_mcu_digest)||
       !hash(pearl_bt_bt_payload,sizeof(pearl_bt_bt_payload),pearl_bt_bt_digest)){
        pearl_wifi_log("YukinoXNU: BT ownership/firmware rejected; controller untouched\n");return 0;
    }
    n->owner=owner;n->gate=gate;
    const struct pearl_nv_identity *id=pearl_nv_identity();
    n->factory_valid=id&&id->bt_valid;
    if(n->factory_valid)memcpy(n->factory_mac,id->bt_mac,6);
    if(live&&!n->factory_valid){n->owner=NULL;n->gate=NULL;return -1;}
    const struct pearl_bt_firmware fw={pearl_bt_mcu_payload,pearl_bt_bt_payload,sizeof(pearl_bt_mcu_payload),sizeof(pearl_bt_bt_payload)};
    n->io=(struct pearl_bt_io){n,ready,read32,write32,pause_us,progress};
    n->options=(struct pearl_bt_options){n->factory_valid?n->factory_mac:NULL,live,live};
    if(pearl_cdc_guard_start(30))return -1;
    n->running=1;
    int e=pearl_bt_run(&n->io,&fw,&n->options,&n->report);pearl_cdc_guard_stop();
    n->running=0;
    pearl_wifi_log("YukinoXNU: BT result=%d controller_error=%d HCI_version=%u manufacturer=%u subversion=%u BLE_reports=%u restored=%u failed=%08x value=%08x pc=%08x WMT_off=%u factory=%u match=%u live=%u\n",
        e,n->report.error,n->report.hci_version,n->report.manufacturer,n->report.subversion,n->report.ble_reports,n->report.restored,n->report.failed_address,n->report.failed_value,n->report.mcu_pc,n->report.wmt_off,n->factory_valid,n->report.address_match,n->report.live);
    if(!e){while(n->count)ml_io_unmap(n->maps[--n->count].va,16384);n->owner=NULL;n->gate=NULL;}
    return e;
}
int pearl_bluetooth_probe(void *owner,int (*gate)(void *))
{return start_controller(owner,gate,0);}
int pearl_bluetooth_live_start(void *owner,int (*gate)(void *))
{
    if(worker_live||native.report.live)return -1;
    if(start_controller(owner,gate,1)!=1)return -1;
    stop_requested=0;worker_live=1;
    thread_t thread;
    if(kernel_thread_start(bt_worker,NULL,&thread)!=KERN_SUCCESS){
        worker_live=0;return -1;
    }
    thread_deallocate(thread);
    int e=pearl_bluetooth_bridge_start();
    pearl_wifi_log("YukinoXNU: BT live bridge result=%d factory_match=%u\n",e,native.report.address_match);
    if(e){pearl_bluetooth_request_stop();return -1;}
    return 0;
}

void pearl_bluetooth_status(void (*out)(const char *))
{
    if(!out)return;
    struct bt_native *n=&native;char text[512];
    /* Plain-memory snapshot only: CDC can read this while an MMIO stalls. */
    snprintf(text,sizeof(text),
        "bluetooth running=%u stage=%u error=%d wmt=%u reset=%u version=%u ble=%u "
        "off=%u restored=%u io=%u addr=%08x done=%u failed=%08x value=%08x factory=%u match=%u live=%u\n",
        n->running,n->report.stage,n->report.error,n->report.wmt,n->report.reset,
        n->report.version,n->report.ble_reports,n->report.wmt_off,n->report.restored,
        n->io_kind,n->io_address,n->io_done,n->report.failed_address,n->report.failed_value,
        n->factory_valid,n->report.address_match,n->report.live);
    out(text);
    snprintf(text,sizeof(text),"bluetooth transport worker=%u tx=%u rx=%u error=%u queued=%u\n",
             worker_live,live_tx,live_rx,live_error,tx_bytes);out(text);
    pearl_bluetooth_bridge_status(out);
}
void pearl_bluetooth_address(void (*out)(const char *))
{
    const struct pearl_nv_identity *id=pearl_nv_identity();char text[160];
    if(!out)return;
    if(!id||!id->bt_valid){out("ERR no factory Bluetooth address\n");return;}
    const unsigned char *p=id->bt_mac;
    snprintf(text,sizeof(text),"Bluetooth factory=%02X:%02X:%02X:%02X:%02X:%02X controller_match=%u\n",
             p[0],p[1],p[2],p[3],p[4],p[5],native.report.address_match);
    out(text);
}
