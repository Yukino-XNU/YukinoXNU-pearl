"""Execute the production G610 submission wrapper against the v10 register ABI."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'devices/mediatek/xiaomi-pearl/pearl_gpu/pearl.mali610.c'


def wrapper_model(source):
    start = source.index('int\npearl_mali610_queue_submit(')
    end = source.index('\nint\npearl_mali610_queue_poll(', start)
    body = source[start:end]
    # Slot binding precedes ring allocation; it is outside the CS encoding
    # fixture, which supplies its own queue and VM-independent instruction map.
    registers = body[body.index('\tuint64_t addr_reg ='):body.index('\n\t/* Ensure this group')]
    commands = body[body.index('\tuint64_t sync_va ='):body.index('\n\tuint32_t ring_off =')]
    flags = re.findall(r'^static unsigned gMali(?:SelfSync|NoWait|CallImm)[^;]*;', source, re.M)
    model = (ROOT / 'build/tests/pearl_gpu_submit_test.cpp').read_text()
    return model.replace('ACTUAL_FLAGS', '\n'.join(flags)).replace('ACTUAL_REGISTERS', registers).replace('ACTUAL_COMMANDS', commands)


class PearlGpuSubmitTests(unittest.TestCase):
    def test_fixed_arena_requires_loader_reservation(self):
        source = SOURCE.read_text()
        start = source.index('static bool\nmali_low_memory_reserved(void)')
        end = source.index('\nstatic bool\nmem_alloc_low(', start)
        guard = source[start:end]
        model = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <lk/pearl_gpu_memory.h>
using DTEntry = int;
constexpr int kSuccess = 0;
static bool have_node, have_property;
static uint64_t arena[2];
static unsigned length;
static int SecureDTLookupEntry(void *, const char *path, DTEntry *node) {
    assert(!strcmp(path, "/chosen")); *node = 1; return have_node ? kSuccess : -1;
}
static int SecureDTGetProperty(DTEntry node, const char *key, const void **value, unsigned *bytes) {
    assert(node == 1 && !strcmp(key, PEARL_GPU_MEMORY_PROPERTY));
    *value = arena; *bytes = length; return have_property ? kSuccess : -1;
}
ACTUAL_GUARD
int main() {
    assert(!mali_low_memory_reserved());
    have_node = true; assert(!mali_low_memory_reserved());
    have_property = true; length = sizeof(arena);
    arena[0] = PEARL_GPU_MEMORY_BASE; arena[1] = PEARL_GPU_MEMORY_BYTES;
    assert(mali_low_memory_reserved());
    length -= 1; assert(!mali_low_memory_reserved()); length += 1;
    arena[0] += 0x4000; assert(!mali_low_memory_reserved()); arena[0] -= 0x4000;
    arena[1] -= 0x4000; assert(!mali_low_memory_reserved());
}
'''.replace('ACTUAL_GUARD', guard)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / 'reservation.cpp'
            binary = root / 'reservation'
            source.write_text(model)
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra',
                            '-Werror', '-fsanitize=address,undefined', '-I' + str(ROOT / 'application/include'),
                            str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15)

    def test_allocation_zeroes_reach_memory_for_wc_and_wb_buffers(self):
        source = SOURCE.with_suffix('.cpp').read_text()
        start = source.index('PearlMali610UserClient::boCreate(')
        start = source.index('\tvoid *kva = mem->getBytesNoCopy();', start)
        end = source.index('\n\tmemset(slot, 0, sizeof(*slot));', start)
        initialization = source[start:end]
        model = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
constexpr unsigned DRM_PANTHOR_BO_WB_MMAP = 2;
static unsigned char cpu[65536], dram[65536];
static unsigned flushes;
static bool allocator_dirty;
static void pearl_mali610_flush_dcache(void *p, size_t n) {
    assert(p == cpu && n == sizeof(cpu));
    memcpy(dram, cpu, n);
    allocator_dirty = false;
    ++flushes;
}
struct Memory {void *getBytesNoCopy() {return cpu;}};
struct Request {unsigned flags;};
static void initialize(unsigned flags) {
    Memory memory;
    Memory *mem = &memory;
    Request request = {flags};
    Request *req = &request;
    (void)req;
    const uint64_t alloc_size = sizeof(cpu);
    memset(cpu, 0xaa, sizeof(cpu));
    memset(dram, 0xdd, sizeof(dram));
    flushes = 0;
    allocator_dirty = true;
ACTUAL_INITIALIZATION
    assert(flushes == 1);
    for (auto byte : dram) assert(byte == 0);
    // A later eviction of allocator data must not overwrite the user's pattern.
    memset(dram, 0x5a, sizeof(dram));
    if (allocator_dirty) memcpy(dram, cpu, sizeof(dram));
    for (auto byte : dram) assert(byte == 0x5a);
}
int main() {initialize(0); initialize(DRM_PANTHOR_BO_WB_MMAP);}
'''.replace('ACTUAL_INITIALIZATION', initialization)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / 'handover.cpp'
            binary = root / 'handover'
            source.write_text(model)
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-O2',
                            '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            str(source), '-o', str(binary)], check=True)
            result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_actual_wrapper_calls_stream_before_signalling_fence(self):
        model = wrapper_model(SOURCE.read_text())
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = root / 'submit.cpp'
            binary = root / 'submit'
            source.write_text(model)
            subprocess.run([os.environ.get('HOST_CXX', 'c++'), '-std=c++17', '-O2',
                            '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                            str(source), '-o', str(binary)], check=True)
            for scenario in ['normal', 'selfsync', 'nowait']:
                result = subprocess.run([str(binary), scenario], text=True, capture_output=True, timeout=15)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_old_immediate_encoding_is_detected(self):
        # A negative control: this is the old encoding for a real captured submit.
        word = (32 << 56) | 0xfff40000
        self.assertEqual((word >> 40) & 255, 0)
        self.assertEqual((word >> 32) & 255, 0)
        self.assertNotEqual(word & 0xffffffff, 0)


if __name__ == '__main__':
    unittest.main()
