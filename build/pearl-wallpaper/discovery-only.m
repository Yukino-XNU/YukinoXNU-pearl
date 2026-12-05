// SPDX-License-Identifier: MIT
/* Bounded 20H392 wallpaper discovery observations. No registration, active
 * configuration fetch, method replacement, or preference writes. */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

@interface PearlDiscoveryRecord : NSObject
- (instancetype)initWithIdentifier:(NSString *)identifier error:(NSError **)error;
- (instancetype)initWithBundleIdentifier:(NSString *)identifier error:(NSError **)error;
@end
@interface PearlDiscoveryApplication : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (readonly) id plugInKitPlugins;
@end
@interface PearlDiscoveryService : NSObject
- (void)fetchExtensionIdentifiersWithCompletion:(void (^)(id, NSError *))reply;
@end

__attribute__((format(printf, 1, 2)))
static void evidence(const char *format, ...)
{
    char line[1024];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    const char *name = getprogname();
    const char *path = !strcmp(name, "SpringBoard")
        ? "/private/var/tmp/PearlWallpaper-Discovery-SpringBoard.log"
        : "/private/var/tmp/PearlWallpaper-Discovery-PosterBoard.log";
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) { dprintf(fd, "pid=%d %s\n", getpid(), line); close(fd); }
    fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd >= 0) {
        dprintf(fd, "PearlDiscovery[%s]: %s\n", name, line);
        close(fd);
    }
}

static BOOL methodMatches(Class cls, SEL selector, const char *encoding)
{
    Method method = class_getInstanceMethod(cls, selector);
    return method && !strcmp(method_getTypeEncoding(method), encoding);
}

static id readObject(id object, NSString *name)
{
    SEL selector = NSSelectorFromString(name);
    if (!methodMatches(object_getClass(object), selector, "@16@0:8")) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(object, selector);
}

static NSDictionary *dictionaryForKey(id object, NSString *key)
{
    if ([object isKindOfClass:NSDictionary.class]) {
        id value = object[key];
        return [value isKindOfClass:NSDictionary.class] ? value : nil;
    }
    SEL selector = NSSelectorFromString(@"_EX_dictionaryForKey:");
    if (!methodMatches(object_getClass(object), selector, "@24@0:8@16")) return nil;
    id value = ((id (*)(id, SEL, id))objc_msgSend)(object, selector, key);
    return [value isKindOfClass:NSDictionary.class] ? value : nil;
}

static long countObjects(id object)
{
    if ([object isKindOfClass:NSArray.class] || [object isKindOfClass:NSSet.class] ||
        [object isKindOfClass:NSOrderedSet.class]) return (long)[object count];
    return -1;
}

static void inspectRegistry(unsigned sample)
{
    evidence("sample=%u registry begin", sample);
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY | RTLD_LOCAL);
    Class pointClass = NSClassFromString(@"LSExtensionPointRecord");
    NSError *error = nil;
    id point = methodMatches(pointClass, @selector(initWithIdentifier:error:), "@32@0:8@16^@24")
        ? [[pointClass alloc] initWithIdentifier:@"com.apple.posterkit.provider" error:&error] : nil;
    evidence("point api=%d present=%d domain=%s code=%ld", pointClass != Nil, point != nil,
             error.domain.UTF8String ?: "none", (long)error.code);
    id sdk = readObject(point, @"SDKDictionary");
    NSString *host = @"com.apple.runningboard.posterkit.host";
    NSDictionary *flatHost = dictionaryForKey(sdk, @"EXRequiredHostEntitlements");
    NSDictionary *flatLegacy = dictionaryForKey(sdk, @"EXRequiredEntitlements");
    NSDictionary *nested = dictionaryForKey(sdk, @"EXExtensionPointConfiguration");
    NSDictionary *nestedLegacy = dictionaryForKey(nested, @"EXRequiredEntitlements");
    evidence("point sdk=%s flatHost=%s flatLegacy=%s nestedLegacy=%s",
             sdk ? object_getClassName(sdk) : "none",
             [flatHost[host] description].UTF8String ?: "missing",
             [flatLegacy[host] description].UTF8String ?: "missing",
             [nestedLegacy[host] description].UTF8String ?: "missing");
    Class recordClass = NSClassFromString(@"LSApplicationExtensionRecord");
    NSArray *identifiers = @[@"com.apple.WallpaperKit.CollectionsPoster",
                             @"com.apple.GradientPoster.GradientPosterExtension",
                             @"com.apple.PaperBoard.LegacyPoster"];
    NSArray *paths = @[@"/System/Library/PrivateFrameworks/WallpaperKit.framework/PlugIns/CollectionsPoster.appex",
                       @"/System/Library/PrivateFrameworks/GradientPoster.framework/PlugIns/GradientPosterExtension.appex",
                       @"/Applications/PaperBoard.app/PlugIns/LegacyPoster.appex"];
    for (unsigned index = 0; index < identifiers.count; ++index) {
        NSString *identifier = identifiers[index], *path = paths[index];
        NSDictionary *plist = [NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
        NSString *executable = plist[@"CFBundleExecutable"];
        struct stat info;
        BOOL file = [executable isKindOfClass:NSString.class] &&
            stat([path stringByAppendingPathComponent:executable].fileSystemRepresentation, &info) == 0 && S_ISREG(info.st_mode);
        error = nil;
        id record = methodMatches(recordClass, @selector(initWithBundleIdentifier:error:), "@32@0:8@16^@24")
            ? [[recordClass alloc] initWithBundleIdentifier:identifier error:&error] : nil;
        evidence("provider=%s metadata=%d executable=%d registered=%d domain=%s code=%ld",
                 identifier.UTF8String, [plist[@"CFBundleIdentifier"] isEqual:identifier], file, record != nil,
                 error.domain.UTF8String ?: "none", (long)error.code);
    }
    Class applicationClass = NSClassFromString(@"LSApplicationProxy");
    for (NSString *identifier in @[@"com.apple.Preferences", @"com.apple.PaperBoard"]) {
        if (![applicationClass respondsToSelector:@selector(applicationProxyForIdentifier:)]) break;
        id application = [applicationClass applicationProxyForIdentifier:identifier];
        evidence("application=%s present=%d plugins=%ld", identifier.UTF8String, application != nil,
                 countObjects(readObject(application, @"plugInKitPlugins")));
    }
    evidence("sample=%u registry complete", sample);
}

static void inspectDiscovery(unsigned sample)
{
    if (strcmp(getprogname(), "SpringBoard")) return;
    Class serviceClass = NSClassFromString(@"PRSService");
    if (!methodMatches(serviceClass, @selector(fetchExtensionIdentifiersWithCompletion:), "v24@0:8@?16")) {
        evidence("sample=%u gallery ABI unavailable", sample); return;
    }
    __block PearlDiscoveryService *pending = [[serviceClass alloc] init];
    __block BOOL replied = NO;
    if (!pending) { evidence("sample=%u gallery init failed", sample); return; }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!replied) evidence("sample=%u gallery timed out", sample);
        pending = nil;
    });
    [pending fetchExtensionIdentifiersWithCompletion:^(id identifiers, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!pending) return;
            replied = YES;
            long count = countObjects(identifiers);
            evidence("sample=%u gallery count=%ld domain=%s code=%ld", sample, count,
                     error.domain.UTF8String ?: "none", (long)error.code);
            if (count >= 0)
                for (NSString *identifier in @[@"com.apple.WallpaperKit.CollectionsPoster",
                                               @"com.apple.GradientPoster.GradientPosterExtension",
                                               @"com.apple.PaperBoard.LegacyPoster"])
                    evidence("gallery provider=%s discovered=%d", identifier.UTF8String,
                             [identifiers containsObject:identifier]);
            pending = nil;
        });
    }];
}

__attribute__((constructor)) static void startDiscoveryProbe(void)
{
    const char *name = getprogname();
    if (!name || (strcmp(name, "SpringBoard") && strcmp(name, "PosterBoard"))) return;
    evidence("discovery-only v1 loaded");
    for (unsigned sample = 1; sample <= 2; ++sample) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, sample * 15 * NSEC_PER_SEC),
                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            @autoreleasepool {
                @try { inspectRegistry(sample); }
                @catch (NSException *error) { evidence("registry exception=%s", error.name.UTF8String); }
            }
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, sample * 15 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try { inspectDiscovery(sample); }
            @catch (NSException *error) { evidence("gallery exception=%s", error.name.UTF8String); }
        });
    }
}
