/* SPDX-License-Identifier: MIT */
/*
 * PearlAudio.driver: an AudioServerPlugIn exposing one built-in 48 kHz
 * stereo output device ("Pearl Speaker") backed by /dev/redwood-audio.
 *
 * Objects: plug-in 1, device 2, output stream 3. No controls: iOS scales the
 * PCM itself (the xaga AFE_SINK_SHIFT=0 finding). The HAL IO thread converts
 * the WriteMix buffer to s16 into a lock-free ring and never blocks; a writer
 * thread drains the ring into the device node, whose write() is paced by the
 * AFE DMA in the kernel (xnu_audio.c). Progress is reported on /dev/console,
 * which ends up in the iosroot ring log, so the first hardware boot shows
 * how far mediaserverd got.
 */
#include "hal.h"
#include "core.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { kPlugIn = kAudioObjectPlugInObject, kDevice = 2, kStream = 3 };
#define DEVICE_UID "org.pearl.audio.speaker"
#define MODEL_UID "org.pearl.audio.model"
#define DEVICE_NODE "/dev/redwood-audio"
#define WRITE_FRAMES 512U

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static UInt32 refcount = 1, io_clients;
static struct pearl_hal_clock clock_state;
static struct pearl_hal_ring ring;
static _Atomic int writer_run;
static pthread_t writer;
static int writer_started;
static unsigned log_budget = 240;

static void say(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    if (!log_budget)
        return;
    log_budget--;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if (n > (int)sizeof(line) - 2)
        n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, "PearlAudio: ", 12);
        (void)write(fd, line, (size_t)n);
        close(fd);
    }
    int lf = open("/private/var/tmp/PearlAudio.log",
                  O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lf >= 0) {
        (void)write(lf, "PearlAudio: ", 12);
        (void)write(lf, line, (size_t)n);
        close(lf);
    }
}

static void fourcc(UInt32 v, char out[5])
{
    for (int i = 0; i < 4; i++) {
        char c = (char)(v >> (24 - 8 * i));
        out[i] = c >= 32 && c < 127 ? c : '?';
    }
    out[4] = 0;
}

/* First query of each (object, selector, scope) is logged once, so the ring
 * shows exactly which properties mediaserverd asked for and in what order. */
static void trace(const char *what, AudioObjectID o, const AudioObjectPropertyAddress *a,
                  int known)
{
    static UInt32 seen[160];
    static unsigned count;
    if (!a)
        return;
    UInt32 key = a->mSelector ^ ((UInt32)o << 29) ^ (a->mScope == kAudioObjectPropertyScopeOutput ? 0x10000000U
                 : a->mScope == kAudioObjectPropertyScopeInput ? 0x08000000U : 0);
    pthread_mutex_lock(&state_lock);
    for (unsigned i = 0; i < count; i++)
        if (seen[i] == key) {
            pthread_mutex_unlock(&state_lock);
            return;
        }
    if (count < sizeof(seen) / sizeof(seen[0]))
        seen[count++] = key;
    pthread_mutex_unlock(&state_lock);
    char sel[5], scope[5];
    fourcc(a->mSelector, sel);
    fourcc(a->mScope, scope);
    say("%s obj=%u sel=%s scope=%s el=%u %s", what, (unsigned)o, sel, scope,
        (unsigned)a->mElement, known ? "ok" : "UNKNOWN");
}

static AudioStreamBasicDescription stream_format(void)
{
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate = PEARL_HAL_RATE;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian |
                     kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = 8;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = 8;
    f.mChannelsPerFrame = PEARL_HAL_CHANNELS;
    f.mBitsPerChannel = 32;
    return f;
}

/* ---- writer thread -------------------------------------------------------- */

static void *writer_main(void *unused)
{
    (void)unused;
    static int16_t pcm[WRITE_FRAMES * PEARL_HAL_CHANNELS];
    unsigned long long written = 0;
    int fd = open(DEVICE_NODE, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        say("open %s failed errno=%d", DEVICE_NODE, errno);
    else
        say("writer opened %s", DEVICE_NODE);
    while (atomic_load(&writer_run)) {
        uint32_t n = pearl_hal_ring_pop(&ring, pcm, WRITE_FRAMES);
        if (!n) {
            usleep(4000);
            continue;
        }
        if (fd < 0) {
            fd = open(DEVICE_NODE, O_WRONLY | O_CLOEXEC);
            if (fd < 0)
                continue; /* drop; the ring keeps the IO thread unblocked */
        }
        ssize_t want = (ssize_t)n * 4, got = write(fd, pcm, (size_t)want);
        if (got != want) {
            say("write %zd/%zd errno=%d", got, want, errno);
            close(fd);
            fd = -1;
        }
        if (!written)
            say("first PCM written to %s", DEVICE_NODE);
        written += n;
    }
    if (fd >= 0)
        close(fd);
    say("writer stopped frames=%llu dropped=%u", written,
        (unsigned)atomic_load(&ring.dropped));
    return NULL;
}

/* ---- IUnknown ------------------------------------------------------------- */

static AudioServerPlugInDriverInterface vtable;
static AudioServerPlugInDriverInterface *vtable_ptr = &vtable;
static AudioServerPlugInDriverRef driver_ref = &vtable_ptr;

static HRESULT QueryInterface(void *self, REFIID iid, LPVOID *out)
{
    if (!out)
        return E_POINTER;
    CFUUIDRef want = CFUUIDCreateFromUUIDBytes(NULL, iid);
    HRESULT r = E_NOINTERFACE;
    if (want && (CFEqual(want, IUnknownUUID) ||
                 CFEqual(want, kAudioServerPlugInDriverInterfaceUUID))) {
        pthread_mutex_lock(&state_lock);
        refcount++;
        pthread_mutex_unlock(&state_lock);
        *out = self;
        r = S_OK;
    } else {
        *out = NULL;
    }
    if (want)
        CFRelease(want);
    return r;
}

static ULONG AddRef(void *self)
{
    (void)self;
    pthread_mutex_lock(&state_lock);
    ULONG r = ++refcount;
    pthread_mutex_unlock(&state_lock);
    return r;
}

static ULONG Release(void *self)
{
    (void)self;
    pthread_mutex_lock(&state_lock);
    if (refcount)
        refcount--;
    ULONG r = refcount;
    pthread_mutex_unlock(&state_lock);
    return r;
}

/* ---- basic driver calls --------------------------------------------------- */

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef h)
{
    if (d != driver_ref)
        return kAudioHardwareBadObjectError;
    (void)h; /* no host callbacks are needed: no properties change */
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ticks_per_ns = (double)tb.denom / (double)tb.numer;
    clock_state.ticks_per_period =
        1e9 * ticks_per_ns * (double)PEARL_HAL_PERIOD_FRAMES / (double)PEARL_HAL_RATE;
    say("initialized pid=%d node=%s", getpid(),
        access(DEVICE_NODE, W_OK) == 0 ? "writable" : "missing");
    return kAudioHardwareNoError;
}

static OSStatus Unsupported(void)
{
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef a,
                             const AudioServerPlugInClientInfo *c, AudioObjectID *o)
{
    (void)d; (void)a; (void)c; (void)o;
    return Unsupported();
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o)
{
    (void)d; (void)o;
    return Unsupported();
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                const AudioServerPlugInClientInfo *c)
{
    (void)d;
    say("AddDeviceClient obj=%u client=%u pid=%d", (unsigned)o,
        c ? (unsigned)c->mClientID : 0U, c ? (int)c->mProcessID : -1);
    return o == kDevice ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                   const AudioServerPlugInClientInfo *c)
{
    (void)d;
    say("RemoveDeviceClient obj=%u client=%u", (unsigned)o, c ? (unsigned)c->mClientID : 0U);
    return o == kDevice ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
static OSStatus PerformConfig(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i)
{
    (void)d; (void)o; (void)a; (void)i;
    return kAudioHardwareNoError;
}
static OSStatus AbortConfig(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i)
{
    (void)d; (void)o; (void)a; (void)i;
    return kAudioHardwareNoError;
}

/* ---- properties ----------------------------------------------------------- */

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t p,
                           const AudioObjectPropertyAddress *a);

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o,
                                    pid_t p, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *q, UInt32 *size);

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o,
                                   pid_t p, const AudioObjectPropertyAddress *a,
                                   Boolean *settable)
{
    if (!HasProperty(d, o, p, a))
        return kAudioHardwareUnknownPropertyError;
    *settable = (o == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) ||
                (o == kStream && (a->mSelector == kAudioStreamPropertyVirtualFormat ||
                                  a->mSelector == kAudioStreamPropertyPhysicalFormat ||
                                  a->mSelector == kAudioStreamPropertyIsActive));
    return kAudioHardwareNoError;
}

/* One table drives HasProperty, GetPropertyDataSize and GetPropertyData. */
#define CF(x) (sizeof(CFStringRef))
static UInt32 property_size(AudioObjectID o, const AudioObjectPropertyAddress *a)
{
    UInt32 sel = a->mSelector;
    int output = a->mScope != kAudioObjectPropertyScopeInput;
    switch (sel) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
        return sizeof(AudioClassID);
    case kAudioObjectPropertyManufacturer:
        return CF(0);
    }
    if (o == kPlugIn) {
        switch (sel) {
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            return sizeof(AudioObjectID);
        case kAudioPlugInPropertyResourceBundle:
            return CF(0);
        }
    } else if (o == kDevice) {
        switch (sel) {
        case kAudioObjectPropertyName:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
            return CF(0);
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
            return output ? sizeof(AudioObjectID) : 0;
        case kAudioDevicePropertyRelatedDevices:
            return sizeof(AudioObjectID);
        case kAudioObjectPropertyControlList:
            return 0;
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyClockIsStable:
            return sizeof(UInt32);
        case kAudioDevicePropertyNominalSampleRate:
            return sizeof(Float64);
        case kAudioDevicePropertyAvailableNominalSampleRates:
            return sizeof(AudioValueRange);
        case kAudioDevicePropertyPreferredChannelsForStereo:
            return 2 * sizeof(UInt32);
        case kAudioDevicePropertyPreferredChannelLayout:
            return (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                            2 * sizeof(AudioChannelDescription));
        }
    } else if (o == kStream) {
        switch (sel) {
        case kAudioObjectPropertyName:
            return CF(0);
        case kAudioObjectPropertyOwnedObjects:
            return 0;
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
            return sizeof(UInt32);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            return sizeof(AudioStreamBasicDescription);
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return sizeof(PearlStreamRangedDescription);
        }
    }
    return UINT32_MAX;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t p,
                           const AudioObjectPropertyAddress *a)
{
    (void)p;
    if (d != driver_ref || !a)
        return false;
    int known = (o == kPlugIn || o == kDevice || o == kStream) &&
                property_size(o, a) != UINT32_MAX;
    trace("has", o, a, known);
    return known;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o,
                                    pid_t p, const AudioObjectPropertyAddress *a,
                                    UInt32 qs, const void *q, UInt32 *size)
{
    (void)qs; (void)q;
    if (!HasProperty(d, o, p, a))
        return kAudioHardwareUnknownPropertyError;
    *size = property_size(o, a);
    return kAudioHardwareNoError;
}

#define PUT(type, value)                                    \
    do {                                                    \
        if (in < sizeof(type))                              \
            return kAudioHardwareBadPropertySizeError;      \
        *(type *)out = (value);                             \
        *used = sizeof(type);                               \
        return kAudioHardwareNoError;                       \
    } while (0)

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t p,
                                const AudioObjectPropertyAddress *a, UInt32 qs,
                                const void *q, UInt32 in, UInt32 *used, void *out)
{
    if (!HasProperty(d, o, p, a))
        return kAudioHardwareUnknownPropertyError;
    UInt32 sel = a->mSelector, need = property_size(o, a);
    *used = 0;
    if (need == 0)
        return kAudioHardwareNoError;
    switch (sel) {
    case kAudioObjectPropertyBaseClass:
        PUT(AudioClassID, o == kPlugIn ? kAudioObjectClassID : kAudioObjectClassID);
    case kAudioObjectPropertyClass:
        PUT(AudioClassID, o == kPlugIn ? kAudioPlugInClassID
                          : o == kDevice ? kAudioDeviceClassID : kAudioStreamClassID);
    case kAudioObjectPropertyOwner:
        PUT(AudioObjectID, o == kPlugIn ? kAudioObjectUnknown
                           : o == kDevice ? kPlugIn : kDevice);
    case kAudioObjectPropertyManufacturer:
        PUT(CFStringRef, CFSTR("Pearl-XNU"));
    case kAudioPlugInPropertyResourceBundle:
        PUT(CFStringRef, CFSTR(""));
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        AudioObjectID id = kAudioObjectUnknown;
        if (qs == sizeof(CFStringRef) && q && *(CFStringRef const *)q &&
            CFEqual(*(CFStringRef const *)q, CFSTR(DEVICE_UID)))
            id = kDevice;
        PUT(AudioObjectID, id);
    }
    case kAudioObjectPropertyName:
        PUT(CFStringRef, o == kDevice ? CFSTR("Pearl Speaker") : CFSTR("Pearl Speaker Output"));
    case kAudioDevicePropertyDeviceUID:
        PUT(CFStringRef, CFSTR(DEVICE_UID));
    case kAudioDevicePropertyModelUID:
        PUT(CFStringRef, CFSTR(MODEL_UID));
    }
    if (o == kPlugIn) {
        /* OwnedObjects / DeviceList */
        PUT(AudioObjectID, kDevice);
    }
    if (o == kDevice) {
        switch (sel) {
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
            PUT(AudioObjectID, kStream);
        case kAudioDevicePropertyRelatedDevices:
            PUT(AudioObjectID, kDevice);
        case kAudioDevicePropertyTransportType:
            PUT(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyLatency:
            PUT(UInt32, 0);
        case kAudioDevicePropertySafetyOffset:
            PUT(UInt32, 256);
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyClockIsStable:
            PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: {
            pthread_mutex_lock(&state_lock);
            UInt32 running = io_clients != 0;
            pthread_mutex_unlock(&state_lock);
            PUT(UInt32, running);
        }
        case kAudioDevicePropertyZeroTimeStampPeriod:
            PUT(UInt32, PEARL_HAL_PERIOD_FRAMES);
        case kAudioDevicePropertyNominalSampleRate:
            PUT(Float64, PEARL_HAL_RATE);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = {PEARL_HAL_RATE, PEARL_HAL_RATE};
            PUT(AudioValueRange, r);
        }
        case kAudioDevicePropertyPreferredChannelsForStereo:
            if (in < 2 * sizeof(UInt32))
                return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)out)[0] = 1;
            ((UInt32 *)out)[1] = 2;
            *used = 2 * sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout: {
            if (in < need)
                return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)out;
            memset(l, 0, need);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = 2;
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *used = need;
            return kAudioHardwareNoError;
        }
        }
    }
    if (o == kStream) {
        switch (sel) {
        case kAudioStreamPropertyIsActive:
            PUT(UInt32, 1);
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyLatency:
            PUT(UInt32, 0); /* 0 = output */
        case kAudioStreamPropertyTerminalType:
            PUT(UInt32, kAudioStreamTerminalTypeSpeaker);
        case kAudioStreamPropertyStartingChannel:
            PUT(UInt32, 1);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            PUT(AudioStreamBasicDescription, stream_format());
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            PearlStreamRangedDescription r;
            r.mFormat = stream_format();
            r.mSampleRateRange.mMinimum = PEARL_HAL_RATE;
            r.mSampleRateRange.mMaximum = PEARL_HAL_RATE;
            PUT(PearlStreamRangedDescription, r);
        }
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t p,
                                const AudioObjectPropertyAddress *a, UInt32 qs,
                                const void *q, UInt32 size, const void *data)
{
    (void)qs; (void)q;
    Boolean settable = false;
    trace("set", o, a, 1);
    OSStatus r = IsPropertySettable(d, o, p, a, &settable);
    if (r)
        return r;
    if (!settable)
        return kAudioHardwareUnsupportedOperationError;
    /* Only the one fixed format is accepted. */
    if (a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (size < sizeof(Float64) || *(const Float64 *)data != PEARL_HAL_RATE)
            return kAudioDeviceUnsupportedFormatError;
        return kAudioHardwareNoError;
    }
    if (a->mSelector == kAudioStreamPropertyIsActive)
        return kAudioHardwareNoError;
    if (size < sizeof(AudioStreamBasicDescription))
        return kAudioHardwareBadPropertySizeError;
    const AudioStreamBasicDescription *f = data, want = stream_format();
    if (f->mSampleRate != want.mSampleRate || f->mFormatID != want.mFormatID ||
        f->mChannelsPerFrame != want.mChannelsPerFrame ||
        f->mBitsPerChannel != want.mBitsPerChannel ||
        !(f->mFormatFlags & kAudioFormatFlagIsFloat))
        return kAudioDeviceUnsupportedFormatError;
    return kAudioHardwareNoError;
}

/* ---- IO ------------------------------------------------------------------- */

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client)
{
    (void)client;
    if (d != driver_ref || o != kDevice)
        return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&state_lock);
    if (io_clients++ == 0) {
        clock_state.anchor = mach_absolute_time();
        clock_state.periods = 0;
        pearl_hal_ring_reset(&ring);
        atomic_store(&writer_run, 1);
        writer_started = pthread_create(&writer, NULL, writer_main, NULL) == 0;
        say("StartIO writer=%d", writer_started);
    }
    pthread_mutex_unlock(&state_lock);
    return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client)
{
    (void)client;
    if (d != driver_ref || o != kDevice)
        return kAudioHardwareBadObjectError;
    pthread_t join = 0;
    int joinable = 0;
    pthread_mutex_lock(&state_lock);
    say("StopIO clients=%u", (unsigned)io_clients);
    if (io_clients && --io_clients == 0) {
        atomic_store(&writer_run, 0);
        joinable = writer_started;
        join = writer;
        writer_started = 0;
    }
    pthread_mutex_unlock(&state_lock);
    if (joinable)
        pthread_join(join, NULL);
    return kAudioHardwareNoError;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o,
                                 UInt32 client, Float64 *sample, UInt64 *host_time,
                                 UInt64 *seed)
{
    (void)client;
    if (d != driver_ref || o != kDevice)
        return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&state_lock);
    pearl_hal_clock_zero(&clock_state, mach_absolute_time(), sample, host_time);
    pthread_mutex_unlock(&state_lock);
    *seed = 1;
    return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o,
                                  UInt32 client, UInt32 op, Boolean *will, Boolean *in_place)
{
    (void)d; (void)o; (void)client;
    *will = op == kAudioServerPlugInIOOperationWriteMix;
    *in_place = true;
    return kAudioHardwareNoError;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 c,
                                 UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *i)
{
    (void)d; (void)o; (void)c; (void)op; (void)n; (void)i;
    return kAudioHardwareNoError;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o,
                              AudioObjectID s, UInt32 c, UInt32 op, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo *i, void *main, void *second)
{
    (void)d; (void)c; (void)i; (void)second;
    if (o != kDevice || s != kStream)
        return kAudioHardwareBadObjectError;
    if (op == kAudioServerPlugInIOOperationWriteMix && main) {
        static _Atomic int first = 1;
        if (atomic_exchange(&first, 0))
            say("first WriteMix frames=%u", (unsigned)frames);
        (void)pearl_hal_ring_push(&ring, (const float *)main, frames);
    }
    return kAudioHardwareNoError;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 c,
                               UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *i)
{
    (void)d; (void)o; (void)c; (void)op; (void)n; (void)i;
    return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface vtable = {
    NULL, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice,
    AddDeviceClient, RemoveDeviceClient, PerformConfig, AbortConfig, HasProperty,
    IsPropertySettable, GetPropertyDataSize, GetPropertyData, SetPropertyData,
    StartIO, StopIO, GetZeroTimeStamp, WillDoIOOperation, BeginIOOperation,
    DoIOOperation, EndIOOperation,
};

/* Factory named in Info.plist CFPlugInFactories. */
__attribute__((visibility("default"))) void *PearlAudioFactory(CFAllocatorRef a, CFUUIDRef type);
void *PearlAudioFactory(CFAllocatorRef a, CFUUIDRef type)
{
    (void)a;
    say("factory called");
    return CFEqual(type, kAudioServerPlugInTypeUUID) ? driver_ref : NULL;
}
