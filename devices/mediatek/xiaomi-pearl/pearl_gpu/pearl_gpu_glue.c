/* Pearl adaptations for the xaga GPU import.
 *
 * loader_log_line() lives in xaga's loader, which is not part of this kernel.
 * pearl_gpueb_probe() is already provided by devices/mediatek/xiaomi-pearl/
 * xnu_gpueb.c, so it is deliberately not defined here.
 * MiniIOMobileFramebufferShow() is the scanout hook of the xaga framebuffer,
 * which is not compiled yet, so it reports once and draws nothing. */
#include <sys/systm.h>
#include <stdint.h>
#include <stdbool.h>

void loader_log_line(const char *line)
{
    if (line) printf("%s", line);
}

void MiniIOMobileFramebufferShow(const uint8_t *pixels, uint32_t width,
                                 uint32_t height, uint32_t rowBytes)
{
    static int once;
    (void)pixels;
    if (!once) {
        once = 1;
        printf("pearl-gpu: MiniIOMobileFramebufferShow %ux%u rowBytes=%u (scanout not wired)\n",
               width, height, rowBytes);
    }
}

/* MiniIOSurfaceDrawn() lives in xaga's RedwoodGPU.cpp, which was not published.
 * Pearl's submission state is in pearl.mali610.c; until that wait is wired the
 * surface is reported as free, which only affects presentation flushing. */
struct MiniIOSurface;
bool MiniIOSurfaceDrawn(struct MiniIOSurface *surface, uint64_t milliseconds)
{
    (void)surface;
    (void)milliseconds;
    return true;
}
