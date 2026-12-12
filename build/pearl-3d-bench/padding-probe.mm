// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <unistd.h>
#include <time.h>
#include <initializer_list>
#include "padding-probe.h"
#include "../pearl-metal/probe-check.h"

static NSString *snapshot(size_t (*telemetry)(char *, size_t)) {
    if (!telemetry) return @"unavailable";
    char text[8192] = {};
    telemetry(text, sizeof(text));
    return [NSString stringWithUTF8String:text] ?: @"invalid";
}

static id<MTLCommandBuffer> stalledCommand;
static IOSurfaceRef stalledSurface;

static NSDictionary *probe(id<MTLDevice> device, NSUInteger row, BOOL padded) {
    const NSUInteger width = 1125, height = 2562, tileRows = (height + 3) & ~3UL;
    const NSUInteger page = (NSUInteger)getpagesize();
    const NSUInteger storage = row * (padded ? tileRows : height);
    // The final 64 bytes of the padded case are an out-of-bounds sentinel.
    const NSUInteger capacity = (storage + (padded ? 64 : 0) + page - 1) & ~(page - 1);
    NSMutableDictionary *result = [@{
        @"row": @(row), @"width": @(width), @"height": @(height),
        @"padded": @(padded), @"requested_bytes": @(capacity)
    } mutableCopy];
    NSDictionary *properties = @{
        (__bridge id)kIOSurfaceWidth: @(width), (__bridge id)kIOSurfaceHeight: @(height),
        (__bridge id)kIOSurfaceBytesPerElement: @4, (__bridge id)kIOSurfaceBytesPerRow: @(row),
        (__bridge id)kIOSurfacePixelFormat: @((uint32_t)0x42475241),
        (__bridge id)kIOSurfaceAllocSize: @(capacity)
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (!surface) { result[@"error"] = @"IOSurfaceCreate"; return result; }
    @try {
        if (IOSurfaceLock(surface, 0, nullptr) != KERN_SUCCESS) {
            result[@"error"] = @"initial lock";
        } else {
            void *base = IOSurfaceGetBaseAddress(surface);
            const size_t allocation = IOSurfaceGetAllocSize(surface);
            const size_t pitch = IOSurfaceGetBytesPerRow(surface);
            result[@"allocation_bytes"] = @(allocation);
            result[@"actual_row"] = @(pitch);
            if (base && allocation >= capacity && pitch == row)
                memset(base, 0xaa, allocation);
            else result[@"error"] = @"unexpected mapping geometry";
            IOSurfaceUnlock(surface, 0, nullptr);
            if (!result[@"error"]) {
                MTLTextureDescriptor *d = [MTLTextureDescriptor
                    texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                    width:width height:height mipmapped:NO];
                d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                d.storageMode = MTLStorageModeShared;
                id<MTLTexture> texture = [device newTextureWithDescriptor:d iosurface:surface plane:0];
                if (!texture) result[@"error"] = @"texture import";
                else {
                    id<MTLCommandQueue> queue = [device newCommandQueue];
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
                    pass.colorAttachments[0].texture = texture;
                    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
                    id<MTLRenderCommandEncoder> encoder = [cb renderCommandEncoderWithDescriptor:pass];
                    [encoder endEncoding];
                    dispatch_semaphore_t finished = dispatch_semaphore_create(0);
                    [cb addCompletedHandler:^(id<MTLCommandBuffer> command) {
                        dispatch_semaphore_signal(finished);
                    }];
                    uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    [cb commit];
                    BOOL timedOut = dispatch_semaphore_wait(finished,
                        dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) != 0;
                    if (timedOut) {
                        stalledCommand = cb;
                        stalledSurface = (IOSurfaceRef)CFRetain(surface);
                    }
                    result[@"commit_wait_ms"] = @((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e6);
                    result[@"status"] = @(cb.status);
                    if (timedOut) result[@"error"] = @"GPU completion timeout; storage retained";
                    else if (cb.error) result[@"error"] = cb.error.localizedDescription ?: @"GPU command failed";
                    else if (!encoder || cb.status != MTLCommandBufferStatusCompleted)
                        result[@"error"] = @"incomplete GPU command";
                    else if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) != KERN_SUCCESS)
                        result[@"error"] = @"readback lock";
                    else {
                        const unsigned char *pixels = (const unsigned char *)IOSurfaceGetBaseAddress(surface);
                        const auto check = pearl_metal_probe_check(pixels, allocation, row, width, height, 0xff00ff00);
                        result[@"pixels_valid"] = @(check.valid);
                        result[@"wrong_pixels"] = @(check.wrong);
                        result[@"first"] = @(check.first);
                        result[@"middle"] = @(check.middle);
                        const size_t tileSpan = row * tileRows;
                        result[@"tail_guard_checked"] = @(allocation > tileSpan);
                        if (allocation > tileSpan)
                            result[@"tail_guard_wrong_bytes"] = @(pearl_metal_probe_guard(pixels, allocation, 0, tileSpan));
                        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
                    }
                }
            }
        }
    } @catch (NSException *exception) {
        result[@"error"] = exception.reason ?: @"probe exception";
    }
    CFRelease(surface);
    return result;
}

void PearlRunSurfacePaddingProbe(id<MTLDevice> device, size_t (*telemetry)(char *, size_t)) {
    if (access("/private/var/tmp/pearl-bench3d-padding-probe", F_OK)) return;
    NSMutableArray *cases = [NSMutableArray new];
    NSString *before = snapshot(telemetry);
    for (NSUInteger row : { (NSUInteger)4608, (NSUInteger)4544 }) {
        for (BOOL padded : { NO, YES }) {
            if (stalledCommand || stalledSurface) break;
            @autoreleasepool {
                NSMutableDictionary *result = [probe(device, row, padded) mutableCopy];
                result[@"native_telemetry"] = snapshot(telemetry);
                [cases addObject:result];
            }
        }
    }
    NSDictionary *report = @{@"schema": @1, @"before": before, @"cases": cases};
    NSData *json = [NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingPrettyPrinted error:nil];
    [json writeToFile:@"/private/var/tmp/pearl-bench3d-padding-probe.json" atomically:YES];
}
