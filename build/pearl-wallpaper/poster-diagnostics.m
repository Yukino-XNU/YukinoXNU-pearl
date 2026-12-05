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

/* PaperBoardUI in the 20H392 userland supplies these implementations. */
enum {
    PBUIWallpaperTypeStatic = 1,
    PBUIWallpaperTypeColor = 4,
    PBUIWallpaperLocationLock = 1U << 0,
    PBUIWallpaperLocationHome = 1U << 1,
};

@protocol PearlWallpaperColor
- (BOOL)getWhite:(CGFloat *)white alpha:(CGFloat *)alpha;
@end

@interface PBUIWallpaperConfiguration : NSObject
@property (readonly) NSInteger wallpaperType;
@property (readonly) id<PearlWallpaperColor> wallpaperColor;
@end

@interface PBUIWallpaperDefaultConfiguration : NSObject
- (instancetype)initStaticWithImageURL:(NSURL *)url;
@end

@interface PBUIWallpaperConfigurationManager : NSObject
@property (readonly) NSInteger wallpaperMode;
@property (readonly) PBUIWallpaperConfiguration *homeScreenWallpaperConfiguration;
@property (readonly) PBUIWallpaperConfiguration *lockScreenWallpaperConfiguration;
- (BOOL)hasWallpaperImageForVariant:(NSInteger)variant wallpaperMode:(NSInteger)mode;
- (BOOL)setWallpaperConfigurationFromDefaultWallpaperConfiguration:
    (PBUIWallpaperDefaultConfiguration *)configuration
    forVariants:(NSInteger)locations wallpaperMode:(NSInteger)mode name:(NSString *)name;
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

#if !defined(PEARL_PROBE_POSTER_HOST)
static bool wallpaperNeedsImage(PBUIWallpaperConfigurationManager *manager,
    PBUIWallpaperConfiguration *configuration, NSInteger variant, NSInteger mode)
{
    if ([manager hasWallpaperImageForVariant:variant wallpaperMode:mode])
        return false;
    if (!configuration || configuration.wallpaperType == PBUIWallpaperTypeStatic)
        return true;
    if (configuration.wallpaperType != PBUIWallpaperTypeColor)
        return false;
    CGFloat white = 0, alpha = 0;
    id<PearlWallpaperColor> color = configuration.wallpaperColor;
    return [color getWhite:&white alpha:&alpha] && white == 0 && alpha == 1;
}

static void installWallpaperConfiguration(void)
{
    NSString *path = @"/Library/Wallpaper/Collections/iOS_16_Default.wallpaperCollection/Preview.png";
    if (![[NSFileManager defaultManager] isReadableFileAtPath:path]) {
        recordCritical("static wallpaper: image unavailable");
        return;
    }

    Class managerClass = NSClassFromString(@"PBUIWallpaperConfigurationManager");
    Class defaultClass = NSClassFromString(@"PBUIWallpaperDefaultConfiguration");
    SEL apply = @selector(setWallpaperConfigurationFromDefaultWallpaperConfiguration:
                          forVariants:wallpaperMode:name:);
    if (![managerClass instancesRespondToSelector:apply] ||
        ![managerClass instancesRespondToSelector:@selector(hasWallpaperImageForVariant:wallpaperMode:)] ||
        ![defaultClass instancesRespondToSelector:@selector(initStaticWithImageURL:)]) {
        recordCritical("static wallpaper: PaperBoardUI entry points unavailable");
        return;
    }

    @try {
        PBUIWallpaperConfigurationManager *manager = [[managerClass alloc] init];
        if (!manager)
            return;
        const NSInteger mode = manager.wallpaperMode;
        NSInteger locations = 0;
        if (wallpaperNeedsImage(manager, manager.lockScreenWallpaperConfiguration, 0, mode))
            locations |= PBUIWallpaperLocationLock;
        if (wallpaperNeedsImage(manager, manager.homeScreenWallpaperConfiguration, 1, mode))
            locations |= PBUIWallpaperLocationHome;
        if (!locations)
            return;

        NSURL *url = [NSURL fileURLWithPath:path];
        PBUIWallpaperDefaultConfiguration *configuration = [[defaultClass alloc] initStaticWithImageURL:url];
        if (!configuration) {
            recordCritical("static wallpaper: image configuration unavailable");
            return;
        }
        if (![manager setWallpaperConfigurationFromDefaultWallpaperConfiguration:configuration
            forVariants:locations wallpaperMode:mode name:@"Pearl"]) {
            recordCritical("static wallpaper: PaperBoardUI rejected the request");
            return;
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try {
                BOOL home = [manager hasWallpaperImageForVariant:1 wallpaperMode:mode];
                BOOL lock = [manager hasWallpaperImageForVariant:0 wallpaperMode:mode];
                char text[160];
                snprintf(text, sizeof(text), "static wallpaper: requested=%ld image readback home=%d lock=%d",
                         (long)locations, home, lock);
                recordCritical(text);
            } @catch (NSException *exception) {
                char text[240];
                snprintf(text, sizeof(text), "static wallpaper: readback failed: %s",
                         exception.reason.UTF8String ?: "(unknown)");
                recordCritical(text);
            }
        });
    } @catch (NSException *exception) {
        char text[240];
        snprintf(text, sizeof(text), "static wallpaper: request failed: %s",
                 exception.reason.UTF8String ?: "(unknown)");
        recordCritical(text);
    }
}

#endif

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
#if !defined(PEARL_PROBE_POSTER_HOST)
    const char *name = getprogname();
    if (name && !strcmp(name, "PosterBoard"))
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            installWallpaperConfiguration();
        });
#endif
}
