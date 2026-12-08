/* SPDX-License-Identifier: MIT */
/* Host IOKit boundary model with methods extracted from AppleCLCD. */
#include <lk/pearl_display_probe.h>
#include <lk/xnu_frame_refs.h>
#include <lk/fb_vsync.h>
#include <lk/pearl_screen.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

enum {YUKINO_FB_SWAP_REC_SIZE=0x46c,YUKINO_FB_LAYERS=4,YUKINO_FB_NOTIFY_VSYNC=5,NSEC_PER_USEC=1000,YUKINO_FB_FORMAT_BGRA=0x42475241};
using vm_offset_t=uintptr_t;
static void FlushPoC_DcacheRegion(vm_offset_t,size_t){}
#define __unused __attribute__((unused))
struct OSObject {unsigned releases=0;void release(){++releases;}};
struct IOService:OSObject {void free(){}};
#define OSDeclareDefaultStructors(name)
struct IOEventSource:OSObject {
    using Action=void (*)(OSObject *,...);
    OSObject *owner=nullptr;Action action=nullptr;bool enabled=true;
    unsigned wakeups=0;
    bool init(OSObject *o,Action a){owner=o;action=a;return true;}
    void signalWorkAvailable(){++wakeups;}
    virtual bool checkForWork(){return false;}
    void disable(){enabled=false;}
};
ACTUAL_PRESENT_SOURCE
struct IOLock {unsigned depth=0;};
static void IOLockLock(IOLock *l){assert(l && !l->depth);++l->depth;}
static void IOLockUnlock(IOLock *l){assert(l && l->depth==1);--l->depth;}
static void IOLockWakeup(IOLock *l,void *,bool){assert(l && l->depth==1);}
static void IOLockFree(IOLock *l){assert(l && !l->depth);}
struct IOTimerEventSource:OSObject {
    uint64_t deadline=0;unsigned armed=0,cancelled=0;
    void wakeAtTime(uint64_t value){deadline=value;++armed;}
    void setTimeoutUS(uint32_t value){wakeAtTime(value);}
    void cancelTimeout(){++cancelled;}
};
struct WorkLoop:OSObject {void removeEventSource(OSObject *){}};
using IOWorkLoop = WorkLoop;
struct Clients:OSObject {unsigned getCount(){return 0;}OSObject *getObject(unsigned){return nullptr;}};
struct IOMobileFramebufferUserClient {void notify(unsigned,const uint64_t *,unsigned){}};
struct YukinoSurface:OSObject {
    uintptr_t pixels;unsigned refs=1,displayUse=0,id=0;bool heap=false;
    uint32_t width=0,height=0,bytesPerRow=0,offset=0,pixelFormat=YUKINO_FB_FORMAT_BGRA,allocSize=0;
    unsigned planeCount=0,bytesPerElement=4,elementWidth=1,elementHeight=1;
    uint64_t maliSeq=0;bool ready=true;
    explicit YukinoSurface(uintptr_t p=0):pixels(p){}
    uintptr_t kernelAddress(){return pixels;}
    bool gpuReady(){return ready;}
    void retain(){assert(refs);++refs;}
    void beginDisplayUse(){++displayUse;}
    void endDisplayUse(){assert(displayUse);--displayUse;}
    void release(){assert(refs);--refs;++releases;if(!refs){assert(!displayUse);if(heap)delete this;}}
};
struct Buffer:OSObject {void *getBytesNoCopy(){return nullptr;}};
#define OSSafeReleaseNULL(p) do {if(p){(p)->release();(p)=nullptr;}} while(0)
static unsigned contiguous_frees,begin_calls,poll_calls,restore_calls,cancel_calls,present_calls,last_present;
static uint64_t clock_now;
static uint64_t mach_absolute_time(){return clock_now++;}
static void clock_interval_to_absolutetime_interval(uint32_t value,uint32_t,uint64_t *time){*time=value;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=t;}
static void IOFreeContiguous(void *,size_t){++contiguous_frees;}
static void IOLog(const char *,...){}
static void yukino_console_set_graphics(int){}
static int yukino_console_present(){return 0;}
static IOLock captureLock;
static IOLock *screenCaptureLock=&captureLock;
static uintptr_t screenCapturePixels;
static unsigned screenCaptureEpoch;
static int health_result,mock_result=PEARL_SCANOUT_WAITING;
static pearl_scanout_report mock_report;
int pearl_display_scanout_blank(){return 0;}
int pearl_display_scanout_health(){return health_result;}
int pearl_display_scanout_begin(uint64_t from,uint64_t to,uint32_t,pearl_scanout_report *r)
{
    ++begin_calls;mock_report={};mock_report.generation=begin_calls;
    mock_report.from=from;mock_report.to=to;mock_report.phase=PEARL_SCANOUT_PENDING;
    mock_report.period_us=16667;
    *r=mock_report;return PEARL_SCANOUT_WAITING;
}
int pearl_display_scanout_poll(pearl_scanout_report *r)
{++poll_calls;*r=mock_report;return mock_result;}
int pearl_display_scanout_restore(pearl_scanout_report *r)
{++restore_calls;*r=mock_report;return mock_result;}
int pearl_display_scanout_cancel(pearl_scanout_report *r)
{
    ++cancel_calls;
    if(mock_report.phase==PEARL_SCANOUT_PENDING && !mock_report.touched){
        mock_report.phase=PEARL_SCANOUT_FAILED;mock_report.error=PEARL_SCANOUT_ERROR_CANCELLED;
        mock_result=PEARL_SCANOUT_REFUSED;*r=mock_report;return mock_result;
    }
    *r=mock_report;return mock_result;
}

struct AppleCLCD:IOService {
    struct ScanoutFrame {uintptr_t pixels;uint32_t stride,id;uint64_t begin,composed,scaled;} fPrepared{};
    uint64_t fPhys=0xfe14f000ULL,fBackStorePhys=0x54e08000ULL,fSpareStorePhys=0,fCoolStorePhys=0,fGceStorePhys=0,fGcePgdStorePhys=0;
    uint32_t fWidth=1080,fHeight=2460,fRowBytes=4352;
    uintptr_t fPixels=0,fBackPixels=0,fSparePixels=0,fCoolPixels=0,fActivePhys=fPhys,fBackPhys=fBackStorePhys,fSparePhys=0,fCoolPhys=0;
    uint32_t fActivePitch=4352,fBackPitch=4352,fSparePitch=0,fCoolPitch=0;
    uint64_t fActiveBytes=0,fBackBytes=0,fSpareBytes=0,fCoolBytes=0;
    void *fBackStore=nullptr,*fSpareStore=nullptr,*fCoolStore=nullptr,*fGceStore=nullptr,*fGcePgdStore=nullptr;
    size_t fBackStoreSize=0,fSpareStoreSize=0,fCoolStoreSize=0,fGceStoreSize=0,fGcePgdStoreSize=0;
    YukinoSurface *fScanout=nullptr,*fBack=nullptr,*fSpare=nullptr,*fCool=nullptr,*fSurface=nullptr;
    Buffer *fScaled=nullptr,*fComposition=nullptr;
    IOLock *fLock=nullptr;Clients *fClients=nullptr;WorkLoop *fWorkLoop=nullptr,*fVsyncWorkLoop=nullptr;
    IOTimerEventSource *fVsync=nullptr,*fScanoutTimer=nullptr;
    PearlPresentEventSource *fPresentEvent=nullptr;
    uint32_t fPanelPeriodUs=0,fRequestedHz=0;
    uint64_t fVsyncInterval=0,fNextVsync=0;
    uint64_t fLastVsync=0,fVsyncSkipped=0,fVsyncMaxGap=0,fVsyncMaxLate=0;
    bool fPageFlip=true,fPageFlipCandidate=true,fPageFlipProbed=true,fFlipPending=false,fSpareReady=false;
    bool fScanoutRecovering=false,fScanoutQuarantined=false,fPowerOff=false,fConsolePaused=false;
    bool fDirty=false,fContentDirty=false,fTouchDebug=false;
    uint32_t fFlipId=0,fCompleted=0,fFadeStep=0,fFlushTicks=1,fConsecutiveUnderflows=0;
    uint64_t fFlipGeneration=0,fFlips=0,fFlipFails=0,fFlipRecoveries=0;
    uint64_t fFlipPendingNs=0,fFlipConfirmNs=0,fMaxFlipWaitNs=0;
    uint64_t fFrames=0,fCpuFrames=0,fComposeTicks=0,fScaleTicks=0,fCopyTicks=0,fMaxFrameTicks=0;
    uint64_t fLastActive=0,fScanoutDeadline=1000000,fLastEofMach=0,fEofLeadTicks=1500,fMeasuredPeriodTicks=0,fVblankEdgeWindow=1250,fVblankPollInterval=250;
    uint64_t fVsyncCount=0,fLastPumpVsync=0,fVblankDrops=0;
    uint8_t fPending[YUKINO_FB_SWAP_REC_SIZE]{};
    YukinoSurface *fPendingSurface[YUKINO_FB_LAYERS]{};
    bool isScanoutPhys(uintptr_t phys) const {
        return phys != 0 &&
            (phys == fPhys || phys == fBackStorePhys ||
             (fSpareStorePhys && phys == fSpareStorePhys) ||
             (fCoolStorePhys && phys == fCoolStorePhys));
    }
    bool scanoutBusy(void) const;
    bool canStageSpare(void) const;
    void stopBlitHelpers(void) {}
    bool copyToBack(const ScanoutFrame &);
    bool copyToSpare(const ScanoutFrame &);
    bool prepareFlip(const ScanoutFrame &);
    void retireFlip(const pearl_scanout_report &);
    void recoverScanout(const pearl_scanout_report &);
    void scheduleScanoutPoll(IOTimerEventSource *);
    void complete(uint32_t);
    void free(void);
    static void scanoutFired(OSObject *,IOTimerEventSource *);
    static void vsyncFired(OSObject *,IOTimerEventSource *);
    static void presentFired(OSObject *,PearlPresentEventSource *);
    void pumpPending(void);
    void updateDisplayPeriod(uint32_t);
    bool copyInput(unsigned char *,unsigned,unsigned *,unsigned *,unsigned *,unsigned);
    void scheduleVsync();
    bool touchOverlay(){return false;}
    void copyToScanout(const ScanoutFrame &,bool){assert(!scanoutBusy());assert(false && "unexpected fallback copy");}
    void present(const uint8_t *rec,const YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> &frame){
        assert(!scanoutBusy() || canStageSpare());++present_calls;memcpy(&last_present,rec+0x50,4);
        if(frame[0])assert(frame[0]->displayUse==2 && frame[0]->refs==2);
    }
};
static AppleCLCD *gPearlDisplay;
static uint32_t get32(const uint8_t *p,uint32_t offset){uint32_t x;memcpy(&x,p+offset,4);return x;}

ACTUAL_FUNCTIONS

struct Fixture {
    std::vector<unsigned char> front,back,source;
    YukinoSurface frontSurface,backSurface;
    IOLock lock;Clients clients;WorkLoop workloop;IOTimerEventSource vsync,timer;
    PearlPresentEventSource presenter{};
    AppleCLCD fb;
    Fixture():front(4352U*2460U,0x11),back(front.size(),0xa5),source(front.size(),0x42),
        frontSurface((uintptr_t)front.data()),backSurface((uintptr_t)back.data()) {
        begin_calls=poll_calls=restore_calls=cancel_calls=present_calls=last_present=contiguous_frees=0;
        mock_result=PEARL_SCANOUT_WAITING;mock_report={};health_result=0;clock_now=10000;
        fb.fPixels=(uintptr_t)front.data();fb.fBackPixels=(uintptr_t)back.data();
        fb.fActiveBytes=fb.fBackBytes=fb.fBackStoreSize=front.size();fb.fBackStore=back.data();
        fb.fScanout=&frontSurface;fb.fBack=&backSurface;fb.fLock=&lock;fb.fClients=&clients;
        fb.fWorkLoop=&workloop;fb.fVsync=&vsync;fb.fScanoutTimer=&timer;fb.fPresentEvent=&presenter;
        screenCapturePixels=fb.fPixels;
    }
    AppleCLCD::ScanoutFrame frame(unsigned id=10){return {(uintptr_t)source.data(),4352,id,1,2,3};}
    void queued(unsigned id) {
        YukinoFrameRefs<YukinoSurface,4> incoming;
        auto *surface=new YukinoSurface();surface->id=id;surface->heap=true;
        incoming.adopt(0,surface);incoming.exchangeSlot(0,fb.fPendingSurface);
        memcpy(fb.fPending+0x50,&id,4);unsigned mask=1;memcpy(fb.fPending+0x104,&mask,4);
        fb.fDirty=fb.fContentDirty=true;
    }
    void observed() {
        mock_report.phase=PEARL_SCANOUT_RETIRED;mock_report.submitted_event=1;
        mock_report.observed_event=2;mock_report.started_ns=1000;mock_report.submitted_ns=2000;
        mock_report.observed_ns=18000000;mock_report.retired_ns=18000500;
        mock_report.touched=0;mock_result=PEARL_SCANOUT_PRESENTED;
    }
};

int main()
{
    {
        /* Capture native producer pixels before scaling, respecting source
         * offsets/row padding, bounded output and incomplete GPU producers. */
        Fixture f;f.queued(88);auto *source=f.fb.fPendingSurface[0];
        unsigned char native[24]={0xee,0xee,0xee,0xee,3,2,1,255,6,5,4,255,
            0xaa,0xaa,0xaa,0xaa,9,8,7,255,12,11,10,255};
        source->pixels=(uintptr_t)native;source->width=2;source->height=2;
        source->bytesPerRow=12;source->offset=4;source->allocSize=sizeof(native);
        unsigned char out[15];memset(out,0xdd,sizeof(out));unsigned w=0,h=0,off=0;
        assert(f.fb.copyInput(out,12,&w,&h,&off,0) && w==2 && h==2 && !off);
        for(unsigned i=0;i<12;++i)assert(out[i]==i+1);
        assert(out[12]==0xdd && source->displayUse==1 && source->refs==1);
        assert(!f.fb.copyInput(out,11,&w,&h,&off,0));
        assert(!f.fb.copyInput(out,sizeof(out),&w,&h,&off,4));
        source->ready=false;assert(!f.fb.copyInput(out,sizeof(out),&w,&h,&off,0));
        source->ready=true;source->allocSize=23;
        assert(!f.fb.copyInput(out,sizeof(out),&w,&h,&off,0));
        f.fb.free();
    }
    {
        /* An EOF poll can be delayed by composition. It must not move the
         * independent notification clock or discard a deadline 0.1 ms away. */
        Fixture f;auto &fb=f.fb;
        fb.fVsyncInterval=8334;fb.fNextVsync=10000;clock_now=18234;
        fb.fLastEofMach=18000;
        fb.scheduleVsync();
        assert(f.vsync.deadline==18334 && !fb.fVsyncSkipped);
        clock_now=43000;fb.scheduleVsync();
        assert(f.vsync.deadline==43336 && fb.fVsyncSkipped==2);
        fb.free();
    }
    {
        /* Notifications must continue while presentation is queued on its
         * own workloop, including non-page-flip startup and display-off. */
        Fixture f;auto &fb=f.fb;
        WorkLoop notificationLoop;
        fb.fVsyncWorkLoop=&notificationLoop;fb.fPageFlip=false;
        fb.fVsyncInterval=8334;fb.fNextVsync=10000;f.queued(90);
        clock_now=10000;AppleCLCD::vsyncFired(&fb,&f.vsync);
        assert(!present_calls && fb.fDirty && f.presenter.wakeups==1);
        AppleCLCD::presentFired(&fb,&f.presenter);
        assert(present_calls==1 && last_present==90 && !fb.fDirty);
        fb.fPowerOff=true;f.queued(91);clock_now=18334;
        AppleCLCD::vsyncFired(&fb,&f.vsync);
        assert(fb.fFadeStep==0 && fb.fDirty && fb.fVsyncCount==2);
        AppleCLCD::presentFired(&fb,&f.presenter);
        assert(fb.fFadeStep==1 && fb.fCompleted==91);
        AppleCLCD::presentFired(&fb,&f.presenter);
        assert(fb.fFadeStep==1); /* only one fade step per VSync */
        fb.fPowerOff=false;clock_now=26668;
        AppleCLCD::vsyncFired(&fb,&f.vsync);
        AppleCLCD::presentFired(&fb,&f.presenter);
        assert(present_calls==2 && last_present==91);
        fb.free();assert(notificationLoop.releases==1 && f.vsync.cancelled==1);
    }
    {
        Fixture f;auto &fb=f.fb;
        assert(fb.prepareFlip(f.frame()) && fb.scanoutBusy());
        assert(fb.fCompleted==10 && !fb.fFrames && !fb.fFlips &&
            screenCapturePixels==(uintptr_t)f.front.data());
        assert(f.front[0]==0x11 && f.back[0]==0x42 && f.back[4320]==0xa5);
        auto saved=f.back;
        std::fill(f.source.begin(),f.source.end(),0x99);
        assert(!fb.prepareFlip(f.frame(11)) && f.back==saved && begin_calls==1);
        f.queued(12);auto *old=fb.fPendingSurface[0];assert(old->displayUse==1 && old->refs==1);
        AppleCLCD::presentFired(&fb,&f.presenter);
        assert(!present_calls && fb.fDirty && old->displayUse==1 && old->refs==1);
        f.queued(13);auto *latest=fb.fPendingSurface[0];
        mock_report.phase=PEARL_SCANOUT_SUBMITTED;mock_report.submitted_event=1;mock_report.touched=1;
        AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fActivePhys==fb.fPhys && fb.fCompleted==10 && !fb.fFlips && f.timer.armed);
        mock_report.phase=PEARL_SCANOUT_OBSERVED;mock_report.observed_event=2;
        AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fActivePhys==fb.fPhys && fb.fCompleted==10 && !fb.fFlips); /* input consumed; front not retired */
        f.observed();AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(!fb.scanoutBusy() && fb.fActivePhys==fb.fBackStorePhys && fb.fBackPhys==fb.fPhys);
        assert(fb.fCompleted==10 && fb.fFlips==1 && screenCapturePixels==(uintptr_t)f.back.data());
        assert(f.presenter.wakeups==1);
        AppleCLCD::presentFired(&fb,&f.presenter);
        assert(present_calls==1 && last_present==13 && !fb.fDirty);
        assert(latest->displayUse==1 && latest->refs==1);
        assert(fb.prepareFlip(f.frame(14))); /* only now may old front be reused */
        assert(f.front[0]==0x99 && f.back==saved);
        fb.free();assert(!contiguous_frees && !f.backSurface.releases);
    }
    {
        Fixture f;auto &fb=f.fb;
        fb.fBackBytes=(uint64_t)(fb.fHeight-1)*fb.fBackPitch+fb.fWidth*4-1;
        assert(!fb.copyToBack(f.frame()) && !begin_calls && f.back[0]==0xa5);
        fb.fBackBytes=f.back.size();fb.fBackPhys=0xfeb89000ULL;
        assert(!fb.copyToBack(f.frame()) && f.back[0]==0xa5);
        fb.fBackPhys=fb.fActivePhys;assert(!fb.copyToBack(f.frame()));
        fb.fBackPhys=fb.fBackStorePhys;auto frame=f.frame();frame.stride=2160;
        assert(!fb.copyToBack(frame));
        fb.fScanoutQuarantined=true;assert(!fb.copyToBack(f.frame()));
        fb.free();assert(!contiguous_frees && !f.backSurface.releases);
    }
    {
        Fixture f;auto &fb=f.fb;assert(fb.prepareFlip(f.frame()));f.queued(15);fb.fPowerOff=true;
        AppleCLCD::vsyncFired(&fb,&f.vsync);
        assert(cancel_calls==1 && !restore_calls && !fb.fScanoutRecovering && fb.fFadeStep==0 && f.front[0]==0x11);
        assert(!fb.scanoutBusy() && fb.fPageFlip && fb.fCompleted==15);
        assert(fb.fBackPhys==fb.fBackStorePhys && fb.fBackPixels==(uintptr_t)f.back.data());
        assert(fb.fBackBytes==f.back.size() && screenCapturePixels==(uintptr_t)f.front.data());
        auto saved=f.back;AppleCLCD::vsyncFired(&fb,&f.vsync);
        assert(fb.fFadeStep==1 && f.back==saved); /* fade never touches pending/half buffers */
        fb.fPowerOff=false;AppleCLCD::vsyncFired(&fb,&f.vsync);assert(last_present==15);
        assert(fb.prepareFlip(f.frame(16)));
        f.observed();AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fFlips==1 && fb.fActivePhys==fb.fBackStorePhys);
        fb.free();assert(contiguous_frees==0 && !f.backSurface.releases);
    }
    {
        Fixture f;auto &fb=f.fb;
        assert(fb.prepareFlip(f.frame()));f.observed();AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fActivePhys==fb.fBackStorePhys && screenCapturePixels==(uintptr_t)f.back.data());
        for(unsigned i=0;i<12;++i){
            assert(fb.prepareFlip(f.frame(20+i)));
            auto current=f.back;fb.fPowerOff=true;
            AppleCLCD::scanoutFired(&fb,&f.timer);
            assert(!fb.scanoutBusy() && !fb.fScanoutQuarantined && fb.fPageFlip);
            assert(fb.fCompleted==20+i && fb.fActivePhys==fb.fBackStorePhys);
            assert(screenCapturePixels==(uintptr_t)f.back.data() && f.back==current && !restore_calls);
            fb.fPowerOff=false;
        }
        assert(cancel_calls==12);fb.free();assert(!contiguous_frees);
    }
    {
        Fixture f;auto &fb=f.fb;assert(fb.prepareFlip(f.frame(33)));
        mock_report.phase=PEARL_SCANOUT_SUBMITTED;mock_report.touched=1;
        auto saved=f.back;fb.fPowerOff=true;
        for(unsigned i=0;i<8;++i){AppleCLCD::scanoutFired(&fb,&f.timer);}
        assert(cancel_calls==8 && !restore_calls && !poll_calls);
        assert(fb.fFlipPending && !fb.fScanoutRecovering && !fb.fScanoutQuarantined && f.back==saved);
        fb.fPowerOff=false;f.observed();AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fFlips==1 && !fb.scanoutBusy() && fb.fActivePhys==fb.fBackStorePhys);
        fb.free();assert(!contiguous_frees);
    }
    {
        Fixture f;auto &fb=f.fb;assert(fb.prepareFlip(f.frame()));
        f.queued(16);
        mock_report.phase=PEARL_SCANOUT_RESTORED;mock_report.error=PEARL_SCANOUT_ERROR_TIMEOUT;
        mock_result=PEARL_SCANOUT_RECOVERED;
        AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(!fb.scanoutBusy() && fb.fPageFlip && fb.fPageFlipCandidate);
        assert(fb.fPixels==(uintptr_t)f.front.data() && f.front[0]==0x11);
        AppleCLCD::vsyncFired(&fb,&f.vsync);
        assert(last_present==16 && !fb.fDirty);
        assert(fb.prepareFlip(f.frame(16)) && f.front[0]==0x11);
        f.observed();AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fFlips==1 && fb.fActivePhys==fb.fBackStorePhys);
        fb.free();assert(!contiguous_frees && !f.backSurface.releases);
    }
    {
        /* Fatal health failure (-1) triggers immediate restore and still retains
         * the ability to resume private-buffer flips; transient underflow (+1)
         * requires 3 consecutive frames before triggering a restore. */
        Fixture f;auto &fb=f.fb;
        for(unsigned cycle=0;cycle<3;++cycle){
            assert(fb.prepareFlip(f.frame(40+cycle)));f.observed();
            health_result=-1;mock_result=PEARL_SCANOUT_WAITING;
            fb.retireFlip(mock_report);
            assert(!fb.fPageFlip && fb.fPageFlipCandidate && fb.fScanoutRecovering);
            assert(fb.scanoutBusy() && !fb.fFlips && restore_calls==cycle+1);
            mock_report.phase=PEARL_SCANOUT_RESTORED;
            mock_report.error=PEARL_SCANOUT_ERROR_CANCELLED;
            mock_result=PEARL_SCANOUT_RECOVERED;health_result=0;
            AppleCLCD::scanoutFired(&fb,&f.timer);
            assert(!fb.scanoutBusy() && fb.fPageFlip && fb.fPageFlipCandidate);
            assert(fb.fActivePhys==fb.fPhys && fb.fBackPhys==fb.fBackStorePhys);
            assert(f.front[0]==0x11 && fb.fFlipRecoveries==cycle+1);
        }
        assert(fb.prepareFlip(f.frame(44)));f.observed();
        health_result=1;
        AppleCLCD::scanoutFired(&fb,&f.timer); /* single transient underflow: tolerated */
        assert(fb.fFlips==1 && fb.fConsecutiveUnderflows==1 && !fb.fScanoutRecovering);
        health_result=0;
        assert(fb.fActivePhys==fb.fBackStorePhys);
        assert(screenCapturePixels==(uintptr_t)f.back.data() && f.front[0]==0x11);
        fb.free();assert(!contiguous_frees);
    }
    {
        Fixture f;auto &fb=f.fb;assert(fb.prepareFlip(f.frame()));
        mock_report.phase=PEARL_SCANOUT_RESTORED;mock_report.error=PEARL_SCANOUT_ERROR_IO;
        mock_result=PEARL_SCANOUT_RECOVERED;
        AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(!fb.scanoutBusy() && !fb.fPageFlip && !fb.fPageFlipCandidate);
        fb.free();assert(contiguous_frees==1 && f.backSurface.releases==1);
    }
    {
        Fixture f;auto &fb=f.fb;assert(fb.prepareFlip(f.frame()));
        f.observed();mock_report.observed_event=mock_report.submitted_event;
        AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fScanoutQuarantined && fb.fActivePhys==fb.fPhys && !fb.fFlips);
        assert(screenCapturePixels==(uintptr_t)f.front.data() && !fb.prepareFlip(f.frame()));
        fb.free();assert(!contiguous_frees);
    }
    {
        Fixture f;auto &fb=f.fb;assert(fb.prepareFlip(f.frame()));
        mock_result=PEARL_SCANOUT_UNSAFE;mock_report.phase=PEARL_SCANOUT_FAILED;mock_report.touched=1;
        AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fScanoutQuarantined && !fb.fPrepared.pixels && fb.fCompleted==10);
        assert(!fb.copyToBack(f.frame()));fb.free();assert(!contiguous_frees);
    }
    {
        Fixture f;f.fb.free();assert(contiguous_frees==1 && !restore_calls);
    }
    {
        Fixture f;auto &fb=f.fb;
        fb.updateDisplayPeriod(16667);
        assert(fb.fVsyncInterval==16667 && fb.fVblankPollInterval==250);
        fb.updateDisplayPeriod(11112);
        assert(fb.fVsyncInterval==11112 && fb.fVblankPollInterval==25);
        fb.updateDisplayPeriod(0);
        assert(fb.fVsyncInterval==11112);
        fb.fRequestedHz=30;fb.updateDisplayPeriod(16667);
        assert(fb.fFlushTicks==2);
        f.queued(17);AppleCLCD::presentFired(&fb,&f.presenter);
        assert(fb.fDirty && !present_calls);
        fb.fRequestedHz=0;fb.updateDisplayPeriod(11112);fb.fPowerOff=true;
        AppleCLCD::presentFired(&fb,&f.presenter);
        assert(fb.fDirty && !present_calls);
        fb.fPowerOff=false;AppleCLCD::presentFired(&fb,&f.presenter);
        assert(!fb.fDirty && last_present==17);
        fb.free();
    }
    {
        /* Pipelined triple buffering: stage into fSpare while fBack flip is in
         * flight, launch immediately on retirement, and retain active spare on free. */
        Fixture f;auto &fb=f.fb;
        std::vector<unsigned char> spare(f.front.size(),0x77);
        YukinoSurface spareSurface((uintptr_t)spare.data());
        fb.fSpare=&spareSurface;fb.fSpareStore=spare.data();fb.fSpareStoreSize=spare.size();
        fb.fSpareStorePhys=0x56000000ULL;fb.fSparePhys=fb.fSpareStorePhys;
        fb.fSparePixels=(uintptr_t)spare.data();fb.fSparePitch=4352;fb.fSpareBytes=spare.size();
        assert(fb.prepareFlip(f.frame(50)) && fb.fFlipPending && fb.canStageSpare());
        std::fill(f.source.begin(),f.source.end(),0x88);
        assert(fb.copyToSpare(f.frame(51)) && fb.fSpareReady && !fb.canStageSpare());
        assert(fb.fCompleted==51 && spare[0]==0x88 && f.back[0]==0x42 && f.front[0]==0x11);
        f.observed();AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fFlips==1 && fb.fActivePhys==fb.fBackStorePhys && fb.fFlipPending);
        assert(fb.fBackPhys==fb.fSpareStorePhys && fb.fSparePhys==fb.fPhys && !fb.fSpareReady);
        assert(begin_calls==2);
        mock_report.from=fb.fActivePhys;mock_report.to=fb.fBackPhys;f.observed();
        AppleCLCD::scanoutFired(&fb,&f.timer);
        assert(fb.fFlips==2 && fb.fActivePhys==fb.fSpareStorePhys && !fb.fFlipPending);
        assert(screenCapturePixels==(uintptr_t)spare.data());
        fb.free();assert(contiguous_frees==1 && f.backSurface.releases==1 && !spareSurface.releases);
    }
    puts("AppleCLCD production lifecycle: no pending overwrite, retained/coalesced surfaces, fresh retirement/screenshot, monotonic cancellation, triple-buffer pipeline, full-size recovery and teardown pinning PASS");
}
