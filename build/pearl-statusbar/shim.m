/* A visual offset for the SpringBoard battery item, independent of its layout. */
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <lk/mali_uapi.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <syslog.h>
#include "policy.h"
#include "hook.h"

static struct pearl_statusbar_hook battery_hook;
static struct pearl_statusbar_hook time_hook;
static atomic_bool probe_queued;
static atomic_bool battery_hook_installed;
static atomic_bool time_hook_installed;
static bool reported_battery_missing;
static bool reported_time_missing;
static bool reported_layout;
static bool reported_time_layout;

static NSString *const offset_key = @PEARL_STATUSBAR_ANIMATION_KEY;

static void
statusbar_log(const char *format, ...)
{
    struct mali_log_in record = {};
    va_list args;
    va_start(args, format);
    vsnprintf(record.text, sizeof(record.text), format, args);
    va_end(args);
    syslog(LOG_NOTICE, "%s", record.text);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MaliService"));
        if (!service)
            return;
        io_connect_t connection = IO_OBJECT_NULL;
        kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection);
        IOObjectRelease(service);
        if (result == KERN_SUCCESS) {
            IOConnectCallStructMethod(connection, MALI_LOG, &record, sizeof(record), NULL, NULL);
            IOServiceClose(connection);
        }
    });
}

static void
pearl_battery_layout(id object, SEL selector)
{
    ((void (*)(id, SEL))battery_hook.original)(object, selector);
    if (![NSThread isMainThread])
        return;
    UIView *view = object;
    CALayer *layer = view.layer;
    UIScreen *screen = view.window.screen ?: UIScreen.mainScreen;
    CGRect screen_bounds = screen.coordinateSpace.bounds;
    double logical_right = NAN;
    if (view.window && fabs(CGRectGetWidth(screen_bounds) * screen.scale - PEARL_STATUSBAR_RASTER_WIDTH) < 0.5 &&
        fabs(CGRectGetHeight(screen_bounds) * screen.scale - PEARL_STATUSBAR_RASTER_HEIGHT) < 0.5) {
        CGRect frame = [view convertRect:view.bounds toCoordinateSpace:screen.coordinateSpace];
        if (!CGRectIsEmpty(frame) && CGRectGetMaxX(frame) <= CGRectGetMaxX(screen_bounds) + CGRectGetWidth(frame))
            logical_right = CGRectGetMaxX(screen_bounds) - CGRectGetMaxX(frame);
    }
    CAAnimation *existing = [layer animationForKey:offset_key];
    bool valid_hold = false;
    double held_translation = 0.0;
    if ([existing isKindOfClass:CABasicAnimation.class]) {
        CABasicAnimation *hold = (CABasicAnimation *)existing;
        valid_hold = [hold.keyPath isEqualToString:@"transform.translation.x"] &&
            [hold.fromValue isKindOfClass:NSNumber.class] &&
            [hold.toValue isKindOfClass:NSNumber.class] &&
            [hold.fromValue doubleValue] == [hold.toValue doubleValue] &&
            hold.additive && !hold.cumulative && hold.speed == 0.0f &&
            hold.duration == 1.0 && hold.timeOffset == 0.0 &&
            hold.repeatCount == 0.0f && hold.repeatDuration == 0.0 &&
            !hold.removedOnCompletion && [hold.fillMode isEqualToString:kCAFillModeBoth];
        held_translation = valid_hold ? [hold.fromValue doubleValue] : 0.0;
    }
    struct pearl_statusbar_plan plan =
        pearl_statusbar_plan(screen.scale, logical_right, valid_hold, held_translation);
    if (view.window && !reported_layout) {
        reported_layout = true;
        statusbar_log("PearlStatusBar: layout right-points=%.2f scale=%.2f offset-points=%.2f",
            logical_right, screen.scale, plan.translation);
        __weak CALayer *observed = layer;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            CALayer *model = observed;
            CALayer *presentation = model.presentationLayer;
            if (presentation)
                statusbar_log("PearlStatusBar: presentation offset-points=%.2f",
                    presentation.transform.m41 - model.transform.m41);
        });
    }
    if (plan.action != PEARL_STATUSBAR_UPDATE)
        return;

    /* A paused additive animation leaves model frame/center/transform and all
     * UIKit animation keys untouched. The single key cannot accumulate offsets.
     * Zero speed with equal endpoints holds a constant without a running loop. */
    CABasicAnimation *hold = [CABasicAnimation animationWithKeyPath:@"transform.translation.x"];
    hold.fromValue = @(plan.translation);
    hold.toValue = @(plan.translation);
    hold.additive = YES;
    hold.cumulative = NO;
    hold.duration = 1.0;
    hold.speed = 0.0f;
    hold.timeOffset = 0.0;
    hold.repeatCount = 0.0f;
    hold.repeatDuration = 0.0;
    hold.fillMode = kCAFillModeBoth;
    hold.removedOnCompletion = NO;
    [layer addAnimation:hold forKey:offset_key];
}

/* The 1125x2562 canvas is presented on the 1080x2460 panel with a 0.96
 * downscale.  The clock's glyphs are the smallest status-bar text; when they
 * are rasterized at the 3.0 screen scale the kernel's nearest-neighbour row
 * mapping drops every 24th pixel and the clock turns into a comb.  A backing
 * store at 3 / 0.96 = 3.125 raster pixels per point maps back onto the panel's
 * 3x grid after that downscale.  It also gives the view a new texture, which
 * replaces a texture that an earlier producer handed over half-written. */
static void
pearl_time_layout(id object, SEL selector)
{
    ((void (*)(id, SEL))time_hook.original)(object, selector);
    if (![NSThread isMainThread])
        return;
    UIView *view = object;
    UIView *label = nil;
    @try {
        id candidate = [view valueForKey:@"timeLabel"];
        if ([candidate isKindOfClass:[UILabel class]])
            label = candidate;
    } @catch (NSException *error) {
        (void)error;
    }
    if (!label) {
        for (UIView *subview in view.subviews) {
            if ([subview isKindOfClass:[UILabel class]]) {
                label = subview;
                break;
            }
        }
    }
    if (!label)
        return;
    const CGFloat scale = PEARL_STATUSBAR_TIME_CONTENTS_SCALE;
    if (view.layer.contentsScale != scale)
        view.layer.contentsScale = scale;
    if (label.layer.contentsScale != scale)
        label.layer.contentsScale = scale;
    if (label.contentScaleFactor != scale)
        label.contentScaleFactor = scale;
    if (!reported_time_layout) {
        reported_time_layout = true;
        statusbar_log("PearlStatusBar: time label contentsScale=%.3f bounds=%.1fx%.1f",
            scale, CGRectGetWidth(label.bounds), CGRectGetHeight(label.bounds));
    }
}

static bool
is_view_class(Class target)
{
    Class base = objc_lookUpClass("UIView");
    for (Class current = target; current; current = class_getSuperclass(current))
        if (current == base)
            return true;
    return false;
}

static void
try_install(void *context)
{
    (void)context;
    atomic_store_explicit(&probe_queued, false, memory_order_release);
    bool battery = atomic_load_explicit(&battery_hook_installed, memory_order_acquire);
    bool time = atomic_load_explicit(&time_hook_installed, memory_order_acquire);
    if (battery && time)
        return;
    SEL selector = sel_registerName("layoutSubviews");
    if (!battery) {
        const char *names[] = {"_UIStatusBarBatteryItemView", "UIStatusBarBatteryItemView"};
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            Class target = objc_lookUpClass(names[i]);
            if (is_view_class(target) && pearl_statusbar_install_hook(
                    &battery_hook, target, selector, (IMP)pearl_battery_layout)) {
                atomic_store_explicit(&battery_hook_installed, true, memory_order_release);
                statusbar_log("PearlStatusBar: hooked %s; panel right inset minimum %.0f pixels",
                    names[i], PEARL_STATUSBAR_MIN_RIGHT_PIXELS);
                break;
            }
        }
    }
    if (!time) {
        const char *names[] = {"_UIStatusBarTimeItemView", "UIStatusBarTimeItemView"};
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            Class target = objc_lookUpClass(names[i]);
            if (is_view_class(target) && pearl_statusbar_install_hook(
                    &time_hook, target, selector, (IMP)pearl_time_layout)) {
                atomic_store_explicit(&time_hook_installed, true, memory_order_release);
                statusbar_log("PearlStatusBar: hooked %s for the %.3f raster scale",
                    names[i], PEARL_STATUSBAR_TIME_CONTENTS_SCALE);
                break;
            }
        }
    }
    if (!atomic_load_explicit(&battery_hook_installed, memory_order_acquire) &&
        !reported_battery_missing) {
        reported_battery_missing = true;
        statusbar_log("PearlStatusBar: battery class unavailable; waiting for a UIKit image");
    }
    if (!atomic_load_explicit(&time_hook_installed, memory_order_acquire) &&
        !reported_time_missing) {
        reported_time_missing = true;
        statusbar_log("PearlStatusBar: time class unavailable; waiting for a UIKit image");
    }
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
    (void)header;
    (void)slide;
    if (atomic_load_explicit(&battery_hook_installed, memory_order_acquire) &&
        atomic_load_explicit(&time_hook_installed, memory_order_acquire))
        return;
    bool expected = false;
    if (atomic_compare_exchange_strong_explicit(&probe_queued, &expected, true,
            memory_order_acq_rel, memory_order_relaxed))
        dispatch_async_f(dispatch_get_main_queue(), NULL, try_install);
}

__attribute__((constructor)) static void
pearl_statusbar_init(void)
{
    /* Even an inherited launch environment cannot change another executable. */
    const char *program = getprogname();
    if (!program || strcmp(program, "SpringBoard"))
        return;
    statusbar_log("PearlStatusBar: loaded in SpringBoard");
    _dyld_register_func_for_add_image(image_added);
}
