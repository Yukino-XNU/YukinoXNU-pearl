#!/usr/bin/env python3
"""Exercise the native MT6895 power probe against a stateful GPUEB model."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HARNESS = r'''
#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/pearl_clock.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef void *event_t;
typedef void *DTEntry;
#define kSuccess 0
#define THREAD_UNINT 1
#define THREAD_CONTINUE_NULL NULL
#define NSEC_PER_MSEC 1
static int SecureDTLookupEntry(DTEntry, const char *, DTEntry *);
static int SecureDTGetProperty(DTEntry, const char *, const void **, unsigned *);
static void clock_interval_to_deadline(unsigned, unsigned, uint64_t *);
static int assert_wait_deadline(event_t, int, uint64_t);
static void thread_block(void *);
static uint64_t mach_absolute_time(void);
static int PE_parse_boot_argn(const char *name, void *out, size_t bytes);
static void hardware_barrier(void);
static int test_printf(const char *, ...) __attribute__((format(printf, 1, 2)));
int pearl_csf_probe(unsigned, int (*)(void *), void (*)(void *), void *);
#define printf test_printf
#define __atomic_thread_fence(order) hardware_barrier()

/* actual probe */

#undef printf
static uint32_t spm[1024], rpc[1024], eb[EB_SIZE / 4], ctrl[1024];
static uint32_t shared[SHARED_BYTES / 4], gpu[1024], top[1024];
static unsigned resets, l2_on, l2_off;
static uint64_t contract[] = {1, 0x400a0000, SHARED_BYTES, FREQ_BYTES, 16, 188};
static uint64_t owner[] = {0x40080000, 0x1000000};
static uint64_t usable[] = {0x50000000, 0x20000000};
static const char *scenario;
static uint64_t now, deadline;
static unsigned transmissions, commands[8], powers[8], maps, gpu_maps, eb_maps;
static unsigned spm_maps, rpc_maps, waits;
static unsigned floor_writes;
static int boost_floor = 41;
static char log_text[16384];
static size_t log_used;
static int is(const char *name) { return !strcmp(scenario, name); }
static int trial_case(void) { return !strncmp(scenario, "trial_", 6); }
static int native_case(void) { return !strncmp(scenario, "g8_", 3); }
static int csf_case(void) { return !strncmp(scenario,"g3_",3) || !strncmp(scenario,"g4_",3) || !strncmp(scenario,"g5_",3) || !strncmp(scenario,"g6_",3) || native_case(); }
static int csf_blocked(void) { return is("g3_blocked") || is("g4_blocked") || is("g5_blocked") || is("g6_blocked"); }
static int csf_retain(void) { return is("g3_retain") || is("g4_retain") || is("g5_retain") || is("g6_retain"); }
static unsigned csf_calls, native_calls;
static int (*saved_powered)(void *);
static void *saved_cookie;
static int opp_case(void) { return !strncmp(scenario, "opp_", 4); }
static int PE_parse_boot_argn(const char *name, void *out, size_t bytes)
{
    if (strcmp(name, "mali_opp") || !opp_case() || is("opp_absent")) return 0;
    assert(bytes == sizeof(int));
    int index = is("opp_zero") ? 0 : is("opp_bad_index") ? 42 : 28;
    memcpy(out, &index, bytes);
    return 1;
}
int pearl_native_start(int (*powered)(void *),void *cookie)
{
    assert((opp_case() || native_case()) && powered(cookie));
    ++native_calls;
    saved_powered = powered;
    saved_cookie = cookie;
    return is("g8_skip") ? 0 : is("g8_retained") ? -1 : 1;
}
int pearl_csf_probe(unsigned level,int (*powered)(void *), void (*pause)(void *), void *cookie)
{
    assert(level==(!strncmp(scenario,"g6_",3)?7U:!strncmp(scenario,"g5_",3)?6U:!strncmp(scenario,"g4_",3)?5U:4U) && csf_case() && powered(cookie) && pause);
    ++csf_calls;
    return csf_retain() ? -1 : (is("g3_fail") || is("g4_fail") || is("g5_fail") || is("g6_fail")) ? 0 : 1;
}

static int test_printf(const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(log_text + log_used, sizeof(log_text) - log_used, format, ap);
    va_end(ap);
    assert(n >= 0 && (size_t)n < sizeof(log_text) - log_used);
    log_used += (size_t)n;
    return n;
}
static int SecureDTLookupEntry(DTEntry root, const char *path, DTEntry *out)
{
    assert(!root);
    if (!strcmp(path, "/yukino-gpu")) {
        *out = (DTEntry)1;
        return is("missing") ? -1 : kSuccess;
    }
    assert(!strcmp(path, "/yukino-memory"));
    *out = (DTEntry)2;
    return is("missing_ram") ? -1 : kSuccess;
}
static int SecureDTGetProperty(DTEntry node, const char *name,
    const void **out, unsigned *length)
{
    if (node == (DTEntry)1 && !strcmp(name, "compatible")) {
        *out = "xiaomi,pearl-gpueb";
        *length = sizeof("xiaomi,pearl-gpueb");
    } else if (node == (DTEntry)1 && !strcmp(name, "handoff")) {
        *out = contract;
        *length = is("truncated") ? sizeof(contract) - 8 : sizeof(contract);
    } else if (node == (DTEntry)1 && !strcmp(name, "owner-image")) {
        *out = owner;
        *length = sizeof(owner);
    } else {
        assert(node == (DTEntry)2 && !strcmp(name, "usable-ranges"));
        *out = usable;
        *length = sizeof(usable);
    }
    return kSuccess;
}
vm_offset_t ml_io_map(vm_offset_t base, vm_size_t bytes)
{
    ++maps;
    if (base == SPM_BASE) {
        assert(bytes == 4096);
        ++spm_maps;
        return is("spm_map_failure") ? 0 : (vm_offset_t)spm;
    }
    if (base == RPC_BASE) {
        assert(bytes == 4096);
        ++rpc_maps;
        return is("rpc_map_failure") ? 0 : (vm_offset_t)rpc;
    }
    if (base == EB_BASE) {
        assert(bytes == EB_SIZE);
        ++eb_maps;
        return is("eb_map_failure") ? 0 : (vm_offset_t)eb;
    }
    if (base == CTRL_BASE) {
        assert(bytes == 4096);
        return is("ctrl_map_failure") ? 0 : (vm_offset_t)ctrl;
    }
    if (base == TOP_BASE) { assert(bytes == 4096); return (vm_offset_t)top; }
    if (base == contract[1]) {
        assert(bytes == SHARED_BYTES);
        return is("shared_map_failure") ? 0 : (vm_offset_t)shared;
    }
    /* No conn, fixed firmware carveout, or other physical region is legal. */
    assert(base == GPU_BASE && bytes == 4096);
    assert(transmissions == 2);
    assert((rpc[0x70 / 4] & (ACK | 0x111fU)) == (ACK | 0xdU) && !rpc[0x48 / 4]);
    ++gpu_maps;
    return (vm_offset_t)gpu;
}
static void clock_interval_to_deadline(unsigned count, unsigned scale, uint64_t *out)
{
    assert(scale == NSEC_PER_MSEC);
    *out = now + count;
}
static int assert_wait_deadline(event_t event, int flags, uint64_t end)
{
    assert(event && flags == THREAD_UNINT && end == now + (trial_case() ? TRIAL_MS : 1));
    deadline = end;
    return 0;
}
static void thread_block(void *callback)
{
    assert(!callback && deadline > now && ++waits < 11000);
    now = deadline;
}
static uint64_t mach_absolute_time(void) { return now; }

static void model_trial_reply(struct eb_message request, struct eb_message *reply)
{
    if (request.command == CMD_GET_FREQ_BY_IDX) {
        assert(request.target == TARGET_GPU || request.target == TARGET_STACK);
        assert(request.u.power == 0);
        reply->u.result = is("trial_other_segment") ? 852000 : TOP_KHZ;
    } else if (request.command == CMD_GET_LIMIT_TABLE) {
        assert(request.target == TARGET_STACK);
        struct limit_entry table[LIMIT_APIBOOST + 1] = {
            [LIMIT_THERMAL_AP] = { .id = LIMIT_THERMAL_AP, .priority = 7,
                .ceiling = is("trial_thermal_cap") ? 1 : -1, .ceiling_enabled = 1 },
            [LIMIT_THERMAL_EB] = { .id = LIMIT_THERMAL_EB, .priority = 7,
                .ceiling = -1, .ceiling_enabled = 1 },
            [LIMIT_APIBOOST] = { .id = LIMIT_APIBOOST, .name = "APIBOOST", .priority = 4,
                .floor = boost_floor, .floor_enabled = !is("trial_invalid_table") },
        };
        memcpy(&shared[STATUS_BYTES / 4], table, sizeof(table));
    } else {
        assert(request.command == CMD_SET_LIMIT && request.target == TARGET_STACK);
        assert(request.u.limit.limiter == LIMIT_APIBOOST && request.u.limit.ceiling == OPP_KEEP);
        ++floor_writes;
        if (request.u.limit.floor == 0 && is("trial_denied")) {
            reply->u.result = -22;
        } else {
            boost_floor = request.u.limit.floor == OPP_RESET ? -1 : request.u.limit.floor;
        }
    }
}

/* Volatile MMIO loads/stores in the actual probe stay intact. On each DSB,
 * model the hardware's W1S/W1C registers and firmware response. */
static void hardware_barrier(void)
{
    if (gpu[0x24 / 4]) {
        gpu[0x20 / 4] &= ~gpu[0x24 / 4]; gpu[0x24 / 4] = 0;
    }
    if (gpu[0x30 / 4]) {
        assert(gpu[0x30 / 4] == 0x101 && transmissions == 2);
        assert((rpc[0x70 / 4] & ACK) == ACK);
        ++resets; gpu[0x30 / 4] = 0;
        if (!is("g2_reset_timeout") && !csf_blocked()) gpu[0x20 / 4] |= 0x100;
        if (is("g2_power_lost")) {
            rpc[0x70 / 4] = 0x1112;
            spm[0xebc / 4] = 0x1112;
            spm[0xf3c / 4] = spm[0xf40 / 4] = 3;
        }
    }
    if (gpu[0x1a0 / 4]) {
        assert(resets == 1 && (rpc[0x70 / 4] & ACK) == ACK);
        ++l2_on; gpu[0x1a0 / 4] = 0;
        if (!is("g2_l2_timeout")) gpu[0x160 / 4] = 1;
    }
    if (gpu[0x1e0 / 4]) {
        assert(l2_on == 1 && (rpc[0x70 / 4] & ACK) == ACK);
        ++l2_off; gpu[0x1e0 / 4] = 0;
        if (!is("g2_l2_stuck")) gpu[0x160 / 4] = 0;
    }
    if (ctrl[1] == CHANNEL) {
        ctrl[1] = 0;
        assert(transmissions < (trial_case() ? 8 : opp_case() ? 5 : 4));
        struct eb_message request;
        memcpy(&request, &eb[TX_OFFSET / 4], sizeof(request));
        commands[transmissions] = request.command;
        powers[transmissions] = request.u.power;
        ++transmissions;
        struct eb_message reply = {.command = request.command};
        if (trial_case()) {
            model_trial_reply(request, &reply);
            memcpy(&eb[RX_OFFSET / 4], &reply, sizeof(reply));
            ctrl[0x78 / 4] |= CHANNEL;
            return;
        }
        if (opp_case() && (request.command == CMD_GET_FREQ_BY_IDX || request.command == CMD_COMMIT)) {
            assert(l2_off == 1 && !native_calls && request.target == TARGET_STACK);
            assert(request.u.oppidx == (is("opp_zero") ? 0 : 28));
            if (request.command == CMD_GET_FREQ_BY_IDX) {
                assert(transmissions == 3);
                if (is("opp_query_timeout")) return;
                reply.u.result = is("opp_bad_freq") ? 0 : is("opp_zero") ? 950000 : 402000;
            } else {
                assert(transmissions == 4);
                if (is("opp_commit_timeout")) return;
                reply.u.result = is("opp_denied") ? -22 : 0;
            }
            memcpy(&eb[RX_OFFSET / 4], &reply, sizeof(reply));
            ctrl[0x78 / 4] |= CHANNEL;
            return;
        }
        assert(request.target == 0);
        assert(request.command == 0 || request.command == 6);
        ctrl[0] = is("tx_stuck") ? CHANNEL : 0;
        if (is("init_timeout") || (is("off_timeout") && transmissions == 3)) return;
        if (request.command == 0) {
            assert(transmissions == 1);
            assert(request.u.memory.status_base == contract[1]);
            assert(request.u.memory.debug_base == contract[1] + 1024);
            assert(request.u.memory.status_size == 1024);
            assert(request.u.memory.debug_size == 3072);
            shared[2] = 30;
            shared[3] = 30;
            shared[24] = is("invalid_status") ? 0 : 1;
            shared[27] = is("initial_owner") ? 1 : 0;
            shared[26] = 0x00330033;
            if (is("publish_on_power") || is("never_publish") || is("opp_never_publish"))
                memset(shared, 0, sizeof(shared));
        } else if (request.u.power) {
            assert(transmissions == 2 && request.u.power == 1);
            if (is("power_rejected")) reply.u.result = -22;
            else if (is("unexpected_owner")) reply.u.result = 2;
            else {
                reply.u.result = 1;
                if (!is("never_publish") && !is("opp_never_publish")) {
                    if (is("publish_on_power")) {
                        shared[2] = shared[3] = 30;
                        shared[24] = 1;
                        shared[26] = 0x00330033;
                    }
                    shared[27] = 1;
                }
                if (!is("domain_off")) {
                    spm[0xebc / 4] = ACK | 0x112;
                    rpc[0x70 / 4] = ACK | 0xd;
                    spm[0xf3c / 4] |= 4;
                    spm[0xf40 / 4] |= 4;
                }
                if (is("isolation_after_on")) rpc[0x70 / 4] |= 2;
                if (is("rpc_clock_gated")) rpc[0x34 / 4] |= 1;
                if (is("sram_off")) rpc[0x70 / 4] |= 0x1100;
                rpc[0x48 / 4] = is("protection_on") ? 0xf0000 : 0;
            }
        } else {
            assert(transmissions == 3);
            shared[27] = 0;
            if (!is("off_domain_stuck")) {
                spm[0xebc / 4] = 0x1112;
                rpc[0x70 / 4] = 0x1112;
                spm[0xf3c / 4] &= ~4U;
                spm[0xf40 / 4] &= ~4U;
            }
        }
        if (is("wrong_reply")) reply.command = 7;
        memcpy(&eb[RX_OFFSET / 4], &reply, sizeof(reply));
        ctrl[0x78 / 4] |= CHANNEL;
    }
    if (ctrl[0x74 / 4]) {
        assert(ctrl[0x74 / 4] == CHANNEL);
        ctrl[0x74 / 4] = 0;
        ctrl[0x78 / 4] &= ~CHANNEL;
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    scenario = argv[1];
    spm[0xeb8 / 4] = 0xc000224d;
    spm[0xebc / 4] = 0x1112;
    rpc[0x70 / 4] = 0x1112;
    spm[0xf3c / 4] = spm[0xf40 / 4] = 3;
    rpc[0x34 / 4] = 0x40;
    rpc[0x48 / 4] = 0xf0000;
    gpu[0] = is("invalid_id") ? UINT32_MAX : 0xa8670005;
    gpu[0x120 / 4] = 1;
    if (trial_case()) {
        spm[0xf3c / 4] = spm[0xf40 / 4] = 7;
        spm[0xebc / 4] = ACK | 0x112;
        rpc[0x70 / 4] = ACK | 0xd;
        rpc[0x48 / 4] = 0;
        struct eb_probe p = {.spm = (vm_offset_t)spm, .rpc = (vm_offset_t)rpc,
            .eb = (vm_offset_t)eb, .ctrl = (vm_offset_t)ctrl, .shared = (vm_offset_t)shared};
        if (is("trial_restore_unset")) boost_floor = -1;
        max_frequency_trial(&p);
        if (is("trial_ok") || is("trial_restore_unset")) {
            assert(floor_writes == 2 && waits == 1 && now == TRIAL_MS);
            assert(boost_floor == (is("trial_ok") ? 41 : -1));
            assert(strstr(log_text, "top OPP floor confirmed"));
            assert(strstr(log_text, "original boost floor restored"));
        } else if (is("trial_denied")) {
            assert(floor_writes == 2 && !waits && boost_floor == 41);
            assert(strstr(log_text, "original boost floor restored"));
        } else {
            assert(!floor_writes && !waits && boost_floor == 41);
            assert(strstr(log_text, "preflight unavailable"));
        }
        return 0;
    }
    if (is("firmware_profile")) {
        eb[0x7b38 / 4] = 0x804fb2ef;
        eb[0xb694 / 4] = 0x13f90537;
        eb[0xb624 / 4] = 0x28236575;
    }
    if (is("g2_active")) gpu[0x704 / 4] = 1;
    if (is("g2_shader_busy")) gpu[0x140 / 4] = 1;
    if (is("g2_unknown_gpu")) gpu[0] = 0xb0070000;
    if (is("bad_version")) contract[0] = 2;
    if (is("wrong_rx")) contract[5] = 220;
    if (is("unaligned")) contract[1] += 4;
    if (is("outside_image")) owner[1] = 0x1000;
    if (is("overflow_owner")) owner[1] = UINT64_MAX;
    if (is("overlap_ram")) usable[0] = contract[1];
    if (is("off")) spm[0xeb8 / 4] = 0x1112;
    if (is("isolated")) spm[0xeb8 / 4] |= 2;
    if (is("clock_gated")) spm[0xeb8 / 4] |= 0x10;
    if (is("invalid_spm")) spm[0xf40 / 4] = UINT32_MAX;
    if (is("rpc_invalid")) rpc[0x34 / 4] = UINT32_MAX;
    if (is("busy_tx")) ctrl[0] = CHANNEL;
    if (is("stale_rx")) ctrl[0x78 / 4] = CHANNEL;
    if (is("invalid_ctrl")) ctrl[0x78 / 4] = UINT32_MAX;
    if (is("dirty_shared")) shared[100] = 1;
    if (is("already_on")) {
        spm[0xebc / 4] = ACK | 0x112;
        rpc[0x70 / 4] = ACK | 0xd;
        spm[0xf3c / 4] = spm[0xf40 / 4] = 7;
    }
    uint32_t initial_shared[SHARED_BYTES / 4];
    memcpy(initial_shared, shared, sizeof(shared));
    if (native_case()) {
        pearl_gpueb_probe(9);
        assert(native_calls == 1 && !csf_calls && transmissions == (is("g8_skip") ? 3U : 2U));
        if (!is("g8_skip")) {
            volatile uint32_t trash[8192];
            for (unsigned n = 0; n < 8192; ++n) trash[n] = n;
            assert(trash[8191] == 8191 && saved_powered(saved_cookie));
        }
        assert(strstr(log_text, "GPU G8 native result="));
        return 0;
    }
    if (opp_case()) {
        pearl_gpueb_probe(9);
        assert(commands[0] == 0 && commands[1] == 6 && powers[1] == 1);
        assert(gpu_maps == 1 && l2_off == 1);
        if (is("opp_absent") || is("opp_bad_index")) {
            assert(transmissions == 2 && native_calls == 1);
        } else if (is("opp_bad_freq") || is("opp_query_timeout")) {
            assert(transmissions == 3 && commands[2] == CMD_GET_FREQ_BY_IDX && native_calls == 1);
        } else {
            assert(transmissions == 4 && commands[2] == CMD_GET_FREQ_BY_IDX && commands[3] == CMD_COMMIT);
            if (is("opp_commit_timeout")) {
                assert(!native_calls);
                assert(strstr(log_text, "timeout/mismatch"));
            } else {
                assert(native_calls == 1);
                assert(strstr(log_text, is("opp_denied") ? "COMMIT result=-22" : "COMMIT result=0"));
                if (is("opp_never_publish")) assert(!strstr(log_text, "after STACK commit"));
                else if (!is("opp_denied")) assert(strstr(log_text, "after STACK commit"));
            }
        }
        return 0;
    }
    pearl_gpueb_probe(!strncmp(scenario,"g6_",3)?7:!strncmp(scenario,"g5_",3)?6:!strncmp(scenario,"g4_",3)?5:!strncmp(scenario, "g3_", 3)?4:!strncmp(scenario, "g2_", 3)?3:2);
    assert(gpu[0] == (is("invalid_id") ? UINT32_MAX : is("g2_unknown_gpu") ? 0xb0070000 : 0xa8670005));
    if (is("missing") || is("missing_ram") || is("truncated") || is("bad_version") ||
        is("wrong_rx") || is("unaligned") || is("outside_image") ||
        is("overflow_owner") || is("overlap_ram")) {
        assert(!maps && !transmissions);
    } else if (is("off") || is("isolated") || is("clock_gated") ||
               is("invalid_spm") || is("spm_map_failure")) {
        assert(spm_maps == 1 && !rpc_maps && !eb_maps && !transmissions);
    } else if (is("rpc_map_failure") || is("rpc_invalid") || is("eb_map_failure") ||
               is("ctrl_map_failure") || is("shared_map_failure") ||
               is("busy_tx") || is("stale_rx") || is("invalid_ctrl") || is("dirty_shared")) {
        assert(!transmissions && !gpu_maps);
    } else if (is("init_timeout") || is("wrong_reply") || is("tx_stuck") ||
               is("invalid_status") || is("initial_owner") || is("already_on")) {
        assert(transmissions == 1 && !gpu_maps);
    } else if (is("power_rejected") || is("unexpected_owner")) {
        assert(transmissions == 2 && !gpu_maps);
    } else if (csf_retain()) {
        assert(transmissions == 2 && gpu_maps == 1 && csf_calls == 1);
        assert(strstr(log_text,"reference retained"));
    } else {
        assert(transmissions == 3 && commands[0] == 0 && commands[1] == 6 &&
               commands[2] == 6 && powers[1] == 1 && powers[2] == 0);
        if (is("domain_off") || is("isolation_after_on") || is("sram_off") ||
            is("protection_on") || is("rpc_clock_gated"))
            assert(!gpu_maps);
        else
            assert(gpu_maps == 1);
        if (is("off_timeout") || is("off_domain_stuck"))
            assert(strstr(log_text, "power-off unconfirmed"));
        else
            assert(strstr(log_text, !strncmp(scenario,"g6_",3) ? "GPU G1/G6 probe finished" : !strncmp(scenario,"g5_",3) ? "GPU G1/G5 probe finished" : csf_case() ? "GPU G1/G3 done" : "GPU G1 done"));
    }
    if (!strncmp(scenario, "g2_", 3) || csf_case()) {
        if (is("g2_active") || is("g2_shader_busy") || is("g2_unknown_gpu"))
            assert(!resets && !l2_on && !l2_off);
        else if (is("g2_reset_timeout") || is("g2_power_lost") || csf_blocked())
            assert(resets == 1 && !l2_on && !l2_off);
        else assert(resets == 1 && l2_on == 1 && l2_off == 1);
        if (is("g2_success")) assert(strstr(log_text, "L2 power-off confirmed=1"));
        if (is("g2_l2_stuck")) assert(strstr(log_text, "L2 power-off confirmed=0"));
    } else assert(!resets && !l2_on && !l2_off);
    assert(csf_calls == (unsigned)(csf_case() && !csf_blocked()));
    if (!transmissions) assert(!memcmp(shared, initial_shared, sizeof(shared)));
    assert(!strstr(log_text, "CSF jobs submitted"));
    return 0;
}
'''


class PearlGpuebTests(unittest.TestCase):
    def test_lk_handoff_owns_isolated_page_and_checks_live_registers(self):
        harness = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <lk/adt.h>
#include <lk/fdt.h>
#include <lk/xnu.h>
#include "devices/mediatek/xiaomi-pearl/gpu.c"
__asm__(".globl __image_start\n.set __image_start,shared-16384\n"
        ".globl __image_end\n.set __image_end,shared+32768\n");
static int mode;
int lk_fdt_visit(const struct lk_fdt *tree, lk_fdt_visitor visitor, void *data)
{
    static const unsigned char base[] = {0,0,0,0,0x7c,0x20,0,0};
    static const unsigned char size[] = {0,0,0,0,0,0x20,0,0};
    static const unsigned char reserved[] = {0,0,0,0,0x7c,0x20,0,0,0,0,0,0,0,0x20,0,0};
    static const unsigned char index[] = {0,0,0,0,0,0,0x10,0};
    static const unsigned char name[] = "MEM_ID_GPUFREQ";
    static const struct lk_fdt_event events[] = {
        {LK_FDT_NODE_BEGIN, 1, "soc", NULL, 0},
        {LK_FDT_NODE_BEGIN, 2, "gpueb@13c00000", NULL, 0},
        {LK_FDT_PROPERTY, 2, "gpueb_mem_addr", base, sizeof(base)},
        {LK_FDT_PROPERTY, 2, "gpueb_mem_size", size, sizeof(size)},
        {LK_FDT_PROPERTY, 2, "gpueb_mem_table", index, sizeof(index)},
        {LK_FDT_PROPERTY, 2, "gpueb_mem_name_table", name, sizeof(name)},
        {LK_FDT_NODE_BEGIN, 1, "reserved-memory", NULL, 0},
        {LK_FDT_NODE_BEGIN, 2, "mblock-38-me_GPUEB_SHARED", NULL, 0},
        {LK_FDT_PROPERTY, 2, "reg", reserved, sizeof(reserved)},
        {LK_FDT_PROPERTY, 2, "no-map", NULL, 0},
    };
    assert(tree);
    for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
        int error = visitor(&events[i], data);
        if (error) return error;
    }
    return 0;
}
int lk_fdt_identity_bus_resources(const struct lk_fdt *tree, const char *bus,
    struct lk_fdt_resource_request *req)
{
    static const struct lk_memory_range banks[] = {
        {0x13c40000, 0x22000}, {0x13c5fd80, 0x280}, {0x13c62004, 4},
        {0x13c62074, 4}, {0x13c62000, 4}, {0x13c62078, 4},
    };
    assert(tree && !strcmp(bus, "soc") && req->capacity == 6 &&
           req->first_address == 0x13c40000 && !strcmp(req->compatible, "mediatek,gpueb"));
    memcpy(req->ranges, banks, sizeof(banks));
    req->count = mode == 2 ? 5 : 6;
    if (mode == 3) req->ranges[1].base = 0x4b09fd80;
    if (mode == 4) req->ranges[0].size = 0x1000;
    return mode == 1 ? -1 : 0;
}
int main(void)
{
    static unsigned char adt[4096];
    struct lk_fdt tree = {0};
    static const struct lk_memory_map map = {.reserved = {{0x7c200000, 0x200000}}, .reserved_count = 1};
    struct lk_xnu_environment env = {.tree = &tree, .memory_map = &map};
    for (mode = 0; mode <= 4; ++mode) {
        struct lk_adt_writer w;
        lk_u32 bytes, length;
        const void *value;
        memset(shared, 0x5a, sizeof(shared));
        assert(!lk_adt_init(&w, adt, sizeof(adt)) && !lk_adt_begin(&w, "device-tree"));
        assert(!lk_device_xnu_gpu(&w, &env) && !lk_adt_end(&w) && !lk_adt_finish(&w, &bytes));
        int found = lk_adt_lookup(adt, bytes, "/yukino-gpu", "handoff", &value, &length);
        if (mode) {
            assert(found == -2 && shared[0] == 0x5a);
            continue;
        }
        lk_u64 h[6], owner[2];
        assert(!found && length == sizeof(h));
        memcpy(h, value, sizeof(h));
        assert(h[0] == 1 && h[1] == (uintptr_t)shared && !(h[1] & 16383) &&
               h[2] == 16384 && h[3] == 4096 && h[4] == 16 && h[5] == 188);
        for (unsigned i = 0; i < sizeof(shared); ++i) assert(!shared[i]);
        assert(!lk_adt_lookup(adt, bytes, "/yukino-gpu", "owner-image", &value, &length));
        assert(length == sizeof(owner));
        memcpy(owner, value, sizeof(owner));
        assert(h[1] >= owner[0] && h[1] + h[2] <= owner[0] + owner[1]);
        lk_u64 stock[2];
        assert(!lk_adt_lookup(adt, bytes, "/yukino-gpu", "stock-gpufreq", &value, &length));
        assert(length == sizeof(stock));
        memcpy(stock, value, sizeof(stock));
        assert(stock[0] == 0x7c200000 && stock[1] == 0x200000);
    }
    return 0;
}
'''
        directory = ROOT / "out/tests/pearl-gpueb"
        directory.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=directory) as temporary:
            fixture = Path(temporary) / "handoff.c"
            binary = Path(temporary) / "handoff-test"
            fixture.write_text(harness)
            result = subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall",
                                     "-Wextra", "-Werror", "-fsanitize=address,undefined", "-g",
                                     "-I" + str(ROOT), "-I" + str(ROOT / "application/include"),
                                     str(fixture), str(ROOT / "application/xnu/adt.c"),
                                     "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_mailbox_protocol_power_ownership_and_hardware_access_gates(self):
        source = (ROOT / "devices/mediatek/xiaomi-pearl/xnu_gpueb.c").read_text()
        source = "\n".join(line for line in source.splitlines()
                           if not line.startswith("#include"))
        directory = ROOT / "out/tests/pearl-gpueb"
        directory.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=directory) as temporary:
            fixture = Path(temporary) / "gpueb.c"
            binary = Path(temporary) / "gpueb-test"
            fixture.write_text(HARNESS.replace("/* actual probe */", source))
            result = subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall",
                                     "-Wextra", "-Werror", "-fsanitize=address,undefined",
                                     "-g", "-I"+str(ROOT/"application/include"), str(fixture), "-o", str(binary)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            scenarios = ("success", "missing", "missing_ram", "truncated", "bad_version", "wrong_rx",
                         "unaligned", "outside_image", "overflow_owner", "overlap_ram", "off",
                         "isolated", "clock_gated", "invalid_spm", "spm_map_failure", "rpc_map_failure",
                         "rpc_invalid", "eb_map_failure", "ctrl_map_failure", "shared_map_failure",
                         "busy_tx", "stale_rx", "invalid_ctrl", "dirty_shared", "init_timeout", "wrong_reply",
                         "tx_stuck", "invalid_status", "initial_owner", "power_rejected", "unexpected_owner",
                         "domain_off", "isolation_after_on", "sram_off", "protection_on", "invalid_id",
                         "off_timeout", "off_domain_stuck", "publish_on_power", "never_publish", "already_on", "rpc_clock_gated",
                         "firmware_profile", "g2_success", "g2_reset_timeout", "g2_power_lost", "g2_l2_timeout",
                         "g2_l2_stuck", "g2_active", "g2_shader_busy", "g2_unknown_gpu",
                         "g3_success", "g3_fail", "g3_retain", "g3_blocked",
                         "g4_success", "g4_fail", "g4_retain", "g4_blocked",
                         "g5_success", "g5_fail", "g5_retain", "g5_blocked",
                         "g6_success", "g6_fail", "g6_retain", "g6_blocked",
                         "trial_ok", "trial_restore_unset", "trial_denied",
                          "trial_other_segment", "trial_thermal_cap", "trial_invalid_table",
                          "opp_ok", "opp_zero", "opp_absent", "opp_bad_index", "opp_bad_freq",
                          "opp_denied", "opp_query_timeout", "opp_commit_timeout", "opp_never_publish")
            for scenario in scenarios:
                with self.subTest(scenario=scenario):
                    result = subprocess.run([str(binary), scenario], capture_output=True, text=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
