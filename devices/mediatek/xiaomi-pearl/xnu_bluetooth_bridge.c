/* SPDX-License-Identifier: MIT
 * Real H4 transport between Pearl's single BTIF worker and bluetoothd.
 * Skywalk provider API follows XNU's nx_kpipe_loopback.c contract.
 */
#include <lk/pearl_bluetooth.h>
#include <lk/pearl_wifi_checkpoint.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <miscfs/devfs/devfs.h>
struct ifnet;
#include <skywalk/os_nexus.h>
#include <skywalk/os_channel.h>
#include <skywalk/os_packet.h>

extern void pearl_bluetooth_request_stop(void);
extern void IOSleep(unsigned int);
#define BT_PACKET_MAX 4096U
#define BT_RX_SLOTS 64U
#define BT_CTL_SLOTS 4U
static LCK_GRP_DECLARE(bt_bridge_group,"pearl-bt-bridge");
static LCK_MTX_DECLARE(bt_bridge_lock,&bt_bridge_group);
static unsigned char rx_packets[BT_RX_SLOTS][BT_PACKET_MAX];
static unsigned rx_lengths[BT_RX_SLOTS],rx_head,rx_count,rx_drops;
static nexus_controller_t controller;
static uuid_t domain_uuid,provider_uuid,instance_uuid;
static kern_channel_ring_t rx_ring,tx_ring;
static kern_pbufpool_t rx_pool,tx_pool;
static unsigned pipe_ready,pipe_connected,pipe_claimed,endpoints_ready;
static kern_ctl_ref controls[2];
struct bt_ctl_slot {
    kern_ctl_ref ref;
    u_int32_t unit;
    unsigned kind;
    unsigned used;
};
static struct bt_ctl_slot control_slots[BT_CTL_SLOTS];
static int authorized(void)
{
    uid_t uid=kauth_cred_getuid(kauth_cred_get());
    return uid==0||uid==501; /* Pearl's unmodified launch plist uses mobile. */
}
static int wait_ready(void)
{
    if(!authorized())return EPERM;
    /* Devices are discoverable before launchd. Sleep in the caller's thread
     * until the independent wireless owner finishes ROM/N9/BGF startup. */
    for(unsigned i=0;i<900;++i){
        if(pipe_ready&&pearl_bluetooth_transport_ready())return 0;
        IOSleep(100);
    }
    return ETIMEDOUT;
}

static errno_t domain_init(__unused kern_nexus_domain_provider_t p){return 0;}
static void domain_fini(__unused kern_nexus_domain_provider_t p){}
static errno_t pre_connect(__unused kern_nexus_provider_t provider,proc_t process,
    kern_nexus_t nexus,nexus_port_t port,kern_channel_t channel,void **context)
{
    (void)port;int error=0;
    lck_mtx_lock(&bt_bridge_lock);
    if(!authorized())error=EPERM;
    else if(pipe_claimed||!pearl_bluetooth_live_busy())error=EBUSY;
    else{
        error=kern_nexus_get_pbufpool(nexus,&tx_pool,&rx_pool);
        if(!error){pipe_claimed=1;*context=channel;}
    }
    lck_mtx_unlock(&bt_bridge_lock);
    pearl_wifi_log("YukinoXNU: BT Skywalk preconnect pid=%d rc=%d\n",proc_pid(process),error);
    return error;
}
static errno_t connected(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    __unused kern_channel_t channel)
{
    lck_mtx_lock(&bt_bridge_lock);pipe_connected=1;lck_mtx_unlock(&bt_bridge_lock);
    pearl_wifi_log("YukinoXNU: BT Skywalk connected\n");return 0;
}
static void pre_disconnect(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    __unused kern_channel_t channel)
{
    lck_mtx_lock(&bt_bridge_lock);pipe_connected=0;lck_mtx_unlock(&bt_bridge_lock);
}
static void disconnected(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    __unused kern_channel_t channel)
{
    lck_mtx_lock(&bt_bridge_lock);
    pipe_connected=pipe_claimed=0;tx_pool=rx_pool=NULL;rx_count=rx_head=0;
    lck_mtx_unlock(&bt_bridge_lock);
    pearl_wifi_log("YukinoXNU: BT Skywalk disconnected\n");
}
static errno_t ring_init(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    __unused kern_channel_t channel,kern_channel_ring_t ring,boolean_t tx,void **context)
{
    lck_mtx_lock(&bt_bridge_lock);
    if(tx)tx_ring=ring;else rx_ring=ring;*context=ring;
    lck_mtx_unlock(&bt_bridge_lock);return 0;
}
static void ring_fini(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    kern_channel_ring_t ring)
{
    lck_mtx_lock(&bt_bridge_lock);
    if(tx_ring==ring)tx_ring=NULL;if(rx_ring==ring)rx_ring=NULL;
    lck_mtx_unlock(&bt_bridge_lock);
}
static errno_t slot_init(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    __unused kern_channel_ring_t ring,channel_slot_t slot,__unused uint32_t index,
    struct kern_slot_prop **prop,void **context)
{*prop=NULL;*context=slot;return 0;}
static void slot_fini(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    __unused kern_channel_ring_t ring,__unused channel_slot_t slot,__unused uint32_t index){}
static errno_t sync_tx(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    kern_channel_ring_t ring,__unused uint32_t flags)
{
    kern_channel_slot_t slot=kern_channel_get_next_slot(ring,NULL,NULL),last=NULL;
    int error=0;
    while(slot){
        kern_packet_t packet=kern_channel_slot_get_packet(ring,slot);
        if(packet){
            kern_buflet_t b=kern_packet_get_next_buflet(packet,NULL);
            void *base=b?kern_buflet_get_data_address(b):NULL;
            unsigned offset=b?kern_buflet_get_data_offset(b):0;
            unsigned length=b?kern_buflet_get_data_length(b):0;
            unsigned limit=b?kern_buflet_get_data_limit(b):0;
            if(!base||!length||offset>limit||length>limit-offset||length>BT_PACKET_MAX){error=EINVAL;break;}
            if(pearl_bluetooth_enqueue((unsigned char *)base+offset,length)){error=ENOBUFS;break;}
            (void)kern_channel_slot_detach_packet(ring,slot,packet);
            if(tx_pool)kern_pbufpool_free(tx_pool,packet);
        }
        last=slot;slot=kern_channel_get_next_slot(ring,slot,NULL);
    }
    if(last)kern_channel_advance_slot(ring,last);
    (void)kern_channel_reclaim(ring);return error;
}
static errno_t sync_rx(__unused kern_nexus_provider_t p,__unused kern_nexus_t n,
    kern_channel_ring_t ring,__unused uint32_t flags)
{
    (void)kern_channel_reclaim(ring);
    kern_channel_slot_t slot=kern_channel_get_next_slot(ring,NULL,NULL),last=NULL;
    lck_mtx_lock(&bt_bridge_lock);
    while(slot&&rx_count&&rx_pool){
        kern_packet_t packet=0;
        if(kern_pbufpool_alloc_nosleep(rx_pool,1,&packet)||!packet)break;
        kern_buflet_t b=kern_packet_get_next_buflet(packet,NULL);
        void *base=b?kern_buflet_get_data_address(b):NULL;
        unsigned length=rx_lengths[rx_head];
        if(!base||length>kern_buflet_get_data_limit(b)){
            kern_pbufpool_free(rx_pool,packet);break;
        }
        memcpy(base,rx_packets[rx_head],length);
        if(kern_buflet_set_data_offset(b,0)||kern_buflet_set_data_length(b,(uint16_t)length)||
           kern_packet_finalize(packet)||kern_channel_slot_attach_packet(ring,slot,packet)){
            kern_pbufpool_free(rx_pool,packet);break;
        }
        rx_head=(rx_head+1)%BT_RX_SLOTS;--rx_count;
        last=slot;slot=kern_channel_get_next_slot(ring,slot,NULL);
    }
    lck_mtx_unlock(&bt_bridge_lock);
    if(last)kern_channel_advance_slot(ring,last);return 0;
}
void pearl_bluetooth_bridge_rx(const unsigned char *bytes,unsigned length)
{
    if(!bytes||!length||length>BT_PACKET_MAX)return;
    lck_mtx_lock(&bt_bridge_lock);
    if(pipe_connected){
        if(rx_count<BT_RX_SLOTS){
            unsigned tail=(rx_head+rx_count)%BT_RX_SLOTS;
            memcpy(rx_packets[tail],bytes,length);rx_lengths[tail]=length;++rx_count;
            /* ring_fini uses this same lock, so notify never sees a retired ring. */
            if(rx_ring)(void)kern_channel_notify(rx_ring,0);
        }else ++rx_drops;
    }else{
        for(unsigned s=0;s<BT_CTL_SLOTS;++s){
            if(control_slots[s].used&&control_slots[s].kind==0&&control_slots[s].ref){
                if(ctl_enqueuedata(control_slots[s].ref,control_slots[s].unit,(void *)(uintptr_t)bytes,length,0))++rx_drops;
            }
        }
    }
    lck_mtx_unlock(&bt_bridge_lock);
    if(length>=7&&bytes[0]==4&&(bytes[1]==14||bytes[1]==15))
        pearl_wifi_log("YukinoXNU: BT RX event=%02x len=%u status=%02x\n",bytes[1],length,bytes[1]==14?bytes[6]:bytes[3]);
}
static unsigned ctl_index(kern_ctl_ref ref){return ref==controls[1]?1:0;}
static errno_t ctl_connect(kern_ctl_ref ref,struct sockaddr_ctl *address,void **context)
{
    unsigned i=ctl_index(ref);
    uid_t uid=kauth_cred_getuid(kauth_cred_get());
    int e=wait_ready();
    if(e){
        pearl_wifi_log("YukinoXNU: BT control wait failed kind=%u pid=%d uid=%u rc=%d\n",
            i,proc_selfpid(),(unsigned)uid,e);
        return e;
    }
    int slot=-1;
    lck_mtx_lock(&bt_bridge_lock);
    if(!authorized())e=EPERM;
    else if(!pearl_bluetooth_live_busy())e=EBUSY;
    else{
        for(unsigned s=0;s<BT_CTL_SLOTS;++s){
            if(!control_slots[s].used){slot=(int)s;break;}
        }
        if(slot<0)e=EBUSY;
        else{
            control_slots[slot].ref=ref;
            control_slots[slot].unit=address->sc_unit;
            control_slots[slot].kind=i;
            control_slots[slot].used=1;
            *context=NULL;
        }
    }
    lck_mtx_unlock(&bt_bridge_lock);
    pearl_wifi_log("YukinoXNU: BT control connected kind=%u slot=%d pid=%d uid=%u rc=%d\n",
        i,slot,proc_selfpid(),(unsigned)uid,e);
    return e;
}
static errno_t ctl_disconnect(kern_ctl_ref ref,u_int32_t unit,__unused void *context)
{
    unsigned i=ctl_index(ref);
    lck_mtx_lock(&bt_bridge_lock);
    for(unsigned s=0;s<BT_CTL_SLOTS;++s){
        if(control_slots[s].used&&control_slots[s].ref==ref&&control_slots[s].unit==unit)
            control_slots[s].used=0;
    }
    lck_mtx_unlock(&bt_bridge_lock);
    pearl_wifi_log("YukinoXNU: BT control disconnected kind=%u unit=%u\n",i,(unsigned)unit);
    return 0;
}
static errno_t ctl_send(__unused kern_ctl_ref ref,__unused u_int32_t unit,
    __unused void *context,mbuf_t mbuf,__unused int flags)
{
    unsigned char bytes[BT_PACKET_MAX];size_t length=0;
    for(mbuf_t m=mbuf;m;m=mbuf_next(m)){
        size_t n=mbuf_len(m);
        if(n>sizeof(bytes)-length){mbuf_freem(mbuf);return EMSGSIZE;}
        memcpy(bytes+length,mbuf_data(m),n);length+=n;
    }
    int e=length?pearl_bluetooth_enqueue(bytes,(unsigned)length):0;
    mbuf_freem(mbuf);return e?ENOBUFS:0;
}
static errno_t ctl_setopt(__unused kern_ctl_ref ref,__unused u_int32_t unit,
    __unused void *context,int option,void *data,size_t length)
{
    pearl_wifi_log("YukinoXNU: BT control setopt=%08x bytes=%lu\n",option,(unsigned long)length);
    /* 20H392 bluetoothd at 0x100066f34 requests IOAOSSKYSETCHANNELSPEC(0x800c5414)
     * with {1024, 63, 63}, followed by TIOCSETA/W/F (0x80487414..16) at 0x1000671c8. */
    if((unsigned)option==0x80487414U||(unsigned)option==0x80487415U||(unsigned)option==0x80487416U)
        return 0;
    if((unsigned)option!=0x800c5414U)return ENOPROTOOPT;
    if(!data||length!=12)return EINVAL;
    uint32_t specification[3];memcpy(specification,data,sizeof(specification));
    return specification[0]==1024&&specification[1]==63&&specification[2]==63?0:EINVAL;
}
static errno_t ctl_getopt(__unused kern_ctl_ref ref,__unused u_int32_t unit,
    __unused void *context,int option,void *data,size_t *length)
{
    pearl_wifi_log("YukinoXNU: BT control getopt=%08x bytes=%lu\n",option,(unsigned long)(length?*length:0));
    if((unsigned)option==0x40487413U){
        if(data&&length&&*length)memset(data,0,*length);
        return 0;
    }
    if((unsigned)option!=0x40105412U)return ENOPROTOOPT;
    if(!length||!data||*length<sizeof(uuid_t))return EINVAL;
    if(!pipe_ready)return ENXIO;
    uuid_copy(data,instance_uuid);*length=sizeof(uuid_t);return 0;
}
static int dev_open(__unused dev_t d,__unused int flags,__unused int type,__unused struct proc *p)
{
    /* spec_open holds devsw_lock across this call. Never wait for firmware
     * here; readiness belongs to the socket connect callback, whose socket
     * lock is released by kern_control before entering the driver. */
    int e=authorized()?0:EPERM;
    pearl_wifi_log("YukinoXNU: BT device open minor=%d pid=%d rc=%d\n",minor(d),proc_selfpid(),e);
    return e;
}
static int dev_close(__unused dev_t d,__unused int flags,__unused int type,__unused struct proc *p){return 0;}
static int dev_read(__unused dev_t d,__unused struct uio *u,__unused int flags){return 0;}
static int dev_write(__unused dev_t d,struct uio *u,__unused int flags)
{
    if(u)uio_setresid(u,0);
    return 0;
}
static int dev_ioctl(dev_t d,u_long command,__unused caddr_t data,__unused int flags,__unused struct proc *p)
{
    pearl_wifi_log("YukinoXNU: BT device minor=%d ioctl=%lx\n",minor(d),command);
    return 0;
}
static const struct cdevsw bt_devices={
    .d_open=dev_open,.d_close=dev_close,.d_read=dev_read,.d_write=dev_write,
    .d_ioctl=dev_ioctl,.d_stop=eno_stop,.d_reset=eno_reset,.d_select=eno_select,
    .d_mmap=eno_mmap,.d_strategy=eno_strat,.d_type=0
};
static int prepare_endpoints(void)
{
    if(endpoints_ready)return 0;
    const char *names[]={"com.apple.uart.bluetooth","com.apple.uart.sk.bluetooth"};
    for(unsigned i=0;i<2;++i){
        struct kern_ctl_reg registration={0};
        strlcpy(registration.ctl_name,names[i],sizeof(registration.ctl_name));
        registration.ctl_flags=CTL_FLAG_REG_SOCK_STREAM;
        registration.ctl_sendsize=registration.ctl_recvsize=65536;
        registration.ctl_connect=ctl_connect;registration.ctl_disconnect=ctl_disconnect;
        registration.ctl_send=ctl_send;registration.ctl_setopt=ctl_setopt;registration.ctl_getopt=ctl_getopt;
        int e=ctl_register(&registration,&controls[i]);if(e)return e;
    }
    int major=cdevsw_add(-1,&bt_devices);
    if(major<0)return ENXIO;
    /* The stock daemon checks this UART discovery node before it opens the
     * Skywalk socket. H4 data uses the registered kernel controls above. */
    const char *nodes[]={"btwake","btreset","btpoweroff","uart.bluetooth"};
    for(unsigned i=0;i<4;++i)
        if(!devfs_make_node(makedev(major,i),DEVFS_CHAR,501,GID_WHEEL,0666,"%s",nodes[i]))return ENXIO;
    endpoints_ready=1;return 0;
}
int pearl_bluetooth_bridge_start(void)
{
    if(pipe_ready)return 0;
    struct kern_nexus_domain_provider_init domain={
        .nxdpi_version=KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION,
        .nxdpi_init=domain_init,.nxdpi_fini=domain_fini
    };
    struct kern_nexus_provider_init provider={
        .nxpi_version=KERN_NEXUS_PROVIDER_CURRENT_VERSION,.nxpi_flags=NXPIF_VIRTUAL_DEVICE,
        .nxpi_pre_connect=pre_connect,.nxpi_connected=connected,
        .nxpi_pre_disconnect=pre_disconnect,.nxpi_disconnected=disconnected,
        .nxpi_ring_init=ring_init,.nxpi_ring_fini=ring_fini,
        .nxpi_slot_init=slot_init,.nxpi_slot_fini=slot_fini,
        .nxpi_sync_tx=sync_tx,.nxpi_sync_rx=sync_rx
    };
    struct kern_nexus_init instance={.nxi_version=KERN_NEXUS_CURRENT_VERSION};
    nexus_attr_t attr=NULL;int e;
    if((e=kern_nexus_register_domain_provider(NEXUS_TYPE_KERNEL_PIPE,(const uint8_t *)"pearl-bt",&domain,sizeof(domain),&domain_uuid)))return e;
    if((e=kern_nexus_controller_create(&controller)))return e;
    if((e=kern_nexus_attr_create(&attr)))return e;
    const struct {unsigned key;uint64_t value;} fields[]={
        {NEXUS_ATTR_ANONYMOUS,1},{NEXUS_ATTR_TX_RINGS,1},{NEXUS_ATTR_RX_RINGS,1},
        {NEXUS_ATTR_TX_SLOTS,64},{NEXUS_ATTR_RX_SLOTS,64},{NEXUS_ATTR_SLOT_BUF_SIZE,BT_PACKET_MAX}
    };
    for(unsigned i=0;i<sizeof(fields)/sizeof(fields[0]);++i){
        if((e=kern_nexus_attr_set(attr,fields[i].key,fields[i].value))){kern_nexus_attr_destroy(attr);return e;}
    }
    e=kern_nexus_controller_register_provider(controller,domain_uuid,(const uint8_t *)"com.yukino.pearl.bluetooth",&provider,sizeof(provider),attr,&provider_uuid);
    kern_nexus_attr_destroy(attr);if(e)return e;
    if((e=kern_nexus_controller_alloc_provider_instance(controller,provider_uuid,NULL,NULL,&instance_uuid,&instance)))return e;
    if((e=prepare_endpoints()))return e;
    pipe_ready=1;
    pearl_wifi_log("YukinoXNU: BT H4 Skywalk and control transport ready\n");return 0;
}
void pearl_bluetooth_bridge_prepare(void)
{
    int mode=0;
    if(PE_parse_boot_argn("btp",&mode,sizeof(mode))&&mode==2){
        printf("YukinoXNU: BT preparing discovery endpoints before launchd\n");
        int e=prepare_endpoints();
        printf("YukinoXNU: BT discovery before launchd result=%d\n",e);
    }
}
void pearl_bluetooth_bridge_status(void (*out)(const char *))
{
    if(!out)return;char text[160];
    unsigned c0=0,c1=0;
    lck_mtx_lock(&bt_bridge_lock);
    for(unsigned s=0;s<BT_CTL_SLOTS;++s){
        if(!control_slots[s].used)continue;
        if(control_slots[s].kind==0)++c0;else ++c1;
    }
    lck_mtx_unlock(&bt_bridge_lock);
    snprintf(text,sizeof(text),"bluetooth bridge ready=%u connected=%u controls=%u/%u rx=%u drop=%u\n",
             pipe_ready,pipe_connected,c0,c1,rx_count,rx_drops);out(text);
}
