#!/usr/bin/env python3
"""Ensure XNU's actual startup selector requests every CPU exactly once."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class CpuStartOrderTests(unittest.TestCase):
    def test_every_boot_cpu_and_partial_started_set(self):
        source = (ROOT / "application/xnu/kernel_cpu.cpp").read_text()
        start = source.index("static unsigned next_start_cpu(")
        end = source.index("\n}\n", start) + 3
        selector = source[start:end]
        harness = r'''
#include <cassert>
#define MAX_CPUS 8
SELECTOR
int main()
{
    for (unsigned count=1; count<=MAX_CPUS; ++count) {
        for (unsigned boot=0; boot<count; ++boot) {
            bool started[MAX_CPUS] = {};
            assert(next_start_cpu(count,boot,started)==boot);
            for (unsigned pass=0; pass<count; ++pass) {
                unsigned cpu=next_start_cpu(count,boot,started);
                assert(cpu<count && !started[cpu]);
                started[cpu]=true;
            }
            for (unsigned cpu=0; cpu<count; ++cpu) assert(started[cpu]);
            assert(next_start_cpu(count,boot,started)==count);
            for (unsigned mask=0; mask<(1U<<count); ++mask) {
                for (unsigned cpu=0; cpu<count; ++cpu) started[cpu]=mask&(1U<<cpu);
                unsigned cpu=next_start_cpu(count,boot,started);
                if (mask==((1U<<count)-1)) assert(cpu==count);
                else {
                    assert(cpu<count && !started[cpu]);
                    if (!started[boot]) assert(cpu==boot);
                }
            }
        }
    }
    bool started[MAX_CPUS]={};
    const unsigned pearl_expected[]={0,1,2,3,4,5,6,7};
    for (unsigned cpu:pearl_expected) {
        assert(next_start_cpu(8,0,started)==cpu);
        started[cpu]=true;
    }
    assert(next_start_cpu(0,0,started)==0);
    assert(next_start_cpu(9,0,started)==9);
    assert(next_start_cpu(8,8,started)==8);
}
'''.replace("SELECTOR", selector)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "order.cpp").write_text(harness)
            subprocess.run([os.environ.get("HOST_CXX", "c++"), "-std=c++11", "-Wall",
                            "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            str(path / "order.cpp"), "-o", str(path / "order")], check=True)
            subprocess.run([str(path / "order")], check=True)


if __name__ == "__main__":
    unittest.main()
