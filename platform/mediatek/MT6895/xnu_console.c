#include <lk/xnu_console.h>
#include <lk/pearl_display_probe.h>
#include <lk/pearl_audio_probe.h>

/* pearl inherits the scan-out buffer that LK already configured: the panel
 * keeps scanning it, so no OVL/RDMA/DSI programming is performed here. These
 * hooks only validate and acknowledge the handoff. A real display takeover
 * (panel power, OVL commit) belongs to the eventual MT6895 DRM port.
 */

int yukino_display_prepare(yukino_console_mapper map)
{
    (void)map;
    return 0;
}

int yukino_display_activate(const struct lk_framebuffer *fb)
{
    if (!fb || !fb->base || !fb->size || !fb->width || !fb->height || !fb->stride) return -1;
    return 0;
}

int yukino_display_present(void)
{
    pearl_display_probe_present();
    pearl_audio_probe_present();
    return 0;
}
