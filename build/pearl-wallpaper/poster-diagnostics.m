// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach.h>
#import <objc/message.h>
#import <objc/objc-exception.h>
#import <objc/runtime.h>
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <lk/mali_uapi.h>

/* WallpaperKit and PaperBoardUI classes are already loaded in PosterBoard.
 * These declarations only teach the compiler the private selectors; the
 * implementations come from the system frameworks at runtime. */
@interface WKWallpaperBundle : NSObject
- (instancetype)initWithURL:(NSURL *)url;
@end

@interface WKDefaultWallpaperManager : NSObject
+ (instancetype)defaultWallpaperManager;
- (id)defaultWallpaperBundle;
- (id)_defaultWallpaperLookup;
@end

@interface PBUIWallpaperConfigurationManager : NSObject
- (void)setWallpaperBundle:(id)bundle appearance:(NSInteger)appearance;
@end

static unsigned messages;
static unsigned criticalMessages;
static __thread bool recording;
static __thread bool describingException;

static bool isPosterProcess(void)
{
    const char *name = getprogname();
    return name && (!strcmp(name, "PosterBoard") || !strcmp(name, "PaperBoard"));
}

static void recordEvidence(os_log_type_t type, const char *text, bool marker)
{
    if (!text || recording || !isPosterProcess() ||
        (!marker && __atomic_fetch_add(&messages, 1, __ATOMIC_RELAXED) >= 100)) return;
    recording = true;
    char path[180], message[sizeof(((struct mali_log_in *)0)->text)];
    snprintf(path, sizeof(path), "/private/var/tmp/PearlWallpaper-%s-live61.log", getprogname());
    // Keep the format literal as evidence; packed os_log arguments are not
    // printf varargs and must never be interpreted as such.
    snprintf(message, sizeof(message), "PearlWallpaper: %s log[%u] %.130s", getprogname(), type, text);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        dprintf(fd, "type=%u evidence=%.768s\n", type, text);
        close(fd);
    }
    io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching(MALI_SERVICE));
    if (service) {
        io_connect_t connection = IO_OBJECT_NULL;
        if (IOServiceOpen(service, mach_task_self(), 0, &connection) == KERN_SUCCESS) {
            struct mali_log_in record = {0};
            strlcpy(record.text, message, sizeof(record.text));
            IOConnectCallStructMethod(connection, MALI_LOG, &record, sizeof(record), NULL, NULL);
            IOServiceClose(connection);
        }
        IOObjectRelease(service);
    }
    recording = false;
}

static void recordFormat(os_log_type_t type, const char *format)
{
    recordEvidence(type, format, false);
}

static void recordCritical(const char *text)
{
    /* Startup logs must not consume the assertion/exception evidence budget.
     * This reserved path has a separate bound, like the single constructor. */
    if (__atomic_fetch_add(&criticalMessages, 1, __ATOMIC_RELAXED) < 64)
        recordEvidence(OS_LOG_TYPE_FAULT, text, true);
}

/* The captured root was created without a selected wallpaper.  SpringBoard's
 * wallpaper manager can restore the default configuration, but PosterBoard is
 * the process that owns the poster data store and already has PaperBoardUI
 * linked.  Ask that manager once, then let SpringBoard observe the change.
 * The marker keeps later boots from resetting a user's own selection. */
static void restoreDefaultWallpaper(void)
{
    char text[512];
    int marker = open("/private/var/tmp/PearlWallpaper-default-restore",
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (marker < 0) {
        snprintf(text, sizeof(text), "wallpaper restore: marker errno=%d", errno);
        recordCritical(text);
        return;
    }
    close(marker);

    Class managerClass = NSClassFromString(@"PBUIWallpaperConfigurationManager");
    snprintf(text, sizeof(text), "wallpaper restore: manager class=%s",
             managerClass ? class_getName(managerClass) : "(nil)");
    recordCritical(text);
    if (!managerClass)
        return;

    id manager = nil;
    @try {
        manager = [[managerClass alloc] init];
    } @catch (NSException *exception) {
        snprintf(text, sizeof(text), "wallpaper restore: init exception=%s",
                 exception.reason.UTF8String ?: "(null)");
        recordCritical(text);
    }
    snprintf(text, sizeof(text), "wallpaper restore: manager=%s",
             manager ? object_getClassName(manager) : "(nil)");
    recordCritical(text);

    SEL selector = sel_registerName("restoreDefaultWallpaperForAllVariantsAndNotify:");
    if (!manager || ![manager respondsToSelector:selector]) {
        recordCritical("wallpaper restore: selector unavailable");
        return;
    }

    @try {
        NSMethodSignature *signature = [manager methodSignatureForSelector:selector];
        NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
        [invocation setTarget:manager];
        [invocation setSelector:selector];
        BOOL notify = YES;
        [invocation setArgument:&notify atIndex:2];
        [invocation invoke];
        recordCritical("wallpaper restore: default configuration requested");
    } @catch (NSException *exception) {
        snprintf(text, sizeof(text), "wallpaper restore: invoke exception=%s",
                 exception.reason.UTF8String ?: "(null)");
        recordCritical(text);
        return;
    }

    CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
        CFSTR("SBWallpaperDidChangeNotification"), NULL, NULL, true);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC),
                   dispatch_get_main_queue(), ^{
        @try {
            id home = [manager valueForKey:@"homeScreenWallpaperConfiguration"];
            id lock = [manager valueForKey:@"lockScreenWallpaperConfiguration"];
            NSString *homeText = home ? [home description] : @"(nil)";
            NSString *lockText = lock ? [lock description] : @"(nil)";
            char detail[512];
            snprintf(detail, sizeof(detail), "wallpaper restore: home=%s lock=%s",
                     homeText.UTF8String ?: "", lockText.UTF8String ?: "");
            recordCritical(detail);
        } @catch (NSException *exception) {
            char detail[256];
            snprintf(detail, sizeof(detail), "wallpaper restore: inspect exception=%s",
                     exception.reason.UTF8String ?: "(null)");
            recordCritical(detail);
        }
    });
}

/* The default lookup fell back to a color wallpaper.  Load the installed
 * 7600 bundle directly and hand it to the same manager, so the collection
 * index is not required for this one-shot bootstrap. */
static void installWallpaperBundle(void)
{
    char text[512];
    int marker = open("/private/var/tmp/PearlWallpaper-bundle2",
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (marker < 0) {
        snprintf(text, sizeof(text), "bundle: marker errno=%d", errno);
        recordCritical(text);
        return;
    }
    close(marker);

    void *wallpaperKit = dlopen(
        "/System/Library/PrivateFrameworks/WallpaperKit.framework/WallpaperKit",
        RTLD_NOW | RTLD_LOCAL);
    const char *dlError = wallpaperKit ? NULL : dlerror();
    snprintf(text, sizeof(text), "bundle: WallpaperKit=%p error=%s",
             wallpaperKit, dlError ? dlError : "none");
    recordCritical(text);

    Class managerClass = NSClassFromString(@"PBUIWallpaperConfigurationManager");
    PBUIWallpaperConfigurationManager *manager =
        managerClass ? [[managerClass alloc] init] : nil;
    snprintf(text, sizeof(text), "bundle: manager=%s",
             manager ? object_getClassName(manager) : "(nil)");
    recordCritical(text);

    Class defaultClass = NSClassFromString(@"WKDefaultWallpaperManager");
    id (*msgSendId)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
    id defaultManager = defaultClass ?
        msgSendId(defaultClass, sel_registerName("defaultWallpaperManager")) : nil;
    id defaultBundle = defaultManager ?
        msgSendId(defaultManager, sel_registerName("defaultWallpaperBundle")) : nil;
    id lookup = defaultManager ?
        msgSendId(defaultManager, sel_registerName("_defaultWallpaperLookup")) : nil;
    NSString *lookupText = lookup ? [lookup description] : @"(nil)";
    snprintf(text, sizeof(text), "bundle: default manager=%s bundle=%s lookup=%.300s",
             defaultManager ? object_getClassName(defaultManager) : "(nil)",
             defaultBundle ? object_getClassName(defaultBundle) : "(nil)",
             lookupText.UTF8String ?: "");
    recordCritical(text);
    if (defaultBundle) {
        NSString *desc = [defaultBundle description];
        snprintf(text, sizeof(text), "bundle: default=%.400s", desc.UTF8String ?: "");
        recordCritical(text);
    }

    Class bundleClass = NSClassFromString(@"WKWallpaperBundle");
    snprintf(text, sizeof(text), "bundle: class=%s",
             bundleClass ? class_getName(bundleClass) : "(nil)");
    recordCritical(text);
    NSURL *url = [NSURL fileURLWithPath:
        @"/Library/Wallpaper/Collections/iOS_16_Default.wallpaperCollection/Wallpapers/7600.iOS_16_Default-430w-932h@3x~iphone.wallpaper"];
    snprintf(text, sizeof(text), "bundle: url=%s", url.path.UTF8String ?: "(nil)");
    recordCritical(text);
    id bundle = nil;
    if (bundleClass) {
        @try {
            id (*msgSendInit)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
            bundle = msgSendInit([bundleClass alloc],
                sel_registerName("initWithURL:"), url);
        } @catch (NSException *exception) {
            snprintf(text, sizeof(text), "bundle: initWithURL exception=%s",
                     exception.reason.UTF8String ?: "(null)");
            recordCritical(text);
        }
    }
    NSString *bundleText = bundle ? [bundle description] : @"(nil)";
    snprintf(text, sizeof(text), "bundle: direct=%.400s", bundleText.UTF8String ?: "");
    recordCritical(text);
    if (!bundle)
        bundle = defaultBundle;

    SEL selector = sel_registerName("setWallpaperBundle:appearance:");
    if (!manager || !bundle || ![manager respondsToSelector:selector]) {
        recordCritical("bundle: manager/bundle/selector unavailable");
        unlink("/private/var/tmp/PearlWallpaper-bundle2");
        restoreDefaultWallpaper();
        return;
    }
    @try {
        void (*msgSendSet)(id, SEL, id, NSInteger) =
            (void (*)(id, SEL, id, NSInteger))objc_msgSend;
        msgSendSet(manager, selector, bundle, 0);
        recordCritical("bundle: setWallpaperBundle invoked");
    } @catch (NSException *exception) {
        snprintf(text, sizeof(text), "bundle: set exception=%s",
                 exception.reason.UTF8String ?: "(null)");
        recordCritical(text);
        unlink("/private/var/tmp/PearlWallpaper-bundle2");
        return;
    }
    CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
        CFSTR("SBWallpaperDidChangeNotification"), NULL, NULL, true);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC),
                   dispatch_get_main_queue(), ^{
        @try {
            id home = [manager valueForKey:@"homeScreenWallpaperConfiguration"];
            id lock = [manager valueForKey:@"lockScreenWallpaperConfiguration"];
            NSString *homeText = home ? [home description] : @"(nil)";
            NSString *lockText = lock ? [lock description] : @"(nil)";
            char detail[512];
            snprintf(detail, sizeof(detail), "bundle: home=%.240s lock=%.240s",
                     homeText.UTF8String ?: "", lockText.UTF8String ?: "");
            recordCritical(detail);
        } @catch (NSException *exception) {
            char detail[256];
            snprintf(detail, sizeof(detail), "bundle: inspect exception=%s",
                     exception.reason.UTF8String ?: "(null)");
            recordCritical(detail);
        }
    });
}

/* The bundle setter did not change the manager configuration.  Apply the
 * flattened 1290x2796 composite as a still wallpaper image instead; the
 * picker uses the same PBUIWallpaperConfigurationManager image path. */
static void installWallpaperImage(void)
{
    char text[512];
    int marker = open("/private/var/tmp/PearlWallpaper-image",
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (marker < 0) {
        snprintf(text, sizeof(text), "image: marker errno=%d", errno);
        recordCritical(text);
        return;
    }
    close(marker);

    Class managerClass = NSClassFromString(@"PBUIWallpaperConfigurationManager");
    id manager = managerClass ? [[managerClass alloc] init] : nil;
    Class imageClass = NSClassFromString(@"UIImage");
    id (*msgSendId)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
    NSString *path = @"/Library/Wallpaper/Collections/iOS_16_Default.wallpaperCollection/Preview.png";
    id image = imageClass ?
        msgSendId(imageClass, sel_registerName("imageWithContentsOfFile:"), path) : nil;
    snprintf(text, sizeof(text), "image: manager=%s image=%s",
             manager ? object_getClassName(manager) : "(nil)",
             image ? object_getClassName(image) : "(nil)");
    recordCritical(text);

    SEL selector = sel_registerName("setWallpaperImage:originalImage:forVariants:options:");
    if (!manager || !image || ![manager respondsToSelector:selector]) {
        recordCritical("image: manager/image/selector unavailable");
        unlink("/private/var/tmp/PearlWallpaper-image");
        installWallpaperBundle();
        return;
    }

    NSIndexSet *variants = [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, 2)];
    Class optionsClass = NSClassFromString(@"PBUIWallpaperOptions");
    id options = optionsClass ? [[optionsClass alloc] init] : nil;
    @try {
        NSMethodSignature *signature = [manager methodSignatureForSelector:selector];
        NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
        [invocation setTarget:manager];
        [invocation setSelector:selector];
        id original = image;
        [invocation setArgument:&image atIndex:2];
        [invocation setArgument:&original atIndex:3];
        [invocation setArgument:&variants atIndex:4];
        [invocation setArgument:&options atIndex:5];
        [invocation invoke];
        recordCritical("image: setWallpaperImage invoked");
    } @catch (NSException *exception) {
        snprintf(text, sizeof(text), "image: set exception=%s",
                 exception.reason.UTF8String ?: "(null)");
        recordCritical(text);
        unlink("/private/var/tmp/PearlWallpaper-image");
        return;
    }

    CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
        CFSTR("SBWallpaperDidChangeNotification"), NULL, NULL, true);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC),
                   dispatch_get_main_queue(), ^{
        @try {
            id home = [manager valueForKey:@"homeScreenWallpaperConfiguration"];
            id lock = [manager valueForKey:@"lockScreenWallpaperConfiguration"];
            NSString *homeText = home ? [home description] : @"(nil)";
            NSString *lockText = lock ? [lock description] : @"(nil)";
            char detail[512];
            snprintf(detail, sizeof(detail), "image: home=%.240s lock=%.240s",
                     homeText.UTF8String ?: "", lockText.UTF8String ?: "");
            recordCritical(detail);
        } @catch (NSException *exception) {
            char detail[256];
            snprintf(detail, sizeof(detail), "image: inspect exception=%s",
                     exception.reason.UTF8String ?: "(null)");
            recordCritical(detail);
        }
    });
}

/* The image data-store setter did not change the manager's live
 * configuration.  Build a PBUIWallpaperConfiguration of the image type and
 * pass it through the manager's public configuration setter. */
static void installWallpaperConfiguration(void)
{
    char text[512];
    int marker = open("/private/var/tmp/PearlWallpaper-config",
                      O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (marker < 0) {
        snprintf(text, sizeof(text), "config: marker errno=%d", errno);
        recordCritical(text);
        return;
    }
    close(marker);

    Class managerClass = NSClassFromString(@"PBUIWallpaperConfigurationManager");
    id manager = managerClass ? [[managerClass alloc] init] : nil;
    Class configClass = NSClassFromString(@"PBUIWallpaperConfiguration");
    Class imageClass = NSClassFromString(@"UIImage");
    Class optionsClass = NSClassFromString(@"PBUIWallpaperOptions");
    id (*msgSendId)(id, SEL, id) = (id (*)(id, SEL, id))objc_msgSend;
    NSString *path = @"/Library/Wallpaper/Collections/iOS_16_Default.wallpaperCollection/Preview.png";
    id image = imageClass ?
        msgSendId(imageClass, sel_registerName("imageWithContentsOfFile:"), path) : nil;
    snprintf(text, sizeof(text), "config: manager=%s configClass=%s image=%s",
             manager ? object_getClassName(manager) : "(nil)",
             configClass ? class_getName(configClass) : "(nil)",
             image ? object_getClassName(image) : "(nil)");
    recordCritical(text);

    NSInteger imageType = -1;
    if (configClass) {
        for (NSInteger type = 0; type < 10; type++) {
            id probe = nil;
            @try {
                probe = ((id (*)(id, SEL, NSInteger, NSInteger))objc_msgSend)(
                    [configClass alloc], sel_registerName("initWithVariant:type:"),
                    0, type);
            } @catch (NSException *exception) {
                snprintf(text, sizeof(text), "config: probe type=%ld exception=%s",
                         (long)type, exception.reason.UTF8String ?: "(null)");
                recordCritical(text);
                continue;
            }
            NSString *desc = probe ? [probe description] : @"(nil)";
            snprintf(text, sizeof(text), "config: type=%ld desc=%.300s",
                     (long)type, desc.UTF8String ?: "");
            recordCritical(text);
            if (desc && [desc containsString:@"wallpaperType: image"])
                imageType = type;
        }
    }
    if (imageType < 0)
        imageType = 1;

    id config = nil;
    if (configClass) {
        @try {
            config = ((id (*)(id, SEL, NSInteger, NSInteger))objc_msgSend)(
                [configClass alloc], sel_registerName("initWithVariant:type:"),
                0, imageType);
        } @catch (NSException *exception) {
            snprintf(text, sizeof(text), "config: create exception=%s",
                     exception.reason.UTF8String ?: "(null)");
            recordCritical(text);
        }
    }
    if (config && image) {
        ((void (*)(id, SEL, id))objc_msgSend)(config,
            sel_registerName("setWallpaperImage:"), image);
        ((void (*)(id, SEL, id))objc_msgSend)(config,
            sel_registerName("setWallpaperOriginalImage:"), image);
    }
    if (config && optionsClass) {
        id options = [[optionsClass alloc] init];
        if (options)
            ((void (*)(id, SEL, id))objc_msgSend)(config,
                sel_registerName("setWallpaperOptions:"), options);
    }

    SEL selector = sel_registerName(
        "setWallpaperConfigurationFromDefaultWallpaperConfiguration:forVariants:wallpaperMode:name:");
    if (!manager || !config || ![manager respondsToSelector:selector]) {
        recordCritical("config: manager/config/selector unavailable");
        unlink("/private/var/tmp/PearlWallpaper-config");
        installWallpaperImage();
        return;
    }

    NSIndexSet *variants = [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, 2)];
    NSInteger mode = 0;
    NSString *name = @"Pearl";
    @try {
        NSMethodSignature *signature = [manager methodSignatureForSelector:selector];
        NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
        [invocation setTarget:manager];
        [invocation setSelector:selector];
        [invocation setArgument:&config atIndex:2];
        [invocation setArgument:&variants atIndex:3];
        [invocation setArgument:&mode atIndex:4];
        [invocation setArgument:&name atIndex:5];
        [invocation invoke];
        recordCritical("config: setWallpaperConfiguration invoked");
    } @catch (NSException *exception) {
        snprintf(text, sizeof(text), "config: set exception=%s",
                 exception.reason.UTF8String ?: "(null)");
        recordCritical(text);
        unlink("/private/var/tmp/PearlWallpaper-config");
        return;
    }

    CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
        CFSTR("SBWallpaperDidChangeNotification"), NULL, NULL, true);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC),
                   dispatch_get_main_queue(), ^{
        @try {
            id home = [manager valueForKey:@"homeScreenWallpaperConfiguration"];
            id lock = [manager valueForKey:@"lockScreenWallpaperConfiguration"];
            NSString *homeText = home ? [home description] : @"(nil)";
            NSString *lockText = lock ? [lock description] : @"(nil)";
            char detail[512];
            snprintf(detail, sizeof(detail), "config: home=%.240s lock=%.240s",
                     homeText.UTF8String ?: "", lockText.UTF8String ?: "");
            recordCritical(detail);
        } @catch (NSException *exception) {
            char detail[256];
            snprintf(detail, sizeof(detail), "config: inspect exception=%s",
                     exception.reason.UTF8String ?: "(null)");
            recordCritical(detail);
        }
    });
}

static void captureLog(void *dso, os_log_t log, os_log_type_t type,
    const char *format, uint8_t *buffer, uint32_t bytes)
{
    recordFormat(type, format);
    _os_log_impl(dso, log, type, format, buffer, bytes);
}
static void captureError(void *dso, os_log_t log, os_log_type_t type,
    const char *format, uint8_t *buffer, uint32_t bytes)
{
    recordFormat(type, format);
    _os_log_error_impl(dso, log, type, format, buffer, bytes);
}
static void captureFault(void *dso, os_log_t log, os_log_type_t type,
    const char *format, uint8_t *buffer, uint32_t bytes)
{
    recordFormat(type, format);
    _os_log_fault_impl(dso, log, type, format, buffer, bytes);
}

__attribute__((noreturn)) static void captureAssertion(const char *function,
    const char *file, int line, const char *expression)
{
    char text[640];
    snprintf(text, sizeof(text), "assert line=%d expr=%.300s function=%.96s file=%.160s",
        line, expression ? expression : "(null)", function ? function : "(null)",
        file ? file : "(null)");
    recordCritical(text);
    __assert_rtn(function, file, line, expression);
}

__attribute__((noreturn)) static void captureException(id exception)
{
    if (!recording && !describingException && isPosterProcess()) {
        describingException = true;
        @try {
            char text[640];
            if ([exception isKindOfClass:[NSException class]]) {
                NSException *value = exception;
                snprintf(text, sizeof(text), "NSException name=%.96s reason=%.480s",
                    value.name.UTF8String ?: "(null)", value.reason.UTF8String ?: "(null)");
            } else {
                snprintf(text, sizeof(text), "objc_exception_throw class=%.160s",
                    exception ? object_getClassName(exception) : "(null)");
            }
            recordCritical(text);
        } @catch (id diagnosticException) {
            (void)diagnosticException;
            recordCritical("exception description unavailable");
        }
        describingException = false;
    }
    /* Capture only: preserve the original throw and crash/unwind behavior. */
    objc_exception_throw(exception);
}
#define POSTER_INTERPOSE(replacement, original) \
    __attribute__((used, section("__DATA,__interpose"))) \
    static const struct { const void *newFunction; const void *oldFunction; } \
    interpose_##original = { (const void *)&replacement, (const void *)&original }
POSTER_INTERPOSE(captureLog, _os_log_impl);
POSTER_INTERPOSE(captureError, _os_log_error_impl);
POSTER_INTERPOSE(captureFault, _os_log_fault_impl);
POSTER_INTERPOSE(captureAssertion, __assert_rtn);
POSTER_INTERPOSE(captureException, objc_exception_throw);

__attribute__((constructor)) static void startDiagnostics(void)
{
    Dl_info image = {0};
    (void)dladdr((const void *)&startDiagnostics, &image);
    char text[240];
    snprintf(text, sizeof(text), "poster diagnostics loaded live61 pid=%d library=%.160s",
        getpid(), image.dli_fname ?: "(unknown)");
    /* The one constructor marker has its own bound, so earlier intercepted
     * framework logs cannot consume the proof that this image was loaded. */
    recordEvidence(OS_LOG_TYPE_DEFAULT, text, true);
    if (isPosterProcess())
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            installWallpaperConfiguration();
        });
}
