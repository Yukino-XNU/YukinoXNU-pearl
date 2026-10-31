/*
 * Built-in IOSurface for PEARL (see XagaSurface.cpp).
 *
 * Shared with XagaFramebuffer.cpp: the framebuffer looks surfaces up by
 * id when a swap names them and publishes the panel memory itself as the
 * default framebuffer surface.
 */
#ifndef _PEARL_SURFACE_H
#define _PEARL_SURFACE_H

#include <pexpert/arm64/board_config.h>

#if defined(NABU)
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSObject.h>
#include <mach/mach_types.h>

#define PEARL_SURFACE_MAX_PLANES        20

struct pearl_surface_plane {
	uint32_t width, height, bytesPerRow, offset, size;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
};

class XagaSurface : public OSObject {
	OSDeclareDefaultStructors(XagaSurface);

public:
	uint32_t id;
	uint32_t width, height, bytesPerRow, offset, pixelFormat, allocSize;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
	uint32_t cacheMode, planeCount, parentID;
	struct pearl_surface_plane planes[PEARL_SURFACE_MAX_PLANES];

	IOMemoryDescriptor       *memory;       /* pixels (buffer or physical) */
	IOOptionBits              mapCache;     /* cache mode for user mappings */
	IOBufferMemoryDescriptor *state;        /* shared state page, read-only for users */
	IOMemoryMap              *kernelMap;    /* lazily created for kernel copies */

	bool init() APPLE_KEXT_OVERRIDE { return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;

	/* Kernel address of the pixels (mapped on first use), or 0. */
	uintptr_t kernelAddress();
};

/* Retained surface for an id, or NULL. */
XagaSurface *pearl_surface_copy(uint32_t id);

/*
 * Publish physical memory (the panel framebuffer) as a surface. Returns a
 * retained surface that stays in the id table until released by the caller
 * and every user.
 */
XagaSurface *pearl_surface_create_physical(uint64_t phys, uint32_t width,
    uint32_t height, uint32_t bytesPerRow, uint32_t pixelFormat);

/* Send right for the surface in task (IOSurfaceLookupFromMachPort). */
mach_port_name_t pearl_surface_port_in_task(XagaSurface *surface, task_t task);

/* Diagnostic: sample all live surfaces and log non-zero pixel counts. */
void pearl_surface_probe_all(void);

/* Latest BGRA surface that the probe found non-empty, or 0. */
uint32_t pearl_surface_bgra_hint_id(void);

#endif /* PEARL */
#endif /* _PEARL_SURFACE_H */
