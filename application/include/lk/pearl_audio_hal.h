/* SPDX-License-Identifier: MIT */
/*
 * PearlAudio.driver installation (application/audio/pearl_audio_install.c).
 *
 * build/pearl-audio/build.py compiles the AudioServerPlugIn and generates
 * out/pearl/audio-hal/pearl_audio_bundle.c with its two files. After the root
 * is mounted read-write, pearl_audio_devfs_init() (audio-probe=2 or 3) calls
 * pearl_audio_hal_install(), which creates
 *   /System/Library/Audio/Plug-Ins/HAL/PearlAudio.driver/{Info.plist,PearlAudio}
 * Files that already match are left alone; a differing file in this
 * Pearl-owned directory is removed and created fresh (a new vnode, so no
 * stale code-signature cache survives).
 */
#pragma once

#define PEARL_AUDIO_HAL_DIR "/System/Library/Audio/Plug-Ins/HAL"
#define PEARL_AUDIO_HAL_BUNDLE "PearlAudio.driver"
#define PEARL_AUDIO_HAL_MAX_BYTES (1024U * 1024U)

/* Apple's VirtualAudio plug-in: audio-va=1 moves it from OFF to ON, any
 * other value moves it back (pearl_audio_install.c). */
#define PEARL_AUDIO_VA_ON_DIR "/Library/Audio/Plug-Ins/HAL"
#define PEARL_AUDIO_VA_OFF_DIR "/Library/Audio/Plug-Ins/HAL.disabled"
#define PEARL_AUDIO_VA_BUNDLE "VirtualAudio.plugin"

struct pearl_audio_hal_file {
    const char *name; /* "Info.plist" or "PearlAudio" */
    const unsigned char *data;
    unsigned bytes, mode;
};

/* Generated; a weak empty default keeps normal builds linking. */
unsigned pearl_audio_hal_bundle(const struct pearl_audio_hal_file **files);
/* Pure check, host-tested: exactly the two known names, modes 0644/0755,
 * non-empty and at most PEARL_AUDIO_HAL_MAX_BYTES each. 0 when valid. */
int pearl_audio_hal_validate(const struct pearl_audio_hal_file *files,
                             unsigned count);
void pearl_audio_hal_install(void);
