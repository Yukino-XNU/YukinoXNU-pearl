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
 * Built-in IOSurface for YUKINO.
 *
 * Apple's IOSurface kext is closed. IOSurface.framework (iOS 16.7) finds
 * IOServiceNameMatching("IOCoreSurfaceRoot"), opens it with type 0 and
 * talks to the user client below:
 *
 *   sel 13  limits: struct out 0x18, u16 at +0x16 must be 1 (ABI version),
 *           +0 offset alignment mask, +4 bytes-per-row alignment mask
 *   sel 0   create: scalar [parent id], struct in = serialized property
 *           dictionary (binary or XML), struct out = lock result (0xa68)
 *   sel 4   lookup by id: scalar [id], struct out = lock result
 *   sel 34  lookup by mach port: scalar [port name], struct out = lock result
 *   sel 35  create mach port: scalars [id, options], scalar out [port name]
 *   traps   0/1 use count +/- (id, category), 2 lock / 3 unlock
 *           (id, options, &seed), 4/5 release (id)
 *
 * The lock result tells the library where the surface lives in the
 * caller's address space: +0 pixels, +8 shared state page (registry id,
 * seed at +0xc), +0x10 timestamps, then id, sizes and geometry (layout in
 * yukino_surface_fill_result). Every surface is wired kernel memory mapped
 * into each task that creates or looks it up; mappings are counted per
 * client and dropped on release or close.
 *
 * Unsupported accelerators/shared events fail explicitly. CPU surfaces only.
 */
#include "lk/xnu_surface.h"
#include <lk/xnu_surface_use.h>
#include <lk/xnu_surface_layout.h>

#if defined(YUKINO_EXPERIMENTAL_CLANG)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <lk/xnu_user_memory.h>
#include <IOKit/system.h>
extern "C" int copyout_atomic32(uint32_t,user_addr_t);
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>

enum {
	kYukinoSurfaceCreate             = 0,
	kYukinoSurfaceLookup             = 4,
	kYukinoSurfaceLimits             = 13,
	kYukinoSurfaceLookupFromPort     = 34,
	kYukinoSurfaceCreatePort         = 35,
};

enum {
	kYukinoSurfaceTrapIncrementUse   = 0,
	kYukinoSurfaceTrapDecrementUse   = 1,
	kYukinoSurfaceTrapLock           = 2,
	kYukinoSurfaceTrapUnlock         = 3,
	kYukinoSurfaceTrapDetach         = 4,
	kYukinoSurfaceTrapRelease        = 5,
};

#define YUKINO_SURFACE_RESULT_SIZE       0xa68
#define YUKINO_SURFACE_MAX_ID            4096
#define YUKINO_SURFACE_MAX_DIM           16384
#define YUKINO_SURFACE_MAX_ALLOC         (256u << 20)
#define YUKINO_SURFACE_MAX_PROPS         (64u << 10)
#define YUKINO_SURFACE_ROW_ALIGN         64
#define YUKINO_SURFACE_TIMESTAMPS        0x800   /* offset in the state page */
#define YUKINO_SURFACE_STATE_SEED        0xc     /* u32 in the state page */
#define kIOSurfaceLockReadOnly          0x1
#define kIOSurfaceLockAvoidSync         0x2
#define YUKINO_SURFACE_LOCK_WAIT_MS     500

static IOLock       *yukino_surface_lock;
static YukinoSurface *yukino_surface_table[YUKINO_SURFACE_MAX_ID];

static uint32_t      yukino_surface_next_id = 1;
static uint32_t      yukino_surface_creates_logged;
static uint64_t      yukino_surface_wired;       /* bytes of buffer surfaces */
#define YUKINO_SURFACE_WIRED_MAX         (1536ull << 20)
static uint32_t      yukino_surface_live __attribute__((unused)); /* surfaces with storage */

/* The wired total: a bring-up board's memory is small enough that a leak of these shows in the
 * user client's own footprint long before the process runs out. Nothing is logged from the paths
 * that allocate or free a surface: they run under the surface lock, and a log there can deadlock
 * against the log's own locks. */
static uint64_t yukino_surface_wired_bytes(void) __attribute__((unused));
static uint64_t yukino_surface_wired_bytes(void)
{
	return (uint64_t)OSAddAtomic64(0, (volatile SInt64 *)&yukino_surface_wired);
}

OSDefineMetaClassAndStructors(YukinoSurface, OSObject);

void
YukinoSurface::free()
{
    /* Ports and queued frames keep the object alive after its last mapping.
     * Retire the weak id only at final destruction, before freeing storage. */
    if(id && id<YUKINO_SURFACE_MAX_ID && yukino_surface_lock){
        IOLockLock(yukino_surface_lock);
        if(yukino_surface_table[id]==this)yukino_surface_table[id]=NULL;
        IOLockUnlock(yukino_surface_lock);
    }
	if (OSDynamicCast(IOBufferMemoryDescriptor, memory) != NULL) {
		OSAddAtomic64(-(SInt64)allocSize, (volatile SInt64 *)&yukino_surface_wired);
	}
	if (memory != NULL) {
		OSAddAtomic(-1, (volatile SInt32 *)&yukino_surface_live);
	}
	OSSafeReleaseNULL(kernelMap);
	OSSafeReleaseNULL(memory);
	OSSafeReleaseNULL(state);
	OSSafeReleaseNULL(values);
	OSObject::free();
}

uintptr_t
YukinoSurface::kernelAddress()
{
	IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, memory);
	if (buffer != NULL) {
		return (uintptr_t)buffer->getBytesNoCopy();
	}
	IOLockLock(yukino_surface_lock);
	if (kernelMap == NULL && memory != NULL) {
		kernelMap = memory->map(kIOMapWriteCombineCache);
	}
	IOLockUnlock(yukino_surface_lock);
	return kernelMap != NULL ? (uintptr_t)kernelMap->getVirtualAddress() : 0;
}

/*
 * The MT6895 Mali is not cache-coherent with the CPU (its coherency features
 * read 0).  A small CoreAnimation text backing store created by an
 * application is drawn by that application's CPU and then sampled by the
 * render server's GPU.  A write-back user mapping leaves the fresh glyph
 * pixels in the producer's D-cache; the GPU's pre-job L2 invalidate makes it
 * read the stale memory underneath.  That is the status-bar clock that is
 * clean in one surface and striped in the other.  A write-through mapping
 * sends every CPU store to memory, so the GPU sees the text without a
 * cross-process cache flush (another process cannot clean this one's dirty
 * lines).
 *
 * Write-through is only used for small surfaces: mapping the full-screen
 * buffers and large wallpaper/image stores through it made the whole UI
 * visibly slower.  surface-wt=1 forces it everywhere, surface-wb=1 forces
 * the old write-back mapping, and surface-wt-max=N sets the byte threshold
 * (default 256 KiB).
 */
static uint32_t yukino_surface_wt_max;
static int yukino_surface_cache_mode = -1;      /* 0 threshold, 1 all WT, 2 all WB */
static unsigned yukino_surface_cache_logged;

static IOOptionBits
yukino_surface_user_cache(uint32_t bytes)
{
	if (yukino_surface_cache_mode < 0) {
		int all_wt = 0, all_wb = 0;
		uint32_t maximum = 256u << 10;
		(void)PE_parse_boot_argn("surface-wt", &all_wt, sizeof(all_wt));
		(void)PE_parse_boot_argn("surface-wb", &all_wb, sizeof(all_wb));
		(void)PE_parse_boot_argn("surface-wt-max", &maximum, sizeof(maximum));
		yukino_surface_wt_max = maximum ? maximum : (256u << 10);
		yukino_surface_cache_mode = all_wb ? 2 : all_wt ? 1 : 0;
	}
	if (yukino_surface_cache_mode == 1)
		return kIOMapWriteThruCache;
	if (yukino_surface_cache_mode == 2)
		return kIOMapDefaultCache;
	return bytes && bytes <= yukino_surface_wt_max ? kIOMapWriteThruCache : kIOMapDefaultCache;
}

static uint32_t *
yukino_surface_seed(YukinoSurface *s)
{
	return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy() + YUKINO_SURFACE_STATE_SEED);
}

static uint32_t *yukino_surface_use(YukinoSurface *s)
{return (uint32_t *)((uint8_t *)s->state->getBytesNoCopy()+0x18);}

void YukinoSurface::beginDisplayUse()
{if(lk_surface_use_adjust(yukino_surface_use(this),1,1))panic("IOSurface display use overflow");}
void YukinoSurface::endDisplayUse()
{if(lk_surface_use_adjust(yukino_surface_use(this),1,-1))panic("IOSurface display use underflow");}

/* The platform GPU supplies the strong implementation. CPU-only builds have
 * no outstanding producer fence. A nonblocking poll keeps the display workloop
 * available for sleep/wake and vsync while a GPU frame is still being drawn. */
extern "C" __attribute__((weak,noinline)) bool pearl_surface_gpu_drawn(uint64_t *,uint64_t)
{return true;}
bool YukinoSurface::gpuReady()
{return pearl_surface_gpu_drawn(&maliSeq,0);}

/*
 * Assign a weak identity slot. Mappings, Mach send rights and pending display
 * frames each hold actual OSObject references. Lock held. Never reuse an id
 * merely because its last client mapping closed while a port is still live.
 */
static bool
yukino_surface_insert_locked(YukinoSurface *s)
{
	for (uint32_t n = 0; n < YUKINO_SURFACE_MAX_ID - 1; n++) {
		uint32_t id = yukino_surface_next_id;
		yukino_surface_next_id = id + 1 < YUKINO_SURFACE_MAX_ID ? id + 1 : 1;
		if (yukino_surface_table[id] == NULL) {
			s->id = id;
			yukino_surface_table[id] = s;
			*(uint64_t *)s->state->getBytesNoCopy() = id;   /* registry id */
			return true;
		}
	}
	return false;
}

YukinoSurface *
yukino_surface_copy(uint32_t id)
{
	YukinoSurface *s = NULL;
	if (id == 0 || id >= YUKINO_SURFACE_MAX_ID || yukino_surface_lock == NULL) {
		return NULL;
	}
	IOLockLock(yukino_surface_lock);
	s = yukino_surface_table[id];
    /* free() retires the weak pointer under this lock. Try-retain refuses an
     * object already marked dying; never resurrect it with retain(). */
    if(s != NULL && !s->taggedTryRetain(NULL))s=NULL;
	IOLockUnlock(yukino_surface_lock);
	return s;
}

/* The table lock; the framebuffer may publish a surface before the root starts. */
static bool
yukino_surface_init_lock(void)
{
	if (yukino_surface_lock == NULL) {
		IOLock *lock = IOLockAlloc();
        if(!lock)return false;
		if (!OSCompareAndSwapPtr(NULL, lock, &yukino_surface_lock)) {
			IOLockFree(lock);
		}
	}
    return true;
}

static YukinoSurface *
yukino_surface_alloc(void)
{
	if(!yukino_surface_init_lock())return NULL;
	YukinoSurface *s = OSTypeAlloc(YukinoSurface);
	if (s == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->state = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
	if (s->state == NULL) {
		s->release();
		return NULL;
	}
	bzero(s->state->getBytesNoCopy(), page_size);
	s->values=OSDictionary::withCapacity(4);
	if(!s->values){s->release();return NULL;}
	return s;
}

static bool
yukino_surface_publish(YukinoSurface *s)
{
	bool ok;
	IOLockLock(yukino_surface_lock);
	ok = yukino_surface_insert_locked(s);
	IOLockUnlock(yukino_surface_lock);
	return ok;
}

YukinoSurface *
yukino_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat)
{
	if(!phys || width==0 || height==0 || width>YUKINO_SURFACE_MAX_DIM || height>YUKINO_SURFACE_MAX_DIM ||
	   bytesPerRow<(uint64_t)width*4 || (uint64_t)bytesPerRow*height>YUKINO_SURFACE_MAX_ALLOC ||
	   phys>~0ULL-round_page((uint64_t)bytesPerRow*height))return NULL;
	YukinoSurface *s = yukino_surface_alloc();
	if (s == NULL) {
		return NULL;
	}
	s->width = width;
	s->height = height;
	s->bytesPerRow = bytesPerRow;
	s->bytesPerElement = 4;
	s->elementWidth = s->elementHeight = 1;
	s->pixelFormat = pixelFormat;
	s->allocSize = (uint32_t)round_page(bytesPerRow * height);
	s->memory = IOMemoryDescriptor::withPhysicalAddress(phys, s->allocSize, kIODirectionInOut);
	s->mapCache = kIOMapWriteCombineCache;
	if (s->memory == NULL || !yukino_surface_publish(s)) {
		s->release();
		return NULL;
	}
	return s;
}

/* Shared allocator for client surfaces and the cached default framebuffer.
 * The latter must never alias the physical scanout or its power-off fade. */
static IOReturn yukino_surface_storage(YukinoSurface *s)
{
    IOBufferMemoryDescriptor *mem=NULL;
    if((uint64_t)OSAddAtomic64(s->allocSize,(volatile SInt64 *)&yukino_surface_wired)+
       s->allocSize<=YUKINO_SURFACE_WIRED_MAX)
        mem=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
            kIODirectionInOut|kIOMemoryKernelUserShared,s->allocSize,page_size);
    if(!mem){
        OSAddAtomic64(-(SInt64)s->allocSize,(volatile SInt64 *)&yukino_surface_wired);
        return kIOReturnNoMemory;
    }
    bzero(mem->getBytesNoCopy(),s->allocSize);
    OSAddAtomic(1, (volatile SInt32 *)&yukino_surface_live);
    s->memory=mem;s->mapCache=yukino_surface_user_cache(s->allocSize);
    if(yukino_surface_cache_logged++<128)
        IOLog("YUKINO SURF: cache bytes=%u mode=%x\n",s->allocSize,(unsigned)s->mapCache);
    return yukino_surface_publish(s) ? kIOReturnSuccess:kIOReturnNoResources;
}

YukinoSurface *yukino_surface_create_buffer(uint32_t width,uint32_t height,
    uint32_t bytesPerRow,uint32_t pixelFormat)
{
    if(!width || !height || width>YUKINO_SURFACE_MAX_DIM || height>YUKINO_SURFACE_MAX_DIM ||
       bytesPerRow<(uint64_t)width*4 || (uint64_t)bytesPerRow*height>YUKINO_SURFACE_MAX_ALLOC)return NULL;
    YukinoSurface *s=yukino_surface_alloc();
    if(!s)return NULL;
    s->width=width;s->height=height;s->bytesPerRow=bytesPerRow;s->pixelFormat=pixelFormat;
    s->bytesPerElement=4;s->elementWidth=s->elementHeight=1;
    uint64_t bytes=(uint64_t)bytesPerRow*height;
    if(pixelFormat==0x42475241U)
        bytes=lk_surface_bgra_tile_allocation(width,height,bytesPerRow,0,bytes,YUKINO_SURFACE_MAX_ALLOC);
    s->allocSize=(uint32_t)round_page(bytes);
    if(yukino_surface_storage(s)!=kIOReturnSuccess){s->release();return NULL;}
    return s;
}

mach_port_name_t
yukino_surface_port_in_task(YukinoSurface *s, task_t task)
{
	mach_port_name_t name = 0;
	IOUserClient::copyPortNameForObjectInTask(task, s, &name);
	return name;
}

static uint32_t
yukino_dict_u32(OSDictionary *dict, const char *key, uint32_t def)
{
	OSNumber *n = OSDynamicCast(OSNumber, dict->getObject(key));
	return n != NULL ? (n->unsigned64BitValue()>0xffffffffULL ? 0xffffffffU:n->unsigned32BitValue()) : def;
}

static uint32_t
yukino_div_up(uint32_t a, uint32_t b)
{
	return b > 1 ? (a + b - 1) / b : a;
}

static uint32_t
yukino_row_bytes(uint32_t width, uint32_t ew, uint32_t bpe)
{
	uint64_t row = (uint64_t)yukino_div_up(width, ew) * bpe;
	return (uint32_t)((row + YUKINO_SURFACE_ROW_ALIGN - 1) & ~(uint64_t)(YUKINO_SURFACE_ROW_ALIGN - 1));
}

/* Geometry from the creation properties (IOSurface.h keys). */
static IOReturn
yukino_surface_layout(YukinoSurface *s, OSDictionary *props)
{
	uint64_t end;

	s->width = yukino_dict_u32(props, "IOSurfaceWidth", 0);
	s->height = yukino_dict_u32(props, "IOSurfaceHeight", 0);
	uint32_t bpe=yukino_dict_u32(props,"IOSurfaceBytesPerElement",4);
	uint32_t ew=yukino_dict_u32(props,"IOSurfaceElementWidth",1);
	uint32_t eh=yukino_dict_u32(props,"IOSurfaceElementHeight",1);
	if(!bpe || bpe>64 || !ew || ew>255 || !eh || eh>255)return kIOReturnBadArgument;
	s->bytesPerElement=(uint16_t)bpe;s->elementWidth=(uint8_t)ew;s->elementHeight=(uint8_t)eh;
	s->pixelFormat = yukino_dict_u32(props, "IOSurfacePixelFormat", 0);
	/* CoreGraphics / WebKit software paths draw 32-bit BGRA into wide-color
	 * opaque 'w30r'/'l10r'/'w30R' surfaces; normalizing to 'BGRA' at creation
	 * keeps writer and Metal compositor in agreement (no BGR10_XR red/pink shift). */
	if (s->pixelFormat == 0x77333072U || s->pixelFormat == 0x6c313072U ||
	    s->pixelFormat == 0x77333052U) {
		s->pixelFormat = 0x42475241U;
	}
	s->cacheMode = yukino_dict_u32(props, "IOSurfaceCacheMode", 0);
	s->offset = yukino_dict_u32(props, "IOSurfaceOffset", 0);
	if (s->width > YUKINO_SURFACE_MAX_DIM || s->height > YUKINO_SURFACE_MAX_DIM ||
	    s->bytesPerElement > 64 || s->elementWidth == 0 || s->elementHeight == 0) {
		return kIOReturnBadArgument;
	}
	s->bytesPerRow = yukino_dict_u32(props, "IOSurfaceBytesPerRow",
	    yukino_row_bytes(s->width, s->elementWidth, s->bytesPerElement));
	if (s->bytesPerRow < (uint64_t)yukino_div_up(s->width, s->elementWidth) * s->bytesPerElement) {
		return kIOReturnBadArgument;
	}
	end = (uint64_t)s->offset + (uint64_t)s->bytesPerRow * yukino_div_up(s->height, s->elementHeight);

	OSArray *planes = OSDynamicCast(OSArray, props->getObject("IOSurfacePlaneInfo"));
	s->planeCount = 0;
	if (planes != NULL) {
		uint64_t next = s->offset;
		if (planes->getCount() > YUKINO_SURFACE_MAX_PLANES) {
			return kIOReturnBadArgument;
		}
		for (unsigned int i = 0; i < planes->getCount(); i++) {
			OSDictionary *pd = OSDynamicCast(OSDictionary, planes->getObject(i));
			struct yukino_surface_plane *p = &s->planes[i];
			if (pd == NULL) {
				return kIOReturnBadArgument;
			}
			p->width = yukino_dict_u32(pd, "IOSurfacePlaneWidth", s->width);
			p->height = yukino_dict_u32(pd, "IOSurfacePlaneHeight", s->height);
			bpe=yukino_dict_u32(pd,"IOSurfacePlaneBytesPerElement",1);
			ew=yukino_dict_u32(pd,"IOSurfacePlaneElementWidth",1);
			eh=yukino_dict_u32(pd,"IOSurfacePlaneElementHeight",1);
			if(!bpe || bpe>64 || !ew || ew>255 || !eh || eh>255)return kIOReturnBadArgument;
			p->bytesPerElement=(uint16_t)bpe;p->elementWidth=(uint8_t)ew;p->elementHeight=(uint8_t)eh;
			if (p->width > YUKINO_SURFACE_MAX_DIM || p->height > YUKINO_SURFACE_MAX_DIM ||
			    p->bytesPerElement > 64 || p->elementWidth == 0 || p->elementHeight == 0) {
				return kIOReturnBadArgument;
			}
			p->bytesPerRow = yukino_dict_u32(pd, "IOSurfacePlaneBytesPerRow",
			    yukino_row_bytes(p->width, p->elementWidth, p->bytesPerElement));
			uint64_t needed=(uint64_t)p->bytesPerRow*yukino_div_up(p->height,p->elementHeight);
			if(p->bytesPerRow<(uint64_t)yukino_div_up(p->width,p->elementWidth)*p->bytesPerElement ||
			   needed>YUKINO_SURFACE_MAX_ALLOC || next>YUKINO_SURFACE_MAX_ALLOC)return kIOReturnBadArgument;
			p->offset = yukino_dict_u32(pd, "IOSurfacePlaneOffset", (uint32_t)next);
			p->size = yukino_dict_u32(pd, "IOSurfacePlaneSize",
			    (uint32_t)needed);
			if(p->size<needed)return kIOReturnBadArgument;
			next = round_page((uint64_t)p->offset + p->size);
			if ((uint64_t)p->offset + p->size > end) {
				end = (uint64_t)p->offset + p->size;
			}
		}
		s->planeCount = planes->getCount();
	}

	uint64_t alloc = yukino_dict_u32(props, "IOSurfaceAllocSize", 0);
	if (alloc < end) {
		alloc = end;
	}
    /* Only plain, dedicated BGRA surfaces own these spare bytes. Planar and
     * packed layouts retain their exact allocations. The extra rows are
     * reported in allocSize so the GPU import can validate its real bound. */
    if (!s->planeCount && s->pixelFormat==0x42475241U &&
        s->bytesPerElement==4 && s->elementWidth==1 && s->elementHeight==1)
        alloc=lk_surface_bgra_tile_allocation(s->width,s->height,s->bytesPerRow,
            s->offset,alloc,YUKINO_SURFACE_MAX_ALLOC);
	alloc = round_page(alloc);
	if (alloc == 0 || alloc > YUKINO_SURFACE_MAX_ALLOC) {
		return kIOReturnNoMemory;
	}
	s->allocSize = (uint32_t)alloc;
	return kIOReturnSuccess;
}

/* Per-client mapping of one surface. */
class YukinoSurfaceRef : public OSObject {
	OSDeclareDefaultStructors(YukinoSurfaceRef);

public:
	YukinoSurface *surface;
	IOMemoryMap  *data;
	IOMemoryMap  *state;
	bool          detached;
    uint8_t       useCategories;

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;
};

static void yukino_surface_mapping_remove(YukinoSurfaceRef *ref);

OSDefineMetaClassAndStructors(YukinoSurfaceRef, OSObject);

/*
 * Reverse map from a client's surface mapping to the surface.  The GPU's
 * host-BO import gets the address the Metal client passes (IOSurface's user
 * mapping), but that mapping's cache mode makes the generic address-range
 * wire fail.  Looking the mapping up here lets the GPU use the surface's own
 * IOMemoryDescriptor instead: the same physical pages, no copy and no UPL
 * over a cache-mode mapping.
 *
 * Entries are added and removed with the reference that owns the mapping, so
 * a surface pointer is valid while its entry exists.  Protected by
 * yukino_surface_lock, like the id table.
 */
#define YUKINO_SURFACE_MAP_LIMIT 512u

struct yukino_surface_mapping {
	YukinoSurfaceRef *ref;
	task_t            task;
	mach_vm_address_t address;
	mach_vm_size_t    length;
	YukinoSurface    *surface;
};

static struct yukino_surface_mapping gSurfaceMappings[YUKINO_SURFACE_MAP_LIMIT];

static void
yukino_surface_mapping_add(YukinoSurfaceRef *ref, task_t task)
{
	if (yukino_surface_lock == NULL || ref == NULL || ref->data == NULL) {
		return;
	}
	IOLockLock(yukino_surface_lock);
	for (unsigned int i = 0; i < YUKINO_SURFACE_MAP_LIMIT; i++) {
		if (gSurfaceMappings[i].ref != NULL) {
			continue;
		}
		gSurfaceMappings[i].ref = ref;
		gSurfaceMappings[i].task = task;
		gSurfaceMappings[i].address = (mach_vm_address_t)ref->data->getAddress();
		gSurfaceMappings[i].length = (mach_vm_size_t)ref->data->getLength();
		gSurfaceMappings[i].surface = ref->surface;
		break;
	}
	IOLockUnlock(yukino_surface_lock);
}

static void
yukino_surface_mapping_remove(YukinoSurfaceRef *ref)
{
	if (yukino_surface_lock == NULL || ref == NULL) {
		return;
	}
	IOLockLock(yukino_surface_lock);
	for (unsigned int i = 0; i < YUKINO_SURFACE_MAP_LIMIT; i++) {
		if (gSurfaceMappings[i].ref == ref) {
			bzero(&gSurfaceMappings[i], sizeof(gSurfaceMappings[i]));
			break;
		}
	}
	IOLockUnlock(yukino_surface_lock);
}

YukinoSurface *
yukino_surface_for_address(task_t task, mach_vm_address_t address,
    mach_vm_size_t size, mach_vm_address_t *base)
{
	YukinoSurface *result = NULL;

	if (task == TASK_NULL || size == 0 || yukino_surface_lock == NULL ||
	    address > ~(mach_vm_address_t)0 - size) {
		return NULL;
	}
	IOLockLock(yukino_surface_lock);
	for (unsigned int i = 0; i < YUKINO_SURFACE_MAP_LIMIT; i++) {
		struct yukino_surface_mapping *entry = &gSurfaceMappings[i];
		if (entry->ref == NULL || entry->task != task || size > entry->length) {
			continue;
		}
		if (address < entry->address || address - entry->address > entry->length - size) {
			continue;
		}
		if (entry->surface != NULL && entry->surface->taggedTryRetain(NULL)) {
			result = entry->surface;
			if (base != NULL) {
				*base = entry->address;
			}
			break;
		}
	}
	IOLockUnlock(yukino_surface_lock);
	return result;
}

void
yukino_surface_probe_address(task_t task, mach_vm_address_t address,
    mach_vm_size_t size, struct yukino_surface_address_probe *out)
{
	if (out == NULL) return;
	bzero(out, sizeof(*out));
	if (task == TASK_NULL || size == 0 || yukino_surface_lock == NULL ||
	    address > ~(mach_vm_address_t)0 - size) return;
	const mach_vm_address_t end = address + size;
	IOLockLock(yukino_surface_lock);
	for (unsigned int i = 0; i < YUKINO_SURFACE_MAP_LIMIT; i++) {
		struct yukino_surface_mapping *entry = &gSurfaceMappings[i];
		if (entry->ref == NULL) continue;
		out->occupied++;
		if (entry->task != task) continue;
		out->task_entries++;
		if (entry->length == 0 ||
		    entry->address > ~(mach_vm_address_t)0 - entry->length) continue;
		const mach_vm_address_t entry_end = entry->address + entry->length;
		if (address >= entry_end || entry->address >= end) continue;
		out->overlapping++;
		const bool covers = address >= entry->address && end <= entry_end;
		if (covers) out->covering++;
		/* Prefer a covering entry; copy numbers while the owner is protected. */
		if (out->overlapping == 1 || (covers && out->covering == 1)) {
			out->base = entry->address;
			out->length = entry->length;
			out->surface_id = out->alloc_size = out->pixel_format = out->cache_mode = 0;
			if (entry->surface != NULL) {
				out->surface_id = entry->surface->id;
				out->alloc_size = entry->surface->allocSize;
				out->pixel_format = entry->surface->pixelFormat;
				out->cache_mode = entry->surface->cacheMode;
			}
		}
	}
	IOLockUnlock(yukino_surface_lock);
}

void
YukinoSurfaceRef::free()
{
	yukino_surface_mapping_remove(this);
	OSSafeReleaseNULL(data);
	OSSafeReleaseNULL(state);
	if (surface != NULL) {
		for(unsigned category=0;category<2;++category) {
			if(useCategories&(1U<<category)) {
				(void)lk_surface_use_adjust(yukino_surface_use(surface),category,-1);
			}
		}
		surface->release();
		surface = NULL;
	}
	OSObject::free();
}

class IOCoreSurfaceRoot : public IOService {
	OSDeclareDefaultStructors(IOCoreSurfaceRoot);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOCoreSurfaceRoot, IOService);

bool
IOCoreSurfaceRoot::start(IOService *provider)
{
	int enabled=0;
	if (!PE_parse_boot_argn("yukino-gui",&enabled,sizeof(enabled)) || enabled!=1 || !IOService::start(provider)) {
		return false;
	}
	if(!yukino_surface_init_lock())return false;
	setProperty(kIOUserClientClassKey, "IOSurfaceRootUserClient");
	registerService();
	IOLog("YUKINO SURF: IOCoreSurfaceRoot registered\n");
	return true;
}

class IOSurfaceRootUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOSurfaceRootUserClient);

	task_t   fTask;
	IOLock  *fLock;
	OSArray *fRefs;

	YukinoSurfaceRef *findRef(uint32_t id, unsigned int *index, bool detached = false);
	IOReturn addRef(YukinoSurface *s, YukinoSurfaceRef **refOut, bool *existing);
	IOReturn returnSurface(YukinoSurface *s, IOExternalMethodArguments *args);
	IOReturn create(IOExternalMethodArguments *args);

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	void free() APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;

    IOReturn trapIncrementUse(void *id, void *category, void *, void *, void *, void *);
    IOReturn trapDecrementUse(void *id, void *category, void *, void *, void *, void *);
    IOReturn changeUse(uint32_t id,unsigned category,bool increment);
	IOReturn attachments(uint32_t selector,IOExternalMethodArguments *args);
	IOReturn trapLock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapUnlock(void *id, void *options, void *seedOut, void *, void *, void *);
	IOReturn trapDetach(void *id, void *, void *, void *, void *, void *);
	IOReturn trapRelease(void *id, void *, void *, void *, void *, void *);
};

OSDefineMetaClassAndStructors(IOSurfaceRootUserClient, IOUserClient);

static uint64_t yukino_surf_logged;      /* selectors / traps already logged (< 64) */

static void
yukino_surf_log_once(const char *what, uint32_t n)
{
	uint32_t bit = (what[0] == 't' ? 48 : 0) + n;
	if (bit >= 64 || (__atomic_fetch_or(&yukino_surf_logged,1ULL<<bit,__ATOMIC_RELAXED)&(1ULL<<bit))) {
		return;
	}
	char name[32];
	proc_selfname(name, sizeof(name));
	IOLog("YUKINO SURF: %s %s %u\n", name, what, n);
}

bool
IOSurfaceRootUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (type || !owningTask || !IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fLock = IOLockAlloc();
	fRefs = OSArray::withCapacity(16);
	return fLock != NULL && fRefs != NULL;
}

void
IOSurfaceRootUserClient::free()
{
	OSSafeReleaseNULL(fRefs);
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOSurfaceRootUserClient::clientClose(void)
{
	IOLockLock(fLock);
	fRefs->flushCollection();
	IOLockUnlock(fLock);
	terminate();
	return kIOReturnSuccess;
}

/* Lock held. */
YukinoSurfaceRef *
IOSurfaceRootUserClient::findRef(uint32_t id, unsigned int *index, bool detached)
{
	for (unsigned int i = 0; i < fRefs->getCount(); i++) {
		YukinoSurfaceRef *ref = (YukinoSurfaceRef *)fRefs->getObject(i);
		if (ref->surface->id == id && ref->detached == detached) {
			if (index != NULL) {
				*index = i;
			}
			return ref;
		}
	}
	return NULL;
}

/*
 * Count one more create/lookup of s by this client, mapping it into the
 * task the first time. The mapping owns a strong surface reference.
 *
 * A lookup of a surface this client already has maps nothing and counts
 * nothing (*existing): IOSurface.framework then gets base address -1 in the
 * lock result and reuses its cached IOSurfaceClient. Counting it instead
 * made the framework build a second client for the same id; releasing that
 * one (traps 4 + 5) unmapped the memory under the first (backboardd
 * snapshot crash in CGDataProviderCreateWithData).
 */
IOReturn
IOSurfaceRootUserClient::addRef(YukinoSurface *s, YukinoSurfaceRef **refOut, bool *existing)
{
	*existing = false;
	IOLockLock(fLock);
	YukinoSurfaceRef *ref = findRef(s->id, NULL);
	if (ref != NULL && ref->surface == s) {
		ref->retain();
		IOLockUnlock(fLock);
		*refOut = ref;
		*existing = true;
		return kIOReturnSuccess;
	}
	IOLockUnlock(fLock);

	ref = OSTypeAlloc(YukinoSurfaceRef);
	if (ref == NULL || !ref->init()) {
		OSSafeReleaseNULL(ref);
		return kIOReturnNoMemory;
	}
	s->retain();
	ref->surface = s;
	ref->detached = false;
	ref->data = s->memory->createMappingInTask(fTask, 0, kIOMapAnywhere | s->mapCache);
	ref->state = s->state->createMappingInTask(fTask, 0, kIOMapAnywhere | kIOMapReadOnly);
	if (ref->data == NULL || ref->state == NULL) {
		ref->release();
		return kIOReturnVMError;
	}
	yukino_surface_mapping_add(ref, fTask);
	IOLockLock(fLock);
	YukinoSurfaceRef *raced = findRef(s->id, NULL);
	if (raced != NULL && raced->surface == s) {
		/* Another thread mapped it meanwhile: reuse its client, drop ours. */
		raced->retain();
		*existing=true;
		IOLockUnlock(fLock);
		ref->release();
		*refOut = raced;
		return kIOReturnSuccess;
	}
	if(!fRefs->setObject(ref)){
		IOLockUnlock(fLock);ref->release();return kIOReturnNoMemory;
	}
	IOLockUnlock(fLock);
	/* Creation retain belongs to returnSurface until result serialization. */
	*refOut = ref;
	return kIOReturnSuccess;
}

static void
put32(uint8_t *p, uint32_t off, uint32_t v)
{
	memcpy(p + off, &v, 4);
}

static void
put64(uint8_t *p, uint32_t off, uint64_t v)
{
	memcpy(p + off, &v, 8);
}

/* IOSurface.framework's lock result (copied to IOSurfaceClient + 0x68). */
static void
yukino_surface_fill_result(YukinoSurface *s, YukinoSurfaceRef *ref, uint8_t *out)
{
	bzero(out, YUKINO_SURFACE_RESULT_SIZE);
	put64(out, 0x00, ref->data->getAddress());
	put64(out, 0x08, ref->state->getAddress());
	put64(out, 0x10, ref->state->getAddress() + YUKINO_SURFACE_TIMESTAMPS);
	put32(out, 0x18, s->id);
	put32(out, 0x1c, s->allocSize);
	put32(out, 0x20, s->width);
	put32(out, 0x24, s->height);
	put32(out, 0x28, s->bytesPerRow);
	put32(out, 0x2c, s->offset);
	put32(out, 0x30, s->pixelFormat);
	put32(out, 0x34, s->allocSize);
	put32(out, 0x38, s->planeCount);
	memcpy(out + 0x40, &s->bytesPerElement, 2);
	out[0x42] = s->elementWidth;
	out[0x43] = s->elementHeight;
	put32(out, 0x44, s->cacheMode);
	put32(out, 0x50, s->parentID);
	put32(out, 0x54, 1);
	for (uint32_t i = 0; i < s->planeCount; i++) {
		uint8_t *p = out + 0x68 + i * 0x80;
		const struct yukino_surface_plane *pl = &s->planes[i];
		put32(p, 0x00, pl->width);
		put32(p, 0x04, pl->height);
		put32(p, 0x08, pl->bytesPerRow);
		put32(p, 0x0c, pl->offset);
		put32(p, 0x14, pl->size);
		memcpy(p + 0x18, &pl->bytesPerElement, 2);
		p[0x1a] = pl->elementWidth;
		p[0x1b] = pl->elementHeight;
	}
}

static IOReturn
yukino_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		if(args->structureOutputDescriptor->writeBytes(0,buf,len)!=len)return kIOReturnVMError;
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/* Map s for this client and answer with its lock result. Caller retains s. */
IOReturn
IOSurfaceRootUserClient::returnSurface(YukinoSurface *s, IOExternalMethodArguments *args)
{
	YukinoSurfaceRef *ref = NULL;
	bool existing = false;
	IOReturn ret = addRef(s, &ref, &existing);
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	uint8_t *out = (uint8_t *)IOMallocZeroData(YUKINO_SURFACE_RESULT_SIZE);
	if (out == NULL) {
		ret = kIOReturnNoMemory;
	} else {
		yukino_surface_fill_result(s, ref, out);
		/* IOSurfaceClientLookupFromMachPort treats -1 as a cached-client reply.
		 * Returning its real address again constructs a second IOSurfaceClient
		 * for one kernel mapping; releasing either invalidates the other's state
		 * page (GetBulkAttachments reads it directly, without a kernel call). */
		if (existing) put64(out, 0x00, ~0ULL);
		ret = yukino_struct_out(args, out, YUKINO_SURFACE_RESULT_SIZE);
		IOFreeData(out, YUKINO_SURFACE_RESULT_SIZE);
	}
	if (ret != kIOReturnSuccess && !existing) {
		/* Remove this exact mapping: an older detached client of the same id
		 * may still be waiting for trap 5. The local retain defers destruction. */
		IOLockLock(fLock);
		for (unsigned i = 0; i < fRefs->getCount(); ++i) {
			if (fRefs->getObject(i) == ref) { fRefs->removeObject(i); break; }
		}
		IOLockUnlock(fLock);
	}
	ref->release();
	if (ret == kIOReturnSuccess && existing) {
		static uint32_t reused;
		if (__atomic_fetch_add(&reused, 1, __ATOMIC_RELAXED) < 8)
			IOLog("YUKINO SURF: cached client reused id=%u\n", s->id);
	}
	return ret;
}

IOReturn
IOSurfaceRootUserClient::create(IOExternalMethodArguments *args)
{
	const char *buf = (const char *)args->structureInput;
	uint32_t len = args->structureInputSize;
	if(len>YUKINO_SURFACE_MAX_PROPS)return kIOReturnBadArgument;
	char *copy = NULL;
	IOReturn ret;

	if (args->structureInputDescriptor != NULL) {
		if(args->structureInputDescriptor->getLength()>YUKINO_SURFACE_MAX_PROPS)return kIOReturnBadArgument;
		len = (uint32_t)args->structureInputDescriptor->getLength();
		if (len == 0 || len > YUKINO_SURFACE_MAX_PROPS) {
			return kIOReturnBadArgument;
		}
		YukinoUserMemory input(args->structureInputDescriptor, kIODirectionOut);
		if (input.status() != kIOReturnSuccess) return input.status();
		copy = (char *)IOMallocData(len);
		if (copy == NULL) {
			return kIOReturnNoMemory;
		}
		if(args->structureInputDescriptor->readBytes(0,copy,len)!=len){IOFreeData(copy,len);return kIOReturnVMError;}
		buf = copy;
	}
	OSObject *obj = (buf != NULL && len > 0) ? OSUnserializeXML(buf, len) : NULL;
	if (copy != NULL) {
		IOFreeData(copy, len);
	}
	OSDictionary *props = OSDynamicCast(OSDictionary, obj);
	if (props == NULL) {
		OSSafeReleaseNULL(obj);
		IOLog("YUKINO SURF: create: bad property dictionary (%u bytes)\n", len);
		return kIOReturnBadArgument;
	}

	YukinoSurface *s = yukino_surface_alloc();
	if (s == NULL) {
		props->release();
		return kIOReturnNoMemory;
	}
	s->parentID = args->scalarInputCount > 0 ? (uint32_t)args->scalarInput[0] : 0;
	ret = yukino_surface_layout(s, props);
	if (ret == kIOReturnSuccess) {
        ret=yukino_surface_storage(s);
	}
	if (ret != kIOReturnSuccess || __atomic_fetch_add(&yukino_surface_creates_logged,1,__ATOMIC_RELAXED)<64) {
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("YUKINO SURF: %s create id %u %ux%u fmt 0x%x bpe %u bpr %u planes %u size %u keys %u -> 0x%x\n",
		    name, s->id, s->width, s->height, s->pixelFormat, s->bytesPerElement,
		    s->bytesPerRow, s->planeCount, s->allocSize, props->getCount(), ret);
	}
	props->release();
	if (ret != kIOReturnSuccess) {
		s->release();
		return ret;
	}
	ret = returnSurface(s, args);   /* maps or reuses the creator's surface */
	s->release();
	return ret;
}

static YukinoSurface *yukino_surface_held(IOLock *,OSArray *,uint32_t);

/* iOS 16.7 attachment wire ABI: normal values + generation and bulk fields in
 * the read-only state page. No user pointer or arbitrary state-page offset is
 * accepted. A client must already own a mapping of the named surface. */
IOReturn
IOSurfaceRootUserClient::attachments(uint32_t selector,IOExternalMethodArguments *a)
{
    if(a->structureInputDescriptor || !a->structureInput || a->structureInputSize<8 ||
       a->structureInputSize>YUKINO_SURFACE_MAX_PROPS)return kIOReturnBadArgument;
    const uint8_t *in=(const uint8_t *)a->structureInput;uint32_t id;
    if(selector==27){if(a->structureInputSize!=0x88)return kIOReturnBadArgument;memcpy(&id,in+0x80,4);}
    else memcpy(&id,in,4);
    YukinoSurface *s=yukino_surface_held(fLock,fRefs,id);
    if(!s)return kIOReturnNotFound;
    IOReturn status=kIOReturnSuccess;OSObject *object=NULL;
    if(selector==9){object=OSUnserializeXML((const char *)in+8,a->structureInputSize-8);
        if(!object){s->release();return kIOReturnBadArgument;}}
    IOLockLock(yukino_surface_lock);
    uint8_t *state=(uint8_t *)s->state->getBytesNoCopy();uint32_t generation;
    memcpy(&generation,state+0x20,4);
    if(selector==27){
        uint64_t valid,mask;memcpy(&valid,in+0x70,8);memcpy(&mask,in+0x78,8);
        const unsigned offsets[]={0,32,48,56,57,58,59,60,61,62,63,64,88,92,100};
        const unsigned sizes[]={32,16,8,1,1,1,1,1,1,1,1,24,4,8,1};
        if(valid>0x70 || mask&~0x7fffULL)status=kIOReturnBadArgument;
        for(unsigned i=0;status==kIOReturnSuccess && i<15;++i)
            if((mask&(1ULL<<i)) && offsets[i]+sizes[i]>valid)status=kIOReturnBadArgument;
        if(status==kIOReturnSuccess)for(unsigned i=0;i<15;++i)
            if(mask&(1ULL<<i))memcpy(state+0x30+offsets[i],in+offsets[i],sizes[i]);
    }else if(selector==10){
        OSSerialize *serial=OSSerialize::withCapacity(256);
        if(!serial || !s->values->serialize(serial) || serial->getLength()>YUKINO_SURFACE_MAX_PROPS-8)
            status=kIOReturnNoMemory;
        else{
            unsigned size=serial->getLength()+8;uint8_t *out=(uint8_t *)IOMallocZeroData(size);
            if(!out)status=kIOReturnNoMemory;
            else{memcpy(out+4,&generation,4);memcpy(out+8,serial->text(),size-8);
                status=yukino_struct_out(a,out,size);IOFreeData(out,size);}
        }
        OSSafeReleaseNULL(serial);
    }else{
        OSDictionary *next=OSDictionary::withDictionary(s->values);
        if(!next)status=kIOReturnNoMemory;
        else if(selector==9){
            OSArray *array=OSDynamicCast(OSArray,object);
            OSString *key=array && array->getCount()==2 ? OSDynamicCast(OSString,array->getObject(1)):NULL;
            OSDictionary *dict=array && array->getCount()==1 ? OSDynamicCast(OSDictionary,array->getObject(0)):NULL;
            if(key && key->getLength()<=128){if(!next->setObject(key,array->getObject(0)))status=kIOReturnNoMemory;}
            else if(dict){if(!next->merge(dict))status=kIOReturnNoMemory;}
            else status=kIOReturnBadArgument;
        }else if(selector==11){
            const char *key=(const char *)in+8;unsigned length=a->structureInputSize-8;
            if(!length || length>129 || key[length-1] || strnlen(key,length)!=length-1)status=kIOReturnBadArgument;
            else if(length==1)next->flushCollection();else next->removeObject(key);
        }
        OSSerialize *serial=status==kIOReturnSuccess ? OSSerialize::withCapacity(256):NULL;
        if(status==kIOReturnSuccess && (!serial || next->getCount()>256 || !next->serialize(serial) ||
                                      serial->getLength()>YUKINO_SURFACE_MAX_PROPS-8))status=kIOReturnNoMemory;
        if(status==kIOReturnSuccess){
            generation=(generation+2)|1;uint32_t size=serial->getLength();
            memcpy(state+0x20,&generation,4);memcpy(state+0x28,&size,4);
            OSSafeReleaseNULL(s->values);s->values=next;next=NULL;
            status=yukino_struct_out(a,&generation,4);
        }
        OSSafeReleaseNULL(serial);OSSafeReleaseNULL(next);
    }
    IOLockUnlock(yukino_surface_lock);OSSafeReleaseNULL(object);s->release();return status;
}

IOReturn
IOSurfaceRootUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	if(!args || args->asyncWakePort || args->scalarInputCount>8 || args->scalarOutputCount>8 ||
           (args->scalarInputCount && !args->scalarInput) || (args->scalarOutputCount && !args->scalarOutput) ||
           args->structureOutputSize>YUKINO_SURFACE_MAX_PROPS ||
           (args->structureOutputDescriptor && args->structureOutputDescriptor->getLength()>YUKINO_SURFACE_MAX_PROPS))return kIOReturnBadArgument;
        YukinoUserMemory output(args->structureOutputDescriptor, kIODirectionIn);
        if (output.status() != kIOReturnSuccess) return output.status();
        uint64_t arg0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case 9:case 10:case 11:case 27:return attachments(selector,args);
	case kYukinoSurfaceLimits: {
		uint8_t limits[0x18] = { 0 };
		put32(limits, 0x0, YUKINO_SURFACE_ROW_ALIGN - 1);
		put32(limits, 0x4, YUKINO_SURFACE_ROW_ALIGN - 1);
		limits[0x16] = 1;
		yukino_surf_log_once("sel", selector);
		return yukino_struct_out(args, limits, sizeof(limits));
	}
	case kYukinoSurfaceCreate:
		return create(args);
	case kYukinoSurfaceLookup: {
		YukinoSurface *s = yukino_surface_copy((uint32_t)arg0);
		IOReturn ret = kIOReturnNotFound;
		if (s != NULL) {
			ret = returnSurface(s, args);
			s->release();
		}
		yukino_surf_log_once("sel", selector);
		return ret;
	}
	case kYukinoSurfaceLookupFromPort: {
		OSObject *obj = NULL;
		IOReturn ret = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)arg0, &obj);
		YukinoSurface *s = OSDynamicCast(YukinoSurface, obj);
		if (ret == kIOReturnSuccess) {
			ret = s != NULL ? returnSurface(s, args) : kIOReturnBadArgument;
		}
		OSSafeReleaseNULL(obj);
		yukino_surf_log_once("sel", selector);
		return ret;
	}
	case kYukinoSurfaceCreatePort: {
		YukinoSurface *s = yukino_surface_copy((uint32_t)arg0);
		if (s == NULL || args->scalarOutputCount < 1) {
			OSSafeReleaseNULL(s);
			return kIOReturnNotFound;
		}
		args->scalarOutput[0] = yukino_surface_port_in_task(s, fTask);
		args->scalarOutputCount = 1;
		s->release();
		yukino_surf_log_once("sel", selector);
		return kIOReturnSuccess;
	}
	default:
                yukino_surf_log_once("unsupported",selector);
                return kIOReturnUnsupported;
	}
}

IOReturn
IOSurfaceRootUserClient::changeUse(uint32_t id,unsigned category,bool increment)
{
    if(category>1)return kIOReturnBadArgument;
    IOLockLock(fLock);
    YukinoSurfaceRef *ref=findRef(id,NULL);
    IOReturn ret=kIOReturnNotFound;
    if(ref){
        unsigned bit=1U<<category;
        if(((ref->useCategories&bit)!=0)==increment)ret=kIOReturnBadArgument;
        else if(lk_surface_use_adjust(yukino_surface_use(ref->surface),category,increment ? 1:-1))
            ret=kIOReturnBadArgument;
        else {ref->useCategories^=bit;ret=kIOReturnSuccess;}
    }
    IOLockUnlock(fLock);
    return ret;
}

IOReturn IOSurfaceRootUserClient::trapIncrementUse(void *id,void *category,void *,void *,void *,void *)
{return changeUse((uint32_t)(uintptr_t)id,(unsigned)(uintptr_t)category,true);}
IOReturn IOSurfaceRootUserClient::trapDecrementUse(void *id,void *category,void *,void *,void *,void *)
{return changeUse((uint32_t)(uintptr_t)id,(unsigned)(uintptr_t)category,false);}

static IOReturn
yukino_surface_seed_out(YukinoSurface *s, void *seedOut, bool bump)
{
	uint32_t seed = bump ? OSIncrementAtomic((volatile SInt32 *)yukino_surface_seed(s)) + 1 :
	    *yukino_surface_seed(s);
	if (seedOut != NULL && copyout_atomic32(seed, (user_addr_t)seedOut) != 0) {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

/* Retained surface this client created or looked up, or NULL. */
static YukinoSurface *
yukino_surface_held(IOLock *lock, OSArray *refs, uint32_t id)
{
	YukinoSurface *s = NULL;
	IOLockLock(lock);
	for (unsigned int i = 0; i < refs->getCount(); i++) {
		YukinoSurfaceRef *ref = (YukinoSurfaceRef *)refs->getObject(i);
		if (ref->surface->id == id && !ref->detached) {
			s = ref->surface;
			s->retain();
			break;
		}
	}
	IOLockUnlock(lock);
	return s;
}

/* The Mali is not coherent with the CPU: a client locking a surface to read
 * what the GPU wrote must not see the line the CPU still has.  The display
 * composition path flushes too; a client's IOSurfaceLock is its own handover. */
extern "C" void FlushPoC_DcacheRegion(vm_offset_t, size_t);
static uint32_t yukino_surface_lock_sync_logged;

IOReturn
IOSurfaceRootUserClient::trapLock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	YukinoSurface *s = yukino_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	/* Cache maintenance cannot complete a GPU producer. Do not expose its
	 * partially written contents to CPU snapshots or effect readbacks. The
	 * retained surface survives the wait; fLock is no longer held here. */
	uint64_t pending = __atomic_load_n(&s->maliSeq, __ATOMIC_ACQUIRE);
	uint64_t wait = ((uintptr_t)options & kIOSurfaceLockAvoidSync) ? 0 :
	    YUKINO_SURFACE_LOCK_WAIT_MS;
	bool ready = pearl_surface_gpu_drawn(&s->maliSeq, wait);
	if (pending && __atomic_fetch_add(&yukino_surface_lock_sync_logged, 1,
	    __ATOMIC_RELAXED) < 16)
		IOLog("YUKINO SURF: CPU lock producer id=%u options=%lx wait-ms=%llu ready=%u\n",
		    s->id, (unsigned long)(uintptr_t)options,
		    (unsigned long long)wait, ready);
	if (!ready) {
		s->release();
		return kIOReturnCannotLock;
	}
	uintptr_t pixels = s->kernelAddress();
	if (pixels != 0 && s->allocSize != 0) {
		FlushPoC_DcacheRegion((vm_offset_t)pixels, s->allocSize);
	}
	IOReturn ret = yukino_surface_seed_out(s, seedOut, false);
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapUnlock(void *id, void *options, void *seedOut,
    void *, void *, void *)
{
	YukinoSurface *s = yukino_surface_held(fLock, fRefs, (uint32_t)(uintptr_t)id);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	IOReturn ret = yukino_surface_seed_out(s, seedOut,
	    !((uintptr_t)options & kIOSurfaceLockReadOnly));
	s->release();
	return ret;
}

IOReturn
IOSurfaceRootUserClient::trapDetach(void *id, void *, void *, void *, void *, void *)
{
	IOLockLock(fLock);
	YukinoSurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, NULL);
	if (ref != NULL) ref->detached = true;
	IOLockUnlock(fLock);
	return ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
}

/* IOSurfaceClientRelease calls trap 4 while holding its cache lock, then
 * releases that lock and calls trap 5 after its cleanup callbacks. Keep both
 * mappings until trap 5. A concurrent lookup must get a fresh mapping, and
 * the old client's final release must not remove that new active client.
 * A failed userspace constructor calls trap 5 without first detaching. */
IOReturn
IOSurfaceRootUserClient::trapRelease(void *id, void *, void *, void *, void *, void *)
{
	unsigned int index;
	IOLockLock(fLock);
	YukinoSurfaceRef *ref = findRef((uint32_t)(uintptr_t)id, &index, true);
	if (ref == NULL) ref = findRef((uint32_t)(uintptr_t)id, &index);
	if (ref != NULL) {
		ref->retain();
		fRefs->removeObject(index);
	}
	IOLockUnlock(fLock);
	IOReturn ret = ref != NULL ? kIOReturnSuccess : kIOReturnNotFound;
	OSSafeReleaseNULL(ref);
	return ret;
}

static IOExternalTrap yukino_surface_traps[] = {
	[kYukinoSurfaceTrapIncrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapIncrementUse },
	[kYukinoSurfaceTrapDecrementUse]  = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapDecrementUse },
	[kYukinoSurfaceTrapLock]          = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapLock },
	[kYukinoSurfaceTrapUnlock]        = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapUnlock },
	[kYukinoSurfaceTrapDetach]        = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapDetach },
	[kYukinoSurfaceTrapRelease]       = { NULL, (IOTrap) & IOSurfaceRootUserClient::trapRelease },
};

IOExternalTrap *
IOSurfaceRootUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	if (index >= sizeof(yukino_surface_traps) / sizeof(yukino_surface_traps[0])) {
		yukino_surf_log_once("trap", index);
		return NULL;
	}
	yukino_surf_log_once("trap", index);
	*targetP = this;
	return &yukino_surface_traps[index];
}
#endif /* YUKINO */
