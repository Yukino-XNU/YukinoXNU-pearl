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
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, 0) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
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

/* Optional board service. Other devices retain their existing display path. */
extern "C" __attribute__((weak)) int pearl_backlight_start(void *) { return -1; }
extern "C" __attribute__((weak)) void pearl_backlight_power(int) {}
extern "C" __attribute__((weak)) int pearl_display_scanout_blank(void) { return -1; }
extern "C" __attribute__((weak)) int pearl_display_prepare(uint64_t) { return 0; }
extern "C" __attribute__((weak)) int pearl_display_scanout_query(uint64_t,
    struct pearl_display_scanout *) { return -1; }
extern "C" __attribute__((weak)) int pearl_display_scanout_begin(uint64_t, uint64_t, uint32_t,
    struct pearl_scanout_report *) { return PEARL_SCANOUT_REFUSED; }
extern "C" __attribute__((weak)) int pearl_display_scanout_poll(struct pearl_scanout_report *)
    { return PEARL_SCANOUT_REFUSED; }
extern "C" __attribute__((weak)) int pearl_display_scanout_restore(struct pearl_scanout_report *)
    { return PEARL_SCANOUT_UNSAFE; }
extern "C" __attribute__((weak)) int pearl_display_scanout_health(void) { return 0; }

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
#include <sys/proc.h>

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
	kYukinoFBNotifications           = 72,
};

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

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount, fNextVsync, fVsyncInterval;
    IOTimerEventSource *fScanoutTimer;
    struct ScanoutFrame {
        uintptr_t pixels;
        uint32_t stride, id;
        uint64_t begin, composed, scaled;
    } fPrepared;
    uint64_t fLastActive, fScanoutDeadline;
    uint64_t fVblankEdgeWindow, fVblankWaitLimit, fVblankPollInterval;
    uint64_t fVblankCopies, fVblankFallbacks, fVblankDrops, fVblankOverruns, fMaxVblankWait;
    uint64_t fFlips, fFlipFails, fFlipRecoveries, fFlipGeneration;
    uint64_t fFlipPendingNs, fFlipConfirmNs, fMaxFlipWaitNs;
    uintptr_t fActivePhys, fBackPhys, fBackPixels;
    uint64_t fActiveBytes, fBackBytes;
    uint32_t fActivePitch, fBackPitch;
    bool fPageFlipCandidate, fPageFlipProbed, fPageFlip, fFlipPending;
    bool fScanoutRecovering, fScanoutQuarantined;
    uint32_t fFlipId;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);
    static void scanoutFired(OSObject *owner, IOTimerEventSource *sender);
    void copyToScanout(const ScanoutFrame &frame, bool atVblank);
    bool copyToBack(const ScanoutFrame &frame);
    bool scanoutBusy(void) const;
    bool prepareFlip(const ScanoutFrame &frame);
    void retireFlip(const struct pearl_scanout_report &report);
    void recoverScanout(void);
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
    void complete(uint32_t id);
	bool touchOverlay(void);
    void displayStats(struct pearl_display_stats *out);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);
static AppleCLCD *gPearlDisplay;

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
	fB3a8Frames = 0;
	fBgraFrames = 0;
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fSurface == NULL || fWorkLoop == NULL || fComposition == NULL ||
            ((fLogicalW!=fWidth || fLogicalH!=fHeight) && !fScaled)) {
		IOLog("YUKINO FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);
        OSSafeReleaseNULL(fScanout);
		OSSafeReleaseNULL(fWorkLoop);
        OSSafeReleaseNULL(fComposition);
        OSSafeReleaseNULL(fScaled);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("YUKINO FB: no vsync timer\n");
		return false;
	}
	uint32_t hz = 60;
	PE_parse_boot_argn("yukino-fb-hz", &hz, sizeof(hz));
	fFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;
    clock_interval_to_absolutetime_interval(YUKINO_FB_VSYNC_US,NSEC_PER_USEC,&fVsyncInterval);
    int synchronizeScanout = 0;
    PE_parse_boot_argn("fb-vblank", &synchronizeScanout, sizeof(synchronizeScanout));
    if (fPhys == 0xfe14f000 && fWidth == 1080 && fHeight == 2460 && fRowBytes == 4352 &&
        synchronizeScanout == 1) {
        fScanoutTimer = IOTimerEventSource::timerEventSource(this, &AppleCLCD::scanoutFired);
        if (fScanoutTimer && fWorkLoop->addEventSource(fScanoutTimer) != kIOReturnSuccess)
            OSSafeReleaseNULL(fScanoutTimer);
        clock_interval_to_absolutetime_interval(1250, NSEC_PER_USEC, &fVblankEdgeWindow);
        clock_interval_to_absolutetime_interval(22000, NSEC_PER_USEC, &fVblankWaitLimit);
        clock_interval_to_absolutetime_interval(500, NSEC_PER_USEC, &fVblankPollInterval);
        IOLog("YUKINO FB: vblank copy timer %s\n", fScanoutTimer ? "on" : "unavailable");
        /* The inherited right output at 0xfeb89000 is only 540 pixels wide.
         * Allocate a full-panel contiguous back buffer so a complete frame
         * can be rendered off-screen and latched at DSI EOF. */
        fBackStoreSize = (vm_size_t)fRowBytes * fHeight;
        IOPhysicalAddress backPhys = 0;
        fBackStore = IOMallocContiguous(fBackStoreSize, page_size, &backPhys);
        if (fBackStore && backPhys && backPhys < (1ULL << 36) &&
            fBackStoreSize <= (1ULL << 36) - backPhys) {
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
        IOLog("YUKINO FB: page-flip candidate=%u; vblank copy remains fallback\n",
            fPageFlipCandidate);

    }
    fNextVsync=mach_absolute_time();scheduleVsync();
    IOLog("YUKINO FB: target-hz=%u cached-scale=%u\n",60/fFlushTicks,fScaled!=NULL);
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
    if(gPearlDisplay==this)gPearlDisplay=NULL;    if(screenCaptureLock){IOLockLock(screenCaptureLock);
        if(screenCapturePixels==fPixels || screenCapturePixels==fBackPixels ||
           (fScaled && screenCapturePixels==(uintptr_t)fScaled->getBytesNoCopy()))
            screenCapturePixels=0;
        IOLockUnlock(screenCaptureLock);}
    if (fScanoutTimer) {
        fScanoutTimer->cancelTimeout();
        if (fWorkLoop) fWorkLoop->removeEventSource(fScanoutTimer);
        OSSafeReleaseNULL(fScanoutTimer);
    }
    bool retainBack = fBackStore && (fScanoutQuarantined || fFlipPending ||
        fScanoutRecovering || fActivePhys == fBackStorePhys);
    if (retainBack && fPageFlipProbed && !fScanoutQuarantined) {
        struct pearl_scanout_report report = {};
        /* A pending restore cannot be awaited after removing the workloop.
         * Only an already-confirmed original front permits freeing here. */
        retainBack = pearl_display_scanout_restore(&report) != PEARL_SCANOUT_RECOVERED;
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
    if(fVsync){fVsync->cancelTimeout();if(fWorkLoop)fWorkLoop->removeEventSource(fVsync);}
    OSSafeReleaseNULL(fVsync);OSSafeReleaseNULL(fWorkLoop);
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
    IOLockUnlock(fLock);
}

extern "C" int pearl_display_stats(struct pearl_display_stats *out)
{
    if (!out || !gPearlDisplay) return -1;
    gPearlDisplay->displayStats(out);
    return 0;
}

void AppleCLCD::scheduleVsync(void)
{
    uint64_t now=mach_absolute_time();
    fNextVsync+=fVsyncInterval;
    if(fNextVsync<=now)fNextVsync+=((now-fNextVsync)/fVsyncInterval+1)*fVsyncInterval;
    fVsync->wakeAtTime(fNextVsync);
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	uint64_t count = ++fb->fVsyncCount;
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		0, 0,
	};

	IOLockLock(fb->fLock);
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(YUKINO_FB_NOTIFY_VSYNC, values, 6);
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
     * back buffer. Do not compose, snapshot or overwrite an in-flight frame. */
    bool flush=fb->fDirty && !fb->scanoutBusy() && (!redraw || (count%fb->fFlushTicks)==0);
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
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg yukino-fb-hz,
 * default 10 Hz).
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
	IOLockLock(fLock);
    for(unsigned i=0;i<YUKINO_FB_LAYERS;++i)
        if(mask&(1U<<i))frame.exchangeSlot(i,fPendingSurface);
    lk_xnu_swap_merge(fPending,rec);
	fDirty = true;
    if(mask)fContentDirty=true;
	IOLockUnlock(fLock);
	uint64_t count=__atomic_add_fetch(&yukino_fb_swap_count,1,__ATOMIC_RELAXED);
    if ((count % 1000) == 0) {
		IOLog("YUKINO FB: %llu swaps\n", count);
	}
    return kIOReturnSuccess;
}

void
AppleCLCD::present(const uint8_t *rec,const YukinoFrameRefs<YukinoSurface,YUKINO_FB_LAYERS> &frame)
{
        if (scanoutBusy()) {
            IOLockLock(fLock);fDirty=true;fContentDirty=true;IOLockUnlock(fLock);return;
        }
        uint64_t begin=mach_absolute_time();
        uint32_t mask=get32(rec,0x104)&((1U<<YUKINO_FB_LAYERS)-1);int changed=0;
        uintptr_t staging=(uintptr_t)fComposition->getBytesNoCopy();
        struct lk_framebuffer dst={staging,(uint64_t)fLogicalStride*fLogicalH,fLogicalW,fLogicalH,fLogicalStride,LK_PIXEL_XRGB8888};
        /* GPU composition's common case is one whole-screen b3a8 layer. Decode
         * it straight into the scaled panel buffer: the logical canvas and a
         * second full-frame scale each cost more than the decode itself. */
        bool fused=false;
        if(fScaled && mask==1U && get32(rec,0x54)!=0 && frame[0]){
            YukinoSurface *surface=frame[0];
            uintptr_t address=surface->kernelAddress();
            if(address && surface->pixelFormat==YUKINO_FB_FORMAT_B3A8 && surface->planeCount==2 &&
               surface->width==fLogicalW && surface->height==fLogicalH){
                const struct yukino_surface_plane *p0=&surface->planes[0];
                uint32_t row=p0->bytesPerRow ? p0->bytesPerRow:surface->bytesPerRow;
                uint64_t start=(uint64_t)surface->offset+p0->offset;
                if(start<surface->allocSize){
                    struct lk_framebuffer scaled={(uintptr_t)fScaled->getBytesNoCopy(),
                        (uint64_t)fRowBytes*fHeight,fWidth,fHeight,fRowBytes,LK_PIXEL_XRGB8888};
                    fused=lk_fb_convert_xr10_scaled(&scaled,address+start,
                        surface->allocSize-start,row,surface->width,surface->height,
                        fViewport.x,fViewport.y,fViewport.width,fViewport.height)>0;
                    if(fused && fB3a8Frames++<3)
                        IOLog("YUKINO FB: b3a8 fused %ux%u row %u -> %ux%u viewport %dx%d%+d%+d\n",
                            surface->width,surface->height,row,fWidth,fHeight,
                            fViewport.width,fViewport.height,fViewport.x,fViewport.y);
                }
            }
        }
        /* The 8-bit CA framebuffer preference makes the render server hand
         * back an opaque full-screen BGRA surface.  Scale it once into the
         * panel-sized buffer; the generic path would first scale into the
         * logical canvas and then scale again, and would blend the final
         * opaque layer as if it carried meaningful alpha. */
        if(!fused && fScaled && mask==1U && get32(rec,0x54)!=0 && frame[0]){
            YukinoSurface *surface=frame[0];
            uintptr_t address=surface->kernelAddress();
            if(address && surface->pixelFormat==YUKINO_FB_FORMAT_BGRA &&
               !surface->planeCount && surface->bytesPerElement==4 &&
               surface->elementWidth==1 && surface->elementHeight==1 &&
               surface->width==fLogicalW && surface->height==fLogicalH &&
               surface->offset<surface->allocSize){
                uint32_t row=surface->bytesPerRow;
                struct lk_framebuffer src={address+surface->offset,
                    surface->allocSize-surface->offset,surface->width,surface->height,
                    row,(enum lk_pixel_format)LK_PIXEL_ARGB8888};
                struct lk_framebuffer scaled={(uintptr_t)fScaled->getBytesNoCopy(),
                    (uint64_t)fRowBytes*fHeight,fWidth,fHeight,fRowBytes,
                    (enum lk_pixel_format)LK_PIXEL_XRGB8888};
                fused=lk_fb_blit_scaled(&scaled,&src,0,0,surface->width,surface->height,
                    fViewport.x,fViewport.y,fViewport.width,fViewport.height,0)>0;
                if(fused && fBgraFrames++<3)
                    IOLog("YUKINO FB: bgra fused %ux%u row %u -> %ux%u viewport %dx%d%+d%+d\n",
                        surface->width,surface->height,row,fWidth,fHeight,
                        fViewport.width,fViewport.height,fViewport.x,fViewport.y);
            }
        }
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
    return true;
}

bool AppleCLCD::scanoutBusy(void) const
{
    return fFlipPending || fScanoutRecovering || fScanoutQuarantined;
}

bool AppleCLCD::copyToBack(const ScanoutFrame &frame)
{
    const uint64_t row = (uint64_t)fWidth * 4;
    const uint64_t needed = fHeight ? (uint64_t)(fHeight - 1) * fBackPitch + row : 0;
    if (scanoutBusy() || !fBackPixels || !frame.pixels || !fHeight ||
        fBackPhys == fActivePhys || (fBackPhys != fPhys && fBackPhys != fBackStorePhys) ||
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
    fFlipGeneration = report.generation;
    return true;
}

void AppleCLCD::recoverScanout(void)
{
    /* Called only after restoration has itself seen a fresh post-write EOF. */
    fPixels = fScanout ? fScanout->kernelAddress() : 0;
    fActivePhys = fPhys; fActivePitch = fRowBytes;
    fActiveBytes = (uint64_t)fRowBytes * fHeight;
    fBackPixels = fBack ? fBack->kernelAddress() : 0;
    fBackPhys = (uintptr_t)fBackStorePhys; fBackPitch = fRowBytes;
    fBackBytes = fBackStoreSize;
    if (screenCaptureLock) {
        IOLockLock(screenCaptureLock);
        screenCapturePixels = fPixels;
        IOLockUnlock(screenCaptureLock);
    }
    uint32_t cancelled = fFlipId ? fFlipId : fPrepared.id;
    fFlipId = 0; fFlipPending = false; fScanoutRecovering = false;
    fPageFlip = false; fPageFlipCandidate = false; fPrepared = {}; fLastActive = 0;
    ++fFlipRecoveries;
    complete(cancelled);
    IOLockLock(fLock);fDirty=true;fContentDirty=true;IOLockUnlock(fLock);
    IOLog("YUKINO FB: fresh EOF confirmed inherited scanout restoration; full back buffer retained\n");
}

void AppleCLCD::retireFlip(const struct pearl_scanout_report &report)
{
    if (!fFlipPending || report.generation != fFlipGeneration ||
        report.phase != PEARL_SCANOUT_RETIRED || report.from != fActivePhys ||
        report.to != fBackPhys || !report.submitted_event ||
        report.observed_event <= report.submitted_event || report.touched ||
        report.observed_ns < report.submitted_ns || report.retired_ns < report.observed_ns) {
        fScanoutQuarantined = true; fPageFlip = false;
        complete(fFlipId);fFlipId=0;fFlipPending=false;fPrepared={};
        IOLog("YUKINO FB: invalid EOF retirement; scanout buffers retained\n");
        return;
    }
    if (pearl_display_scanout_health() != 0) {
        fPageFlip = false; fScanoutRecovering = true;
        struct pearl_scanout_report restored = {};
        int result = pearl_display_scanout_restore(&restored);
        if (result == PEARL_SCANOUT_RECOVERED) recoverScanout();
        else if (result < 0) {
            fScanoutQuarantined=true;fScanoutRecovering=false;
            complete(fFlipId);fFlipId=0;fFlipPending=false;fPrepared={};
        }
        IOLog("YUKINO FB: OVL health failure; asynchronous restore result=%d\n",result);
        return;
    }
    /* Publish all ownership and screenshot pointers together, after the new
     * event generation was observed and both plane descriptors verified. */
    if (screenCaptureLock) IOLockLock(screenCaptureLock);
    uintptr_t pixels=fPixels;fPixels=fBackPixels;fBackPixels=pixels;
    uintptr_t physical=fActivePhys;fActivePhys=fBackPhys;fBackPhys=physical;
    uint32_t pitch=fActivePitch;fActivePitch=fBackPitch;fBackPitch=pitch;
    uint64_t bytes=fActiveBytes;fActiveBytes=fBackBytes;fBackBytes=bytes;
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
    if(!fConsolePaused){fConsolePaused=true;IOLog("YukinoXNU: first iOS display frame confirmed by new EOF\n");}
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
        if (off && !fb->fScanoutRecovering) {
            fb->fPageFlip=false;fb->fScanoutRecovering=true;
            result=pearl_display_scanout_restore(&report);
        } else result=pearl_display_scanout_poll(&report);
        if (result == PEARL_SCANOUT_WAITING) {
            sender->wakeAtTime(mach_absolute_time()+fb->fVblankPollInterval);
            return;
        }
        if (result == PEARL_SCANOUT_PRESENTED) {
            fb->retireFlip(report);
            if (fb->fScanoutRecovering)
                sender->wakeAtTime(mach_absolute_time()+fb->fVblankPollInterval);
            return;
        }
        if (result == PEARL_SCANOUT_RECOVERED && report.phase == PEARL_SCANOUT_RESTORED) {
            fb->recoverScanout();
            return;
        }
        ++fb->fFlipFails;
        fb->fPageFlip=false;fb->fPageFlipCandidate=false;
        fb->fFlipPending=false;fb->fScanoutRecovering=false;
        if (result != PEARL_SCANOUT_REFUSED || report.touched) {
            fb->fScanoutQuarantined=true;
            fb->complete(fb->fFlipId);fb->fFlipId=0;fb->fPrepared={};
            IOLog("YUKINO FB: scanout confirmation/restore failed; buffers pinned, CPU writes stopped error=%u\n",report.error);
            return;
        }
        fb->fFlipId=0;
        IOLog("YUKINO FB: scanout refused before address writes; confirmed front remains copy fallback error=%u\n",report.error);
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

bool AppleCLCD::touchOverlay(void)
{
    bool overlay=false;
    if(uiCrashLock && fWidth>=64 && fHeight>=160){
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
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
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
        default:
            ret=kIOReturnUnsupported;
            break;
	}

	if(args->scalarOutputCount<outCount)return kIOReturnNoSpace;
	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	args->scalarOutputCount=outCount;
	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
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
