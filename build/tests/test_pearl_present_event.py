#!/usr/bin/env python3
"""Exercise the production presentation event with concurrent software producers."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def event_source():
    source = (ROOT / 'application/xnu/kernel_framebuffer.cpp').read_text()
    start = source.index('class PearlPresentEventSource :')
    at = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[at] == '{') - (source[at] == '}')
        at += 1
    return source[start:at] + ';'


HARNESS = r'''
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
using namespace std::chrono_literals;
#define OSDeclareDefaultStructors(name)
static std::atomic<unsigned> live;
struct OSObject { virtual ~OSObject()=default; void release(){delete this;} };
static bool init_success=true;
struct IOEventSource:OSObject {
    using Action=void (*)(OSObject *,...);
    OSObject *owner=nullptr;Action action=nullptr;bool enabled=true;
    std::mutex mutex;std::condition_variable changed;
    bool work=false,stopping=false;
    std::atomic<unsigned> wakeups{0};
    IOEventSource(){++live;}
    ~IOEventSource() override{--live;}
    bool init(OSObject *o,Action a){owner=o;action=a;return init_success;}
    void signalWorkAvailable(){
        std::lock_guard<std::mutex> held(mutex);work=true;++wakeups;changed.notify_all();
    }
    virtual bool checkForWork(){return false;}
    void disable(){enabled=false;}
    void enable(){enabled=true;signalWorkAvailable();}
    void run(){
        std::unique_lock<std::mutex> held(mutex);
        while(!stopping){
            changed.wait(held,[&]{return work||stopping;});
            if(stopping)break;
            work=false;held.unlock();checkForWork();held.lock();
        }
    }
    void stop(){std::lock_guard<std::mutex> held(mutex);stopping=true;changed.notify_all();}
};
ACTUAL_EVENT
struct Owner:OSObject {
    std::array<std::atomic<unsigned>,3> latest{},seen{};
    std::mutex mutex;std::condition_variable changed;
    unsigned calls=0;bool block_first=false,entered=false,released=false;
    std::thread::id action_thread{};
    static void action(OSObject *o,PearlPresentEventSource *){
        auto *s=static_cast<Owner *>(o);
        std::unique_lock<std::mutex> held(s->mutex);
        if(s->calls)assert(s->action_thread==std::this_thread::get_id());
        s->action_thread=std::this_thread::get_id();++s->calls;
        for(unsigned i=0;i<3;++i)s->seen[i]=s->latest[i].load();
        s->entered=true;s->changed.notify_all();
        if(s->block_first&&s->calls==1)s->changed.wait(held,[&]{return s->released;});
    }
};
int main(){
    Owner owner;
    init_success=false;assert(!PearlPresentEventSource::eventSource(&owner,Owner::action));
    assert(live==0);init_success=true;
    {
        auto *event=PearlPresentEventSource::eventSource(&owner,Owner::action);assert(event);
        // A whole burst requires one wake, and disable must not discard pending work.
        event->disable();for(unsigned i=0;i<10000;++i)event->signal();
        assert(event->wakeups==1);event->checkForWork();assert(owner.calls==0);
        event->enable();event->checkForWork();assert(owner.calls==1);
        event->checkForWork();assert(owner.calls==1);event->release();
    }
    {
        Owner busy;busy.block_first=true;
        auto *event=PearlPresentEventSource::eventSource(&busy,Owner::action);
        std::thread consumer([&]{event->run();});event->signal();
        {std::unique_lock<std::mutex> held(busy.mutex);
         assert(busy.changed.wait_for(held,2s,[&]{return busy.entered;}));}
        // Two independent producers race while a composition owns the workloop.
        // Their 64000 requests become one additional wake, with the latest state.
        std::thread a([&]{for(unsigned i=1;i<=32000;++i){busy.latest[0]=i;event->signal();}});
        std::thread b([&]{for(unsigned i=1;i<=32000;++i){busy.latest[1]=i;event->signal();}});
        a.join();b.join();assert(event->wakeups==2);
        {std::lock_guard<std::mutex> held(busy.mutex);assert(busy.calls==1);busy.released=true;}
        busy.changed.notify_all();
        {std::unique_lock<std::mutex> held(busy.mutex);
         assert(busy.changed.wait_for(held,2s,[&]{return busy.calls==2;}));
         assert(busy.seen[0]==32000&&busy.seen[1]==32000);}
        event->stop();consumer.join();event->release();
    }
    {
        Owner racing;auto *event=PearlPresentEventSource::eventSource(&racing,Owner::action);
        std::thread consumer([&]{event->run();});std::array<std::thread,3> producers;
        for(unsigned p=0;p<3;++p)producers[p]=std::thread([&,p]{
            for(unsigned i=1;i<=50000;++i){racing.latest[p]=i;event->signal();
                if(i%137==0)std::this_thread::yield();}
        });
        for(auto &producer:producers)producer.join();
        {std::unique_lock<std::mutex> held(racing.mutex);
         assert(racing.changed.wait_for(held,5s,[&]{return racing.seen[0]==50000&&
             racing.seen[1]==50000&&racing.seen[2]==50000;}));
         assert(racing.action_thread==consumer.get_id());}
        event->stop();consumer.join();event->release();
    }
    assert(live==0);
}
'''


class PresentEventTests(unittest.TestCase):
    def test_coalescing_concurrent_producers_and_workloop_delivery(self):
        with tempfile.TemporaryDirectory(prefix='pearl-present-event-') as directory:
            p = Path(directory)
            (p / 'event.cpp').write_text(HARNESS.replace('ACTUAL_EVENT', event_source()))
            subprocess.run([
                os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-O1', '-g',
                '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-pthread',
                str(p / 'event.cpp'), '-o', str(p / 'event'),
            ], check=True)
            subprocess.run([str(p / 'event')], check=True, timeout=20)


if __name__ == '__main__':
    unittest.main()
