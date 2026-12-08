#!/usr/bin/env python3
"""Run the actual Pearl G0 probe with host models of XNU and the SPM page."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

HARNESS = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef int kern_return_t;
typedef int wait_result_t;
typedef void *thread_t;
typedef void *event_t;
typedef void *DTEntry;
typedef void (*thread_continue_t)(void *, wait_result_t);
#define kSuccess 0
#define KERN_SUCCESS 0
#define THREAD_UNINT 1
#define THREAD_CONTINUE_NULL NULL
#define NSEC_PER_SEC 1000000000U
static int PE_parse_boot_argn(const char *, void *, int);
static int SecureDTLookupEntry(DTEntry, const char *, DTEntry *);
static int SecureDTGetProperty(DTEntry, const char *, const void **, unsigned *);
static void clock_interval_to_deadline(unsigned, unsigned, uint64_t *);
static int assert_wait_deadline(event_t, int, uint64_t);
static void thread_block(void *);
static thread_t current_thread(void);
static kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
static void thread_deallocate(thread_t);
static int yukino_console_graphics_active(void);
static int gpu_test_printf(const char *, ...) __attribute__((format(printf, 1, 2)));
#define printf gpu_test_printf

/* actual probe */

#undef printf
static uint32_t registers[SPM_SIZE / 4], saved[SPM_SIZE / 4];
static int present = 1, enabled = 1, board = 1, malformed, fail_thread, fail_map;
static int wifi_option;
static unsigned graphics_checks;
static int graphics_mode;
static uint64_t wait_deadline;
static int yukino_console_graphics_active(void);
static unsigned starts, releases, maps, sleeps, terminations;
static thread_continue_t continuation;
static unsigned gpueb_calls,wifi_calls;
void yukino_physmap_log(void) {}
static int yukino_console_graphics_active(void) {
    ++graphics_checks;return graphics_mode==2?0:graphics_mode==1?graphics_checks>=4:1;
}
void pearl_gpueb_probe(unsigned level) { assert(level == (unsigned)enabled); if(level==9)assert(wifi_calls==1); ++gpueb_calls; }
void pearl_wifi_power_probe(void) { assert(gpueb_calls == (unsigned)(enabled >= 2 && enabled != 9)); ++wifi_calls; }
static char log_text[8192];
static size_t log_used;

static int gpu_test_printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int n = vsnprintf(log_text + log_used, sizeof(log_text) - log_used, format, args);
    va_end(args);
    assert(n >= 0 && (size_t)n < sizeof(log_text) - log_used);
    log_used += (size_t)n;
    return n;
}
static int PE_parse_boot_argn(const char *name, void *value, int length)
{
    assert(length == sizeof(int));
    if (!strcmp(name,"yukino-wifi-probe")) { memcpy(value,&wifi_option,sizeof(int)); return wifi_option!=0; }
    assert(!strcmp(name, "yukino-gpu-probe"));
    if (!present) return 0;
    memcpy(value, &enabled, sizeof(enabled));
    return present;
}
static int SecureDTLookupEntry(DTEntry root, const char *path, DTEntry *entry)
{
    assert(!root && !strcmp(path, "/yukino-framebuffer"));
    *entry = (DTEntry)1;
    return board ? kSuccess : -1;
}
static int SecureDTGetProperty(DTEntry node, const char *name,
    const void **value, unsigned *length)
{
    static const char kind[] = "mediatek,mt6895-inherited-display";
    assert(node == (DTEntry)1 && !strcmp(name, "compatible"));
    *value = malformed == 2 ? "yukino,ram-framebuffer" : kind;
    *length = malformed == 2 ? sizeof("yukino,ram-framebuffer") :
        sizeof(kind) - (malformed == 1);
    return kSuccess;
}
vm_offset_t ml_io_map(vm_offset_t base, vm_size_t size)
{
    /* Any GPU, RPC, GPUEB, firmware or out-of-page map is a test failure. */
    assert(base == 0x1c001000UL && size == 0x1000UL);
    ++maps;
    return fail_map ? 0 : (vm_offset_t)registers;
}
static kern_return_t kernel_thread_start(thread_continue_t callback, void *arg,
    thread_t *thread)
{
    assert(!arg);
    ++starts;
    if (fail_thread) return 5;
    continuation = callback;
    *thread = (thread_t)1;
    return KERN_SUCCESS;
}
static void thread_deallocate(thread_t thread)
{
    assert(thread == (thread_t)1);
    ++releases;
}
static void clock_interval_to_deadline(unsigned seconds, unsigned scale, uint64_t *deadline)
{
    assert((seconds == 5 || seconds == 1 || seconds == 10) && scale == NSEC_PER_SEC);
    *deadline = (uint64_t)seconds * scale;
    wait_deadline=*deadline;
}
static int assert_wait_deadline(event_t event, int flags, uint64_t deadline)
{
    assert(event && flags == THREAD_UNINT && deadline == wait_deadline);
    return 0;
}
static void thread_block(void *callback)
{
    assert(!callback);
    ++sleeps;
}
static thread_t current_thread(void) { return (thread_t)1; }
kern_return_t thread_terminate(thread_t thread)
{
    assert(thread == (thread_t)1);
    ++terminations;
    return KERN_SUCCESS;
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *scenario = argv[1];
    if (!strcmp(scenario, "missing")) present = 0;
    if (!strcmp(scenario, "disabled")) enabled = 0;
    if (!strcmp(scenario, "wifi_rom")) { enabled=0; wifi_option=6; }
    if (!strcmp(scenario, "wifi_owned")) { enabled=0; wifi_option=8; }
    if (!strcmp(scenario, "wifi_hif")) { enabled=0; wifi_option=7; }
    if (!strcmp(scenario, "wifi_only")) { enabled=0; wifi_option=5; }
    if (!strcmp(scenario, "wifi_missing_gpu_option")) { enabled=0; present=0; wifi_option=5; }
    if (!strcmp(scenario, "wifi_invalid")) { enabled=0; wifi_option=11; }
    if (!strcmp(scenario, "wifi_no_gui")) { enabled=0; wifi_option=5; graphics_mode=2; }
    if (!strcmp(scenario, "wifi_delayed_gui")) { enabled=0; wifi_option=5; graphics_mode=1; }
    if (!strcmp(scenario, "invalid_option")) enabled = 10;
    if (!strcmp(scenario, "level2")) enabled = 2;
    if (!strcmp(scenario, "level3")) enabled = 3;
    if (!strcmp(scenario, "level4")) enabled = 4;
    if (!strcmp(scenario, "level5")) enabled = 5;
    if (!strcmp(scenario, "level6")) enabled = 6;
    if (!strcmp(scenario, "level7")) enabled = 7;
    if (!strcmp(scenario, "level8")) enabled = 8;
    if (!strcmp(scenario, "level9")) enabled = 9;
    if (!strcmp(scenario, "foreign")) board = 0;
    if (!strcmp(scenario, "truncated")) malformed = 1;
    if (!strcmp(scenario, "wrong_kind")) malformed = 2;
    if (!strcmp(scenario, "create_failure")) fail_thread = 1;
    if (!strcmp(scenario, "map_failure")) fail_map = 1;
    if (!strcmp(scenario, "on") || !strcmp(scenario, "disagree")) {
        registers[0xf3c / 4] = 6;
        registers[0xf40 / 4] = 6;
        registers[0xeb8 / 4] = 0xc0000000;
        registers[0xebc / 4] = 0xc0000000;
    }
    if (!strcmp(scenario, "disagree")) registers[0xf40 / 4] = 0;
    if (!strcmp(scenario, "all_ones")) registers[0xeb8 / 4] = UINT32_MAX;
    memcpy(saved, registers, sizeof(saved));
    pearl_gpu_probe_start();
    pearl_gpu_probe_start();
    assert(maps == 0);
    if ((!enabled && (wifi_option<2 || wifi_option>10)) || (!present && !wifi_option) || enabled<0 || enabled>9 || !board || malformed) {
        assert(!starts && !releases && !log_used);
        return 0;
    }
    if (fail_thread) {
        assert(starts == 2 && !releases && !continuation);
        assert(strstr(log_text, "worker creation failed"));
        return 0;
    }
    assert(starts == 1 && releases == 1 && continuation);
    continuation(NULL, 0);
    if(!enabled){
        if(graphics_mode==2){
            assert(gpueb_calls==0 && wifi_calls==0 && maps==0 && sleeps==61 && terminations==1);
            assert(strstr(log_text,"no power writes"));return 0;
        }
        assert(gpueb_calls==0 && wifi_calls==1 && maps==0 && sleeps==(graphics_mode==1?5U:2U) && terminations==1);
        assert(!strstr(log_text,"GPU G0 start"));
        return 0;
    }
    assert(gpueb_calls == (unsigned)(enabled >= 2) && wifi_calls==1);
    assert(maps == 1 && sleeps == 1 && terminations == 1);
    assert(!memcmp(registers, saved, sizeof(saved)));
    if (fail_map) {
        assert(strstr(log_text, "SPM mapping failed"));
        return 0;
    }
    assert(strstr(log_text, "GPU/RPC/GPUEB untouched"));
    assert(strstr(log_text, "MFG12_PWR_CON="));
    if (!strcmp(scenario, "on"))
        assert(strstr(log_text, "MFG0 power ACK=1 MFG0+1 power ACK=1"));
    else if (!strcmp(scenario, "all_ones"))
        assert(strstr(log_text, "power state unconfirmed"));
    else
        assert(strstr(log_text, "MFG0 power ACK=0 MFG0+1 power ACK=0"));
    return 0;
}
'''


class PearlGpuTests(unittest.TestCase):
    def test_native_root_invokes_probe_after_storage_and_usb_logger(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu/source/iokit/bsddev/IOKitBSDInit.cpp").read_text()
        start = source.index('\tif (!strcmp(rdBootVar,"yukino0")) {')
        branch = source[start:source.index("\n#endif", start)]
        harness = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
static jmp_buf panic_target;
static int storage_failure, at;
static char calls[16];
int yukino_storage_rootdev(dev_t *root)
{
    calls[at++] = 'R';
    *root = 1;
    return storage_failure;
}
void pearl_usb_probe(void) { calls[at++] = 'U'; }
void pearl_cpufreq_probe(void) { calls[at++] = 'C'; }
void pearl_cpufreq_lock_max(void) { calls[at++] = 'L'; }
void pearl_gpu_probe_start(void) { calls[at++] = 'G'; }
void pearl_mali610_init(void) { calls[at++] = 'M'; }
void pearl_scp_probe_start(void) { calls[at++] = 'S'; }
void pearl_modem_probe(void) { calls[at++] = 'D'; }
#define OSSafeReleaseNULL(p) ((p) = NULL)
#define panic(...) longjmp(panic_target, 1)
#define IOLog(...) ((void)0)
#define strlcpy test_strlcpy
static void test_strlcpy(char *out, const char *value, size_t size)
{
    assert(strlen(value) < size);
    memcpy(out, value, strlen(value) + 1);
}
static int native_root(const char *rdBootVar)
{
    void *matching = (void *)1;
    dev_t device = 0, *root = &device;
    char rootName[32];
    size_t rootNameSize = sizeof(rootName);
    int flags = -1, *oflags = &flags;
    /* actual native root branch */
    return -1;
iofrootx:
    assert(!matching && !strcmp(rootName, "yukino0") && flags == 0);
    return 0;
}
int main(void)
{
    assert(native_root("other0") == -1 && !at);
    storage_failure = 1;
    if (!setjmp(panic_target)) {
        (void)native_root("yukino0");
        assert(!"storage failure must stop before starting the probe");
    }
    assert(at == 1 && calls[0] == 'R');
    at = 0;
    memset(calls, 0, sizeof(calls));
    storage_failure = 0;
    assert(native_root("yukino0") == 0);
    assert(at == 8 && !strcmp(calls, "RUCLGMSD"));
    return 0;
}
'''
        directory = ROOT / "out/tests/pearl-gpu"
        directory.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=directory) as temporary:
            fixture = Path(temporary) / "native-root.c"
            binary = Path(temporary) / "native-root-test"
            fixture.write_text(harness.replace("/* actual native root branch */", branch))
            compiled = subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall",
                                       "-Wextra", "-Werror", "-fsanitize=address,undefined",
                                       "-g", str(fixture), "-o", str(binary)],
                                      capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_opt_in_board_gate_thread_lifecycle_and_read_only_snapshot(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu_gpu.c").read_text()
        # Model only the kernel APIs; compile and run the complete probe logic.
        source = "\n".join(line for line in source.splitlines()
                           if not line.startswith("#include"))
        directory = ROOT / "out/tests/pearl-gpu"
        directory.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=directory) as temporary:
            fixture = Path(temporary) / "probe.c"
            binary = Path(temporary) / "probe-test"
            fixture.write_text(HARNESS.replace("/* actual probe */", source))
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                            "-Werror", "-fsanitize=address,undefined", "-g", str(fixture),
                            "-o", str(binary)], check=True, capture_output=True, text=True)
            for scenario in ("missing", "disabled", "invalid_option", "foreign", "truncated",
                             "wrong_kind", "create_failure", "map_failure", "off", "on",
                             "disagree", "all_ones", "level2", "level3", "level4", "level5", "level6", "level7", "level8", "level9",
                             "wifi_only", "wifi_rom", "wifi_hif", "wifi_owned", "wifi_missing_gpu_option", "wifi_invalid", "wifi_no_gui", "wifi_delayed_gui"):
                with self.subTest(scenario=scenario):
                    result = subprocess.run([str(binary), scenario],
                                            capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
