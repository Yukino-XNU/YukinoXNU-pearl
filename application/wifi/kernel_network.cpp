/* Native BSD Apple80211 control interface. Firmware commands are executed
 * exclusively by kernel_wifi's owner, never under a socket/ifnet callback.
 * IO80211Interface is our registry service, not Apple's binary C++ ABI. */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <lk/wifi_registry.h>
extern "C" {
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/mbuf.h>
#include <sys/systm.h>
#include <sys/sockio.h>
#include <sys/kern_event.h>
#include <sys/kpi_socket.h>
#include <sys/sys_domain.h>
#include <sys/conf.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <net/bpf.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_types.h>
#include <net/if_dl.h>
#include <net/ethernet.h>
#include <net/kpi_interface.h>
#include <kern/clock.h>
#include <mach/vm_param.h>
#include <lk/xnu_wifi.h>
#include <lk/wifi_ios.h>
#include <lk/wifi_scan.h>
/* Internal DLIL entry used by the source-built kernel. The full dlil.h pulls
 * private classq headers which are intentionally absent from exported KPI. */
int dlil_post_msg(struct ifnet *,u_int32_t,u_int32_t,struct net_event_data *,u_int32_t,boolean_t);
/* Internal character-device entry; used only by the explicit QEMU fixture. */
int bpfopen(dev_t,int,int,struct proc *);
extern const int nchrdev;
int proto_plumb(protocol_family_t,ifnet_t);
int yukino_wifi_stack_start(void *,uint64_t,unsigned);
void yukino_wifi_stack_stop(void);
}
static_assert(sizeof(lk_wifi_ios_request)==40,"iOS16 ioctl size");
static_assert(__builtin_offsetof(lk_wifi_ios_request,data)==32,"iOS16 user pointer");
OSDefineMetaClassAndStructors(IONetworkInterface,IOService);
OSDefineMetaClassAndStructors(IO80211Interface,IONetworkInterface);
OSDefineMetaClassAndStructors(IO80211Controller,IOService);
/* One physical adapter. Keep callback storage and its lock valid even after
 * asynchronous ifnet_detach; no callback retains the worker's stack probe. */
static struct {
    IOLock *lock;
    ifnet_t interface;
    IO80211Interface *service;
    lk_wifi_ios_state state;
    bool alive,pending,inflight;
    unsigned requested,generation,completed;
    int error;
    unsigned char mac[6];
    char name[16];
    unsigned logged[2][8];
    bool scan_pending,scan_busy;
    unsigned scan_count,scan_cursor,scan_generation,ssid_bytes,scan_result_logs;
    unsigned char ssid[32],bssid[6],channels[32];
    lk_wifi_bss bss[LK_WIFI_SCAN_MAX];
    unsigned known_count;
    lk_wifi_bss known[LK_WIFI_SCAN_MAX];
    lk_wifi_network_status status;
    lk_wifi_station_status station;
    bool join_pending,disconnect_pending;
    lk_wifi_join join;lk_wifi_bss join_ap;
    unsigned tx_head,tx_tail,tx_count;
    unsigned output_logs,input_logs,media_logs;
    struct {unsigned size;unsigned char data[LK_WIFI_STATION_FRAME];} tx[64];
} net;
/* Requests include a 5456-byte scan buffer. Keep it off the 16KB kernel
 * stack and free it on every early return, including interrupted power waits. */
struct RequestBuffer {
    void *data;unsigned size;
    RequestBuffer(unsigned n):data(IOMalloc(n)),size(n){}
    ~RequestBuffer(){if(data)IOFree(data,size);}
};
static unsigned get32(const unsigned char *p){return p[0]|(unsigned)p[1]<<8|(unsigned)p[2]<<16|(unsigned)p[3]<<24;}
static bool controller_mac(IOService *controller,const unsigned char *address)
{
    OSData *mac=OSData::withBytes(address,6);if(!mac)return false;
    bool ok=controller->setProperty("IOMACAddress",mac);
    controller->setProperty("IOBuiltin",true);mac->release();return ok;
}
static int post_event(const char *interface_name,unsigned code,const void *payload,unsigned bytes)
{
    struct kev_msg message={};
    /* Original iOS __openEventSocket filter: vendor1/class6/subclass1.
     * __eventRead consumes a 16-byte interface name after the24-byte header. */
    char name[16]={};strlcpy(name,interface_name,sizeof(name));
    message.vendor_code=1;message.kev_class=6;message.kev_subclass=1;message.event_code=code;
    message.dv[0].data_ptr=name;message.dv[0].data_length=sizeof(name);
    if(bytes){message.dv[1].data_ptr=(void *)payload;message.dv[1].data_length=bytes;}
    int e=kev_post_msg(&message);
    if(e)IOLog("YukinoXNU: Apple80211 event=%u rc=%d\n",code,e);
    return e;
}
static void event(unsigned code,const void *payload=NULL,unsigned bytes=0)
{(void)post_event(net.name,code,payload,bytes);}
extern "C" void yukino_wifi_publish_mac(const unsigned char *mac)
{
    unsigned any=0;if(!mac || (mac[0]&1))return;
    for(unsigned i=0;i<6;++i)any|=mac[i];if(!any)return;
    /* MobileGestalt20H392 probes chosen/mac-address-wifi0, then the
     * wlan DT node's local-mac-address. Publish the actual nvdata identity. */
    OSData *value=OSData::withBytes(mac,6);if(!value)return;
    const char *paths[]={"/chosen","/wlan"};
    const char *keys[]={"mac-address-wifi0","local-mac-address"};
    for(unsigned i=0;i<2;++i){
        IORegistryEntry *entry=IORegistryEntry::fromPath(paths[i],gIODTPlane);
        if(entry){entry->setProperty(keys[i],value);entry->release();}
    }
    value->release();
}
static errno_t output(ifnet_t interface,mbuf_t packet)
{
    if(!net.lock){mbuf_freem(packet);return ENETDOWN;}
    unsigned bytes=(unsigned)mbuf_pkthdr_len(packet);int e=0;
    IOLockLock(net.lock);
    if(!net.alive || net.station.phase!=LK_WIFI_STA_RUN)e=ENETDOWN;
    else if(bytes<14 || bytes>1514)e=EMSGSIZE;
    else if(net.tx_count==64)e=ENOBUFS;
    else {auto &slot=net.tx[net.tx_tail];e=mbuf_copydata(packet,0,bytes,slot.data);
        if(!e){
            if(net.output_logs<12){
                unsigned et=((unsigned)slot.data[12]<<8)|slot.data[13];
                ++net.output_logs;
                IOLog("YukinoXNU: WiFi en0 output bytes=%u et=%04x q=%u\n",bytes,et,net.tx_count+1);
            }
            slot.size=bytes;net.tx_tail=(net.tx_tail+1)%64;++net.tx_count;
        }}
    IOLockUnlock(net.lock);
    if(!e){
        bpf_tap_out(interface,DLT_EN10MB,packet,NULL,0);
        ifnet_stat_increment_out(interface,1,bytes,0);
    }else{
        ifnet_stat_increment_out(interface,0,0,1);
    }
    mbuf_freem(packet);return e;
}
static void detached(ifnet_t interface){ifnet_release(interface);}
static int result(unsigned type,bool set,int error)
{
    IOLockLock(net.lock);
    if(set)++net.status.sets;else ++net.status.gets;
    net.status.last_type=type;net.status.last_error=error;
    IOLockUnlock(net.lock);return error;
}
static errno_t media(void *data,unsigned size)
{
    lk_u64 address;unsigned count;
    int error=lk_wifi_ios_media(data,size,&address,&count);
    if(!error && count){
        if(address>=MACH_VM_MAX_ADDRESS || count>MACH_VM_MAX_ADDRESS-address)error=EFAULT;
        else {const unsigned word=0x80;error=copyout(&word,(user_addr_t)address,count);}
    }
    if(!error && net.lock){
        IOLockLock(net.lock);bool up=net.station.phase==LK_WIFI_STA_RUN;
        unsigned mlogs=net.media_logs;if(up && mlogs<4)++net.media_logs;
        IOLockUnlock(net.lock);
        /* struct ifmediareq: ifm_mask is at +20, ifm_status is at +24. */
        ((unsigned char *)data)[24]=up ? 3:1;
        if(up && mlogs<4)IOLog("YukinoXNU: WiFi en0 media status=%u\n",((unsigned char *)data)[24]);
    }
    if(net.lock){IOLockLock(net.lock);++net.status.media;IOLockUnlock(net.lock);}
    return error;
}
static errno_t ioctl(ifnet_t interface,unsigned long cmd,void *data)
{
    if(!data && cmd!=SIOCSIFFLAGS)return EINVAL;
    unsigned media_size=lk_wifi_ios_media_size(cmd);
    if(media_size)return media(data,media_size);
    if(cmd==SIOCSIFFLAGS){
        if(net.lock && !(ifnet_flags(interface)&IFF_UP)){
            IOLockLock(net.lock);net.disconnect_pending=true;net.join_pending=false;
            net.tx_count=0;lk_wifi_secret_clear(&net.join,sizeof(net.join));IOLockUnlock(net.lock);
        }
        return 0;
    }
    if(cmd==SIOCSIFADDR){
        IOLog("YukinoXNU: WiFi en0 SIOCSIFADDR\n");
        return ifnet_set_flags(interface,IFF_UP,IFF_UP);
    }
    if(cmd==SIOCADDMULTI || cmd==SIOCDELMULTI)return 0;
    if(cmd==SIOCGIFDEVMTU){
        struct ifreq *ifr=(struct ifreq *)data;
        ifr->ifr_devmtu.ifdm_current=ifnet_mtu(interface);
        ifr->ifr_devmtu.ifdm_max=ETHERMTU;
        ifr->ifr_devmtu.ifdm_min=576;
        return 0;
    }
    if(cmd==SIOCSIFMTU){unsigned mtu=((ifreq *)data)->ifr_mtu;
        return mtu>=576 && mtu<=1500 ? ifnet_set_mtu(interface,mtu):EINVAL;}
    if(cmd!=LK_WIFI_IOS_GET && cmd!=LK_WIFI_IOS_SET)return EOPNOTSUPP;
    lk_wifi_ios_request r;memcpy(&r,data,sizeof(r));
    if(cmd==LK_WIFI_IOS_SET && r.type==22 && !strncmp(r.name,net.name,sizeof(r.name))){
        IOLockLock(net.lock);net.disconnect_pending=true;net.join_pending=false;lk_wifi_secret_clear(&net.join,sizeof(net.join));
        IOLockUnlock(net.lock);return result(r.type,true,0);
    }
    if(cmd==LK_WIFI_IOS_GET && !strncmp(r.name,net.name,sizeof(r.name)) && !r.data && !r.length &&
       (r.type==13 || r.type==15 || r.type==21 || r.type==50)){
        IOLockLock(net.lock);
        if(!net.alive){IOLockUnlock(net.lock);return result(r.type,false,ENXIO);}
        lk_wifi_ios_state state=net.state;
        lk_wifi_station_status station=net.station;
        bool scanning=net.scan_busy;
        unsigned bit=r.type&255;
        bool log=!(net.logged[0][bit/32]&(1U<<(bit%32)));
        if(log)net.logged[0][bit/32]|=1U<<(bit%32);
        IOLockUnlock(net.lock);
        unsigned char scalar[8]={};unsigned used=0;
        int error=lk_wifi_ios_query(&state,&station,r.type,scalar,sizeof(scalar),&used);
        unsigned value=0;
        if(!error && used>=8){
            value=get32(scalar+4);
            if(r.type==13 && !value && scanning)value=1;
            ((lk_wifi_ios_request *)data)->value=value;
        }
        if(log || (r.type==21 && value))IOLog("YukinoXNU: Apple80211 GET scalar type=%u value=%u rc=%d\n",r.type,value,error);
        return result(r.type,false,error);
    }
    if(strncmp(r.name,net.name,sizeof(r.name)) || !r.data || !r.length || r.length>LK_WIFI_IOS_DATA_MAX ||
       r.data>=MACH_VM_MAX_ADDRESS || r.length>MACH_VM_MAX_ADDRESS-r.data)return result(r.type,cmd==LK_WIFI_IOS_SET,EINVAL);
    RequestBuffer storage(r.length);if(!storage.data)return result(r.type,cmd==LK_WIFI_IOS_SET,ENOMEM);
    unsigned char *buffer=(unsigned char *)storage.data;unsigned used=0;
    IOLockLock(net.lock);
    if(!net.alive){IOLockUnlock(net.lock);return result(r.type,cmd==LK_WIFI_IOS_SET,ENXIO);}
    lk_wifi_ios_state state=net.state;
    unsigned direction=cmd==LK_WIFI_IOS_SET,bit=r.type&255;
    bool log=r.type<256 && !(net.logged[direction][bit/32]&(1U<<(bit%32)));
    if(log)net.logged[direction][bit/32]|=1U<<(bit%32);
    IOLockUnlock(net.lock);
    int error;
    if(cmd==LK_WIFI_IOS_GET){
        if(r.type==11){
            IOLockLock(net.lock);
            unsigned generation=net.scan_generation,cursor=net.scan_cursor;
            unsigned count=net.scan_count,busy=net.scan_busy;
            bool trace=net.scan_result_logs<24;
            if(trace)++net.scan_result_logs;
            /* Original20H392 treats BSD EIO(5) as end-of-list, not ENOENT.
             * Keep actual scan failures distinguishable from that sentinel. */
            error=net.scan_busy ? EBUSY:net.status.scan_error ? ETIMEDOUT:
                net.scan_cursor==net.scan_count ? EIO:
                lk_wifi_scan_ios(&net.bss[net.scan_cursor],buffer,r.length,&used);
            IOLockUnlock(net.lock);
            /* User faults must never hold the lock needed by the MCU owner. */
            if(!error){error=copyout(buffer,(user_addr_t)r.data,used);
                IOLockLock(net.lock);
                if(!error){if(generation==net.scan_generation && cursor==net.scan_cursor)++net.scan_cursor;else error=EBUSY;}
                IOLockUnlock(net.lock);}
            if(!error)((lk_wifi_ios_request *)data)->length=used;
            if(trace)IOLog("YukinoXNU: Apple80211 scan read gen=%u cursor=%u/%u busy=%u length=%u used=%u value=%u ch=%u rssi=%d ie=%u rc=%d\n",
                generation,cursor,count,busy,r.length,used,r.value,
                !error?get32(buffer+8):0,!error?(int)(short)(buffer[22]|unsigned(buffer[23])<<8):0,
                !error?(unsigned)(buffer[138]|unsigned(buffer[139])<<8):0,error);
            return result(r.type,false,error);
        }
        if(r.type==103){
            IOLockLock(net.lock);
            bool associated=net.station.phase==LK_WIFI_STA_RUN;
            lk_wifi_bss ap=net.join_ap;
            IOLockUnlock(net.lock);
            error=associated ? lk_wifi_scan_ios(&ap,buffer,r.length,&used):ENXIO;
            if(!error)error=copyout(buffer,(user_addr_t)r.data,used);
            if(!error)((lk_wifi_ios_request *)data)->length=used;
            if(log)IOLog("YukinoXNU: Apple80211 GET type=103 length=%u used=%u rc=%d\n",r.length,used,error);
            return result(r.type,false,error);
        }
        IOLockLock(net.lock);lk_wifi_station_status station=net.station;IOLockUnlock(net.lock);
        error=lk_wifi_ios_query(&state,&station,r.type,buffer,r.length,&used);
        if(!error)error=copyout(buffer,(user_addr_t)r.data,used);
        if(!error){((lk_wifi_ios_request *)data)->length=used;}
    }else{
        if(r.type==20){
            error=copyin((user_addr_t)r.data,buffer,r.length);lk_wifi_join join={};
            if(!error)error=lk_wifi_ios_join(buffer,r.length,&join);
            lk_wifi_secret_clear(buffer,r.length);
            if(!error){
                IOLockLock(net.lock);
                if(!net.alive || !net.state.enabled)error=ENETDOWN;
                else if(net.scan_busy || net.pending || net.inflight || net.join_pending ||
                    (net.station.phase!=LK_WIFI_STA_DOWN && net.station.phase!=LK_WIFI_STA_FAILED && net.station.phase!=LK_WIFI_STA_RUN))error=EBUSY;
                else {
                    unsigned any=0;for(unsigned i=0;i<6;++i)any|=join.bssid[i];int best=-1;bool from_known=false;
                    for(unsigned i=0;i<net.scan_count;++i){const auto &b=net.bss[i];
                        if(b.ssid_bytes==join.ssid_bytes && !memcmp(b.ssid,join.ssid,join.ssid_bytes) &&
                           (!any || !memcmp(b.bssid,join.bssid,6)) && (best<0 || b.rssi>net.bss[best].rssi))best=(int)i;}
                    if(best<0){
                        for(unsigned i=0;i<net.known_count;++i){const auto &b=net.known[i];
                            if(b.ssid_bytes==join.ssid_bytes && !memcmp(b.ssid,join.ssid,join.ssid_bytes) &&
                               (!any || !memcmp(b.bssid,join.bssid,6)) && (best<0 || b.rssi>net.known[best].rssi)){best=(int)i;from_known=true;}}
                    }
                    if(best<0)error=ENOENT;
                    else {net.join=join;net.join_ap=from_known ? net.known[best]:net.bss[best];net.join_pending=true;}
                }
                IOLockUnlock(net.lock);
            }
            IOLog("YukinoXNU: Apple80211 associate SSID_bytes=%u WPA2=%u queued=%u rc=%d\n",join.ssid_bytes,join.auth_upper==8,!error,error);
            lk_wifi_secret_clear(&join,sizeof(join));return result(r.type,true,error);
        }
        if(r.type==10){
            error=copyin((user_addr_t)r.data,buffer,r.length);
            if(!error)error=lk_wifi_ios_scan(buffer,r.length);
            if(error)return result(r.type,true,error);
            IOLockLock(net.lock);
            if(!net.alive)error=ENXIO;
            else if(!net.state.enabled)error=ENETDOWN;
            else if(net.scan_busy || net.pending || net.inflight || net.join_pending ||
                (net.station.phase>LK_WIFI_STA_DOWN && net.station.phase<=LK_WIFI_STA_RUN))error=EBUSY;
            else {
                net.scan_pending=net.scan_busy=true;net.scan_count=net.scan_cursor=0;++net.scan_generation;
                net.ssid_bytes=get32(buffer+16);memcpy(net.ssid,buffer+20,net.ssid_bytes);memcpy(net.bssid,buffer+8,6);
                memset(net.channels,0,sizeof(net.channels));
                unsigned count=get32(buffer+68);
                if(!count)memset(net.channels,255,sizeof(net.channels));
                for(unsigned i=0;i<count;++i){unsigned ch=get32(buffer+76+i*12);net.channels[ch/8]|=1U<<(ch%8);}
                ++net.status.scans;net.status.results=0;net.status.scan_error=0;
            }
            IOLockUnlock(net.lock);
            IOLog("YukinoXNU: Apple80211 scan request length=%u channel_filter=%u rc=%d\n",r.length,get32(buffer+68),error);
            return result(r.type,true,error);
        }
        if(r.type!=19)return result(r.type,true,EOPNOTSUPP);
        if(r.length!=24)return result(r.type,true,EINVAL);
        error=copyin((user_addr_t)r.data,buffer,r.length);
        unsigned enabled=0;if(!error)error=lk_wifi_ios_power(buffer,r.length,&enabled);
        if(error)return result(r.type,true,error);
        IOLockLock(net.lock);
        if(!net.alive)error=ENXIO;
        else if(net.pending || net.inflight)error=EBUSY;
        else if(net.state.enabled!=enabled){
            if(!enabled){net.join_pending=false;net.tx_count=0;net.known_count=0;lk_wifi_secret_clear(&net.join,sizeof(net.join));}
            net.pending=true;net.requested=enabled;unsigned generation=++net.generation;
            uint64_t deadline;clock_interval_to_deadline(4,kSecondScale,&deadline);
            while(net.alive && net.completed!=generation){
                int result=IOLockSleepDeadline(net.lock,&net.completed,deadline,THREAD_INTERRUPTIBLE);
                if(result==THREAD_TIMED_OUT || result==THREAD_INTERRUPTED){error=ETIMEDOUT;break;}
            }
            if(!error)error=net.alive ? net.error:ENXIO;
        }
        IOLockUnlock(net.lock);
    }
    if(log)IOLog("YukinoXNU: Apple80211 %s type=%u length=%u rc=%d\n",cmd==LK_WIFI_IOS_GET ? "GET":"SET",r.type,r.length,error);
    return result(r.type,cmd==LK_WIFI_IOS_SET,error);
}
static int allocate(const char *name,unsigned unit,const unsigned char *mac,ifnet_t *interface,ifnet_output_func send=output)
{
    ifnet_init_eparams params={};params.ver=IFNET_INIT_CURRENT_VERSION;params.len=sizeof(params);
    params.flags=IFNET_INIT_LEGACY|IFNET_INIT_NX_NOAUTO;
    params.uniqueid=mac;params.uniqueid_len=6;params.name=name;params.unit=unit;
    params.family=IFNET_FAMILY_ETHERNET;params.type=IFT_ETHER;params.subfamily=IFNET_SUBFAMILY_WIFI;
    params.output=send;params.demux=ether_demux;params.add_proto=ether_add_proto;params.del_proto=ether_del_proto;
    params.check_multi=ether_check_multi;params.framer_extended=ether_frameout_extended;
    static const unsigned char broadcast[6]={255,255,255,255,255,255};
    params.broadcast_addr=broadcast;params.broadcast_len=6;params.ioctl=ioctl;params.detach=detached;
    int error=ifnet_allocate_extended(&params,interface);if(error)return error;
    /* DLIL doesn't infer these from family/type. Without addrlen, attach(NULL)
     * creates a zero-length AF_LINK address and set_lladdr(mac,6) returns EINVAL. */
    if((error=ifnet_set_addrlen(*interface,ETHER_ADDR_LEN)) ||
       (error=ifnet_set_hdrlen(*interface,sizeof(ether_header))) ||
       (error=ifnet_set_mtu(*interface,1500)) ||
       (error=ifnet_set_flags(*interface,IFF_BROADCAST|IFF_SIMPLEX|IFF_MULTICAST,0xffff))){
        ifnet_release(*interface);*interface=NULL;
    }
    return error;
}
static int attach(ifnet_t interface,const unsigned char *mac)
{
    sockaddr_dl address={};address.sdl_len=sizeof(address);address.sdl_family=AF_LINK;
    address.sdl_type=IFT_ETHER;address.sdl_alen=ETHER_ADDR_LEN;
    memcpy(LLADDR(&address),mac,ETHER_ADDR_LEN);
    return ifnet_attach(interface,&address);
}
static int failed(int error){net.status.error=error;return error;}
extern "C" int yukino_wifi_network_start(void *provider,const struct lk_wifi_probe *p)
{
    if(!provider || !p || !p->control_ready || !p->device_active || p->nvram_stage!=5 || p->nvram_error)return EINVAL;
    if(net.lock)return EBUSY;
    net.lock=IOLockAlloc();if(!net.lock)return ENOMEM;
    memcpy(net.mac,p->nvram.mac,6);memcpy(net.state.country,p->nvram.country,2);net.state.enabled=net.state.station=1;
    net.state.scan_dualband=p->scan_dualband;
    net.status.stage=1;
    int error=allocate("en",0,net.mac,&net.interface);if(error)return failed(error);
    net.status.stage=2;error=attach(net.interface,net.mac);
    if(error){ifnet_release(net.interface);net.interface=NULL;return error;}
    net.status.stage=3;unsigned char actual[6];
    error=ifnet_lladdr_copy_bytes(net.interface,actual,sizeof(actual));
    if(!error && (memcmp(actual,net.mac,6) || ifnet_addrlen(net.interface)!=6 || ifnet_hdrlen(net.interface)!=14))error=EINVAL;
    if(error){yukino_wifi_network_stop();return failed(error);}
    /* DHCP/ARP open /dev/bpf and BIOCSETIF before an IP address exists.
     * ifnet_attach alone does not register a BPF data-link provider. */
    error=bpf_attach(net.interface,DLT_EN10MB,sizeof(ether_header),NULL,NULL);
    if(error){yukino_wifi_network_stop();return failed(error);}
    snprintf(net.name,sizeof(net.name),"%s%u",ifnet_name(net.interface),ifnet_unit(net.interface));
    net.service=new IO80211Interface;
    if(!net.service || !net.service->init() || !net.service->attach((IOService *)provider)){
        if(net.service){net.service->release();net.service=NULL;}
        yukino_wifi_network_stop();return failed(ENOMEM);
    }
    net.service->setName(net.name);net.service->setProperty("BSD Name",net.name);
    /* __Apple80211FindService builds IOPropertyMatch{IOInterfaceName:name},
     * not a BSD Name match. Missing it prevents binding before GET12. */
    net.service->setProperty("IOInterfaceName",net.name);
    net.service->setProperty("IOInterfaceNamePrefix","en");
    net.service->setProperty("IOInterfaceUnit",ifnet_unit(net.interface),32);
    net.service->setProperty("IOInterfaceType",IFT_ETHER,32);
    net.service->setProperty("IOInterfaceSubType",IFNET_SUBFAMILY_WIFI,32);
    net.service->setProperty("IOInterfaceState",1,32); /* Already registered with BSD. */
    /* Original iOS __isInfraInterface rejects a service without this role,
     * even when its class and BSD name match. */
    net.service->setProperty("IO80211InterfaceRole","Infrastructure");
    net.service->setProperty("IOBuiltin",true);
    net.service->setProperty("IOPrimaryInterface",true);
    net.service->setProperty("IO80211ControlReady",true);
    net.service->setProperty("IO80211AssociationReady",true);
    net.service->setProperty("IO80211PowerState",1,32);
    /* configd reads the controller dictionary, not the child's MAC. */
    if(!controller_mac((IOService *)provider,net.mac)){yukino_wifi_network_stop();return failed(ENOMEM);}
    IOLockLock(net.lock);net.alive=true;net.status.stage=4;IOLockUnlock(net.lock);
    if(yukino_wifi_stack_start(provider,net.service->getRegistryEntryID(),ifnet_unit(net.interface))){
        yukino_wifi_network_stop();return failed(ENOMEM);
    }
    net.service->registerService();
    IOLog("YukinoXNU: iOS IO80211Interface %s attached; BSD/BPF ready, link down (station pending)\n",net.name);
    return 0;
}
extern "C" int yukino_wifi_network_scan_request(void)
{
    if(!net.lock || !IOLockTryLock(net.lock))return 0;
    int pending=net.alive && net.scan_pending;
    if(pending)net.scan_pending=false;IOLockUnlock(net.lock);return pending;
}
extern "C" int yukino_wifi_network_join_request(struct lk_wifi_join *j,struct lk_wifi_bss *b)
{
    if(!net.lock || !j || !b || !IOLockTryLock(net.lock))return 0;
    int pending=net.alive && net.join_pending;
    if(pending){*j=net.join;*b=net.join_ap;net.join_pending=false;lk_wifi_secret_clear(&net.join,sizeof(net.join));}
    IOLockUnlock(net.lock);return pending;
}
extern "C" int yukino_wifi_network_disconnect_request(void)
{
    if(!net.lock || !IOLockTryLock(net.lock))return 0;int pending=net.disconnect_pending;
    net.disconnect_pending=false;IOLockUnlock(net.lock);return pending;
}
extern "C" int yukino_wifi_network_transmit(void *p,unsigned capacity,unsigned *bytes)
{
    if(!net.lock || !p || !bytes || !IOLockTryLock(net.lock))return 0;int ready=net.alive && net.tx_count;
    if(ready){auto &slot=net.tx[net.tx_head];if(slot.size>capacity)ready=0;
        else {*bytes=slot.size;memcpy(p,slot.data,slot.size);net.tx_head=(net.tx_head+1)%64;--net.tx_count;}}
    IOLockUnlock(net.lock);return ready;
}
extern "C" void yukino_wifi_network_station(const struct lk_wifi_station_status *s)
{
    if(!net.lock || !s)return;
    IOLockLock(net.lock);unsigned before=net.station.phase;bool up=s->phase==LK_WIFI_STA_RUN;
    net.station=*s;net.status.station_phase=s->phase;
    /* wifid commonly sends DISASSOCIATE after a failed join. Keep the last
     * failure visible until a new association actually starts. */
    if(s->phase==LK_WIFI_STA_FAILED || s->phase==LK_WIFI_STA_CONFIG || s->phase==LK_WIFI_STA_RUN){
        net.status.station_error=s->error;net.status.failed_phase=s->failed_phase;
        net.status.failed_command=s->failed_command;
        net.status.channel_ack=s->channel_ack;net.status.channel_grant=s->channel_grant;
        net.status.channel_firmware_status=s->channel_firmware_status;
    }
    if(s->phase!=LK_WIFI_STA_DOWN){net.status.tx_done=s->tx_done;net.status.tx_status=s->tx_status;
        net.status.rx_auth=s->rx_auth;net.status.rx_rejected=s->rejected;
        net.status.rx_packets=s->rx_packets;net.status.rx_reject_code=s->rx_reject_code;
        net.status.rx_address_mismatch=s->rx_address_mismatch;}
    if(!up){net.tx_head=net.tx_tail=net.tx_count=0;net.output_logs=0;net.input_logs=0;net.media_logs=0;}
    bool alive=net.alive;IOLockUnlock(net.lock);
    IOLog("YukinoXNU: WiFi station phase=%u result=%u rc=%d channel=%u AID=%u TX=%u RX=%u rejected=%u\n",
        s->phase,s->result,s->error,s->channel,s->aid,s->tx,s->rx,s->rejected);
    if(s->phase==LK_WIFI_STA_FAILED)
        IOLog("YukinoXNU: WiFi join failed at phase=%u command=%u (zero=no pending MCU command)\n",
            s->failed_phase,s->failed_command);
    if(s->phase==LK_WIFI_STA_FAILED)
        IOLog("YukinoXNU: WiFi CNM ack=%u grant=%u firmware_status=%x\n",
            s->channel_ack,s->channel_grant,s->channel_firmware_status);
    if(s->tx_done || s->phase==LK_WIFI_STA_FAILED)
        IOLog("YukinoXNU: WiFi air TX_DONE=%u PID=%u status=%u retry=%u rate=%x (DMA is not air TX)\n",
            s->tx_done,s->tx_pid,s->tx_status,s->tx_retries,s->tx_rate);
    if(s->phase==LK_WIFI_STA_FAILED)
        IOLog("YukinoXNU: WiFi RX packets=%u auth=%u address_mismatch=%u rejected=%u AP_WLAN=%u BMC_WLAN=%u\n",
            s->rx_packets,s->rx_auth,s->rx_address_mismatch,s->rejected,s->wlan_ap,s->wlan_bmc);
    if(s->phase==LK_WIFI_STA_FAILED)
        IOLog("YukinoXNU: WiFi RX management_status=%u last_drop=%u RXD=%08x %08x %08x %08x\n",
            s->rx_management_status,s->rx_reject_code,s->rx_reject_rxd[0],s->rx_reject_rxd[1],
            s->rx_reject_rxd[2],s->rx_reject_rxd[3]);
    if(!alive)return;
    if(net.service)net.service->setProperty("IO80211Associated",up);
    if(up || before==LK_WIFI_STA_RUN || s->phase==LK_WIFI_STA_FAILED){
        ifnet_set_flags(net.interface,up ? IFF_RUNNING:0,IFF_RUNNING);
        dlil_post_msg((struct ifnet *)net.interface,KEV_DL_SUBCLASS,up ? KEV_DL_LINK_ON:KEV_DL_LINK_OFF,NULL,0,FALSE);
        unsigned char payload[32];unsigned bytes=0;
        if(!lk_wifi_station_link_event(s,payload,sizeof(payload),&bytes))event(4,payload,bytes);
        event(2);event(3);
        IOLog("YukinoXNU: WiFi link notification up=%u bytes=%u IFF=%x\n",up,bytes,ifnet_flags(net.interface));
    }
    if(up || s->phase==LK_WIFI_STA_FAILED){
        /* Original __eventRead accepts an explicit4-byte error (0=success).
         * Failed joins retain the existing GET21 result conversion path. */
        unsigned success=0;if(up)event(9,&success,sizeof(success));else event(9);
        if(up && s->auth_upper)event(20);
    }
    if(up && before!=LK_WIFI_STA_RUN)IOLog("YukinoXNU: WiFi RUN awaiting IP configuration; data TX/RX counters exclude management\n");
}
extern "C" void yukino_wifi_network_input(const void *data,unsigned bytes)
{
    if(!net.lock || !data || bytes<14 || bytes>1514)return;
    ifnet_t interface=NULL;bool log_in=false;IOLockLock(net.lock);
    if(net.alive && net.station.phase==LK_WIFI_STA_RUN && !ifnet_reference(net.interface)){
        interface=net.interface;
        if(net.input_logs<12){++net.input_logs;log_in=true;}
    }
    IOLockUnlock(net.lock);if(!interface)return;
    if(log_in){
        const unsigned char *p=(const unsigned char *)data;
        IOLog("YukinoXNU: WiFi en0 input bytes=%u et=%04x\n",bytes,((unsigned)p[12]<<8)|p[13]);
    }
    unsigned int chunks=1;
    mbuf_t m=NULL;
    if(!mbuf_allocpacket(MBUF_DONTWAIT,bytes,&chunks,&m)){
        if(mbuf_copyback(m,0,bytes,data,MBUF_DONTWAIT)){mbuf_freem(m);}
        else {bpf_tap_in(interface,DLT_EN10MB,m,NULL,0);
            mbuf_pkthdr_setrcvif(m,interface);mbuf_pkthdr_setheader(m,mbuf_data(m));
            mbuf_adj(m,14);struct ifnet_stat_increment_param stats={};stats.packets_in=1;stats.bytes_in=bytes;
            ifnet_input(interface,m,&stats);}
    }
    ifnet_release(interface);
}
extern "C" void yukino_wifi_network_scan_bss(const struct lk_wifi_bss *b)
{
    if(!b || !net.lock)return;
    IOLockLock(net.lock);
    if(net.alive && b->channel<256){
        unsigned k=0;while(k<net.known_count && memcmp(net.known[k].bssid,b->bssid,6))++k;
        if(k<LK_WIFI_SCAN_MAX){net.known[k]=*b;if(k==net.known_count)++net.known_count;}
        else {
            unsigned weak=0;
            for(unsigned i=1;i<net.known_count;++i)if(net.known[i].rssi<net.known[weak].rssi)weak=i;
            if(b->rssi>=net.known[weak].rssi)net.known[weak]=*b;
        }
    }
    unsigned match=0;for(unsigned i=0;i<6;++i)if(net.bssid[i]!=0 && net.bssid[i]!=255)match=1;
    if(net.alive && net.scan_busy && b->channel<256 && (net.channels[b->channel/8]&(1U<<(b->channel%8))) &&
       (!net.ssid_bytes || (b->ssid_bytes==net.ssid_bytes && !memcmp(b->ssid,net.ssid,net.ssid_bytes))) &&
       (!match || !memcmp(b->bssid,net.bssid,6))){
        unsigned at=0;while(at<net.scan_count && memcmp(net.bss[at].bssid,b->bssid,6))++at;
        if(at<LK_WIFI_SCAN_MAX){net.bss[at]=*b;if(at==net.scan_count)++net.scan_count;net.status.results=net.scan_count;}
    }
    IOLockUnlock(net.lock);
}
extern "C" void yukino_wifi_network_scan_complete(int error,unsigned channels,unsigned frames)
{
    if(!net.lock)return;
    IOLockLock(net.lock);bool notify=net.alive && net.scan_busy;
    net.scan_busy=false;net.scan_pending=false;net.status.scan_error=error;++net.status.scan_done;
    unsigned count=net.scan_count;IOLockUnlock(net.lock);
    if(notify){IOLog("YukinoXNU: Apple80211 scan results=%u channels=%u frames=%u rc=%d\n",count,channels,frames,error);event(10);}
}
extern "C" void yukino_wifi_network_status(struct lk_wifi_network_status *status)
{
    if(!status)return;
    if(!net.lock){*status={};return;}
    IOLockLock(net.lock);*status=net.status;IOLockUnlock(net.lock);
}
static IOService *find_interface(const char *name)
{
    OSDictionary *properties=OSDictionary::withCapacity(1),*matching=OSDictionary::withCapacity(1);
    OSString *value=OSString::withCString(name);IOService *found=NULL;
    if(properties && matching && value){
        properties->setObject("IOInterfaceName",value);matching->setObject("IOPropertyMatch",properties);
        found=IOService::copyMatchingService(matching);
    }
    if(value)value->release();if(properties)properties->release();if(matching)matching->release();
    return found;
}
static int event_selftest(void)
{
    socket_t socket=NULL;int error=sock_socket(PF_SYSTEM,SOCK_RAW,SYSPROTO_EVENT,NULL,NULL,&socket);
    if(error)return error;
    kev_request filter={1,6,1};error=sock_ioctl(socket,SIOCSKEVFILT,&filter);
    for(unsigned up=0;!error && up<2;++up){
        lk_wifi_station_status state={};state.phase=up ? LK_WIFI_STA_RUN:LK_WIFI_STA_DOWN;state.rssi=-42;state.voluntary=!up;
        unsigned char payload[32];unsigned used=0;
        error=lk_wifi_station_link_event(&state,payload,sizeof(payload),&used);if(error)break;
        error=post_event("ywt-event",4,payload,used);if(error)break;
        unsigned char received[128]={};iovec vector={received,sizeof(received)};
        msghdr msg={};msg.msg_iov=&vector;msg.msg_iovlen=1;size_t size=0;
        error=sock_receive(socket,&msg,MSG_DONTWAIT,&size);if(error)break;
        /* Real PF_SYSTEM queue, not a synthetic event object: same header,
         * name offset and minimum payload checked by original __eventRead. */
        if(size!=72 || get32(received)!=72 || get32(received+4)!=1 || get32(received+8)!=6 ||
           get32(received+12)!=1 || get32(received+20)!=4 || memcmp(received+24,"ywt-event",10) ||
           memcmp(received+40,payload,32)){error=EINVAL;break;}
    }
    sock_close(socket);
    if(!error)IOLog("YukinoXNU: WiFi event socket PASS link up/down payload32 header24 name16 (no radio)\n");
    return error;
}
static unsigned fixture_sent;
static errno_t fixture_output(ifnet_t,mbuf_t m)
{
    unsigned char header[14];int e=mbuf_copydata(m,0,sizeof(header),header);
    if(!e && (header[12]!=8 || header[13]!=6))e=EINVAL;
    if(!e)++fixture_sent;mbuf_freem(m);return e;
}
static int bpf_transfer(dev_t device,void *buffer,unsigned length,bool write,unsigned *used)
{
    uio_t io=uio_create(1,0,UIO_SYSSPACE,write ? UIO_WRITE:UIO_READ);if(!io)return ENOMEM;
    int e=uio_addiov(io,(user_addr_t)buffer,length);
    if(!e)e=write ? cdevsw[major(device)].d_write(device,io,0):cdevsw[major(device)].d_read(device,io,IO_NDELAY);
    if(!e)*used=length-(unsigned)uio_resid(io);uio_free(io);return e;
}
static int bpf_selftest(void)
{
    /* Actual BPF device methods with kernel uio buffers, no radio or /dev
     * vnode dependency. Reproduce missing BIOCSETIF before registration. */
    int number=0;while(number<nchrdev && cdevsw[number].d_open!=bpfopen)++number;
    if(number==nchrdev)return ENXIO;
    dev_t device=NODEV;int error=EBUSY;proc_t process=proc_self();
    for(unsigned i=0;i<8 && error==EBUSY;++i){
        dev_t candidate=makedev(number,i);error=cdevsw[number].d_open(candidate,FREAD|FWRITE,0,process);
        if(!error)device=candidate;
    }
    if(error)return error;
    ifnet_t interface=NULL;unsigned char mac[6]={2,0,0,0,0,3};fixture_sent=0;
    do {
        error=allocate("ywb",0,mac,&interface,fixture_output);if(error)break;
        error=attach(interface,mac);if(error){ifnet_release(interface);interface=NULL;break;}
        ifreq request={};strlcpy(request.ifr_name,"ywb0",sizeof(request.ifr_name));
        auto control=[&](unsigned long cmd,void *arg){return cdevsw[number].d_ioctl(device,cmd,(caddr_t)arg,FREAD|FWRITE,process);};
        error=control(BIOCSETIF,&request);if(error!=ENXIO){error=EINVAL;break;}
        error=bpf_attach(interface,DLT_EN10MB,sizeof(ether_header),NULL,NULL);if(error)break;
        error=control(BIOCSETIF,&request);if(error)break;
        unsigned dlt=0,one=1,zero=0,capacity=0,used=0;
        error=control(BIOCGDLT,&dlt);if(error || dlt!=DLT_EN10MB){if(!error)error=EINVAL;break;}
        error=control(BIOCSSEESENT,&zero);if(error)break;
        error=control(BIOCIMMEDIATE,&one);if(error)break;
        error=control(BIOCGBLEN,&capacity);if(error)break;
        if(capacity<64 || capacity>65536){error=EINVAL;break;}
        RequestBuffer capture(capacity);if(!capture.data){error=ENOMEM;break;}
        unsigned char frame[42]={};memset(frame,255,6);memcpy(frame+6,mac,6);frame[12]=8;frame[13]=6;frame[41]=0x5a;
        ifnet_set_flags(interface,IFF_UP|IFF_RUNNING,IFF_UP|IFF_RUNNING);
        error=proto_plumb(PF_INET,interface);if(error && error!=EEXIST)break;
        /* DHCP broadcast uses ordinary BPF Ethernet framing; ARP also uses
         * HDRCMPLT. Exercise both real dlil_output routes, not just raw TX. */
        for(unsigned complete=0;complete<2;++complete){
            error=control(BIOCSHDRCMPLT,&complete);if(error)break;
            error=bpf_transfer(device,frame,sizeof(frame),true,&used);
            if(error || used!=sizeof(frame) || fixture_sent!=complete+1){if(!error)error=EINVAL;break;}
        }
        if(error)break;
        mbuf_t packet=NULL;error=mbuf_allocpacket(MBUF_DONTWAIT,sizeof(frame),NULL,&packet);if(error)break;
        error=mbuf_copyback(packet,0,sizeof(frame),frame,MBUF_DONTWAIT);
        if(!error)bpf_tap_in(interface,DLT_EN10MB,packet,NULL,0);mbuf_freem(packet);if(error)break;
        error=bpf_transfer(device,capture.data,capacity,false,&used);if(error)break;
        bpf_hdr header={};if(used<sizeof(header)){error=EINVAL;break;}memcpy(&header,capture.data,sizeof(header));
        if(header.bh_caplen!=sizeof(frame) || header.bh_datalen!=sizeof(frame) ||
           header.bh_hdrlen>used || used-header.bh_hdrlen<sizeof(frame) ||
           memcmp((unsigned char *)capture.data+header.bh_hdrlen,frame,sizeof(frame))){error=EINVAL;break;}
    }while(false);
    cdevsw[number].d_close(device,FREAD|FWRITE,0,process);
    if(interface)ifnet_detach(interface);
    if(error)IOLog("YukinoXNU: WiFi BPF fixture rc=%d TX=%u\n",error,fixture_sent);
    else IOLog("YukinoXNU: WiFi BPF PASS old_BIND=ENXIO new_BIND=0 DLT=1 legacy/HDRCMPLT TX and RX exact (no radio)\n");
    return error;
}
extern "C" int yukino_wifi_network_selftest(void *provider)
{
    /* Explicit QEMU diagnostic only. Actual DLIL/registry APIs, no radio or
     * firmware probe. All temporary interfaces/services are torn down. */
    if(!provider)return EINVAL;
    int event_error=event_selftest();if(event_error)return event_error;
    int bpf_error=bpf_selftest();if(bpf_error)return bpf_error;
    {
        lk_wifi_ios_state state={};state.enabled=state.station=1;
        lk_wifi_station_status station={};unsigned char reply[140];unsigned used=0;
        const unsigned types[]={12,15,19,27,51},sizes[]={13,8,24,140,8};
        for(unsigned phase=0;phase<=LK_WIFI_STA_FAILED;++phase){
            station.phase=phase;
            for(unsigned i=0;i<5;++i){
                int e=lk_wifi_ios_query(&state,&station,types[i],reply,sizes[i],&used);
                if(e || used!=sizes[i] || reply[0]!=1)return EINVAL;
            }
        }
        IOLog("YukinoXNU: WiFi query routing PASS GET12/15/19/27/51 all phases; native ENOTSUP=%d EOPNOTSUPP=%d (no radio)\n",ENOTSUP,EOPNOTSUPP);
    }
    int old_error=0,error=0;
    for(unsigned pass=0;pass<2;++pass){
        unsigned char mac[6]={2,0,0,0,0,(unsigned char)(pass+1)},actual[6];ifnet_t interface=NULL;
        error=allocate("ywt",pass,mac,&interface);if(error)return error;
        if(!pass){ifnet_set_addrlen(interface,0);ifnet_set_hdrlen(interface,0);}
        error=pass ? attach(interface,mac):ifnet_attach(interface,NULL);
        if(error){ifnet_release(interface);return error;}
        int set_error=ifnet_set_lladdr(interface,mac,6);
        if(!pass){old_error=set_error;if(set_error!=EINVAL)error=EINVAL;}
        else if(set_error || ifnet_addrlen(interface)!=6 || ifnet_hdrlen(interface)!=14 ||
                ifnet_lladdr_copy_bytes(interface,actual,6) || memcmp(actual,mac,6))error=EINVAL;
        if(pass && !error){
            const unsigned sizes[]={40,44,48};
            for(unsigned size:sizes){
                unsigned char request[48]={};
                unsigned long cmd=0xc0006938UL|((unsigned long)size<<16);
                int e=ifnet_ioctl(interface,0,cmd,request);
                if(e || request[16]!=0x80 || request[24]!=1 || request[28]!=0x80 || request[32]!=1)error=EINVAL;
            }
        }
        ifnet_detach(interface);if(error)return error;
    }
    IOLog("YukinoXNU: WiFi BSD selftest PASS old_rc=%d MAC/header=6/14 (no radio)\n",old_error);
    IOLog("YukinoXNU: WiFi media discovery PASS iOS44 native40/48; IEEE80211 link inactive\n");
    IO80211Interface *service=new IO80211Interface;
    if(!service || !service->init() || !service->attach((IOService *)provider)){
        if(service)service->release();return ENOMEM;
    }
    const char *name="ywt-registry";
    service->setName(name);service->setProperty("BSD Name",name);
    service->setProperty("YukinoTestFixture",true);
    service->setProperty("IO80211InterfaceRole","Infrastructure");
    service->registerService(kIOServiceSynchronous);
    if(!service->metaCast("IONetworkInterface") || !((IOService *)provider)->metaCast("IO80211Controller"))error=EINVAL;
    IOService *found=find_interface(name);
    if(found){found->release();error=EINVAL;}
    service->setProperty("IOInterfaceName",name);
    found=find_interface(name);
    if(found!=service)error=ENOENT;
    if(found)found->release();
    OSDictionary *sc_match=IOService::serviceMatching("IONetworkInterface");
    if(sc_match){OSDictionary *filter=OSDictionary::withCapacity(1);OSString *value=OSString::withCString(name);
        if(filter && value){filter->setObject("IOInterfaceName",value);sc_match->setObject("IOPropertyMatch",filter);
            IOService *sc=IOService::copyMatchingService(sc_match);if(sc!=service)error=ENOENT;if(sc)sc->release();}
        else error=ENOMEM;
        if(filter)filter->release();if(value)value->release();sc_match->release();
    }else error=ENOMEM;
    OSObject *prior=((IOService *)provider)->copyProperty("IOMACAddress");
    const unsigned char controller_test_mac[]={2,0xaa,0x11,0x22,0x33,0x44};
    if(!controller_mac((IOService *)provider,controller_test_mac))error=ENOMEM;
    IORegistryEntry *controller=service->getParentEntry(gIOServicePlane);
    OSData *controller_address=controller ? OSDynamicCast(OSData,controller->getProperty("IOMACAddress")):NULL;
    if(controller!=(IOService *)provider || !controller_address || controller_address->getLength()!=6 ||
       memcmp(controller_address->getBytesNoCopy(),controller_test_mac,6))error=EINVAL;
    if(prior){((IOService *)provider)->setProperty("IOMACAddress",prior);prior->release();}
    else ((IOService *)provider)->removeProperty("IOMACAddress");
    service->terminate(kIOServiceRequired|kIOServiceSynchronous);service->release();
    if(error)return error;
    IOLog("YukinoXNU: Apple80211 registry binding PASS BSD-only=no-match IOInterfaceName=match (no radio)\n");
    IOLog("YukinoXNU: SystemConfiguration WiFi class hierarchy PASS network interface/controller (no radio)\n");
    /* Verify the exact original MobileGestalt paths with real registry APIs,
     * restoring development metadata before returning from this fixture. */
    const char *paths[]={"/chosen","/wlan"};
    const char *keys[]={"mac-address-wifi0","local-mac-address"};
    IORegistryEntry *entries[2]={};OSObject *old[2]={};
    for(unsigned i=0;i<2;++i){
        entries[i]=IORegistryEntry::fromPath(paths[i],gIODTPlane);
        if(entries[i]){old[i]=entries[i]->copyProperty(keys[i]);}else error=ENOENT;
    }
    const unsigned char test_mac[]={2,0xaa,0x11,0x22,0x33,0x44};
    yukino_wifi_publish_mac(test_mac);
    for(unsigned i=0;i<2;++i)if(entries[i]){
        OSData *value=OSDynamicCast(OSData,entries[i]->getProperty(keys[i]));
        if(!value || value->getLength()!=6 || memcmp(value->getBytesNoCopy(),test_mac,6))error=EINVAL;
        if(old[i]){entries[i]->setProperty(keys[i],old[i]);old[i]->release();}
        else entries[i]->removeProperty(keys[i]);
        entries[i]->release();
    }
    if(error)return error;
    IOLog("YukinoXNU: MobileGestalt WiFi MAC registry paths PASS (fixture restored)\n");
    return 0;
}
extern "C" int yukino_wifi_network_request(unsigned *enabled)
{
    /* The MCU poll owner must keep draining events while a user ioctl owns
     * the short queue lock. A contended request remains queued for next tick. */
    if(!net.lock || !enabled || !IOLockTryLock(net.lock))return 0;
    int request=net.alive && net.pending;
    if(request){*enabled=net.requested;net.pending=false;net.inflight=true;}
    IOLockUnlock(net.lock);return request;
}
extern "C" void yukino_wifi_network_complete(int error,unsigned enabled)
{
    if(!net.lock)return;
    IOLockLock(net.lock);
    if(net.inflight){net.error=error ? EIO:0;
        if(!error)net.state.enabled=enabled;
        net.inflight=false;net.completed=net.generation;IOLockWakeup(net.lock,&net.completed,false);}
    IOLockUnlock(net.lock);
    if(!error && net.service){net.service->setProperty("IO80211PowerState",enabled,32);event(1);}
}
extern "C" void yukino_wifi_network_stop(void)
{
    if(!net.lock)return;
    IOLockLock(net.lock);net.alive=false;net.pending=false;net.scan_pending=net.scan_busy=false;net.error=ENXIO;
    net.join_pending=false;net.tx_count=0;lk_wifi_secret_clear(&net.join,sizeof(net.join));
    IOLockWakeup(net.lock,&net.completed,false);IOLockUnlock(net.lock);
    yukino_wifi_stack_stop();
    if(net.service){net.service->setProperty("IO80211ControlReady",false);
        net.service->terminate();net.service->release();net.service=NULL;}
    if(net.interface){ifnet_detach(net.interface);net.interface=NULL;}
}
