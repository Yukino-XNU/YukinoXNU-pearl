/* SPDX-License-Identifier: MIT */
#pragma once
struct pearl_gpu_asset {
    const char *path;
    const unsigned char *compressed;
    unsigned compressed_bytes, raw_bytes, mode;
};
unsigned pearl_gpu_bundle(const struct pearl_gpu_asset **);
void pearl_gpu_install(void);
