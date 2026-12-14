/* SPDX-License-Identifier: MIT */
/* Host stand-ins for the Apple frameworks used by the real Driver.c.
 * HAL declarations and implementation always come from build/pearl-audio.
 * These primitive layouts match the arm64 iPhoneOS SDK; no HAL selectors or
 * operation IDs are supplied here, so the test can detect a wrong driver ABI.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t Boolean;
typedef uint8_t UInt8;
typedef uint32_t UInt32;
typedef uint64_t UInt64;
typedef float Float32;
typedef double Float64;
typedef int32_t OSStatus;
typedef int32_t HRESULT;
typedef uint32_t ULONG;
typedef void *LPVOID;
typedef const void *CFAllocatorRef;
typedef const void *CFTypeRef;
typedef const char *CFStringRef;
typedef const char *CFUUIDRef;
typedef const void *CFDictionaryRef;
typedef const void *CFPropertyListRef;

typedef struct {
    UInt8 byte0, byte1, byte2, byte3, byte4, byte5, byte6, byte7;
    UInt8 byte8, byte9, byte10, byte11, byte12, byte13, byte14, byte15;
} CFUUIDBytes;
typedef CFUUIDBytes REFIID;

#define CFSTR(s) ((CFStringRef)(s))
#define IUnknownUUID ((CFUUIDRef)"0000000000000000c000000000000046")
#define S_OK ((HRESULT)0)
#define E_POINTER ((HRESULT)0x80004003U)
#define E_NOINTERFACE ((HRESULT)0x80004002U)

Boolean CFEqual(CFTypeRef left, CFTypeRef right);
CFTypeRef CFRetain(CFTypeRef value);
void CFRelease(CFTypeRef value);
CFUUIDRef CFUUIDCreateFromUUIDBytes(CFAllocatorRef allocator, CFUUIDBytes bytes);
CFUUIDRef CFUUIDGetConstantUUIDWithBytes(CFAllocatorRef allocator,
    UInt8 b0, UInt8 b1, UInt8 b2, UInt8 b3,
    UInt8 b4, UInt8 b5, UInt8 b6, UInt8 b7,
    UInt8 b8, UInt8 b9, UInt8 b10, UInt8 b11,
    UInt8 b12, UInt8 b13, UInt8 b14, UInt8 b15);

typedef struct {
    Float64 mMinimum, mMaximum;
} AudioValueRange;
typedef struct {
    Float64 mSampleRate;
    UInt32 mFormatID, mFormatFlags, mBytesPerPacket, mFramesPerPacket;
    UInt32 mBytesPerFrame, mChannelsPerFrame, mBitsPerChannel, mReserved;
} AudioStreamBasicDescription;
typedef struct {
    UInt32 mChannelLabel, mChannelFlags;
    Float32 mCoordinates[3];
} AudioChannelDescription;
typedef struct {
    UInt32 mChannelLayoutTag, mChannelBitmap, mNumberChannelDescriptions;
    AudioChannelDescription mChannelDescriptions[1];
} AudioChannelLayout;

enum {
    kAudioFormatLinearPCM = 0x6c70636dU,
    kAudioFormatFlagIsFloat = 1U,
    kAudioFormatFlagsNativeEndian = 0U,
    kAudioFormatFlagIsPacked = 8U,
    kAudioChannelLayoutTag_UseChannelDescriptions = 0U,
    kAudioChannelLabel_Left = 1U,
    kAudioChannelLabel_Right = 2U,
    kAudioChannelLabel_Mono = 42U,
};

typedef struct {
    UInt32 numer, denom;
} mach_timebase_info_data_t;
UInt64 mach_absolute_time(void);
int mach_timebase_info(mach_timebase_info_data_t *timebase);
