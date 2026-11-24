/* Pearl SOC7_0 IO80211 frontend.  The board/runtime owner is xnu_wifi_live.c;
 * this service only serializes iOS requests onto that single ring owner. */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <lk/wifi_registry.h>
extern "C" {
#include <lk/xnu_wifi.h>
#include <lk/wifi_ios.h>
#include <lk/pearl_wifi_checkpoint.h>
int pearl_wifi_power_ready(void);
int yukino_console_graphics_active(void);
}

class YukinoWiFiHardware : public IO80211Controller {
    OSDeclareDefaultStructors(YukinoWiFiHardware);
    volatile UInt32 running,workerDone;
    struct lk_wifi_probe probe;
    static int cancelled(void *context) {
        return !OSCompareAndSwap(1,1,&((YukinoWiFiHardware *)context)->running);
    }
    void quiesce() {
        OSCompareAndSwap(1,0,&running);
        for(unsigned i=0;i<250 && !OSCompareAndSwap(1,1,&workerDone);++i)IOSleep(20);
        if(!OSCompareAndSwap(1,1,&workerDone))pearl_wifi_log("YukinoXNU: WiFi worker shutdown timeout\n");
    }
    static void run(void *arg,wait_result_t) {
        YukinoWiFiHardware *self=(YukinoWiFiHardware *)arg;
        /* Match the validated stage-11 order: wait for the first graphical
         * frame, then let display/touch settle before the CONN power cycle. */
        for(unsigned i=0;i<120&&OSCompareAndSwap(1,1,&self->running);++i){
            if(yukino_console_graphics_active())break;
            IOSleep(500);
        }
        if(!yukino_console_graphics_active())
            pearl_wifi_log("YukinoXNU: WiFi no graphical frame after 60s; probing CONN anyway\n");
        else
            IOSleep(10000);
        for(unsigned i=0;i<120&&OSCompareAndSwap(1,1,&self->running);++i){
            if(pearl_wifi_power_ready())break;
            IOSleep(500);
        }
        struct lk_wifi_probe *s=&self->probe;
        memset(s,0,sizeof(*s));
        s->cancel_context=self;s->cancelled=cancelled;
        int error=yukino_wifi_board_probe(s,0);
        self->setProperty("ProbeError",(unsigned)error,32);
        self->setProperty("ProbeStage",s->stage,32);
        if(error||!s->runtime_ready){
            pearl_wifi_log("YukinoXNU: WiFi board probe failed rc=%d stage=%u\n",error,s->stage);
            OSCompareAndSwap(0,1,&self->workerDone);self->release();return;
        }
        self->setProperty("FactoryNVRAMValid",s->nvram_stage==5&&!s->nvram_error);
        self->setProperty("FactoryNVRAMBytes",s->nvram.size,32);
        self->setProperty("FactoryNVRAMFragments",s->nvram_submitted,32);
        if(s->nvram_stage==5&&!s->nvram_error){
            OSData *mac=OSData::withBytes(s->nvram.mac,6);
            if(mac){self->setProperty("FactoryMACAddress",mac);mac->release();}
        }
        int e=yukino_wifi_network_start(self,s);
        self->setProperty("BSDControlError",(unsigned)e,32);
        self->setProperty("BSDControlReady",e==0);
        pearl_wifi_log("YukinoXNU: WiFi iOS frontend rc=%d\n",e);
        if(e){yukino_wifi_board_stop();OSCompareAndSwap(0,1,&self->workerDone);self->release();return;}
        self->setProperty("WiFiNetworkingReady",true);
        unsigned ticks=0,traceTicks=0,traceProperties=0;
        for(;;){
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker loop check begin\n");
            if(!OSCompareAndSwap(1,1,&self->running))break;
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker power queue begin\n");
            unsigned enabled;
            if(yukino_wifi_network_request(&enabled)){
                int rc=yukino_wifi_runtime_enable(s,enabled);
                yukino_wifi_network_complete(rc,enabled);
                if(rc){s->error=rc;break;}
            }
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker power queue end; scan queue begin\n");
            if(yukino_wifi_network_scan_request()){
                traceTicks=3;traceProperties=2;
                int rc=yukino_wifi_runtime_scan(s);
                if(rc)yukino_wifi_network_scan_complete(rc,0,0);
            }
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker scan queue end; disconnect queue begin\n");
            if(yukino_wifi_network_disconnect_request())yukino_wifi_runtime_disconnect();
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker disconnect queue end; join queue begin\n");
            {
                lk_wifi_join join;lk_wifi_bss ap;
                if(yukino_wifi_network_join_request(&join,&ap)){
                    int rc=yukino_wifi_runtime_join(s,&join,&ap);
                    lk_wifi_secret_clear(&join,sizeof(join));
                    if(rc){
                        lk_wifi_station_status status={};status.phase=LK_WIFI_STA_FAILED;
                        status.error=rc;status.result=2;yukino_wifi_network_station(&status);
                    }
                }
            }
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker join queue end; TX queue begin\n");
            {
                unsigned char frame[LK_WIFI_STATION_FRAME];unsigned bytes;
                for(unsigned i=0;i<16&&yukino_wifi_network_transmit(frame,sizeof(frame),&bytes);++i){
                    if(yukino_wifi_runtime_output(frame,bytes))break;
                }
            }
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker TX queue end; runtime poll begin\n");
            int rc=yukino_wifi_runtime_poll(s);
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker poll returned rc=%d active=%u\n",rc,s->scan_active);
            if(rc){pearl_wifi_log("YukinoXNU: WiFi runtime poll failed rc=%d; beginning teardown\n",rc);s->error=rc;break;}
            if(++ticks==250){
                ticks=0;
                if(traceProperties)pearl_wifi_log("YukinoXNU: WiFi runtime properties begin\n");
                self->setProperty("RuntimeEventsReceived",s->runtime_events,32);
                self->setProperty("ScanResults",s->scan_received,32);
                self->setProperty("ScanRejected",s->scan_rejected,32);
                self->setProperty("ScanDone",s->scan_done,32);
                self->setProperty("CommandStatus",s->command_status,32);
                if(traceProperties){pearl_wifi_log("YukinoXNU: WiFi runtime properties end\n");--traceProperties;}
            }
            if(traceTicks)pearl_wifi_log("YukinoXNU: WiFi worker sleep begin\n");
            pearl_wifi_progress_mark(PEARL_WIFI_SLEEP_BEGIN,0);
            IOSleep(20);
            pearl_wifi_progress_mark(PEARL_WIFI_SLEEP_END,0);
            if(traceTicks){pearl_wifi_log("YukinoXNU: WiFi worker sleep end\n");--traceTicks;}
        }
        pearl_wifi_log("YukinoXNU: WiFi frontend teardown begin\n");
        yukino_wifi_network_stop();
        pearl_wifi_log("YukinoXNU: WiFi frontend teardown complete; stopping radio\n");
        int cleanup=yukino_wifi_board_stop();if(!s->error)s->error=cleanup;
        self->setProperty("RuntimeError",(unsigned)s->error,32);
        pearl_wifi_log("YukinoXNU: WiFi runtime stopped rc=%d; radio restored\n",s->error);
        OSCompareAndSwap(0,1,&self->workerDone);self->release();
    }
public:
    bool start(IOService *provider) override {
        running=0;workerDone=1;int off=0;DTEntry node;
        if(PE_parse_boot_argn("yukino-wifi-off",&off,sizeof(off))&&off==1)return false;
        if(SecureDTLookupEntry(NULL,"/wlan",&node)!=kSuccess)return false;
        if(!IOService::start(provider))return false;
        setName("YukinoWiFiHardware");setProperty("WiFiNetworkingReady",false);
        running=1;workerDone=0;retain();thread_t thread;
        if(kernel_thread_start(run,this,&thread)!=KERN_SUCCESS){
            workerDone=1;running=0;release();return false;
        }
        thread_deallocate(thread);registerService();return true;
    }
    void stop(IOService *provider) override {
        quiesce();IOService::stop(provider);
    }
    void systemWillShutdown(IOOptionBits specifier) override {
        quiesce();IOService::systemWillShutdown(specifier);
    }
};
OSDefineMetaClassAndStructors(YukinoWiFiHardware,IO80211Controller);
