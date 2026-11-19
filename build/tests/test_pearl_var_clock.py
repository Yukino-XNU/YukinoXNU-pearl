#!/usr/bin/env python3
"""Run the production deadline clock with failed clocks and large native ticks."""
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / 'out/pearl/apfs-clock-tests'


def function(source, name):
    match = re.search(r'^(?:double|int)\s+' + name + r'\([^;]*?\)\n\{', source, re.M)
    if not match:
        raise AssertionError('production function missing: ' + name)
    at, depth = match.end(), 1
    while depth:
        if source[at] == '{': depth += 1
        elif source[at] == '}': depth -= 1
        at += 1
    return source[match.start():at]


def main():
    WORK.mkdir(parents=True, exist_ok=True)
    source = (ROOT / 'build/pearl-apfs/common.c').read_text()
    prelude = r'''
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
struct pv_io { double deadline; };
static int failure;
static uint64_t ticks;
static struct timespec ts;
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;
static mach_timebase_info_data_t scale;
#define KERN_SUCCESS 0
static int mach_timebase_info(mach_timebase_info_data_t *p) { *p=scale;return failure; }
static uint64_t mach_absolute_time(void) { return ticks; }
static int clock_test_gettime(int c,struct timespec *p) {
    assert(c==CLOCK_MONOTONIC);*p=ts;if(failure){errno=EIO;return -1;}return 0;
}
#define clock_gettime clock_test_gettime
'''
    checks = r'''
int main(void) {
    struct pv_io io={.deadline=10};
    failure=1;assert(pv_now()<0 && pv_deadline(&io)<0);
    failure=0;
#ifdef __APPLE__
    scale=(mach_timebase_info_data_t){1,0};assert(pv_now()<0 && errno==EPROTO);
    scale=(mach_timebase_info_data_t){0,1};assert(pv_now()<0 && errno==EPROTO);
    scale=(mach_timebase_info_data_t){125,3};ticks=0;assert(pv_now()==0);
    ticks=240000000;assert(fabs(pv_now()-10)<1e-9);assert(pv_deadline(&io)==0);
    ticks++;assert(pv_deadline(&io)<0 && errno==ETIMEDOUT);
    ticks=UINT64_MAX;scale=(mach_timebase_info_data_t){UINT32_MAX,1};assert(isfinite(pv_now()) && pv_now()>0);
#else
    ts=(struct timespec){0,0};assert(pv_now()==0);
    ts.tv_nsec=1000000000;assert(pv_now()<0 && errno==EPROTO);
    ts=(struct timespec){-1,0};assert(pv_now()<0 && errno==EPROTO);
    ts=(struct timespec){10,0};assert(pv_deadline(&io)==0);
    ts.tv_nsec=1;assert(pv_deadline(&io)<0 && errno==ETIMEDOUT);
#endif
    puts("production uptime conversion and failed-clock deadline rejection passed");return 0;
}
'''
    body = prelude + function(source, 'pv_now') + '\n' + function(source, 'pv_deadline') + checks
    path = WORK / 'clock.c'
    path.write_text(body)
    environment = {**os.environ, 'TMPDIR': str(WORK)}
    for apple in (False, True):
        binary = WORK / ('clock-native' if apple else 'clock-posix')
        command = ['/usr/bin/clang-23', '-std=c11', '-D_POSIX_C_SOURCE=200809L', '-O2',
                   '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-variable',
                   '-fsanitize=undefined', *(['-D__APPLE__'] if apple else []), str(path), '-o', str(binary)]
        subprocess.run(command, check=True, env=environment)
        subprocess.run([str(binary)], check=True, env=environment)


if __name__ == '__main__': main()
