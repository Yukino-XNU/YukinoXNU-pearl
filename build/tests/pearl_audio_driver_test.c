/* SPDX-License-Identifier: MIT */
/* Exercise the production AudioServerPlugIn vtable and writer with public
 * operation numbers. CF objects, device IO and the worker scheduler are the
 * only substitutes; Driver.c, hal.h and core.h are included unchanged.
 */
#define _DEFAULT_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pearl_audio_hal_framework_stubs.h"

static int test_open(const char *path, int flags, ...);
static ssize_t test_write(int fd, const void *data, size_t bytes);
static int test_close(int fd);
static int test_access(const char *path, int mode);
static int test_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                               void *(*entry)(void *), void *argument);
static int test_pthread_join(pthread_t thread, void **result);

#define open test_open
#define write test_write
#define close test_close
#define access test_access
#define pthread_create test_pthread_create
#define pthread_join test_pthread_join
#ifndef PEARL_AUDIO_DRIVER_SOURCE
#define PEARL_AUDIO_DRIVER_SOURCE "../pearl-audio/Driver.c"
#endif
#include PEARL_AUDIO_DRIVER_SOURCE
#undef open
#undef write
#undef close
#undef access
#undef pthread_create
#undef pthread_join

/* Public arm64 ABI sizes and offsets, rather than a second HAL declaration. */
_Static_assert(sizeof(AudioObjectPropertyAddress) == 12, "property address ABI");
_Static_assert(sizeof(AudioServerPlugInClientInfo) == 24, "client info ABI");
_Static_assert(offsetof(AudioServerPlugInClientInfo, mIsNativeEndian) == 8, "client endian ABI");
_Static_assert(offsetof(AudioServerPlugInClientInfo, mBundleID) == 16, "client bundle ABI");
_Static_assert(sizeof(PearlStreamRangedDescription) == 56, "ranged stream ABI");
_Static_assert(offsetof(PearlStreamRangedDescription, mSampleRateRange) == 40, "range ABI");
_Static_assert(sizeof(AudioServerPlugInDriverInterface) == 184, "driver vtable ABI");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, QueryInterface) == 8, "COM ABI");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, Initialize) == 32, "initialize ABI");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, StartIO) == 128, "start ABI");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, GetZeroTimeStamp) == 144, "clock ABI");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, DoIOOperation) == 168, "IO ABI");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, EndIOOperation) == 176, "end ABI");

static UInt64 test_now = 1000000000ULL;
static void *(*worker_entry)(void *);
static void *worker_argument;
static unsigned worker_creates, worker_joins, device_opens, device_closes;
static unsigned haptic_opens, haptic_closes, haptic_writes;
static int16_t device_pcm[16];
static size_t device_bytes;
static uint8_t haptic_pkts[4][4];

Boolean CFEqual(CFTypeRef left, CFTypeRef right)
{
    return left && right && !strcmp(left, right);
}

static void uuid_string(char out[33], const UInt8 bytes[16])
{
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 16; i++) {
        out[2U * i] = hex[bytes[i] >> 4];
        out[2U * i + 1U] = hex[bytes[i] & 15U];
    }
    out[32] = 0;
}

CFUUIDRef CFUUIDCreateFromUUIDBytes(CFAllocatorRef allocator, CFUUIDBytes bytes)
{
    (void)allocator;
    char *value = malloc(33);
    assert(value);
    uuid_string(value, (const UInt8 *)&bytes);
    return value;
}

void CFRelease(CFTypeRef value)
{
    free((void *)value); /* Driver.c releases only newly created UUIDs. */
}

CFUUIDRef CFUUIDGetConstantUUIDWithBytes(CFAllocatorRef allocator,
    UInt8 b0, UInt8 b1, UInt8 b2, UInt8 b3,
    UInt8 b4, UInt8 b5, UInt8 b6, UInt8 b7,
    UInt8 b8, UInt8 b9, UInt8 b10, UInt8 b11,
    UInt8 b12, UInt8 b13, UInt8 b14, UInt8 b15)
{
    (void)allocator;
    static char constants[8][33];
    static unsigned count;
    const UInt8 bytes[16] = {b0, b1, b2, b3, b4, b5, b6, b7,
                             b8, b9, b10, b11, b12, b13, b14, b15};
    char value[33];
    uuid_string(value, bytes);
    for (unsigned i = 0; i < count; i++)
        if (!strcmp(constants[i], value))
            return constants[i];
    assert(count < 8);
    memcpy(constants[count], value, sizeof(value));
    return constants[count++];
}

UInt64 mach_absolute_time(void)
{
    return test_now;
}

int mach_timebase_info(mach_timebase_info_data_t *timebase)
{
    *timebase = (mach_timebase_info_data_t){1, 1};
    return 0;
}

static int test_open(const char *path, int flags, ...)
{
    if (!strcmp(path, "/dev/console") || !strcmp(path, "/private/var/tmp/PearlAudio.log"))
        return 201;
    if (!strcmp(path, "/dev/pearl-haptic")) {
        assert((flags & O_ACCMODE) == O_WRONLY);
        haptic_opens++;
        return 203;
    }
    assert(!strcmp(path, "/dev/redwood-audio"));
    assert((flags & O_ACCMODE) == O_WRONLY);
    device_opens++;
    return 202;
}

static ssize_t test_write(int fd, const void *data, size_t bytes)
{
    if (fd == 201)
        return (ssize_t)bytes;
    if (fd == 203) {
        assert(bytes == 4 && haptic_writes < 4);
        memcpy(haptic_pkts[haptic_writes++], data, 4);
        atomic_store(&act_writer_run, 0); /* finish scheduled actuator worker after first write */
        return 4;
    }
    assert(fd == 202 && bytes <= sizeof(device_pcm));
    assert(device_bytes == 0);
    memcpy(device_pcm, data, bytes);
    device_bytes = bytes;
    atomic_store(&writer_run, 0); /* finish this scheduled worker after one write */
    return (ssize_t)bytes;
}

static int test_close(int fd)
{
    if (fd == 202)
        device_closes++;
    else if (fd == 203)
        haptic_closes++;
    else
        assert(fd == 201);
    return 0;
}

static int test_access(const char *path, int mode)
{
    assert((!strcmp(path, "/dev/redwood-audio") || !strcmp(path, "/dev/pearl-haptic")) &&
           mode == W_OK);
    return 0;
}

static int test_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                               void *(*entry)(void *), void *argument)
{
    assert(!attr);
    *thread = (pthread_t)0x1234;
    worker_entry = entry;
    worker_argument = argument;
    worker_creates++;
    return 0;
}

static int test_pthread_join(pthread_t thread, void **result)
{
    assert(thread == (pthread_t)0x1234 && !result);
    worker_joins++;
    return 0;
}

static AudioObjectID first_object(AudioServerPlugInDriverRef driver,
    AudioObjectID owner, UInt32 selector, UInt32 scope)
{
    AudioObjectPropertyAddress address = {selector, scope, 0};
    UInt32 bytes = 0, used = 0;
    AudioObjectID object = 0;
    assert((*driver)->GetPropertyDataSize(driver, owner, 0, &address, 0, NULL, &bytes) == 0);
    assert(bytes == sizeof(object));
    assert((*driver)->GetPropertyData(driver, owner, 0, &address, 0, NULL,
                                      sizeof(object), &used, &object) == 0);
    assert(used == sizeof(object) && object);
    return object;
}

int main(void)
{
    /* Apple AudioServerPlugIn.h: operation WriteMix='rite' (0x72697465).
     * Passing this literal is essential: using the driver's own constant
     * would have concealed the old 'wmix' declaration.
     */
    const UInt32 public_write_mix = 0x72697465U;
    AudioServerPlugInDriverRef driver = PearlAudioFactory(NULL, kAudioServerPlugInTypeUUID);
    assert(driver && !PearlAudioFactory(NULL, CFSTR("unrelated")));
    CFUUIDBytes interface_uuid = {0xee, 0xa5, 0x77, 0x3d, 0xcc, 0x43, 0x49, 0xf1,
                                  0x8e, 0x00, 0x8f, 0x96, 0xe7, 0xd2, 0x3b, 0x17};
    void *queried = NULL;
    assert((*driver)->QueryInterface(driver, interface_uuid, &queried) == S_OK);
    assert(queried == driver && (*driver)->Release(driver) == 1);
    assert((*driver)->Initialize(driver, NULL) == 0);
    AudioObjectPropertyAddress devlist_addr = {0x64657623U, 0x676c6f62U, 0}; /* dev#, glob */
    UInt32 devlist_bytes = 0, devlist_used = 0;
    AudioObjectID devices[2] = {0, 0};
    assert((*driver)->GetPropertyDataSize(driver, 1, 0, &devlist_addr, 0, NULL, &devlist_bytes) == 0);
    assert(devlist_bytes == sizeof(devices));
    assert((*driver)->GetPropertyData(driver, 1, 0, &devlist_addr, 0, NULL,
                                      sizeof(devices), &devlist_used, devices) == 0);
    assert(devlist_used == sizeof(devices) && devices[0] == 2 && devices[1] == 4);
    AudioObjectID device = devices[0];
    AudioObjectID actuator = devices[1];
    AudioObjectID stream = first_object(driver, device, 0x73746d23U, 0x6f757470U); /* stm#, outp */
    AudioObjectID act_stream = first_object(driver, actuator, 0x73746d23U, 0x6f757470U);

    /* Verify VirtualAudioDevice_Actuator UID translation & mono 48kHz format. */
    AudioObjectPropertyAddress uidd_addr = {0x75696464U, 0x676c6f62U, 0}; /* uidd, glob */
    CFStringRef act_uid = CFSTR("VirtualAudioDevice_Actuator");
    AudioObjectID translated = 0;
    UInt32 used = 0;
    assert((*driver)->GetPropertyData(driver, 1, 0, &uidd_addr, sizeof(act_uid), &act_uid,
                                      sizeof(translated), &used, &translated) == 0);
    assert(used == sizeof(translated) && translated == actuator);

    AudioObjectPropertyAddress format_address = {0x73666d74U, 0x676c6f62U, 0}; /* sfmt */
    AudioStreamBasicDescription format;
    assert((*driver)->GetPropertyData(driver, stream, 0, &format_address, 0, NULL,
                                      sizeof(format), &used, &format) == 0);
    assert(used == sizeof(format) && format.mSampleRate == 48000.0);
    assert(format.mFormatID == 0x6c70636dU && format.mFormatFlags == 9U);
    assert(format.mChannelsPerFrame == 2 && format.mBitsPerChannel == 32);
    assert(format.mBytesPerFrame == 8 && format.mBytesPerPacket == 8);

    AudioStreamBasicDescription act_fmt;
    assert((*driver)->GetPropertyData(driver, act_stream, 0, &format_address, 0, NULL,
                                      sizeof(act_fmt), &used, &act_fmt) == 0);
    assert(used == sizeof(act_fmt) && act_fmt.mSampleRate == 48000.0);
    assert(act_fmt.mChannelsPerFrame == 1 && act_fmt.mBytesPerFrame == 4);

    Boolean will = false, in_place = false;
    assert((*driver)->WillDoIOOperation(driver, device, 10, public_write_mix, &will, &in_place) == 0);
    assert(will && in_place);
    assert((*driver)->WillDoIOOperation(driver, device, 10, 0x776d6978U, &will, &in_place) == 0);
    assert(!will); /* the old, unpublished 'wmix' must not be advertised */

    assert((*driver)->StartIO(driver, device, 10) == 0);
    assert((*driver)->StartIO(driver, device, 11) == 0 && worker_creates == 1);
    const float samples[8] = {0.5f, -0.5f, 1.0f, -1.0f, __builtin_nanf(""), 0.25f, 0.0f, 2.0f};
    const int16_t expected[8] = {16384, -16384, 32767, -32768, 0, 8192, 0, 32767};
    assert((*driver)->DoIOOperation(driver, device, stream + 1, 10, public_write_mix,
                                    4, NULL, (void *)samples, NULL) == kAudioHardwareBadObjectError);
    assert((*driver)->DoIOOperation(driver, device, stream, 10, 0x776d6978U,
                                    4, NULL, (void *)samples, NULL) == 0);
    assert(atomic_load(&ring.head) == 0);
    assert((*driver)->BeginIOOperation(driver, device, 10, public_write_mix, 4, NULL) == 0);
    assert((*driver)->DoIOOperation(driver, device, stream, 10, public_write_mix,
                                    4, NULL, (void *)samples, NULL) == 0);
    assert((*driver)->EndIOOperation(driver, device, 10, public_write_mix, 4, NULL) == 0);
    assert(worker_entry && worker_entry(worker_argument) == NULL);
    assert(device_bytes == sizeof(expected) && !memcmp(device_pcm, expected, sizeof(expected)));
    assert(device_opens == 1 && device_closes == 1 && atomic_load(&ring.head) == atomic_load(&ring.tail));
    assert((*driver)->StopIO(driver, device, 10) == 0 && worker_joins == 0);
    assert((*driver)->StopIO(driver, device, 11) == 0 && worker_joins == 1);

    /* Verify VirtualAudioDevice_Actuator WriteMix -> 4-byte haptic packet + STOP. */
    assert((*driver)->StartIO(driver, actuator, 20) == 0 && worker_creates == 2);
    const float haptic_wave[4] = {0.0f, 0.75f, -0.5f, 0.0f};
    assert((*driver)->DoIOOperation(driver, actuator, act_stream, 20, public_write_mix,
                                    4, NULL, (void *)haptic_wave, NULL) == 0);
    assert(worker_entry && worker_entry(worker_argument) == NULL);
    assert(haptic_opens == 1 && haptic_closes == 1 && haptic_writes == 2);
    assert(haptic_pkts[0][0] == 0xA5 && haptic_pkts[0][1] == 1 && haptic_pkts[0][2] >= 0x50);
    assert(haptic_pkts[1][0] == 0xA5 && haptic_pkts[1][1] == 0);
    assert((*driver)->StopIO(driver, actuator, 20) == 0 && worker_joins == 2);
    puts("pearl_audio_driver_test: public rite -> production HAL -> s16 device write ok");
    return 0;
}
