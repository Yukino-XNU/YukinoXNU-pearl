#!/usr/bin/env python3
"""Exercise the real host setter on Pearl's VMAPPLE and upstream OS profiles."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / 'out/pearl/multiuser-tests'
PATCH = ROOT / 'devices/mediatek/xiaomi-pearl/xnu/8796/0011-pearl-ios-multiuser.patch'


def function(source):
    match = re.search(r'^kern_return_t\s+host_set_multiuser_config_flags\([^;]*?\)\n\{', source, re.M)
    if not match:
        raise AssertionError('production host setter missing')
    at, depth = match.end(), 1
    while depth:
        if source[at] == '{':
            depth += 1
        elif source[at] == '}':
            depth -= 1
        at += 1
    return source[match.start():at]


def main(source):
    WORK.mkdir(parents=True, exist_ok=True)
    environment = {**os.environ, 'TMPDIR': str(WORK)}
    target = WORK / 'osfmk/kern/host.c'
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)
    subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', str(PATCH)],
                   cwd=WORK, env=environment, check=True)
    body = function(target.read_text())
    prelude = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef int kern_return_t;
typedef void *host_priv_t;
#define HOST_PRIV_NULL ((host_priv_t)0)
#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_NOT_SUPPORTED 46
static uint32_t commpage_value;
static unsigned writes;
static void __attribute__((unused)) commpage_update_multiuser_config(uint32_t value)
{ commpage_value = value; ++writes; }
'''
    checks = r'''
int main(void) {
    const uint32_t flags[] = {0, 501U << 1, (501U << 1) | 1U, UINT32_MAX};
    commpage_value = 0xa55a;
    assert(host_set_multiuser_config_flags(HOST_PRIV_NULL, 1002) ==
           (EXPECT_SUPPORTED ? KERN_INVALID_ARGUMENT : KERN_NOT_SUPPORTED));
    assert(writes == 0 && commpage_value == 0xa55a);
    for (unsigned i = 0; i < sizeof(flags) / sizeof(flags[0]); ++i) {
        assert(host_set_multiuser_config_flags((host_priv_t)&writes, flags[i]) ==
               (EXPECT_SUPPORTED ? KERN_SUCCESS : KERN_NOT_SUPPORTED));
        assert(writes == (EXPECT_SUPPORTED ? i + 1 : 0));
        assert(commpage_value == (EXPECT_SUPPORTED ? flags[i] : 0xa55a));
    }
    puts(EXPECT_SUPPORTED ? "privileged setter updates exact flags; null host rejected" :
                            "upstream macOS/old native setter remains unsupported");
    return 0;
}
'''
    cases = [
        ('pearl-vmapple', ['XNU_TARGET_OS_OSX', 'YUKINO_EXPERIMENTAL_CLANG'], body, 1),
        ('upstream-ios', ['XNU_TARGET_OS_IOS'], body, 1),
        ('upstream-macos', ['XNU_TARGET_OS_OSX'], body, 0),
        ('old-native-mutant', ['XNU_TARGET_OS_OSX', 'YUKINO_EXPERIMENTAL_CLANG'],
         body.replace(' || defined(YUKINO_EXPERIMENTAL_CLANG)', ''), 0),
    ]
    for name, macros, implementation, supported in cases:
        path, binary = WORK / (name + '.c'), WORK / name
        path.write_text(prelude + implementation + checks)
        subprocess.run(['/usr/bin/clang-23', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=undefined', '-DEXPECT_SUPPORTED=' + str(supported),
                        *['-D' + macro for macro in macros], str(path), '-o', str(binary)],
                       env=environment, check=True)
        subprocess.run([str(binary)], env=environment, check=True)
    print('PASS: 4 production configurations, exact flag writes, invalid host and old-code mutant')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path,
                        default=ROOT / 'out/pearl/xnu/apfs-a5/source/osfmk/kern/host.c')
    main(parser.parse_args().source.resolve())
