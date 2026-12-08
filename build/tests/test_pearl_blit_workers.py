#!/usr/bin/env python3
"""Run the production blit-worker lifecycle with deliberately late threads."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def method(source, name):
    match = re.search(r'(?:void|bool)\s+AppleCLCD::' + name + r'\(', source)
    if not match:
        raise AssertionError('missing production method ' + name)
    at = source.index('{', match.start()) + 1
    depth = 1
    while depth:
        depth += (source[at] == '{') - (source[at] == '}')
        at += 1
    return source[match.start():at]


HARNESS = r'''
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <mutex>
#include <thread>
#include <vector>
using namespace std::chrono_literals;
#define __unused __attribute__((unused))
using wait_result_t = int;
using thread_t = unsigned;
enum { THREAD_NULL=0, KERN_SUCCESS=0, THREAD_UNINT=0 };
struct IOLock { std::mutex mutex; std::condition_variable changed; };
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *lock) { delete lock; }
static void IOLockLock(IOLock *lock) { lock->mutex.lock(); }
static void IOLockUnlock(IOLock *lock) { lock->mutex.unlock(); }
static void IOLockSleep(IOLock *lock, void *, int) {
    std::unique_lock<std::mutex> held(lock->mutex, std::adopt_lock);
    lock->changed.wait(held); held.release();
}
static void IOLockWakeup(IOLock *lock, void *, bool) { lock->changed.notify_all(); }
static void IOLog(const char *, ...) {}
static std::mutex gate_lock;
static std::condition_variable gate_changed;
static bool gate_open;
static unsigned create_limit, created;
static std::vector<std::thread> threads;
static int kernel_thread_start(void (*entry)(void *,wait_result_t), void *arg, thread_t *out) {
    std::lock_guard<std::mutex> held(gate_lock);
    if (created == create_limit) return -1;
    *out = ++created;
    threads.emplace_back([=] {
        { std::unique_lock<std::mutex> locked(gate_lock);
          gate_changed.wait(locked, [] { return gate_open; }); }
        entry(arg,0);
    });
    gate_changed.notify_all(); return KERN_SUCCESS;
}
static void thread_deallocate(thread_t) {}
static void lk_fb_xr10_prepare_maps(unsigned,unsigned,int,int,int,int,unsigned,unsigned) {}
class AppleCLCD {
public:
    static constexpr unsigned kBlitWorkersMax=4;
    struct BlitJob {
        bool isXr10=false;
        unsigned xrW=0,xrH=0;
        int vx=0,vy=0,vw=0,vh=0;
        struct { unsigned width=17,height=29; } dst;
        int changed=0;
        std::array<std::atomic<unsigned>,29> visits{};
        std::array<std::atomic<unsigned>,4> calls{};
    };
    IOLock *fBlitLock=nullptr;
    BlitJob *fBlitJob=nullptr;
    uint32_t fBlitGen=0,fBlitBusy=0,fBlitHelpers=0,fBlitAlive=0,fBlitNextRank=0;
    bool fBlitStop=false;
    static void blitHelperMain(void *,wait_result_t);
    void startBlitHelpers();
    void stopBlitHelpers();
    bool runParallelBlit(BlitJob *);
    void runBlitSlice(BlitJob *job,unsigned rank,unsigned total) {
        assert(total>=1 && total<=4 && rank<total);
        ++job->calls[rank];
        unsigned begin=job->dst.height*rank/total,end=job->dst.height*(rank+1)/total;
        for(unsigned y=begin;y<end;++y) ++job->visits[y];
        __atomic_store_n(&job->changed,1,__ATOMIC_RELEASE);
        std::this_thread::yield();
    }
};
ACTUAL_FUNCTIONS
static void exercise(unsigned helpers,bool delay) {
    { std::lock_guard<std::mutex> held(gate_lock);
      gate_open=!delay; create_limit=helpers; created=0; }
    AppleCLCD fb;
    auto starting=std::async(std::launch::async,[&] { fb.startBlitHelpers(); });
    if(delay && helpers) {
        { std::unique_lock<std::mutex> held(gate_lock);
          assert(gate_changed.wait_for(held,2s,[&] {return created==helpers;})); }
        // Publishing before these deliberately delayed entries would lose job 1.
        assert(starting.wait_for(20ms)==std::future_status::timeout);
        { std::lock_guard<std::mutex> held(gate_lock); gate_open=true; }
        gate_changed.notify_all();
    }
    assert(starting.wait_for(2s)==std::future_status::ready); starting.get();
    assert(fb.fBlitHelpers==helpers && fb.fBlitAlive==helpers);
    assert(fb.fBlitNextRank==helpers);
    for(unsigned iteration=0;iteration<150;++iteration) {
        AppleCLCD::BlitJob job; job.isXr10=iteration&1;
        assert(fb.runParallelBlit(&job));
        for(const auto &row:job.visits) assert(row==1);
        for(unsigned rank=0;rank<4;++rank) assert(job.calls[rank]==(rank<=helpers?1u:0u));
        assert(!fb.fBlitJob && !fb.fBlitBusy);
    }
    fb.stopBlitHelpers();
    for(auto &thread:threads) thread.join();
    threads.clear();
    assert(!fb.fBlitLock && !fb.fBlitAlive && !fb.fBlitHelpers);
}
int main() {
    for(unsigned helpers:{0u,1u,3u}) {
        exercise(helpers,true);
        for(unsigned repeat=0;repeat<8;++repeat) exercise(helpers,false);
    }
}
'''


class BlitWorkerTests(unittest.TestCase):
    def test_late_start_partial_creation_and_repeated_jobs(self):
        source = (ROOT / 'application/xnu/kernel_framebuffer.cpp').read_text()
        functions = '\n'.join(method(source, name) for name in (
            'blitHelperMain', 'startBlitHelpers', 'stopBlitHelpers', 'runParallelBlit'))
        with tempfile.TemporaryDirectory(prefix='pearl-blit-workers-') as directory:
            path = Path(directory)
            (path / 'workers.cpp').write_text(HARNESS.replace('ACTUAL_FUNCTIONS', functions))
            subprocess.run([
                os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-O1', '-g',
                '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-pthread',
                str(path / 'workers.cpp'), '-o', str(path / 'workers'),
            ], check=True)
            subprocess.run([str(path / 'workers')], check=True, timeout=20)


if __name__ == '__main__':
    unittest.main()
