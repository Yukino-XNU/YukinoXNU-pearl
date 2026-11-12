#!/usr/bin/env python3
"""Exercise the actual pstore sink after revoking its bootstrap alias."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

HARNESS = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <stdio.h>
typedef uintptr_t lk_uptr;
typedef uint64_t lk_u64;
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
#define YUKINO_PSTORE_CONSOLE 0x48120000ULL
static unsigned maps, cleans, map_failure;
static unsigned translations, denied_page = UINT32_MAX;
static unsigned char *physical, *runtime;
static int yukino_trace_translation(lk_u64 va, lk_u64 pa, unsigned attr, int write) {
    assert(va == pa && va >= YUKINO_PSTORE_CONSOLE);
    assert(va < YUKINO_PSTORE_CONSOLE + 0x40000 && !(va & 16383));
    assert(attr == 256 && write == 1);
    ++translations;
    return (va - YUKINO_PSTORE_CONSOLE) / 16384 == denied_page ? -1 : 0;
}
static void host_clean(unsigned long addr, unsigned long length) {
    assert(addr >= (uintptr_t)physical);
    assert(addr + length <= (uintptr_t)physical + 0x40000);
    ++cleans;
}
vm_offset_t ml_io_map_wcomb(vm_offset_t address, vm_size_t length) {
    assert(address == YUKINO_PSTORE_CONSOLE && length == 0x40000);
    ++maps;
    /* Equivalent address-lifetime boundary: any subsequent access through
     * the former identity alias is now a real host memory fault. Both
     * aliases map the same file, so bytes survive the transition. */
    assert(!mprotect(physical, length, PROT_NONE));
    return map_failure ? 0 : (uintptr_t)runtime;
}
SOURCE
PROBE
static void *writer(void *arg) {
    char row[16];
    memset(row, 'A' + (uintptr_t)arg, 15);
    row[15] = '\n';
    for (unsigned n=0; n<1000; ++n) yukino_pstore_append(row, sizeof(row));
    return NULL;
}
int main(void) {
    int fd = memfd_create("pstore-fixture", 0);
    assert(fd >= 0 && !ftruncate(fd, YUKINO_PSTORE_LIMIT));
    physical = mmap((void *)(uintptr_t)YUKINO_PSTORE_CONSOLE,
                    YUKINO_PSTORE_LIMIT, PROT_READ|PROT_WRITE,
                    MAP_SHARED|MAP_FIXED_NOREPLACE, fd, 0);
    assert(physical != MAP_FAILED && (uintptr_t)physical == YUKINO_PSTORE_CONSOLE);
    runtime = mmap(NULL, YUKINO_PSTORE_LIMIT, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    assert(runtime != MAP_FAILED);
    yukino_pstore_probe();
    assert(!memcmp(physical+12, "XNU-PROBE-PEARL\n", 16));
    unsigned early_size = ((unsigned *)physical)[2];
    assert(early_size == 16 && cleans > 0);
    assert(translations == 16);
    unsigned probe_cleans = cleans;
    /* A failed translation on ANY page must prevent ALL physical writes.
     * PROT_NONE makes an accidental probe a real host fault, including the
     * case where only the final page lacks a bootstrap mapping. */
    assert(!mprotect(physical, YUKINO_PSTORE_LIMIT, PROT_NONE));
    for (denied_page = 0; denied_page < 16; ++denied_page) {
        pstore_base = physical;
        translations = 0;
        yukino_pstore_probe();
        assert(!pstore_base && translations == denied_page + 1);
        assert(cleans == probe_cleans && ((unsigned *)runtime)[2] == early_size);
        yukino_pstore_stage(0x04);
        assert(((unsigned *)runtime)[2] == early_size);
    }
    denied_page = UINT32_MAX;
    assert(!mprotect(physical, YUKINO_PSTORE_LIMIT, PROT_READ|PROT_WRITE));
    pstore_base = physical;
    yukino_pstore_init();
    assert(maps == 1 && pstore_base == runtime);
    unsigned old_cleans = cleans;
    yukino_pstore_stage(0x65);
    assert(!memcmp(runtime+12+early_size, "65 \n", 4));
    assert(cleans == old_cleans);
    yukino_pstore_init();
    assert(maps == 1); /* Console takeover must reuse the existing mapping. */

    unsigned *header = (unsigned *)runtime;
    header[2] = 0;
    pthread_t threads[8];
    for (uintptr_t n=0; n<8; ++n) assert(!pthread_create(&threads[n], NULL, writer, (void *)n));
    for (unsigned n=0; n<8; ++n) assert(!pthread_join(threads[n], NULL));
    unsigned used = header[2];
    assert(used >= 16 && used <= 8*1000*16 && !(used % 16));
    for (unsigned n=0; n<used; n+=16) {
        char c = runtime[12+n];
        assert(c >= 'A' && c <= 'H');
        for (unsigned j=0; j<15; ++j) assert(runtime[12+n+j] == c);
        assert(runtime[12+n+15] == '\n');
    }
    unsigned char *copy = malloc(used);
    assert(copy);
    memcpy(copy, runtime+12, used);
    yukino_pstore_stage(0x95);
    assert(!memcmp(copy, runtime+12, used)); /* No counters embedded in text. */
    assert(!memcmp(runtime+12+used, "95 \n", 4));
    free(copy);

    unsigned previous = header[2];
    pstore_busy = 1;
    yukino_pstore_append("recursive", 9);
    assert(header[2] == previous && pstore_busy == 1);
    pstore_busy = 0;
    unsigned capacity = YUKINO_PSTORE_LIMIT - 13;
    header[2] = capacity - 3;
    yukino_pstore_append("abcdef", 6);
    assert(header[2] == capacity);
    assert(!memcmp(runtime+12+capacity-3, "abc\0", 4));
    yukino_pstore_append("full", 4);
    assert(header[2] == capacity && !pstore_busy);
    header[2] = UINT32_MAX;
    yukino_pstore_append("bad size", 8);
    assert(header[2] == UINT32_MAX && !pstore_busy);
    header[0] = 0;
    yukino_pstore_append("new", 3);
    assert(header[0] == YUKINO_PSTORE_SIG && header[1] == 0 && header[2] == 3);
    assert(!memcmp(runtime+12, "new\0", 4));

    /* Failed runtime mapping also revokes the physical alias; diagnostics
     * are dropped, with no fallback and no recursive retry/allocation. */
    pstore_runtime_prepared = 0;
    pstore_base = physical;
    map_failure = 1;
    yukino_pstore_init();
    assert(!pstore_base && maps == 2);
    previous = header[2];
    yukino_pstore_stage(0x95);
    yukino_pstore_append("panic", 5);
    yukino_pstore_init();
    assert(header[2] == previous && maps == 2 && !pstore_busy);
    munmap(runtime, YUKINO_PSTORE_LIMIT);
    munmap(physical, YUKINO_PSTORE_LIMIT);
    close(fd);
    puts("pstore alias retirement, concurrent append, bounds and failure checks passed");
}
'''


class PstoreTests(unittest.TestCase):
    def test_retired_alias_concurrency_and_failure_paths(self):
        source = (ROOT / "application/xnu/kernel_trace.c").read_text()
        body = source[source.index("#define YUKINO_PSTORE_BASE"):
                      source.index("extern volatile uint32_t yukino_cpu_stage")]
        a = body.index("static void yukino_dcache_clean(")
        b = body.index("\n}\n", a) + 3
        body = body[:a] + "#define yukino_dcache_clean host_clean\n" + body[b:]
        body = body.replace("static int trace_characters = 1;", "")
        a = source.index("static void yukino_pstore_probe(")
        probe = source[a:source.index("\n}\n", a) + 3]
        # Only privileged barrier/cache leaves are substituted for the host.
        body = re.sub(r'__asm__ volatile\("dsb sy" ::: "memory"\);',
                      '__atomic_thread_fence(__ATOMIC_SEQ_CST);', body)
        harness = HARNESS.replace("\nSOURCE\n", "\n" + body + "\n").replace("\nPROBE\n", "\n" + probe + "\n")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "pstore.c").write_text(harness)
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-pthread",
                            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            str(path / "pstore.c"), "-o", str(path / "pstore")], check=True)
            subprocess.run([str(path / "pstore")], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
