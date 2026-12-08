#!/usr/bin/env python3
"""Exercise production phase parsing with the real frozen frontend timeline writer."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def definition(source, signature):
    start = source.index(signature)
    at = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[at] == '{') - (source[at] == '}')
        at += 1
    return source[start:at]


class MetalPhaseTests(unittest.TestCase):
    def test_real_timeline_cursor_lengths_units_and_failure_boundaries(self):
        frontend = (ROOT / 'out/pearl/malimetal-source/metal-plugin/frontend/NativeBridgeMetalFrontend.mm').read_text()
        record = definition(frontend, 'struct TimelineRecord {') + ';'
        writer = definition(frontend, 'extern "C" size_t native_bridge_metal_timeline(')
        model = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include "phase.h"
RECORD
static constexpr size_t kTimeline=8192;
static TimelineRecord gTimeline[kTimeline];
static uint64_t gTimelineCount;
static std::mutex gCommitLock;
WRITER
static unsigned reads;
static std::vector<std::string> lines;
static size_t read_timeline(uint64_t *cursor,char *out,size_t bytes){
 ++reads;return native_bridge_metal_timeline(cursor,out,bytes);
}
static void log_line(void *,const char *line){
 assert(strlen(line)<PEARL_METAL_LOG_BYTES);lines.emplace_back(line);
}
static void fill(uint64_t count){
 gTimelineCount=count;
 for(uint64_t i=0;i<count;++i){
  TimelineRecord &r=gTimeline[i%kTimeline];r={};
  r.committedUs=1000000+i*10000;r.ageUs=7800;r.startUs=-1;
  r.gpuUs=12300;r.callbackUs=45000;r.passes=2;r.draws=17;r.kpx=2677;
  r.replayUs=6100;r.submitUs=8200;r.scheduledUs=12300;
  r.cpuAtReplay=3;r.cpuAtSubmit=7;
 }
 lines.clear();reads=0;
}
int main(){
 // More than one 200-byte ABI message of raw data: no returned record is lost.
 fill(13);uint64_t cursor=0;
 assert(pearl_metal_phase_drain(&cursor,read_timeline,log_line,nullptr)==10);
 assert(cursor==10 && reads==2 && lines.size()==10);
 assert(lines[0]=="Pearl Metal phase: i=1 t=10000 rep=61 sub=82 sch=123 gpu=123 ctc=450 st=-1 rp=2 dr=17 kpx=2677 cpu=3/7");
 assert(lines[9].find("i=10 t=10900 ")!=std::string::npos);
 lines.clear();reads=0;
 assert(pearl_metal_phase_drain(&cursor,read_timeline,log_line,nullptr)==3);
 assert(cursor==13 && reads==2 && lines.size()==3);
 assert(lines[0].find("i=11 t=11000 ")!=std::string::npos);
 lines.clear();reads=0;
 assert(!pearl_metal_phase_drain(&cursor,read_timeline,log_line,nullptr));
 assert(cursor==13 && reads==1 && lines.empty());

 // The actual frontend leaves a non-fitting record for the next read.
 fill(5);cursor=0;char tiny[8];
 assert(!native_bridge_metal_timeline(&cursor,tiny,sizeof tiny));
 assert(cursor==0 && tiny[0]==0);
 char limited[120];size_t bytes=native_bridge_metal_timeline(&cursor,limited,sizeof limited);
 assert(bytes>0 && bytes<sizeof limited && cursor>0 && cursor<5);
 unsigned records=1;for(size_t i=0;i<bytes;++i)records+=(limited[i]==';');
 assert(cursor==records && limited[bytes]==0);
 struct pearl_metal_phase phase={};
 const char *first_end=strchr(limited,';');
 assert(pearl_metal_phase_parse(limited,first_end?(size_t)(first_end-limited):bytes,&phase));
 assert(phase.age==78 && phase.replay==61 && phase.submit==82 && phase.callback==450);

 // Ring overwrite is visible, with fixed targets and no fabricated old records.
 fill(kTimeline+20);cursor=0;
 assert(pearl_metal_phase_drain(&cursor,read_timeline,log_line,nullptr)==10);
 assert(cursor==30 && reads==2 && lines.size()==11);
 assert(lines[0]=="Pearl Metal phase-gap: lost=20 next=21");
 assert(lines[1].find("i=21 t=12000 ")!=std::string::npos);

 // Sparse diagnostics sample the newest frames, including long sessions.
 fill(1000);cursor=2;
 assert(pearl_metal_phase_recent(&cursor,gTimelineCount,read_timeline,log_line,nullptr)==10);
 assert(cursor==1000 && reads==2 && lines.size()==11);
 assert(lines[0]=="Pearl Metal phase-sample: omitted=988 next=991");
 assert(lines[1].find("i=991 ")!=std::string::npos);
 assert(lines[10].find("i=1000 ")!=std::string::npos);
 lines.clear();reads=0;
 assert(!pearl_metal_phase_recent(&cursor,gTimelineCount,read_timeline,log_line,nullptr));
 assert(lines.empty() && reads==1);
 assert(!pearl_metal_phase_recent(&cursor,0,read_timeline,log_line,nullptr));
 assert(reads==1 && cursor==1000);

 // Missing timestamps stay missing; zero duration is not silently relabelled.
 fill(1);gTimeline[0].gpuUs=0;gTimeline[0].scheduledUs=-1;
 gTimeline[0].cpuAtReplay=-1;gTimeline[0].cpuAtSubmit=-1;cursor=0;
 assert(pearl_metal_phase_drain(&cursor,read_timeline,log_line,nullptr)==1);
 assert(lines[0].find("sch=-1 gpu=0 ctc=450 st=-1")!=std::string::npos);
 assert(lines[0].find("cpu=-1/-1")!=std::string::npos);

 // Every accepted extreme can be formatted without truncating the 200-byte ABI.
 const char *maximum="18446744073709551615 42949672 21474836 42949672 42949672 65535.65535.4294967295 42949672.42949672.21474836.127.127";
 assert(pearl_metal_phase_parse(maximum,strlen(maximum),&phase));
 char exact[PEARL_METAL_LOG_BYTES];
 assert(pearl_metal_phase_format(exact,sizeof exact,UINT64_MAX,&phase));
 char short_line[8];assert(!pearl_metal_phase_format(short_line,sizeof short_line,1,&phase));

 // Delimiters, signed unknowns, range overflow, extra and incomplete fields.
 for(const char *bad:{
  "", "0", "1 1 1 1 1 1.1.1 1.1.1.1", "1 1 1 1 1 1.1.1 1.1.1.1.1 extra",
  "1 1 1 1 1 1.1.1 1.1.1.1.1;", "1 1 -2 1 1 1.1.1 1.1.1.1.1",
  "1 -1 1 1 1 1.1.1 1.1.1.1.1", "1 1 1 1 1 1.1.1 1.1.-2.1.1",
  "1 1 1 1 1 1.1.1 1.1.1.128.1", "1 1 1 1 1 65536.1.1 1.1.1.1.1",
  "1 42949673 1 1 1 1.1.1 1.1.1.1.1", "1 1 21474837 1 1 1.1.1 1.1.1.1.1",
  "18446744073709551616 1 1 1 1 1.1.1 1.1.1.1.1",
  "1 1 1 1 1 1.1.4294967296 1.1.1.1.1", "1 1 1 1 1 1,1.1 1.1.1.1.1",
  "1  1 1 1 1 1.1.1 1.1.1.1.1", "1 1 1 1 1 1.1.1 1.1.1.1.1\n"
 })assert(!pearl_metal_phase_parse(bad,strlen(bad),&phase));
 // A non-NUL span is parsed only within its explicit length.
 const char raw[]={'1',' ','1',' ','1',' ','1',' ','1',' ','1','.','1','.','1',' ','1','.','1','.','1','.','1','.','1'};
 assert(pearl_metal_phase_parse(raw,sizeof raw,&phase));
 assert(!pearl_metal_phase_parse(nullptr,1,&phase));
 assert(!pearl_metal_phase_parse(raw,0,&phase));
 std::string oversized(PEARL_METAL_LOG_BYTES,'1');
 assert(!pearl_metal_phase_parse(oversized.data(),oversized.size(),&phase));

 // A bad record from the real writer is reported and consumed once, not retried.
 fill(1);gTimeline[0].cpuAtReplay=-2;cursor=0;
 assert(pearl_metal_phase_drain(&cursor,read_timeline,log_line,nullptr)==1);
 assert(cursor==1 && lines.size()==1 && lines[0]=="Pearl Metal phase-error: invalid record i=1");
 assert(!pearl_metal_phase_drain(&cursor,read_timeline,log_line,nullptr));
 assert(lines.size()==1);
}
'''.replace('RECORD', record).replace('WRITER', writer)
        with tempfile.TemporaryDirectory(prefix='pearl-metal-phase-') as directory:
            p = Path(directory)
            (p / 'phase.cpp').write_text(model)
            command = [os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-I'+str(ROOT / 'build/pearl-metal'), str(p / 'phase.cpp'), '-pthread', '-o', str(p / 'phase')]
            subprocess.run(command, check=True)
            result = subprocess.run([str(p / 'phase')], capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        print('PASS: actual frontend timeline writer and production parser; complete 200-byte records, units, cursor/overrun, unknown times, bounded drain and malformed data')


if __name__ == '__main__':
    unittest.main()
