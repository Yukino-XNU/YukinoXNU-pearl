/* SPDX-License-Identifier: MIT */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
int pearl_csf_firmware(const unsigned char **, unsigned *);
struct pearl_csf_plan;
int pearl_csf_native_plan(struct pearl_csf_plan *);
/* 1: persistent service owns power; 0: untouched skip; -1: retain DMA/power. */
int pearl_native_start(int (*powered)(void *), void *cookie);
#ifdef __cplusplus
}
#endif
