#!/usr/bin/env python3
"""Run XNU's actual aperture placement over slides, including the Pearl panic.

Mapping writes are stubbed; the original PTOV placement and aperture sizing
expressions are compiled from the patched source. No hardware is accessed.
"""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "out/xiaomi-pearl/xnu/linux/source/osfmk/arm64/arm_vm_init.c"


def function(source, name):
    start = source.index("static void\n" + name + "(")
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def main():
    source = SOURCE.read_text()
    assert "ARM64_PHYSMAP_ALIGNMENT_PADDING" in source, "prepare patched native sources first"
    sizing = source[source.index("#define ARM64_PHYSMAP_SLIDE_RANGE"):]
    defines = sizing[:sizing.index("#if defined(YUKINO_EXPERIMENTAL_CLANG)")]
    l1 = re.search(r"unsigned long physmap_l1_entries = (.*);", sizing)[1]
    branch = sizing[sizing.index("/* For large memory systems with no PPL"):]
    end = re.search(r"physmap_end = (.*);", branch)[1]
    harness = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t pmap_paddr_t, vm_map_address_t, vm_size_t;
typedef struct { uint64_t pa, va, len; } ptov_table_entry;
#define PTOV_TABLE_SIZE 8
#define XNU_MONITOR 0
#define PAGE_SIZE 0x4000ULL
#define ARM_PGMASK (PAGE_SIZE - 1)
#define ARM_TT_TWIG_SIZE (1ULL << 25)
#define ARM_TT_TWIG_OFFMASK (ARM_TT_TWIG_SIZE - 1)
#define ARM_TT_L1_SHIFT 36
#define ARM64_GRANULE_ALLOW_BLOCK 1
#define __improbable(x) (x)
#define round_page(x) (((x) + ARM_PGMASK) & ~ARM_PGMASK)
#define ROUND_TWIG(x) (((x) + ARM_TT_TWIG_OFFMASK) & ~ARM_TT_TWIG_OFFMASK)
#define panic(...) abort()
static uint64_t gVirtBase, gPhysBase, physmap_base;
static unsigned ptov_index;
static void arm_vm_page_granular_prot(uint64_t va, uint64_t len,
    uint64_t offset, int a, int b, int c, unsigned granule) {
    (void)a; (void)b; (void)c;
    assert(!(va & ARM_PGMASK) && !(len & ARM_PGMASK));
    uint64_t pa = va - offset - gVirtBase + gPhysBase;
    if (granule & ARM64_GRANULE_ALLOW_BLOCK)
        assert((va & ARM_TT_TWIG_OFFMASK) == (pa & ARM_TT_TWIG_OFFMASK));
}
DEFINES
PLACEMENT
static uint64_t bound(uint64_t real_phys_size) { return BOUND; }
static void reserved_l1(uint64_t real_phys_size, uint64_t slide) {
    const uint64_t VM_MIN_KERNEL_ADDRESS = 0xfffffe0000000000ULL;
    unsigned long physmap_l1_entries = L1;
    uint64_t base = VM_MIN_KERNEL_ADDRESS - (physmap_l1_entries << ARM_TT_L1_SHIFT);
    assert(base + slide + real_phys_size + ARM64_PHYSMAP_ALIGNMENT_PADDING
        <= VM_MIN_KERNEL_ADDRESS);
}
static uint64_t pearl(ptov_table_entry *t, uint64_t base) {
    physmap_base = base; ptov_index = 0; memset(t, 0, sizeof(*t) * PTOV_TABLE_SIZE);
    // xaga48 Mach-O: lowest text 0x7004000, virtual base 0x6000000.
    // Loaded image 0x24b4000 plus LK's 0x14000-byte boot metadata.
    arm_vm_physmap_slide(t, gVirtBase, 0x1004000, 0, 1);
    arm_vm_physmap_slide(t, gVirtBase + 0x24c8000,
        0x2fc000000ULL - 0x24c8000, 0, 1);
    return t[1].va + t[1].len;
}
int main(void) {
    ptov_table_entry t[PTOV_TABLE_SIZE];
    gVirtBase = 0xfffffe0006000000ULL; gPhysBase = 0x44000000;
    uint64_t base = 0xfffffdf0264fc000ULL, size = 0x2fc000000ULL;
    uint64_t last = pearl(t, base), old_end = base + size;
    const uint64_t bad = 0xfffffdf322614000ULL;
    assert(last == 0xfffffdf324000000ULL);
    assert(last - old_end == 0x1b04000);
    assert(bad - old_end == 0x118000);
    assert(bad >= t[1].va && bad + 4 <= last);
    uint64_t pa = t[1].pa + bad - t[1].va;
    assert(pa >= gPhysBase && pa + 4 <= gPhysBase + size);
    assert(bad + 4 <= bound(size));
    // New aperture bound must cover the complete mapped last page.
    assert(last <= bound(size));
    assert(last - PAGE_SIZE + PAGE_SIZE <= bound(size));
    unsigned old_fail = 0, count = 0;
    for (uint64_t slide = 0; slide < ARM64_PHYSMAP_SLIDE_RANGE; slide += PAGE_SIZE) {
        base = 0xfffffdf000000000ULL + slide;
        last = pearl(t, base);
        old_fail += last > base + size;
        assert(last <= bound(size));
        reserved_l1(size, slide);
        // L1 reservation remains sufficient at an L1 boundary crossing.
        reserved_l1((1ULL << ARM_TT_L1_SHIFT) - ARM64_PHYSMAP_SLIDE_RANGE
            - ARM64_PHYSMAP_ALIGNMENT_PADDING / 2, slide);
        ++count;
    }
    assert(old_fail > 0);
    // Exercise all eight PTOV slots with maximal per-entry alignment gaps.
    for (unsigned granule = 0; granule <= 1; ++granule) {
        physmap_base = 0xfffffdf000004000ULL; ptov_index = 0;
        uint64_t bytes = 0;
        for (unsigned i = 0; i < PTOV_TABLE_SIZE; ++i) {
            uint64_t orig = gVirtBase + (i * 2 + 1) * ARM_TT_TWIG_SIZE;
            arm_vm_physmap_slide(t, orig, PAGE_SIZE, 0, granule);
            bytes += PAGE_SIZE;
        }
        last = t[PTOV_TABLE_SIZE - 1].va + t[PTOV_TABLE_SIZE - 1].len;
        assert(last <= bound(bytes));
        if (!granule) assert(last == physmap_base + bytes);
    }
    printf("physmap PASS: photo VA maps to valid PA=%#llx; slides=%u old-bound-failures=%u; eight-entry/page/L1 checks PASS\n",
        (unsigned long long)pa, count, old_fail);
}
'''
    harness = (harness.replace("DEFINES", defines)
               .replace("PLACEMENT", function(source, "arm_vm_physmap_slide"))
               .replace("BOUND", end).replace("L1;", l1 + ";"))
    with tempfile.TemporaryDirectory(prefix="pearl-physmap-") as tmp:
        c = Path(tmp) / "physmap.c"
        exe = Path(tmp) / "physmap"
        c.write_text(harness)
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", str(c), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
