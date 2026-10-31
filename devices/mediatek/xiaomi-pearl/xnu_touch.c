#include <lk/xnu_touch.h>
#include <lk/xnu_buttons.h>

/* pearl's panel is driven by an NVT NT36672E touch controller (live FDT
 * novatek node) and its keys come from KPD/MT6363. Neither transport is
 * ported into the native XNU image yet, so these hooks report "nothing
 * available" instead of inventing input. Replace each one as the real
 * controller is verified on hardware.
 */

int yukino_touch_open(void (*delay_ms)(unsigned))
{
    (void)delay_ms;
    return -1;
}

int yukino_touch_poll(struct lk_touch_frame *frame)
{
    (void)frame;
    return 0;
}

void yukino_touch_bounds(lk_u32 *width, lk_u32 *height)
{
    if (width) *width = 0;
    if (height) *height = 0;
}

void yukino_touch_diagnostics(struct lk_touch_diagnostics *out)
{
    if (out) *out = (struct lk_touch_diagnostics){0};
}

int yukino_buttons_open(void)
{
    return -1;
}

int yukino_buttons_sample(unsigned *pressed)
{
    if (pressed) *pressed = 0;
    return -1;
}
