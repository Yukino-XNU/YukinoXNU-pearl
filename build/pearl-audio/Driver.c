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

enum {
    kPlugIn = kAudioObjectPlugInObject,
    kDevice = 2,
    kStream = 3,
    kActuatorDevice = 4,
    kActuatorStream = 5,
};
#define DEVICE_UID "org.pearl.audio.speaker"
#define MODEL_UID "org.pearl.audio.model"
#define DEVICE_NODE "/dev/redwood-audio"
#define ACTUATOR_UID "VirtualAudioDevice_Actuator"
#define ACTUATOR_MODEL_UID "org.pearl.audio.actuator"
#define ACTUATOR_NODE "/dev/pearl-haptic"
#define WRITE_FRAMES 512U
#define BUF_FRAMES_MIN 64U
#define BUF_FRAMES_MAX 4096U

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static UInt32 refcount = 1, io_clients, act_io_clients;
static UInt32 speaker_buf_frames = WRITE_FRAMES, act_buf_frames = WRITE_FRAMES;
static struct pearl_hal_clock clock_state, act_clock_state;
static struct pearl_hal_ring ring;
static _Atomic int writer_run, act_writer_run;
static pthread_t writer, act_writer;
static int writer_started, act_writer_started;
static _Atomic uint32_t act_peak_q15, act_active_frames;
static unsigned log_budget = 400;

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

static int is_device(AudioObjectID o)
{
    return o == kDevice || o == kActuatorDevice;
}

static int is_stream(AudioObjectID o)
{
    return o == kStream || o == kActuatorStream;
}

/* First query of each (object, selector, scope) is logged once, so the ring
 * shows exactly which properties mediaserverd asked for and in what order. */
static void trace(const char *what, AudioObjectID o, const AudioObjectPropertyAddress *a,
                  int known)
{
    static UInt32 seen[256];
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

static AudioStreamBasicDescription stream_format(UInt32 channels)
{
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate = PEARL_HAL_RATE;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian |
                     kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = channels * 4U;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = channels * 4U;
    f.mChannelsPerFrame = channels;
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

static void actuator_send(int *fdp, uint8_t mode, uint8_t gain, uint8_t dur_10ms)
{
    uint8_t pkt[4] = { 0xA5U, mode, gain, dur_10ms };
    if (*fdp < 0) {
        *fdp = open(ACTUATOR_NODE, O_WRONLY | O_CLOEXEC);
        if (*fdp < 0)
            return;
    }
    ssize_t got = write(*fdp, pkt, sizeof(pkt));
    if (got != (ssize_t)sizeof(pkt)) {
        say("actuator write %zd/%zu errno=%d", got, sizeof(pkt), errno);
        close(*fdp);
        *fdp = -1;
    }
}

static void *actuator_main(void *unused)
{
    (void)unused;
    int fd = open(ACTUATOR_NODE, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        say("open %s failed errno=%d", ACTUATOR_NODE, errno);
    else
        say("actuator opened %s", ACTUATOR_NODE);
    unsigned in_burst = 0, burst_ms = 0, since_cont_ms = 0, silent_ms = 0;
    unsigned bursts = 0;
    while (atomic_load(&act_writer_run)) {
        uint32_t active = atomic_exchange_explicit(&act_active_frames, 0, memory_order_acq_rel);
        uint32_t peak = atomic_exchange_explicit(&act_peak_q15, 0, memory_order_acq_rel);
        if (active) {
            unsigned g = 0x28U + (peak * 0x58U) / 32767U;
            if (g > 0x80U)
                g = 0x80U;
            silent_ms = 0;
            if (!in_burst) {
                actuator_send(&fd, 1U, (uint8_t)g, 3U);
                if (!bursts)
                    say("first actuator burst peak=%u gain=0x%02x", (unsigned)peak, g);
                bursts++;
                in_burst = 1;
                burst_ms = 8;
                since_cont_ms = 0;
            } else {
                burst_ms += 8;
                since_cont_ms += 8;
                if (in_burst == 1 && burst_ms >= 32) {
                    actuator_send(&fd, 2U, (uint8_t)g, 12U);
                    in_burst = 2;
                    since_cont_ms = 0;
                } else if (in_burst == 2 && since_cont_ms >= 40) {
                    actuator_send(&fd, 2U, (uint8_t)g, 12U);
                    since_cont_ms = 0;
                }
            }
        } else if (in_burst) {
            silent_ms += 8;
            if (silent_ms >= 24) {
                if (in_burst == 2)
                    actuator_send(&fd, 0U, 0U, 0U);
                in_burst = 0;
                burst_ms = 0;
                silent_ms = 0;
            }
        }
        if (atomic_load(&act_writer_run))
            usleep(8000);
    }
    if (fd >= 0) {
        actuator_send(&fd, 0U, 0U, 0U);
        if (fd >= 0)
            close(fd);
    }
    say("actuator stopped bursts=%u", bursts);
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
    double ticks_per_period =
        1e9 * ticks_per_ns * (double)PEARL_HAL_PERIOD_FRAMES / (double)PEARL_HAL_RATE;
    clock_state.ticks_per_period = ticks_per_period;
    act_clock_state.ticks_per_period = ticks_per_period;
    say("initialized pid=%d node=%s haptic=%s", getpid(),
        access(DEVICE_NODE, W_OK) == 0 ? "writable" : "missing",
        access(ACTUATOR_NODE, W_OK) == 0 ? "writable" : "missing");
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
    return is_device(o) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                   const AudioServerPlugInClientInfo *c)
{
    (void)d;
    say("RemoveDeviceClient obj=%u client=%u", (unsigned)o, c ? (unsigned)c->mClientID : 0U);
    return is_device(o) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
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
    *settable = (is_device(o) && (a->mSelector == kAudioDevicePropertyNominalSampleRate ||
                                  a->mSelector == kAudioDevicePropertyBufferFrameSize)) ||
                (is_stream(o) && (a->mSelector == kAudioStreamPropertyVirtualFormat ||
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
            return 2 * sizeof(AudioObjectID);
        case kAudioPlugInPropertyTranslateUIDToDevice:
            return sizeof(AudioObjectID);
        case kAudioPlugInPropertyResourceBundle:
            return CF(0);
        }
    } else if (is_device(o)) {
        UInt32 ch = o == kDevice ? PEARL_HAL_CHANNELS : 1U;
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
        case kAudioDevicePropertyBufferFrameSize:
            return sizeof(UInt32);
        case kAudioDevicePropertyNominalSampleRate:
            return sizeof(Float64);
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyBufferFrameSizeRange:
            return sizeof(AudioValueRange);
        case kAudioDevicePropertyPreferredChannelsForStereo:
            return o == kDevice ? 2 * sizeof(UInt32) : UINT32_MAX;
        case kAudioDevicePropertyPreferredChannelLayout:
            return (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                            ch * sizeof(AudioChannelDescription));
        }
    } else if (is_stream(o)) {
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
    int known = (o == kPlugIn || is_device(o) || is_stream(o)) &&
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
        PUT(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
        PUT(AudioClassID, o == kPlugIn ? kAudioPlugInClassID
                          : is_device(o) ? kAudioDeviceClassID : kAudioStreamClassID);
    case kAudioObjectPropertyOwner:
        PUT(AudioObjectID, o == kPlugIn ? kAudioObjectUnknown
                           : is_device(o) ? kPlugIn
                           : o == kStream ? kDevice : kActuatorDevice);
    case kAudioObjectPropertyManufacturer:
        PUT(CFStringRef, CFSTR("Pearl-XNU"));
    case kAudioPlugInPropertyResourceBundle:
        PUT(CFStringRef, CFSTR(""));
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        AudioObjectID id = kAudioObjectUnknown;
        if (qs == sizeof(CFStringRef) && q && *(CFStringRef const *)q) {
            if (CFEqual(*(CFStringRef const *)q, CFSTR(DEVICE_UID)))
                id = kDevice;
            else if (CFEqual(*(CFStringRef const *)q, CFSTR(ACTUATOR_UID)))
                id = kActuatorDevice;
        }
        PUT(AudioObjectID, id);
    }
    case kAudioObjectPropertyName:
        PUT(CFStringRef, o == kDevice ? CFSTR("Pearl Speaker")
                         : o == kActuatorDevice ? CFSTR("Actuator")
                         : o == kStream ? CFSTR("Pearl Speaker Output")
                         : CFSTR("Actuator Output"));
    case kAudioDevicePropertyDeviceUID:
        PUT(CFStringRef, o == kDevice ? CFSTR(DEVICE_UID) : CFSTR(ACTUATOR_UID));
    case kAudioDevicePropertyModelUID:
        PUT(CFStringRef, o == kDevice ? CFSTR(MODEL_UID) : CFSTR(ACTUATOR_MODEL_UID));
    }
    if (o == kPlugIn) {
        /* OwnedObjects / DeviceList */
        if (in < 2 * sizeof(AudioObjectID))
            return kAudioHardwareBadPropertySizeError;
        ((AudioObjectID *)out)[0] = kDevice;
        ((AudioObjectID *)out)[1] = kActuatorDevice;
        *used = 2 * sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    }
    if (is_device(o)) {
        int is_act = (o == kActuatorDevice);
        switch (sel) {
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
            PUT(AudioObjectID, is_act ? kActuatorStream : kStream);
        case kAudioDevicePropertyRelatedDevices:
            PUT(AudioObjectID, o);
        case kAudioDevicePropertyTransportType:
            PUT(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyClockDomain:
            PUT(UInt32, is_act ? 1U : 0U);
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyLatency:
            PUT(UInt32, 0);
        case kAudioDevicePropertySafetyOffset:
            PUT(UInt32, is_act ? 64U : 256U);
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyClockIsStable:
            PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            PUT(UInt32, is_act ? 0U : 1U);
        case kAudioDevicePropertyDeviceIsRunning: {
            pthread_mutex_lock(&state_lock);
            UInt32 running = (is_act ? act_io_clients : io_clients) != 0;
            pthread_mutex_unlock(&state_lock);
            PUT(UInt32, running);
        }
        case kAudioDevicePropertyZeroTimeStampPeriod:
            PUT(UInt32, PEARL_HAL_PERIOD_FRAMES);
        case kAudioDevicePropertyBufferFrameSize: {
            pthread_mutex_lock(&state_lock);
            UInt32 bf = is_act ? act_buf_frames : speaker_buf_frames;
            pthread_mutex_unlock(&state_lock);
            PUT(UInt32, bf);
        }
        case kAudioDevicePropertyBufferFrameSizeRange: {
            AudioValueRange r = {(Float64)BUF_FRAMES_MIN, (Float64)BUF_FRAMES_MAX};
            PUT(AudioValueRange, r);
        }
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
            if (is_act) {
                l->mNumberChannelDescriptions = 1;
                l->mChannelDescriptions[0].mChannelLabel = kPearlChannelLabelMono;
            } else {
                l->mNumberChannelDescriptions = 2;
                l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
                l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            }
            *used = need;
            return kAudioHardwareNoError;
        }
        }
    }
    if (is_stream(o)) {
        UInt32 ch = (o == kStream) ? PEARL_HAL_CHANNELS : 1U;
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
            PUT(AudioStreamBasicDescription, stream_format(ch));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            PearlStreamRangedDescription r;
            r.mFormat = stream_format(ch);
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
    if (a->mSelector == kAudioDevicePropertyBufferFrameSize) {
        if (size < sizeof(UInt32))
            return kAudioHardwareBadPropertySizeError;
        UInt32 v = *(const UInt32 *)data;
        if (v < BUF_FRAMES_MIN || v > BUF_FRAMES_MAX)
            return kAudioHardwareIllegalOperationError;
        pthread_mutex_lock(&state_lock);
        if (o == kActuatorDevice)
            act_buf_frames = v;
        else
            speaker_buf_frames = v;
        pthread_mutex_unlock(&state_lock);
        return kAudioHardwareNoError;
    }
    if (a->mSelector == kAudioStreamPropertyIsActive)
        return kAudioHardwareNoError;
    if (size < sizeof(AudioStreamBasicDescription))
        return kAudioHardwareBadPropertySizeError;
    UInt32 ch = (o == kStream) ? PEARL_HAL_CHANNELS : 1U;
    const AudioStreamBasicDescription *f = data, want = stream_format(ch);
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
    if (d != driver_ref || !is_device(o))
        return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&state_lock);
    if (o == kDevice) {
        if (io_clients++ == 0) {
            clock_state.anchor = mach_absolute_time();
            clock_state.periods = 0;
            pearl_hal_ring_reset(&ring);
            atomic_store(&writer_run, 1);
            writer_started = pthread_create(&writer, NULL, writer_main, NULL) == 0;
            say("StartIO writer=%d", writer_started);
        }
    } else {
        if (act_io_clients++ == 0) {
            act_clock_state.anchor = mach_absolute_time();
            act_clock_state.periods = 0;
            atomic_store(&act_peak_q15, 0);
            atomic_store(&act_active_frames, 0);
            atomic_store(&act_writer_run, 1);
            act_writer_started = pthread_create(&act_writer, NULL, actuator_main, NULL) == 0;
            say("StartIO actuator writer=%d", act_writer_started);
        }
    }
    pthread_mutex_unlock(&state_lock);
    return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client)
{
    (void)client;
    if (d != driver_ref || !is_device(o))
        return kAudioHardwareBadObjectError;
    pthread_t join = 0;
    int joinable = 0;
    pthread_mutex_lock(&state_lock);
    if (o == kDevice) {
        say("StopIO clients=%u", (unsigned)io_clients);
        if (io_clients && --io_clients == 0) {
            atomic_store(&writer_run, 0);
            joinable = writer_started;
            join = writer;
            writer_started = 0;
        }
    } else {
        say("StopIO actuator clients=%u", (unsigned)act_io_clients);
        if (act_io_clients && --act_io_clients == 0) {
            atomic_store(&act_writer_run, 0);
            joinable = act_writer_started;
            join = act_writer;
            act_writer_started = 0;
        }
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
    if (d != driver_ref || !is_device(o))
        return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&state_lock);
    pearl_hal_clock_zero(o == kActuatorDevice ? &act_clock_state : &clock_state,
                         mach_absolute_time(), sample, host_time);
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
    if (o == kDevice && s == kStream) {
        if (op == kAudioServerPlugInIOOperationWriteMix && main) {
            static _Atomic int first = 1;
            if (atomic_exchange(&first, 0))
                say("first WriteMix frames=%u", (unsigned)frames);
            (void)pearl_hal_ring_push(&ring, (const float *)main, frames);
        }
        return kAudioHardwareNoError;
    }
    if (o == kActuatorDevice && s == kActuatorStream) {
        if (op == kAudioServerPlugInIOOperationWriteMix && main) {
            const float *samples = (const float *)main;
            float peak = 0.0f;
            for (UInt32 k = 0; k < frames; k++) {
                float v = samples[k];
                if (!(v == v))
                    continue;
                if (v < 0.0f)
                    v = -v;
                if (v > peak)
                    peak = v;
            }
            uint32_t q = peak >= 1.0f ? 32767U : (uint32_t)(peak * 32767.0f);
            static _Atomic int first_act = 1;
            if (atomic_exchange(&first_act, 0))
                say("first actuator WriteMix frames=%u peak=%u", (unsigned)frames, (unsigned)q);
            if (q >= 260U) {
                uint32_t prev = atomic_load_explicit(&act_peak_q15, memory_order_relaxed);
                while (q > prev &&
                       !atomic_compare_exchange_weak_explicit(&act_peak_q15, &prev, q,
                                                              memory_order_release,
                                                              memory_order_relaxed)) {
                }
                atomic_fetch_add_explicit(&act_active_frames, frames, memory_order_release);
            }
        }
        return kAudioHardwareNoError;
    }
    return kAudioHardwareBadObjectError;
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
