// SPDX-License-Identifier: MIT
/* iOS 16.7.16 diagnostics for the bitmap store, extension registry and
 * active poster configuration. The repair build can refresh stock records. */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <mach/mach.h>
#import <objc/message.h>
#import <objc/runtime.h>
#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
#import <IOSurface/IOSurfaceRef.h>
#endif
#include <ctype.h>
#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <spawn.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t bootstrap_port, const char *service_name,
                                       mach_port_t *service_port);

@protocol PearlWallpaperImageLookup <NSObject>
- (NSInteger)wallpaperMode;
- (BOOL)hasWallpaperImageForVariant:(NSInteger)variant wallpaperMode:(NSInteger)mode;
- (id)wallpaperImageForVariant:(NSInteger)variant wallpaperMode:(NSInteger)mode;
- (NSData *)wallpaperThumbnailImageDataForVariant:(NSInteger)variant wallpaperMode:(NSInteger)mode;
@end

@interface LSApplicationExtensionRecord : NSObject
- (instancetype)initWithBundleIdentifier:(NSString *)identifier error:(NSError **)error;
@end

@interface LSExtensionPointRecord : NSObject
- (instancetype)initWithIdentifier:(NSString *)identifier error:(NSError **)error;
@end

@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (readonly) id plugInKitPlugins;
@property (readonly) BOOL isInstalled;
@property (readonly) BOOL isPlaceholder;
@property (readonly) NSURL *bundleURL;
@property (readonly) NSString *applicationType;
@end

@interface LSPlugInKitProxy : NSObject
+ (instancetype)pluginKitProxyForURL:(NSURL *)url;
+ (instancetype)pluginKitProxyForIdentifier:(NSString *)identifier;
@property (readonly) NSString *bundleIdentifier;
@property (readonly) NSString *pluginIdentifier;
@end

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplication:(NSURL *)applicationURL;
- (BOOL)_LSPrivateDatabaseNeedsRebuild;
@end

#if defined(PEARL_PROBE_POSTER_FILESYSTEM)
@interface PearlPosterFSNode : NSObject
- (instancetype)initWithURL:(NSURL *)url flags:(NSUInteger)flags error:(NSError **)error;
- (NSData *)bookmarkDataRelativeToNode:(id)node error:(NSError **)error;
- (BOOL)getVolumeIdentifier:(uint64_t *)identifier error:(NSError **)error;
- (BOOL)isSecuredSystemContent;
@end
#endif

@interface PRSPosterConfiguration : NSObject
@property (readonly) NSString *providerBundleIdentifier;
@property (readonly) NSUUID *serverUUID;
@end

@interface PRSActivePosterConfiguration : NSObject
@property (readonly) PRSPosterConfiguration *lockScreenPosterConfiguration;
@property (readonly) PRSPosterConfiguration *homeScreenPosterConfiguration;
@end

@interface PRSService : NSObject
- (void)fetchActivePosterConfiguration:(void (^)(PRSActivePosterConfiguration *, NSError *))reply;
- (void)fetchExtensionIdentifiersWithCompletion:(void (^)(id, NSError *))reply;
- (void)fetchAssociatedHomeScreenPosterConfigurationUUID:(NSUUID *)lockUUID
                                             completion:(void (^)(NSUUID *, NSError *))reply;
- (void)fetchStaticPosterDescriptorsForExtension:(NSString *)identifier
                                      completion:(void (^)(id, NSError *))reply;
#if defined(PEARL_SEED_LEGACY_POSTER)
- (void)fetchPosterConfigurations:(void (^)(NSArray *, NSError *))reply;
- (void)createPosterConfigurationForProviderIdentifier:(NSString *)provider
                            posterDescriptorIdentifier:(NSString *)descriptor
                                             completion:(void (^)(PRSPosterConfiguration *, NSError *))reply;
- (void)_selectConfigurationAndRefreshSnapshot:(PRSPosterConfiguration *)configuration
                                      completion:(void (^)(id snapshot, NSError *error))reply;
#endif
@end

#if defined(PEARL_LEGACY_HOME_WALLPAPER)
@interface SBWallpaperController : NSObject
+ (instancetype)sharedInstance;
@end
#endif

static NSString *const collectionProvider = @"com.apple.WallpaperKit.CollectionsPoster";
static NSString *const gradientProvider = @"com.apple.GradientPoster.GradientPosterExtension";
static NSString *const legacyProvider = @"com.apple.PaperBoard.LegacyPoster";
static NSString *const posterPoint = @"com.apple.posterkit.provider";

__attribute__((format(printf, 1, 2)))
static void logLine(const char *format, ...)
{
    char text[1200];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    const char *path = !strcmp(getprogname(), "SpringBoard") ?
        "/private/var/tmp/PearlWallpaper-SpringBoard.log" : "/private/var/tmp/PearlWallpaper-Providers.log";
    int fd = open(path,
                  O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        dprintf(fd, "%.1100s\n", text);
        close(fd);
    }
    int console = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (console >= 0) {
        dprintf(console, "PearlDiag[%s]: %.1000s\n", getprogname(), text);
        close(console);
    }
}

static const char *className(id object)
{
    return object ? object_getClassName(object) : "(nil)";
}

static void probeScreenGeometry(void)
{
    UIScreen *screen = UIScreen.mainScreen;
    if (!screen) {
        logLine("wallpaper screen: UIScreen unavailable");
        return;
    }
    CGSize points = screen.bounds.size;
    CGSize pixels = screen.nativeBounds.size;
    logLine("wallpaper screen: points=%gx%g native=%gx%g scale=%g nativeScale=%g advertisedMaxFPS=%ld",
            (double)points.width, (double)points.height, (double)pixels.width, (double)pixels.height,
            (double)screen.scale, (double)screen.nativeScale, (long)screen.maximumFramesPerSecond);
}

#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
@interface UIImage (PearlWallpaperSnapshotBacking)
- (IOSurfaceRef)ioSurface;
- (UIImage *)_rasterizedImage;
@end

@protocol PearlWallpaperImageBuilder <NSObject>
- (void)setOpaque:(BOOL)opaque;
- (CGImageRef)buildCGImage;
@end

@protocol PearlWallpaperSurface <NSObject>
- (id<PearlWallpaperImageBuilder>)CGImageBuilder;
@end

@interface PearlWallpaperEncoder : NSObject
- (id)saveUIImage:(UIImage *)image error:(NSError **)error;
- (id)saveImage:(CGImageRef)image error:(NSError **)error;
@end

/* Use the same backing types as PaperBoardUI. UIKit's final raster fallback
 * calls CFAutorelease even when the raster has no CGImage; an unavailable
 * snapshot must instead take the caller's normal write-error path. */
static id saveWallpaperSnapshot(PearlWallpaperEncoder *encoder, __unused SEL selector,
                                UIImage *image, NSError **error)
{
    CGImageRef bitmap = CGImageRetain(image.CGImage);
    IOSurfaceRef surface = NULL;
    if (!bitmap && [image respondsToSelector:@selector(ioSurface)]) {
        surface = [image ioSurface];
        id<PearlWallpaperSurface> backing = (__bridge id)surface;
        if ([backing respondsToSelector:@selector(CGImageBuilder)]) {
            id<PearlWallpaperImageBuilder> builder = [backing CGImageBuilder];
            if ([builder respondsToSelector:@selector(setOpaque:)] &&
                [builder respondsToSelector:@selector(buildCGImage)]) {
                [builder setOpaque:YES];
                bitmap = CGImageRetain([builder buildCGImage]);
            }
        }
    }
    if (!bitmap && [image respondsToSelector:@selector(_rasterizedImage)])
        bitmap = CGImageRetain([image _rasterizedImage].CGImage);
    if (bitmap) {
        @try {
            return [encoder saveImage:bitmap error:error];
        } @finally {
            CGImageRelease(bitmap);
        }
    }

    if (error)
        *error = [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileWriteUnknownError
            userInfo:@{NSLocalizedDescriptionKey: @"Wallpaper snapshot has no encodable image"}];
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 8)
        logLine("wallpaper snapshot: no CGImage class=%s surface=%zux%zu format=%08x",
                className(image), surface ? IOSurfaceGetWidth(surface) : 0,
                surface ? IOSurfaceGetHeight(surface) : 0, surface ? IOSurfaceGetPixelFormat(surface) : 0);
    return nil;
}

static BOOL wallpaperMethodHasEncoding(Method method, const char *encoding)
{
    return method && !strcmp(method_getTypeEncoding(method), encoding);
}

static void installWallpaperSnapshotRepair(void)
{
    Class encoder = NSClassFromString(@"PBUIImageEncoder");
    Method snapshot = class_getInstanceMethod(encoder, @selector(saveUIImage:error:));
    Method bitmap = class_getInstanceMethod(encoder, @selector(saveImage:error:));
    if (!wallpaperMethodHasEncoding(snapshot, "@32@0:8@16^@24") ||
        !wallpaperMethodHasEncoding(bitmap, "@32@0:8^{CGImage=}16^@24")) {
        logLine("wallpaper snapshot: encoder ABI unavailable");
        return;
    }
    method_setImplementation(snapshot, (IMP)saveWallpaperSnapshot);
    logLine("wallpaper snapshot: encoder repair enabled");
}

@protocol PearlMigrationPath <NSObject>
- (NSURL *)contentsURL;
- (void)invalidate;
@end

@protocol PearlMigrationIdentity <NSObject>
- (NSString *)provider;
@end

@interface PearlMigrationModal : NSObject
- (void)_presentLegacyMigrationFailedAlert;
@end

struct PearlLegacyWallpaperMigration {
    id<PearlMigrationPath> temporaryRoot;
    id<PearlMigrationPath> draft;
    NSString *provider;
    BOOL creatingEditor;
    BOOL failed;
};

static __thread struct PearlLegacyWallpaperMigration *legacyWallpaperMigration;
static void (*performLegacyWallpaperMigration)(PearlMigrationModal *, SEL);
static id (*createLegacyWallpaperEditor)(id, SEL);
static id<PearlMigrationPath> (*createTemporaryWallpaperPath)(id, SEL);
static id<PearlMigrationPath> (*createWallpaperServerPath)(id, SEL, NSURL *, id);

static id<PearlMigrationPath> trackTemporaryWallpaperPath(id cls, SEL selector)
{
    id<PearlMigrationPath> path = createTemporaryWallpaperPath(cls, selector);
    struct PearlLegacyWallpaperMigration *migration = legacyWallpaperMigration;
    if (migration && migration->creatingEditor && !migration->temporaryRoot)
        migration->temporaryRoot = path;
    return path;
}

static id<PearlMigrationPath> trackWallpaperServerPath(id cls, SEL selector, NSURL *container,
                                                       id<PearlMigrationIdentity> identity)
{
    id<PearlMigrationPath> path = createWallpaperServerPath(cls, selector, container, identity);
    struct PearlLegacyWallpaperMigration *migration = legacyWallpaperMigration;
    if (migration && migration->creatingEditor && !migration->draft &&
        [container isEqual:migration->temporaryRoot.contentsURL]) {
        migration->draft = path;
        NSString *provider = [identity respondsToSelector:@selector(provider)] ? [identity provider] : nil;
        if ([provider isKindOfClass:NSString.class])
            migration->provider = provider;
    }
    return path;
}

/* Hold the migration's own draft until the native helper tells us whether
 * it transferred ownership to an editor. On failure the native helper drops
 * its last reference before invalidating the draft, so dealloc traps. */
static id createLegacyWallpaperEditorWithCleanup(id helper, SEL selector)
{
    struct PearlLegacyWallpaperMigration *migration = legacyWallpaperMigration;
    if (!migration || migration->creatingEditor)
        return createLegacyWallpaperEditor(helper, selector);

    id editor = nil;
    migration->creatingEditor = YES;
    @try {
        editor = createLegacyWallpaperEditor(helper, selector);
    } @finally {
        migration->creatingEditor = NO;
        if (!editor) {
            [migration->draft invalidate];
            [migration->temporaryRoot invalidate];
            migration->failed = YES;
            logLine("legacy wallpaper migration: editor unavailable provider=%s temporary draft=%d",
                    migration->provider.UTF8String ?: "unknown", migration->draft != nil);
        }
        migration->draft = nil;
        migration->temporaryRoot = nil;
        migration->provider = nil;
    }
    return editor;
}

static void performLegacyWallpaperMigrationWithCleanup(PearlMigrationModal *modal, SEL selector)
{
    struct PearlLegacyWallpaperMigration migration = {0};
    struct PearlLegacyWallpaperMigration *previous = legacyWallpaperMigration;
    legacyWallpaperMigration = &migration;
    @try {
        performLegacyWallpaperMigration(modal, selector);
    } @finally {
        legacyWallpaperMigration = previous;
    }
    if (migration.failed)
        [modal _presentLegacyMigrationFailedAlert];
}

static void installWallpaperMigrationRepair(void)
{
    Class modal = NSClassFromString(@"PBFModalRootViewController");
    Class helper = NSClassFromString(@"PBFLegacyPosterMigrationHelper");
    Class path = NSClassFromString(@"PRSPosterPath");
    Class serverPath = NSClassFromString(@"PRSServerPosterPath");
    Method perform = class_getInstanceMethod(modal, sel_registerName("_performLegacyMigration"));
    Method failed = class_getInstanceMethod(modal, @selector(_presentLegacyMigrationFailedAlert));
    Method editor = class_getInstanceMethod(helper, sel_registerName("lockScreenMigrationViewController"));
    Method temporary = class_getClassMethod(path, sel_registerName("temporaryPath"));
    Method draft = class_getClassMethod(serverPath, sel_registerName("pathWithContainerURL:identity:"));
    if (!wallpaperMethodHasEncoding(perform, "v16@0:8") || !wallpaperMethodHasEncoding(failed, "v16@0:8") ||
        !wallpaperMethodHasEncoding(editor, "@16@0:8") || !wallpaperMethodHasEncoding(temporary, "@16@0:8") ||
        !wallpaperMethodHasEncoding(draft, "@32@0:8@16@24") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(path, @selector(contentsURL)), "@16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(serverPath, @selector(invalidate)), "v16@0:8")) {
        logLine("legacy wallpaper migration: cleanup ABI unavailable");
        return;
    }

    performLegacyWallpaperMigration = (void *)method_getImplementation(perform);
    createLegacyWallpaperEditor = (void *)method_getImplementation(editor);
    createTemporaryWallpaperPath = (void *)method_getImplementation(temporary);
    createWallpaperServerPath = (void *)method_getImplementation(draft);
    method_setImplementation(temporary, (IMP)trackTemporaryWallpaperPath);
    method_setImplementation(draft, (IMP)trackWallpaperServerPath);
    method_setImplementation(editor, (IMP)createLegacyWallpaperEditorWithCleanup);
    method_setImplementation(perform, (IMP)performLegacyWallpaperMigrationWithCleanup);
    logLine("legacy wallpaper migration: cleanup repair enabled");
}

@interface PearlWallpaperZoom : NSObject
@property (nonatomic, strong) id<UIViewControllerContextTransitioning> transitionContext;
@property (nonatomic, readonly) UIView *dimmingView;
@property (nonatomic, readonly) UIView *zoomingView;
@property (nonatomic, readonly, getter=isAnimationFinished) BOOL animationFinished;
@property (nonatomic, readonly, getter=isContentReady) BOOL contentReady;
@end

@protocol PearlWallpaperGallery <NSObject>
- (void)setPresentingPreview:(BOOL)presenting;
@end

static Class wallpaperGalleryClass;
static void (*beginWallpaperZoom)(PearlWallpaperZoom *, SEL, id<UIViewControllerContextTransitioning>);
static void (*finishWallpaperZoom)(PearlWallpaperZoom *, SEL);

static void finishWallpaperZoomIfActive(PearlWallpaperZoom *animator, SEL selector)
{
    if (animator.transitionContext)
        finishWallpaperZoom(animator, selector);
}

/* Native zoom waits for both animation completion and an editor frame, with
 * no deadline for an unresponsive extension. Cancel that presentation and
 * release its overlays rather than treating a thumbnail as live content. */
static void beginWallpaperZoomWithDeadline(PearlWallpaperZoom *animator, SEL selector,
                                           id<UIViewControllerContextTransitioning> context)
{
    beginWallpaperZoom(animator, selector, context);
    __weak PearlWallpaperZoom *weakAnimator = animator;
    __weak id<UIViewControllerContextTransitioning> weakContext = context;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        PearlWallpaperZoom *pending = weakAnimator;
        id<UIViewControllerContextTransitioning> transition = weakContext;
        if (!transition || pending.transitionContext != transition ||
            (pending.animationFinished && pending.contentReady))
            return;

        UIViewController *presented = [transition viewControllerForKey:UITransitionContextToViewControllerKey];
        id<PearlWallpaperGallery> gallery = (id)presented.transitioningDelegate;
        logLine("wallpaper editor: cancelling stalled preview animation=%d content=%d",
                pending.animationFinished, pending.contentReady);
        // A delayed editor frame must not complete the cancelled context again.
        pending.transitionContext = nil;
        [pending.dimmingView removeFromSuperview];
        [pending.zoomingView removeFromSuperview];
        [transition completeTransition:NO];
        if ([gallery isKindOfClass:wallpaperGalleryClass])
            [gallery setPresentingPreview:NO];
    });
}

static void installWallpaperPreviewDeadline(void)
{
    Class animator = NSClassFromString(@"PBFEditingZoomUpAnimationController");
    Class gallery = NSClassFromString(@"PBFPosterGalleryPreviewViewController");
    Method begin = class_getInstanceMethod(animator, @selector(animateTransition:));
    Method finish = class_getInstanceMethod(animator, sel_registerName("finishTransitionIfPossible"));
    if (!wallpaperMethodHasEncoding(begin, "v24@0:8@16") ||
        !wallpaperMethodHasEncoding(finish, "v16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(animator, @selector(transitionContext)), "@16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(animator, @selector(setTransitionContext:)), "v24@0:8@16") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(animator, @selector(dimmingView)), "@16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(animator, @selector(zoomingView)), "@16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(animator, @selector(isAnimationFinished)), "B16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(animator, @selector(isContentReady)), "B16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(gallery, @selector(setPresentingPreview:)), "v20@0:8B16")) {
        logLine("wallpaper editor: preview animation ABI unavailable");
        return;
    }
    wallpaperGalleryClass = gallery;
    beginWallpaperZoom = (void *)method_getImplementation(begin);
    finishWallpaperZoom = (void *)method_getImplementation(finish);
    method_setImplementation(finish, (IMP)finishWallpaperZoomIfActive);
    method_setImplementation(begin, (IMP)beginWallpaperZoomWithDeadline);
    logLine("wallpaper editor: preview deadline enabled");
}
#endif

#if defined(PEARL_RETRY_POSTER_DISCOVERY) || defined(PEARL_PROBE_POSTER_HOST)
@interface PearlPosterExtensionQuery : NSObject
@property (readonly) NSString *extensionPointIdentifier;
@property (readonly) id extensionPointRecords;
@end
#endif

#if defined(PEARL_RETRY_POSTER_DISCOVERY) || defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
@interface PearlPosterDataSource : NSObject
- (void)_queue_executeQuery;
- (void)_queue_notifyDataStoreOfUpdatedExtensions:(NSArray *)identities;
@end
#endif

#if defined(PEARL_RETRY_POSTER_DISCOVERY)
@interface PearlPosterExtensionResult : NSObject
@property (readonly) NSSet *identities;
@end

@interface PearlPosterExtensionDiscovery : NSObject
+ (instancetype)sharedInstance;
+ (BOOL)canRunQuery:(PearlPosterExtensionQuery *)query error:(NSError **)error;
- (PearlPosterExtensionResult *)extensionsMatchingQueries:(NSArray *)queries;
@end

static Ivar posterQueries, posterQueue, knownPosterExtensions;
static void (*notifyDiscoveredPosters)(id, SEL, NSArray *);
static char posterRetryScheduled;

/* Keep PosterBoard's own query, predicate and host audit token. The native
 * local discovery path enforces the same extension-point policy. */
static NSArray *discoverLocalPosters(NSArray *queries)
{
    Class discoveryClass = NSClassFromString(@"_EXDiscoveryController");
    if (![discoveryClass respondsToSelector:@selector(canRunQuery:error:)] ||
        ![discoveryClass respondsToSelector:@selector(sharedInstance)] ||
        ![discoveryClass instancesRespondToSelector:@selector(extensionsMatchingQueries:)])
        return nil;
    PearlPosterExtensionQuery *query = queries.firstObject;
    NSError *error = nil;
    if (![discoveryClass canRunQuery:query error:&error]) {
        long count = -1;
        if ([query respondsToSelector:@selector(extensionPointRecords)]) {
            id records = query.extensionPointRecords;
            if (!records || [records respondsToSelector:@selector(count)])
                count = (long)[records count];
        }
        logLine("poster discovery: native query denied records=%ld domain=%s code=%ld",
                count, error.domain.UTF8String ?: "none", (long)error.code);
        return nil;
    }
    PearlPosterExtensionDiscovery *discovery = [discoveryClass sharedInstance];
    PearlPosterExtensionResult *result = [discovery extensionsMatchingQueries:queries];
    NSSet *identities = [result respondsToSelector:@selector(identities)] ? result.identities : nil;
    if (![identities isKindOfClass:NSSet.class])
        return nil;
    return identities.allObjects;
}

static void retryEmptyPosterDiscovery(PearlPosterDataSource *source, SEL selector, NSArray *identities)
{
    NSArray *replacement = identities;
    if (!identities || ([identities isKindOfClass:NSArray.class] && identities.count == 0)) {
        @try {
            id queries = object_getIvar(source, posterQueries);
            if ([queries isKindOfClass:NSArray.class] && [queries count] == 1) {
                PearlPosterExtensionQuery *query = [queries firstObject];
                if ([query respondsToSelector:@selector(extensionPointIdentifier)] &&
                    [query.extensionPointIdentifier isEqualToString:posterPoint]) {
                    NSArray *local = discoverLocalPosters(queries);
                    logLine("poster discovery: native=0 local=%ld", local ? (long)local.count : -1L);
                    if (local.count) {
                        replacement = local;
                    } else if (!objc_getAssociatedObject(source, &posterRetryScheduled)) {
                        objc_setAssociatedObject(source, &posterRetryScheduled, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                        dispatch_queue_t queue = object_getIvar(source, posterQueue);
                        if (queue) {
                            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC), queue, ^{
                                // The stock method checks that this source is still started.
                                @try {
                                    if (![object_getIvar(source, knownPosterExtensions) count])
                                        [source _queue_executeQuery];
                                } @catch (NSException *exception) {
                                    logLine("poster discovery: delayed query exception=%s",
                                            exception.reason.UTF8String ?: "(null)");
                                }
                            });
                        }
                    }
                }
            }
        } @catch (NSException *exception) {
            logLine("poster discovery: local query exception=%s", exception.reason.UTF8String ?: "(null)");
        }
    }
    notifyDiscoveredPosters(source, selector, replacement);
}

static void installPosterDiscoveryRetry(void)
{
    Class cls = NSClassFromString(@"PBFPosterExtensionDefaultDataSource");
    if (!cls || ![cls instancesRespondToSelector:@selector(_queue_executeQuery)]) {
        logLine("poster discovery: data source unavailable");
        return;
    }
    Method callback = class_getInstanceMethod(cls, @selector(_queue_notifyDataStoreOfUpdatedExtensions:));
    posterQueries = class_getInstanceVariable(cls, "_queue_queries");
    posterQueue = class_getInstanceVariable(cls, "_queue");
    knownPosterExtensions = class_getInstanceVariable(cls, "_queue_knownPosterExtensions");
    if (!callback || method_getNumberOfArguments(callback) != 3 || method_getTypeEncoding(callback)[0] != 'v' ||
        !posterQueries || !posterQueue || !knownPosterExtensions) {
        logLine("poster discovery: unexpected data source layout");
        return;
    }
    notifyDiscoveredPosters = (void (*)(id, SEL, NSArray *))method_getImplementation(callback);
    method_setImplementation(callback, (IMP)retryEmptyPosterDiscovery);
    logLine("poster discovery: empty-query retry enabled");
}
#endif

#if defined(PEARL_PROBE_POSTER_HOST)
/* 20H392 exports these Security types and functions, which the SDK omits. */
typedef struct __SecTask *PearlSecTaskRef;
extern PearlSecTaskRef SecTaskCreateFromSelf(CFAllocatorRef) CF_RETURNS_RETAINED;
extern PearlSecTaskRef SecTaskCreateWithAuditToken(CFAllocatorRef, audit_token_t) CF_RETURNS_RETAINED;
extern CFTypeRef SecTaskCopyValueForEntitlement(PearlSecTaskRef, CFStringRef, CFErrorRef *) CF_RETURNS_RETAINED;

static NSString *const posterHostEntitlement = @"com.apple.runningboard.posterkit.host";
static Ivar hostProbeQueries;
static unsigned hostProbeSamples, hostReplySamples;
static void (*originalPosterDiscovery)(id, SEL, id);
static void (*originalQueryReply)(id, SEL, id, id);

static const char *entitlementValue(CFTypeRef value)
{
    if (!value) return "missing";
    if (value == kCFBooleanTrue) return "true";
    if (value == kCFBooleanFalse) return "false";
    return "other-type";
}

static void logSecTaskEntitlement(const char *source, PearlSecTaskRef task)
{
    CFErrorRef error = NULL;
    CFTypeRef value = task ? SecTaskCopyValueForEntitlement(task,
        (__bridge CFStringRef)posterHostEntitlement, &error) : NULL;
    logLine("poster host entitlement: source=%s value=%s domain=%s code=%ld",
            source, task ? entitlementValue(value) : "no-task",
            error ? [(__bridge NSString *)CFErrorGetDomain(error) UTF8String] : "none",
            error ? (long)CFErrorGetCode(error) : 0L);
    if (value) CFRelease(value);
    if (error) CFRelease(error);
    if (task) CFRelease(task);
}

static void logXPCEntitlement(const char *source, audit_token_t token)
{
    /* ExtensionFoundation uses this libxpc entry point in 20H392. */
    void *(*copyValue)(const char *, audit_token_t) = dlsym(RTLD_DEFAULT, "xpc_copy_entitlement_for_token");
    const void *(*getType)(void *) = dlsym(RTLD_DEFAULT, "xpc_get_type");
    bool (*getBool)(void *) = dlsym(RTLD_DEFAULT, "xpc_bool_get_value");
    void (*release)(void *) = dlsym(RTLD_DEFAULT, "xpc_release");
    const void *boolType = dlsym(RTLD_DEFAULT, "_xpc_type_bool");
    const char *answer = "api-unavailable";
    if (copyValue && getType && getBool && release && boolType) {
        void *value = copyValue(posterHostEntitlement.UTF8String, token);
        answer = "missing";
        if (value) {
            answer = getType(value) != boolType ? "other-type" : getBool(value) ? "true" : "false";
            release(value);
        }
    }
    logLine("poster host entitlement: source=%s value=%s", source, answer);
}

static BOOL queryAuditToken(id query, audit_token_t *token)
{
    SEL selector = sel_registerName("hostAuditToken");
    Method method = class_getInstanceMethod(object_getClass(query), selector);
    if (!method || method_getNumberOfArguments(method) != 2) return NO;
    NSMethodSignature *signature = [NSMethodSignature signatureWithObjCTypes:method_getTypeEncoding(method)];
    const char *encoding = signature.methodReturnType;
    if (signature.methodReturnLength != sizeof(*token) || !encoding ||
        encoding[0] != '{' || !strstr(encoding, "=[8I]}")) return NO;
    audit_token_t (*readToken)(id, SEL) = (void *)method_getImplementation(method);
    *token = readToken(query, selector);
    return YES;
}

static NSDictionary *extensionKitDictionary(id propertyList, NSString *key)
{
    SEL selector = sel_registerName("_EX_dictionaryForKey:");
    if (![propertyList respondsToSelector:selector]) return nil;
    id value = ((id (*)(id, SEL, id))objc_msgSend)(propertyList, selector, key);
    return [value isKindOfClass:NSDictionary.class] ? value : nil;
}

static void inspectQueryHost(PearlPosterExtensionQuery *query)
{
    id records = [query respondsToSelector:@selector(extensionPointRecords)] ? query.extensionPointRecords : nil;
    unsigned recordNumber = 0;
    if ([records conformsToProtocol:@protocol(NSFastEnumeration)]) {
        for (id record in records) {
            if (++recordNumber > 4) break;
            SEL selector = sel_registerName("SDKDictionary");
            id sdk = [record respondsToSelector:selector] ? ((id (*)(id, SEL))objc_msgSend)(record, selector) : nil;
            /* Use ExtensionFoundation's accessor for both LSPropertyList
             * and NSDictionary. The stock policy checks the flat keys. */
            NSDictionary *flatHost = extensionKitDictionary(sdk, @"EXRequiredHostEntitlements");
            NSDictionary *flatLegacy = extensionKitDictionary(sdk, @"EXRequiredEntitlements");
            NSDictionary *configuration = extensionKitDictionary(sdk, @"EXExtensionPointConfiguration");
            NSDictionary *nestedLegacy = extensionKitDictionary(configuration, @"EXRequiredEntitlements");
            logLine("poster host descriptor: record=%u sdk=%s flatHost=%s flatLegacy=%s nestedLegacy=%s",
                    recordNumber, className(sdk),
                    entitlementValue((__bridge CFTypeRef)flatHost[posterHostEntitlement]),
                    entitlementValue((__bridge CFTypeRef)flatLegacy[posterHostEntitlement]),
                    entitlementValue((__bridge CFTypeRef)nestedLegacy[posterHostEntitlement]));
        }
    }
    audit_token_t queryToken = {0};
    BOOL hasToken = queryAuditToken(query, &queryToken);
    logLine("poster host query: records=%ld token=%d pid=%u pidversion=%u",
            [records respondsToSelector:@selector(count)] ? (long)[records count] : -1L,
            hasToken, queryToken.val[5], queryToken.val[7]);

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        audit_token_t selfToken = {0};
        mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
        kern_return_t result = task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&selfToken, &count);
        BOOL hasSelf = result == KERN_SUCCESS && count == TASK_AUDIT_TOKEN_COUNT;
        logLine("poster host identity: pid=%d selfTokenStatus=%d selfPID=%u selfVersion=%u match=%d",
                getpid(), result, selfToken.val[5], selfToken.val[7],
                hasToken && hasSelf && !memcmp(&queryToken, &selfToken, sizeof(queryToken)));
        logSecTaskEntitlement("self", SecTaskCreateFromSelf(kCFAllocatorDefault));
        if (hasSelf)
            logXPCEntitlement("self-xpc", selfToken);
        if (hasToken) {
            logSecTaskEntitlement("query-token", SecTaskCreateWithAuditToken(kCFAllocatorDefault, queryToken));
            logXPCEntitlement("query-xpc", queryToken);
        }
    });
}

static BOOL isPosterQuery(PearlPosterExtensionQuery *query)
{
    return [query respondsToSelector:@selector(extensionPointIdentifier)] &&
        [query.extensionPointIdentifier isEqualToString:posterPoint];
}

#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
static Ivar hostProbeQueue, hostProbeKnownExtensions;
static char nativeRetryScheduled;

/* Reissue the stock query on the data source's own queue. The first run can
 * see the old LaunchServices record before SpringBoard has normalized it. */
static void retryNativePosterQuery(PearlPosterDataSource *source, unsigned attempts)
{
    dispatch_queue_t queue = object_getIvar(source, hostProbeQueue);
    if (!queue) return;
    __weak PearlPosterDataSource *weakSource = source;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 6 * NSEC_PER_SEC), queue, ^{
        PearlPosterDataSource *pending = weakSource;
        if (!pending || [object_getIvar(pending, hostProbeKnownExtensions) count]) return;
        @try {
            logLine("poster discovery: retrying native query remaining=%u", attempts - 1);
            [pending _queue_executeQuery];
            if (attempts > 1)
                retryNativePosterQuery(pending, attempts - 1);
        } @catch (NSException *exception) {
            logLine("poster discovery: native retry exception=%s", exception.name.UTF8String ?: "unknown");
        }
    });
}
#endif

static void observePosterDiscovery(id source, SEL selector, id identities)
{
    @try {
        if (__atomic_fetch_add(&hostProbeSamples, 1, __ATOMIC_RELAXED) < 4) {
            logLine("poster discovery callback: identities=%ld type=%s",
                    [identities respondsToSelector:@selector(count)] ? (long)[identities count] : -1L,
                    className(identities));
            id queries = object_getIvar(source, hostProbeQueries);
            if ([queries isKindOfClass:NSArray.class] && [queries count] == 1) {
                PearlPosterExtensionQuery *query = [queries firstObject];
                if (isPosterQuery(query)) {
                    inspectQueryHost(query);
#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
                    if (hostProbeQueue && hostProbeKnownExtensions &&
                        [source respondsToSelector:@selector(_queue_executeQuery)] &&
                        (!identities || ([identities isKindOfClass:NSArray.class] && ![identities count])) &&
                        !objc_getAssociatedObject(source, &nativeRetryScheduled)) {
                        objc_setAssociatedObject(source, &nativeRetryScheduled, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                        retryNativePosterQuery(source, 6);
                    }
#endif
                }
            }
        }
    } @catch (NSException *exception) {
        logLine("poster host observation exception=%s", exception.name.UTF8String ?: "unknown");
    }
    originalPosterDiscovery(source, selector, identities);
}

static void observeQueryReply(id controller, SEL selector, PearlPosterExtensionQuery *query, id result)
{
    @try {
        if (isPosterQuery(query) && __atomic_fetch_add(&hostReplySamples, 1, __ATOMIC_RELAXED) < 4) {
            SEL getter = sel_registerName("identities");
            id identities = [result respondsToSelector:getter] ? ((id (*)(id, SEL))objc_msgSend)(result, getter) : nil;
            logLine("poster discovery reply: result=%s identities=%ld", className(result),
                    [identities respondsToSelector:@selector(count)] ? (long)[identities count] : -1L);
        }
    } @catch (NSException *exception) {
        logLine("poster discovery reply exception=%s", exception.name.UTF8String ?: "unknown");
    }
    originalQueryReply(controller, selector, query, result);
}

static void installPosterHostProbe(void)
{
    Class source = NSClassFromString(@"PBFPosterExtensionDefaultDataSource");
    Method notify = class_getInstanceMethod(source, sel_registerName("_queue_notifyDataStoreOfUpdatedExtensions:"));
    hostProbeQueries = class_getInstanceVariable(source, "_queue_queries");
#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
    hostProbeQueue = class_getInstanceVariable(source, "_queue");
    hostProbeKnownExtensions = class_getInstanceVariable(source, "_queue_knownPosterExtensions");
#endif
    if (notify && hostProbeQueries && !strcmp(method_getTypeEncoding(notify), "v24@0:8@16")) {
        originalPosterDiscovery = (void *)method_getImplementation(notify);
        method_setImplementation(notify, (IMP)observePosterDiscovery);
    }
    Class controller = NSClassFromString(@"_EXQueryController");
    Method reply = class_getInstanceMethod(controller, sel_registerName("query:resultDidUpdate:"));
    if (reply && !strcmp(method_getTypeEncoding(reply), "v32@0:8@16@24")) {
        originalQueryReply = (void *)method_getImplementation(reply);
        method_setImplementation(reply, (IMP)observeQueryReply);
    }
    logLine("poster host probe: callback=%d reply=%d", originalPosterDiscovery != NULL, originalQueryReply != NULL);
}
#endif

#if defined(PEARL_PROBE_POSTER_FILESYSTEM)
static void probeRegistrationFilesystem(void)
{
    Class nodeClass = NSClassFromString(@"FSNode");
    if (![nodeClass instancesRespondToSelector:@selector(initWithURL:flags:error:)] ||
        ![nodeClass instancesRespondToSelector:@selector(bookmarkDataRelativeToNode:error:)] ||
        ![nodeClass instancesRespondToSelector:@selector(getVolumeIdentifier:error:)]) {
        logLine("poster filesystem probe: FSNode API unavailable");
        return;
    }

    NSDictionary<NSString *, NSString *> *paths = @{
        @"Preferences": @"/Applications/Preferences.app",
        @"CollectionsPoster": @"/System/Library/PrivateFrameworks/WallpaperKit.framework/PlugIns/CollectionsPoster.appex",
        @"LegacyPoster": @"/Applications/PaperBoard.app/PlugIns/LegacyPoster.appex",
    };
    for (NSString *name in paths) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            NSString *path = paths[name];
            const char *label = name.UTF8String;
            struct statfs volume;
            if (!statfs(path.fileSystemRepresentation, &volume))
                logLine("poster filesystem %s type=%s mount=%s flags=%#x",
                        label, volume.f_fstypename, volume.f_mntonname, volume.f_flags);
            @try {
                NSError *error = nil;
                NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
                logLine("poster filesystem %s creating node", label);
                PearlPosterFSNode *node = [[nodeClass alloc] initWithURL:url flags:0 error:&error];
                logLine("poster filesystem %s node=%d domain=%s code=%ld",
                        label, node != nil, error.domain.UTF8String ?: "none", (long)error.code);
                if (!node)
                    return;
                error = nil;
                logLine("poster filesystem %s creating bookmark", label);
                NSData *bookmark = [node bookmarkDataRelativeToNode:nil error:&error];
                logLine("poster filesystem %s bookmark bytes=%lu domain=%s code=%ld",
                        label, (unsigned long)bookmark.length,
                        error.domain.UTF8String ?: "none", (long)error.code);
                error = nil;
                uint64_t identifier = 0;
                BOOL identified = [node getVolumeIdentifier:&identifier error:&error];
                logLine("poster filesystem %s volume id available=%d nonzero=%d domain=%s code=%ld",
                        label, identified, identifier != 0, error.domain.UTF8String ?: "none", (long)error.code);
                if ([node respondsToSelector:@selector(isSecuredSystemContent)])
                    logLine("poster filesystem %s secured system content=%d",
                            label, [node isSecuredSystemContent]);
            } @catch (NSException *exception) {
                logLine("poster filesystem %s exception=%.240s", label, exception.reason.UTF8String ?: "(null)");
            }
        });
    }
}
#endif

static void dumpConfiguration(id manager, const char *label)
{
    if (!manager) {
        logLine("%s manager=nil", label);
        return;
    }
    @try {
        id home = [manager valueForKey:@"homeScreenWallpaperConfiguration"];
        id lock = [manager valueForKey:@"lockScreenWallpaperConfiguration"];
        NSInteger mode = [[manager valueForKey:@"wallpaperMode"] integerValue];
        NSInteger homeType = home ? [[home valueForKey:@"wallpaperType"] integerValue] : -1;
        NSInteger lockType = lock ? [[lock valueForKey:@"wallpaperType"] integerValue] : -1;
        logLine("%s manager=%s mode=%ld homeType=%ld lockType=%ld",
                label, className(manager), (long)mode, (long)homeType, (long)lockType);
        if (![manager respondsToSelector:@selector(hasWallpaperImageForVariant:wallpaperMode:)] ||
            ![manager respondsToSelector:@selector(wallpaperImageForVariant:wallpaperMode:)] ||
            ![manager respondsToSelector:@selector(wallpaperThumbnailImageDataForVariant:wallpaperMode:)]) {
            logLine("%s image readback selectors unavailable", label);
            return;
        }
        id<PearlWallpaperImageLookup> lookup = manager;
        for (NSInteger variant = 0; variant < 2; ++variant) {
            BOOL present = [lookup hasWallpaperImageForVariant:variant wallpaperMode:mode];
            id image = [lookup wallpaperImageForVariant:variant wallpaperMode:mode];
            CGSize size = {0};
            if ([image isKindOfClass:[UIImage class]])
                size = [(UIImage *)image size];
            NSData *thumbnail = [lookup wallpaperThumbnailImageDataForVariant:variant wallpaperMode:mode];
            logLine("%s variant=%ld stored=%d image=%s size=%.0fx%.0f thumbnailBytes=%lu",
                    label, (long)variant, (int)present, className(image), (double)size.width,
                    (double)size.height, (unsigned long)thumbnail.length);
        }
    } @catch (NSException *exception) {
        logLine("%s configuration exception=%s", label, exception.reason.UTF8String ?: "(null)");
    }
}

#if defined(PEARL_LEGACY_HOME_WALLPAPER)
static BOOL invokeUnsignedBlock(id target, SEL selector, NSUInteger value, void (^completion)(void))
{
    if (!target || ![target respondsToSelector:selector])
        return NO;
    NSMethodSignature *signature = [target methodSignatureForSelector:selector];
    if (!signature || signature.numberOfArguments != 4) {
        logLine("legacy home: %s args=%lu", sel_getName(selector),
                (unsigned long)(signature ? signature.numberOfArguments : 0));
        return NO;
    }
    void (^copied)(void) = [completion copy];
    NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
    [invocation setTarget:target];
    [invocation setSelector:selector];
    [invocation setArgument:&value atIndex:2];
    [invocation setArgument:&copied atIndex:3];
    [invocation invoke];
    return YES;
}

static BOOL invokeBoolBlock(id target, SEL selector, BOOL value, void (^completion)(void))
{
    if (!target || ![target respondsToSelector:selector])
        return NO;
    NSMethodSignature *signature = [target methodSignatureForSelector:selector];
    if (!signature || signature.numberOfArguments != 4)
        return NO;
    void (^copied)(void) = [completion copy];
    NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
    [invocation setTarget:target];
    [invocation setSelector:selector];
    [invocation setArgument:&value atIndex:2];
    [invocation setArgument:&copied atIndex:3];
    [invocation invoke];
    return YES;
}

static void installLegacyHomeWallpaper(void)
{
    const char *marker = "/private/var/tmp/PearlWallpaper-legacy-home.attempted";
    int fd = open(marker, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        logLine("legacy home: marker errno=%d", errno);
        return;
    }
    close(fd);

    NSString *path = @"/Library/Wallpaper/Collections/iOS_16_Default.wallpaperCollection/Preview.png";
    UIImage *image = [UIImage imageWithContentsOfFile:path];
    logLine("legacy home: image=%d size=%.0fx%.0f", image != nil,
            (double)image.size.width, (double)image.size.height);
    if (!image)
        return;

    Class managerClass = NSClassFromString(@"PBUIWallpaperConfigurationManager");
    id manager = managerClass ? [[managerClass alloc] init] : nil;
    SEL setSelector = @selector(setWallpaperImage:originalImage:forVariants:options:);
    if (!manager || ![manager respondsToSelector:setSelector]) {
        logLine("legacy home: manager/API unavailable");
        return;
    }
    Method method = class_getInstanceMethod(managerClass, setSelector);
    logLine("legacy home: setter types=%s", method ? method_getTypeEncoding(method) : "?");
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wcast-function-type-mismatch"
    BOOL accepted = ((BOOL (*)(id, SEL, id, id, NSInteger, NSUInteger))objc_msgSend)(
        manager, setSelector, image, image, 2, 0);
    logLine("legacy home: set accepted=%d", accepted);

    id home = [manager valueForKey:@"homeScreenWallpaperConfiguration"];
    NSInteger type = home ? [[home valueForKey:@"wallpaperType"] integerValue] : -1;
    BOOL stored = [manager respondsToSelector:@selector(hasWallpaperImageForVariant:wallpaperMode:)] &&
        ((BOOL (*)(id, SEL, NSInteger, NSInteger))objc_msgSend)(
            manager, @selector(hasWallpaperImageForVariant:wallpaperMode:), 1, 0);
#pragma clang diagnostic pop
    logLine("legacy home: readback type=%ld stored=%d", (long)type, (int)stored);

    Class controllerClass = NSClassFromString(@"SBWallpaperController");
    id controller = [controllerClass respondsToSelector:@selector(sharedInstance)] ?
        [controllerClass sharedInstance] : nil;
    if (!controller) {
        logLine("legacy home: controller unavailable");
        return;
    }
    Method reloadMethod = class_getInstanceMethod(controllerClass,
        @selector(_reloadWallpaperAndFlushCaches:completionHandler:));
    Method updateMethod = class_getInstanceMethod(controllerClass,
        @selector(updateWallpaperForLocations:withCompletion:));
    logLine("legacy home: reload types=%s update types=%s",
            reloadMethod ? method_getTypeEncoding(reloadMethod) : "?",
            updateMethod ? method_getTypeEncoding(updateMethod) : "?");
    BOOL reloaded = invokeBoolBlock(controller,
        @selector(_reloadWallpaperAndFlushCaches:completionHandler:), NO, ^{
            logLine("legacy home: reload completion");
        });
    if (reloaded) {
        logLine("legacy home: reload requested");
        return;
    }
    BOOL updated = invokeUnsignedBlock(controller,
        @selector(updateWallpaperForLocations:withCompletion:), 2, ^{
            logLine("legacy home: update completion");
        });
    logLine("legacy home: update requested=%d", (int)updated);
    if (!updated) {
        CFNotificationCenterPostNotification(CFNotificationCenterGetDarwinNotifyCenter(),
            CFSTR("com.apple.springboard.wallpaperchanged"), NULL, NULL, true);
        logLine("legacy home: posted wallpaper change notification");
    }
}

static BOOL containsInsensitive(const char *text, const char *needle)
{
    if (!text || !needle || !*needle)
        return NO;
    size_t length = strlen(needle);
    for (const char *start = text; *start; ++start) {
        size_t matched = 0;
        while (matched < length && start[matched] &&
               tolower((unsigned char)start[matched]) == tolower((unsigned char)needle[matched]))
            ++matched;
        if (matched == length)
            return YES;
    }
    return NO;
}

static NSString *colorDescription(UIColor *color)
{
    if (!color)
        return @"nil";
    CGFloat red = 0, green = 0, blue = 0, alpha = 0;
    if ([color getRed:&red green:&green blue:&blue alpha:&alpha])
        return [NSString stringWithFormat:@"rgba(%.2f,%.2f,%.2f,%.2f)", red, green, blue, alpha];
    CGFloat white = 0;
    if ([color getWhite:&white alpha:&alpha])
        return [NSString stringWithFormat:@"white(%.2f,%.2f)", white, alpha];
    return @"other";
}

static void logViewTree(UIView *view, int depth, int *budget)
{
    if (!view || !budget || *budget <= 0 || depth > 6)
        return;
    --*budget;
    CGRect frame = view.frame;
    logLine("view %*s%s frame=%.0f,%.0f %.0fx%.0f hidden=%d alpha=%.2f bg=%s subs=%lu contents=%d",
            depth * 2, "", class_getName(object_getClass(view)),
            (double)frame.origin.x, (double)frame.origin.y,
            (double)frame.size.width, (double)frame.size.height,
            (int)view.hidden, (double)view.alpha,
            colorDescription(view.backgroundColor).UTF8String,
            (unsigned long)view.subviews.count, view.layer.contents != NULL);
    for (UIView *subview in view.subviews)
        logViewTree(subview, depth + 1, budget);
}

static id safeValueForKey(id target, NSString *key)
{
    @try {
        return [target valueForKey:key];
    } @catch (NSException *exception) {
        return nil;
    }
}

static id invokeObjectInteger(id target, SEL selector, NSInteger value)
{
    if (!target || ![target respondsToSelector:selector])
        return nil;
    NSMethodSignature *signature = [target methodSignatureForSelector:selector];
    if (!signature || signature.numberOfArguments != 3 || signature.methodReturnType[0] != '@')
        return nil;
    NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
    [invocation setTarget:target];
    [invocation setSelector:selector];
    [invocation setArgument:&value atIndex:2];
    [invocation invoke];
    __unsafe_unretained id result = nil;
    [invocation getReturnValue:&result];
    return result;
}

static void dumpMethodNames(Class classObject, const char *label)
{
    if (!classObject)
        return;
    unsigned count = 0;
    Method *methods = class_copyMethodList(classObject, &count);
    for (unsigned index = 0; index < count; ++index) {
        const char *name = sel_getName(method_getName(methods[index]));
        if (containsInsensitive(name, "wallpaper") || containsInsensitive(name, "poster") ||
            containsInsensitive(name, "variant") || containsInsensitive(name, "hidden") ||
            containsInsensitive(name, "reload") || containsInsensitive(name, "update") ||
            containsInsensitive(name, "background"))
            logLine("live method %s %s types=%s", label, name,
                    method_getTypeEncoding(methods[index]));
    }
    free(methods);
}

static NSArray<UIWindow *> *allApplicationWindows(void)
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return [UIApplication sharedApplication].windows;
#pragma clang diagnostic pop
}

static void dumpLiveWallpaperState(void)
{
    NSArray<UIWindow *> *windows = allApplicationWindows();
    logLine("live windows=%lu", (unsigned long)windows.count);
    for (NSUInteger index = 0; index < windows.count && index < 12; ++index) {
        UIWindow *window = windows[index];
        logLine("live window[%lu]=%s level=%.1f frame=%.0f,%.0f %.0fx%.0f hidden=%d alpha=%.2f root=%s",
                (unsigned long)index, class_getName(object_getClass(window)), (double)window.windowLevel,
                (double)window.frame.origin.x, (double)window.frame.origin.y,
                (double)window.frame.size.width, (double)window.frame.size.height,
                (int)window.hidden, (double)window.alpha,
                class_getName(object_getClass(window.rootViewController)));
    }

    Class controllerClass = NSClassFromString(@"SBWallpaperController");
    id controller = [controllerClass respondsToSelector:@selector(sharedInstance)] ?
        [controllerClass sharedInstance] : nil;
    logLine("live controller class=%d instance=%s", controllerClass != Nil, className(controller));
    if (!controller)
        return;

    dumpMethodNames(controllerClass, "SBWallpaperController");
    dumpMethodNames(NSClassFromString(@"SBWallpaperView"), "SBWallpaperView");
    dumpMethodNames(NSClassFromString(@"SBHomeScreenWindow"), "SBHomeScreenWindow");
    dumpMethodNames(NSClassFromString(@"SBHomeScreenViewController"), "SBHomeScreenViewController");

    NSArray<NSString *> *keys = @[
        @"_wallpaperConfigurationManager", @"wallpaperConfigurationManager",
        @"_wallpaperView", @"wallpaperView",
        @"_homeScreenWallpaperView", @"homeScreenWallpaperView",
        @"_lockScreenWallpaperView", @"lockScreenWallpaperView",
        @"_wallpaperWindow", @"wallpaperWindow",
        @"_isWallpaperHidden", @"isWallpaperHidden",
        @"_wallpaperMode", @"wallpaperMode",
        @"_activeVariant", @"activeVariant",
    ];
    for (NSString *key in keys) {
        id value = safeValueForKey(controller, key);
        logLine("live key %s = %s", key.UTF8String, value ? className(value) : "nil/absent");
        if ([value isKindOfClass:[UIView class]]) {
            int budget = 70;
            logViewTree(value, 1, &budget);
        }
    }

    for (NSInteger variant = 0; variant < 2; ++variant) {
        id view = invokeObjectInteger(controller, NSSelectorFromString(@"wallpaperViewForVariant:"), variant);
        logLine("live wallpaperViewForVariant(%ld)=%s", (long)variant, className(view));
        if ([view isKindOfClass:[UIView class]]) {
            int budget = 50;
            logViewTree(view, 1, &budget);
        }
    }
}

static NSArray<UIWindow *> *allWindowsIncludingInternal(void)
{
    Class windowClass = NSClassFromString(@"UIWindow");
    SEL selector = NSSelectorFromString(@"allWindowsIncludingInternalWindows:onlyVisibleWindows:");
    if (windowClass && [windowClass respondsToSelector:selector]) {
        id result = ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(windowClass, selector, YES, NO);
        if ([result isKindOfClass:[NSArray class]])
            return result;
    }
    return allApplicationWindows();
}

static BOOL ignoreLogicalScreenClass(__unused id self, __unused SEL selector)
{
    return YES;
}

static void wallpaperAnyScreenClass(void)
{
    Class defaultsClass = NSClassFromString(@"NSUserDefaults");
    SEL selector = NSSelectorFromString(@"wk_ignoreLogicalScreenClassForWallpaperBundle");
    Method method = defaultsClass ? class_getInstanceMethod(defaultsClass, selector) : NULL;
    if (!method) {
        logLine("wallpaper: wk_ignoreLogicalScreenClassForWallpaperBundle unavailable");
        return;
    }
    method_setImplementation(method, (IMP)ignoreLogicalScreenClass);
    logLine("wallpaper: screen class check disabled");
}

static void installImageFallback(void)
{
    static BOOL installed = NO;
    if (installed)
        return;
    installed = YES;

    NSString *path = @"/Library/Wallpaper/Collections/iOS_16_Default.wallpaperCollection/Preview.png";
    UIImage *image = [UIImage imageWithContentsOfFile:path];
    if (!image) {
        logLine("fallback: image unavailable");
        return;
    }
    CGImageRef imageRef = image.CGImage;

    NSArray<UIWindow *> *windows = allWindowsIncludingInternal();
    UIWindow *home = nil;
    for (UIWindow *window in windows) {
        const char *name = class_getName(object_getClass(window));
        if (containsInsensitive(name, "homescreen") ||
            containsInsensitive(class_getName(object_getClass(window.rootViewController)), "homescreen")) {
            home = window;
            break;
        }
    }
    UIWindow *coverSheet = nil;
    for (UIWindow *window in windows) {
        const char *name = class_getName(object_getClass(window));
        if (containsInsensitive(name, "coversheet")) {
            coverSheet = window;
            break;
        }
    }
    CGFloat maxWallpaperLevel = coverSheet ? coverSheet.windowLevel - 1.0 : 1100.0;
    logLine("fallback: windows=%lu home=%s coverSheet=%s maxLevel=%.1f",
            (unsigned long)windows.count, className(home), className(coverSheet),
            (double)maxWallpaperLevel);

    int put = 0;
    for (UIWindow *window in windows) {
        const char *name = class_getName(object_getClass(window));
        if (!containsInsensitive(name, "wallpaper"))
            continue;
        logLine("fallback: wallpaper candidate %s level=%.1f hidden=%d alpha=%.2f",
                name, (double)window.windowLevel, (int)window.hidden, (double)window.alpha);
        if (window.hidden || window.alpha < 0.01)
            continue;
        if (window.windowLevel > maxWallpaperLevel) {
            logLine("fallback: skip %s above the lock screen UI", name);
            continue;
        }
        CALayer *root = window.layer;
        CALayer *layer = [CALayer layer];
        layer.frame = root.bounds;
        layer.contents = (__bridge id)imageRef;
        layer.contentsGravity = kCAGravityResizeAspectFill;
        [root addSublayer:layer];
        logLine("fallback: layer on %s level=%.1f frame=%.0fx%.0f image=%.0fx%.0f",
                name, (double)window.windowLevel,
                (double)layer.frame.size.width, (double)layer.frame.size.height,
                (double)image.size.width, (double)image.size.height);
        ++put;
    }

    if (coverSheet) {
        CALayer *root = coverSheet.layer;
        logLine("fallback: coverSheet bgAlpha=%.2f sublayers=%lu",
                root.backgroundColor ? CGColorGetAlpha(root.backgroundColor) : -1.0,
                (unsigned long)root.sublayers.count);
        for (NSUInteger index = 0; index < root.sublayers.count && index < 6; ++index) {
            CALayer *sub = root.sublayers[index];
            logLine("fallback: coverSheet sub[%lu]=%s frame=%.0fx%.0f z=%.1f bgAlpha=%.2f",
                    (unsigned long)index, class_getName(object_getClass(sub)),
                    (double)sub.frame.size.width, (double)sub.frame.size.height,
                    (double)sub.zPosition,
                    sub.backgroundColor ? CGColorGetAlpha(sub.backgroundColor) : -1.0);
        }
        root.backgroundColor = NULL;
        CALayer *layer = [CALayer layer];
        layer.frame = root.bounds;
        layer.contents = (__bridge id)imageRef;
        layer.contentsGravity = kCAGravityResizeAspectFill;
        layer.zPosition = -1000.0;
        [root insertSublayer:layer atIndex:0];
        logLine("fallback: lock layer on %s frame=%.0fx%.0f",
                class_getName(object_getClass(coverSheet)),
                (double)layer.frame.size.width, (double)layer.frame.size.height);
    }

    if (!put && home) {
        CALayer *root = home.layer;
        CALayer *layer = [CALayer layer];
        layer.frame = root.bounds;
        layer.contents = (__bridge id)imageRef;
        layer.contentsGravity = kCAGravityResizeAspectFill;
        layer.zPosition = -1000.0;
        [root insertSublayer:layer atIndex:0];
        logLine("fallback: no wallpaper window below home; layer under %s",
                class_getName(object_getClass(home)));
        ++put;
    }
    if (!put)
        logLine("fallback: no wallpaper window available");
}
#endif

#if defined(PEARL_SILEO_PROBE)
static void logPathState(const char *path)
{
    struct stat attributes;
    if (!stat(path, &attributes))
        logLine("sileo: %s size=%lld mode=%o uid=%u gid=%u", path,
                (long long)attributes.st_size, attributes.st_mode & 07777,
                attributes.st_uid, attributes.st_gid);
    else
        logLine("sileo: %s stat errno=%d", path, errno);
}

static void runSileoExecProbe(void)
{
    const char *logPath = "/private/var/tmp/PearlSileo-exec.log";
    int logFD = open(logPath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (logFD < 0) {
        logLine("sileo: log errno=%d", errno);
        return;
    }

    logPathState("/var/jb/usr/bin/bash");
    logPathState("/var/jb/usr/bin/dpkg");
    logPathState("/var/jb/usr/bin/uicache");
    logPathState("/var/jb/Applications/Sileo.app/Sileo");
    logPathState("/private/var/tmp/PearlSileo-child.log");

    posix_spawn_file_actions_t actions;
    int initError = posix_spawn_file_actions_init(&actions);
    if (!initError) {
        (void)posix_spawn_file_actions_adddup2(&actions, logFD, STDOUT_FILENO);
        (void)posix_spawn_file_actions_adddup2(&actions, logFD, STDERR_FILENO);
        (void)posix_spawn_file_actions_addclose(&actions, logFD);
    }

    char *argv[] = {
        "/var/jb/usr/bin/bash", "-c",
        "id > /private/var/tmp/PearlSileo-child.log 2>&1; "
        "/var/jb/usr/bin/dpkg --version >> /private/var/tmp/PearlSileo-child.log 2>&1; "
        "/var/jb/usr/bin/dpkg -l | head -5 >> /private/var/tmp/PearlSileo-child.log 2>&1; "
        "echo exec-ok >> /private/var/tmp/PearlSileo-child.log 2>&1",
        NULL
    };
    char *envp[] = {
        "PATH=/var/jb/usr/bin:/var/jb/usr/sbin:/usr/bin:/usr/sbin:/bin:/sbin",
        "HOME=/var/mobile", "TMPDIR=/private/var/tmp", NULL
    };

    pid_t pid = 0;
    errno = 0;
    int spawnError = posix_spawn(&pid, argv[0], initError ? NULL : &actions, NULL,
                                 argv, envp);
    int spawnErrno = errno;
    if (!initError)
        posix_spawn_file_actions_destroy(&actions);

    if (spawnError)
        logLine("sileo: spawn error=%d errno=%d", spawnError, spawnErrno);
    else {
        logLine("sileo: spawn pid=%d", (int)pid);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            int status = 0;
            pid_t waited = waitpid(pid, &status, 0);
            logLine("sileo: wait pid=%d status=%#x exited=%d code=%d signaled=%d sig=%d",
                    (int)waited, (unsigned)status, WIFEXITED(status) ? 1 : 0,
                    WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                    WIFSIGNALED(status) ? 1 : 0,
                    WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            logPathState("/private/var/tmp/PearlSileo-child.log");
        });
    }
    close(logFD);
}

static void runSileoRegisterProbe(void)
{
    Class proxyClass = NSClassFromString(@"LSApplicationProxy");
    id proxy = [proxyClass respondsToSelector:@selector(applicationProxyForIdentifier:)] ?
        [proxyClass applicationProxyForIdentifier:@"org.coolstar.SileoStore"] : nil;
    logLine("sileo uicache: registered before=%d", proxy != nil);

    const char *logPath = "/private/var/tmp/PearlSileo-uicache.log";
    int logFD = open(logPath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (logFD < 0) {
        logLine("sileo uicache: log errno=%d", errno);
        return;
    }

    posix_spawn_file_actions_t actions;
    int initError = posix_spawn_file_actions_init(&actions);
    if (!initError) {
        (void)posix_spawn_file_actions_adddup2(&actions, logFD, STDOUT_FILENO);
        (void)posix_spawn_file_actions_adddup2(&actions, logFD, STDERR_FILENO);
        (void)posix_spawn_file_actions_addclose(&actions, logFD);
    }

    char *argv[] = {
        "/var/jb/usr/bin/bash", "-c",
        "/var/jb/usr/bin/uicache -p /Applications/Sileo.app "
        "> /private/var/tmp/PearlSileo-uicache.log 2>&1; "
        "echo uicache=$? >> /private/var/tmp/PearlSileo-uicache.log",
        NULL
    };
    char *envp[] = {
        "PATH=/var/jb/usr/bin:/var/jb/usr/sbin:/usr/bin:/usr/sbin:/bin:/sbin",
        "HOME=/var/mobile", "TMPDIR=/private/var/tmp", NULL
    };

    pid_t pid = 0;
    errno = 0;
    int spawnError = posix_spawn(&pid, argv[0], initError ? NULL : &actions, NULL,
                                 argv, envp);
    int spawnErrno = errno;
    if (!initError)
        posix_spawn_file_actions_destroy(&actions);

    if (spawnError)
        logLine("sileo uicache: spawn error=%d errno=%d", spawnError, spawnErrno);
    else {
        logLine("sileo uicache: spawn pid=%d", (int)pid);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            int status = 0;
            pid_t waited = waitpid(pid, &status, 0);
            logLine("sileo uicache: wait pid=%d status=%#x exited=%d code=%d signaled=%d sig=%d",
                    (int)waited, (unsigned)status, WIFEXITED(status) ? 1 : 0,
                    WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                    WIFSIGNALED(status) ? 1 : 0,
                    WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            logPathState("/private/var/tmp/PearlSileo-uicache.log");
            Class checkClass = NSClassFromString(@"LSApplicationProxy");
            id check = [checkClass respondsToSelector:@selector(applicationProxyForIdentifier:)] ?
                [checkClass applicationProxyForIdentifier:@"org.coolstar.SileoStore"] : nil;
            logLine("sileo uicache: registered after=%d", check != nil);
        });
    }
    close(logFD);
}

static void runSileoLaunchProbe(void)
{
    Class proxyClass = NSClassFromString(@"LSApplicationProxy");
    id proxy = [proxyClass respondsToSelector:@selector(applicationProxyForIdentifier:)] ?
        [proxyClass applicationProxyForIdentifier:@"org.coolstar.SileoStore"] : nil;
    logLine("sileo launch: proxy=%s", className(proxy));

    Class workspaceClass = NSClassFromString(@"LSApplicationWorkspace");
    id workspace = [workspaceClass respondsToSelector:@selector(defaultWorkspace)] ?
        [workspaceClass defaultWorkspace] : nil;
    logLine("sileo launch: workspace=%s", className(workspace));
    if (!workspace || !proxy)
        return;

    SEL selector = NSSelectorFromString(@"openApplication:withOptions:error:");
    if ([workspace respondsToSelector:selector]) {
        NSMethodSignature *signature = [workspace methodSignatureForSelector:selector];
        logLine("sileo launch: open args=%lu return=%s",
                (unsigned long)signature.numberOfArguments, signature.methodReturnType);
        if (signature.numberOfArguments == 5) {
            NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
            [invocation setTarget:workspace];
            [invocation setSelector:selector];
            id options = @{};
            NSError *__autoreleasing error = nil;
            NSError *__autoreleasing *errorPointer = &error;
            [invocation setArgument:&proxy atIndex:2];
            [invocation setArgument:&options atIndex:3];
            [invocation setArgument:&errorPointer atIndex:4];
            [invocation invoke];
            BOOL opened = NO;
            if (signature.methodReturnLength == sizeof(BOOL))
                [invocation getReturnValue:&opened];
            logLine("sileo launch: opened=%d error=%s", (int)opened,
                    error.localizedDescription.UTF8String ?: "none");
        }
    } else {
        SEL simple = NSSelectorFromString(@"openApplication:withOptions:");
        if ([workspace respondsToSelector:simple]) {
            BOOL opened = ((BOOL (*)(id, SEL, id, id))objc_msgSend)(workspace, simple, proxy, @{});
            logLine("sileo launch: simple opened=%d", (int)opened);
        } else {
            logLine("sileo launch: no compatible open selector");
        }
    }
}

static void runSileoDiagProbe(void)
{
    const char *logPath = "/private/var/tmp/PearlSileo-diag.log";
    int logFD = open(logPath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (logFD < 0) {
        logLine("sileo diag: log errno=%d", errno);
        return;
    }

    posix_spawn_file_actions_t actions;
    int initError = posix_spawn_file_actions_init(&actions);
    if (!initError) {
        (void)posix_spawn_file_actions_adddup2(&actions, logFD, STDOUT_FILENO);
        (void)posix_spawn_file_actions_adddup2(&actions, logFD, STDERR_FILENO);
        (void)posix_spawn_file_actions_addclose(&actions, logFD);
    }

    char *argv[] = {
        "/var/jb/usr/bin/bash", "-c",
        "ls -la /private/var/mobile/Library/Logs/CrashReporter > /private/var/tmp/PearlSileo-diag.log 2>&1; "
        "ls -la /private/var/mobile/Library/Logs/CrashReporter/DiagnosticLogs >> /private/var/tmp/PearlSileo-diag.log 2>&1; "
        "ls -la /private/var/mobile/Containers/Data/Application >> /private/var/tmp/PearlSileo-diag.log 2>&1; "
        "ls -la /private/var/mobile/Library >> /private/var/tmp/PearlSileo-diag.log 2>&1; "
        "ls -la /private/var/containers/Bundle/Application >> /private/var/tmp/PearlSileo-diag.log 2>&1; "
        "echo diag-done >> /private/var/tmp/PearlSileo-diag.log 2>&1",
        NULL
    };
    char *envp[] = {
        "PATH=/var/jb/usr/bin:/var/jb/usr/sbin:/usr/bin:/usr/sbin:/bin:/sbin",
        "HOME=/var/mobile", "TMPDIR=/private/var/tmp", NULL
    };

    pid_t pid = 0;
    errno = 0;
    int spawnError = posix_spawn(&pid, argv[0], initError ? NULL : &actions, NULL,
                                 argv, envp);
    int spawnErrno = errno;
    if (!initError)
        posix_spawn_file_actions_destroy(&actions);

    if (spawnError)
        logLine("sileo diag: spawn error=%d errno=%d", spawnError, spawnErrno);
    else {
        logLine("sileo diag: spawn pid=%d", (int)pid);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            int status = 0;
            pid_t waited = waitpid(pid, &status, 0);
            logLine("sileo diag: wait pid=%d status=%#x exited=%d code=%d signaled=%d sig=%d",
                    (int)waited, (unsigned)status, WIFEXITED(status) ? 1 : 0,
                    WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                    WIFSIGNALED(status) ? 1 : 0,
                    WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            logPathState("/private/var/tmp/PearlSileo-diag.log");
        });
    }
    close(logFD);
}
#endif

#if defined(PEARL_RESTORE_POSTER_POINT)
static BOOL extensionRecordMissing(Class recordClass, NSString *identifier)
{
    NSError *error = nil;
    id record = [[recordClass alloc] initWithBundleIdentifier:identifier error:&error];
    logLine("host extension %s registered=%d domain=%s code=%ld", identifier.UTF8String,
            record != nil, error.domain.UTF8String ?: "none", (long)error.code);
    return !record && [error.domain isEqualToString:NSOSStatusErrorDomain] && error.code == -10814;
}

/* uicache registers the app together with its embedded PlugIns. A staged
 * system app can have a host record without its WidgetKit extension record. */
static void refreshExtensionHosts(void)
{
    static const struct { const char *path; NSString *identifier; } hosts[] = {
        { "/Applications/Weather.app", @"com.apple.weather.widget" },
        { "/Applications/News.app", @"com.apple.news.widget" },
        { "/Applications/MobileCal.app", @"com.apple.mobilecal.CalendarWidgetExtension" },
        { "/Applications/PaperBoard.app", @"com.apple.PaperBoard.LegacyPoster" },
    };
    Class recordClass = NSClassFromString(@"LSApplicationExtensionRecord");
    if (![recordClass instancesRespondToSelector:@selector(initWithBundleIdentifier:error:)])
        return;
    char tool[] = "/var/jb/usr/bin/uicache";
    char *envp[] = { "HOME=/var/mobile", "TMPDIR=/private/var/tmp", NULL };
    for (unsigned i = 0; i < sizeof(hosts) / sizeof(hosts[0]); ++i) {
        if (!extensionRecordMissing(recordClass, hosts[i].identifier))
            continue;
        char *argv[] = { tool, "-p", (char *)hosts[i].path, NULL };
        pid_t pid;
        int result = posix_spawn(&pid, tool, NULL, NULL, argv, envp);
        if (result) {
            logLine("extension host refresh: %s spawn error=%d", hosts[i].path, result);
            continue;
        }
        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        logLine("extension host refresh: %s exit=%d status=%#x", hosts[i].path,
                waited == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1, status);
        extensionRecordMissing(recordClass, hosts[i].identifier);
    }
}
#endif

#if defined(PEARL_PROBE_WALLPAPER_REBUILD)
@interface PearlMobileInstallationConfiguration : NSObject
+ (instancetype)sharedInstance;
- (NSArray<NSURL *> *)allFrameworksDirectories;
- (NSURL *)systemFrameworksRootDirectory;
- (NSURL *)rootPath;
@end

@interface PearlMobileInstallationBundle : NSObject
+ (instancetype)bundleForURL:(NSURL *)url error:(NSError **)error;
- (NSArray<PearlMobileInstallationBundle *> *)appExtensionBundlesWithError:(NSError **)error;
- (BOOL)validateBundleMetadataWithError:(NSError **)error;
@property (readonly) NSString *identifier;
@property (readonly) NSURL *bundleURL;
@end

@interface PearlBuiltInBundleRecord : NSObject
@property (readonly) NSString *bundleIdentifier;
@property (readonly) NSURL *bundleURL;
@end

@interface PearlBuiltInWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)enumerateBuiltInSystemContentWithBlock:(void (^)(PearlBuiltInBundleRecord *))visit
                                         error:(NSError **)error;
@end

static void probeWallpaperGestalt(void)
{
    void *gestalt = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!gestalt) {
        logLine("wallpaper display: MobileGestalt unavailable");
        return;
    }
    CFTypeRef (*copyAnswer)(CFStringRef) = dlsym(gestalt, "MGCopyAnswer");
    id scale = copyAnswer ? CFBridgingRelease(copyAnswer(CFSTR("main-screen-scale"))) : nil;
    logLine("wallpaper display: MobileGestalt main-screen-scale=%s",
            [scale isKindOfClass:NSNumber.class] ? [scale stringValue].UTF8String : "unavailable");
    dlclose(gestalt);
}

static volatile unsigned gWallpaperAppexFound;

@interface PearlFileSystemScanner : NSObject
- (instancetype)initWithScanOptions:(unsigned long long)options personaUniqueString:(NSString *)persona;
- (void)setDelegate:(id)delegate;
- (BOOL)performScanWithError:(NSError **)error;
- (BOOL)_scanFrameworkDirectory:(NSURL *)directory withError:(NSError **)error;
@end

@interface PearlScannedBundle : NSObject
@property (readonly) NSString *identifier;
@property (readonly) NSURL *bundleURL;
- (NSArray<PearlScannedBundle *> *)appExtensionBundlesWithError:(NSError **)error;
@end

@interface PearlScanCounter : NSObject
@property (nonatomic) unsigned bundles;
@property (nonatomic) unsigned frameworks;
@property (nonatomic) unsigned collections;
@property (nonatomic) unsigned gradients;
@end

@implementation PearlScanCounter
- (void)scanExecutableBundle:(PearlScannedBundle *)bundle inContainer:(id)container
                   withError:(NSError *)error
{
    NSString *identifier = bundle.identifier;
    NSString *path = bundle.bundleURL.standardizedURL.path ?: @"";
    if (++self.bundles > 20000) return;
    if (![bundle.bundleURL.pathExtension isEqualToString:@"framework"]) return;
    ++self.frameworks;
    if ([identifier isEqualToString:@"com.apple.WallpaperKit"] ||
        [path hasSuffix:@"/WallpaperKit.framework"]) {
        if (!self.collections) logLine("wallpaper framework scan: found WallpaperKit id=%s", identifier.UTF8String);
        ++self.collections;
    }
    if ([identifier isEqualToString:@"com.apple.GradientPoster"] ||
        [path hasSuffix:@"/GradientPoster.framework"]) {
        if (!self.gradients) logLine("wallpaper framework scan: found GradientPoster id=%s", identifier.UTF8String);
        ++self.gradients;
    }
}
- (void)scanAppExtensionsInFrameworkBundle:(PearlScannedBundle *)bundle withError:(NSError *)error
{
    NSString *identifier = bundle.identifier;
    NSString *path = bundle.bundleURL.standardizedURL.path ?: @"";
    BOOL collections = [identifier isEqualToString:@"com.apple.WallpaperKit"] ||
        [path hasSuffix:@"/WallpaperKit.framework"];
    BOOL gradients = [identifier isEqualToString:@"com.apple.GradientPoster"] ||
        [path hasSuffix:@"/GradientPoster.framework"];
    if (!collections && !gradients) return;
    NSError *extensionError = nil;
    NSArray<PearlScannedBundle *> *extensions = [bundle appExtensionBundlesWithError:&extensionError];
    logLine("wallpaper framework scan: framework=%s id=%s extensions=%lu error=%s",
            path.UTF8String, identifier.UTF8String, (unsigned long)extensions.count,
            extensionError.localizedDescription.UTF8String ?: "none");
    for (PearlScannedBundle *extension in extensions) {
        logLine("wallpaper framework scan: appex id=%s path=%s",
                extension.identifier.UTF8String,
                extension.bundleURL.standardizedURL.path.UTF8String ?: "unavailable");
        if ([extension.identifier isEqualToString:collectionProvider])
            __atomic_or_fetch(&gWallpaperAppexFound, 1, __ATOMIC_RELEASE);
        if ([extension.identifier isEqualToString:gradientProvider])
            __atomic_or_fetch(&gWallpaperAppexFound, 2, __ATOMIC_RELEASE);
    }
}
- (void)errorOccurred:(NSError *)error
{
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) < 12)
        logLine("wallpaper framework scan: item error=%s", error.localizedDescription.UTF8String ?: "unknown");
}
@end

static void probeWallpaperScanner(void)
{
    Class scannerClass = NSClassFromString(@"MIFilesystemScanner");
    Method init = class_getInstanceMethod(scannerClass, @selector(initWithScanOptions:personaUniqueString:));
    Method scan = class_getInstanceMethod(scannerClass, @selector(performScanWithError:));
    Method setDelegate = class_getInstanceMethod(scannerClass, @selector(setDelegate:));
    if (!scannerClass || !init || !scan || !setDelegate) {
        logLine("wallpaper framework scan: MIFilesystemScanner unavailable");
        return;
    }
    logLine("wallpaper framework scan: scanner init=%s scan=%s delegate=%s",
            method_getTypeEncoding(init), method_getTypeEncoding(scan),
            method_getTypeEncoding(setDelegate));
    PearlScanCounter *direct = [PearlScanCounter new];
    PearlFileSystemScanner *frameworks =
        [[scannerClass alloc] initWithScanOptions:0x11 personaUniqueString:nil];
    [frameworks setDelegate:direct];
    // The built-in inventory deliberately omits framework locations. Scan the
    // exact original directories here to prove their contents are discoverable.
    if (![frameworks respondsToSelector:@selector(_scanFrameworkDirectory:withError:)]) {
        logLine("wallpaper framework scan: direct framework scan unavailable");
        return;
    }
    BOOL scanned = YES;
    for (NSString *path in @[@"/System/Library/Frameworks", @"/System/Library/PrivateFrameworks"]) {
        NSError *itemError = nil;
        BOOL one = [frameworks _scanFrameworkDirectory:[NSURL fileURLWithPath:path isDirectory:YES]
                                             withError:&itemError];
        logLine("wallpaper framework scan: directory=%s complete=%d bundles=%u frameworks=%u WallpaperKit=%u GradientPoster=%u error=%s",
                path.UTF8String, one, direct.bundles, direct.frameworks, direct.collections, direct.gradients,
                itemError.localizedDescription.UTF8String ?: "none");
        if (!one) scanned = NO;
    }
    logLine("wallpaper framework scan: direct complete=%d", scanned);
}

static void probeWallpaperFrameworks(NSDictionary<NSString *, NSString *> *wanted)
{
    Class configClass = NSClassFromString(@"MIGlobalConfiguration");
    Class bundleClass = NSClassFromString(@"MIBundle");
    if (!wallpaperMethodHasEncoding(class_getClassMethod(configClass, @selector(sharedInstance)), "@16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(configClass, @selector(allFrameworksDirectories)), "@16@0:8") ||
        !wallpaperMethodHasEncoding(class_getClassMethod(bundleClass, @selector(bundleForURL:error:)), "@32@0:8@16^@24") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(bundleClass, @selector(appExtensionBundlesWithError:)), "@24@0:8^@16")) {
        logLine("wallpaper framework scan: native bundle reader unavailable");
        return;
    }
    PearlMobileInstallationConfiguration *configuration = [configClass sharedInstance];
    PearlMobileInstallationConfiguration *fresh = [[configClass alloc] init];
    logLine("wallpaper framework scan: shared=%p fresh=%p", configuration, fresh);
    logLine("wallpaper framework scan: shared roots=%s",
            [[configuration allFrameworksDirectories] description].UTF8String ?: "unavailable");
    logLine("wallpaper framework scan: fresh roots=%s",
            [[fresh allFrameworksDirectories] description].UTF8String ?: "unavailable");
    if (fresh && [fresh respondsToSelector:NSSelectorFromString(@"rootPath")]) {
        id root = [fresh valueForKey:@"rootPath"];
        logLine("wallpaper framework scan: fresh root=%s frameworks=%s",
                [[root description] UTF8String] ?: "unavailable",
                [[[fresh systemFrameworksRootDirectory] description] UTF8String] ?: "unavailable");
    }
    probeWallpaperScanner();
    for (NSString *identifier in wanted) {
        NSString *path = wanted[identifier];
        NSString *framework = path.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent;
        NSError *error = nil;
        PearlMobileInstallationBundle *bundle = [bundleClass bundleForURL:[NSURL fileURLWithPath:framework isDirectory:YES]
                                                                   error:&error];
        if (!bundle) {
            logLine("wallpaper framework scan: %s open=%s", framework.UTF8String,
                    error.localizedDescription.UTF8String ?: "unavailable");
            continue;
        }
        error = nil;
        NSArray<PearlMobileInstallationBundle *> *extensions = [bundle appExtensionBundlesWithError:&error];
        BOOL matched = NO;
        for (PearlMobileInstallationBundle *extension in extensions) {
            if (![extension.bundleURL.standardizedURL.path isEqualToString:path] ||
                ![extension.identifier isEqualToString:identifier]) continue;
            matched = YES;
            NSError *metadataError = nil;
            BOOL canValidate = wallpaperMethodHasEncoding(class_getInstanceMethod(object_getClass(extension),
                @selector(validateBundleMetadataWithError:)), "B24@0:8^@16");
            BOOL valid = canValidate && [extension validateBundleMetadataWithError:&metadataError];
            logLine("wallpaper framework scan: %s metadata=%d checked=%d error=%s", identifier.UTF8String,
                    valid, canValidate, metadataError.localizedDescription.UTF8String ?: "none");
            if ([identifier isEqualToString:collectionProvider])
                __atomic_or_fetch(&gWallpaperAppexFound, 1, __ATOMIC_RELEASE);
            if ([identifier isEqualToString:gradientProvider])
                __atomic_or_fetch(&gWallpaperAppexFound, 2, __ATOMIC_RELEASE);
        }
        logLine("wallpaper framework scan: %s extensions=%lu original=%d error=%s", identifier.UTF8String,
                (unsigned long)extensions.count, matched, error.localizedDescription.UTF8String ?: "none");
    }
}

/* Inspect the same built-in inventory LaunchServices uses for system seeding.
 * A framework record alone cannot establish that its extension was scanned. */
static void probeWallpaperRebuild(void)
{
    probeWallpaperGestalt();
    if (!NSClassFromString(@"ICLWorkspace"))
        dlopen("/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/InstalledContentLibrary", RTLD_LAZY | RTLD_LOCAL);
    Class workspaceClass = NSClassFromString(@"ICLWorkspace");
    Class extensionRecord = NSClassFromString(@"ICLAppExtensionRecord");
    if (!wallpaperMethodHasEncoding(class_getClassMethod(workspaceClass, @selector(defaultWorkspace)), "@16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(workspaceClass, @selector(enumerateBuiltInSystemContentWithBlock:error:)), "B32@0:8@?16^@24") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(extensionRecord, @selector(bundleIdentifier)), "@16@0:8") ||
        !wallpaperMethodHasEncoding(class_getInstanceMethod(extensionRecord, @selector(bundleURL)), "@16@0:8")) {
        logLine("wallpaper rebuild preflight: native system inventory unavailable");
        return;
    }

    NSDictionary<NSString *, NSString *> *wanted = @{
        collectionProvider: @"/System/Library/PrivateFrameworks/WallpaperKit.framework/PlugIns/CollectionsPoster.appex",
        gradientProvider: @"/System/Library/PrivateFrameworks/GradientPoster.framework/PlugIns/GradientPosterExtension.appex",
    };
    __block unsigned scanned = 0, collections = 0, gradients = 0;
    NSError *error = nil;
    PearlBuiltInWorkspace *workspace = [workspaceClass defaultWorkspace];
    logLine("wallpaper rebuild preflight: native system inventory started");
    BOOL complete = [workspace enumerateBuiltInSystemContentWithBlock:^(PearlBuiltInBundleRecord *record) {
        __atomic_fetch_add(&scanned, 1, __ATOMIC_RELAXED);
        if (![record isKindOfClass:extensionRecord]) return;
        NSString *identifier = record.bundleIdentifier;
        NSString *expected = identifier ? wanted[identifier] : nil;
        if (!expected) return;
        NSURL *url = record.bundleURL;
        NSString *path = url.isFileURL ? url.standardizedURL.path : nil;
        BOOL matched = [path isEqualToString:expected];
        if (matched)
            __atomic_store_n([identifier isEqualToString:collectionProvider] ? &collections : &gradients, 1, __ATOMIC_RELAXED);
        logLine("wallpaper rebuild preflight: native extension=%s original-path=%d url=%s",
                identifier.UTF8String, matched, path.UTF8String ?: "unavailable");
    } error:&error];
    logLine("wallpaper rebuild preflight: scan=%d records=%u CollectionsPoster=%u GradientPoster=%u domain=%s code=%ld",
            complete, __atomic_load_n(&scanned, __ATOMIC_RELAXED),
            __atomic_load_n(&collections, __ATOMIC_RELAXED), __atomic_load_n(&gradients, __ATOMIC_RELAXED),
            error.domain.UTF8String ?: "none", (long)error.code);
    // A targeted bundle read explains an inventory miss. Its result cannot
    // substitute for the built-in inventory used to authorize a rebuild.
    if (!collections || !gradients) probeWallpaperFrameworks(wanted);
}

static BOOL wallpaperExtensionRegistered(NSString *identifier, NSError **error)
{
    Class recordClass = NSClassFromString(@"LSApplicationExtensionRecord");
    if (![recordClass instancesRespondToSelector:@selector(initWithBundleIdentifier:error:)])
        return NO;
    id record = [[recordClass alloc] initWithBundleIdentifier:identifier error:error];
    return record != nil;
}

static BOOL wallpaperBackupReady(void)
{
    struct stat status;
    return !stat("/private/var/mobile/Library/Caches/pearl-lsdb-backup", &status) &&
        S_ISREG(status.st_mode) && status.st_size == 4079616;
}

/* One attempt, only with an explicit marker, a verified database backup and a
 * completed native framework/appex scan. The backup is never removed here. */
static void attemptAuthorizedWallpaperRebuild(void)
{
    if (strcmp(getprogname(), "SpringBoard")) return;
    if (!access("/private/var/tmp/pearl-wallpaper-rebuild-attempted", F_OK)) return;
    if (access("/private/var/tmp/pearl-wallpaper-rebuild-authorized", F_OK)) return;
    unsigned found = __atomic_load_n(&gWallpaperAppexFound, __ATOMIC_ACQUIRE);
    logLine("wallpaper rebuild: authorization appex=%u backup=%d", found, wallpaperBackupReady());
    if (found != 3 || !wallpaperBackupReady()) {
        logLine("wallpaper rebuild: preconditions unmet; no rebuild");
        return;
    }
    int marker = open("/private/var/tmp/pearl-wallpaper-rebuild-attempted",
        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (marker < 0) {
        logLine("wallpaper rebuild: attempt marker errno=%d", errno);
        return;
    }
    close(marker);
    char tool[] = "/var/jb/usr/bin/uicache";
    char *argv[] = { tool, "-a", "-f", NULL };
    char *envp[] = { "HOME=/var/mobile", "TMPDIR=/private/var/tmp", NULL };
    pid_t pid = 0;
    int spawned = posix_spawn(&pid, tool, NULL, NULL, argv, envp);
    logLine("wallpaper rebuild: uicache -a -f spawn=%d pid=%d", spawned, (int)pid);
    if (spawned) return;
    int status = 0;
    pid_t waited = 0;
    time_t deadline = time(NULL) + 240;
    while (time(NULL) < deadline) {
        waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid || (waited < 0 && errno != EINTR)) break;
        sleep(1);
    }
    if (waited != pid) {
        logLine("wallpaper rebuild: uicache timeout waited=%d", (int)waited);
        kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
    }
    logLine("wallpaper rebuild: uicache exit=%d status=%#x",
            WIFEXITED(status) ? WEXITSTATUS(status) : -1, (unsigned)status);
    for (unsigned attempt = 0; attempt < 90; ++attempt) {
        NSError *collectionError = nil, *gradientError = nil;
        BOOL collection = wallpaperExtensionRegistered(collectionProvider, &collectionError);
        BOOL gradient = wallpaperExtensionRegistered(gradientProvider, &gradientError);
        if (collection && gradient) {
            logLine("wallpaper rebuild: registered Collections=1 Gradient=1 attempt=%u", attempt);
            return;
        }
        if (attempt == 0 || attempt == 14 || attempt == 29 || attempt == 59)
            logLine("wallpaper rebuild: waiting attempt=%u Collections=%d/%ld Gradient=%d/%ld",
                    attempt, collection, (long)collectionError.code,
                    gradient, (long)gradientError.code);
        sleep(2);
    }
    logLine("wallpaper rebuild: registration did not appear; database backup retained");
}

static void scheduleWallpaperRebuildChecks(unsigned attempt)
{
    if (attempt > 20) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @try {
            attemptAuthorizedWallpaperRebuild();
        } @catch (NSException *exception) {
            logLine("wallpaper rebuild exception=%s",
                    exception.reason.UTF8String ?: "(null)");
        }
        scheduleWallpaperRebuildChecks(attempt + 1);
    });
}
#endif

#if defined(PEARL_PROBE_POSTER_HOST)
static void probePluginRegistry(void)
{
    if (strcmp(getprogname(), "SpringBoard")) return;
    mach_port_t service = MACH_PORT_NULL;
    kern_return_t serviceResult = bootstrap_look_up(bootstrap_port, "com.apple.pluginkit.pkd", &service);
    logLine("plugin registry: pkd service=%d port=%u", serviceResult, service);
    if (serviceResult == KERN_SUCCESS) mach_port_deallocate(mach_task_self(), service);

    void *plugInKit = dlopen("/System/Library/PrivateFrameworks/PlugInKit.framework/PlugInKit",
                            RTLD_LAZY | RTLD_LOCAL);
    Class databaseClass = NSClassFromString(@"PKDatabase");
    SEL databaseURLSelector = sel_registerName("defaultDatabaseURL");
    id databaseURL = databaseClass && [databaseClass respondsToSelector:databaseURLSelector]
        ? ((id (*)(id, SEL))objc_msgSend)(databaseClass, databaseURLSelector) : nil;
    NSString *databasePath = [databaseURL isKindOfClass:NSURL.class] ? [databaseURL path] :
        ([databaseURL isKindOfClass:NSString.class] ? databaseURL : nil);
    struct stat database = {0};
    int databaseStatus = databasePath ? stat(databasePath.UTF8String, &database) : -1;
    logLine("plugin registry: PlugInKit=%d PKDatabase=%d dbURL=%s stat=%d size=%lld",
            plugInKit != NULL, databaseClass != Nil, databasePath.UTF8String ?: "none",
            databaseStatus, databaseStatus ? -1LL : (long long)database.st_size);

    Class workspaceClass = NSClassFromString(@"LSApplicationWorkspace");
    id workspace = [workspaceClass respondsToSelector:@selector(defaultWorkspace)]
        ? [workspaceClass defaultWorkspace] : nil;
    SEL rebuildSelector = sel_registerName("_LSPrivateDatabaseNeedsRebuild");
    if ([workspace respondsToSelector:rebuildSelector])
        logLine("plugin registry: LaunchServices needs rebuild=%d",
                ((BOOL (*)(id, SEL))objc_msgSend)(workspace, rebuildSelector));

    Class proxyClass = NSClassFromString(@"LSApplicationProxy");
    for (NSString *identifier in @[@"com.apple.PaperBoard", @"com.apple.PosterBoard",
                                   @"com.apple.Preferences"]) {
        LSApplicationProxy *proxy = [proxyClass applicationProxyForIdentifier:identifier];
        id plugins = [proxy respondsToSelector:@selector(plugInKitPlugins)] ? proxy.plugInKitPlugins : nil;
        logLine("plugin registry: app=%s present=%d installed=%d placeholder=%d type=%s plugins=%ld",
                identifier.UTF8String, proxy != nil,
                proxy ? (int)proxy.isInstalled : -1, proxy ? (int)proxy.isPlaceholder : -1,
                proxy.applicationType.UTF8String ?: "none",
                [plugins respondsToSelector:@selector(count)] ? (long)[plugins count] : -1L);
    }
    Class pluginClass = NSClassFromString(@"LSPlugInKitProxy");
    for (NSString *identifier in @[legacyProvider, collectionProvider, gradientProvider]) {
        id plugin = [pluginClass pluginKitProxyForIdentifier:identifier];
        logLine("plugin registry: provider=%s pkd-proxy=%d", identifier.UTF8String, plugin != nil);
    }

    void *mobileInstallation = dlopen(
        "/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation",
        RTLD_LAZY | RTLD_LOCAL);
    CFTypeRef metadata = NULL, installed = NULL, frameworks = NULL;
    if (mobileInstallation) {
        typedef CFTypeRef (*CopyMetadata)(CFStringRef, CFErrorRef *);
        typedef CFTypeRef (*EnumerateInstalled)(CFErrorRef *);
        typedef CFTypeRef (*CopyFrameworks)(void);
        typedef Boolean (*MigrationStatus)(void);
        CopyMetadata copyMetadata = (CopyMetadata)dlsym(mobileInstallation,
                                                        "MobileInstallationCopyAppMetadata");
        EnumerateInstalled enumerateInstalled = (EnumerateInstalled)dlsym(
            mobileInstallation, "MobileInstallationEnumerateAllInstalledItemDictionaries");
        CopyFrameworks copyFrameworks = (CopyFrameworks)dlsym(
            mobileInstallation, "MobileInstallationCopyFrameworkInfoForLaunchServices");
        MigrationStatus migrationStatus = (MigrationStatus)dlsym(
            mobileInstallation, "MobileInstallationGetSystemAppMigrationStatus");
        if (copyMetadata) {
            CFErrorRef error = NULL;
            metadata = copyMetadata(CFSTR("com.apple.PaperBoard"), &error);
            logLine("mobile installation: PaperBoard metadata=%d error=%ld",
                    metadata != NULL, error ? (long)CFErrorGetCode(error) : 0L);
            if (error) CFRelease(error);
        }
        if (enumerateInstalled) {
            CFErrorRef error = NULL;
            installed = enumerateInstalled(&error);
            logLine("mobile installation: installed=%d count=%ld error=%ld",
                    installed != NULL,
                    installed && CFGetTypeID(installed) == CFArrayGetTypeID()
                        ? (long)CFArrayGetCount((CFArrayRef)installed) : -1L,
                    error ? (long)CFErrorGetCode(error) : 0L);
            if (error) CFRelease(error);
        }
        if (copyFrameworks) {
            frameworks = copyFrameworks();
            logLine("mobile installation: framework-info=%d count=%ld",
                    frameworks != NULL,
                    frameworks && CFGetTypeID(frameworks) == CFDictionaryGetTypeID()
                        ? (long)CFDictionaryGetCount((CFDictionaryRef)frameworks) : -1L);
        }
        if (migrationStatus)
            logLine("mobile installation: system-app migration=%d", migrationStatus());
    } else {
        logLine("mobile installation: framework unavailable");
    }
    if (frameworks) CFRelease(frameworks);
    if (installed) CFRelease(installed);
    if (metadata) CFRelease(metadata);
}
#endif

#if defined(PEARL_PROBE_POSTER_HOST)
static void rebuildLaunchServicesIfRequested(void)
{
    if (strcmp(getprogname(), "SpringBoard")) return;
    const char *marker = "/private/var/tmp/pearl-ls-rebuild-request";
    if (access(marker, F_OK)) return;
    unlink(marker);
    SEL selector = sel_registerName(
        "_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:");
    Class workspaceClass = NSClassFromString(@"LSApplicationWorkspace");
    BOOL started = NO;
    if ([workspaceClass respondsToSelector:selector]) {
        logLine("ls rebuild: class API starting");
        ((void (*)(id, SEL, BOOL, BOOL, BOOL))objc_msgSend)(
            workspaceClass, selector, YES, YES, YES);
        started = YES;
    } else {
        id workspace = [workspaceClass respondsToSelector:@selector(defaultWorkspace)]
            ? [workspaceClass defaultWorkspace] : nil;
        if ([workspace respondsToSelector:selector]) {
            logLine("ls rebuild: instance API starting");
            ((void (*)(id, SEL, BOOL, BOOL, BOOL))objc_msgSend)(
                workspace, selector, YES, YES, YES);
            started = YES;
        }
    }
    logLine("ls rebuild: finished=%d", started);
}
#endif

static void probeProviderRegistration(void)
{
#if defined(PEARL_PROBE_POSTER_HOST)
    probePluginRegistry();
    rebuildLaunchServicesIfRequested();
#endif
#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
    if (!strcmp(getprogname(), "SpringBoard")) {
        Class workspaceClass = NSClassFromString(@"LSApplicationWorkspace");
        if ([workspaceClass respondsToSelector:@selector(defaultWorkspace)]) {
            LSApplicationWorkspace *workspace = [workspaceClass defaultWorkspace];
            if ([workspace respondsToSelector:@selector(_LSPrivateDatabaseNeedsRebuild)])
                logLine("wallpaper registry: LaunchServices needs rebuild=%d", [workspace _LSPrivateDatabaseNeedsRebuild]);
        }
    }
#endif
    Class pointClass = NSClassFromString(@"LSExtensionPointRecord");
    NSError *pointError = nil;
    LSExtensionPointRecord *point = nil;
    if ([pointClass instancesRespondToSelector:@selector(initWithIdentifier:error:)])
        point = [[pointClass alloc] initWithIdentifier:posterPoint error:&pointError];
    logLine("extension point API=%d present=%d domain=%s code=%ld",
            pointClass != Nil, point != nil, pointError.domain.UTF8String ?: "none",
            (long)pointError.code);

    Class proxyClass = NSClassFromString(@"LSApplicationProxy");
    if ([proxyClass respondsToSelector:@selector(applicationProxyForIdentifier:)]) {
        LSApplicationProxy *control = [proxyClass applicationProxyForIdentifier:@"com.apple.Preferences"];
        LSApplicationProxy *host = [proxyClass applicationProxyForIdentifier:@"com.apple.PaperBoard"];
        id plugins = [host respondsToSelector:@selector(plugInKitPlugins)] ? host.plugInKitPlugins : nil;
        logLine("application records Preferences=%d PaperBoard=%d PaperBoardPlugins=%ld",
                control != nil, host != nil,
                [plugins respondsToSelector:@selector(count)] ? (long)[plugins count] : -1L);
    }

    Class recordClass = NSClassFromString(@"LSApplicationExtensionRecord");
    if (![recordClass instancesRespondToSelector:@selector(initWithBundleIdentifier:error:)]) {
        logLine("provider registry unavailable");
        return;
    }
    for (NSString *identifier in @[collectionProvider, gradientProvider, legacyProvider]) {
        NSError *error = nil;
        LSApplicationExtensionRecord *record = [[recordClass alloc] initWithBundleIdentifier:identifier error:&error];
        logLine("provider %s registered=%d domain=%s code=%ld", identifier.UTF8String,
                record != nil, error.domain.UTF8String ?: "none", (long)error.code);
    }
}

#if defined(PEARL_RESTORE_POSTER_POINT) || defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
@interface LSDServiceClient : NSObject
+ (id)defaultServiceDomainIndirect;
- (void)registerExtensionPoint:(NSString *)identifier platform:(unsigned)platform
                 declaringURL:(NSURL *)url withInfo:(NSDictionary *)info
            completionHandler:(void (^)(BOOL, NSError *))reply;
@end

static LSDServiceClient *posterRegistryClient(void)
{
    Class serviceClass = NSClassFromString(@"_LSDModifyService");
    Class domainClass = NSClassFromString(@"_LSDServiceDomain");
    typedef id (*GetRegistryProxy)(Class, id, BOOL, void (^)(NSError *));
    GetRegistryProxy getProxy = (GetRegistryProxy)dlsym(RTLD_DEFAULT, "_LSDServiceGetXPCProxyForServiceClass");
    id domain = [domainClass respondsToSelector:@selector(defaultServiceDomainIndirect)] ?
        [domainClass defaultServiceDomainIndirect] : nil;
    if (!serviceClass || !domain || !getProxy) {
        logLine("poster repair: registry client service=%d domain=%d factory=%d",
                serviceClass != Nil, domain != nil, getProxy != NULL);
        return nil;
    }
    return getProxy(serviceClass, domain, YES, ^(NSError *failure) {
        logLine("poster repair: register point connection domain=%s code=%ld",
                failure.domain.UTF8String ?: "none", (long)failure.code);
    });
}

static NSDictionary *flattenPosterConfiguration(NSDictionary *descriptor)
{
    NSDictionary *configuration = descriptor[@"EXExtensionPointConfiguration"];
    if (![configuration isKindOfClass:NSDictionary.class]) return nil;
    NSMutableDictionary *normalized = [descriptor mutableCopy];
    [normalized addEntriesFromDictionary:configuration];
    return normalized;
}
#endif

#if defined(PEARL_RESTORE_POSTER_POINT)
static void restoreBuiltinExtensionPoint(NSString *identifier, NSString *frameworkPath)
{
    Class pointClass = NSClassFromString(@"LSExtensionPointRecord");
    if (![pointClass instancesRespondToSelector:@selector(initWithIdentifier:error:)])
        return;
    /* This runs once per SpringBoard launch. Consult LaunchServices rather
     * than an old disk marker: a rebuilt registry can lose the point again. */
    NSError *error = nil;
    LSExtensionPointRecord *point = [[pointClass alloc] initWithIdentifier:identifier error:&error];
    if (!point && error.code == -10814 && [error.domain isEqualToString:NSOSStatusErrorDomain]) {
        NSURL *url = [NSURL fileURLWithPath:frameworkPath isDirectory:YES];
        NSDictionary *plist = [NSDictionary dictionaryWithContentsOfURL:
            [url URLByAppendingPathComponent:@"Info.plist"]];
        NSDictionary *info = plist[@"NSExtensionSDK"][identifier];
        if (![info isKindOfClass:NSDictionary.class] ||
            ![info[@"NSExtension"][@"NSExtensionPointIdentifier"] isEqual:identifier]) {
            logLine("extension point %s: stock descriptor unavailable", identifier.UTF8String);
            return;
        }
        if ([identifier isEqual:posterPoint]) {
            info = flattenPosterConfiguration(info);
            if (!info) return;
        }
        LSDServiceClient *service = posterRegistryClient();
        if (!service) return;
        // Platform 2 is iOS. Pass the original framework descriptor through lsd.
        [service registerExtensionPoint:identifier platform:2 declaringURL:url withInfo:info
            completionHandler:^(BOOL accepted, NSError *failure) {
                logLine("extension point %s: accepted=%d domain=%s code=%ld", identifier.UTF8String,
                        accepted, failure.domain.UTF8String ?: "none", (long)failure.code);
            }];
        error = nil;
        point = [[pointClass alloc] initWithIdentifier:identifier error:&error];
    }
    logLine("extension point %s: readback=%d code=%ld", identifier.UTF8String, point != nil, (long)error.code);
}
#endif

#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
static id posterDescriptorFromRegistry(Class pointClass)
{
    LSExtensionPointRecord *record = [[pointClass alloc] initWithIdentifier:posterPoint error:NULL];
    SEL sdkGetter = sel_registerName("SDKDictionary");
    return [record respondsToSelector:sdkGetter] ? ((id (*)(id, SEL))objc_msgSend)(record, sdkGetter) : nil;
}

static BOOL repairPosterDescriptor(void)
{
    Class pointClass = NSClassFromString(@"LSExtensionPointRecord");
    if (![pointClass instancesRespondToSelector:@selector(initWithIdentifier:error:)]) return NO;
    id sdk = posterDescriptorFromRegistry(pointClass);
    SEL lookup = sel_registerName("_EX_dictionaryForKey:");
    if (sdk && ![sdk respondsToSelector:lookup])
        dlopen("/System/Library/Frameworks/ExtensionFoundation.framework/ExtensionFoundation", RTLD_LAZY | RTLD_LOCAL);
    if (![sdk respondsToSelector:lookup]) {
        logLine("poster descriptor repair: SDK dictionary unavailable");
        return NO;
    }

    NSURL *url = [NSURL fileURLWithPath:@"/System/Library/PrivateFrameworks/PosterKit.framework" isDirectory:YES];
    NSDictionary *plist = [NSDictionary dictionaryWithContentsOfURL:[url URLByAppendingPathComponent:@"Info.plist"]];
    NSDictionary *original = plist[@"NSExtensionSDK"][posterPoint];
    NSDictionary *config = original[@"EXExtensionPointConfiguration"];
    NSDictionary *required = config[@"EXRequiredEntitlements"];
    if (![required isKindOfClass:NSDictionary.class] ||
        required[posterHostEntitlement] != (__bridge id)kCFBooleanTrue ||
        ![original[@"NSExtension"][@"NSExtensionPointIdentifier"] isEqual:posterPoint]) {
        logLine("poster descriptor repair: stock configuration unavailable");
        return NO;
    }

    NSDictionary *flatHost = extensionKitDictionary(sdk, @"EXRequiredHostEntitlements");
    NSDictionary *flatLegacy = extensionKitDictionary(sdk, @"EXRequiredEntitlements");
    if ([(flatHost ?: flatLegacy) isEqualToDictionary:required]) {
        logLine("poster descriptor repair: normalized record already present");
        return YES;
    }
    NSDictionary *nested = extensionKitDictionary(sdk, @"EXExtensionPointConfiguration");
    if (flatHost || flatLegacy || ![nested isEqualToDictionary:config]) {
        logLine("poster descriptor repair: current record differs from stock nested configuration");
        return NO;
    }

    /* EXExtensionPointEnumerator promotes configuration keys to the SDK
     * dictionary before calling the native registry. Keep the stock values. */
    NSDictionary *normalized = flattenPosterConfiguration(original);
    if (!normalized) return NO;
    LSDServiceClient *service = posterRegistryClient();
    if (!service) return NO;
    __block BOOL accepted = NO;
    [service registerExtensionPoint:posterPoint platform:2 declaringURL:url withInfo:normalized
        completionHandler:^(BOOL success, NSError *error) {
            accepted = success;
            logLine("poster descriptor repair: accepted=%d domain=%s code=%ld", success,
                    error.domain.UTF8String ?: "none", (long)error.code);
        }];
    id updated = posterDescriptorFromRegistry(pointClass);
    BOOL verified = [extensionKitDictionary(updated, @"EXRequiredEntitlements") isEqualToDictionary:required];
    logLine("poster descriptor repair: normalized readback=%d", verified);
    return accepted && verified;
}

#endif

static BOOL isPosterIdentifierCollection(id identifiers)
{
    return [identifiers isKindOfClass:NSArray.class] || [identifiers isKindOfClass:NSSet.class] ||
        [identifiers isKindOfClass:NSOrderedSet.class];
}

static void probeGallery(PRSService *service)
{
    if (![service respondsToSelector:@selector(fetchExtensionIdentifiersWithCompletion:)]) {
        logLine("gallery discovery service unavailable");
        return;
    }
    __block PRSService *pending = service;
    __block BOOL replied = NO;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC),
                   dispatch_get_main_queue(), ^{
        if (!replied)
            logLine("gallery identifiers query timed out");
        pending = nil;
    });
    [service fetchExtensionIdentifiersWithCompletion:^(id identifiers, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!pending)
                return;
            replied = YES;
            BOOL known = isPosterIdentifierCollection(identifiers);
            logLine("gallery identifiers class=%s count=%ld domain=%s code=%ld",
                     className(identifiers), known ? (long)[identifiers count] : -1L,
                     error.domain.UTF8String ?: "none", (long)error.code);
            if (!known || ![pending respondsToSelector:
                    @selector(fetchStaticPosterDescriptorsForExtension:completion:)])
                return;
            for (NSString *provider in @[collectionProvider, gradientProvider]) {
                BOOL found = [identifiers containsObject:provider];
                logLine("gallery provider %s discovered=%d", provider.UTF8String, found);
                if (!found)
                    continue;
                [pending fetchStaticPosterDescriptorsForExtension:provider completion:
                    ^(id descriptors, NSError *failure) {
                        logLine("gallery descriptors %s class=%s count=%ld domain=%s code=%ld",
                                provider.UTF8String, className(descriptors),
                                [descriptors respondsToSelector:@selector(count)] ? (long)[descriptors count] : -1L,
                                failure.domain.UTF8String ?: "none", (long)failure.code);
                    }];
            }
        });
    }];
}

static void probeActivePoster(BOOL seedLegacy);

#if defined(PEARL_SEED_LEGACY_POSTER)
static void seedLegacyPosterIfEmpty(PRSService *service)
{
    Class recordClass = NSClassFromString(@"LSApplicationExtensionRecord");
    if (![recordClass instancesRespondToSelector:@selector(initWithBundleIdentifier:error:)] ||
        ![service respondsToSelector:@selector(fetchPosterConfigurations:)] ||
        ![service respondsToSelector:@selector(createPosterConfigurationForProviderIdentifier:posterDescriptorIdentifier:completion:)] ||
        ![service respondsToSelector:@selector(_selectConfigurationAndRefreshSnapshot:completion:)]) {
        logLine("legacy poster: first-time setup API unavailable");
        return;
    }
    NSError *error = nil;
    if (![[recordClass alloc] initWithBundleIdentifier:legacyProvider error:&error]) {
        logLine("legacy poster: provider missing domain=%s code=%ld", error.domain.UTF8String ?: "none",
                (long)error.code);
        return;
    }
    Class managerClass = NSClassFromString(@"PBUIWallpaperConfigurationManager");
    id<PearlWallpaperImageLookup> images = [[managerClass alloc] init];
    if (![images respondsToSelector:@selector(wallpaperMode)] ||
        ![images respondsToSelector:@selector(hasWallpaperImageForVariant:wallpaperMode:)]) {
        logLine("legacy poster: image store unavailable");
        return;
    }
    NSInteger mode = [images wallpaperMode];
    if (![images hasWallpaperImageForVariant:0 wallpaperMode:mode] ||
        ![images hasWallpaperImageForVariant:1 wallpaperMode:mode]) {
        logLine("legacy poster: waiting for stored lock and home images");
        return;
    }

    __block PRSService *pending = service;
    __block NSString *stage = @"configuration list";
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!pending)
            return;
        pending = nil;
        logLine("legacy poster: %s timed out", stage.UTF8String);
        probeActivePoster(NO);
    });
    [service fetchPosterConfigurations:^(NSArray *configurations, NSError *failure) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!pending || ![stage isEqualToString:@"configuration list"])
                return;
            BOOL known = [configurations isKindOfClass:NSArray.class];
            logLine("legacy poster: saved configurations=%ld domain=%s code=%ld",
                    known ? (long)configurations.count : -1L,
                    failure.domain.UTF8String ?: "none", (long)failure.code);
            if (!known || failure || configurations.count) {
                pending = nil;
                return;
            }
            stage = @"create";
            logLine("legacy poster: create requested");
            /* The 20H392 convenience method forwards the earlier list error
             * when creation fails. Ask for the same descriptor directly. */
            @try {
                [pending createPosterConfigurationForProviderIdentifier:legacyProvider
                    posterDescriptorIdentifier:@"LegacyPoster"
                    completion:^(PRSPosterConfiguration *configuration, NSError *createError) {
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (!pending || ![stage isEqualToString:@"create"])
                                return;
                            logLine("legacy poster: created=%d domain=%s code=%ld detail=%.240s",
                                    configuration != nil, createError.domain.UTF8String ?: "none",
                                    (long)createError.code, createError.localizedDescription.UTF8String ?: "none");
                            if (!configuration || createError) {
                                pending = nil;
#if defined(PEARL_RETRY_POSTER_DISCOVERY)
                                if (createError.code == -2220 && [createError.domain isEqualToString:
                                        @"com.apple.PosterBoard.PBFPosterExtensionDataStoreErrorDomain"]) {
                                    static dispatch_once_t retry;
                                    dispatch_once(&retry, ^{
                                        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC),
                                                       dispatch_get_main_queue(), ^{ probeActivePoster(YES); });
                                    });
                                }
#endif
                                return;
                            }
                            stage = @"select/snapshot";
                            @try {
                                [pending _selectConfigurationAndRefreshSnapshot:configuration
                                    completion:^(id snapshot, NSError *selectError) {
                                        dispatch_async(dispatch_get_main_queue(), ^{
                                            if (!pending)
                                                return;
                                            pending = nil;
                                            logLine("legacy poster: snapshot=%d domain=%s code=%ld detail=%.240s",
                                                    snapshot != nil, selectError.domain.UTF8String ?: "none",
                                                    (long)selectError.code, selectError.localizedDescription.UTF8String ?: "none");
                                            // A missing snapshot does not rule out selection.
                                            probeActivePoster(NO);
                                        });
                                    }];
                            } @catch (NSException *exception) {
                                pending = nil;
                                logLine("legacy poster: select exception=%s", exception.reason.UTF8String ?: "(null)");
                                probeActivePoster(NO);
                            }
                        });
                    }];
            } @catch (NSException *exception) {
                pending = nil;
                logLine("legacy poster: create exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
    }];
}
#endif

static void probeAssociatedHomePoster(PRSService *service, PRSPosterConfiguration *lock)
{
    logLine("active lock poster: provider=%s", lock.providerBundleIdentifier.UTF8String ?: "unknown");
    if (!lock.serverUUID || ![service respondsToSelector:
            @selector(fetchAssociatedHomeScreenPosterConfigurationUUID:completion:)])
        return;

    __block PRSService *pending = service;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (pending) logLine("active lock poster: associated home query timed out");
        pending = nil;
    });
    [service fetchAssociatedHomeScreenPosterConfigurationUUID:lock.serverUUID
        completion:^(NSUUID *homeUUID, NSError *failure) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!pending) return;
                pending = nil;
                logLine("active lock poster: associated home=%d domain=%s code=%ld", homeUUID != nil,
                        failure.domain.UTF8String ?: "none", (long)failure.code);
            });
        }];
}

static void probeActivePosterWithService(PRSService *service, __unused BOOL seedLegacy)
{
    probeGallery(service);
    /* Keep the connection alive through the bounded asynchronous probe. */
    __block PRSService *pendingService = service;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC),
                   dispatch_get_main_queue(), ^{
        if (pendingService)
            logLine("active poster query timed out");
        pendingService = nil;
    });
    logLine("active poster query sent");
    [service fetchActivePosterConfiguration:^(PRSActivePosterConfiguration *active, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!pendingService)
                return;
            BOOL lock = active.lockScreenPosterConfiguration != nil;
            BOOL home = active.homeScreenPosterConfiguration != nil;
            logLine("active poster reply lock=%d home=%d domain=%s code=%ld detail=%.240s", lock, home,
                    error.domain.UTF8String ?: "none", (long)error.code,
                    error.localizedDescription.UTF8String ?: "none");
            if (lock && !home)
                probeAssociatedHomePoster(pendingService, active.lockScreenPosterConfiguration);
#if defined(PEARL_SEED_LEGACY_POSTER)
            if (seedLegacy && !lock && !home && error.code == 1 &&
                [error.domain isEqualToString:@"com.apple.PosterBoard.generalErrorDomain"] &&
                [error.localizedDescription containsString:@"Switcher configuration yielded no home or lock screen poster paths"]) {
                @try {
                    seedLegacyPosterIfEmpty(pendingService);
                } @catch (NSException *exception) {
                    logLine("legacy poster: preparation exception=%s", exception.reason.UTF8String ?: "(null)");
                }
            }
#endif
            pendingService = nil;
        });
    }];
}

#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
/* Fetching the active poster can create the switcher configuration before
 * PosterBoard's first extension update. Wait for native discovery so that
 * the first-time setup in that update sees the expected empty state. */
static void waitForLegacyPosterProvider(PRSService *service, BOOL seedLegacy, unsigned attempt)
{
    if (![service respondsToSelector:@selector(fetchExtensionIdentifiersWithCompletion:)]) {
        logLine("legacy poster: discovery API unavailable; skipped active poster query");
        return;
    }

    __block PRSService *pending = service;
    __block BOOL found = NO;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 6 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (pending)
            logLine("legacy poster: service discovery attempt=%u timed out", attempt);
        pending = nil;
        if (found) return;
        if (attempt < 8)
            waitForLegacyPosterProvider(service, seedLegacy, attempt + 1);
        else
            logLine("legacy poster: discovery not ready; skipped active poster query");
    });
    [service fetchExtensionIdentifiersWithCompletion:^(id identifiers, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            PRSService *replied = pending;
            if (!replied) return;
            pending = nil;
            BOOL known = isPosterIdentifierCollection(identifiers);
            found = !error && known && [identifiers containsObject:legacyProvider];
            logLine("legacy poster: service discovery=%d attempt=%u count=%ld domain=%s code=%ld", found,
                    attempt, known ? (long)[identifiers count] : -1L, error.domain.UTF8String ?: "none",
                    (long)error.code);
            if (found)
                probeActivePosterWithService(replied, seedLegacy);
        });
    }];
}
#endif

static void probeActivePoster(BOOL seedLegacy)
{
    /* PosterBoard cannot make the active configuration request. */
    if (strcmp(getprogname(), "SpringBoard")) {
        logLine("active poster query skipped outside SpringBoard");
        return;
    }
    Class serviceClass = NSClassFromString(@"PRSService");
    if (![serviceClass instancesRespondToSelector:@selector(fetchActivePosterConfiguration:)]) {
        logLine("active poster service unavailable");
        return;
    }
    PRSService *service = [[serviceClass alloc] init];
    if (!service) {
        logLine("active poster service initialization failed");
        return;
    }
#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
    dispatch_async(dispatch_get_main_queue(), ^{ waitForLegacyPosterProvider(service, seedLegacy, 1); });
#else
    probeActivePosterWithService(service, seedLegacy);
#endif
}

__attribute__((constructor)) static void startProbe(void)
{
    const char *name = getprogname();
    if (!name)
        return;
    if (strcmp(name, "PosterBoard") && strcmp(name, "SpringBoard"))
        return;
    logLine("poster gallery probe loaded pid=%d", getpid());
#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
    if (!strcmp(name, "SpringBoard"))
        installWallpaperSnapshotRepair();
    else {
        installWallpaperMigrationRepair();
        installWallpaperPreviewDeadline();
    }
#endif
#if defined(PEARL_RETRY_POSTER_DISCOVERY)
    if (!strcmp(name, "PosterBoard"))
        installPosterDiscoveryRetry();
#endif
#if defined(PEARL_PROBE_POSTER_HOST)
    if (!strcmp(name, "PosterBoard"))
        installPosterHostProbe();
#endif
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC),
                   dispatch_get_main_queue(), ^{
        @try {
            if (!strcmp(name, "SpringBoard"))
                probeScreenGeometry();
#if defined(PEARL_LEGACY_HOME_WALLPAPER)
            wallpaperAnyScreenClass();
#endif
            Class managerClass = NSClassFromString(@"PBUIWallpaperConfigurationManager");
            dumpConfiguration([[managerClass alloc] init], "legacy store");
        } @catch (NSException *exception) {
            logLine("legacy store exception=%s", exception.reason.UTF8String ?: "(null)");
        }
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            @try {
#if defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
                const BOOL allowLegacySeed = !strcmp(name, "SpringBoard") && repairPosterDescriptor();
#else
                const BOOL allowLegacySeed = YES;
#endif
#if defined(PEARL_RESTORE_POSTER_POINT)
                if (!strcmp(name, "SpringBoard")) {
                    restoreBuiltinExtensionPoint(posterPoint,
                        @"/System/Library/PrivateFrameworks/PosterKit.framework");
                    restoreBuiltinExtensionPoint(@"com.apple.widgetkit-extension",
                        @"/System/Library/Frameworks/WidgetKit.framework");
                }
#endif
                probeProviderRegistration();
#if !defined(PEARL_REPAIR_POSTER_DESCRIPTOR)
                probeActivePoster(NO);
#endif
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                               dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                    @try {
#if defined(PEARL_RESTORE_POSTER_POINT)
                        if (!strcmp(name, "SpringBoard"))
                            refreshExtensionHosts();
#endif
                        probeProviderRegistration();
                        probeActivePoster(allowLegacySeed);
                    } @catch (NSException *exception) {
                        logLine("poster probe exception=%s",
                                exception.reason.UTF8String ?: "(null)");
                    }
                });
#if defined(PEARL_PROBE_POSTER_FILESYSTEM)
                if (!strcmp(name, "SpringBoard"))
                    probeRegistrationFilesystem();
#endif
#if defined(PEARL_PROBE_WALLPAPER_REBUILD)
                if (!strcmp(name, "SpringBoard")) {
                    probeWallpaperRebuild();
                    scheduleWallpaperRebuildChecks(0);
                }
#endif
            } @catch (NSException *exception) {
                logLine("poster provider exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
    });
#if defined(PEARL_LEGACY_HOME_WALLPAPER)
    if (!strcmp(name, "SpringBoard")) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try {
                installLegacyHomeWallpaper();
            } @catch (NSException *exception) {
                logLine("legacy home exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 18 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try {
                dumpLiveWallpaperState();
            } @catch (NSException *exception) {
                logLine("live state exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 22 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try {
                installImageFallback();
            } @catch (NSException *exception) {
                logLine("fallback exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
    }
#endif
#if defined(PEARL_SILEO_PROBE)
    if (!strcmp(name, "SpringBoard"))
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 26 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try {
                runSileoExecProbe();
            } @catch (NSException *exception) {
                logLine("sileo exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
    if (!strcmp(name, "SpringBoard"))
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 32 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try {
                runSileoRegisterProbe();
            } @catch (NSException *exception) {
                logLine("sileo uicache exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
    if (!strcmp(name, "SpringBoard"))
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try {
                runSileoLaunchProbe();
            } @catch (NSException *exception) {
                logLine("sileo launch exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
    if (!strcmp(name, "SpringBoard"))
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 44 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            @try {
                runSileoDiagProbe();
            } @catch (NSException *exception) {
                logLine("sileo diag exception=%s", exception.reason.UTF8String ?: "(null)");
            }
        });
#endif
}
