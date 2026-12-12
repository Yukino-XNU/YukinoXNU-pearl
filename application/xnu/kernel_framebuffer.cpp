/*
MIT License

Copyright (c) 2026 dipa-studio

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

 * Adapted from ios-sweet 45263bee51df (IOSurface/display ABI).
 */
/*
 * Built-in IOMobileFramebuffer using the platform's validated inherited
 * framebuffer and present callback, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. Off fades the panel out over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Unknown methods return unsupported; no hardware GPU is advertised.
 *
 * SwapEnd queues retained surfaces for CPU composition into an inactive
 * scanout. Vsync (notification type 5) follows the panel period and sends
 * refresh time, presentation time and counter as pairs of 32-bit halves to
 * the registered IOConnectSetNotificationPort.
 *
 * A separate cached IOSurface is returned as the default framebuffer surface.
 * Userspace never renders into the scanout modified by display-off fading.
 * Native VC yields after the first presented
 * graphics frame and resumes for a kernel panic.
 */
#include "lk/xnu_surface.h"
#include <lk/xnu_frame_refs.h>
#include <lk/xnu_swap.h>
#include <lk/xnu_viewport.h>
#include <lk/pearl_backlight.h>
#include <lk/pearl_screen.h>
#include <lk/pearl_display_probe.h>
#include <lk/pearl_display_stats.h>
#include <lk/fb_vsync.h>

/* Optional board service. Other devices retain their existing display path. */
extern "C" __attribute__((weak)) int pearl_backlight_start(void *) { return -1; }
extern "C" __attribute__((weak)) void pearl_backlight_power(int) {}
extern "C" __attribute__((weak)) int pearl_display_scanout_blank(void) { return -1; }
extern "C" __attribute__((weak)) int pearl_display_prepare(uint64_t) { return 0; }
extern "C" __attribute__((weak)) int pearl_display_scanout_query(uint64_t,
    struct pearl_display_scanout *) { return -1; }
extern "C" __attribute__((weak)) int pearl_display_gce_init(void *, uint64_t, uint32_t,
    void *, uint64_t, uint32_t)
    { return 0; }
extern "C" __attribute__((weak)) int pearl_display_scanout_begin(uint64_t, uint64_t, uint32_t,
    struct pearl_scanout_report *) { return PEARL_SCANOUT_REFUSED; }
extern "C" __attribute__((weak)) int pearl_display_scanout_poll(struct pearl_scanout_report *)
    { return PEARL_SCANOUT_REFUSED; }
extern "C" __attribute__((weak)) int pearl_display_scanout_restore(struct pearl_scanout_report *)
    { return PEARL_SCANOUT_UNSAFE; }
extern "C" __attribute__((weak)) int pearl_display_scanout_cancel(struct pearl_scanout_report *out)
    { return pearl_display_scanout_restore(out); }
extern "C" __attribute__((weak)) int pearl_display_scanout_health(void) { return 0; }
extern "C" __attribute__((weak)) int pearl_display_apply_boot_refresh(void) { return 0; }

/* The Mali is not cache-coherent with the CPU: a surface the GPU has written
 * still has the CPU's old lines in cache.  The display reads the surface in
 * software, so it must clean and invalidate those lines first or it presents
 * whatever the CPU last cached (the temporary kernel paint made that visible
 * as a screen that stayed magenta after the GPU had drawn). */
extern "C" void FlushPoC_DcacheRegion(vm_offset_t, size_t);

extern "C" {
#include <lk/xnu_console.h>
#include <lk/fb_blit.h>
#include <lk/xnu_touch.h>
extern unsigned char iso_font[256*16];
}
extern "C" __attribute__((weak)) void yukino_touch_display_power(int on)
{ if (on) yukino_touch_display_on(); }

#if defined(YUKINO_EXPERIMENTAL_CLANG)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/proc.h>

extern "C" kern_return_t kernel_thread_start_priority(
    thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);

/* Last UI-session failure remains visible after a respring in diagnostic
 * builds. Formatting is outside the short shared lock; no device/file I/O
 * runs on the crashing thread. Background daemon loops cannot overwrite it. */
static IOLock *uiCrashLock;
static IOLock *screenCaptureLock;
static uintptr_t screenCapturePixels;
static unsigned screenCaptureWidth,screenCaptureHeight,screenCaptureStride;
static unsigned screenCaptureOff,screenCaptureEpoch;

extern "C" int pearl_screen_capture(unsigned char *out,unsigned capacity,
    unsigned *width,unsigned *height,unsigned *off)
{
    if(!out||!width||!height||!off||!screenCaptureLock||!IOLockTryLock(screenCaptureLock))return -1;
    int result=-1;
    unsigned epoch=__atomic_load_n(&screenCaptureEpoch,__ATOMIC_ACQUIRE);
    if(screenCapturePixels && !(epoch&1U) && screenCaptureWidth && screenCaptureHeight){
        unsigned w=screenCaptureWidth<PEARL_SCREEN_WIDTH?screenCaptureWidth:PEARL_SCREEN_WIDTH;
        unsigned h=(unsigned)((uint64_t)screenCaptureHeight*w/screenCaptureWidth);
        if(h>PEARL_SCREEN_HEIGHT){h=PEARL_SCREEN_HEIGHT;w=(unsigned)((uint64_t)screenCaptureWidth*h/screenCaptureHeight);}
        if(w&&h&&(uint64_t)w*h*3<=capacity){
            for(unsigned y=0;y<h;++y){
                unsigned sy=h==screenCaptureHeight?y:(unsigned)((uint64_t)y*screenCaptureHeight/h);
                volatile const uint32_t *row=(volatile const uint32_t *)(screenCapturePixels+(uint64_t)sy*screenCaptureStride);
                for(unsigned x=0;x<w;++x){
                    unsigned sx=w==screenCaptureWidth?x:(unsigned)((uint64_t)x*screenCaptureWidth/w);
                    uint32_t p=row[sx];
                    unsigned at=(y*w+x)*3;
                    out[at]=(unsigned char)(p>>16);out[at+1]=(unsigned char)(p>>8);out[at+2]=(unsigned char)p;
                }
            }
            if(epoch==__atomic_load_n(&screenCaptureEpoch,__ATOMIC_ACQUIRE)){
                *width=w;*height=h;*off=__atomic_load_n(&screenCaptureOff,__ATOMIC_ACQUIRE);result=0;
            }
        }
    }
    IOLockUnlock(screenCaptureLock);return result;
}
static char uiCrashText[4][112];
static unsigned uiCrashCount;
static char powerText[4][112];
static char touchText[2][112];
extern "C" void yukino_ui_touch(const char *a,const char *b)
{
    if(!uiCrashLock)return;
    IOLockLock(uiCrashLock);
    strlcpy(touchText[0],a ? a:"",sizeof(touchText[0]));
    strlcpy(touchText[1],b ? b:"",sizeof(touchText[1]));
    IOLockUnlock(uiCrashLock);
}
extern "C" void yukino_ui_wifi(const char *line)
{
    if(!uiCrashLock)return;
    IOLockLock(uiCrashLock);strlcpy(powerText[2],line,sizeof(powerText[2]));IOLockUnlock(uiCrashLock);
}
/* Newest kernel console line, sampled by the touch thread once a second. */
extern "C" void yukino_ui_log(const char *line)
{
    if(!uiCrashLock)return;
    IOLockLock(uiCrashLock);strlcpy(powerText[3],line ? line:"",sizeof(powerText[3]));IOLockUnlock(uiCrashLock);
}
extern "C" void yukino_ui_power(const char *a,const char *b)
{
    int enabled=0;
    if(!uiCrashLock || !PE_parse_boot_argn("yukino-power-debug",&enabled,sizeof(enabled)) || enabled!=1)return;
    IOLockLock(uiCrashLock);
    strlcpy(powerText[0],a,sizeof(powerText[0]));strlcpy(powerText[1],b,sizeof(powerText[1]));
    IOLockUnlock(uiCrashLock);
}
extern "C" void yukino_ui_crash(const char *name,int pid,int sig,uint64_t exception,
    uint64_t subcode,uint64_t slide,uint64_t mh,uint64_t pc,uint64_t lr,uint64_t far,
    unsigned reason_namespace,uint64_t reason_code)
{
    if(!uiCrashLock || (strcmp(name,"SpringBoard") && strcmp(name,"backboardd")))return;
    char lines[4][112];
    snprintf(lines[0],sizeof(lines[0]),"UI CRASH %s pid=%d sig=%d reason=%u/0x%llx",name,pid,sig,reason_namespace,reason_code);
    snprintf(lines[1],sizeof(lines[1]),"PC=%llx LR=%llx FAR=%llx",pc,lr,far);
    snprintf(lines[2],sizeof(lines[2]),"cache-slide=%llx main=%llx",slide,mh);
    snprintf(lines[3],sizeof(lines[3]),"exception=%llx subcode=%llx",exception,subcode);
    IOLockLock(uiCrashLock);memcpy(uiCrashText,lines,sizeof(lines));++uiCrashCount;IOLockUnlock(uiCrashLock);
}

enum {
	kYukinoFBGetLayerDefaultSurface  = 3,
	kYukinoFBSwapBegin               = 4,
	kYukinoFBSwapEnd                 = 5,
	kYukinoFBSwapWait                = 6,
	kYukinoFBGetID                   = 7,
	kYukinoFBGetDisplaySize          = 8,
	kYukinoFBRequestPowerChange      = 12,
	kYukinoFBIsMainDisplay           = 18,
	kYukinoFBGetDotPitch             = 28,
	kYukinoFBGetDisplayArea          = 29,
	kYukinoFBNotifications           = 72,
	kYukinoFBChangeFrameInfo         = 73,
	kYukinoFBSupportedFrameInfo      = 74,
	kYukinoFBGetCurrentAbsoluteTime  = 77,
	kYukinoFBGetBlock                = 79,
};

#define YUKINO_FB_TIMING_ID              1U
#define YUKINO_FB_COLOR_ID               1U

#define YUKINO_FB_SWAP_REC_SIZE          0x46c
#define YUKINO_FB_LAYERS                 4
#define YUKINO_FB_NOTIFY_TYPES           8
#define YUKINO_FB_NOTIFY_VSYNC           5
#define YUKINO_FB_VSYNC_US               16667

#define YUKINO_FB_FORMAT_BGRA            0x42475241
#define YUKINO_FB_FORMAT_B3A8            0x62336138
static uint32_t get32(const uint8_t *,uint32_t);

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

/* VSync and SwapEnd are independent producers. Coalesce their requests on
 * the display workloop instead of rescheduling a passive kernel-high timer
 * whose callback performs a complete CPU composition while holding its gate. */
class PearlPresentEventSource : public IOEventSource {
    OSDeclareDefaultStructors(PearlPresentEventSource);
    uint32_t fPending;
public:
    typedef void (*PresentAction)(OSObject *, PearlPresentEventSource *);
    static PearlPresentEventSource *eventSource(OSObject *inOwner, PresentAction inAction)
    {
        PearlPresentEventSource *source = new PearlPresentEventSource;
        if (source) {
            source->fPending = 0;
            if (!source->init(inOwner, reinterpret_cast<IOEventSource::Action>(inAction))) {
                source->release();
                return NULL;
            }
        }
        return source;
    }
    void signal()
    {
        if (__atomic_exchange_n(&fPending, 1U, __ATOMIC_ACQ_REL) == 0)
            signalWorkAvailable();
    }
    bool checkForWork() override
    {
        if (enabled && action && __atomic_exchange_n(&fPending, 0U, __ATOMIC_ACQ_REL))
            reinterpret_cast<PresentAction>(action)(owner, this);
        return false;
    }
};

OSDefineMetaClassAndStructors(PearlPresentEventSource, IOEventSource);

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOWorkLoop         *fVsyncWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount, fLastPumpVsync, fNextVsync, fVsyncInterval;
    uint64_t fLastVsync, fVsyncSkipped, fVsyncMaxGap, fVsyncMaxLate;
    uint64_t fSwaps, fGpuWaits;
    uint64_t fBlitJobs, fBlitTicks, fBlitMaxTicks, fBlitTailTicks, fBlitTailMaxTicks;
    uint64_t fFlushWorkTicks, fFlushWorkMaxTicks, fBlitSliceMaxTicks;
    IOTimerEventSource *fScanoutTimer;
    PearlPresentEventSource *fPresentEvent;
    uint32_t fPanelPeriodUs, fRequestedHz;
    struct ScanoutFrame {
        uintptr_t pixels;
        uint32_t stride, id;
        uint64_t begin, composed, scaled;
    } fPrepared;
    uint64_t fLastActive, fScanoutDeadline, fLastEofMach, fEofLeadTicks, fMeasuredPeriodTicks;
    uint64_t fVblankEdgeWindow, fVblankWaitLimit, fVblankPollInterval;
    uint64_t fVblankCopies, fVblankFallbacks, fVblankDrops, fVblankOverruns, fMaxVblankWait;
    uint64_t fFlips, fFlipFails, fFlipRecoveries, fFlipGeneration;
    uint64_t fFlipPendingNs, fFlipConfirmNs, fMaxFlipWaitNs;
    uint32_t fConsecutiveUnderflows;
    uintptr_t fActivePhys, fBackPhys, fBackPixels, fSparePhys, fSparePixels, fCoolPhys, fCoolPixels;
    uint64_t fActiveBytes, fBackBytes, fSpareBytes, fCoolBytes;
    uint32_t fActivePitch, fBackPitch, fSparePitch, fCoolPitch;
    bool fPageFlipCandidate, fPageFlipProbed, fPageFlip, fFlipPending, fSpareReady;
    bool fScanoutRecovering, fScanoutQuarantined, fPanelRefreshApplied;
    uint32_t fFlipId;

    static constexpr unsigned kBlitWorkersMax = 6;
    static constexpr uint32_t kBlitStripRows = 64;
    struct BlitJob {
        bool isXr10;
        unsigned layerCount;
        struct lk_framebuffer dst;
        struct lk_framebuffer src;
        struct lk_framebuffer layers[YUKINO_FB_LAYERS];
        uint64_t xrSrc, xrSize;
        uint32_t xrStride, xrW, xrH;
        unsigned flushCount;
        uintptr_t flushBase[YUKINO_FB_LAYERS];
        uint64_t flushBytes[YUKINO_FB_LAYERS];
        uint32_t flushStride[YUKINO_FB_LAYERS], flushHeight[YUKINO_FB_LAYERS];
        int vx, vy, vw, vh;
        uint32_t nextRow;
        int32_t changed;
        uint64_t sliceMaxTicks, flushTicks, flushMaxTicks;
    };
    IOLock   *fBlitLock;
    BlitJob  *fBlitJob;
    uint32_t  fBlitGen, fBlitBusy, fBlitHelpers, fBlitAlive, fBlitNextRank;
    bool      fBlitStop;

    static void blitHelperMain(void *param, wait_result_t);
    void startBlitHelpers(void);
    void stopBlitHelpers(void);
    void runBlitRange(BlitJob *job, int y0, int y1);
    void runBlitWorker(BlitJob *job);
    bool runParallelBlit(BlitJob *job);
    bool isScanoutPhys(uintptr_t phys) const;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);
    static void scanoutFired(OSObject *owner, IOTimerEventSource *sender);
    static void presentFired(OSObject *owner, PearlPresentEventSource *sender);
    void updateDisplayPeriod(uint32_t period);
    void publishModes(uint32_t hz);
    void copyToScanout(const ScanoutFrame &frame, bool atVblank);
    bool copyToBack(const ScanoutFrame &frame);
    bool copyToSpare(const ScanoutFrame &frame);
    bool canStageSpare(void) const;
    bool scanoutBusy(void) const;
    bool prepareFlip(const ScanoutFrame &frame);
    void retireFlip(const struct pearl_scanout_report &report);
    void recoverScanout(const struct pearl_scanout_report &report);
    void scheduleScanoutPoll(IOTimerEventSource *sender);
    bool flipReady(void);
	void scheduleVsync(void);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes, fDpi;
	uint32_t      fLogicalW, fLogicalH, fLogicalStride; /* userland canvas */
    struct lk_xnu_viewport fViewport;
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
    IOBufferMemoryDescriptor *fComposition; /* cached, private complete-frame canvas */
    IOBufferMemoryDescriptor *fScaled; /* cached physical-size output before scanout copy */
    uint64_t fFrames, fCpuFrames, fComposeTicks, fScaleTicks, fCopyTicks, fMaxFrameTicks;
	IOMemoryMap  *fMap;
	YukinoSurface *fSurface;         /* cached default drawing surface */
    YukinoSurface *fScanout;         /* private physical output, not the default surface */
    YukinoSurface *fBack;            /* full-panel physical output for page flipping */
    void         *fBackStore;        /* contiguous allocation backing fBack */
    uint64_t      fBackStorePhys;
    vm_size_t     fBackStoreSize;
    YukinoSurface *fSpare;           /* third full-panel buffer for pipelined triple buffering */
    void         *fSpareStore;
    uint64_t      fSpareStorePhys;
    vm_size_t     fSpareStoreSize;
    YukinoSurface *fCool;            /* fourth buffer: 1-frame cooldown for just-retired front */
    void         *fCoolStore;
    uint64_t      fCoolStorePhys;
    vm_size_t     fCoolStoreSize;
    void         *fGceStore;         /* 4 KiB contiguous CMDQ buffer for GCE-D hardware flips */
    uint64_t      fGceStorePhys;
    vm_size_t     fGceStoreSize;
    void         *fGcePgdStore;      /* 64 KiB aligned ARMv7s L1 PGD for MDP IOMMU (0x1e810000) */
    uint64_t      fGcePgdStorePhys;
    vm_size_t     fGcePgdStoreSize;
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID, fCompleted;
	bool          fConsolePaused;
	uint8_t       fPending[YUKINO_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	YukinoSurface *fPendingSurface[YUKINO_FB_LAYERS];
	bool          fDirty;
    bool          fContentDirty;
    uint64_t      fB3a8Frames;
    uint64_t      fBgraFrames;
    uint64_t      fMultiFrames;
	bool          fTouchDebug;
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
	bool          fPowerOff;      /* RequestPowerChange(0) */
	uint32_t      fFadeStep;      /* fade-out steps done while off */

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free(void) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	IOReturn swap(const uint8_t *rec);
	void present(const uint8_t *rec,const YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> &);
    void pumpPending(void);
    void complete(uint32_t id);
	bool touchOverlay(void);
    void displayStats(struct pearl_display_stats *out);
    bool copyInput(unsigned char *,unsigned,unsigned *,unsigned *,unsigned *,unsigned);
    static IOReturn captureInput(OSObject *,void *,void *,void *,void *);
    int captureInput(unsigned char *,unsigned,unsigned *,unsigned *,unsigned *,unsigned);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);
static AppleCLCD *gPearlDisplay;

struct PearlInputCapture {
    unsigned char *pixels;
    unsigned capacity,*width,*height,*off,layer;
};

bool AppleCLCD::copyInput(unsigned char *out,unsigned capacity,unsigned *width,
    unsigned *height,unsigned *off,unsigned layer)
{
    if (!out || !width || !height || !off || layer >= YUKINO_FB_LAYERS) return false;
    YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> frame;
    IOLockLock(fLock);
    frame.snapshot(fPendingSurface);
    unsigned poweredOff = fPowerOff;
    IOLockUnlock(fLock);
    YukinoSurface *source = frame[layer];
    if (!source || source->pixelFormat != YUKINO_FB_FORMAT_BGRA || source->planeCount ||
        !source->width || !source->height || source->width > PEARL_SCREEN_WIDTH ||
        source->height > PEARL_SCREEN_HEIGHT || source->bytesPerElement != 4 ||
        source->elementWidth != 1 || source->elementHeight != 1 ||
        source->bytesPerRow < (uint64_t)source->width * 4 ||
        (uint64_t)source->width * source->height * 3 > capacity ||
        source->offset >= source->allocSize ||
        (uint64_t)(source->height-1) * source->bytesPerRow + source->width * 4ULL >
            source->allocSize - source->offset || !source->gpuReady()) return false;
    uintptr_t address = source->kernelAddress();
    if (!address) return false;
    FlushPoC_DcacheRegion((vm_offset_t)address, source->allocSize);
    uint64_t sequence = __atomic_load_n(&source->maliSeq,__ATOMIC_ACQUIRE);
    if (sequence) return false;
    for (unsigned y=0; y<source->height; ++y) {
        const uint8_t *row = (const uint8_t *)(address + source->offset +
            (uint64_t)y * source->bytesPerRow);
        for (unsigned x=0; x<source->width; ++x) {
            unsigned at = (y*source->width+x)*3;
            out[at]=row[x*4+2];out[at+1]=row[x*4+1];out[at+2]=row[x*4];
        }
    }
    if (__atomic_load_n(&source->maliSeq,__ATOMIC_ACQUIRE) != sequence) return false;
    *width=source->width;*height=source->height;*off=poweredOff;
    return true;
}

IOReturn AppleCLCD::captureInput(OSObject *owner,void *argument,void *,void *,void *)
{
    AppleCLCD *fb = static_cast<AppleCLCD *>(owner);
    PearlInputCapture *capture = static_cast<PearlInputCapture *>(argument);
    return fb->copyInput(capture->pixels,capture->capacity,capture->width,capture->height,
        capture->off,capture->layer) ? kIOReturnSuccess : kIOReturnNotReady;
}

int AppleCLCD::captureInput(unsigned char *out,unsigned capacity,unsigned *width,
    unsigned *height,unsigned *off,unsigned layer)
{
    if (!fWorkLoop) return -1;
    PearlInputCapture capture={out,capacity,width,height,off,layer};
    return fWorkLoop->runAction(&AppleCLCD::captureInput,this,&capture)==kIOReturnSuccess ? 0:-1;
}

extern "C" int pearl_screen_capture_input(unsigned char *out,unsigned capacity,
    unsigned *width,unsigned *height,unsigned *off,unsigned layer)
{
    return gPearlDisplay ? gPearlDisplay->captureInput(out,capacity,width,height,off,layer):-1;
}

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	io_user_reference_t fFunc[YUKINO_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[YUKINO_FB_NOTIFY_TYPES];

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
AppleCLCD::start(IOService *provider)
{
	int enabled=0;
	if(!PE_parse_boot_argn("yukino-gui",&enabled,sizeof(enabled)) || enabled!=1 || !IOService::start(provider)) {
		return false;
	}
        struct lk_framebuffer canvas;
        if(yukino_console_framebuffer(&canvas))return false;
        fPhys=canvas.base;fWidth=canvas.width;fHeight=canvas.height;fRowBytes=canvas.stride;
        OSData *dpi=OSDynamicCast(OSData,provider->getProperty("display-dpi"));
        if(!dpi || dpi->getLength()!=4)return false;
        memcpy(&fDpi,dpi->getBytesNoCopy(),4);
        if(!fDpi || fDpi>1000)return false;
        fLogicalW=fWidth;fLogicalH=fHeight;
        OSData *cw=OSDynamicCast(OSData,provider->getProperty("canvas-width"));
        OSData *ch=OSDynamicCast(OSData,provider->getProperty("canvas-height"));
        if(cw || ch){
            if(!cw || !ch || cw->getLength()!=4 || ch->getLength()!=4)return false;
            memcpy(&fLogicalW,cw->getBytesNoCopy(),4);memcpy(&fLogicalH,ch->getBytesNoCopy(),4);
        }
        if(!fLogicalW || !fLogicalH || fLogicalW>16384 || fLogicalH>16384)return false;
        int fullCanvas=0;
        PE_parse_boot_argn("yukino-ui-fit",&fullCanvas,sizeof(fullCanvas));
        if((fullCanvas==1 ? lk_xnu_viewport_panel:lk_xnu_viewport_fill)
            (fWidth,fHeight,fLogicalW,fLogicalH,&fViewport))return false;
        IOLog("YUKINO FB: canvas policy=%s\n",fullCanvas==1 ? "full-panel":"aspect-fill");
        fLogicalStride=(fLogicalW*4+63)&~63U;
        if(!uiCrashLock){IOLock *next=IOLockAlloc();
            if(next && !OSCompareAndSwapPtr(NULL,next,&uiCrashLock))IOLockFree(next);}

	int touchDebug=0;
	PE_parse_boot_argn("yukino-touch-debug",&touchDebug,sizeof(touchDebug));
	fTouchDebug=touchDebug==1;
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
    fBack = NULL;
    fBackStore = NULL;
    fBackStorePhys = 0;
    fBackStoreSize = 0;
    fBackPixels = 0; fBackPhys = 0; fBackPitch = 0; fBackBytes = 0;
    fSpare = NULL;
    fSpareStore = NULL;
    fSpareStorePhys = 0;
    fSpareStoreSize = 0;
    fSparePixels = 0; fSparePhys = 0; fSparePitch = 0; fSpareBytes = 0;
    fSpareReady = false;
    fGceStore = NULL;
    fGceStorePhys = 0;
    fGceStoreSize = 0;
    fGcePgdStore = NULL;
    fGcePgdStorePhys = 0;
    fGcePgdStoreSize = 0;
    fActivePhys = fPhys; fActivePitch = fRowBytes; fActiveBytes = canvas.size;
    fScanout=yukino_surface_create_physical(fPhys,fWidth,fHeight,fRowBytes,YUKINO_FB_FORMAT_BGRA);
    fPixels=fScanout ? fScanout->kernelAddress():0;
    /* The verified right plane reads fPhys + 540*4 from the same full-panel
     * allocation. The separate inherited 540-wide buffer at 0xfeb89000 is
     * never a framebuffer copy target or a page-flip backing allocation. */
    fSurface=yukino_surface_create_buffer(fLogicalW,fLogicalH,fLogicalStride,YUKINO_FB_FORMAT_BGRA);
    fComposition=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,
        (uint64_t)fLogicalStride*fLogicalH,page_size);
    if(fLogicalW!=fWidth || fLogicalH!=fHeight)
        fScaled=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,
            (uint64_t)fRowBytes*fHeight,page_size);
	fWorkLoop = IOWorkLoop::workLoop();
    int splitVsync = 1;
    PE_parse_boot_argn("vsplit", &splitVsync, sizeof(splitVsync));
    fVsyncWorkLoop = splitVsync ? IOWorkLoop::workLoop() : NULL;
	fB3a8Frames = 0;
	fBgraFrames = 0;
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fSurface == NULL || fWorkLoop == NULL || fComposition == NULL ||
            ((fLogicalW!=fWidth || fLogicalH!=fHeight) && !fScaled)) {
		IOLog("YUKINO FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);
        OSSafeReleaseNULL(fScanout);
		OSSafeReleaseNULL(fVsyncWorkLoop);
		OSSafeReleaseNULL(fWorkLoop);
        OSSafeReleaseNULL(fComposition);
        OSSafeReleaseNULL(fScaled);
		return false;
	}
    PE_parse_boot_argn("yukino-fb-hz", &fRequestedHz, sizeof(fRequestedHz));
    updateDisplayPeriod(YUKINO_FB_VSYNC_US);
    int synchronizeScanout = 0;
    PE_parse_boot_argn("fb-vblank", &synchronizeScanout, sizeof(synchronizeScanout));
    if (fPhys == 0xfe14f000 && fWidth == 1080 && fHeight == 2460 && fRowBytes == 4352 &&
        synchronizeScanout == 1) {
        fScanoutTimer = IOTimerEventSource::timerEventSource(this, &AppleCLCD::scanoutFired);
        if (fScanoutTimer && fWorkLoop->addEventSource(fScanoutTimer) != kIOReturnSuccess)
            OSSafeReleaseNULL(fScanoutTimer);
        if (fScanoutTimer) {
            fPresentEvent = PearlPresentEventSource::eventSource(this, &AppleCLCD::presentFired);
            if (fPresentEvent && fWorkLoop->addEventSource(fPresentEvent) != kIOReturnSuccess)
                OSSafeReleaseNULL(fPresentEvent);
            if (fPresentEvent) IOLog("YUKINO FB: present-event=workloop-coalesced\n");
        }
        clock_interval_to_absolutetime_interval(1250, NSEC_PER_USEC, &fVblankEdgeWindow);
        clock_interval_to_absolutetime_interval(22000, NSEC_PER_USEC, &fVblankWaitLimit);
        IOLog("YUKINO FB: vblank copy timer %s\n", fScanoutTimer ? "on" : "unavailable");
        /* The inherited right output at 0xfeb89000 is only 540 pixels wide.
         * Allocate a full-panel contiguous back buffer so a complete frame
         * can be rendered off-screen and latched at DSI EOF. */
        fBackStoreSize = (vm_size_t)fRowBytes * fHeight;
        IOPhysicalAddress backPhys = 0;
        fBackStore = IOMallocContiguous(fBackStoreSize, page_size, &backPhys);
        if (fBackStore && backPhys && backPhys < (1ULL << 36) &&
            fBackStoreSize <= (1ULL << 36) - backPhys) {
            bzero(fBackStore, fBackStoreSize);
            FlushPoC_DcacheRegion((vm_offset_t)fBackStore, (size_t)fBackStoreSize);
            fBack = yukino_surface_create_physical((uintptr_t)backPhys,
                fWidth, fHeight, fRowBytes, YUKINO_FB_FORMAT_BGRA);
            if (fBack && fBack->kernelAddress()) {
                fBackPixels = fBack->kernelAddress();
                fBackPhys = (uintptr_t)backPhys;
                fBackPitch = fRowBytes;
                fBackBytes = fBackStoreSize;
                fBackStorePhys = (uint64_t)backPhys;
                IOLog("YUKINO FB: page-flip back buffer bytes=%llu phys=%llx pitch=%u\n",
                    (unsigned long long)fBackStoreSize,
                    (unsigned long long)fBackStorePhys, fBackPitch);
            } else {
                if (fBack) OSSafeReleaseNULL(fBack);
                IOFreeContiguous(fBackStore, fBackStoreSize);
                fBackStore = NULL; fBackStoreSize = 0; fBackStorePhys = 0;
                IOLog("YUKINO FB: page-flip back buffer map failed\n");
            }
        } else {
            if (fBackStore) {
                IOFreeContiguous(fBackStore, fBackStoreSize);
                fBackStore = NULL; fBackStoreSize = 0; fBackStorePhys = 0;
            }
            IOLog("YUKINO FB: page-flip back buffer alloc failed\n");
        }
        fPageFlipCandidate = (fBack != NULL && fBackPixels != 0 && fBackStorePhys != 0);
        if (fPageFlipCandidate) {
            fSpareStoreSize = (vm_size_t)fRowBytes * fHeight;
            IOPhysicalAddress sparePhys = 0;
            fSpareStore = IOMallocContiguous(fSpareStoreSize, page_size, &sparePhys);
            if (fSpareStore && sparePhys && sparePhys < (1ULL << 36) &&
                fSpareStoreSize <= (1ULL << 36) - sparePhys) {
                bzero(fSpareStore, fSpareStoreSize);
                FlushPoC_DcacheRegion((vm_offset_t)fSpareStore, (size_t)fSpareStoreSize);
                fSpare = yukino_surface_create_physical((uintptr_t)sparePhys,
                    fWidth, fHeight, fRowBytes, YUKINO_FB_FORMAT_BGRA);
                if (fSpare && fSpare->kernelAddress()) {
                    fSparePixels = fSpare->kernelAddress();
                    fSparePhys = (uintptr_t)sparePhys;
                    fSparePitch = fRowBytes;
                    fSpareBytes = fSpareStoreSize;
                    fSpareStorePhys = (uint64_t)sparePhys;
                    IOLog("YUKINO FB: triple-buffer spare bytes=%llu phys=%llx pitch=%u\n",
                        (unsigned long long)fSpareStoreSize,
                        (unsigned long long)fSpareStorePhys, fSparePitch);
                } else {
                    if (fSpare) OSSafeReleaseNULL(fSpare);
                    IOFreeContiguous(fSpareStore, fSpareStoreSize);
                    fSpareStore = NULL; fSpareStoreSize = 0; fSpareStorePhys = 0;
                }
            } else if (fSpareStore) {
                IOFreeContiguous(fSpareStore, fSpareStoreSize);
                fSpareStore = NULL; fSpareStoreSize = 0; fSpareStorePhys = 0;
            }
            if (fSpare != NULL && fSparePixels != 0) {
                fCoolStoreSize = (vm_size_t)fRowBytes * fHeight;
                IOPhysicalAddress coolPhys = 0;
                fCoolStore = IOMallocContiguous(fCoolStoreSize, page_size, &coolPhys);
                if (fCoolStore && coolPhys && coolPhys < (1ULL << 36) &&
                    fCoolStoreSize <= (1ULL << 36) - coolPhys) {
                    bzero(fCoolStore, fCoolStoreSize);
                    FlushPoC_DcacheRegion((vm_offset_t)fCoolStore, (size_t)fCoolStoreSize);
                    fCool = yukino_surface_create_physical((uintptr_t)coolPhys,
                        fWidth, fHeight, fRowBytes, YUKINO_FB_FORMAT_BGRA);
                    if (fCool && fCool->kernelAddress()) {
                        fCoolPixels = fCool->kernelAddress();
                        fCoolPhys = (uintptr_t)coolPhys;
                        fCoolPitch = fRowBytes;
                        fCoolBytes = fCoolStoreSize;
                        fCoolStorePhys = (uint64_t)coolPhys;
                        IOLog("YUKINO FB: quad-buffer cooldown bytes=%llu phys=%llx pitch=%u\n",
                            (unsigned long long)fCoolStoreSize,
                            (unsigned long long)fCoolStorePhys, fCoolPitch);
                    } else {
                        if (fCool) OSSafeReleaseNULL(fCool);
                        IOFreeContiguous(fCoolStore, fCoolStoreSize);
                        fCoolStore = NULL; fCoolStoreSize = 0; fCoolStorePhys = 0;
                    }
                } else if (fCoolStore) {
                    IOFreeContiguous(fCoolStore, fCoolStoreSize);
                    fCoolStore = NULL; fCoolStoreSize = 0; fCoolStorePhys = 0;
                }
            }
            fGceStoreSize = page_size;
            IOPhysicalAddress gcePhys = 0;
            fGceStore = IOMallocContiguous(fGceStoreSize, page_size, &gcePhys);
            if (fGceStore && gcePhys && gcePhys < (1ULL << 34)) {
                bzero(fGceStore, fGceStoreSize);
                FlushPoC_DcacheRegion((vm_offset_t)fGceStore, (size_t)fGceStoreSize);
                fGceStorePhys = (uint64_t)gcePhys;
            } else if (fGceStore) {
                IOFreeContiguous(fGceStore, fGceStoreSize);
                fGceStore = NULL; fGceStoreSize = 0; fGceStorePhys = 0;
            }
            if (fGceStore) {
                fGcePgdStoreSize = 65536;
                IOPhysicalAddress pgdPhys = 0;
                fGcePgdStore = IOMallocContiguous(fGcePgdStoreSize, 65536, &pgdPhys);
                if (fGcePgdStore && pgdPhys && pgdPhys < (1ULL << 32) &&
                    (pgdPhys & 0xffffU) == 0) {
                    bzero(fGcePgdStore, fGcePgdStoreSize);
                    FlushPoC_DcacheRegion((vm_offset_t)fGcePgdStore, (size_t)fGcePgdStoreSize);
                    fGcePgdStorePhys = (uint64_t)pgdPhys;
                } else if (fGcePgdStore) {
                    IOFreeContiguous(fGcePgdStore, fGcePgdStoreSize);
                    fGcePgdStore = NULL; fGcePgdStoreSize = 0; fGcePgdStorePhys = 0;
                }
            }
        }
        IOLog("YUKINO FB: page-flip candidate=%u triple-buffer=%u quad-cooldown=%u gce-buf=%llx gce-pgd=%llx; vblank copy remains fallback\n",
            fPageFlipCandidate, fSpare != NULL && fSparePixels != 0,
            fCool != NULL && fCoolPixels != 0,
            (unsigned long long)fGceStorePhys, (unsigned long long)fGcePgdStorePhys);

    }
    /* Without the handoff source the VSync callback also presents. Keep
     * that fallback on the display workloop so scanout has one owner. */
    if (!fPresentEvent) OSSafeReleaseNULL(fVsyncWorkLoop);
    IOWorkLoop *vsyncLoop = fVsyncWorkLoop ? fVsyncWorkLoop : fWorkLoop;
    fVsync = IOTimerEventSource::timerEventSource(
        kIOTimerEventSourceOptionsPriorityWorkLoop, this, &AppleCLCD::vsyncFired);
    if (fVsync == NULL || vsyncLoop->addEventSource(fVsync) != kIOReturnSuccess) {
        IOLog("YUKINO FB: no vsync timer\n");
        return false;
    }
    startBlitHelpers();
    if (!fPanelRefreshApplied) {
        fPanelRefreshApplied = true;
        int hz = pearl_display_apply_boot_refresh();
        if (hz == 120) updateDisplayPeriod(8334);
        else if (hz == 1 || hz == 90) updateDisplayPeriod(11112);
        if (hz > 0)
            IOLog("YUKINO FB: %d Hz DSI timing active\n", hz == 1 ? 90 : hz);
    }
    uint32_t advertisedHz = fPanelPeriodUs ? (1000000U + fPanelPeriodUs / 2U) / fPanelPeriodUs : 60U;
    publishModes(advertisedHz);
    fNextVsync=mach_absolute_time();scheduleVsync();
    IOLog("YUKINO FB: cached-scale=%u swap-driven=%u vsync-split=%u\n",
        fScaled!=NULL,fPresentEvent!=NULL,fVsyncWorkLoop!=NULL);
    IOLog("YUKINO FB: xr10-vector=%u\n",lk_fb_xr10_vector_supported());

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	setProperty("YukinoSoftwareVsync",kOSBooleanTrue);
	setProperty("DisplayPipePlaneBaseAlignment", 64ULL, 32);
    pearl_backlight_start(this);
	registerService();
	IOLog("YUKINO FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH);
    IOLog("YUKINO FB: viewport %ux%u origin=%d,%d touch-debug=%u\n",
        fViewport.width,fViewport.height,fViewport.x,fViewport.y,fTouchDebug);
    if(!screenCaptureLock){IOLock *next=IOLockAlloc();
        if(next&&!OSCompareAndSwapPtr(NULL,next,&screenCaptureLock))IOLockFree(next);}
    if(screenCaptureLock){
        IOLockLock(screenCaptureLock);
        screenCaptureWidth=fWidth;screenCaptureHeight=fHeight;screenCaptureStride=fRowBytes;
        __atomic_store_n(&screenCaptureOff,0,__ATOMIC_RELEASE);
        /* Capture the confirmed front, never the next composed frame. */
        screenCapturePixels=fPixels;
        IOLockUnlock(screenCaptureLock);
    }
    gPearlDisplay=this;
	return true;
}

void AppleCLCD::free(void)
{
    if(gPearlDisplay==this)gPearlDisplay=NULL;
    if(screenCaptureLock){IOLockLock(screenCaptureLock);
        if(screenCapturePixels==fPixels || screenCapturePixels==fBackPixels ||
           (fSparePixels && screenCapturePixels==fSparePixels) ||
           (fCoolPixels && screenCapturePixels==fCoolPixels) ||
           (fScaled && screenCapturePixels==(uintptr_t)fScaled->getBytesNoCopy()))
            screenCapturePixels=0;
        IOLockUnlock(screenCaptureLock);}
    IOWorkLoop *vsyncLoop = fVsyncWorkLoop ? fVsyncWorkLoop : fWorkLoop;
    if (fVsync) {
        fVsync->cancelTimeout();
        if (vsyncLoop) vsyncLoop->removeEventSource(fVsync);
    }
    OSSafeReleaseNULL(fVsync);
    OSSafeReleaseNULL(fVsyncWorkLoop);
    if (fPresentEvent) {
        fPresentEvent->disable();
        if (fWorkLoop) fWorkLoop->removeEventSource(fPresentEvent);
        OSSafeReleaseNULL(fPresentEvent);
    }
    if (fScanoutTimer) {
        fScanoutTimer->cancelTimeout();
        if (fWorkLoop) fWorkLoop->removeEventSource(fScanoutTimer);
        OSSafeReleaseNULL(fScanoutTimer);
    }
    stopBlitHelpers();
    bool retainBack = fBackStore && (fScanoutQuarantined || fFlipPending ||
        fScanoutRecovering || fActivePhys == fBackStorePhys);
    bool retainSpare = fSpareStore && (fScanoutQuarantined || fFlipPending ||
        fScanoutRecovering || fActivePhys == fSpareStorePhys);
    bool retainCool = fCoolStore && (fScanoutQuarantined || fFlipPending ||
        fScanoutRecovering || fActivePhys == fCoolStorePhys);
    if ((retainBack || retainSpare || retainCool) && fPageFlipProbed && !fScanoutQuarantined) {
        struct pearl_scanout_report report = {};
        /* A pending restore cannot be awaited after removing the workloop.
         * Only an already-confirmed original front permits freeing here. */
        bool stillPinned = pearl_display_scanout_restore(&report) != PEARL_SCANOUT_RECOVERED;
        if (retainBack) retainBack = stillPinned;
        if (retainSpare) retainSpare = stillPinned;
        if (retainCool) retainCool = stillPinned;
    }
    if (retainBack)
        IOLog("YUKINO FB: retained active/unconfirmed scanout allocation on teardown phys=%llx\n",
            (unsigned long long)fBackStorePhys);
    if (fBack && !retainBack) {
        OSSafeReleaseNULL(fBack);
    }
    if (fBackStore && !retainBack) {
        IOFreeContiguous(fBackStore, fBackStoreSize);
        fBackStore = NULL;
        fBackStorePhys = 0;
        fBackStoreSize = 0;
    }
    if (retainSpare)
        IOLog("YUKINO FB: retained active/unconfirmed spare allocation on teardown phys=%llx\n",
            (unsigned long long)fSpareStorePhys);
    if (fSpare && !retainSpare) {
        OSSafeReleaseNULL(fSpare);
    }
    if (fSpareStore && !retainSpare) {
        IOFreeContiguous(fSpareStore, fSpareStoreSize);
        fSpareStore = NULL;
        fSpareStorePhys = 0;
        fSpareStoreSize = 0;
    }
    if (retainCool)
        IOLog("YUKINO FB: retained active/unconfirmed cooldown allocation on teardown phys=%llx\n",
            (unsigned long long)fCoolStorePhys);
    if (fCool && !retainCool) {
        OSSafeReleaseNULL(fCool);
    }
    if (fCoolStore && !retainCool) {
        IOFreeContiguous(fCoolStore, fCoolStoreSize);
        fCoolStore = NULL;
        fCoolStorePhys = 0;
        fCoolStoreSize = 0;
    }
    if (fGceStore && !retainBack && !retainSpare && !retainCool && !fScanoutQuarantined) {
        IOFreeContiguous(fGceStore, fGceStoreSize);
        fGceStore = NULL;
        fGceStorePhys = 0;
        fGceStoreSize = 0;
    }
    if (fGcePgdStore && !retainBack && !retainSpare && !retainCool && !fScanoutQuarantined) {
        IOFreeContiguous(fGcePgdStore, fGcePgdStoreSize);
        fGcePgdStore = NULL;
        fGcePgdStorePhys = 0;
        fGcePgdStoreSize = 0;
    }
    OSSafeReleaseNULL(fWorkLoop);
    YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> retired;
    if(fLock)IOLockLock(fLock);
    retired.exchange(fPendingSurface);
    if(fLock)IOLockUnlock(fLock);
    OSSafeReleaseNULL(fClients);OSSafeReleaseNULL(fSurface);OSSafeReleaseNULL(fScanout);
    OSSafeReleaseNULL(fComposition);OSSafeReleaseNULL(fScaled);
    if(fLock){IOLockFree(fLock);fLock=NULL;}
    IOService::free();
}

void AppleCLCD::displayStats(struct pearl_display_stats *out)
{
    if (!out || !fLock) return;
    IOLockLock(fLock);
    out->flips=fFlips;
    out->fails=fFlipFails;
    out->recoveries=fFlipRecoveries;
    out->pending_ns=fFlipPendingNs;
    out->confirm_ns=fFlipConfirmNs;
    out->max_wait_ns=fMaxFlipWaitNs;
    out->generation=fFlipGeneration;
    out->frames=fFrames;
    out->cpu_frames=fCpuFrames;
    out->vblank_copies=fVblankCopies;
    out->vblank_fallbacks=fVblankFallbacks;
    out->vblank_drops=fVblankDrops;
    out->vblank_overruns=fVblankOverruns;
    out->max_vblank_wait_ns=fMaxVblankWait;
    out->vsync_count=__atomic_load_n(&fVsyncCount,__ATOMIC_ACQUIRE);
    out->vsync_skipped=__atomic_load_n(&fVsyncSkipped,__ATOMIC_RELAXED);
    absolutetime_to_nanoseconds(fVsyncMaxGap,&out->vsync_max_gap_ns);
    absolutetime_to_nanoseconds(fVsyncMaxLate,&out->vsync_max_late_ns);
    out->swaps=fSwaps;
    out->gpu_waits=fGpuWaits;
    out->blit_jobs=fBlitJobs;
    absolutetime_to_nanoseconds(fBlitTicks,&out->blit_ns);
    absolutetime_to_nanoseconds(fBlitMaxTicks,&out->blit_max_ns);
    absolutetime_to_nanoseconds(fBlitTailTicks,&out->blit_tail_ns);
    absolutetime_to_nanoseconds(fBlitTailMaxTicks,&out->blit_tail_max_ns);
    absolutetime_to_nanoseconds(fFlushWorkTicks,&out->flush_ns);
    absolutetime_to_nanoseconds(fFlushWorkMaxTicks,&out->flush_max_ns);
    absolutetime_to_nanoseconds(fBlitSliceMaxTicks,&out->blit_slice_max_ns);
    IOLockUnlock(fLock);
}

extern "C" int pearl_display_stats(struct pearl_display_stats *out)
{
    if (!out || !gPearlDisplay) return -1;
    gPearlDisplay->displayStats(out);
    return 0;
}

static void fbSetNumber(OSDictionary *dict, const char *key, uint64_t value)
{
    OSNumber *n = OSNumber::withNumber(value, 32);
    if (n != NULL) {
        dict->setObject(key, n);
        n->release();
    }
}

void AppleCLCD::publishModes(uint32_t hz)
{
    if (hz < 30U || hz > 240U) hz = 60U;
    OSDictionary *timing = OSDictionary::withCapacity(8);
    OSDictionary *horizontal = OSDictionary::withCapacity(4);
    OSDictionary *vertical = OSDictionary::withCapacity(4);
    OSDictionary *color = OSDictionary::withCapacity(8);
    OSArray *timings = OSArray::withCapacity(1);
    OSArray *colors = OSArray::withCapacity(1);
    const uint32_t rate = hz << 16; /* 16.16 fixed point */

    if (timing && horizontal && vertical && color && timings && colors) {
        fbSetNumber(color, "ID", YUKINO_FB_COLOR_ID);
        fbSetNumber(color, "PixelEncoding", 0);
        fbSetNumber(color, "Depth", 8);
        fbSetNumber(color, "Colorimetry", 1);
        fbSetNumber(color, "EOTF", 1);
        fbSetNumber(color, "DynamicRange", 0);
        fbSetNumber(color, "Score", 1);
        color->setObject("IsVirtual", kOSBooleanFalse);
        colors->setObject(color);

        fbSetNumber(horizontal, "Active", fLogicalW);
        fbSetNumber(horizontal, "Total", fLogicalW);
        fbSetNumber(horizontal, "SyncRate", rate);
        fbSetNumber(horizontal, "PreciseSyncRate", rate);
        fbSetNumber(vertical, "Active", fLogicalH);
        fbSetNumber(vertical, "Total", fLogicalH);
        fbSetNumber(vertical, "SyncRate", rate);
        fbSetNumber(vertical, "PreciseSyncRate", rate);
        fbSetNumber(timing, "ID", YUKINO_FB_TIMING_ID);
        fbSetNumber(timing, "Score", 1);
        timing->setObject("IsVirtual", kOSBooleanFalse);
        timing->setObject("IsOverscanned", kOSBooleanFalse);
        timing->setObject("HorizontalAttributes", horizontal);
        timing->setObject("VerticalAttributes", vertical);
        timing->setObject("ColorModes", colors);
        timings->setObject(timing);

        setProperty("TimingElements", timings);
        setProperty("ColorElements", colors);
        IOLog("YUKINO FB: published TimingElements %ux%u@%uHz\n", fLogicalW, fLogicalH, hz);
    }
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(timing);
    OSSafeReleaseNULL(horizontal);
    OSSafeReleaseNULL(vertical);
    OSSafeReleaseNULL(color);
    if (hz == 120) {
        /* 20H392 AppleCLCDDisplay::heartbeat_rate reads this dictionary.
         * Without a published period the heartbeat defaults to 1/60 s.
         * The fixed-rate path uses Q32 seconds, and the step uses host ticks. */
        OSDictionary *refresh = OSDictionary::withCapacity(2);
        if (refresh) {
            const uint32_t periodQ32 = static_cast<uint32_t>(
                ((uint64_t)fPanelPeriodUs * (1ULL << 32) + 500000) / 1000000);
            const uint64_t step = __atomic_load_n(&fVsyncInterval, __ATOMIC_ACQUIRE);
            fbSetNumber(refresh, "displayMinRefreshInterval", periodQ32);
            fbSetNumber(refresh, "displayRefreshStepMachTime", step);
            if (refresh->getCount() == 2 && setProperty("IOMFBDisplayRefresh", refresh))
                IOLog("YUKINO FB: published IOMFBDisplayRefresh period-q32=%u step=%llu\n",
                    periodQ32, (unsigned long long)step);
            refresh->release();
        }
    }
}

void AppleCLCD::updateDisplayPeriod(uint32_t period)
{
    if (period < 5000 || period > 33334 || period == fPanelPeriodUs) return;
    fPanelPeriodUs = period;
    uint32_t panelHz = (1000000U + period / 2) / period;
    fFlushTicks = fRequestedHz && fRequestedHz < panelHz
        ? (panelHz + fRequestedHz - 1) / fRequestedHz : 1;
    uint64_t interval = 0;
    clock_interval_to_absolutetime_interval(period, NSEC_PER_USEC, &interval);
    __atomic_store_n(&fVsyncInterval, interval, __ATOMIC_RELEASE);
    /* Predictive EOF scheduling wakes 1.5 ms early (using dynamically measured
     * hardware EOF period, never extrapolating multiple frames) and polls at
     * 25 us near EOF so it can never drift or sleep past the 197 us 120 Hz VFP. */
    clock_interval_to_absolutetime_interval(period <= 12000 ? 25 : 250,
        NSEC_PER_USEC, &fVblankPollInterval);
    clock_interval_to_absolutetime_interval(period <= 12000 ? 1500 : 2500,
        NSEC_PER_USEC, &fEofLeadTicks);
    __atomic_store_n(&fMeasuredPeriodTicks, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&fLastEofMach, 0ULL, __ATOMIC_RELEASE);
    IOLog("YUKINO FB: vsync period-us=%u flush-every=%u\n", period, fFlushTicks);
}

void AppleCLCD::scheduleScanoutPoll(IOTimerEventSource *sender)
{
    if (!sender) return;
    uint64_t now = mach_absolute_time();
    uint64_t period = fMeasuredPeriodTicks ? fMeasuredPeriodTicks : fVsyncInterval;
    /* Only sleep ahead within the single frame immediately following a fresh
     * hardware EOF; never extrapolate across multiple frames where a 78 us
     * nominal/actual period difference would drift past the 197 us VFP. */
    if (fFlipPending && !fScanoutRecovering && fLastEofMach && period > fEofLeadTicks &&
        now >= fLastEofMach && now < fLastEofMach + period - fEofLeadTicks) {
        sender->wakeAtTime(fLastEofMach + period - fEofLeadTicks);
        return;
    }
    sender->wakeAtTime(now + fVblankPollInterval);
}

void AppleCLCD::scheduleVsync(void)
{
    uint64_t now = mach_absolute_time();
    uint64_t measured = __atomic_load_n(&fMeasuredPeriodTicks, __ATOMIC_ACQUIRE);
    uint64_t period = measured ? measured : __atomic_load_n(&fVsyncInterval, __ATOMIC_ACQUIRE);
    uint64_t skipped = 0;
    uint64_t target = lk_fb_next_vsync(now, fNextVsync, period, &skipped);
    if (!target) return;
    /* Advance the absolute clock independently of CPU composition/retirement.
     * A delayed EOF poll is not a new VSync edge. Do not move this clock to
     * that poll or throw away deadlines still ahead of the current time. */
    fNextVsync = target;
    __atomic_add_fetch(&fVsyncSkipped, skipped, __ATOMIC_RELAXED);
    fVsync->wakeAtTime(target);
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	uint64_t count = __atomic_add_fetch(&fb->fVsyncCount, 1ULL, __ATOMIC_ACQ_REL);
	/* 20H392 IOMobileFramebufferVsyncNotifyFunc decodes three pairs of
	 * 32-bit halves: refresh time, presentation time, then the counter.
	 * Putting the counter first feeds CoreAnimation a near-zero timestamp. */
	uint64_t values[6] = {
		(uint32_t)now, (uint32_t)(now >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		(uint32_t)count, (uint32_t)(count >> 32),
	};

	IOLockLock(fb->fLock);
    if (fb->fLastVsync && now > fb->fLastVsync && now - fb->fLastVsync > fb->fVsyncMaxGap)
        fb->fVsyncMaxGap = now - fb->fLastVsync;
    if (fb->fNextVsync && now > fb->fNextVsync && now - fb->fNextVsync > fb->fVsyncMaxLate)
        fb->fVsyncMaxLate = now - fb->fNextVsync;
    fb->fLastVsync = now;
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(YUKINO_FB_NOTIFY_VSYNC, values, 6);
	}
	if (fb->fVsyncWorkLoop && fb->fPresentEvent) {
        IOLockUnlock(fb->fLock);
        fb->scheduleVsync();
        /* All scanout, fade and buffer ownership stay on fWorkLoop. Only
         * the short notification path runs on this dedicated workloop. */
        fb->fPresentEvent->signal();
		(void)sender;
		return;
	}
	if (fb->fPowerOff) {
		/* Fade out: halve every channel each vsync, then black, then idle. */
        /* A display-off transaction is consumed without scanout. Do not
         * leave backboardd's fence waiting for a powered-on frame. Keep the
         * retained latest surfaces for the subsequent wake redraw. */
        if(fb->fDirty){uint32_t consumed;memcpy(&consumed,fb->fPending+0x50,4);
            if(consumed>fb->fCompleted){fb->fCompleted=consumed;IOLockWakeup(fb->fLock,&fb->fCompleted,false);}}
		uint32_t step = fb->fFadeStep;
		if (step <= 6 && !fb->scanoutBusy()) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		/* Submitted buffers remain immutable during cancellation/restoration.
         * Keep polling while off; fade only a confirmed, safe front. */
        if (fb->scanoutBusy()) {
            if (fb->fScanoutTimer) scanoutFired(fb,fb->fScanoutTimer);
            fb->scheduleVsync();
            return;
        }
        if (fb->fScanoutTimer) fb->fScanoutTimer->cancelTimeout();
        uint32_t cancelled = fb->fPrepared.id;
        fb->fPrepared = {};
        fb->fLastActive = 0;
        fb->complete(cancelled);
		if (step <= 6) {
            if(screenCaptureLock)IOLockLock(screenCaptureLock);
			__atomic_fetch_add(&screenCaptureEpoch,1,__ATOMIC_ACQ_REL);
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
			__atomic_fetch_add(&screenCaptureEpoch,1,__ATOMIC_RELEASE);
            if(screenCaptureLock)IOLockUnlock(screenCaptureLock);
			(void)yukino_console_present();
		}
		fb->scheduleVsync();
		return;
	}
	if (fb->fScanoutQuarantined && fb->fDirty) {
        uint32_t consumed = get32(fb->fPending,0x50);
        if (consumed > fb->fCompleted) {
            fb->fCompleted=consumed;IOLockWakeup(fb->fLock,&fb->fCompleted,false);
        }
        fb->fDirty=false;
    }
	bool redraw=fb->fContentDirty;
    /* Coalesce swaps in their retained shared slots while a scanout owns the
     * back buffer; when a third spare buffer is free, stage into it now. */
    bool flush=fb->fDirty && (!fb->scanoutBusy() || fb->canStageSpare()) && (!redraw || (count%fb->fFlushTicks)==0);
        uint8_t rec[YUKINO_FB_SWAP_REC_SIZE];
        YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> frame;
        if(flush){
            memcpy(rec,fb->fPending,sizeof(rec));
            if(redraw)frame.snapshot(fb->fPendingSurface);
            fb->fDirty=false;fb->fContentDirty=false;
        }
        IOLockUnlock(fb->fLock);
        if(flush){
            if(redraw)fb->present(rec,frame);
            else if (fb->fPrepared.pixels) fb->fPrepared.id = get32(rec,0x50);
            else fb->complete(get32(rec,0x50));
        }
        else if(!fb->scanoutBusy() && fb->fConsolePaused && (count%fb->fFlushTicks)==0 && fb->touchOverlay())
            (void)yukino_console_present();
        if(!fb->scanoutBusy() && fb->fTouchDebug && (count%6)==0 && fb->touchOverlay())
            (void)yukino_console_present();

	fb->scheduleVsync();
	(void)sender;
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

void AppleCLCD::complete(uint32_t id)
{
    if(!id)return;
    IOLockLock(fLock);
    /* Cancelling an older scanout must not undo completion of a later off
     * or coalesced transaction. SwapWait uses this monotonic watermark. */
    if (id>fCompleted) {fCompleted=id;IOLockWakeup(fLock,&fCompleted,false);}
    IOLockUnlock(fLock);
}

static uint64_t yukino_fb_swap_count;

/*
 * Queue the latest surface delta. For hardware flips the presenter can
 * prepare the idle back buffer now, while EOF still gates the address write.
 * Software copies and explicitly capped presentation retain the vsync path.
 */
IOReturn
AppleCLCD::swap(const uint8_t *rec)
{
    YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> frame;
    /* A transaction is a delta, not a replacement of all four display planes.
     * Upper mask bits carry flags; id0/disable explicitly removes one plane. */
    uint32_t mask=get32(rec,0x104)&((1U<<YUKINO_FB_LAYERS)-1);
    uint32_t disabled=get32(rec,0x108)&mask;
    for(unsigned i=0;i<YUKINO_FB_LAYERS;++i){
        uint32_t id=get32(rec,0x54+4*i);
        if(!(mask&(1U<<i)) || (disabled&(1U<<i)) || !id)continue;
        frame.adopt(i,yukino_surface_copy(id));
        if(!frame[i])return kIOReturnNotFound;
    }
	/* Did the surface the compositor was handed carry pixels? Sampled before the lock is
	 * taken: a log inside it can deadlock against the log's own locks. */
	{
		static uint32_t samples;
		static uint64_t swaps;
		++swaps;
		/* 24 early boot samples only; steady-state SwapEnd must not run a
		 * full-surface cache flush + serial printf on backboardd's hot thread. */
		if (samples < 24u) {
			samples++;
			for (unsigned i = 0; i < YUKINO_FB_LAYERS; ++i) {
				YukinoSurface *s = frame[i];
				if (!s) {
					continue;
				}
				if (!s->gpuReady()) continue;
				uintptr_t px = s->kernelAddress();
				if (!px) {
					printf("PearlFB: layer %u surface %u %ux%u no kernel map\n",
					    i, s->id, s->width, s->height);
					continue;
				}
				/* Read what the GPU left in memory, not an old CPU line. */
				FlushPoC_DcacheRegion((vm_offset_t)px, s->allocSize);
				const uint32_t *words = (const uint32_t *)px;
				uint32_t total = s->allocSize / 4u;
				uint32_t step = total / 1024u;
				if (step == 0u) {
					step = 1u;
				}
				uint32_t nonzero = 0u;
				uint32_t gray = 0u, green = 0u;
				for (uint32_t k = 0; k < total && k / step < 1024u; k += step) {
					if (words[k] != 0u) {
						nonzero++;
					}
					if (words[k] == 0x3f3f3f3fu) {
						gray++;
					} else if (words[k] == 0xff00ff00u) {
						green++;
					}
				}
				printf("PearlFB: layer %u surface %u %ux%u first=%#x mid=%#x nonzero=%u/1024 gray=%u green=%u\n",
				    i, s->id, s->width, s->height, words[0],
				    words[(s->height / 2u) * (s->bytesPerRow / 4u) + s->width / 2u], nonzero, gray, green);
				/* The paint probe is over: it proved the panel reads these bytes.
				 * It also left the whole surface dirty in the CPU cache, which hid
				 * whatever the GPU wrote; the display flushes the surface below. */
			}
		}
	}
	IOLockLock(fLock);
    for(unsigned i=0;i<YUKINO_FB_LAYERS;++i)
        if(mask&(1U<<i))frame.exchangeSlot(i,fPendingSurface);
    lk_xnu_swap_merge(fPending,rec);
	++fSwaps;
	fDirty = true;
    if(mask)fContentDirty=true;
	bool kick = mask && !fPowerOff && fPresentEvent;
	IOLockUnlock(fLock);
    if (kick) fPresentEvent->signal();
	uint64_t count=__atomic_add_fetch(&yukino_fb_swap_count,1,__ATOMIC_RELAXED);
    if ((count % 1000) == 0) {
		IOLog("YUKINO FB: %llu swaps\n", count);
	}
    return kIOReturnSuccess;
}

static bool yukino_frame_gpu_ready(const YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> &frame)
{
    for (unsigned layer=0; layer<YUKINO_FB_LAYERS; ++layer)
        if (frame[layer] && !frame[layer]->gpuReady()) return false;
    return true;
}

bool AppleCLCD::isScanoutPhys(uintptr_t phys) const
{
    return phys != 0 &&
        (phys == fPhys || phys == fBackStorePhys ||
         (fSpareStorePhys && phys == fSpareStorePhys) ||
         (fCoolStorePhys && phys == fCoolStorePhys));
}

static void fbAtomicMaxU64(uint64_t *slot, uint64_t value)
{
    uint64_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
    while (value > cur &&
           !__atomic_compare_exchange_n(slot, &cur, value, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
}

void AppleCLCD::runBlitRange(BlitJob *job, int y0, int y1)
{
    if (y1 <= y0) return;
    if (job->vh > 0) {
        uint64_t flushBegin = mach_absolute_time();
        unsigned nflush = job->flushCount;
        if (nflush > YUKINO_FB_LAYERS) nflush = YUKINO_FB_LAYERS;
        for (unsigned li = 0; li < nflush; ++li) {
            if (!job->flushBase[li] || !job->flushBytes[li] ||
                !job->flushStride[li] || !job->flushHeight[li])
                continue;
            long long s0 = ((long long)y0 - job->vy) * job->flushHeight[li] / job->vh;
            long long s1 = ((long long)(y1 - 1) - job->vy) * job->flushHeight[li] / job->vh + 1;
            if (s0 < 0) s0 = 0;
            if (s1 > (long long)job->flushHeight[li]) s1 = job->flushHeight[li];
            if (s1 > s0) {
                uint64_t off0 = ((uint64_t)s0 * job->flushStride[li]) & ~63ULL;
                uint64_t off1 = (((uint64_t)s1 * job->flushStride[li]) + 63ULL) & ~63ULL;
                if (off1 > job->flushBytes[li]) off1 = job->flushBytes[li];
                if (off1 > off0)
                    FlushPoC_DcacheRegion((vm_offset_t)(job->flushBase[li] + off0), (size_t)(off1 - off0));
            }
        }
        uint64_t flushTicks = mach_absolute_time() - flushBegin;
        __atomic_fetch_add(&job->flushTicks, flushTicks, __ATOMIC_RELAXED);
        fbAtomicMaxU64(&job->flushMaxTicks, flushTicks);
    }
    int rc;
    if (job->isXr10) {
        rc = lk_fb_convert_xr10_scaled_rows(&job->dst, job->xrSrc, job->xrSize,
            job->xrStride, job->xrW, job->xrH, job->vx, job->vy, job->vw, job->vh, y0, y1);
    } else if (job->layerCount >= 2) {
        rc = lk_fb_blit_composite_rows(&job->dst, job->layers, job->layerCount,
            job->vx, job->vy, job->vw, job->vh, y0, y1);
    } else {
        rc = lk_fb_blit_scaled_rows(&job->dst, &job->src, 0, 0,
            (int)job->src.width, (int)job->src.height,
            job->vx, job->vy, job->vw, job->vh, 0, y0, y1);
    }
    if (rc > 0) __atomic_store_n(&job->changed, 1, __ATOMIC_RELEASE);
}

void AppleCLCD::runBlitWorker(BlitJob *job)
{
    uint64_t workerBegin = mach_absolute_time();
    const uint32_t height = job->dst.height;
    bool didWork = false;
    for (;;) {
        uint32_t y0 = __atomic_fetch_add(&job->nextRow, kBlitStripRows, __ATOMIC_RELAXED);
        if (y0 >= height) break;
        uint32_t y1 = y0 + kBlitStripRows;
        if (y1 > height) y1 = height;
        runBlitRange(job, (int)y0, (int)y1);
        didWork = true;
    }
    if (didWork) {
        uint64_t workerTicks = mach_absolute_time() - workerBegin;
        fbAtomicMaxU64(&job->sliceMaxTicks, workerTicks);
    }
}

void AppleCLCD::blitHelperMain(void *param, __unused wait_result_t wres)
{
    AppleCLCD *fb = static_cast<AppleCLCD *>(param);
    IOLockLock(fb->fBlitLock);
    ++fb->fBlitNextRank;
    uint32_t seen = fb->fBlitGen;
    IOLockWakeup(fb->fBlitLock, &fb->fBlitNextRank, false);
    for (;;) {
        while (!fb->fBlitStop && (fb->fBlitGen == seen || !fb->fBlitJob))
            IOLockSleep(fb->fBlitLock, &fb->fBlitGen, THREAD_UNINT);
        if (fb->fBlitStop) break;
        seen = fb->fBlitGen;
        BlitJob *job = fb->fBlitJob;
        ++fb->fBlitBusy;
        IOLockUnlock(fb->fBlitLock);
        fb->runBlitWorker(job);
        IOLockLock(fb->fBlitLock);
        if (--fb->fBlitBusy == 0)
            IOLockWakeup(fb->fBlitLock, &fb->fBlitBusy, true);
    }
    if (--fb->fBlitAlive == 0)
        IOLockWakeup(fb->fBlitLock, &fb->fBlitAlive, true);
    IOLockUnlock(fb->fBlitLock);
}

void AppleCLCD::startBlitHelpers(void)
{
    fBlitLock = IOLockAlloc();
    if (!fBlitLock) return;
    unsigned wanted = kBlitWorkersMax - 1;
    IOLockLock(fBlitLock);
    for (unsigned i = 0; i < wanted; ++i) {
        thread_t t = THREAD_NULL;
        if (kernel_thread_start_priority(&AppleCLCD::blitHelperMain, this, 85, &t) != KERN_SUCCESS) break;
        thread_deallocate(t);
        ++fBlitHelpers;
        ++fBlitAlive;
    }
    /* A helper must enter its generation wait before the first job is
     * published. Otherwise a late helper adopts that job's generation as
     * already seen, while the presenter waits forever for its busy count. */
    while (fBlitNextRank != fBlitHelpers)
        IOLockSleep(fBlitLock, &fBlitNextRank, THREAD_UNINT);
    IOLockUnlock(fBlitLock);
    IOLog("YUKINO FB: parallel blit threads=%u strip=%u\n", fBlitHelpers + 1, kBlitStripRows);
}

void AppleCLCD::stopBlitHelpers(void)
{
    if (!fBlitLock) return;
    IOLockLock(fBlitLock);
    fBlitStop = true;
    fBlitJob = NULL;
    ++fBlitGen;
    IOLockWakeup(fBlitLock, &fBlitGen, false);
    while (fBlitAlive != 0)
        IOLockSleep(fBlitLock, &fBlitAlive, THREAD_UNINT);
    IOLockUnlock(fBlitLock);
    IOLockFree(fBlitLock);
    fBlitLock = NULL;
    fBlitHelpers = 0;
}

bool AppleCLCD::runParallelBlit(BlitJob *job)
{
    uint64_t blitBegin = mach_absolute_time();
    uint64_t tailTicks = 0;
    job->nextRow = 0;
    if (job->isXr10)
        lk_fb_xr10_prepare_maps(job->xrW, job->xrH, job->vx, job->vy, job->vw, job->vh,
            job->dst.width, job->dst.height);
    if (!fBlitLock || !fBlitHelpers) {
        runBlitWorker(job);
    } else {
        IOLockLock(fBlitLock);
        fBlitJob = job;
        ++fBlitGen;
        IOLockWakeup(fBlitLock, &fBlitGen, false);
        IOLockUnlock(fBlitLock);
        runBlitWorker(job);
        uint64_t tailBegin = mach_absolute_time();
        IOLockLock(fBlitLock);
        fBlitJob = NULL;
        while (fBlitBusy != 0)
            IOLockSleep(fBlitLock, &fBlitBusy, THREAD_UNINT);
        IOLockUnlock(fBlitLock);
        tailTicks = mach_absolute_time() - tailBegin;
    }
    uint64_t blitTicks = mach_absolute_time() - blitBegin;
    uint64_t flushTicks = __atomic_load_n(&job->flushTicks, __ATOMIC_ACQUIRE);
    uint64_t flushMaxTicks = __atomic_load_n(&job->flushMaxTicks, __ATOMIC_ACQUIRE);
    uint64_t sliceMaxTicks = __atomic_load_n(&job->sliceMaxTicks, __ATOMIC_ACQUIRE);
    if (fLock) {
        IOLockLock(fLock);
        ++fBlitJobs;
        fBlitTicks += blitTicks;
        if (blitTicks > fBlitMaxTicks) fBlitMaxTicks = blitTicks;
        fBlitTailTicks += tailTicks;
        if (tailTicks > fBlitTailMaxTicks) fBlitTailMaxTicks = tailTicks;
        fFlushWorkTicks += flushTicks;
        if (flushMaxTicks > fFlushWorkMaxTicks) fFlushWorkMaxTicks = flushMaxTicks;
        if (sliceMaxTicks > fBlitSliceMaxTicks) fBlitSliceMaxTicks = sliceMaxTicks;
        IOLockUnlock(fLock);
    }
    return __atomic_load_n(&job->changed, __ATOMIC_ACQUIRE) > 0;
}

void
AppleCLCD::present(const uint8_t *rec,const YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> &frame)
{
        if (!fPanelRefreshApplied) {
            fPanelRefreshApplied = true;
            int hz = pearl_display_apply_boot_refresh();
            if (hz > 0)
                IOLog("YUKINO FB: %d Hz DSI timing active\n", hz == 1 ? 90 : hz);
        }
        if (scanoutBusy() && !canStageSpare()) {
            IOLockLock(fLock);fDirty=true;fContentDirty=true;IOLockUnlock(fLock);return;
        }
        /* A scheduled command buffer may still be drawing. Only read/flush
         * producer pixels after its real CSF completion; retain the pending
         * frame and leave the last confirmed scanout visible until then. */
        if (!yukino_frame_gpu_ready(frame)) {
            IOLockLock(fLock);++fGpuWaits;fDirty=true;fContentDirty=true;IOLockUnlock(fLock);
            static uint32_t deferred;
            if (__atomic_fetch_add(&deferred,1,__ATOMIC_RELAXED)<8)
                IOLog("YUKINO FB: deferred unfinished GPU producer\n");
            return;
        }
        if (fScanoutTimer && !fPageFlipProbed) {
            fPageFlipProbed = true;
            int prepared = pearl_display_prepare(fPhys);
            IOLog("YUKINO FB: display prepare result=%d\n", prepared);
            struct pearl_display_scanout probe;
            int probeOK = pearl_display_scanout_query(fPhys,&probe);
            IOLog("YUKINO FB: scanout query ok=%d layers=%x\n",
                probeOK,probeOK==0?probe.layers:0);
            if (fPageFlipCandidate && fBackPixels)
                fPageFlip = flipReady();
        }
        uint64_t begin=mach_absolute_time();
        uint32_t mask=get32(rec,0x104)&((1U<<YUKINO_FB_LAYERS)-1);int changed=0;
        unsigned activeIdx[YUKINO_FB_LAYERS];
        unsigned activeCount = 0;
        for (unsigned li = 0; li < YUKINO_FB_LAYERS; ++li) {
            if ((mask & (1U << li)) && get32(rec, 0x54 + 4 * li) != 0 && frame[li])
                activeIdx[activeCount++] = li;
        }
        /* Direct-to-scanout fast path: when page flipping is active and the
         * viewport covers the entire panel, write single or multi-layer
         * full-canvas frames straight into the inactive Write-Combine
         * back/spare buffer across parallel worker threads — eliminating the
         * fComposition and fScaled intermediate passes completely. */
        const bool fullCover = fViewport.x <= 0 && fViewport.y <= 0 &&
            fViewport.x + fViewport.width >= (int)fWidth &&
            fViewport.y + fViewport.height >= (int)fHeight;
        int directMode = 0; /* 0=fScaled, 1=fBack direct, 2=fSpare direct */
        uintptr_t targetPixels = fScaled ? (uintptr_t)fScaled->getBytesNoCopy() : 0;
        uint32_t targetPitch = fRowBytes;
        uint64_t targetBytes = (uint64_t)fRowBytes * fHeight;
        const uint64_t minRow = (uint64_t)fWidth * 4;
        if (fPageFlip && fullCover && fHeight && activeCount >= 1) {
            if (!scanoutBusy() && fBackPixels && fBackPhys != fActivePhys &&
                isScanoutPhys(fBackPhys) &&
                fBackPitch >= minRow && (uint64_t)(fHeight - 1) * fBackPitch + minRow <= fBackBytes) {
                directMode = 1;
                targetPixels = fBackPixels;
                targetPitch = fBackPitch;
                targetBytes = fBackBytes;
            } else if (canStageSpare() && fSparePhys != fActivePhys && fSparePhys != fBackPhys &&
                isScanoutPhys(fSparePhys) &&
                fSparePitch >= minRow && (uint64_t)(fHeight - 1) * fSparePitch + minRow <= fSpareBytes) {
                directMode = 2;
                targetPixels = fSparePixels;
                targetPitch = fSparePitch;
                targetBytes = fSpareBytes;
            }
        }
        bool fused=false;
        if(targetPixels && activeCount==1){
            YukinoSurface *surface=frame[activeIdx[0]];
            uintptr_t address=surface->kernelAddress();
            if(address && surface->pixelFormat==YUKINO_FB_FORMAT_B3A8 && surface->planeCount==2 &&
               surface->width==fLogicalW && surface->height==fLogicalH){
                const struct yukino_surface_plane *p0=&surface->planes[0];
                uint32_t row=p0->bytesPerRow ? p0->bytesPerRow:surface->bytesPerRow;
                uint64_t start=(uint64_t)surface->offset+p0->offset;
                if(start<surface->allocSize){
                    BlitJob job = {};
                    job.isXr10 = true;
                    job.layerCount = 1;
                    job.dst = {targetPixels, targetBytes, fWidth, fHeight, targetPitch, LK_PIXEL_XRGB8888};
                    job.xrSrc = address + start;
                    job.xrSize = surface->allocSize - start;
                    job.xrStride = row;
                    job.xrW = surface->width;
                    job.xrH = surface->height;
                    job.flushCount = 1;
                    job.flushBase[0] = address + start;
                    job.flushBytes[0] = surface->allocSize - start;
                    job.flushStride[0] = row;
                    job.flushHeight[0] = surface->height;
                    job.vx = fViewport.x; job.vy = fViewport.y;
                    job.vw = fViewport.width; job.vh = fViewport.height;
                    fused = runParallelBlit(&job);
                    if(fused && fB3a8Frames++<3)
                        IOLog("YUKINO FB: b3a8 fused %ux%u row %u -> %ux%u direct=%d threads=%u\n",
                            surface->width,surface->height,row,fWidth,fHeight,directMode,fBlitHelpers+1);
                }
            }
        }
        if(!fused && targetPixels && activeCount==1){
            unsigned li = activeIdx[0];
            YukinoSurface *surface=frame[li];
            uintptr_t address=surface->kernelAddress();
            const uint8_t *a=rec+0x64+16*li,*b=rec+0xc4+16*li;
            int sx=(int32_t)get32(a,0),sy=(int32_t)get32(a,4),dx=(int32_t)get32(b,0),dy=(int32_t)get32(b,4);
            int sw=(int32_t)get32(a,8),sh=(int32_t)get32(a,12);
            int dw=(int32_t)get32(b,8),dh=(int32_t)get32(b,12);
            if(sw<=0 || sh<=0){sw=(int)surface->width;sh=(int)surface->height;}
            if(dw<=0 || dh<=0){dw=(int)surface->width;dh=(int)surface->height;}
            if(address && surface->pixelFormat==YUKINO_FB_FORMAT_BGRA &&
               !surface->planeCount && surface->bytesPerElement==4 &&
               surface->elementWidth==1 && surface->elementHeight==1 &&
               surface->width==fLogicalW && surface->height==fLogicalH &&
               surface->offset<surface->allocSize &&
               sx==0 && sy==0 && dx==0 && dy==0 &&
               sw==(int)fLogicalW && sh==(int)fLogicalH &&
               dw==(int)fLogicalW && dh==(int)fLogicalH){
                uint32_t row=surface->bytesPerRow;
                BlitJob job = {};
                job.isXr10 = false;
                job.layerCount = 1;
                job.dst = {targetPixels, targetBytes, fWidth, fHeight, targetPitch, LK_PIXEL_XRGB8888};
                job.src = {address + surface->offset, surface->allocSize - surface->offset,
                    surface->width, surface->height, row, (enum lk_pixel_format)LK_PIXEL_ARGB8888};
                job.flushCount = 1;
                job.flushBase[0] = address + surface->offset;
                job.flushBytes[0] = surface->allocSize - surface->offset;
                job.flushStride[0] = row;
                job.flushHeight[0] = surface->height;
                job.vx = fViewport.x; job.vy = fViewport.y;
                job.vw = fViewport.width; job.vh = fViewport.height;
                fused = runParallelBlit(&job);
                if(fused && fBgraFrames++<3)
                    IOLog("YUKINO FB: bgra fused %ux%u row %u -> %ux%u direct=%d threads=%u\n",
                        surface->width,surface->height,row,fWidth,fHeight,directMode,fBlitHelpers+1);
            }
        }
        if(!fused && targetPixels && activeCount>=2){
            bool canMulti = true;
            BlitJob job = {};
            job.isXr10 = false;
            job.layerCount = activeCount;
            job.flushCount = activeCount;
            job.dst = {targetPixels, targetBytes, fWidth, fHeight, targetPitch, LK_PIXEL_XRGB8888};
            job.vx = fViewport.x; job.vy = fViewport.y;
            job.vw = fViewport.width; job.vh = fViewport.height;
            for (unsigned k = 0; k < activeCount; ++k) {
                unsigned li = activeIdx[k];
                YukinoSurface *surface = frame[li];
                uintptr_t address = surface ? surface->kernelAddress() : 0;
                const uint8_t *a = rec + 0x64 + 16 * li, *b = rec + 0xc4 + 16 * li;
                int sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
                int dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
                int sw = (int32_t)get32(a, 8), sh = (int32_t)get32(a, 12);
                int dw = (int32_t)get32(b, 8), dh = (int32_t)get32(b, 12);
                if (sw <= 0 || sh <= 0) { sw = (int)surface->width; sh = (int)surface->height; }
                if (dw <= 0 || dh <= 0) { dw = (int)surface->width; dh = (int)surface->height; }
                if (!address || surface->pixelFormat != YUKINO_FB_FORMAT_BGRA ||
                    surface->planeCount || surface->bytesPerElement != 4 ||
                    surface->elementWidth != 1 || surface->elementHeight != 1 ||
                    surface->width != fLogicalW || surface->height != fLogicalH ||
                    surface->offset >= surface->allocSize ||
                    sx != 0 || sy != 0 || dx != 0 || dy != 0 ||
                    sw != (int)fLogicalW || sh != (int)fLogicalH ||
                    dw != (int)fLogicalW || dh != (int)fLogicalH) {
                    canMulti = false;
                    break;
                }
                uintptr_t base = address + surface->offset;
                uint64_t bytes = surface->allocSize - surface->offset;
                job.layers[k] = {base, bytes, surface->width, surface->height,
                    surface->bytesPerRow, (enum lk_pixel_format)LK_PIXEL_ARGB8888};
                job.flushBase[k] = base;
                job.flushBytes[k] = bytes;
                job.flushStride[k] = surface->bytesPerRow;
                job.flushHeight[k] = surface->height;
            }
            if (canMulti) {
                fused = runParallelBlit(&job);
                if (fused && fMultiFrames++ < 3)
                    IOLog("YUKINO FB: bgra-multi fused layers=%u %ux%u -> %ux%u direct=%d threads=%u\n",
                        activeCount, fLogicalW, fLogicalH, fWidth, fHeight, directMode, fBlitHelpers + 1);
            }
        }
        if (fused && directMode != 0) {
            __asm__ volatile("dsb sy" ::: "memory");
            uint64_t done = mach_absolute_time();
            yukino_console_set_graphics(1);
            ++fCpuFrames;
            fComposeTicks += done - begin;
            if (done - begin > fMaxFrameTicks) fMaxFrameTicks = done - begin;
            uint32_t frameId = get32(rec, 0x50);
            if (directMode == 2) {
                fSpareReady = true;
                complete(frameId);
                return;
            }
            fPrepared = {};
            fFlipPending = true;
            fFlipId = 0;
            complete(frameId);
            struct pearl_scanout_report report = {};
            (void)pearl_display_scanout_begin(fActivePhys, fBackPhys, fBackPitch, &report);
            updateDisplayPeriod(report.period_us);
            fFlipGeneration = report.generation;
            scanoutFired(this, fScanoutTimer);
            return;
        }
        if (!fused) {
            for (unsigned layer = 0; layer < YUKINO_FB_LAYERS; ++layer) {
                YukinoSurface *surface = frame[layer];
                uintptr_t address = surface != NULL ? surface->kernelAddress() : 0;
                if (address != 0 && surface->allocSize != 0) {
                    FlushPoC_DcacheRegion((vm_offset_t)address, surface->allocSize);
                }
            }
        }
        uintptr_t staging=(uintptr_t)fComposition->getBytesNoCopy();
        struct lk_framebuffer dst={staging,(uint64_t)fLogicalStride*fLogicalH,fLogicalW,fLogicalH,fLogicalStride,LK_PIXEL_XRGB8888};
        /* Compose against black, never the previous scanout. Removed/moving
         * layers must not leave stale pixels, and blending must not read WC RAM.
         * The cached default surface remains an independent input here. */
        if(!fused){
        memset((void *)staging,0,dst.size);
        for(uint32_t layer=0;layer<YUKINO_FB_LAYERS;++layer){
            uint32_t id=get32(rec,0x54+4*layer);
            if(!(mask&(1U<<layer)) || !id)continue;
            YukinoSurface *surface=frame[layer];
            if(!surface)continue;
            uintptr_t address=surface->kernelAddress();
            enum lk_pixel_format format=surface->pixelFormat==0x42475241 ? LK_PIXEL_ARGB8888:
                surface->pixelFormat==0x52474241 ? LK_PIXEL_ABGR8888:(enum lk_pixel_format)0;
            /* GPU composition (mali-metal=1) hands backboardd's framebuffer over as
             * Apple's two-plane 10-bit 'b3a8'. Plane 0 is the colour; a whole-screen
             * layer is converted straight into the canvas (it is opaque). */
            if(address && surface->pixelFormat==YUKINO_FB_FORMAT_B3A8 && surface->planeCount==2 &&
               surface->width==fLogicalW && surface->height==fLogicalH){
                const struct yukino_surface_plane *p0=&surface->planes[0];
                uint32_t row=p0->bytesPerRow ? p0->bytesPerRow:surface->bytesPerRow;
                uint64_t start=(uint64_t)surface->offset+p0->offset;
                int ok=start<surface->allocSize ? lk_fb_convert_xr10(&dst,address+start,
                    surface->allocSize-start,row,surface->width,surface->height):-1;
                if(ok>0)changed=1;
                if(fB3a8Frames++<3 || ok<0)
                    IOLog("YUKINO FB: b3a8 layer %u %ux%u row %u offset %llu -> %d\n",layer,
                        surface->width,surface->height,row,(unsigned long long)start,ok);
                continue;
            }
            if(address && format && surface->bytesPerElement==4 && surface->elementWidth==1 &&
               surface->elementHeight==1 && !surface->planeCount && surface->offset<surface->allocSize){
                struct lk_framebuffer src={address+surface->offset,surface->allocSize-surface->offset,
                    surface->width,surface->height,surface->bytesPerRow,format};
                const uint8_t *a=rec+0x64+16*layer,*b=rec+0xc4+16*layer;
                int sx=(int32_t)get32(a,0),sy=(int32_t)get32(a,4),dx=(int32_t)get32(b,0),dy=(int32_t)get32(b,4);
                int sw=(int32_t)get32(a,8),sh=(int32_t)get32(a,12);
                int width=(int32_t)get32(b,8),height=(int32_t)get32(b,12);
                if(sw<=0 || sh<=0){sw=(int)surface->width;sh=(int)surface->height;}
                if(width<=0 || height<=0){width=(int)surface->width;height=(int)surface->height;}
                int copied=lk_fb_blit_scaled(&dst,&src,sx,sy,sw,sh,dx,dy,width,height,changed);
                if(copied>0)changed=1;
            }
        }
        }
        uint64_t composed=mach_absolute_time();
        uintptr_t output=staging;uint32_t outputStride=fLogicalStride;
        /* Aspect-fill: keep the ratio, fill the panel, crop the oversized
         * edges. HID applies this same viewport in the inverse direction. */
        if(fused){
            output=(uintptr_t)fScaled->getBytesNoCopy();outputStride=fRowBytes;
        }else if(fScaled){
            output=(uintptr_t)fScaled->getBytesNoCopy();outputStride=fRowBytes;
            struct lk_framebuffer scaled={output,(uint64_t)fRowBytes*fHeight,fWidth,fHeight,fRowBytes,LK_PIXEL_XRGB8888};
            if(lk_fb_blit_scaled(&scaled,&dst,0,0,fLogicalW,fLogicalH,
                    fViewport.x,fViewport.y,fViewport.width,fViewport.height,0)<0){
                fPrepared = {};
                IOLockLock(fLock);fDirty=true;fContentDirty=true;IOLockUnlock(fLock);return;
            }
        }
        uint64_t scaledAt=mach_absolute_time();
        ScanoutFrame next={output,outputStride,get32(rec,0x50),begin,composed,scaledAt};
        if (fScanoutTimer) {
            if (!fPageFlipProbed) {
                fPageFlipProbed = true;
                int prepared = pearl_display_prepare(fPhys);
                IOLog("YUKINO FB: display prepare result=%d\n", prepared);
                struct pearl_display_scanout probe;
                int probeOK = pearl_display_scanout_query(fPhys,&probe);
                IOLog("YUKINO FB: scanout query ok=%d layers=%x\n",
                    probeOK,probeOK==0?probe.layers:0);
                if (fPageFlipCandidate && fBackPixels)
                    fPageFlip = flipReady();
            }
            if (fPageFlip) {
                if (fFlipPending) {
                    if (copyToSpare(next)) return;
                    IOLockLock(fLock);fDirty=true;fContentDirty=true;IOLockUnlock(fLock);return;
                }
                if (prepareFlip(next)) {
                    scanoutFired(this,fScanoutTimer);
                    return;
                }
                fPageFlip = false;
                IOLog("YUKINO FB: refused undersized/owned scanout back buffer\n");
            }
            {
                if (fPrepared.id && fPrepared.id != next.id) complete(fPrepared.id);
                if (!fPrepared.pixels)
                    fScanoutDeadline = scaledAt + fVblankWaitLimit;
                fPrepared = next;
                scanoutFired(this,fScanoutTimer);
            }
        } else {
            copyToScanout(next,false);
        }
}

void AppleCLCD::presentFired(OSObject *owner, __unused PearlPresentEventSource *sender)
{
    static_cast<AppleCLCD *>(owner)->pumpPending();
}

void
AppleCLCD::pumpPending(void)
{
    uint64_t count = __atomic_load_n(&fVsyncCount, __ATOMIC_ACQUIRE);
    bool vsyncTick = (count != fLastPumpVsync);
    IOLockLock(fLock);
    if (fPowerOff) {
        if (fDirty) {
            uint32_t consumed;
            memcpy(&consumed, fPending + 0x50, 4);
            if (consumed > fCompleted) {
                fCompleted = consumed;
                IOLockWakeup(fLock, &fCompleted, false);
            }
        }
        uint32_t step = fFadeStep;
        if (vsyncTick && step <= 6 && !scanoutBusy())
            fFadeStep = step + 1;
        IOLockUnlock(fLock);
        if (vsyncTick) fLastPumpVsync = count;
        if (scanoutBusy()) {
            if (fScanoutTimer) scanoutFired(this, fScanoutTimer);
            return;
        }
        if (fScanoutTimer) fScanoutTimer->cancelTimeout();
        uint32_t cancelled = fPrepared.id;
        fPrepared = {};
        fLastActive = 0;
        complete(cancelled);
        if (vsyncTick && step <= 6) {
            if (screenCaptureLock) IOLockLock(screenCaptureLock);
            __atomic_fetch_add(&screenCaptureEpoch, 1, __ATOMIC_ACQ_REL);
            for (uint32_t y = 0; y < fHeight; y++) {
                volatile uint32_t *row = (volatile uint32_t *)(fPixels + (uint64_t)y * fRowBytes);
                for (uint32_t x = 0; x < fWidth; x++)
                    row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
            }
            __atomic_fetch_add(&screenCaptureEpoch, 1, __ATOMIC_RELEASE);
            if (screenCaptureLock) IOLockUnlock(screenCaptureLock);
            (void)yukino_console_present();
        }
        return;
    }
    if (fScanoutQuarantined && fDirty) {
        uint32_t consumed = get32(fPending, 0x50);
        if (consumed > fCompleted) {
            fCompleted = consumed;
            IOLockWakeup(fLock, &fCompleted, false);
        }
        fDirty = false;
    }
    uint8_t rec[YUKINO_FB_SWAP_REC_SIZE];
    YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> frame;
    bool redraw = fContentDirty;
    bool allowRate = !redraw || (fFlushTicks == 1 && (fPageFlip || vsyncTick)) ||
        (fFlushTicks > 1 && vsyncTick && (count % fFlushTicks) == 0);
    bool flush = fDirty && (!scanoutBusy() || canStageSpare()) && allowRate;
    if (flush) {
        memcpy(rec, fPending, sizeof(rec));
        if (redraw) frame.snapshot(fPendingSurface);
        fDirty = false;
        fContentDirty = false;
    }
    IOLockUnlock(fLock);
    if (vsyncTick) fLastPumpVsync = count;
    if (flush) {
        if (redraw) {
            present(rec, frame);
        } else if (fPrepared.pixels) {
            fPrepared.id = get32(rec, 0x50);
        } else {
            complete(get32(rec, 0x50));
        }
    } else if (vsyncTick && !scanoutBusy() && fConsolePaused && (fFlushTicks <= 1 || (count % fFlushTicks) == 0) && touchOverlay()) {
        (void)yukino_console_present();
    }
    if (vsyncTick && !scanoutBusy() && fTouchDebug && (count % 6) == 0 && touchOverlay())
        (void)yukino_console_present();
}

bool AppleCLCD::flipReady(void)
{
    struct pearl_display_scanout info;
    if (!fBackPixels || !fBackStorePhys || fBackPhys != fBackStorePhys ||
        fBackPitch < (uint64_t)fWidth*4 ||
        fBackBytes < (uint64_t)fBackPitch*fHeight ||
        fActiveBytes < (uint64_t)fRowBytes*fHeight) return false;
    if (pearl_display_scanout_query(fPhys,&info)!=0) {
        IOLog("YUKINO FB: page flip unavailable: OVL does not reference %llx\n",
            (unsigned long long)fPhys);
        return false;
    }
    fActivePhys=fPhys;
    fActivePitch=fRowBytes;
    IOLog("YUKINO FB: hardware page flip on ovl=%llx layers=%x addr=%08x pitch=%u back=%llx/%u\n",
        (unsigned long long)info.ovl_base,info.layers,info.addr,info.pitch,
        (unsigned long long)fBackPhys,fBackPitch);
    if (fGceStore && fGceStorePhys && fGceStoreSize >= 256) {
        int gceOk = pearl_display_gce_init(fGceStore, fGceStorePhys, (uint32_t)fGceStoreSize,
            fGcePgdStore, fGcePgdStorePhys, (uint32_t)fGcePgdStoreSize);
        IOLog("YUKINO FB: GCE-D CMDQ init result=%d buf=%llx pgd=%llx\n",
            gceOk, (unsigned long long)fGceStorePhys, (unsigned long long)fGcePgdStorePhys);
    }
    return true;
}

bool AppleCLCD::scanoutBusy(void) const
{
    return fFlipPending || fScanoutRecovering || fScanoutQuarantined;
}

bool AppleCLCD::canStageSpare(void) const
{
    return fPageFlip && fFlipPending && !fScanoutRecovering && !fScanoutQuarantined &&
        !fSpareReady && fSparePixels != 0 && fSparePhys != 0;
}

bool AppleCLCD::copyToBack(const ScanoutFrame &frame)
{
    const uint64_t row = (uint64_t)fWidth * 4;
    const uint64_t needed = fHeight ? (uint64_t)(fHeight - 1) * fBackPitch + row : 0;
    if (scanoutBusy() || !fBackPixels || !frame.pixels || !fHeight ||
        fBackPhys == fActivePhys ||
        !isScanoutPhys(fBackPhys) ||
        fBackPitch < row || frame.stride < row || needed > fBackBytes) return false;
    yukino_console_set_graphics(1);
    uint64_t copyStart=mach_absolute_time();
    /* The confirmed front remains the screenshot source. No capture pointer
     * or client completion is published while filling this inactive buffer. */
    for(uint32_t y=0;y<fHeight;++y)
        memcpy((void *)(fBackPixels+(uint64_t)y*fBackPitch),
            (void *)(frame.pixels+(uint64_t)y*frame.stride),fWidth*4);
    uint64_t copied=mach_absolute_time();
    ++fCpuFrames;
    fComposeTicks+=frame.composed-frame.begin;
    fScaleTicks+=frame.scaled-frame.composed;
    fCopyTicks+=copied-copyStart;
    uint64_t work=frame.scaled-frame.begin+copied-copyStart;
    if(work>fMaxFrameTicks)fMaxFrameTicks=work;
    return true;
}

bool AppleCLCD::copyToSpare(const ScanoutFrame &frame)
{
    const uint64_t row = (uint64_t)fWidth * 4;
    const uint64_t needed = fHeight ? (uint64_t)(fHeight - 1) * fSparePitch + row : 0;
    if (!canStageSpare() || !frame.pixels || !fHeight ||
        fSparePhys == fActivePhys || fSparePhys == fBackPhys ||
        !isScanoutPhys(fSparePhys) ||
        fSparePitch < row || frame.stride < row || needed > fSpareBytes) return false;
    yukino_console_set_graphics(1);
    uint64_t copyStart=mach_absolute_time();
    for(uint32_t y=0;y<fHeight;++y)
        memcpy((void *)(fSparePixels+(uint64_t)y*fSparePitch),
            (void *)(frame.pixels+(uint64_t)y*frame.stride),fWidth*4);
    uint64_t copied=mach_absolute_time();
    ++fCpuFrames;
    fComposeTicks+=frame.composed-frame.begin;
    fScaleTicks+=frame.scaled-frame.composed;
    fCopyTicks+=copied-copyStart;
    uint64_t work=frame.scaled-frame.begin+copied-copyStart;
    if(work>fMaxFrameTicks)fMaxFrameTicks=work;
    fSpareReady = true;
    complete(frame.id);
    return true;
}

bool AppleCLCD::prepareFlip(const ScanoutFrame &frame)
{
    if (!copyToBack(frame)) return false;
    fPrepared = frame;
    fPrepared.id = 0;
    fFlipPending = true;
    fFlipId = 0;
    /* Preserve SwapWait's consumed-input completion: the user's surface has
     * been copied into private, immutable storage. Scanout retirement has a
     * separate generation and does not grant reuse of that back buffer yet. */
    complete(frame.id);
    struct pearl_scanout_report report = {};
    (void)pearl_display_scanout_begin(fActivePhys,fBackPhys,fBackPitch,&report);
    updateDisplayPeriod(report.period_us);
    fFlipGeneration = report.generation;
    return true;
}

void AppleCLCD::recoverScanout(const struct pearl_scanout_report &report)
{
    /* Called only after restoration has itself seen a fresh post-write EOF. */
    fPixels = fScanout ? fScanout->kernelAddress() : 0;
    fActivePhys = fPhys; fActivePitch = fRowBytes;
    fActiveBytes = (uint64_t)fRowBytes * fHeight;
    fBackPixels = fBack ? fBack->kernelAddress() : 0;
    fBackPhys = (uintptr_t)fBackStorePhys; fBackPitch = fRowBytes;
    fBackBytes = fBackStoreSize;
    fSparePixels = fSpare ? fSpare->kernelAddress() : 0;
    fSparePhys = (uintptr_t)fSpareStorePhys; fSparePitch = fRowBytes;
    fSpareBytes = fSpareStoreSize;
    fCoolPixels = fCool ? fCool->kernelAddress() : 0;
    fCoolPhys = (uintptr_t)fCoolStorePhys; fCoolPitch = fRowBytes;
    fCoolBytes = fCoolStoreSize;
    fSpareReady = false;
    if (screenCaptureLock) {
        IOLockLock(screenCaptureLock);
        screenCapturePixels = fPixels;
        IOLockUnlock(screenCaptureLock);
    }
    uint32_t cancelled = fFlipId ? fFlipId : fPrepared.id;
    fFlipId = 0; fFlipPending = false; fScanoutRecovering = false;
    /* retireFlip temporarily disables fPageFlip while a health-triggered
     * restore owns both buffers. After the restore is confirmed, rearm from
     * the retained capability, not that temporary enable state. Otherwise
     * one underflow permanently falls back to copying into the live front. */
    fPageFlip = fPageFlipCandidate &&
        (report.error == PEARL_SCANOUT_ERROR_CANCELLED ||
         report.error == PEARL_SCANOUT_ERROR_TIMEOUT);
    fPageFlipCandidate = fPageFlip;
    fPrepared = {}; fLastActive = 0;
    ++fFlipRecoveries;
    complete(cancelled);
    IOLockLock(fLock);fDirty=true;fContentDirty=true;IOLockUnlock(fLock);
    IOLog("YUKINO FB: inherited scanout restored; error=%u page flip eligible=%u\n",
          report.error,fPageFlip);
}

void AppleCLCD::retireFlip(const struct pearl_scanout_report &report)
{
    const bool confirmed = report.observed_active
        ? report.observed_event == report.submitted_event && report.observed_ns > report.submitted_ns
        : report.observed_event > report.submitted_event && report.observed_ns >= report.submitted_ns;
    if (!fFlipPending || report.generation != fFlipGeneration ||
        report.phase != PEARL_SCANOUT_RETIRED || report.from != fActivePhys ||
        report.to != fBackPhys || !report.submitted_event || report.touched ||
        report.retired_ns < report.observed_ns || !confirmed) {
        fScanoutQuarantined = true; fPageFlip = false; fSpareReady = false;
        complete(fFlipId);fFlipId=0;fFlipPending=false;fPrepared={};
        IOLog("YUKINO FB: invalid EOF retirement; scanout buffers retained\n");
        return;
    }
    uint64_t eofNow = mach_absolute_time();
    uint64_t prevEof = __atomic_load_n(&fLastEofMach, __ATOMIC_ACQUIRE);
    uint64_t nomPeriod = __atomic_load_n(&fVsyncInterval, __ATOMIC_ACQUIRE);
    if (prevEof && nomPeriod && eofNow > prevEof) {
        uint64_t delta = eofNow - prevEof;
        uint64_t tol = nomPeriod >> 4; /* +-6.25% single-frame window */
        if (delta + tol >= nomPeriod && delta <= nomPeriod + tol) {
            uint64_t prevMeas = __atomic_load_n(&fMeasuredPeriodTicks, __ATOMIC_ACQUIRE);
            uint64_t nextMeas = prevMeas ? ((prevMeas * 7 + delta) >> 3) : delta;
            __atomic_store_n(&fMeasuredPeriodTicks, nextMeas, __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&fLastEofMach, eofNow, __ATOMIC_RELEASE);
    int health = pearl_display_scanout_health();
    if (health == 0) {
        fConsecutiveUnderflows = 0;
    } else if (health < 0 || ++fConsecutiveUnderflows >= 3) {
        fConsecutiveUnderflows = 0;
        fPageFlip = false; fScanoutRecovering = true; fSpareReady = false;
        struct pearl_scanout_report restored = {};
        int result = pearl_display_scanout_restore(&restored);
        if (result == PEARL_SCANOUT_RECOVERED) recoverScanout(restored);
        else if (result < 0) {
            fScanoutQuarantined=true;fScanoutRecovering=false;
            complete(fFlipId);fFlipId=0;fFlipPending=false;fPrepared={};
        }
        IOLog("YUKINO FB: OVL health failure; asynchronous restore result=%d\n",result);
        return;
    }
    /* Publish ownership and the screenshot together after active scanout or
     * the next EOF confirms the flip and both plane descriptors verify.
     * Park the just-retired front in fCool for at least one full extra frame
     * so continuous scrolling CPU blits never race OVL's VBlank->SOF latch
     * on Row 0 (top-left status bar). */
    if (screenCaptureLock) IOLockLock(screenCaptureLock);
    uintptr_t retiredPx=fPixels;fPixels=fBackPixels;
    uintptr_t retiredPh=fActivePhys;fActivePhys=fBackPhys;
    uint32_t retiredPi=fActivePitch;fActivePitch=fBackPitch;
    uint64_t retiredBy=fActiveBytes;fActiveBytes=fBackBytes;
    if (fCoolPixels && fCoolPhys && fCoolPhys != fActivePhys && fCoolPhys != retiredPh &&
        fCoolPhys != fSparePhys) {
        fBackPixels=fCoolPixels;fCoolPixels=retiredPx;
        fBackPhys=fCoolPhys;fCoolPhys=retiredPh;
        fBackPitch=fCoolPitch;fCoolPitch=retiredPi;
        fBackBytes=fCoolBytes;fCoolBytes=retiredBy;
    } else {
        fBackPixels=retiredPx;
        fBackPhys=retiredPh;
        fBackPitch=retiredPi;
        fBackBytes=retiredBy;
    }
    if (screenCaptureLock) {
        screenCapturePixels=fPixels;
        IOLockUnlock(screenCaptureLock);
    }
    uint32_t id=fFlipId;
    fFlipId=0;fFlipPending=false;fPrepared={};
    ++fFlips;++fFrames;
    fFlipPendingNs+=report.submitted_ns-report.started_ns;
    fFlipConfirmNs+=report.retired_ns-report.submitted_ns;
    uint64_t waited=report.retired_ns-report.started_ns;
    if (waited>fMaxFlipWaitNs) fMaxFlipWaitNs=waited;
    complete(id);
    if(!fConsolePaused){fConsolePaused=true;IOLog("YukinoXNU: first iOS display frame confirmed by %s\n",
        report.observed_active ? "active scanout" : "new EOF");}
    if (fFrames == 1 || fFrames % 120 == 0) {
        uint64_t composeNs,scaleNs,copyNs,maxNs;
        absolutetime_to_nanoseconds(fComposeTicks/fCpuFrames,&composeNs);
        absolutetime_to_nanoseconds(fScaleTicks/fCpuFrames,&scaleNs);
        absolutetime_to_nanoseconds(fCopyTicks/fCpuFrames,&copyNs);
        absolutetime_to_nanoseconds(fMaxFrameTicks,&maxNs);
        IOLog("YUKINO FB: frames=%llu cpu-frames=%llu compose-us=%llu scale-us=%llu copy-us=%llu work-max-us=%llu\n",
            fFrames,fCpuFrames,composeNs/1000,scaleNs/1000,copyNs/1000,maxNs/1000);
        IOLog("YUKINO FB: page flips=%llu refused=%llu recoveries=%llu pending-us=%llu confirm-us=%llu wait-max-us=%llu gen=%llu eof=%llu/%llu\n",
            fFlips,fFlipFails,fFlipRecoveries,fFlipPendingNs/fFlips/1000,
            fFlipConfirmNs/fFlips/1000,fMaxFlipWaitNs/1000,fFlipGeneration,
            report.submitted_event,report.observed_event);
    }
    /* Launch a pre-staged triple-buffer frame immediately for the next EOF
     * without waiting for another CPU compose/copy cycle. */
    if (fSpareReady && fPageFlip && !fScanoutRecovering && !fScanoutQuarantined) {
        bool off = false;
        IOLockLock(fLock); off = fPowerOff; IOLockUnlock(fLock);
        if (!off) {
            uintptr_t spPx=fBackPixels;fBackPixels=fSparePixels;fSparePixels=spPx;
            uintptr_t spPh=fBackPhys;fBackPhys=fSparePhys;fSparePhys=spPh;
            uint32_t spPi=fBackPitch;fBackPitch=fSparePitch;fSparePitch=spPi;
            uint64_t spBy=fBackBytes;fBackBytes=fSpareBytes;fSpareBytes=spBy;
            fSpareReady=false;
            fFlipPending=true;
            fFlipId=0;
            struct pearl_scanout_report nextReport = {};
            (void)pearl_display_scanout_begin(fActivePhys,fBackPhys,fBackPitch,&nextReport);
            updateDisplayPeriod(nextReport.period_us);
            fFlipGeneration=nextReport.generation;
            scheduleScanoutPoll(fScanoutTimer);
        } else {
            fSpareReady=false;
        }
    } else if (fPageFlip && !fScanoutRecovering && !fScanoutQuarantined &&
        fSpare && fSparePixels && fSparePhys &&
        fSparePhys != fActivePhys && fSparePhys != fBackPhys) {
        /* Rotate the just-retired front buffer (now in fBack) into fSpare for
         * a full extra frame of cool-down so CPU row-0 blits never race OVL's
         * VBlank->SOF address latch on the top-left status bar. */
        uintptr_t spPx=fBackPixels;fBackPixels=fSparePixels;fSparePixels=spPx;
        uintptr_t spPh=fBackPhys;fBackPhys=fSparePhys;fSparePhys=spPh;
        uint32_t spPi=fBackPitch;fBackPitch=fSparePitch;fSparePitch=spPi;
        uint64_t spBy=fBackBytes;fBackBytes=fSpareBytes;fSpareBytes=spBy;
    }
    /* A swap received while all buffers were busy can now be staged or flipped. */
    if (fPresentEvent) fPresentEvent->signal();
}

void AppleCLCD::scanoutFired(OSObject *owner, IOTimerEventSource *sender)
{
    AppleCLCD *fb=(AppleCLCD *)owner;
    if (fb->fScanoutQuarantined ||
        (!fb->fPrepared.pixels && !fb->fFlipPending && !fb->fScanoutRecovering)) return;
    IOLockLock(fb->fLock);bool off=fb->fPowerOff;IOLockUnlock(fb->fLock);

    if (fb->fFlipPending || fb->fScanoutRecovering) {
        struct pearl_scanout_report report = {};
        int result;
        if (off) {
            result=pearl_display_scanout_cancel(&report);
        } else result=pearl_display_scanout_poll(&report);
        if (result == PEARL_SCANOUT_WAITING) {
            fb->scheduleScanoutPoll(sender);
            return;
        }
        if (result == PEARL_SCANOUT_PRESENTED) {
            fb->retireFlip(report);
            if (fb->fScanoutRecovering)
                sender->wakeAtTime(mach_absolute_time()+fb->fVblankPollInterval);
            return;
        }
        if (result == PEARL_SCANOUT_RECOVERED && report.phase == PEARL_SCANOUT_RESTORED) {
            fb->recoverScanout(report);
            return;
        }
        ++fb->fFlipFails;
        const bool retry = result == PEARL_SCANOUT_REFUSED && !report.touched;
        if (!retry) {
            fb->fPageFlip=false;fb->fPageFlipCandidate=false;
        }
        fb->fFlipPending=false;fb->fScanoutRecovering=false;fb->fSpareReady=false;
        fb->fLastEofMach=0;
        if (!retry) {
            fb->fScanoutQuarantined=true;
            fb->complete(fb->fFlipId);fb->fFlipId=0;fb->fPrepared={};
            IOLog("YUKINO FB: scanout confirmation/restore failed; buffers pinned, CPU writes stopped error=%u\n",report.error);
            return;
        }
        fb->complete(fb->fFlipId);
        fb->fFlipId=0;fb->fPrepared={};fb->fLastActive=0;
        IOLog("YUKINO FB: scanout refused before address writes; retrying page flip next frame error=%u\n",report.error);
        return;
    }
    if (!fb->fPrepared.pixels) return;
    if (off) {
        fb->complete(fb->fPrepared.id);fb->fPrepared={};fb->fLastActive=0;
        return;
    }
    uint64_t sampleStart=mach_absolute_time();
    int blank=pearl_display_scanout_blank();
    uint64_t now=mach_absolute_time();
    if (blank == 0) fb->fLastActive=sampleStart;
    bool early=blank>0 && fb->fLastActive && now-fb->fLastActive<=fb->fVblankEdgeWindow;
    if (!early && blank>=0 && now<fb->fScanoutDeadline) {
        sender->wakeAtTime(now+fb->fVblankPollInterval);
        return;
    }
    ScanoutFrame frame=fb->fPrepared;
    fb->fPrepared={};fb->fLastActive=0;
    if (!early) {
        fb->complete(frame.id);++fb->fVblankDrops;
        return;
    }
    fb->copyToScanout(frame,true);
}

void AppleCLCD::copyToScanout(const ScanoutFrame &frame, bool atVblank)
{
        uint64_t row=(uint64_t)fWidth*4;
        uint64_t needed=fHeight ? (uint64_t)(fHeight-1)*fActivePitch+row:0;
        if(scanoutBusy() || !fPixels || !frame.pixels || !fHeight ||
           fActivePitch<row || frame.stride<row || needed>fActiveBytes){
            complete(frame.id);return;
        }
        /* Only wide row copies touch the uncached live scanout. */
        yukino_console_set_graphics(1);
        uint64_t copyStart=mach_absolute_time();
        if(screenCaptureLock)IOLockLock(screenCaptureLock);
        __atomic_fetch_add(&screenCaptureEpoch,1,__ATOMIC_ACQ_REL);
        for(uint32_t y=0;y<fHeight;++y){
            /* The right OVL layer reads fPixels+540*4 (query: src=fe14f870,
             * pitch=4352), so the full-width frame is already visible to both
             * pipes. The inherited 540-wide right buffer at 0xfeb89000 is not
             * part of this scanout; writing a full-width row into it overruns
             * its allocation and doubles the copy time. */
            memcpy((void *)(fPixels+(uint64_t)y*fActivePitch),
                (void *)(frame.pixels+(uint64_t)y*frame.stride),fWidth*4);
        }
        uint64_t copied=mach_absolute_time();
        ++fFrames;
        ++fCpuFrames;
        fComposeTicks+=frame.composed-frame.begin;
        fScaleTicks+=frame.scaled-frame.composed;
        fCopyTicks+=copied-copyStart;
        uint64_t work=frame.scaled-frame.begin+copied-copyStart;
        if(work>fMaxFrameTicks)fMaxFrameTicks=work;
        touchOverlay();
        __atomic_fetch_add(&screenCaptureEpoch,1,__ATOMIC_RELEASE);
        if(screenCaptureLock)IOLockUnlock(screenCaptureLock);
        int panelError=yukino_console_present();
        if (fScanoutTimer) {
            if (atVblank) {
                ++fVblankCopies;
                if (pearl_display_scanout_blank()!=1) ++fVblankOverruns;
            } else {
                ++fVblankFallbacks;
            }
            uint64_t waited=copyStart-frame.scaled;
            if (waited>fMaxVblankWait) fMaxVblankWait=waited;
        }
        if(fFrames==1 || (fFrames%120)==0){
            uint64_t composeNs,scaleNs,copyNs,maxNs;
            absolutetime_to_nanoseconds(fComposeTicks/fCpuFrames,&composeNs);
            absolutetime_to_nanoseconds(fScaleTicks/fCpuFrames,&scaleNs);
            absolutetime_to_nanoseconds(fCopyTicks/fCpuFrames,&copyNs);
            absolutetime_to_nanoseconds(fMaxFrameTicks,&maxNs);
            IOLog("YUKINO FB: frames=%llu compose-us=%llu scale-us=%llu copy-us=%llu max-us=%llu\n",
                fFrames,composeNs/1000,scaleNs/1000,copyNs/1000,maxNs/1000);
            if (fScanoutTimer) {
                uint64_t maxWaitNs;
                absolutetime_to_nanoseconds(fMaxVblankWait,&maxWaitNs);
                IOLog("YUKINO FB: vblank copies=%llu fallback=%llu drops=%llu overrun-or-unknown=%llu wait-max-us=%llu\n",
                    fVblankCopies,fVblankFallbacks,fVblankDrops,fVblankOverruns,maxWaitNs/1000);
            }
        }
        if(panelError){
            IOLockLock(fLock);fDirty=true;fContentDirty=true;IOLockUnlock(fLock);return;
        }
        if(!fConsolePaused){fConsolePaused=true;IOLog("YukinoXNU: first iOS display frame presented\n");}
        /* Consuming a fully clipped/empty transaction still completes its
         * fence. Visibility is independent of resource lifetime/completion. */
        complete(frame.id);
}

/* Debug-only, native framebuffer workloop owns these writes. No MMIO, HID
 * lock or SPI transaction runs here. Reuse XNU's existing 8x16 vc font.
 * Redraw after compositing so the evidence survives the Hello screen. */
/* Kernel console panel: the newest log lines under the diagnostic HUD, drawn
 * with the native 1x 8x16 font so a failing driver is readable straight off
 * the panel instead of a TWRP/ramoops round trip.  Repainted only when the
 * text actually changes. */
extern "C" unsigned pearl_console_tail(char *, unsigned, unsigned);

/* Off by default: the console panel is a debugging aid, and writing many
 * rows of framebuffer memory from the composition workloop is exactly the
 * kind of extra traffic that has to be opt-in.  Enable with
 * yukino-console-hud=1 once the base system is known good. */
static bool consoleHudEnabled(void)
{
    static int enabled=-1;
    if(enabled<0){
        int value=0;
        PE_parse_boot_argn("yukino-console-hud",&value,sizeof(value));
        enabled=value;
    }
    return enabled==1;
}

static void drawConsolePanel(volatile uint32_t *pixels, uint32_t rowBytes,
                             uint32_t width, uint32_t height, unsigned y0)
{
    static char buf[8192];
    static uint32_t lastHash;
    const char *lines[24];
    unsigned count=0,totalLines=0,i,skip=0,seen=0,n;
    uint32_t hash=2166136261U;

    if(!consoleHudEnabled())return;
    if(width<64 || height<320 || y0+16>=height)return;
    n=pearl_console_tail(buf,sizeof(buf),sizeof(buf)-1);
    if(!n)return;
    for(i=0;i<n;++i)hash=(hash^(unsigned char)buf[i])*16777619U;
    if(hash==lastHash)return;
    lastHash=hash;

    for(i=0;i<n;++i)if(buf[i]=='\n')totalLines++;
    if(buf[n-1]!='\n')totalLines++;

    unsigned maxRows=(height-y0-8)/16;
    if(maxRows>24)maxRows=24;
    if(maxRows<2)return;
    if(totalLines>maxRows)skip=totalLines-maxRows;

    for(i=0;i<n && count<maxRows;++i){
        if(i==0 || buf[i-1]=='\n'){
            if(seen++>=skip)lines[count++]=&buf[i];
        }
    }

    unsigned columns=(width-16)/8;
    for(unsigned row=0;row<count;++row){
        const char *s=lines[row];
        unsigned len=0;
        while(s[len] && s[len]!='\n' && s[len]!='\r')len++;
        if(len>columns)len=columns;
        for(unsigned gy=0;gy<16;++gy){
            volatile uint32_t *r=(volatile uint32_t *)(pixels+
                (uint64_t)(y0+row*16+gy)*rowBytes);
            for(unsigned x=0;x<width;++x)r[x]=0xff000000U;
            for(unsigned col=0;col<len;++col){
                unsigned ch=(unsigned char)s[col];
                if(ch<32 || ch>126)ch=32;
                unsigned bits=iso_font[ch*16+gy];
                for(unsigned gx=0;gx<8;++gx)
                    if(bits&(1U<<gx))r[8+col*8+gx]=0xffffffffU;
            }
        }
    }
}

static bool crashHudEnabled(void)
{
    static int enabled=-1;
    if(enabled<0){
        int value=0;
        PE_parse_boot_argn("yukino-crash-hud",&value,sizeof(value));
        enabled=value;
    }
    return enabled==1;
}

bool AppleCLCD::touchOverlay(void)
{
    bool overlay=false;
    if(crashHudEnabled() && uiCrashLock && fWidth>=64 && fHeight>=160){
        char lines[4][112];unsigned count;
        IOLockLock(uiCrashLock);count=uiCrashCount;
        if(count)memcpy(lines,uiCrashText,sizeof(lines));IOLockUnlock(uiCrashLock);
        if(count){
            unsigned columns=(fWidth-32)/16;
            for(unsigned line=0;line<4;++line){
                size_t length=strlen(lines[line]);
                for(unsigned gy=0;gy<32;++gy){
                    volatile uint32_t *row=(volatile uint32_t *)(fPixels+(uint64_t)(fHeight-160+line*32+gy)*fRowBytes);
                    for(unsigned col=0;col<columns;++col){
                        unsigned ch=col<length ? (unsigned char)lines[line][col]:' ';
                        unsigned bits=iso_font[ch*16+gy/2];
                        for(unsigned gx=0;gx<16;++gx)row[16+col*16+gx]=(bits&(1U<<(gx/2))) ? 0x00ffffff:0;
                    }
                }
            }
            overlay=true;
        }
    }
    if(overlay || fWidth<64 || fHeight<96)return overlay;
    if(!fTouchDebug){
        drawConsolePanel((volatile uint32_t *)fPixels,fRowBytes,fWidth,fHeight,16);
        return false;
    }
    char text[4][128]={{0}};
    bool power=false,touch=false;unsigned lineCount=2;
    if(uiCrashLock){
        IOLockLock(uiCrashLock);
        power=powerText[0][0]!=0 || powerText[2][0]!=0;
        touch=touchText[0][0]!=0;
        if(touch){
            lineCount=touchText[1][0] ? 2:1;
            for(unsigned i=0;i<lineCount;++i)strlcpy(text[i],touchText[i],sizeof(text[i]));
            if(powerText[2][0] && lineCount<3){
                strlcpy(text[2],powerText[2],sizeof(text[2]));
                lineCount=3;
            }
            if(powerText[3][0] && lineCount<4){
                strlcpy(text[3],powerText[3],sizeof(text[3]));
                lineCount=4;
            }
        }else if(power){
            lineCount=powerText[2][0] ? 3:2;
            /* The console line is the widest and least critical row; only
             * give it space on tall panels so the first three never clip. */
            if(powerText[3][0] && fHeight>=160){
                lineCount=4;
            }
            for(unsigned i=0;i<lineCount;++i)strlcpy(text[i],powerText[i],sizeof(text[i]));
        }
        IOLockUnlock(uiCrashLock);
    }
    if(!power && !touch){
        if(!fTouchDebug){
            drawConsolePanel((volatile uint32_t *)fPixels,fRowBytes,fWidth,fHeight,16);
            return false;
        }
        struct lk_touch_diagnostics d;yukino_touch_diagnostics(&d);
        lk_u32 clients,events;yukino_hid_touch_diagnostics(&clients,&events);
        snprintf(text[0],sizeof(text[0]),"TOUCH ready=%d irq=%u poll=%u rx=%u ok=%u err=%u",d.ready,d.irq,d.polls,d.packets,d.frames,d.rejected);
        snprintf(text[1],sizeof(text[1]),"f=%02x p=%02x xy=%u,%u req=%u st=%d HID=%u/%u",d.flags,d.point,d.x,d.y,d.request,d.status,clients,events);
    }
    unsigned columns=(fWidth-32)/16;
    /* Bottom HUD above the home indicator, like corot's power line.  The
     * half-black backing keeps the UI visible while the text remains legible. */
    unsigned firstLine=fHeight > 32*lineCount+248 ? 200 : 0;
    for(unsigned line=0;line<lineCount;++line){
        size_t length=strlen(text[line]);
        for(unsigned gy=0;gy<32;++gy){
            volatile uint32_t *row=(volatile uint32_t *)(fPixels+(uint64_t)(firstLine+line*32+gy)*fRowBytes);
            for(unsigned gx=0;gx<fWidth;++gx)row[gx]=0xff000000U;
            for(unsigned col=0;col<columns;++col){
                unsigned ch=col<length ? (unsigned char)text[line][col]:' ';
                unsigned bits=iso_font[ch*16+gy/2];
                for(unsigned gx=0;gx<16;++gx)
                    if(bits&(1U<<(gx/2)))row[16+col*16+gx]=0xffffffffU;
            }
        }
    }
    /* Optional console log panel, anchored to the bottom of the panel. */
    drawConsolePanel((volatile uint32_t *)fPixels,fRowBytes,fWidth,fHeight,
                     fHeight>24*16+24 ? fHeight-24*16-8 : 16);
    return true;
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (type || !owningTask || !IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(fFB->fLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;
	IOLockLock(fFB->fLock);
	old = fPort;
	fPort = port;
	IOLockUnlock(fFB->fLock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	if (type >= YUKINO_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t yukino_fb_logged[2];     /* includes common selectors 72/78/79 */
static unsigned yukino_fb_unknown;

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
        if(!args || args->asyncWakePort || args->scalarInputCount>8 || args->scalarOutputCount>8 ||
           (args->scalarInputCount && !args->scalarInput) || (args->scalarOutputCount && !args->scalarOutput) ||
           args->structureInputSize>4096 || args->structureOutputSize>4096 || args->structureOutputDescriptor)
            return kIOReturnBadArgument;
        IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;
	bool structFilled = false;

	switch (selector) {
	case kYukinoFBGetLayerDefaultSurface:
		out[0] = yukino_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kYukinoFBSwapBegin:
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kYukinoFBSwapEnd: {
		uint8_t rec[YUKINO_FB_SWAP_REC_SIZE];
		if (args->structureInputDescriptor != NULL ||
		    !args->structureInput || args->structureInputSize != YUKINO_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		memcpy(rec, args->structureInput, sizeof(rec));
		ret=fFB->swap(rec);
		break;
	}
	case kYukinoFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kYukinoFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kYukinoFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kYukinoFBGetDotPitch:
		out[0] = fFB->fDpi;
		outCount = 1;
		break;
	case kYukinoFBGetDisplayArea:
		if (args->structureOutput != NULL && args->structureOutputSize >= 8) {
			uint32_t area[2] = { fFB->fLogicalW, fFB->fLogicalH };
			memcpy(args->structureOutput, area, sizeof(area));
			structFilled = true;
		} else {
			ret = kIOReturnBadArgument;
		}
		break;
	case kYukinoFBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < YUKINO_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("YUKINO FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kYukinoFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
            bool woke = false;
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
                woke = !off;
				fFB->fPowerOff = off;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;     /* on: redraw the latest frame */
                fFB->fContentDirty=true;
			}
			IOLockUnlock(fFB->fLock);
			IOLog("YUKINO FB: display %s\n", off ? "off" : "on");
            __atomic_store_n(&screenCaptureOff,(unsigned)off,__ATOMIC_RELEASE);
            pearl_backlight_power(!off);
            yukino_touch_display_power(!off);
            /* Discard stale OVL underflow status accumulated during sleep/wake
             * before the first post-wake hardware flip retires. */
            if (woke) (void)pearl_display_scanout_health();
		}
		break;
        case kYukinoFBSwapWait:
            if(args->scalarInputCount){
                uint64_t requested=args->scalarInput[0],deadline;
                clock_interval_to_deadline(500,kMillisecondScale,&deadline);
                IOLockLock(fFB->fLock);
                if(requested>fFB->fSwapID){IOLockUnlock(fFB->fLock);return kIOReturnBadArgument;}
                while(requested>fFB->fCompleted){
                    int result=IOLockSleepDeadline(fFB->fLock,&fFB->fCompleted,deadline,THREAD_INTERRUPTIBLE);
                    if(result!=THREAD_AWAKENED){IOLockUnlock(fFB->fLock);return kIOReturnTimeout;}
                }
                IOLockUnlock(fFB->fLock);
            }
            break;
        case kYukinoFBChangeFrameInfo:
            break;
        case kYukinoFBSupportedFrameInfo: {
            static uint32_t sfiLogs;
            if (__atomic_fetch_add(&sfiLogs, 1, __ATOMIC_RELAXED) < 8) {
                IOLog("YUKINO FB: SupportedFrameInfo in0=%#llx outSz=%u\n",
                    args->scalarInputCount >= 1 ? args->scalarInput[0] : 0ULL,
                    args->structureOutputSize);
            }
            if (args->scalarOutputCount >= 1) {
                out[0] = 0;
                outCount = 1;
            }
            break;
        }
        case kYukinoFBGetCurrentAbsoluteTime:
            if (args->scalarOutputCount < 1) {
                ret = kIOReturnBadArgument;
                break;
            }
            out[0] = mach_absolute_time();
            outCount = 1;
            break;
        case kYukinoFBGetBlock: {
            static uint32_t gbLogs;
            if (__atomic_fetch_add(&gbLogs, 1, __ATOMIC_RELAXED) < 12) {
                IOLog("YUKINO FB: GetBlock in0=%#llx in1=%#llx outSz=%u\n",
                    args->scalarInputCount >= 1 ? args->scalarInput[0] : 0ULL,
                    args->scalarInputCount >= 2 ? args->scalarInput[1] : 0ULL,
                    args->structureOutputSize);
            }
            if (args->structureOutput == NULL) {
                ret = kIOReturnBadArgument;
                break;
            }
            bzero(args->structureOutput, args->structureOutputSize);
            if (args->scalarInputCount >= 1 && args->scalarInput[0] == 0x40 &&
                args->structureOutputSize >= 12) {
                uint32_t ids[2] = { YUKINO_FB_COLOR_ID, YUKINO_FB_TIMING_ID };
                memcpy((uint8_t *)args->structureOutput + 4, ids, sizeof(ids));
            }
            structFilled = true;
            break;
        }
        default:
            ret=kIOReturnUnsupported;
            break;
	}

	if(args->scalarOutputCount<outCount)return kIOReturnNoSpace;
	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	args->scalarOutputCount=outCount;
	if (!structFilled && args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
    bool log=selector<128 ? !(__atomic_fetch_or(&yukino_fb_logged[selector/64],1ULL<<(selector%64),
        __ATOMIC_RELAXED)&(1ULL<<(selector%64))) : __atomic_fetch_add(&yukino_fb_unknown,1,__ATOMIC_RELAXED)<8;
	if (log) {
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("YUKINO FB: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}
#endif /* YUKINO */
