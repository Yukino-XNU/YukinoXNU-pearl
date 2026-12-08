/* SPDX-License-Identifier: MIT */
#pragma once
#define PEARL_SCREEN_WIDTH 1440U
#define PEARL_SCREEN_HEIGHT 3200U
#define PEARL_SCREEN_BYTES (PEARL_SCREEN_WIDTH * PEARL_SCREEN_HEIGHT * 3U)
#define PEARL_SCREEN_WIRE_BYTES (PEARL_SCREEN_BYTES + PEARL_SCREEN_BYTES / 1000U + 64U)
#define PEARL_SCREEN_BLOCK_BYTES 4096U
/* Only the private panel scanout is sampled. Output is lossless RGB888.
 * A concurrent scanout copy returns busy; no framebuffer lock is acquired. */
#ifdef __cplusplus
extern "C" {
#endif
int pearl_screen_capture(unsigned char *,unsigned,unsigned *,unsigned *,unsigned *);
/* Diagnostic copy of one retained BGRA compositor input at its native size.
 * Serialized with presentation; unsupported or unfinished inputs return busy.
 * This capture can delay presentation and is not a frame-pacing measurement. */
int pearl_screen_capture_input(unsigned char *,unsigned,unsigned *,unsigned *,unsigned *,unsigned);
#ifdef __cplusplus
}
#endif
