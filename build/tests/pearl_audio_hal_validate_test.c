/* SPDX-License-Identifier: MIT */
/* Host test: application/audio/pearl_audio_hal_validate.c, plus the
 * generated bundle when BUNDLE is defined (out/pearl/audio-hal). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <lk/pearl_audio_hal.h>

static const unsigned char macho[] = {0xcf, 0xfa, 0xed, 0xfe, 0x0c, 0, 0, 1};
static const unsigned char bplist[] = "bplist00xx";
static const unsigned char xml[] = "<?xml version";

int main(void)
{
    struct pearl_audio_hal_file ok[2] = {
        {"PearlAudio", macho, sizeof(macho), 0755},
        {"Info.plist", bplist, sizeof(bplist) - 1, 0644},
    }, f[2];

    assert(pearl_audio_hal_validate(ok, 2) == 0);
    assert(pearl_audio_hal_validate(NULL, 2) == -1);
    assert(pearl_audio_hal_validate(ok, 1) == -1);
    assert(pearl_audio_hal_validate(ok, 3) == -1);

    memcpy(f, ok, sizeof(f)); f[1].data = xml; f[1].bytes = sizeof(xml) - 1;
    assert(pearl_audio_hal_validate(f, 2) == 0);
    /* Order matters: executable first, plist last. */
    f[0] = ok[1]; f[1] = ok[0];
    assert(pearl_audio_hal_validate(f, 2) != 0);
    memcpy(f, ok, sizeof(f)); f[0].name = "../PearlAudio";
    assert(pearl_audio_hal_validate(f, 2) == -2);
    memcpy(f, ok, sizeof(f)); f[0].name = NULL;
    assert(pearl_audio_hal_validate(f, 2) == -2);
    memcpy(f, ok, sizeof(f)); f[0].mode = 04755;
    assert(pearl_audio_hal_validate(f, 2) == -2);
    memcpy(f, ok, sizeof(f)); f[1].mode = 0666;
    assert(pearl_audio_hal_validate(f, 2) == -3);
    memcpy(f, ok, sizeof(f)); f[0].bytes = 0;
    assert(pearl_audio_hal_validate(f, 2) == -2);
    memcpy(f, ok, sizeof(f)); f[0].bytes = PEARL_AUDIO_HAL_MAX_BYTES + 1;
    assert(pearl_audio_hal_validate(f, 2) == -2);
    memcpy(f, ok, sizeof(f)); f[0].data = bplist;
    assert(pearl_audio_hal_validate(f, 2) == -4);
    memcpy(f, ok, sizeof(f)); f[1].data = macho;
    assert(pearl_audio_hal_validate(f, 2) == -5);

#ifdef BUNDLE
    const struct pearl_audio_hal_file *b = NULL;
    unsigned n = pearl_audio_hal_bundle(&b);
    assert(n == 2 && pearl_audio_hal_validate(b, n) == 0);
    printf("bundle %s=%u %s=%u\n", b[0].name, b[0].bytes, b[1].name, b[1].bytes);
#endif
    puts("pearl_audio_hal_validate_test: ok");
    return 0;
}
