// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <lk/mali_uapi.h>

static void logPrewarm(const char *message)
{
    int fd = open("/private/var/tmp/PearlWallpaper-media-h20.log",
        O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0644);
    if (fd >= 0) {
        dprintf(fd, "%s\n", message);
        close(fd);
    }
    io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching(MALI_SERVICE));
    if (!service) return;
    io_connect_t connection = IO_OBJECT_NULL;
    kern_return_t opened = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (opened != KERN_SUCCESS) return;

    struct mali_log_in record = {0};
    strlcpy(record.text, message, sizeof(record.text));
    IOConnectCallStructMethod(connection, MALI_LOG, &record, sizeof(record), NULL, NULL);
    IOServiceClose(connection);
}

static void skipPortraitPrewarm(__unused id receiver, __unused SEL selector,
    unsigned int version, bool semanticStyles)
{
    char message[160];
    snprintf(message, sizeof(message),
        "PearlWallpaper: deferred camera prewarm version=%u semantic=%d", version, semanticStyles);
    logPrewarm(message);
}

__attribute__((constructor)) static void installMediaPrewarmHook(void)
{
    @autoreleasepool {
        if (strcmp(getprogname(), "mediaserverd")) return;
        Class renderer = objc_getClass("BWCoreImageFilterRenderer");
        if (!renderer) {
            dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_LAZY | RTLD_LOCAL);
            renderer = objc_getClass("BWCoreImageFilterRenderer");
        }
        // The private V1 implementation is objc_direct in iOS 16.7.16: it
        // has no runtime Method and its caller branches straight to it.
        // Intercept only the optional camera warmup entry point, leaving
        // rendering and image decoding intact.
        SEL selector = sel_registerName("prewarmPortraitFilterVersion:semanticStyleFilters:");
        Method method = renderer ? class_getClassMethod(renderer, selector) : NULL;
        if (method && !strcmp(method_getTypeEncoding(method), "v24@0:8I16B20")) {
            method_setImplementation(method, (IMP)skipPortraitPrewarm);
            logPrewarm("PearlWallpaper: camera prewarm entry hook installed ABI=v24@0:8I16B20");
        } else {
            logPrewarm("PearlWallpaper: camera portrait-filter prewarm ABI unavailable");
        }
    }
}
