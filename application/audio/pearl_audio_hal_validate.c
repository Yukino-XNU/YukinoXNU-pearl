/* SPDX-License-Identifier: MIT */
/* Pure PearlAudio.driver bundle check; no kernel headers so the host test
 * (build/tests/pearl_audio_hal_test.c) compiles this exact file. */
#include <lk/pearl_audio_hal.h>

static int same(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

int pearl_audio_hal_validate(const struct pearl_audio_hal_file *files,
                             unsigned count)
{
    /* The executable first, Info.plist last: until the plist exists the
     * directory is not a loadable bundle, so a partial install is inert. */
    static const struct {
        const char *name;
        unsigned mode;
    } expect[] = {{"PearlAudio", 0755U}, {"Info.plist", 0644U}};

    if (!files || count != sizeof(expect) / sizeof(expect[0]))
        return -1;
    for (unsigned i = 0; i < count; i++) {
        const struct pearl_audio_hal_file *f = &files[i];
        if (!same(f->name, expect[i].name) || f->mode != expect[i].mode ||
            !f->data || !f->bytes || f->bytes > PEARL_AUDIO_HAL_MAX_BYTES)
            return -(int)(i + 2);
    }
    /* Mach-O 64 executable and a binary or XML plist. */
    if (files[0].bytes < 4 || files[0].data[0] != 0xcf || files[0].data[1] != 0xfa ||
        files[0].data[2] != 0xed || files[0].data[3] != 0xfe)
        return -4;
    if (files[1].bytes < 6 ||
        !((files[1].data[0] == 'b' && files[1].data[1] == 'p' && files[1].data[2] == 'l') ||
          (files[1].data[0] == '<' && files[1].data[1] == '?' && files[1].data[2] == 'x')))
        return -5;
    return 0;
}
