#!/usr/bin/env python3
"""Run the real SMP validation flow against delayed scheduler/IRQ callbacks."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <cstdio>
#include <cstdarg>
typedef int processor_t;
typedef int kern_return_t;
typedef void *timer_call_param_t;
struct cpu_data_t { struct { uint64_t timer_cnt; } cpu_stat; } cpudata[8];
struct node { unsigned cpu_id; } boot_node;
struct ml_topology_info_t { node *boot_cpu; unsigned num_cpus; };
struct timer_call_data_t { void (*fn)(void *,void *); void *arg; };
#define KERN_SUCCESS 0
#define THREAD_CONTINUE_NULL nullptr
#define NSEC_PER_MSEC 1000000
#define TIMER_CALL_SYS_CRITICAL 1
#define TIMER_CALL_LOCAL 2
static const char *scenario;
static unsigned current, boot, cross_calls, timer_calls;
static int binding=-1;
static uint64_t now, fire;
static bool timer_pending;
static timer_call_data_t *timer;
static void (*pending_fn)(void *);
static void *pending_arg;
static unsigned pending_target;
static bool is(const char *s) { return !strcmp(scenario,s); }
static int cpu_number() { return (int)current; }
static cpu_data_t *getCpuDatap() { return &cpudata[current]; }
static bool ml_get_interrupts_enabled() { return !(is("irq_disabled") && current==3); }
static processor_t thread_bind(processor_t p) { int old=binding; binding=p; return old; }
static void thread_block(void *) {
    current=binding<0?boot:(unsigned)binding;
    if (is("wrong_binding") && current==3) current=2;
}
[[noreturn]] static void panic(const char *, ...) { throw std::runtime_error("panic"); }
static void IOLog(const char *, ...) {}
static uint64_t host_counter() { if (!is("frozen_counter")) now+=1000; return now; }
static uint64_t host_frequency() { return is("wrong_frequency") && current==3?999000:1000000; }
static int cpu_xcall(int target,void (*fn)(void *),void *arg) {
    ++cross_calls;
    assert((unsigned)target!=current && !pending_fn);
    if (is("xcall_error") && target==3) return 5;
    pending_fn=fn; pending_arg=arg; pending_target=(unsigned)target;
    return 0;
}
static void clock_interval_to_deadline(unsigned count,unsigned scale,uint64_t *out) {
    assert(count==1 && scale==NSEC_PER_MSEC); *out=now+1000;
}
static void timer_call_setup(timer_call_data_t *call,void (*fn)(void *,void *),void *arg) {
    call->fn=fn; call->arg=arg;
}
static void timer_call_enter(timer_call_data_t *call,uint64_t when,unsigned flags) {
    assert(flags==(TIMER_CALL_SYS_CRITICAL|TIMER_CALL_LOCAL) && !timer_pending);
    ++timer_calls; timer=call; fire=when; timer_pending=true;
}
static void timer_call_cancel(timer_call_data_t *) { timer_pending=false; }
static void host_yield() {
    if (pending_fn && !is("xcall_timeout") && !is("frozen_counter")) {
        unsigned saved=current; current=pending_target;
        if (is("wrong_xcall_cpu") && current==3) current=2;
        auto fn=pending_fn; pending_fn=nullptr; fn(pending_arg); current=saved;
    }
    if (timer_pending && now>=fire && !(is("timer_timeout") && current==3)) {
        unsigned saved=current;
        if (is("wrong_timer_cpu") && current==3) current=2;
        timer_pending=false;
        if (!is("missing_irq_accounting")) ++cpudata[current].cpu_stat.timer_cnt;
        timer->fn(timer->arg,nullptr); current=saved;
    }
}
#define printf IOLog
ACTUAL
int main(int argc,char **argv) {
    assert(argc==2); scenario=argv[1]; boot=is("boot7")?7:0; current=boot;
    boot_node.cpu_id=boot;
    ml_topology_info_t topology={&boot_node,8};
    processor_t processors[]={0,1,2,3,4,5,6,7};
    bool panicked=false;
    try { yukino_smp_validate(&topology,processors); }
    catch (const std::runtime_error &) { panicked=true; }
    bool success=is("success")||is("boot7");
    assert(panicked!=success);
    if (success) {
        assert(binding==-1 && cross_calls==14 && timer_calls==24);
        for (auto &data:cpudata) assert(data.cpu_stat.timer_cnt==3);
    }
}
'''


class SmpProbeTests(unittest.TestCase):
    def test_binding_timer_and_bidirectional_xcall_failures(self):
        source = (ROOT / "application/xnu/kernel_irq.c").read_text()
        source = source.split("/* SMP self-test start:", 1)[1].split("/* SMP self-test end.", 1)[0]
        source = source[source.index("typedef struct"):]
        for name, replacement in [("smp_counter", "host_counter"), ("smp_frequency", "host_frequency")]:
            start = source.index("static uint64_t " + name + "(")
            end = source.index("\n}\n", start) + 3
            source = source[:start] + f"static uint64_t {name}() {{ return {replacement}(); }}\n" + source[end:]
        source = source.replace('__asm__ volatile("yield" ::: "memory");', "host_yield();")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "probe.cpp").write_text(HARNESS.replace("ACTUAL", source))
            subprocess.run([os.environ.get("HOST_CXX", "c++"), "-std=c++11", "-Wall",
                            "-Wextra", "-Werror", "-fsanitize=address,undefined", "-O1",
                            str(path / "probe.cpp"), "-o", str(path / "probe")], check=True)
            for scenario in ["success", "boot7", "wrong_binding", "irq_disabled",
                             "wrong_frequency", "xcall_error", "xcall_timeout",
                             "wrong_xcall_cpu", "timer_timeout", "wrong_timer_cpu",
                             "missing_irq_accounting", "frozen_counter"]:
                with self.subTest(scenario=scenario):
                    subprocess.run([str(path / "probe"), scenario], check=True,
                        timeout=int(os.environ.get("PEARL_HOST_TEST_TIMEOUT", "10")))


if __name__ == "__main__":
    unittest.main()
