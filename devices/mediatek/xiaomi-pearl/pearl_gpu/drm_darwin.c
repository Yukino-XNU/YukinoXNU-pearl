/*
 * libdrm stand-in for Darwin / iOS, Pearl edition: PanVK talks to the Mali-G610 user client of
 * MaliService (pearl.mali610.cpp).
 *
 * Difference from the MaliMetal stand-in this file is modelled on: our kernel speaks the *native*
 * Panthor uAPI (selector = the Linux ioctl number's low byte, user pointers copied in by the kernel),
 * so drmIoctl is a straight pass-through of the ioctl structure, and DRM syncobjs are real kernel
 * objects reached through the ioctl numbers themselves. Nothing is taken apart element by element
 * in user space and no fence bookkeeping lives here.
 *
 *   - the "DRM fd" is a descriptor of /dev/null; one IOKit connection per process serves all of them;
 *   - drmIoctl(fd, DRM_IOCTL_PANTHOR_*, arg) -> IOConnectCallStructMethod(selector = request & 0xff);
 *   - mmap of a buffer object is IOConnectMapMemory64(type = handle); the flush-id page is a page of
 *     zeroes, which makes every job flush the caches (the GPU is not cache coherent with the CPU);
 *   - DRM syncobjs are the kernel's (0xbf..0xcd), including fake sync-file fds 0x4000+slot.
 *
 * Not offered: PRIME / dma-buf, VK_EXT_external_memory_host (no host-page BO in the kernel).
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "xf86drm.h"
#include "drm-uapi/panthor_drm.h"

#define SHIM_LOG(...)                                       \
   do {                                                     \
      if (g_trace)                                          \
         fprintf(stderr, "darwin-drm(pearl): " __VA_ARGS__); \
   } while (0)

/* Match the MaliService class published by the Pearl kernel. */
#define PEARL_GPU_SERVICE "MaliService"

#define KDRM_GEM_CLOSE 0x09
#define KSYNCOBJ_BASE 0xbf

#define KMMAP_BASE_OFFSET 0x100000ull
#define KFLUSH_ID_TYPE 0x7fff0000u
#define USER_MMIO_OFFSET_32 (1ull << 43)
#define USER_MMIO_OFFSET_64 (1ull << 56)

static int g_trace;
static io_connect_t g_conn;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static dev_t g_null_dev;
static ino_t g_null_ino;

static int kr_errno(kern_return_t kr)
{
   switch (kr) {
   case KERN_SUCCESS: return 0;
   case kIOReturnBadArgument: return EINVAL;
   case kIOReturnNoMemory:
   case kIOReturnNoResources: return ENOMEM;
   case kIOReturnNoSpace: return ENOSPC;
   case kIOReturnBusy: return EBUSY;
   case kIOReturnNotFound: return ENOENT;
   case kIOReturnTimeout: return ETIMEDOUT;
   case kIOReturnNotPermitted:
   case kIOReturnNotPrivileged: return EPERM;
   case kIOReturnNotReady: return EAGAIN;
   default: return EIO;
   }
}

static uint64_t now_ns(void)
{
   return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/* One connection per process, made when the first DRM fd is opened. */
static int connect_once(void)
{
   int ok = 0;
   pthread_mutex_lock(&g_lock);
   if (g_conn) {
      ok = 1;
      goto out;
   }
   const char *trace = getenv("DRM_DARWIN_TRACE");
   g_trace = trace && trace[0] == '1';
   io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching(PEARL_GPU_SERVICE));
   if (!svc) {
      SHIM_LOG("no %s service\n", PEARL_GPU_SERVICE);
      goto out;
   }
   kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &g_conn);
   IOObjectRelease(svc);
   if (kr != KERN_SUCCESS) {
      SHIM_LOG("IOServiceOpen failed: %#x\n", kr);
      g_conn = 0;
      goto out;
   }
   struct stat st;
   if (stat("/dev/null", &st) == 0) {
      g_null_dev = st.st_dev;
      g_null_ino = st.st_ino;
   }
   ok = 1;
out:
   pthread_mutex_unlock(&g_lock);
   return ok;
}

int drm_darwin_open_render(void)
{
   if (!connect_once()) {
      errno = ENODEV;
      return -1;
   }
   return open("/dev/null", O_RDWR | O_CLOEXEC);
}

static int is_drm_fd(int fd)
{
   struct stat st;
   return fd >= 0 && fstat(fd, &st) == 0 && g_null_ino && st.st_dev == g_null_dev && st.st_ino == g_null_ino;
}

/* ---------------------------------------------------------------- ioctl ---------------------------------------------------------------- */

static int kcall(unsigned selector, const void *in, size_t in_size, void *out, size_t out_size)
{
   size_t out_len = out_size;
   if (g_trace) {
      fprintf(stderr, "darwin-drm(pearl): kcall sel=%#x in=%zu out=%zu conn=%#x\n",
              selector, in_size, out_size, (unsigned)g_conn);
      fflush(stderr);
   }
   kern_return_t kr = IOConnectCallStructMethod(g_conn, selector, in, in_size, out, out ? &out_len : NULL);
   if (g_trace) {
      fprintf(stderr, "darwin-drm(pearl): kcall sel=%#x -> kr=%#x out_len=%zu\n",
              selector, (unsigned)kr, out_len);
      fflush(stderr);
   }
   if (kr != KERN_SUCCESS) {
      return -kr_errno(kr);
   }
   return 0;
}

/* Every Panthor / syncobj request is the structure itself: the kernel copies the user-pointer arrays
 * inside it and writes the answer back into the same buffer. */
/* Mesa's drm-uapi/drm.h encodes ioctl numbers with the BSD convention on Darwin, whose low byte is
 * not the command: map every request to its Panthor selector explicitly (they are the Linux ioctl
 * numbers' low byte, see the enum in pearl.mali610.cpp).
 *
 * No do { } while (0) wrapper here on purpose: this macro is used as the whole body of a case and
 * must `break` the *switch*. Wrapped, `break` would leave only the do-while and every later case
 * would run too, ending in `default:` with -ENOTTY. */
#define PASS(selector, type)                                            \
   {                                                                    \
      ret = kcall((unsigned)(selector), arg, sizeof(type), arg, sizeof(type)); \
      break;                                                            \
   }

int drmIoctl(int fd, unsigned long request, void *arg)
{
   (void)fd;
   int ret;
   switch ((uint32_t)request) {
   case (uint32_t)DRM_IOCTL_GEM_CLOSE: {
      struct drm_gem_close *a = arg;
      ret = kcall(KDRM_GEM_CLOSE, a, sizeof *a, NULL, 0);
      break;
   }
   case (uint32_t)DRM_IOCTL_PANTHOR_DEV_QUERY: PASS(0x40, struct drm_panthor_dev_query);
   case (uint32_t)DRM_IOCTL_PANTHOR_VM_CREATE: PASS(0x41, struct drm_panthor_vm_create);
   case (uint32_t)DRM_IOCTL_PANTHOR_VM_DESTROY: PASS(0x42, struct drm_panthor_vm_destroy);
   case (uint32_t)DRM_IOCTL_PANTHOR_VM_BIND: PASS(0x43, struct drm_panthor_vm_bind);
   case (uint32_t)DRM_IOCTL_PANTHOR_VM_GET_STATE: PASS(0x44, struct drm_panthor_vm_get_state);
   case (uint32_t)DRM_IOCTL_PANTHOR_BO_CREATE: PASS(0x45, struct drm_panthor_bo_create);
   case (uint32_t)DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET: PASS(0x46, struct drm_panthor_bo_mmap_offset);
   case (uint32_t)DRM_IOCTL_PANTHOR_GROUP_CREATE: PASS(0x47, struct drm_panthor_group_create);
   case (uint32_t)DRM_IOCTL_PANTHOR_GROUP_DESTROY: PASS(0x48, struct drm_panthor_group_destroy);
   case (uint32_t)DRM_IOCTL_PANTHOR_GROUP_SUBMIT: {
      struct drm_panthor_group_submit *gs = arg;
      ret = kcall(0x49, arg, sizeof(*gs), arg, sizeof(*gs));
      if (g_trace && (ret < 0 || gs->queue_submits.count > 0)) {
         fprintf(stderr, "darwin-drm(pearl): GROUP_SUBMIT grp=%u cnt=%u stride=%u -> ret=%d\n",
                 gs->group_handle, gs->queue_submits.count, gs->queue_submits.stride, ret);
         if (ret < 0 && gs->queue_submits.array && gs->queue_submits.stride >= sizeof(struct drm_panthor_queue_submit)) {
            const uint8_t *base = (const uint8_t *)(uintptr_t)gs->queue_submits.array;
            for (uint32_t i = 0; i < gs->queue_submits.count && i < 32; i++) {
               const struct drm_panthor_queue_submit *qs =
                  (const struct drm_panthor_queue_submit *)(base + (size_t)i * gs->queue_submits.stride);
               fprintf(stderr, "  qs[%u]: qidx=%u addr=%#llx size=%u flush=%#x pad=%#x syncs=%u(stride=%u)\n",
                       i, qs->queue_index, (unsigned long long)qs->stream_addr, qs->stream_size,
                       qs->latest_flush, qs->pad, qs->syncs.count, qs->syncs.stride);
               if (qs->syncs.array && qs->syncs.stride >= sizeof(struct drm_panthor_sync_op)) {
                  const uint8_t *sb = (const uint8_t *)(uintptr_t)qs->syncs.array;
                  for (uint32_t s = 0; s < qs->syncs.count && s < 16; s++) {
                     const struct drm_panthor_sync_op *sop =
                        (const struct drm_panthor_sync_op *)(sb + (size_t)s * qs->syncs.stride);
                     fprintf(stderr, "    sync[%u]: flags=%#x handle=%u val=%llu\n",
                             s, sop->flags, sop->handle, (unsigned long long)sop->timeline_value);
                  }
               }
            }
            struct drm_panthor_group_get_state st = { .group_handle = gs->group_handle };
            int sr = kcall(0x4a, &st, sizeof(st), &st, sizeof(st));
            fprintf(stderr, "  after-fail GROUP_GET_STATE(grp=%u) -> sr=%d state=%#x fatal=%#x\n",
                    gs->group_handle, sr, st.state, st.fatal_queues);
         }
         fflush(stderr);
      }
      break;
   }
   case (uint32_t)DRM_IOCTL_PANTHOR_GROUP_GET_STATE: {
      struct drm_panthor_group_get_state *st = arg;
      ret = kcall(0x4a, arg, sizeof(*st), arg, sizeof(*st));
      if (g_trace && (ret < 0 || st->state || st->fatal_queues)) {
         fprintf(stderr, "darwin-drm(pearl): GROUP_GET_STATE grp=%u -> ret=%d state=%#x fatal=%#x\n",
                 st->group_handle, ret, st->state, st->fatal_queues);
         fflush(stderr);
      }
      break;
   }
   case (uint32_t)DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE: PASS(0x4b, struct drm_panthor_tiler_heap_create);
   case (uint32_t)DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY: PASS(0x4c, struct drm_panthor_tiler_heap_destroy);
   case (uint32_t)DRM_IOCTL_PANTHOR_BO_SET_LABEL: PASS(0x4d, struct drm_panthor_bo_set_label);
   case (uint32_t)DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET: PASS(0x4e, struct drm_panthor_set_user_mmio_offset);
   case (uint32_t)DRM_IOCTL_PANTHOR_BO_SYNC: PASS(0x4f, struct drm_panthor_bo_sync);
   case (uint32_t)DRM_IOCTL_PANTHOR_BO_QUERY_INFO: PASS(0x50, struct drm_panthor_bo_query_info);
   default:
      SHIM_LOG("ioctl %#lx: not offered\n", request);
      ret = -ENOTTY;
      break;
   }
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   return 0;
}

/* ---------------------------------------------------------------- mappings ---------------------------------------------------------------- */

#define MAX_MAPPINGS 256
struct mapping {
   void *addr;
   size_t size;
   uint32_t type;
   int used;
};
static struct mapping *g_mappings;
static unsigned g_nmappings;

static int mapping_add(void *addr, size_t size, uint32_t type)
{
   pthread_mutex_lock(&g_lock);
   if (g_mappings == NULL) {
      g_mappings = calloc(MAX_MAPPINGS, sizeof *g_mappings);
      if (g_mappings == NULL) {
         pthread_mutex_unlock(&g_lock);
         return -1;
      }
   }
   unsigned i = 0;
   while (i < MAX_MAPPINGS && g_mappings[i].used)
      i++;
   if (i == MAX_MAPPINGS) {
      pthread_mutex_unlock(&g_lock);
      return -1;
   }
   if (i + 1 > g_nmappings)
      g_nmappings = i + 1;
   g_mappings[i] = (struct mapping){addr, size, type, 1};
   pthread_mutex_unlock(&g_lock);
   return 0;
}

static void *kmap(uint32_t type, size_t *size)
{
   mach_vm_address_t addr = 0;
   mach_vm_size_t len = 0;
   kern_return_t kr = IOConnectMapMemory64(g_conn, type, mach_task_self(), &addr, &len,
                                           kIOMapAnywhere | kIOMapWriteCombineCache);
   if (kr != KERN_SUCCESS) {
      SHIM_LOG("IOConnectMapMemory64(type %#x) failed: %#x\n", type, kr);
      return NULL;
   }
   if (size)
      *size = (size_t)len;
   return (void *)(uintptr_t)addr;
}

/* BO_MMAP_OFFSET returns KMMAP_BASE_OFFSET + handle << 14; older callers (and libdrm) hand over
 * handle << 12. Both decode to the same handle; the client also accepts the bare handle as the type. */
static uint32_t handle_from_offset(uint64_t offset)
{
   if (offset >= KMMAP_BASE_OFFSET && ((offset - KMMAP_BASE_OFFSET) & 0x3fffull) == 0)
      return (uint32_t)((offset - KMMAP_BASE_OFFSET) >> 14);
   return (uint32_t)(offset >> 12);
}

void *drm_darwin_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
   if (!is_drm_fd(fd))
      return mmap(addr, length, prot, flags, fd, offset);
   if ((uint64_t)offset >= USER_MMIO_OFFSET_32) { /* flush id page and the other user MMIO pages */
      void *page = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      if (page != MAP_FAILED && !(prot & PROT_WRITE))
         mprotect(page, length, PROT_READ);
      return page;
   }
   if (flags & MAP_FIXED) { /* placed mappings (VK_EXT_map_memory_placed) are not offered */
      errno = ENOTSUP;
      return MAP_FAILED;
   }
   const uint32_t handle = handle_from_offset((uint64_t)offset);
   size_t size = 0;
   void *p = kmap(handle, &size);
   if (p == NULL || size < length) {
      if (p != NULL)
         IOConnectUnmapMemory64(g_conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)p);
      errno = ENOMEM;
      return MAP_FAILED;
   }
   if (mapping_add(p, size, handle) != 0) {
      IOConnectUnmapMemory64(g_conn, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)p);
      errno = ENOMEM;
      return MAP_FAILED;
   }
   return p;
}

int drm_darwin_munmap(void *addr, size_t length)
{
   uint32_t type = 0;
   int found = 0;
   pthread_mutex_lock(&g_lock);
   for (unsigned i = 0; i < g_nmappings; i++) {
      if (g_mappings[i].used && g_mappings[i].addr == addr) {
         type = g_mappings[i].type;
         g_mappings[i].used = 0;
         found = 1;
         break;
      }
   }
   pthread_mutex_unlock(&g_lock);
   if (!found)
      return munmap(addr, length);
   const kern_return_t kr = IOConnectUnmapMemory64(g_conn, type, mach_task_self(),
                                                  (mach_vm_address_t)(uintptr_t)addr);
   return kr == KERN_SUCCESS ? 0 : -1;
}

/* Buffer objects over the caller's own pages (VK_EXT_external_memory_host) would need a kernel-side
 * host-page import this driver does not have: say so instead of pretending. */
int drm_darwin_bo_create_host(int fd, void *ptr, size_t size, uint32_t *handle)
{
   (void)fd;
   (void)ptr;
   (void)size;
   (void)handle;
   errno = ENOTSUP;
   return -1;
}

/* ---------------------------------------------------------------- syncobj ---------------------------------------------------------------- */

static int syncobj_call(unsigned selector, void *arg, size_t size)
{
   return kcall(selector, arg, size, arg, size);
}

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   (void)fd;
   struct drm_syncobj_create a = {0};
   a.flags = flags;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0x0, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   *handle = a.handle;
   return 0;
}

int drmSyncobjDestroy(int fd, uint32_t handle)
{
   (void)fd;
   struct drm_syncobj_destroy a = {0};
   a.handle = handle;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0x1, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   return 0;
}

int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
   (void)fd;
   struct drm_syncobj_handle a = {0};
   a.handle = handle;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0x2, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   *obj_fd = a.fd;
   return 0;
}

int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
   (void)fd;
   struct drm_syncobj_handle a = {0};
   a.fd = obj_fd;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0x3, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   *handle = a.handle;
   return 0;
}

/* Linux DRM_IOCTL_SYNCOBJ_WAIT / TIMELINE_WAIT take an absolute CLOCK_MONOTONIC nanosecond
 * deadline (<= 0 = immediate poll, INT64_MAX = infinite wait). The kernel compares timeout_nsec
 * against `absolutetime_to_nanoseconds(mach_absolute_time())` (panthor_now_ns in
 * pearl.mali610.cpp), which matches CLOCK_UPTIME_RAW. Convert finite CLOCK_MONOTONIC deadlines
 * into CLOCK_UPTIME_RAW without overflowing INT64_MAX. */
static int64_t abs_timeout_to_kernel(int64_t timeout_nsec)
{
   if (timeout_nsec <= 0 || timeout_nsec == INT64_MAX)
      return timeout_nsec;
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
      return timeout_nsec;
   uint64_t mono_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
   if ((uint64_t)timeout_nsec <= mono_ns)
      return 0;
   uint64_t delta = (uint64_t)timeout_nsec - mono_ns;
   uint64_t up_ns = now_ns();
   if (delta >= (uint64_t)INT64_MAX - up_ns)
      return INT64_MAX;
   return (int64_t)(up_ns + delta);
}

int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
                   uint32_t *first_signaled)
{
   (void)fd;
   struct drm_syncobj_wait a = {0};
   a.handles = (uint64_t)(uintptr_t)handles;
   a.timeout_nsec = abs_timeout_to_kernel(timeout_nsec);
   a.count_handles = num_handles;
   a.flags = flags;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0x4, &a, sizeof a);
   if (ret < 0) {
      if (ret == -ETIMEDOUT)
         ret = -ETIME;
      if (-ret != ETIME)
         SHIM_LOG("SyncobjWait -> %d\n", ret);
      errno = -ret;
      return -1;
   }
   if (first_signaled)
      *first_signaled = a.first_signaled;
   return 0;
}

int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
                           int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   (void)fd;
   struct drm_syncobj_timeline_wait a = {0};
   a.handles = (uint64_t)(uintptr_t)handles;
   a.points = (uint64_t)(uintptr_t)points;
   a.timeout_nsec = abs_timeout_to_kernel(timeout_nsec);
   a.count_handles = num_handles;
   a.flags = flags;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0xb, &a, sizeof a);
   if (ret < 0) {
      if (ret == -ETIMEDOUT)
         ret = -ETIME;
      errno = -ret;
      return -1;
   }
   if (first_signaled)
      *first_signaled = a.first_signaled;
   return 0;
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
   (void)fd;
   struct drm_syncobj_array a = {0};
   a.handles = (uint64_t)(uintptr_t)handles;
   a.count_handles = handle_count;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0x5, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   return 0;
}

int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
   (void)fd;
   struct drm_syncobj_array a = {0};
   a.handles = (uint64_t)(uintptr_t)handles;
   a.count_handles = handle_count;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0x6, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   return 0;
}

int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
   (void)fd;
   struct drm_syncobj_timeline_array a = {0};
   a.handles = (uint64_t)(uintptr_t)handles;
   a.points = (uint64_t)(uintptr_t)points;
   a.count_handles = handle_count;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0xe, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   return 0;
}

int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count, uint32_t flags)
{
   (void)fd;
   struct drm_syncobj_timeline_array a = {0};
   a.handles = (uint64_t)(uintptr_t)handles;
   a.points = (uint64_t)(uintptr_t)points;
   a.count_handles = handle_count;
   a.flags = flags;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0xc, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   return 0;
}

int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
   return drmSyncobjQuery2(fd, handles, points, handle_count, 0);
}

int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
                       uint64_t src_point, uint32_t flags)
{
   (void)fd;
   struct drm_syncobj_transfer a = {0};
   a.src_handle = src_handle;
   a.src_point = src_point;
   a.dst_handle = dst_handle;
   a.dst_point = dst_point;
   a.flags = flags;
   int ret = syncobj_call(KSYNCOBJ_BASE + 0xd, &a, sizeof a);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   return 0;
}

int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
   (void)fd;
   (void)handle;
   (void)sync_file_fd;
   errno = ENOTSUP;
   return -1;
}

int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
   (void)fd;
   (void)handle;
   (void)sync_file_fd;
   errno = ENOTSUP;
   return -1;
}

/* ---------------------------------------------------------------- device, version, the rest ---------------------------------------------------------------- */

drmVersionPtr drmGetVersion(int fd)
{
   (void)fd;
   drmVersionPtr v = calloc(1, sizeof(*v));
   if (!v)
      return NULL;
   /* pan_kmod_dev_create() picks its back end by the name "panthor". 1.4: timestamps and group
    * priorities, no user MMIO offset ioctl, no WB mappings, no BO sync ioctl. */
   v->version_major = 1;
   v->version_minor = 4;
   v->version_patchlevel = 0;
   v->name = strdup("panthor");
   v->name_len = (int)strlen(v->name);
   v->date = strdup("20260101");
   v->date_len = (int)strlen(v->date);
   v->desc = strdup("Mali-G610 (Panthor uAPI over Pearl MaliService)");
   v->desc_len = (int)strlen(v->desc);
   return v;
}

void drmFreeVersion(drmVersionPtr v)
{
   if (!v)
      return;
   free(v->name);
   free(v->date);
   free(v->desc);
   free(v);
}

static drmDevicePtr make_device(void)
{
   drmDevicePtr d = calloc(1, sizeof(*d));
   if (!d)
      return NULL;
   d->nodes = calloc(DRM_NODE_MAX, sizeof(char *));
   d->businfo.platform = calloc(1, sizeof(*d->businfo.platform));
   d->deviceinfo.platform = calloc(1, sizeof(*d->deviceinfo.platform));
   if (!d->nodes || !d->businfo.platform || !d->deviceinfo.platform) {
      drmFreeDevice(&d);
      return NULL;
   }
   d->nodes[DRM_NODE_RENDER] = strdup("pearl:render");
   d->available_nodes = 1 << DRM_NODE_RENDER;
   d->bustype = DRM_BUS_PLATFORM;
   strlcpy(d->businfo.platform->fullname, "mt6895.mali", sizeof(d->businfo.platform->fullname));
   d->deviceinfo.platform->compatible = calloc(3, sizeof(char *));
   if (d->deviceinfo.platform->compatible) {
      d->deviceinfo.platform->compatible[0] = strdup("mediatek,mt6895-mali");
      d->deviceinfo.platform->compatible[1] = strdup("arm,mali-valhall-csf");
   }
   return d;
}

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
   (void)fd;
   (void)flags;
   *device = make_device();
   return *device ? 0 : -ENOMEM;
}

int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
   (void)flags;
   if (!connect_once())
      return 0;
   if (max_devices <= 0 || devices == NULL)
      return 1;
   devices[0] = make_device();
   return devices[0] ? 1 : -ENOMEM;
}

void drmFreeDevice(drmDevicePtr *device)
{
   if (device == NULL || *device == NULL)
      return;
   drmDevicePtr d = *device;
   if (d->nodes) {
      for (int i = 0; i < DRM_NODE_MAX; i++)
         free(d->nodes[i]);
      free(d->nodes);
   }
   free(d->businfo.platform);
   if (d->deviceinfo.platform) {
      if (d->deviceinfo.platform->compatible) {
         for (char **c = d->deviceinfo.platform->compatible; *c; c++)
            free(*c);
         free(d->deviceinfo.platform->compatible);
      }
      free(d->deviceinfo.platform);
   }
   free(d);
   *device = NULL;
}

void drmFreeDevices(drmDevicePtr devices[], int count)
{
   if (devices == NULL)
      return;
   for (int i = 0; i < count; i++)
      drmFreeDevice(&devices[i]);
}

int drmDevicesEqual(drmDevicePtr a, drmDevicePtr b)
{
   return a == b || (a && b && strcmp(a->nodes[DRM_NODE_RENDER] ? a->nodes[DRM_NODE_RENDER] : "",
                                     b->nodes[DRM_NODE_RENDER] ? b->nodes[DRM_NODE_RENDER] : "") == 0);
}

int drmGetMagic(int fd, drm_magic_t *magic)
{
   (void)fd;
   *magic = 1;
   return 0;
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
   (void)fd;
   if (!value) {
      errno = EINVAL;
      return -1;
   }
   switch (capability) {
   case DRM_CAP_SYNCOBJ:
   case DRM_CAP_SYNCOBJ_TIMELINE:
   case DRM_CAP_TIMESTAMP_MONOTONIC:
      *value = 1;
      break;
   default:
      *value = 0;
      break;
   }
   if (g_trace) {
      fprintf(stderr, "darwin-drm(pearl): drmGetCap(%#llx) -> %llu\n",
              (unsigned long long)capability, (unsigned long long)*value);
      fflush(stderr);
   }
   return 0;
}

int drmCloseBufferHandle(int fd, uint32_t handle)
{
   (void)fd;
   struct drm_gem_close a = {0};
   a.handle = handle;
   int ret = kcall(KDRM_GEM_CLOSE, &a, sizeof a, NULL, 0);
   if (ret < 0) {
      errno = -ret;
      return -1;
   }
   return 0;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
   (void)fd;
   (void)handle;
   (void)flags;
   (void)prime_fd;
   errno = ENOTSUP;
   return -1;
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
   (void)fd;
   (void)prime_fd;
   (void)handle;
   errno = ENOTSUP;
   return -1;
}
