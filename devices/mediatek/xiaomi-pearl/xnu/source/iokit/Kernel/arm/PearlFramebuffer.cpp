/*
 * Built-in IOMobileFramebuffer for PEARL: the ABL's continuous-splash
 * framebuffer (1080x2460 visible, 1088-pixel pitch, a8r8g8b8 in RAM; the
 * panel scans it out by itself) as the main display, driven by
 * CoreAnimation's CPU renderer.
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
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, 0) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI by default: boot-arg pearlfb_noconsole=1 stops drawing it from
 * the first swap on (it still reaches the persistent log; panics draw).
 */
#include "PearlSurface.h"

extern "C" int pearl_console_muted;     /* osfmk/console/serial_console.c */
extern "C" unsigned char iso_font[256 * 16];
extern "C" {
#include <lk/xnu_touch.h>
}

#if defined(NABU)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <kern/clock.h>
#include <sys/proc.h>

enum {
	kXagaFBGetLayerDefaultSurface  = 3,
	kXagaFBSwapBegin               = 4,
	kXagaFBSwapEnd                 = 5,
	kXagaFBSwapWait                = 6,
	kXagaFBGetID                   = 7,
	kXagaFBGetDisplaySize          = 8,
	kXagaFBRequestPowerChange      = 12,
	kXagaFBIsMainDisplay           = 18,
	kXagaFBGetDotPitch             = 28,
	kXagaFBNotifications           = 72,
};

#define PEARL_FB_SWAP_REC_SIZE          0x46c
#define PEARL_FB_LAYERS                 4
#define PEARL_FB_NOTIFY_TYPES           8
#define PEARL_FB_NOTIFY_VSYNC           5
#define PEARL_FB_VSYNC_US               16667
#define PEARL_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel */
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as the iPhone X panel, 1125x2436 (375x812 points @3x), and the
 * centered 1080x2460 part of it is shown on the 1080x2460 panel.
 * Boot-arg pearlfb_native=1 presents the real panel size instead.
 */
#define PEARL_FB_LOGICAL_W              1125
#define PEARL_FB_LOGICAL_H              2436
#define PEARL_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	uint64_t            fVsyncCount;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	XagaSurface *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[PEARL_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	uint32_t      fFlushTicks;    /* vsync ticks between panel copies */
	bool          fPowerOff;      /* RequestPowerChange(0) */
	bool          fForceOn;       /* pearlfb_force_on: ignore power-off */
	bool          fDumpSwap;      /* pearlfb_dump_swap: dump SwapEnd records */
	uint32_t      fTrace;         /* pearlfb_trace: calls per selector to trace */
	uint8_t       fTraceSeen[128];/* calls traced per selector */
	bool          fProbeSurfaces; /* pearlfb_probe_surfaces: repeat surface scan */
	uint32_t      fProbeTicks;
	uint32_t      fProbeCount;
	bool          fFallback;      /* pearlfb_fallback: present a probed BGRA surface */
	bool          fStretch;       /* pearlfb_stretch: fill the panel, no letterbox */
	bool          fCrop;          /* pearlfb_crop: fill the panel, crop the sides */
	bool          fFallbackLogged;
	uint32_t      fFallbackTicks;
	uint32_t      fFadeStep;      /* fade-out steps done while off */
	bool          fTouchDebug;    /* yukino-touch-debug=1 */

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
	void present_fallback(void);
	void touchOverlay(void);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	io_user_reference_t fFunc[PEARL_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[PEARL_FB_NOTIFY_TYPES];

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
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	PE_current_console(&video);
	fPhys = video.v_baseAddr & ~3ULL;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
	if (fPhys == 0) {
		/*
		 * The LK handoff may leave boot_args Video empty so the video
		 * console never treats the panel physical address as a kernel VA.
		 * Take the panel from the device tree node this driver matches
		 * instead: reg = <phys size>, canvas-width, canvas-height,
		 * framebuffer-pitch.
		 */
		DTEntry entry;
		void const *prop;
		uint32_t size;
		if (SecureDTLookupEntry(NULL, "/arm-io/disp0", &entry) == kSuccess) {
			if (SecureDTGetProperty(entry, "reg", &prop, &size) == kSuccess &&
			    size >= 2 * sizeof(uint64_t)) {
				fPhys = ((uint64_t const *)prop)[0];
			}
			if (SecureDTGetProperty(entry, "canvas-width", &prop, &size) == kSuccess &&
			    size == sizeof(uint32_t)) {
				fWidth = *(uint32_t const *)prop;
			}
			if (SecureDTGetProperty(entry, "canvas-height", &prop, &size) == kSuccess &&
			    size == sizeof(uint32_t)) {
				fHeight = *(uint32_t const *)prop;
			}
			if (SecureDTGetProperty(entry, "framebuffer-pitch", &prop, &size) == kSuccess &&
			    size == sizeof(uint32_t)) {
				fRowBytes = *(uint32_t const *)prop;
			}
		}
	}
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		IOLog("PEARL FB: no boot framebuffer\n");
		return false;
	}
	int native = 0;
	PE_parse_boot_argn("pearlfb_native", &native, sizeof(native));
	fLogicalW = fWidth;
	fLogicalH = fHeight;
	if (!native && fWidth <= PEARL_FB_LOGICAL_W && fHeight <= PEARL_FB_LOGICAL_H) {
		fLogicalW = PEARL_FB_LOGICAL_W;
		fLogicalH = PEARL_FB_LOGICAL_H;
	}
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	fSurface = pearl_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes, PEARL_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? fSurface->kernelAddress() : 0;
	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("PEARL FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("PEARL FB: no vsync timer\n");
		return false;
	}
	uint32_t hz = 10;
	PE_parse_boot_argn("pearlfb_hz", &hz, sizeof(hz));
	fFlushTicks = (hz == 0 || hz >= 60) ? 1 : 60 / hz;
	int force_on = 0;
	PE_parse_boot_argn("pearlfb_force_on", &force_on, sizeof(force_on));
	fForceOn = force_on != 0;
	int dump_swap = 0;
	PE_parse_boot_argn("pearlfb_dump_swap", &dump_swap, sizeof(dump_swap));
	fDumpSwap = dump_swap != 0;
	uint32_t trace = 0;
	PE_parse_boot_argn("pearlfb_trace", &trace, sizeof(trace));
	fTrace = trace;
	bzero(fTraceSeen, sizeof(fTraceSeen));
	if (fTrace != 0) {
		IOLog("PEARL FB: tracing %u calls per selector\n", fTrace);
	}
	int probe_surfaces = 0;
	PE_parse_boot_argn("pearlfb_probe_surfaces", &probe_surfaces, sizeof(probe_surfaces));
	fProbeSurfaces = probe_surfaces != 0;
	fProbeTicks = 0;
	fProbeCount = 0;
	int fallback = 0;
	PE_parse_boot_argn("pearlfb_fallback", &fallback, sizeof(fallback));
	fFallback = fallback != 0;
	int stretch = 0;
	PE_parse_boot_argn("pearlfb_stretch", &stretch, sizeof(stretch));
	fStretch = stretch != 0;
	int crop = 0;
	PE_parse_boot_argn("pearlfb_crop", &crop, sizeof(crop));
	fCrop = crop != 0;
	fFallbackLogged = false;
	fFallbackTicks = 0;
	int touch_debug = 0;
	PE_parse_boot_argn("yukino-touch-debug", &touch_debug, sizeof(touch_debug));
	fTouchDebug = touch_debug == 1;
	int console_off = 0;
	PE_parse_boot_argn("pearlfb_console_off", &console_off, sizeof(console_off));
	int console_quiet = 0;
	PE_parse_boot_argn("pearlfb_noconsole", &console_quiet, sizeof(console_quiet));
	if (console_off || console_quiet) {
		/* Mute before the console can paint over the boot logo.
		 * The persistent ring logger and panic path remain active. */
		pearl_console_muted = 1;
		IOLog("PEARL FB: console muted from start (off=%d quiet=%d)\n",
		    console_off, console_quiet);
	}
	fVsync->setTimeoutUS(PEARL_FB_VSYNC_US);

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	setProperty("DisplayPipePlaneBaseAlignment", 64ULL, 32);
	registerService();
	IOLog("PEARL FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH);
	if (fForceOn) {
		IOLog("PEARL FB: pearlfb_force_on=1, RequestPowerChange(0) will be ignored\n");
	}
	return true;
}

static uint32_t pearl_fb_swaps_logged;    /* swaps reported in detail */
static uint64_t pearl_fb_swap_count;      /* SwapEnd calls since boot */

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	uint64_t count = ++fb->fVsyncCount;

	if (fb->fProbeSurfaces && ++fb->fProbeTicks >= 3600) {
		fb->fProbeTicks = 0;
		if (fb->fProbeCount < 4) {
			fb->fProbeCount++;
			pearl_surface_probe_all();
		}
	}
	if (fb->fFallback && pearl_surface_bgra_hint_id() != 0) {
		if ((++fb->fFallbackTicks % 6) == 0) {
			IOLockLock(fb->fLock);
			fb->fDirty = true;
			IOLockUnlock(fb->fLock);
		}
	}
	/* pearlfb_trace: a line every 5 s - is the window server presenting at all? */
	if (fb->fTrace != 0 && (count % 300) == 0) {
		IOLog("PEARL FB: 5s vsync %llu swaps %llu clients %u power_off %d fallback %d\n",
		    count, pearl_fb_swap_count, fb->fClients->getCount(), fb->fPowerOff, fb->fFallback);
	}

	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		0, 0,
	};

	IOLockLock(fb->fLock);
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(PEARL_FB_NOTIFY_VSYNC, values, 6);
	}
	if (fb->fPowerOff) {
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		sender->setTimeoutUS(PEARL_FB_VSYNC_US);
		return;
	}
	bool flush = fb->fDirty && (count % fb->fFlushTicks) == 0;
	uint8_t *rec = NULL;
	if (flush) {
		rec = (uint8_t *)IOMallocData(PEARL_FB_SWAP_REC_SIZE);
		if (rec != NULL) {
			memcpy(rec, fb->fPending, PEARL_FB_SWAP_REC_SIZE);
			fb->fDirty = false;
		}
	}
	IOLockUnlock(fb->fLock);
	if (rec != NULL) {
		fb->present(rec);
		IOFreeData(rec, PEARL_FB_SWAP_REC_SIZE);
	}
	/* Keep the opt-in hardware probe above the rendered frame.  Drawing it
	 * from the vsync path means it does not depend on backboardd calling a
	 * particular present selector. */
	if (fb->fTouchDebug)
		fb->touchOverlay();
	sender->setTimeoutUS(PEARL_FB_VSYNC_US);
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

/* Copy each enabled layer's surface into the panel memory (no scaling). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg pearlfb_hz,
 * default 10 Hz).
 */
void
AppleCLCD::swap(const uint8_t *rec)
{
	IOLockLock(fLock);
	memcpy(fPending, rec, PEARL_FB_SWAP_REC_SIZE);
	fDirty = true;
	IOLockUnlock(fLock);

	uint64_t n = ++pearl_fb_swap_count;
	if (fDumpSwap && n <= 2) {
		IOLog("PEARL FB: SwapEnd dump %llu (%u bytes, nonzero words)\n",
		    n, PEARL_FB_SWAP_REC_SIZE);
		for (uint32_t off = 0; off + 4 <= PEARL_FB_SWAP_REC_SIZE; off += 4) {
			uint32_t v = get32(rec, off);
			if (v != 0) {
				IOLog("PEARL FB:  [%03x] 0x%08x\n", off, v);
			}
		}
	}
	if (n <= 16) {
		uint32_t mask = get32(rec, 0x104);
		IOLog("PEARL FB: SwapEnd %llu swap %u mask 0x%x\n", n,
		    get32(rec, 0x50), mask);
		for (uint32_t layer = 0; layer < PEARL_FB_LAYERS; layer++) {
			if (!(mask & (1u << layer))) {
				continue;
			}
			const uint8_t *a = rec + 0x64 + 16 * layer;
			const uint8_t *b = rec + 0xc4 + 16 * layer;
			IOLog("PEARL FB:  layer %u surface %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    layer, get32(rec, 0x54 + 4 * layer),
			    (int32_t)get32(a, 0), (int32_t)get32(a, 4),
			    get32(a, 8), get32(a, 12),
			    (int32_t)get32(b, 0), (int32_t)get32(b, 4),
			    (int32_t)get32(b, 8), (int32_t)get32(b, 12));
		}
	}
	if ((n % 1000) == 0) {
		IOLog("PEARL FB: %llu swaps\n", n);
	}
}

void
AppleCLCD::present(const uint8_t *rec)
{
	uint32_t mask = get32(rec, 0x104);


	if (!fConsolePaused) {
		int quiet = 0;
		fConsolePaused = true;
		if (PE_parse_boot_argn("pearlfb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
			/* Not PE_initialize_console(kPEDisableScreen): its console switch
			 * writes the read-only-late cons_ops_index and panics. */
			pearl_console_muted = 1;
		}
	}

	if (fFallback) {
		bool any_layer = false;
		for (uint32_t layer = 0; layer < PEARL_FB_LAYERS; layer++) {
			if ((mask & (1u << layer)) &&
			    get32(rec, 0x54 + 4 * layer) != 0) {
				any_layer = true;
				break;
			}
		}
		if (!any_layer) {
			present_fallback();
			return;
		}
	}

	for (uint32_t layer = 0; layer < PEARL_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		const uint8_t *a = rec + 0x64 + 16 * layer;
		const uint8_t *b = rec + 0xc4 + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if (!(mask & (1u << layer)) || id == 0) {
			continue;
		}
		XagaSurface *s = pearl_surface_copy(id);
		if (pearl_fb_swaps_logged < 16) {
			pearl_fb_swaps_logged++;
			IOLog("PEARL FB: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || s == fSurface) {
			OSSafeReleaseNULL(s);
			continue;
		}
		uintptr_t src = s->kernelAddress();
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
		if (sx < 0 || sy < 0) {
			sx = sy = 0;
		}
		if (dx < 0 || dy < 0) {
			dx = dy = 0;
		}
		/* Logical (presented) display coordinates -> panel coordinates. */
		dx -= fOffX;
		dy -= fOffY;
		if (dx < 0) {
			sx -= dx;
			w += dx;
			dx = 0;
		}
		if (dy < 0) {
			sy -= dy;
			h += dy;
			dy = 0;
		}
		if (w > (int32_t)s->width - sx) {
			w = (int32_t)s->width - sx;
		}
		if (h > (int32_t)s->height - sy) {
			h = (int32_t)s->height - sy;
		}
		if (w > (int32_t)fWidth - dx) {
			w = (int32_t)fWidth - dx;
		}
		if (h > (int32_t)fHeight - dy) {
			h = (int32_t)fHeight - dy;
		}
		uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
		    (uint64_t)(sx + w) * 4;
		if (w <= 0 || h <= 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->memory == NULL || last > s->memory->getLength()) {
			src = 0;
		}
		if (src != 0 && bpe == 4) {
			for (int32_t y = 0; y < h; y++) {
				memcpy((void *)(fPixels + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),
				    (const void *)(src + s->offset + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
				    (size_t)w * 4);
			}
		}
		s->release();
	}
}

/*
 * Opt-in touch hardware probe.  The normal UI must never pay for this;
 * yukino-touch-debug=1 is only present in bring-up images.
 */
void
AppleCLCD::touchOverlay(void)
{
	struct lk_touch_diagnostics d;
	lk_u32 clients = 0, events = 0;
	char text[2][128];
	if (!fTouchDebug || fPixels == 0 || fWidth < 64 || fHeight < 96)
		return;
	yukino_touch_diagnostics(&d);
	yukino_hid_touch_diagnostics(&clients, &events);
	snprintf(text[0], sizeof(text[0]),
	    "TOUCH ready=%d st=%d poll=%u rx=%u ok=%u err=%u HID=%u/%u",
	    d.ready, d.status, d.polls, d.packets, d.frames, d.rejected,
	    clients, events);
	snprintf(text[1], sizeof(text[1]),
	    "f=%02x p=%02x xy=%u,%u req=%u irq=%u",
	    d.flags, d.point, d.x, d.y, d.request, d.irq);
	unsigned columns = (fWidth - 32) / 16;
	unsigned firstLine = fHeight > 2 * 32 + 48 ? fHeight - 2 * 32 - 40 : 0;
	for (unsigned line = 0; line < 2; ++line) {
		size_t length = strlen(text[line]);
		for (unsigned gy = 0; gy < 32; ++gy) {
			volatile uint32_t *row = (volatile uint32_t *)(fPixels +
			    (uint64_t)(firstLine + line * 32 + gy) * fRowBytes);
			/* Half-black, not opaque: the UI and its layout remain visible
			 * while the touch state stays readable over the lock screen. */
			for (unsigned x = 0; x < fWidth; ++x)
				row[x] = (row[x] >> 1) & 0x7f7f7f7f;
			for (unsigned col = 0; col < columns; ++col) {
				unsigned ch = col < length ? (unsigned char)text[line][col] : ' ';
				unsigned bits = iso_font[ch * 16 + gy / 2];
				for (unsigned gx = 0; gx < 16; ++gx)
					if (bits & (1U << (gx / 2)))
						row[16 + col * 16 + gx] = 0x00ffffff;
			}
		}
	}
}

/*
 * Bring-up fallback: the iPadOS renderer has produced pixels in a
 * 1668x2224 BGRA surface, but its SwapEnd carries no layer ids.  Present
 * the latest probed surface, letterboxed to the 1600x2560 panel.
 */
void
AppleCLCD::present_fallback(void)
{
	uint32_t id = pearl_surface_bgra_hint_id();
	if (id == 0) {
		return;
	}
	XagaSurface *s = pearl_surface_copy(id);
	if (s == NULL) {
		return;
	}
	if (s == fSurface ||
	    s->pixelFormat != 0x42475241 || s->bytesPerElement != 4 ||
	    s->width == 0 || s->height == 0 || s->memory == NULL) {
		s->release();
		return;
	}

	uint32_t sw = s->width, sh = s->height, sbpr = s->bytesPerRow;
	uintptr_t src = s->kernelAddress();
	uint64_t src_len = s->memory->getLength();
	uint32_t dw = fWidth;
	uint32_t dh = (uint32_t)(((uint64_t)sh * dw) / sw);
	uint32_t off = 0;
	uint32_t scaled_w = dw;
	uint32_t crop_x = 0;
	if (fCrop) {
		/* Aspect-fill: scale to panel height, crop the sides. */
		dh = fHeight;
		scaled_w = (uint32_t)(((uint64_t)sw * fHeight + sh - 1) / sh);
		if (scaled_w < dw) {
			scaled_w = dw;
		}
		crop_x = (scaled_w - dw) / 2;
	} else if (fStretch) {
		dh = fHeight;
	} else {
		if (dh > fHeight) {
			dh = fHeight;
		}
		off = (fHeight - dh) / 2;
	}

	if (src == 0 || s->offset + (uint64_t)sh * sbpr > src_len) {
		s->release();
		return;
	}

	/* Black letterbox. */
	for (uint32_t y = 0; y < off; y++) {
		memset((void *)(fPixels + (uint64_t)y * fRowBytes), 0,
		    (size_t)fWidth * 4);
	}
	for (uint32_t y = off + dh; y < fHeight; y++) {
		memset((void *)(fPixels + (uint64_t)y * fRowBytes), 0,
		    (size_t)fWidth * 4);
	}

	uint64_t xstep = ((uint64_t)sw << 16) / scaled_w;
	uint64_t ystep = ((uint64_t)sh << 16) / dh;
	uint64_t sx_row = (uint64_t)crop_x * xstep;
	uint64_t sy_acc = 0;
	for (uint32_t y = 0; y < dh; y++) {
		uint32_t sy = (uint32_t)(sy_acc >> 16);
		const uint8_t *srow = (const uint8_t *)(src + s->offset +
		    (uint64_t)sy * sbpr);
		uint32_t *drow = (uint32_t *)(fPixels +
		    (uint64_t)(off + y) * fRowBytes);
		uint64_t sx_acc = sx_row;
		for (uint32_t x = 0; x < dw; x++) {
			drow[x] = *(const uint32_t *)(srow +
			    (uint64_t)(sx_acc >> 16) * 4);
			sx_acc += xstep;
		}
		sy_acc += ystep;
	}

	if (!fFallbackLogged) {
		fFallbackLogged = true;
		IOLog("PEARL FB: fallback surface %u %ux%u -> %ux%u y=%u\n",
		    id, sw, sh, dw, dh, off);
	}
	s->release();
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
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

	if (type >= PEARL_FB_NOTIFY_TYPES || fFunc[type] == 0 || fPort == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, fPort, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t pearl_fb_logged;        /* selectors already logged (< 64) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;

	/*
	 * pearlfb_trace=N: the first N calls of every selector of every client,
	 * with the scalars and the first 8 words of the input struct.  This is
	 * how the display protocol of a new userland build gets identified.
	 */
	if (fFB->fTrace != 0 && selector < 128 && fFB->fTraceSeen[selector] < fFB->fTrace) {
		fFB->fTraceSeen[selector]++;
		uint64_t s[4] = { 0, 0, 0, 0 };
		uint32_t words[8];
		uint32_t nwords = 0;
		uint32_t sc = args->scalarInputCount;
		for (uint32_t i = 0; i < 4 && i < sc; i++) {
			s[i] = args->scalarInput[i];
		}
		bzero(words, sizeof(words));
		if (args->structureInput != NULL && args->structureInputDescriptor == NULL) {
			nwords = args->structureInputSize / 4;
			if (nwords > 8) {
				nwords = 8;
			}
			memcpy(words, args->structureInput, nwords * 4);
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("PEARL FB: trace %s sel %u sc %u [%llx %llx %llx %llx] si %u w %x %x %x %x %x %x %x %x so %u\n",
		    name, selector, sc, s[0], s[1], s[2], s[3],
		    args->structureInputSize, words[0], words[1], words[2], words[3],
		    words[4], words[5], words[6], words[7],
		    args->structureOutputSize);
	}

	switch (selector) {
	case kXagaFBGetLayerDefaultSurface:
		out[0] = pearl_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kXagaFBSwapBegin:
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kXagaFBSwapEnd: {
		uint8_t rec[PEARL_FB_SWAP_REC_SIZE];
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < PEARL_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		memcpy(rec, args->structureInput, sizeof(rec));
		fFB->swap(rec);
		break;
	}
	case kXagaFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kXagaFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kXagaFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kXagaFBGetDotPitch:
		out[0] = PEARL_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kXagaFBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < PEARL_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("PEARL FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kXagaFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
			if (off && fFB->fForceOn) {
				IOLog("PEARL FB: display off ignored (pearlfb_force_on)\n");
				break;
			}
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				fFB->fPowerOff = off;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;     /* on: redraw the latest frame */
			}
			IOLockUnlock(fFB->fLock);
			IOLog("PEARL FB: display %s\n", off ? "off" : "on");
		}
		break;
	case kXagaFBSwapWait:
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	if (selector >= 64 || !(pearl_fb_logged & (1ULL << selector))) {
		if (selector < 64) {
			pearl_fb_logged |= 1ULL << selector;
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("PEARL FB: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}
#endif /* PEARL */
