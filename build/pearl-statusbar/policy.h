#ifndef PEARL_STATUSBAR_POLICY_H
#define PEARL_STATUSBAR_POLICY_H

#include <math.h>
#include <stdbool.h>

#define PEARL_STATUSBAR_PIXELS 12.0
#define PEARL_STATUSBAR_MIN_RIGHT_PIXELS 51.0
#define PEARL_STATUSBAR_RASTER_WIDTH 1125.0
#define PEARL_STATUSBAR_RASTER_HEIGHT 2436.0
#define PEARL_STATUSBAR_VIEWPORT_WIDTH 1137.0
#define PEARL_STATUSBAR_RIGHT_CROP 29.0
/* The panel shows the 1125-pixel canvas at 1080 pixels, a 0.96 downscale.
 * A clock backing store at 3 / 0.96 raster pixels per point lands on the
 * panel's 3x grid after that scale. */
#define PEARL_STATUSBAR_TIME_CONTENTS_SCALE 3.125
#define PEARL_STATUSBAR_ANIMATION_KEY "org.pearl.statusbar.battery.offset.v1"

enum pearl_statusbar_action {
    PEARL_STATUSBAR_SKIP,
    PEARL_STATUSBAR_KEEP,
    PEARL_STATUSBAR_UPDATE
};

struct pearl_statusbar_plan {
    enum pearl_statusbar_action action;
    double translation;
};

/* The framebuffer consumes raster pixels; UIKit geometry uses points. */
static inline struct pearl_statusbar_plan
pearl_statusbar_plan(double scale, double logical_right, bool valid_hold,
                     double held_translation)
{
    if (!isfinite(scale) || scale <= 0.0)
        return (struct pearl_statusbar_plan){PEARL_STATUSBAR_SKIP, 0.0};
    double pixels = PEARL_STATUSBAR_PIXELS;
    if (isfinite(logical_right)) {
        const double panel_scale = PEARL_STATUSBAR_VIEWPORT_WIDTH / PEARL_STATUSBAR_RASTER_WIDTH;
        const double right = logical_right * scale * panel_scale - PEARL_STATUSBAR_RIGHT_CROP;
        const double required = (PEARL_STATUSBAR_MIN_RIGHT_PIXELS - right) / panel_scale;
        if (required > pixels)
            pixels = required;
    }
    double translation = -pixels / scale;
    if (!isfinite(translation))
        return (struct pearl_statusbar_plan){PEARL_STATUSBAR_SKIP, 0.0};
    enum pearl_statusbar_action action = valid_hold && held_translation == translation
        ? PEARL_STATUSBAR_KEEP : PEARL_STATUSBAR_UPDATE;
    return (struct pearl_statusbar_plan){action, translation};
}

#endif
