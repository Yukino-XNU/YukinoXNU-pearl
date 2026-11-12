/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
#define PEARL_GPU_DURATION_NS 20000000000ULL
#define PEARL_GPU_FRAME_HZ 30ULL
static inline uint64_t pearl_gpu_frame_sleep_ns(uint64_t start,uint64_t now,uint64_t completed){
 uint64_t elapsed=now>=start?now-start:0;
 if(elapsed>=PEARL_GPU_DURATION_NS)return 0;
 uint64_t target=completed<600?completed*1000000000ULL/PEARL_GPU_FRAME_HZ:PEARL_GPU_DURATION_NS;
 return target>elapsed?target-elapsed:0;
}
static inline float pearl_gpu_rotation_angle(uint64_t elapsed){
 return (float)(elapsed%3000000000ULL)*(6.28318530718f/3000000000.0f);
}
