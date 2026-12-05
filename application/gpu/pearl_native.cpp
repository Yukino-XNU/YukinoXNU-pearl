// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pearl adapter: MT6895 GPUEB ownership, shipping CSF firmware and 16KiB CPU pages.
// Derived from Ken-u/Mali; upstream provenance is in pearl-native-source.json.
//
// Mali: the Mali-G610 (Valhall, CSF) of the Rockchip RK3588, brought up step by step. This file holds milestones M0 and M1:
//
//   M0  power: PMU power domain 12, CRU clock gates and clock source, GPU soft reset, identification, L2 power-up
//   M1  the CSF firmware (mali_csffw.bin, carried in the kernel as mali_csffw.inc) in the MCU's address space (AS 0, a hand-built AArch64
//       4 KiB page table), MCU start, the global interface read out and a ping / configuration handshake
//   M2  (next) one command-stream queue, one compute job that writes memory
//   M3  (next) the IOKit user client and the Darwin back end of Mesa's PanVK
//
// Everything is derived from two open sources: the vendor kernel's drivers/soc/rockchip/pm_domains.c (how the RK3588 turns a power domain
// on: the PMU registers at 0xfd8d8000, written with a write-mask in the upper half-word) and the Linux Panthor driver
// (drivers/gpu/drm/panthor, "GPL-2.0 or MIT": register map and reset sequence). Nothing is copied; the register numbers are facts.
//
// How it was found (U-Boot, 2026-10-28, board in 'power domain off' state):
//   PMU 0x14c bit 0 = 1 (domain 12 off), 0x290 bit 1 = 0 (off), 0x118 / 0x120 bit 0 = 1 (idle/ack, because off);
//   write 0x14c = 0x00010000 -> 0x14c bit 0 = 0, 0x290 bit 1 = 1, idle and ack drop to 0; then the GPU registers answer:
//   GPU_ID 0xa8670005 = Mali-G610 (arch 10.8.6, product 7), SHADER_PRESENT 0x00050005 (4 cores), L2 1, TILER 1, STACK_PRESENT 0x55.
//
// Boot-args: mali=1       M0 only (default off: a wrong poke at an unpowered domain can hang the bus; the watchdog recovers it)
//            mali=2       M0 and M1 (load the firmware, start the MCU)
//            mali-div=N   clk_gpu_src divider minus one (default 5: GPLL 1188 MHz / 6 = 198 MHz, what the vendor tree assigns)
//            mali-l2=0    skip the L2 power-up test
//            mali-skipslot=M  a mask of CSG slots no group is put into
#include <IOKit/IOLib.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/cpu_number.h>
#include <kern/task.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include <lk/mali_uapi.h>
#include <lk/pearl_native.h>
#include <lk/pearl_gpu_readback.h>
#include <lk/pearl_csf.h>
#include <lk/pearl_clear.h>
#include <mach/vm_param.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
// The display driver's GPU hand-off (drivers/GopFramebuffer/NativeGOPPresenter.cpp, linked with the display archive only): the render server's
// presenter reaches it through its connection to this driver, because the sandbox lets it open the accelerator and not the presenter's service.
// Weak fallbacks keep a kernel that links this driver without the display archive linkable; the display driver's strong definitions replace them.
extern "C" __attribute__((weak)) IOReturn native_gop_handoff_call(uint32_t, task_t, const void *, size_t, void *, size_t) { return kIOReturnUnsupported; }
extern "C" __attribute__((weak)) IOMemoryDescriptor *native_gop_handoff_memory(void) { return nullptr; }
// patches/xnu/evb10-thread-sample.patch (osfmk/kern/bsd_kern.c): whether a task's address range belongs to a file (a vnode pager). The weak fallback is for
// a kernel without that patch: nothing is then copied.
extern "C" __attribute__((weak)) boolean_t evb10_range_is_file_backed(task_t, uint64_t, uint64_t) { return 0; }

namespace {

// Pearl power/reset is owned by MT6895 GPUEB, never RK3588 PMU/CRU.
constexpr uint64_t kGpuPhys = 0x13000000ULL;
constexpr uint32_t kGpuMapSize = 0x200000;
enum : uint32_t { kPmuReq = 0x10c, kPmuAck = 0x118, kPmuIdle = 0x120, kPmuPwr = 0x14c, kPmuRepair = 0x290 };

// CRU: CLKSEL_CON(158) = 0x578 is clk_gpu_src (mux bits 7:5: GPLL, CPLL, AUPLL, NPLL, SPLL; divider bits 4:0);
// CLKGATE_CON(66) = 0x908 bit 1 clk_gpu_src, bit 4 clk_gpu, bit 6 clk_gpu_coregroup, bit 7 clk_gpu_stacks (1 = gated).
enum : uint32_t { kCruSel158 = 0x578, kCruGate66 = 0x908 };

// GPU registers (Panthor's panthor_regs.h)
enum : uint32_t {
  kGpuId = 0x0, kL2Features = 0x4, kCoreFeatures = 0x8, kTilerFeatures = 0xc, kMemFeatures = 0x10, kMmuFeatures = 0x14, kAsPresent = 0x18,
  kCsfId = 0x1c, kIntRaw = 0x20, kIntClear = 0x24, kIntMask = 0x28, kIntStat = 0x2c, kCmd = 0x30, kStatus = 0x34,
  kThreadMax = 0xa0, kThreadFeatures = 0xac, kShaderPresent = 0x100, kTilerPresent = 0x110, kL2Present = 0x120,
  kShaderReady = 0x140, kTilerReady = 0x150, kL2Ready = 0x160, kL2PwrOn = 0x1a0, kL2PwrTrans = 0x220,
  kCoherencyFeatures = 0x300, kStackPresent = 0xe00, kMcuControl = 0x700, kMcuStatus = 0x704,
};
constexpr uint32_t kSoftReset = 1u | (1u << 8), kIrqResetCompleted = 1u << 8;

volatile uint32_t *gGpu;
int (*gPowered)(void *);
void *gPowerCookie;
bool gPoisoned; // Uncertain hardware state quarantines every DMA allocation until reboot.
unsigned gLevel;   // mali

inline uint32_t gpu(uint32_t off) { return gPowered && gPowered(gPowerCookie) ? gGpu[off / 4] : UINT32_MAX; }
inline void gpuWrite(uint32_t off, uint32_t value) { if (!gPowered || !gPowered(gPowerCookie)) return; gGpu[off / 4] = value; __asm__ volatile("dsb sy" ::: "memory"); }

// Poll with a time limit; true when the condition came true. Each step 10 microseconds.
template <typename Condition> bool waitUs(unsigned limit, Condition done) {
  for (unsigned t = 0; t <= limit; t += 10) {
    if (gPowered && !gPowered(gPowerCookie)) {gPoisoned=true;return false;}
    if (done()) return true;
    IODelay(10);
  }
  return false;
}

bool softReset() {
  gpuWrite(kIntClear, 0xffffffffu);
  gpuWrite(kCmd, kSoftReset);
  if (!waitUs(100000, [] { return (gpu(kIntRaw) & kIrqResetCompleted) != 0; })) {
    printf("mali: soft reset did not complete (raw %#x status %#x)\n", gpu(kIntRaw), gpu(kStatus));
    return false;
  }
  gpuWrite(kIntClear, kIrqResetCompleted);
  return true;
}

void identify() {
  const uint32_t id = gpu(kGpuId);
  printf("mali: GPU_ID %#x = arch %u.%u.%u product %u version %u.%u status %u%s\n", id, id >> 28, (id >> 24) & 0xf, (id >> 20) & 0xf,
         (id >> 16) & 0xf, (id >> 12) & 0xf, (id >> 4) & 0xff, id & 0xf, (id >> 16) == 0xa867 ? " (Mali-G610)" : " (NOT the expected Mali-G610 0xa867)");
  printf("mali: L2 features %#x core %#x tiler %#x mem %#x mmu %#x (va %u bits, pa %u bits) as present %#x csf id %#x\n", gpu(kL2Features),
         gpu(kCoreFeatures), gpu(kTilerFeatures), gpu(kMemFeatures), gpu(kMmuFeatures), gpu(kMmuFeatures) & 0xff, (gpu(kMmuFeatures) >> 8) & 0xff,
         gpu(kAsPresent), gpu(kCsfId));
  printf("mali: present: shader %#x tiler %#x l2 %#x stack %#x; threads %u features %#x; coherency features %#x\n", gpu(kShaderPresent),
         gpu(kTilerPresent), gpu(kL2Present), gpu(kStackPresent), gpu(kThreadMax), gpu(kThreadFeatures), gpu(kCoherencyFeatures));
  printf("mali: MCU control %#x status %#x, GPU status %#x, irq raw %#x\n", gpu(kMcuControl), gpu(kMcuStatus), gpu(kStatus), gpu(kIntRaw));
}

// The NoC's bandwidth and priority registers of the GPU's four AXI masters and of the VOP's two (Arteris QoS generator: +0x8 priority, +0xc mode, +0x10
extern "C" void pmap_set_cache_attributes(unsigned int pn, unsigned int attributes);

// This VMAPPLE kernel's flush_dcache/FlushPoC_DcacheRegion assume coherent
// Apple hardware. MT6895 GPU DMA is not coherent. Drain allocator zeroes while
// the canonical view is still WB, before any alias becomes Normal-NC; a late
// dirty WB eviction would otherwise overwrite live page tables or GPU output.
void cpuDmaDrain(void *address, size_t size) {
  if (!size) return;
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  const uintptr_t begin = reinterpret_cast<uintptr_t>(address) & ~(line - 1);
  const uintptr_t end = reinterpret_cast<uintptr_t>(address) + size;
  __asm__ volatile("dsb sy" ::: "memory");
  for (uintptr_t at = begin; at < end; at += line)
    __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}

// GPU-visible memory: physically contiguous below 2^40 (the GPU's output address width), 4 KiB aligned, Normal non-cacheable for the CPU
// (VM_WIMG_WCOMB = 0x6; the GPU of this SoC is not cache coherent: coherency features read 0). Unaligned accesses, which memcpy does,
// are not allowed on Device memory. Allocate WB first so allocator dirt can be
// explicitly drained, then convert every owned CPU page before initialization.
struct Mem {
  IOBufferMemoryDescriptor *md;
  uint8_t *kva;
  uint64_t pa;
  size_t size;             // GPU-visible length (4 KiB units), not CPU allocation padding
  IOMemoryMap *mapping = nullptr; // explicit Normal-NC view; descriptor retains physical ownership
};

bool memAlloc(Mem &m, size_t size) {
  if (!size || size > SIZE_MAX - PAGE_MASK) return false;
  const size_t gpuSize=(size+0xfff)&~static_cast<size_t>(0xfff);
  size = (size + PAGE_MASK) & ~static_cast<size_t>(PAGE_MASK);
  IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) | kIOMemoryPhysicallyContiguous,
      size, 0x000000fffffff000ULL);
  if (!md) {
    static unsigned failures;
    if (failures++ < 16) printf("mali: no physically contiguous memory for %lu bytes\n", static_cast<unsigned long>(size));
    return false;
  }
  if (md->prepare() != kIOReturnSuccess) { md->release(); return false; }
  IOByteCount length = 0;
  const uint64_t pa = md->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
  uint8_t *kva = static_cast<uint8_t *>(md->getBytesNoCopy());
  if (!kva || !pa || length < size || (pa & PAGE_MASK)) { (void)md->complete(); md->release(); return false; }
  cpuDmaDrain(kva, size);
  for (uint64_t off = 0; off < size; off += (1UL << PAGE_SHIFT)) pmap_set_cache_attributes(static_cast<unsigned int>((pa + off) >> PAGE_SHIFT), 0x6U);
  __asm__ volatile("dsb sy\n\tisb" ::: "memory");
  IOMemoryMap *mapping=md->createMappingInTask(kernel_task,0,kIOMapAnywhere|kIOMapWriteCombineCache);
  if(!mapping || !mapping->getVirtualAddress() || mapping->getLength()<size){
    if(mapping)mapping->release();
    for(uint64_t off=0;off<size;off+=(1UL<<PAGE_SHIFT))pmap_set_cache_attributes(static_cast<unsigned int>((pa+off)>>PAGE_SHIFT),0x2U);
    (void)md->complete();md->release();return false;
  }
  kva=reinterpret_cast<uint8_t *>(mapping->getVirtualAddress());
  memset(kva, 0, size);
  __asm__ volatile("dsb sy" ::: "memory");
  m.md = md; m.kva = kva; m.pa = pa; m.size = gpuSize; m.mapping=mapping;
  return true;
}

// ---- the MCU's page table: AArch64 stage 1, 4 KiB granule, 48 bit, four levels, as Linux's io-pgtable builds it for Panthor.
// Leaf: valid|page (3), AttrIndx[4:2], AP[7:6] (bit 6 = EL0 accessible, bit 7 = read-only), SH[9:8], AF (bit 10), nG (bit 11), XN (bit 54).
constexpr uint64_t kPteTable = 3, kPtePage = 3, kPteUnpriv = 1ull << 6, kPteRdOnly = 1ull << 7, kPteShOs = 2ull << 8, kPteShIs = 3ull << 8, kPteAf = 1ull << 10,
                   kPteNg = 1ull << 11, kPteXn = 1ull << 54;
constexpr unsigned kIdxNc = 0, kIdxCache = 1;   // the MAIR order of io-pgtable-arm: NC 0x44, WBRWA 0xff
// AS_MEMATTR is that MAIR translated by Panthor's mair_to_memattr(): NC entries 0x4c (inner/outer NC, explicit alloc 0), WB 0x9f, INC_OWBRWA 0x9c.
constexpr uint64_t kMemAttr = 0x4c4c4c4c9c4c9f4cULL;

// The tables are handed out of physically contiguous chunks: `pool` first (page 0 is the root table), then `more`, 64 KiB each when it is full.
// Small on purpose: a lot of processes come and go, and after a few minutes the physical memory has no 1 MiB hole left (gpu33: "no memory for the page tables"
// from the fifth client on, with plenty of free pages).
constexpr unsigned kPtMore = 255;
constexpr size_t kPtChunk = 0x10000;
struct Vm {
  Mem pool;
  size_t used;                 // bytes handed out of the newest chunk
  Mem more[kPtMore];
  unsigned moreCount;
};
Vm gMcuVm;   // address space 0 (the MCU's) and the one GPU jobs run in

bool vmInit(Vm &vm, size_t pages) {
  if (!memAlloc(vm.pool, pages * 0x1000)) return false;
  vm.used = 0x1000;
  return true;
}

uint8_t *tableKva(Vm &vm, uint64_t pa) {
  if (pa >= vm.pool.pa && pa < vm.pool.pa + vm.pool.size) return vm.pool.kva + (pa - vm.pool.pa);
  for (unsigned i = 0; i < vm.moreCount; ++i)
    if (pa >= vm.more[i].pa && pa < vm.more[i].pa + vm.more[i].size) return vm.more[i].kva + (pa - vm.more[i].pa);
  return nullptr;
}

uint64_t *ptNew(Vm &vm, uint64_t *pa) {
  Mem *chunk = vm.moreCount ? &vm.more[vm.moreCount - 1] : &vm.pool;
  if (vm.used + 0x1000 > chunk->size) {
    if (vm.moreCount >= kPtMore || !memAlloc(vm.more[vm.moreCount], kPtChunk)) return nullptr;
    chunk = &vm.more[vm.moreCount++];
    vm.used = 0;
  }
  uint64_t *t = reinterpret_cast<uint64_t *>(chunk->kva + vm.used);
  *pa = chunk->pa + vm.used;
  vm.used += 0x1000;
  return t;
}

bool ptMap(Vm &vm, uint64_t va, uint64_t pa, uint64_t leaf) {
  uint64_t *table = reinterpret_cast<uint64_t *>(vm.pool.kva);
  for (int level = 0; level < 3; ++level) {
    const unsigned index = (va >> (39 - 9 * level)) & 0x1ff;
    if (level == 2 && (table[index] & 3) == 1) return false;   // a 2 MiB block maps this window: its pages are not ours to map one by one
    if (!(table[index] & 1)) {
      uint64_t childPa;
      if (!ptNew(vm, &childPa)) return false;
      table[index] = childPa | kPteTable;
    }
    table = reinterpret_cast<uint64_t *>(tableKva(vm, table[index] & 0x0000fffffffff000ULL));
    if (!table) return false;
  }
  /* A caller must unmap explicitly. Never hide an overlapping reservation
   * by replacing a live page, including an object's 16 KiB CPU padding. */
  if(table[(va >> 12) & 0x1ff]&1)return false;
  table[(va >> 12) & 0x1ff] = pa | kPtePage | leaf;
  return true;
}

// A 2 MiB block at level 2 (descriptor type 1, the same attribute bits as a page's): one TLB entry where 512 pages took 512, which is what a GPU that
// samples a 93 MiB texture needs (docs/notes.zh-CN.md, "2 MiB blocks"). va and pa are 2 MiB aligned, the window's 512 pages one run of physical memory.
bool ptMapBlock(Vm &vm, uint64_t va, uint64_t pa, uint64_t leaf) {
  uint64_t *table = reinterpret_cast<uint64_t *>(vm.pool.kva);
  for (int level = 0; level < 2; ++level) {
    const unsigned index = (va >> (39 - 9 * level)) & 0x1ff;
    if (!(table[index] & 1)) {
      uint64_t childPa;
      if (!ptNew(vm, &childPa)) return false;
      table[index] = childPa | kPteTable;
    }
    table = reinterpret_cast<uint64_t *>(tableKva(vm, table[index] & 0x0000fffffffff000ULL));
    if (!table) return false;
  }
  // The window holds no mapping (the caller checked the records): a table of cleared pages there is dropped, its page of memory stays with the VM.
  table[(va >> 21) & 0x1ff] = pa | 1 | leaf;
  return true;
}

// A leaf for a buffer the CPU shares with the GPU: not cached on either side (the GPU is not coherent), readable, writable unless told, never executable.
constexpr uint64_t kLeafCached = kPteAf | kPteNg | kPteUnpriv | kPteShIs | (static_cast<uint64_t>(kIdxCache) << 2) | kPteXn;   // write-back, inner shareable
constexpr uint64_t kLeafData = kPteAf | kPteNg | kPteUnpriv | kPteShOs | (static_cast<uint64_t>(kIdxNc) << 2) | kPteXn;

bool vmMap(Vm &vm, uint64_t va, const Mem &mem, uint64_t leaf) {
  for (uint64_t off = 0; off < mem.size; off += 0x1000)
    if (!ptMap(vm, va + off, mem.pa + off, leaf)) return false;
  return true;
}

// ---- firmware sections (the CSF binary format, Panthor's panthor_fw.c): header, then entries; interface entries describe a section
enum : uint32_t {
  kFwMagic = 0xc3f13a6e, kEntryIface = 0,
  kSecRd = 1u << 0, kSecWr = 1u << 1, kSecEx = 1u << 2, kSecCacheMask = 3u << 3, kSecCached = 1u << 3, kSecProt = 1u << 5, kSecShared = 1u << 30, kSecZero = 1u << 31,
};
constexpr uint32_t kSharedVa = 0x04000000;
constexpr unsigned kMaxSections = 16;

struct Section {
  uint32_t flags, vaStart, vaEnd;
  Mem mem;
};
Section gSections[kMaxSections];
unsigned gSectionCount;
Section *gShared;

bool loadFirmware() {
  // Reuse the device-verified Pearl loader, including all five optional trace
  // fixups. xaga52's generic loader skipped those records and the MCU halted.
  struct pearl_csf_plan plan={};
  if (!pearl_csf_native_plan(&plan) || plan.regions > kMaxSections ||
      plan.root != plan.pa || plan.used > plan.bytes || plan.traces != 5) return false;
  gMcuVm.pool=Mem{nullptr,plan.pool,plan.pa,plan.bytes};
  gMcuVm.used=(plan.used+4095)&~size_t(4095);
  gSectionCount=0;gShared=nullptr;
  for (unsigned i=0;i<plan.regions;++i) {
    const pearl_csf_region &r=plan.region[i];
    Section &section=gSections[gSectionCount++];
    section.flags=r.flags;section.vaStart=r.start;section.vaEnd=r.end;
    section.mem=Mem{nullptr,plan.pool+r.offset,plan.pa+r.offset,r.end-r.start};
    if (r.start==kSharedVa) gShared=&section;
  }
  if (!gShared) return false;
  __asm__ volatile("dsb sy" ::: "memory");
  printf("YukinoXNU: GPU G8 Pearl firmware plan root=%llx used=%u traces=%u regions=%u; verified NC mappings\n",
      static_cast<unsigned long long>(plan.root),plan.used,plan.traces,plan.regions);
  return true;
}

// ---- address space 0 belongs to the MCU
enum : uint32_t { kMmuIntRaw = 0x2000, kMmuIntClear = 0x2004, kMmuIntMask = 0x2008, kJobIntRaw = 0x1000, kJobIntClear = 0x1004, kJobIntMask = 0x1008,
                  kDoorbell0 = 0x80000, kGpuFaultStatus = 0x3c, kGpuFaultAddr = 0x40 };
constexpr uint32_t kJobGlobalIf = 1u << 31;
constexpr uint32_t asReg(unsigned as, uint32_t off) { return 0x2400 + (as << 6) + off; }
enum : uint32_t { kAsTranstab = 0x0, kAsMemattr = 0x8, kAsLockaddr = 0x10, kAsCommand = 0x18, kAsFaultStatus = 0x1c, kAsFaultAddress = 0x20, kAsStatus = 0x28, kAsTranscfg = 0x30 };
enum : uint32_t { kAsCmdUpdate = 1, kAsCmdLock = 2, kAsCmdFlushMem = 5 };

bool asReady(unsigned as) {
  bool ready = waitUs(100000, [as] { return (gpu(asReg(as, kAsStatus)) & 1) == 0; });
  if (!ready) gPoisoned = true;
  return ready;
}
bool asCommand(unsigned as, uint32_t cmd) {
  if (!asReady(as)) return false;
  gpuWrite(asReg(as, kAsCommand), cmd);
  return true;
}
void gpuWrite64(uint32_t off, uint64_t value) { gpuWrite(off, static_cast<uint32_t>(value)); gpuWrite(off + 4, static_cast<uint32_t>(value >> 32)); }

bool asEnable(unsigned as, uint64_t transtab) {
  /* Finish NC page-table stores before the MMIO UPDATE can start a walk. */
  __asm__ volatile("dsb sy" ::: "memory");
  // Panthor's panthor_mmu_as_enable(): lock the whole range, flush, program, UPDATE.
  gpuWrite64(asReg(as, kAsLockaddr), 63);   // lock_region(0, ~0): width 64 - 1, start 0
  if (!asCommand(as, kAsCmdLock) || !asCommand(as, kAsCmdFlushMem) || !asReady(as)) { printf("mali: AS%u stuck before enable\n", as); return false; }
  const uint64_t transcfg = 0x41000006ULL; // Pearl kbase: NC PTW, no reserved VA-size bits.
  gpuWrite64(asReg(as, kAsTranstab), transtab);
  const uint64_t memAttr=as==0?0x4c4c4c4c4c4c4c4cULL:kMemAttr;
  gpuWrite64(asReg(as, kAsMemattr), memAttr);
  gpuWrite64(asReg(as, kAsTranscfg), transcfg);
  if (!asCommand(as, kAsCmdUpdate) || !asReady(as)) { printf("mali: AS%u did not take the update\n", as); return false; }
  static unsigned shown;
  if (shown++ < 24)
    printf("mali: AS%u enabled: transtab %#llx transcfg %#llx memattr %#llx\n", as, static_cast<unsigned long long>(transtab), static_cast<unsigned long long>(transcfg),
           static_cast<unsigned long long>(memAttr));
  return true;
}

void addressFaultReport(unsigned as, uint64_t address);
void faultReport() {
  printf("mali: MCU status %u, job irq raw %#x, mmu irq raw %#x, gpu irq raw %#x, gpu fault %#x at %#x%08x\n", gpu(kMcuStatus), gpu(kJobIntRaw), gpu(kMmuIntRaw), gpu(kIntRaw),
         gpu(kGpuFaultStatus), gpu(kGpuFaultAddr + 4), gpu(kGpuFaultAddr));
  for (unsigned as = 0; as < 8; ++as) {
    printf("mali: AS%u fault status %#x address %#x%08x, status %#x\n", as, gpu(asReg(as, kAsFaultStatus)), gpu(asReg(as, kAsFaultAddress) + 4), gpu(asReg(as, kAsFaultAddress)),
           gpu(asReg(as, kAsStatus)));
    if(gpu(asReg(as,kAsFaultStatus)))addressFaultReport(as,
        (static_cast<uint64_t>(gpu(asReg(as,kAsFaultAddress)+4))<<32)|gpu(asReg(as,kAsFaultAddress)));
  }
}

// Make the CPU's page table edits visible to the MMU of an address space that is running: lock everything, flush (which also unlocks).
bool asFlushAll(unsigned as) {
  __asm__ volatile("dsb sy" ::: "memory");
  gpuWrite64(asReg(as, kAsLockaddr), 63);
  return asCommand(as, kAsCmdLock) && asCommand(as, kAsCmdFlushMem) && asReady(as);
}

bool startMcu() {
  gpuWrite(kJobIntClear, 0xffffffffu);
  gpuWrite(kMmuIntClear, 0xffffffffu);
  gpuWrite(kJobIntMask, 0);   // polled
  gpuWrite(kMcuControl, 2);   // MCU_CONTROL_AUTO
  const bool booted = waitUs(1000000, [] { return (gpu(kJobIntRaw) & kJobGlobalIf) != 0; });
  printf("mali: MCU %s (MCU status %u, job irq raw %#x)\n", booted ? "booted: the global interface raised its interrupt" : "did NOT boot", gpu(kMcuStatus), gpu(kJobIntRaw));
  if (!booted) faultReport();
  return booted;
}

// ---- the global interface in the shared section (Panthor's panthor_fw.h): control block at its start, input / output blocks at the addresses it names
struct GlbControl { uint32_t version, features, inputVa, outputVa, groupNum, groupStride, perfcntSize, instrFeatures; };
struct GlbInput { uint32_t req, ackIrqMask, doorbellReq, reserved1, progressTimer, poweroffTimer; uint64_t coreEnMask; };
struct GlbOutput { uint32_t ack, reserved1, doorbellAck, reserved2, haltStatus, perfcntStatus, perfcntInsert; };
struct CsgControl { uint32_t features, inputVa, outputVa, suspendSize, protmSuspendSize, streamNum, streamStride; };
enum : uint32_t { kGlbCfgProgress = 1u << 1, kGlbCfgAlloc = 1u << 2, kGlbCfgPoweroff = 1u << 3, kGlbPing = 1u << 8, kGlbIdleEn = 1u << 10, kGlbIdle = 1u << 26 };

volatile GlbControl *gGlbControl;
volatile GlbInput *gGlbInput;
volatile GlbOutput *gGlbOutput;

void *sharedAt(uint32_t va) {
  if (va < kSharedVa || va > kSharedVa + gShared->mem.size - 4096) return nullptr;
  return gShared->mem.kva + (va - kSharedVa);
}

bool globalInterface() {
  volatile GlbControl *control = reinterpret_cast<volatile GlbControl *>(gShared->mem.kva);
  gGlbControl = control;
  const uint32_t version = control->version;
  printf("mali: CSF interface v%u.%u.%u, features %#x, %u groups (stride %#x), instrumentation features %#x, input %#x output %#x\n", version >> 24, (version >> 16) & 0xff,
         version & 0xffff, control->features, control->groupNum, control->groupStride, control->instrFeatures, control->inputVa, control->outputVa);
  if (version != 0x01010000U || !control->groupNum || control->groupNum > 8 || control->groupStride < 64 || control->groupStride > 4096) { printf("mali: the firmware reports version 0: it did not start\n"); return false; }
  volatile GlbInput *input = static_cast<volatile GlbInput *>(sharedAt(control->inputVa));
  volatile GlbOutput *output = static_cast<volatile GlbOutput *>(sharedAt(control->outputVa));
  if (!input || !output) { printf("mali: the global input / output interface is outside the shared section\n"); return false; }
  gGlbInput = input;
  gGlbOutput = output;
  if (control->groupNum) {
    volatile CsgControl *csg = reinterpret_cast<volatile CsgControl *>(gShared->mem.kva + 0x1000);
    printf("mali: group 0: %u streams (stride %#x), features %#x, suspend buffer %#x\n", csg->streamNum, csg->streamStride, csg->features, csg->suspendSize);
  }
  // Panthor's panthor_fw_init_global_iface(): cores, timers, the acks we want to hear about, three configuration toggles, ring the global doorbell.
  input->coreEnMask = gpu(kShaderPresent);
  uint64_t timerHz;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(timerHz));
  input->poweroffTimer = static_cast<uint32_t>((timerHz * 300 + 1023999999ULL) / 1024000000ULL);               // 10 ms at the arch timer's 24 MHz, in units of 1024 cycles
  input->progressTimer = (5u * 500 * 1024 * 1024) >> 10;
  input->ackIrqMask = kGlbCfgAlloc | kGlbPing | kGlbCfgProgress | kGlbCfgPoweroff | kGlbIdleEn | kGlbIdle;
  const uint32_t toggles = kGlbCfgAlloc | kGlbCfgPoweroff | kGlbCfgProgress | kGlbPing;
  input->req = (input->req & ~toggles) | ((output->ack ^ toggles) & toggles);
  __asm__ volatile("dsb sy" ::: "memory");
  gpuWrite(kDoorbell0, 1);
  const bool acked = waitUs(1000000, [input, output] { return ((input->req ^ output->ack) & toggles) == 0; });
  printf("mali: global interface config + ping %s (req %#x ack %#x, job irq raw %#x, MCU status %u)\n", acked ? "ACKNOWLEDGED" : "NOT acknowledged", input->req, output->ack,
         gpu(kJobIntRaw), gpu(kMcuStatus));
  if (!acked) faultReport();
  return acked;
}

// ---- M2: a group with one queue, a command stream that stores two words, and the CPU reading them back.
// Per-slot interface blocks (Panthor's panthor_fw.h). The firmware reads the inputs and writes the outputs; toggled request bits are answered by toggling the ack.
struct CsControl { uint32_t features, inputVa, outputVa; };
struct CsInput { uint32_t req, config, reserved1, ackIrqMask; uint64_t ringbufBase; uint32_t ringbufSize, reserved2; uint64_t heapStart, heapEnd, ringbufInput, ringbufOutput; };
struct CsOutput {
  uint32_t ack, reserved1[15];
  uint64_t statusCmdPtr;
  uint32_t statusWait, statusReqResource;
  uint64_t statusWaitSyncPtr;
  uint32_t statusWaitSyncValue, statusScoreboards, statusBlockedReason, statusWaitSyncValueHi, reserved2[6], fault, fatal;
  uint64_t faultInfo, fatalInfo;
  uint32_t reserved3[10], heapVtStart, heapVtEnd, reserved4, heapFragEnd;
  uint64_t heapAddress;
};
static_assert(__builtin_offsetof(CsOutput, heapAddress) == 0xd0, "CSF heap address offset");
struct CsgInput {
  uint32_t req, ackIrqMask, doorbellReq, csIrqAck, reserved1[4];
  uint64_t allowCompute, allowFragment;
  uint32_t allowOther, endpointReq, reserved2[2];
  uint64_t suspendBuf, protmSuspendBuf;
  uint32_t config, iterTraceConfig;
};
struct CsgOutput { uint32_t ack, reserved1, doorbellAck, csIrqReq, statusEndpointCurrent, statusEndpointReq, statusState, resourceDep; };
struct RingInput { uint64_t insert, extract; };         // page 0 of the queue's interface memory
struct RingOutput { uint64_t extract; uint32_t active; };  // page 1

enum : uint32_t {
  kCsStateMask = 7, kCsStateStart = 1, kCsExtractEvent = 1u << 4, kCsIdleSyncWait = 1u << 8, kCsIdleEmpty = 1u << 10,
  kCsTilerOom = 1u << 26,
  kCsgStateMask = 7, kCsgStateStart = 1, kCsgStateSuspend = 2, kCsgStateResume = 3, kCsgEndpointConfig = 1u << 4,
};

constexpr uint64_t kDataVa = 0x20010000ULL, kCodeVa = 0x20020000ULL;   // in the GPU's address space (AS1)
// The MCU's AS0: queue interfaces and suspend buffers must sit in the shared region (0x04000000..0x08000000, Panthor's CSF_MCU_SHARED_REGION_*):
// anything above it was seen as address & 0x0fffffff by the firmware (0x10001000 -> a write fault at 0x1000).

// Command stream instructions, 64 bit each, opcode in the top byte (Mesa's v10.xml). r0/r1 hold an address, r2.. data.
constexpr uint64_t csMove48(unsigned dst, uint64_t imm) { return (1ull << 56) | (static_cast<uint64_t>(dst) << 48) | (imm & 0xffffffffffffull); }
constexpr uint64_t csMove32(unsigned dst, uint32_t imm) { return (2ull << 56) | (static_cast<uint64_t>(dst) << 48) | imm; }
constexpr uint64_t csWait(unsigned mask) { return (3ull << 56) | (static_cast<uint64_t>(mask) << 16); }
constexpr uint64_t csStore(unsigned base, unsigned addr, unsigned mask, unsigned offset) {
  return (21ull << 56) | (static_cast<uint64_t>(base) << 48) | (static_cast<uint64_t>(addr) << 40) | (static_cast<uint64_t>(mask) << 16) | (offset & 0xffff);
}
constexpr uint64_t csSetSb(unsigned endpoint, unsigned other) { return (23ull << 56) | endpoint | (other << 4); }
// RUN_COMPUTE: task increment [13:0], task axis [15:14] (0 = X), the four resource selects at 40/42/44/46 (all 0 = the ones just set).
// FLUSH_CACHE2: L2 [3:0], load/store cache [7:4] (1 clean, 3 clean + invalidate), others [11:8] (2 invalidate), latest flush id register [47:40] (a register holding 0 = always flush), signal slot [51:48].
constexpr uint64_t csFlushCaches(unsigned l2, unsigned lsc, unsigned others, unsigned idReg, unsigned signalSlot) {
  return (36ull << 56) | l2 | (lsc << 4) | (others << 8) | (static_cast<uint64_t>(idReg) << 40) | (static_cast<uint64_t>(signalSlot) << 48);
}

// The shader, assembled from shader/store.asm (Mesa's valhall/asm.py): r0 = a value, r2:r3 = an address, store it, end.
// IADD_IMM.i32 rD, 0x0, #imm: byte 0 0xc0 (source 0 = constant 0), bytes 1..4 the immediate, byte 5 0xc0 + D (destination), 0x10, 0x01.




// ========================================================================================================== M3a: contexts, groups, jobs
// The shape of Panthor's uAPI (VM_CREATE / VM_BIND / GROUP_CREATE / GROUP_SUBMIT / syncobj waits), written so the IOKit user client can call it
// as it is: a context owns one address space, a group owns one CSG slot with up to kMaxQueues queues, a job is a CALL to a user command stream
// wrapped in Panthor's own instruction sequence, and it is done when the queue's syncobj counter reaches the job's sequence number.

constexpr unsigned kAsCount = 8, kMaxGroups = 8, kMaxQueues = 4, kCtxPtPages = 16;   // address spaces and CSG slots the hardware has
// What a client sees is not bound to those: a context (Panthor's VM) holds an address space only while one of its groups sits in a CSG slot, and a
// group sits in a slot only while it has work (like Panthor's scheduler, minus the time slicing: a group that is idle gives its slot up when
// another one needs it). So the number of clients is bounded by memory, the number of busy ones by the hardware.
constexpr unsigned kMaxCtx = 48, kMaxGroupObjs = 64, kNoSlot = ~0u;
constexpr uint64_t kKernelVaBase = 0x7ff000000000ULL;   // kernel-chosen objects (rings, syncobjs) live below 2^47, away from what a client maps
constexpr uint32_t kMcuSharedEnd = kSharedVa + 0x04000000;
constexpr unsigned kJobSlots = 16, kJobBytes = kJobSlots * 8;   // Panthor pads every job to two cache lines

void memFree(Mem &m) {
  if (gPoisoned) return;
  if (!m.md) return;
  if(m.mapping){m.mapping->release();m.mapping=nullptr;}
  for (uint64_t off = 0; off < m.size; off += (1UL << PAGE_SHIFT)) pmap_set_cache_attributes(static_cast<unsigned int>((m.pa + off) >> PAGE_SHIFT), 0x2U);   // VM_WIMG_DEFAULT
  __asm__ volatile("dsb sy\n\tisb" ::: "memory");
  (void)m.md->complete();
  m.md->release();
  m.md = nullptr; m.kva = nullptr; m.pa = 0; m.size = 0;
}

// Turn the 2 MiB block at `slot` of a level-2 table into a table of its 512 pages (same attributes), so a part of it can go. Without memory for the table
// the whole block goes (what stays of the buffer then faults for the GPU: better than a stale mapping of pages the buffer no longer owns).
void blockSplit(Vm &vm, uint64_t *l2, unsigned slot) {
  const uint64_t e = l2[slot];
  uint64_t tablePa;
  uint64_t *t = ptNew(vm, &tablePa);
  if (!t) { l2[slot] = 0; return; }
  const uint64_t base = e & 0x0000ffffffe00000ULL, attrs = (e & ~0x0000ffffffe00000ULL & ~3ULL) | kPtePage;
  for (unsigned i = 0; i < 512; ++i) t[i] = (base + static_cast<uint64_t>(i) * 0x1000) | attrs;
  l2[slot] = tablePa | kPteTable;
}

void vmUnmap(Vm &vm, uint64_t va, size_t size) {
  for (uint64_t off = 0; off < size;) {
    const uint64_t v = va + off;
    uint64_t *table = reinterpret_cast<uint64_t *>(vm.pool.kva);
    uint64_t step = 0x1000;
    for (int level = 0; table && level < 3; ++level) {
      const unsigned slot = (v >> (39 - 9 * level)) & 0x1ff;
      uint64_t e = table[slot];
      if (level == 2 && (e & 3) == 1) {   // a 2 MiB block: all of it goes when the range covers it, else it becomes pages first
        if (!(v & 0x1fffff) && size - off >= 0x200000) { table[slot] = 0; step = 0x200000; table = nullptr; break; }
        blockSplit(vm, table, slot);
        e = table[slot];
      }
      table = (e & 1) ? reinterpret_cast<uint64_t *>(tableKva(vm, e & 0x0000fffffffff000ULL)) : nullptr;
    }
    if (table) table[(v >> 12) & 0x1ff] = 0;
    off += step;
  }
}

void vmFree(Vm &vm) {
  if (gPoisoned) return;
  for (unsigned i = 0; i < vm.moreCount; ++i) memFree(vm.more[i]);
  vm.moreCount = 0;
  memFree(vm.pool);
}

// ---- buffer objects the CPU and the GPU share: any physical pages below 2^40 (the page table needs no contiguity), write-combined for the CPU
struct Bo {
  IOMemoryDescriptor *md;
  uint8_t *kva;
  size_t size;
  uint64_t *pages;       // physical address of every 4 KiB page
  unsigned refs;         // the handle, plus one per mapping record
  void *owner;           // the client that made it
  IOMemoryDescriptor *host;   // BO_CREATE_HOST: the caller's wired pages (md, kva stay empty; the caches and the contents are the caller's)
  bool pooled;           // its pages are granules of gBoPool (no memory descriptor of its own to free, no cache attributes to give back)
  unsigned *poolIdx;     // the granules it holds (any of the pool's, not necessarily next to each other)
  unsigned poolCount;
  bool readOnly;         // BO_CREATE_HOST over pages the task maps read-only (a mapped file, a constant segment): the GPU maps them read-only too
  bool hostCopy;         // BO_CREATE_HOST over a file's pages: a copy in pages of its own (see boCreateHost)
};
unsigned gBoLive;
uint64_t gBoContig[2];    // buffer objects of 2 MiB or more: [0] made of one 2 MiB aligned run of physical memory, [1] of whatever pages the allocator had

// ---- a pool of 2 MiB aligned physical memory for the big buffer objects, taken once at start. By the time the first client asks for a texture
// (about 100 s after boot) physical memory is so fragmented that not even one 2 MiB run is left (blk2: every contiguous try failed from 115 s on, the
// 91 MiB wallpaper's too), and the page table could not map 2 MiB blocks. The pool is a set of separate 2 MiB granules (blk3: no run of 128 MiB was to
// be had even at 23 s, 64 MiB was). A client buffer of 2 MiB or more takes free granules of the pool, wherever they are: the CPU side maps them as one
// range list, the GPU side as one 2 MiB block per granule. What the pool has no room for comes from the allocator as before.
constexpr size_t kGranule = 0x200000;
constexpr unsigned kPoolMax = 512;
struct PoolGranule { IOBufferMemoryDescriptor *md; uint8_t *kva; uint64_t pa; uint8_t used; };
struct BoPool { PoolGranule *g; unsigned granules, inUse, peak; } gBoPool;
uint64_t gPoolHits, gPoolMisses;

void boPoolInit() {
  unsigned mib = 0; // No up-front512MiB reservation during bring-up; allocate on demand.
  PE_parse_boot_argn("mali-pool", &mib, sizeof mib);
  unsigned want = mib / 2;
  if (want > kPoolMax) want = kPoolMax;
  if (!want) { printf("mali: buffer pool off\n"); return; }
  PoolGranule *g = IONewZeroData(PoolGranule, want);
  if (!g) return;
  unsigned n = 0, fails = 0;
  while (n < want && fails < 8) {
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) | kIOMemoryPhysicallyContiguous,
        kGranule, 0x000000ffffe00000ULL);
    if (!md) { ++fails; continue; }
    if (md->prepare() != kIOReturnSuccess) { md->release(); ++fails; continue; }
    IOByteCount length = 0;
    const uint64_t pa = md->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    uint8_t *kva = static_cast<uint8_t *>(md->getBytesNoCopy());
    if (!kva || !pa || length < kGranule || (pa & (kGranule - 1))) { (void)md->complete(); md->release(); ++fails; continue; }
    cpuDmaDrain(kva, kGranule);
    for (size_t off = 0; off < kGranule; off += (1UL << PAGE_SHIFT)) pmap_set_cache_attributes(static_cast<unsigned int>((pa + off) >> PAGE_SHIFT), 0x6U);
    g[n++] = PoolGranule{md, kva, pa, 0};
  }
  __asm__ volatile("dsb sy\n\tisb" ::: "memory");
  if (!n) { IODeleteData(g, PoolGranule, want); printf("mali: buffer pool: no 2 MiB aligned run to be had, big buffers use scattered pages\n"); return; }
  gBoPool = BoPool{g, n, 0, 0};
  printf("mali: buffer pool: %u granules of 2 MiB (%u MiB) of 2 MiB aligned physical memory\n", n, n * 2);
}

// `count` free granules (any), marked used and listed in `out`; false if the pool has fewer.
bool boPoolTake(unsigned count, unsigned *out) {
  BoPool &p = gBoPool;
  if (!p.g || p.granules - p.inUse < count) return false;
  unsigned got = 0;
  for (unsigned i = 0; i < p.granules && got < count; ++i)
    if (!p.g[i].used) { p.g[i].used = 1; out[got++] = i; }
  p.inUse += count;
  if (p.inUse > p.peak) p.peak = p.inUse;
  return true;
}

void boFree(Bo *bo) {
  if (gPoisoned) return;
  if (!bo) return;
  if (bo->pooled) { for (unsigned i = 0; i < bo->poolCount; ++i) gBoPool.g[bo->poolIdx[i]].used = 0; gBoPool.inUse -= bo->poolCount; IODeleteData(bo->poolIdx, unsigned, bo->poolCount); }
  if (!bo->host && !bo->pooled) {
    for (size_t off = 0; bo->pages && off < bo->size; off += (1UL << PAGE_SHIFT))
      if (bo->pages[off >> 12]) pmap_set_cache_attributes(static_cast<unsigned int>(bo->pages[off >> 12] >> PAGE_SHIFT), 0x2U);
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
  }
  if (bo->host) { (void)bo->host->complete(); bo->host->release(); }
  if (bo->md) { (void)bo->md->complete(); bo->md->release(); }
  if (bo->pages) IODeleteData(bo->pages, uint64_t, bo->size >> 12);
  IODelete(bo, Bo, 1);
  --gBoLive;
}
void boRelease(Bo *bo) { if (bo && --bo->refs == 0) boFree(bo); }

Bo *boCreate(size_t size, void *owner) {
  size = (size + 0xfff) & ~static_cast<size_t>(0xfff);
  if (!size || size > (1ull << 32)) return nullptr;
  Bo *bo = IONewZero(Bo, 1);
  if (!bo) return nullptr;
  ++gBoLive;
  bo->size = size; bo->refs = 1; bo->owner = owner;
  bo->pages = IONewZeroData(uint64_t, size >> 12);
  // A buffer of 2 MiB or more first tries one 2 MiB aligned run of physical memory, which the page table maps as 2 MiB blocks (ctxMapBo): the GPU's
  // translation of a big texture is then a few entries, not one per 4 KiB. Fragmented memory has no such run: the pages the allocator has will do.
  // mali-contig=0 skips the try.
  static unsigned contigOn = 99;
  if (contigOn == 99) { unsigned v = 1; PE_parse_boot_argn("mali-contig", &v, sizeof v); contigOn = v ? 1 : 0; }
  bool prepared = false;
  if (bo->pages && contigOn && owner && size >= kGranule && gBoPool.g) {
    const unsigned count = static_cast<unsigned>((size + kGranule - 1) / kGranule);
    unsigned *idx = IONewData(unsigned, count);
    IOAddressRange *ranges = IONewData(IOAddressRange, count);
    if (idx && ranges && boPoolTake(count, idx)) {
      size_t left = size;
      for (unsigned i = 0; i < count; ++i, left -= kGranule) {
        const PoolGranule &g = gBoPool.g[idx[i]];
        ranges[i].address = reinterpret_cast<mach_vm_address_t>(g.kva);
        ranges[i].length = left < kGranule ? left : kGranule;
        for (size_t off = 0; off < ranges[i].length; off += 0x1000) bo->pages[(static_cast<size_t>(i) * kGranule + off) >> 12] = g.pa + off;
        memset(g.kva, 0, kGranule);
      }
      bo->md = IOMemoryDescriptor::withAddressRanges(ranges, count, static_cast<IOOptionBits>(kIODirectionInOut), kernel_task);
      if (bo->md && bo->md->prepare() == kIOReturnSuccess) {
        bo->pooled = true; bo->poolIdx = idx; bo->poolCount = count;
        __asm__ volatile("dsb sy" ::: "memory");
        IODeleteData(ranges, IOAddressRange, count);
        ++gPoolHits;
        return bo;
      }
      if (bo->md) { bo->md->release(); bo->md = nullptr; }
      for (unsigned i = 0; i < count; ++i) gBoPool.g[idx[i]].used = 0;
      gBoPool.inUse -= count;
    }
    if (idx) IODeleteData(idx, unsigned, count);
    if (ranges) IODeleteData(ranges, IOAddressRange, count);
    ++gPoolMisses;
  }
  if (bo->pages && contigOn && size >= 0x200000 && !gBoPool.g) {
    bo->md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) | kIOMemoryPhysicallyContiguous,
        size, 0x000000ffffe00000ULL);
    prepared = bo->md && bo->md->prepare() == kIOReturnSuccess;
    if (bo->md && !prepared) { bo->md->release(); bo->md = nullptr; }
    ++gBoContig[prepared ? 0 : 1];
    static unsigned reported;
    if ((!prepared || size >= 0x1000000) && reported < 40) { ++reported; printf("mali: bo of %lu KiB: %s\n", static_cast<unsigned long>(size >> 10), prepared ? "one aligned run" : "no aligned run, scattered pages"); }
  }
  if (!bo->md && bo->pages) bo->md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone), size, 0x000000fffffff000ULL);
  if (!bo->md || (!prepared && bo->md->prepare() != kIOReturnSuccess)) {
    if (bo->md) { bo->md->release(); bo->md = nullptr; }
    boFree(bo);
    return nullptr;
  }
  bo->kva = static_cast<uint8_t *>(static_cast<IOBufferMemoryDescriptor *>(bo->md)->getBytesNoCopy());
  for (size_t off = 0; off < size;) {
    IOByteCount length = 0;
    const uint64_t pa = bo->md->getPhysicalSegment(off, &length, kIOMemoryMapperNone);
    if (!pa || (pa & 0xfff) || length < 0x1000) { boFree(bo); return nullptr; }
    for (IOByteCount in = 0; in + 0x1000 <= length && off < size; in += 0x1000, off += 0x1000) bo->pages[off >> 12] = pa + in;
  }
  if (!bo->kva) { boFree(bo); return nullptr; }
  cpuDmaDrain(bo->kva, (size + PAGE_MASK) & ~static_cast<size_t>(PAGE_MASK));
  for (size_t off = 0; off < size; off += (1UL << PAGE_SHIFT)) pmap_set_cache_attributes(static_cast<unsigned int>(bo->pages[off >> 12] >> PAGE_SHIFT), 0x6U);
  __asm__ volatile("dsb sy\n\tisb" ::: "memory");
  memset(bo->kva, 0, size);
  __asm__ volatile("dsb sy" ::: "memory");
  return bo;
}

static IOByteCount copyFileBackedBo(IOMemoryDescriptor &source, const Bo &copy) {
  if (!copy.pooled)
    return copy.kva ? source.readBytes(0, copy.kva, copy.size) : 0;

  // The pool has one kernel mapping per granule, with no single BO-wide kva.
  IOByteCount copied = 0;
  for (unsigned i = 0; i < copy.poolCount && copied < copy.size; ++i) {
    uint8_t *destination = gBoPool.g[copy.poolIdx[i]].kva;
    if (!destination) break;
    IOByteCount remaining = copy.size - copied;
    IOByteCount length = remaining < kGranule ? remaining : kGranule;
    IOByteCount received = source.readBytes(copied, destination, length);
    copied += received;
    if (received != length) break;
  }
  return copied;
}

// A buffer object over pages of a user task (VK_EXT_external_memory_host): wired for as long as the BO lives, bound by physical address like
// the others. The pages keep whatever cache attributes the task's mapping gave them; nothing is zeroed or remapped.
Bo *boCreateHost(task_t task, uint64_t ptr, uint64_t size, void *owner) {
  static unsigned reported;   // the first few refusals say why (the userland only learns "not importable")
  auto refuse = [&](const char *why, uint64_t a = 0, uint64_t b = 0) -> Bo * {
    if (reported < 24) { ++reported; printf("mali: host bo refused: %s (ptr %#llx size %#llx, %#llx %#llx, live bos %d)\n", why, ptr, size, a, b, (int)gBoLive); }
    return nullptr;
  };
  if (!task || !size || (ptr | size) & 0xfff || size > (1ull << 30) || ptr + size < ptr) return refuse("bad range");
  // Pages of a file (an application's mapped assets, which the render server shares with the application) are copied, not pinned: a pin holds the
  // object's activity count, and the unmap of the file's last mapping waits for it (vm_object_destroy) in the thread that is to retire the GPU work
  // that holds the pin: the render server stopped for good at the first application launch (xnu-probe/runs/t17). What the GPU reads of them is what
  // the file held when the buffer was made; the memory of such a mapping does not change under a reader (the application's own, writable, memory
  // and every IOSurface are not a vnode pager's and are pinned as before).
  if (evb10_range_is_file_backed(task, ptr, size)) {
    Bo *copy = boCreate(static_cast<size_t>(size), owner);
    if (!copy) return refuse("no memory for the copy of a file's pages");
    IOMemoryDescriptor *source = IOMemoryDescriptor::withAddressRange(ptr, size, static_cast<IOOptionBits>(kIODirectionOut), task);
    IOByteCount got = 0;
    if (source && source->prepare() == kIOReturnSuccess) {
      got = copyFileBackedBo(*source, *copy);
      (void)source->complete();
    }
    if (source) source->release();
    if (got != size) { boFree(copy); return refuse("a file's pages not read", got, size); }
    __asm__ volatile("dsb sy" ::: "memory");
    copy->hostCopy = true;
    static unsigned copied;
    if (copied++ < 16) printf("mali: host bo of %#llx bytes at %#llx is a file's: copied, not pinned (%u so far, live bos %d)\n", size, ptr, copied, (int)gBoLive);
    return copy;
  }
  Bo *bo = IONewZero(Bo, 1);
  if (!bo) return refuse("no memory");
  ++gBoLive;
  bo->size = static_cast<size_t>(size); bo->refs = 1; bo->owner = owner;
  bo->pages = IONewZeroData(uint64_t, bo->size >> 12);
  bo->host = bo->pages ? IOMemoryDescriptor::withAddressRange(ptr, size, static_cast<IOOptionBits>(kIODirectionInOut), task) : nullptr;
  if (!bo->host) { const char *why = bo->pages ? "no descriptor" : "no page table"; boFree(bo); return refuse(why); }
  IOReturn prepared = bo->host->prepare();
  if (prepared != kIOReturnSuccess) {
    // Pages the task cannot write (KERN_PROTECTION_FAILURE) are wired for reading, and the GPU gets them read-only.
    const IOReturn first = prepared;
    bo->host->release();
    bo->host = IOMemoryDescriptor::withAddressRange(ptr, size, static_cast<IOOptionBits>(kIODirectionOut), task);
    prepared = bo->host ? bo->host->prepare() : kIOReturnNoMemory;
    if (prepared != kIOReturnSuccess) {
      if (bo->host) bo->host->release();
      bo->host = nullptr;
      boFree(bo);
      return refuse("prepare failed", first, prepared);
    }
    bo->readOnly = true;
  }
  for (size_t off = 0; off < bo->size;) {
    IOByteCount length = 0;
    const uint64_t pa = bo->host->getPhysicalSegment(off, &length, kIOMemoryMapperNone);
    if (!pa || (pa & 0xfff) || length < 0x1000 || pa + length > (1ull << 40)) { boFree(bo); return refuse("physical segment", pa, length); }
    for (IOByteCount in = 0; in + 0x1000 <= length && off < bo->size; in += 0x1000, off += 0x1000) bo->pages[off >> 12] = pa + in;
  }
  return bo;
}

// Panthor's panthor_mmu_as_disable(): flush, then an UPDATE with the translation mode "unmapped".
void asDisable(unsigned as) {
  gpuWrite64(asReg(as, kAsLockaddr), 63);
  if (!(asCommand(as, kAsCmdLock) && asCommand(as, kAsCmdFlushMem) && asReady(as))) { gPoisoned = true; return; }
  gpuWrite64(asReg(as, kAsTranstab), 0);
  gpuWrite64(asReg(as, kAsMemattr), 0);
  gpuWrite64(asReg(as, kAsTranscfg), 1);
  if (!(asCommand(as, kAsCmdUpdate) && asReady(as))) gPoisoned = true;
}

struct MapRec {
  uint64_t va, size, boOffset;
  Bo *bo;
};
constexpr unsigned kMaxHeapsPerCtx = 128, kHeapCtxStride = 64;   // Panthor: MAX_HEAPS_PER_POOL, ALIGN(HEAP_CONTEXT_SIZE 32, the L2 line of 64 bytes)
struct Ctx {
  bool used;
  unsigned id;              // the client's handle: index + 1
  unsigned as;              // the address space it holds now; 0: none (its page tables are all it has)
  unsigned residentGroups;  // groups of it that sit in a CSG slot: the address space stays with it while there are any
  uint64_t lastUse;
  Vm pt;
  uint64_t userVaRange;     // what a client may map: [0, userVaRange); the kernel's own objects live from there up
  uint64_t kernelNext;
  void *owner;              // the client that made it (null: the kernel's own tests)
  MapRec *maps;             // what a client mapped, in no order
  unsigned mapCount, mapCap;
  Bo *heapPool;             // the tiler heap contexts of this address space (Panthor's heap pool): kMaxHeapsPerCtx of kHeapCtxStride bytes
  uint64_t heapPoolVa;
};
Ctx gCtx[kMaxCtx];
Ctx *gAsCtx[kAsCount];     // who holds which address space (0 is the MCU's and never handed out)
uint64_t gUseClock;

void addressFaultReport(unsigned as, uint64_t address) {
  Vm *vm=as==0?&gMcuVm:(gAsCtx[as]?&gAsCtx[as]->pt:nullptr);
  if(!vm)return;
  uint64_t hardware=(static_cast<uint64_t>(gpu(asReg(as,kAsTranstab)+4))<<32)|gpu(asReg(as,kAsTranstab));
  printf("mali: AS%u walk root=%llx hardware=%llx va=%llx\n",as,
      static_cast<unsigned long long>(vm->pool.pa),static_cast<unsigned long long>(hardware),static_cast<unsigned long long>(address));
  uint64_t pa=vm->pool.pa;
  for(unsigned level=0;level<4;++level){
    uint8_t *mapping=tableKva(*vm,pa);if(!mapping){printf("mali: walk level%u table outside owned memory\n",level);break;}
    unsigned slot=(address>>(39-level*9))&511;
    uint64_t entry=reinterpret_cast<volatile uint64_t *>(mapping)[slot];
    printf("mali: walk level%u table=%llx slot=%u pte=%llx\n",level,
        static_cast<unsigned long long>(pa),slot,static_cast<unsigned long long>(entry));
    if((entry&3)!=3 || level==3)break;
    pa=entry&0x0000fffffffff000ULL;
  }
}

// userVaRange 0: the default, everything below the kernel's region.
Ctx *ctxCreate(uint64_t userVaRange = 0, void *owner = nullptr) {
  if (userVaRange > (1ull << 47) || (userVaRange & 0xfff)) return nullptr;
  for (unsigned i = 0; i < kMaxCtx; ++i) {
    Ctx &c = gCtx[i];
    if (c.used) continue;
    memset(&c, 0, sizeof c);
    if (!vmInit(c.pt, kCtxPtPages)) { printf("mali: ctx: no memory for the page tables\n"); return nullptr; }
    c.used = true; c.id = i + 1; c.owner = owner;
    c.userVaRange = userVaRange ? userVaRange : kKernelVaBase;
    c.kernelNext = c.userVaRange;
    return &c;
  }
  printf("mali: ctx: no free context\n");
  return nullptr;
}

// Give the context an address space (a free one, else the one of the least recently used context that has no group in a slot). False: all of
// them belong to contexts with a group in a slot.
bool ctxActivate(Ctx &c) {
  c.lastUse = ++gUseClock;
  if (c.as) return true;
  unsigned as = 0;
  for (unsigned a = 1; a < kAsCount && !as; ++a)
    if (!gAsCtx[a] && (gpu(kAsPresent) & (1u << a))) as = a;
  if (!as) {
    Ctx *victim = nullptr;
    for (unsigned a = 1; a < kAsCount; ++a) {
      Ctx *x = gAsCtx[a];
      if (x && !x->residentGroups && (!victim || x->lastUse < victim->lastUse)) victim = x;
    }
    if (!victim) return false;
    as = victim->as;
    asDisable(as);
    gAsCtx[as] = nullptr;
    victim->as = 0;
  }
  gpuWrite(kMmuIntClear, 0xffffffffu);
  if (gPoisoned || !asEnable(as, c.pt.pool.pa)) return false;
  c.as = as;
  gAsCtx[as] = &c;
  static unsigned reported;
  if(reported++<16){
    volatile uint64_t *root=reinterpret_cast<volatile uint64_t *>(c.pt.pool.kva);
    printf("mali: AS%u explicit-NC root=%llx pte0=%llx pte255=%llx used=%lu CPU-page=%u\n",as,
        static_cast<unsigned long long>(c.pt.pool.pa),static_cast<unsigned long long>(root[0]),
        static_cast<unsigned long long>(root[255]),static_cast<unsigned long>(c.pt.used),1U<<PAGE_SHIFT);
  }
  return true;
}

// The CPU's page table edits are visible to the MMU of an address space that is running; a context without one is read afresh when it gets one.
bool ctxFlush(Ctx &c) { return !c.as || asFlushAll(c.as); }

void heapsFree(Ctx *c);   // below, with the heaps

void ctxDestroy(Ctx *c) {
  if (gPoisoned) return;
  if (!c || !c->used) return;
  heapsFree(c);
  if (gPoisoned) return;
  if (c->as) { asDisable(c->as); gAsCtx[c->as] = nullptr; }
  for (unsigned i = 0; i < c->mapCount; ++i) boRelease(c->maps[i].bo);
  if (c->maps) IODelete(c->maps, MapRec, c->mapCap);
  vmFree(c->pt);
  memset(c, 0, sizeof *c);
}

bool ctxBind(Ctx &c, uint64_t va, const Mem &m, uint64_t leaf) { return vmMap(c.pt, va, m, leaf) && ctxFlush(c); }
uint64_t ctxKernelVa(Ctx &c, size_t size) {   // one guard page after every object
  const uint64_t va = c.kernelNext;
  c.kernelNext += ((size + 0xfff) & ~static_cast<size_t>(0xfff)) + 0x1000;
  return va;
}

uint64_t gBindPages[2];   // pages mapped for clients: [0] cached, [1] uncached
uint64_t gBindBlocks;     // of those, the ones mapped as 2 MiB blocks (in units of blocks)
// ---- what a client maps (Panthor's VM_BIND): the records say which buffer object backs which range, and keep that object alive
bool mapReserve(Ctx &c) {
  if (c.mapCount == c.mapCap) {
    const unsigned cap = c.mapCap ? c.mapCap * 2 : 64;
    MapRec *fresh = IONewZero(MapRec, cap);
    if (!fresh) return false;
    if (c.maps) { memcpy(fresh, c.maps, c.mapCount * sizeof(MapRec)); IODelete(c.maps, MapRec, c.mapCap); }
    c.maps = fresh; c.mapCap = cap;
  }
  return true;
}

bool mapAdd(Ctx &c, uint64_t va, uint64_t size, uint64_t boOffset, Bo *bo) {
  if (!mapReserve(c)) return false;
  c.maps[c.mapCount++] = MapRec{va, size, boOffset, bo};
  ++bo->refs;
  return true;
}

IOReturn ctxMapBo(Ctx &c, Bo *bo, uint64_t boOffset, uint64_t va, uint64_t size, uint32_t flags) {
  if (!bo || !size || ((va | size | boOffset) & 0xfff) || boOffset > bo->size || size > bo->size - boOffset) return kIOReturnBadArgument;
  if (va >= c.userVaRange || size > c.userVaRange - va) return kIOReturnBadArgument;
  for (unsigned i = 0; i < c.mapCount; ++i)
    if (va < c.maps[i].va + c.maps[i].size && c.maps[i].va < va + size) return kIOReturnNoSpace;   // overlaps something mapped
  // Client buffers default to uncached: this GPU is not coherent with the CPU and the userland shim makes BO_SYNC a no-op (it treats every
  // mapping as write-combined), so a GPU-cached leaf reads stale descriptors (the address-0 faults and 10 s compute hangs of audio-a2..h2,
  // the boots that dropped mali-leaf=2). mali-leaf=1 forces write-back cached, =3 honours the client's MALI_BIND_UNCACHED flag.
  static unsigned leafForce = 99;
  if (leafForce == 99) { leafForce = 0; PE_parse_boot_argn("mali-leaf", &leafForce, sizeof leafForce); }
  const bool uncached = leafForce == 1 ? false : leafForce == 3 ? (flags & MALI_BIND_UNCACHED) != 0 : true;
  gBindPages[uncached ? 1 : 0] += size >> 12;
  uint64_t leaf = uncached ? kLeafData : kLeafCached;
  if ((flags & MALI_BIND_READONLY) || bo->readOnly) leaf |= kPteRdOnly;
  if (!(flags & MALI_BIND_NOEXEC)) leaf &= ~kPteXn;
  // mali-blocks=0 maps pages only (the default maps a 2 MiB block wherever the virtual window and the physical run are both 2 MiB aligned).
  static unsigned blocksOn = 99;
  if (blocksOn == 99) { unsigned v = 1; PE_parse_boot_argn("mali-blocks", &v, sizeof v); blocksOn = v ? 1 : 0; }
  for (uint64_t off = 0; off < size;) {
    const uint64_t *run = &bo->pages[(boOffset + off) >> 12];
    bool block = blocksOn && !((va + off) & 0x1fffff) && size - off >= 0x200000 && !(run[0] & 0x1fffff);
    for (unsigned i = 1; block && i < 512; ++i) block = run[i] == run[0] + static_cast<uint64_t>(i) * 0x1000;
    if (block) {
      if (!ptMapBlock(c.pt, va + off, run[0], leaf)) { vmUnmap(c.pt, va, off); return kIOReturnNoMemory; }
      off += 0x200000;
      ++gBindBlocks;
    } else {
      if (!ptMap(c.pt, va + off, run[0], leaf)) { vmUnmap(c.pt, va, off); return kIOReturnNoMemory; }
      off += 0x1000;
    }
  }
  if (!mapAdd(c, va, size, boOffset, bo)) { vmUnmap(c.pt, va, size); return kIOReturnNoMemory; }
  return ctxFlush(c) ? kIOReturnSuccess : kIOReturnTimeout;
}

// Remove [va, va + size) from the records, splitting the ones that stick out on either side, and clear the page table entries.
IOReturn ctxUnmap(Ctx &c, uint64_t va, uint64_t size) {
  if (!size || ((va | size) & 0xfff) || va >= c.userVaRange || size > c.userVaRange - va) return kIOReturnBadArgument;
  const uint64_t end = va + size;
  bool touched = false;
  // Reserve a split record before changing page tables or references. The
  // records do not overlap, so one contiguous removal can split at most one.
  for (unsigned i = 0; i < c.mapCount; ++i) {
    const MapRec &r = c.maps[i];
    if (!(va < r.va + r.size && r.va < end)) continue;
    touched = true;
    if (r.va < va && r.va + r.size > end && !mapReserve(c)) return kIOReturnNoMemory;
  }
  if (!touched) return kIOReturnNotFound;
  // A mapping can hold the last BO reference after BO_DESTROY. Retire its
  // hardware translation before releasing those DMA pages to the allocator.
  // A failed flush keeps every original record/reference for safe teardown.
  vmUnmap(c.pt, va, size);
  if (!ctxFlush(c)) return kIOReturnTimeout;
  for (unsigned i = 0; i < c.mapCount;) {
    MapRec r = c.maps[i];
    if (!(va < r.va + r.size && r.va < end)) { ++i; continue; }
    const bool left = r.va < va, right = r.va + r.size > end;
    if (right && !left) {            // only the right part stays
      c.maps[i] = MapRec{end, r.va + r.size - end, r.boOffset + (end - r.va), r.bo};
      ++i;
    } else if (left) {               // the left part stays; a right part becomes a record of its own (one more reference to the object)
      c.maps[i].size = va - r.va;
      ++i;
      if (right && !mapAdd(c, end, r.va + r.size - end, r.boOffset + (end - r.va), r.bo)) return kIOReturnNoMemory;
    } else {                         // gone altogether
      boRelease(r.bo);
      c.maps[i] = c.maps[--c.mapCount];
    }
  }
  return kIOReturnSuccess;
}

// Tiler heap chunks start with a 64-byte header. Firmware takes the initial
// chain from its head and links any later chunks supplied in an OOM reply.
struct HeapChunk {
  Bo *bo;
  uint64_t va;
};
struct Heap {
  bool used;
  Ctx *ctx;
  void *owner;
  uint32_t chunkSize, chunkCount, maxChunks;
  HeapChunk *chunks;
  uint64_t ctxVa;
};
constexpr unsigned kMaxHeaps = 64;
constexpr uint32_t kMaxHeapChunks = 128;
constexpr uint32_t kMaxHeapBytes = 256u << 20;
Heap gHeap[kMaxHeaps];

uint64_t ctxKernelVaAligned(Ctx &c, size_t size, uint64_t align) {
  c.kernelNext = (c.kernelNext + align - 1) & ~(align - 1);
  return ctxKernelVa(c, size);
}

// Map a buffer object in the kernel's region (the client-facing ctxMapBo refuses it).
bool ctxMapKernelBo(Ctx &c, Bo *bo, uint64_t va, uint64_t leaf) {
  for (uint64_t off = 0; off < bo->size; off += 0x1000)
    if (!ptMap(c.pt, va + off, bo->pages[off >> 12], leaf)) { vmUnmap(c.pt, va, off); return false; }
  return ctxFlush(c);
}

void heapFree(Heap &h) {
  if (!h.used) return;
  for (uint32_t i = 0; i < h.chunkCount; ++i)
    vmUnmap(h.ctx->pt, h.chunks[i].va, h.chunks[i].bo->size);
  if (h.chunkCount && !ctxFlush(*h.ctx)) return;
  for (uint32_t i = 0; i < h.chunkCount; ++i) boRelease(h.chunks[i].bo);
  if (h.chunks) IODelete(h.chunks, HeapChunk, h.maxChunks);
  memset(&h, 0, sizeof h);
}

void heapsFree(Ctx *c) {
  for (unsigned i = 0; i < kMaxHeaps; ++i)
    if (gHeap[i].used && gHeap[i].ctx == c) {
      heapFree(gHeap[i]);
      if (gPoisoned) return;
    }
  if (c->heapPool) {
    vmUnmap(c->pt, c->heapPoolVa, c->heapPool->size);
    boRelease(c->heapPool);
    c->heapPool = nullptr;
  }
}

uint64_t heapAddChunk(Heap &h, uint64_t next) {
  if (h.chunkCount == h.maxChunks) return 0;
  Bo *bo = boCreate(h.chunkSize, nullptr);
  if (!bo) return 0;
  Ctx &ctx = *h.ctx;
  const uint64_t oldNext = ctx.kernelNext;
  const uint64_t va = ctxKernelVaAligned(ctx, h.chunkSize, h.chunkSize >= kGranule ? kGranule : 0x1000);
  if (!ctxMapKernelBo(ctx, bo, va, kLeafCached)) {
    if (!gPoisoned) ctx.kernelNext = oldNext;
    boRelease(bo);
    return 0;
  }
  *reinterpret_cast<uint64_t *>(bo->kva) = next;
  h.chunks[h.chunkCount++] = HeapChunk{bo, va};
  return va | (h.chunkSize >> 12);
}

// initialChunks chunks of chunkSize (a multiple of 4 KiB, 128 KiB .. 8 MiB), chained newest first. Returns the heap's index or -1.
int heapCreate(Ctx &c, uint32_t initialChunks, uint32_t chunkSize, uint32_t maxChunks, void *owner, uint64_t *ctxVa, uint64_t *firstChunkVa) {
  if (!initialChunks || initialChunks > maxChunks || (chunkSize & 0xfff) || chunkSize < 0x20000 || chunkSize > 0x800000) return -1;
  if (maxChunks > kMaxHeapChunks) maxChunks = kMaxHeapChunks;
  if (maxChunks > kMaxHeapBytes / chunkSize) maxChunks = kMaxHeapBytes / chunkSize;
  if (initialChunks > maxChunks) return -1;
  if (!c.heapPool) {
    Bo *pool = boCreate(kMaxHeapsPerCtx * kHeapCtxStride, nullptr);
    if (!pool) return -1;
    const uint64_t va = ctxKernelVaAligned(c, pool->size, 0x1000);
    if (!ctxMapKernelBo(c, pool, va, kLeafCached)) { boRelease(pool); return -1; }
    c.heapPool = pool;
    c.heapPoolVa = va;
  }
  unsigned slot = 0;
  while (slot < kMaxHeaps && gHeap[slot].used) ++slot;
  if (slot == kMaxHeaps) return -1;
  // the context index inside this address space's pool: the lowest one no heap of this space has
  unsigned id = 0;
  for (; id < kMaxHeapsPerCtx; ++id) {
    bool taken = false;
    for (unsigned i = 0; i < kMaxHeaps; ++i) taken = taken || (gHeap[i].used && gHeap[i].ctx == &c && gHeap[i].ctxVa == c.heapPoolVa + id * kHeapCtxStride);
    if (!taken) break;
  }
  if (id == kMaxHeapsPerCtx) return -1;

  Heap &h = gHeap[slot];
  memset(&h, 0, sizeof h);
  h.ctx = &c; h.owner = owner; h.chunkSize = chunkSize; h.maxChunks = maxChunks;
  h.chunks = IONew(HeapChunk, maxChunks);
  if (!h.chunks) return -1;
  h.used = true;
  uint64_t previous = 0;
  for (uint32_t i = 0; i < initialChunks; ++i) {
    previous = heapAddChunk(h, previous);
    if (!previous) { if (!gPoisoned) heapFree(h); return -1; }
  }
  __asm__ volatile("dsb sy" ::: "memory");
  memset(c.heapPool->kva + id * kHeapCtxStride, 0, kHeapCtxStride);
  h.ctxVa = c.heapPoolVa + id * kHeapCtxStride;
  *ctxVa = h.ctxVa;
  *firstChunkVa = previous & ~0xfffull;
  printf("mali: tiler heap %u in address space %u: %u chunks of %#x at %#llx.. (head %#llx), context at %#llx\n", slot, c.as, initialChunks, chunkSize,
          static_cast<unsigned long long>(h.chunks[0].va), static_cast<unsigned long long>(*firstChunkVa), static_cast<unsigned long long>(h.ctxVa));
  return static_cast<int>(slot);
}

// What a group keeps in the MCU's address space whether or not it sits in a slot (Panthor's queue->iface and group->suspend_buf): the queues' input / output
// pages and the suspend buffers. A group that leaves its slot is SUSPENDED, not terminated: the firmware saves the queues' registers into the suspend buffer
// and the group takes up where it was when it is given a slot again. The user's command streams count on that: Mesa's PanVK sets registers (the
// subqueue context, scoreboards, the tiler pointers) once, in the first job of a queue, and the later jobs only use them. A group that is started afresh
// has all of them zero, and its first job that loads through one reads address 0: the translation fault (status 0x7cc002c1, address 0) that
// then stopped the whole GPU. These buffers belong to the group, so they stay where the firmware saved into them (and keep their addresses).
// The pool is kept and the buffers reused: the MCU's address range is only ever handed out, never taken back.
struct HwRes {
  bool used, ready;
  Mem iface[kMaxQueues];
  uint32_t ifaceVa[kMaxQueues];
  Mem suspend, protm;
  uint32_t suspendVa, protmVa;
};
HwRes gHwRes[kMaxGroupObjs];
uint32_t gMcuNext = 0x04300000;

bool mcuAlloc(Mem &m, size_t size, uint32_t &va) {
  if (!memAlloc(m, size)) return false;
  if (gMcuNext + m.size > kMcuSharedEnd) { memFree(m); return false; }
  va = gMcuNext;
  gMcuNext += static_cast<uint32_t>(m.size);
  if (!vmMap(gMcuVm, va, m, kLeafData)) return false;
  return true;
}

HwRes *hwAcquire(size_t suspendSize, size_t protmSize) {
  HwRes *h = nullptr;
  for (HwRes &x : gHwRes)
    if (!x.used) { h = &x; break; }
  if (!h) return nullptr;
  if (!h->ready) {
    bool ok = true;
    for (unsigned q = 0; ok && q < kMaxQueues; ++q) ok = mcuAlloc(h->iface[q], 0x2000, h->ifaceVa[q]);
    ok = ok && mcuAlloc(h->suspend, suspendSize, h->suspendVa);
    if (ok && protmSize) ok = mcuAlloc(h->protm, protmSize, h->protmVa);
    if (!ok || !asFlushAll(0)) return nullptr;
    h->ready = true;
  }
  memset(h->suspend.kva, 0, h->suspend.size);
  if (h->protm.md) memset(h->protm.kva, 0, h->protm.size);
  for (unsigned q = 0; q < kMaxQueues; ++q) memset(h->iface[q].kva, 0, h->iface[q].size);
  __asm__ volatile("dsb sy" ::: "memory");
  h->used = true;
  return h;
}

struct JobRec { uint64_t seq, va; uint32_t size, flush; };
struct Queue {
  Mem ring;
  uint64_t ringVa;
  uint32_t ringSize;
  uint64_t insert, seqno;   // byte offset ever written / jobs ever submitted
  JobRec rec[8];            // the last eight jobs (slot seq % 8): what a fault or a stall report says the stuck job was
};
struct GroupParams {
  unsigned queues;
  uint32_t ringSize[kMaxQueues];
  uint8_t queuePriority[kMaxQueues];
  uint64_t computeMask, fragmentMask, tilerMask;
  unsigned maxCompute, maxFragment, maxTiler, priority;
};
struct Group {
  bool used;
  unsigned id;            // the client's handle: index + 1
  Ctx *ctx;
  void *owner;
  unsigned csg, queues;   // csg: the CSG slot it sits in now, kNoSlot when in none (the rings and syncobjs are all it has then)
  HwRes *hw;              // its queue interface pages and suspend buffers (from its first start until it is released)
  bool suspended;         // it left its slot by SUSPEND: the firmware saved its queues' state into hw->suspend, the next start is a RESUME
  uint64_t lastUse;
  GroupParams gp;
  Queue q[kMaxQueues];
  Mem sync;               // one { seqno, status } pair of 16 bytes per queue (Panthor's panthor_syncobj_64b)
  uint64_t syncVa;
  uint64_t serial;        // never repeats: tells a group from the one that had its place before (the display's fence)
};
uint64_t gGroupSerial;
Group gGroup[kMaxGroupObjs];
Group *gSlotGroup[kMaxGroups];   // who sits in which slot
uint32_t gSkipSlots;   // boot-arg mali-skipslot: a mask of CSG slots no group is put into (an experiment: a slot that never runs its jobs)

struct SlotView {
  uint8_t *base;
  volatile CsgControl *ctl;
  volatile CsgInput *in;
  volatile CsgOutput *out;
};
struct CsView {
  volatile CsControl *ctl;
  volatile CsInput *in;
  volatile CsOutput *out;
};

bool slotView(unsigned csg, SlotView &s) {
  s.base = gShared->mem.kva + 0x1000 + csg * gGlbControl->groupStride;
  s.ctl = reinterpret_cast<volatile CsgControl *>(s.base);
  s.in = static_cast<volatile CsgInput *>(sharedAt(s.ctl->inputVa));
  s.out = static_cast<volatile CsgOutput *>(sharedAt(s.ctl->outputVa));
  return s.in && s.out;
}
bool csView(const SlotView &s, unsigned cs, CsView &c) {
  c.ctl = reinterpret_cast<volatile CsControl *>(s.base + 0x40 + cs * s.ctl->streamStride);
  c.in = static_cast<volatile CsInput *>(sharedAt(c.ctl->inputVa));
  c.out = static_cast<volatile CsOutput *>(sharedAt(c.ctl->outputVa));
  return c.in && c.out;
}
void ringGlobalDoorbell(unsigned csg) {
  gGlbInput->doorbellReq = (gGlbInput->doorbellReq & ~(1u << csg)) | ((~gGlbOutput->doorbellAck) & (1u << csg));
  __asm__ volatile("dsb sy" ::: "memory");
  gpuWrite(kDoorbell0, 1);
}

void groupRelease(Group &g) {
  if (gPoisoned) return;
  for (unsigned q = 0; q < kMaxQueues; ++q) memFree(g.q[q].ring);
  memFree(g.sync);
  if (g.hw) { g.hw->used = false; g.hw = nullptr; }
  g.used = false;
  g.ctx = nullptr;
}

GroupParams defaultParams(unsigned queues, uint32_t ringSize) {
  GroupParams p{};
  p.queues = queues;
  for (unsigned q = 0; q < kMaxQueues; ++q) p.ringSize[q] = ringSize;
  p.computeMask = p.fragmentMask = gpu(kShaderPresent);
  p.tilerMask = gpu(kTilerPresent);
  p.maxCompute = p.maxFragment = 4;
  p.maxTiler = 1;
  p.priority = 15;
  return p;
}

// A group in a slot that has nothing left to run: the firmware read the whole ring and the syncobj reached every job's number.
bool groupIdle(Group &g) {
  if (g.csg == kNoSlot) return true;
  for (unsigned q = 0; q < g.queues; ++q) {
    const volatile uint64_t *done = reinterpret_cast<volatile uint64_t *>(g.sync.kva + q * 16);
    const volatile RingOutput *ro = reinterpret_cast<volatile RingOutput *>(g.hw->iface[q].kva + 0x1000);
    if (*done < g.q[q].seqno || ro->extract != g.q[q].insert) return false;
  }
  return true;
}

// Take the group out of its slot. suspend: it will be back (what it has run is done, but the registers of its queues are its state): the firmware saves
// them. Without suspend, or when the firmware does not answer the suspend, the CSG is terminated and whatever the queues held is gone.
void groupStop(Group &g, bool suspend = false) {
  if (gPoisoned || g.csg == kNoSlot) return;
  bool kept = false;
  SlotView s;
  if (slotView(g.csg, s)) {
    if (suspend) {
      s.in->req = (s.in->req & ~kCsgStateMask) | kCsgStateSuspend;
      ringGlobalDoorbell(g.csg);
      const bool answered = waitUs(1000000, [&s] { const uint32_t st = s.out->ack & kCsgStateMask; return st == kCsgStateSuspend || st == 0; });
      kept = answered && (s.out->ack & kCsgStateMask) == kCsgStateSuspend;
      if (!kept) { printf("mali: group %u did NOT suspend (req %#x ack %#x)\n", g.id, s.in->req, s.out->ack); faultReport(); }
    }
    if (!kept) {
      s.in->req = s.in->req & ~kCsgStateMask;   // CSG_STATE_TERMINATE = 0
      ringGlobalDoorbell(g.csg);
      const bool gone = waitUs(1000000, [&s] { return (s.out->ack & kCsgStateMask) == 0; });
      if (!gone) { gPoisoned = true; printf("mali: group %u did NOT terminate (req %#x ack %#x)\n", g.csg, s.in->req, s.out->ack); faultReport(); }
    }
    for (unsigned q = 0; q < g.queues; ++q) {
      CsView c;
      if (csView(s, q, c)) c.in->req = c.in->req & ~kCsStateMask;   // CS_STATE_STOP
    }
    __asm__ volatile("dsb sy" ::: "memory");
  }
  if (gPoisoned || !slotView(g.csg, s)) { gPoisoned = true; return; }
  g.suspended = kept;
  gSlotGroup[g.csg] = nullptr;
  if (g.ctx && g.ctx->residentGroups) --g.ctx->residentGroups;
  g.csg = kNoSlot;
}

// Put the group into the given slot (its context already holds an address space). The queues take up where they left off: insert = extract = what has been written so far.
bool groupStart(Group &g, unsigned csg) {
  Ctx &ctx = *g.ctx;
  const GroupParams &gp = g.gp;
  const unsigned queues = g.queues;
  SlotView s;
  if (!slotView(csg, s)) { printf("mali: group: slot %u interface outside the shared section\n", csg); return false; }
  if (queues > s.ctl->streamNum) { printf("mali: group: %u queues wanted, the slot has %u\n", queues, s.ctl->streamNum); return false; }

  if (!g.hw) {
    g.hw = hwAcquire(s.ctl->suspendSize ? s.ctl->suspendSize : 0x1000, s.ctl->protmSuspendSize);
    if (!g.hw) { printf("mali: group: no memory for the interface pages of group %u\n", g.id); return false; }
    g.suspended = false;
  }
  HwRes &sr = *g.hw;
  const bool resume = g.suspended;   // the firmware has this group's state: the pages are left as they are
  if (!resume) {
    memset(sr.suspend.kva, 0, sr.suspend.size);
    if (sr.protm.md) memset(sr.protm.kva, 0, sr.protm.size);
    for (unsigned q = 0; q < kMaxQueues; ++q) memset(sr.iface[q].kva, 0, sr.iface[q].size);
  }
  __asm__ volatile("dsb sy" ::: "memory");

  // cs_slot_prog_locked() for every queue, then csg_slot_prog_locked()
  unsigned mask = 0;
  const uint32_t csMask = kCsIdleSyncWait | kCsIdleEmpty | kCsStateMask | kCsExtractEvent;
  for (unsigned q = 0; q < queues; ++q) {
    CsView c;
    if (!csView(s, q, c)) { printf("mali: group: stream %u interface outside the shared section\n", q); return false; }
    volatile RingInput *ri = reinterpret_cast<volatile RingInput *>(sr.iface[q].kva);
    volatile RingOutput *ro = reinterpret_cast<volatile RingOutput *>(sr.iface[q].kva + 0x1000);
    if (!resume) ro->extract = g.q[q].insert;   // a resumed queue's extract is the firmware's own
    ri->insert = g.q[q].insert;
    ri->extract = ro->extract;
    c.in->ringbufBase = g.q[q].ringVa;
    c.in->ringbufSize = g.q[q].ringSize;
    c.in->ringbufInput = sr.ifaceVa[q];
    c.in->ringbufOutput = sr.ifaceVa[q] + 0x1000;
    c.in->config = (gp.queuePriority[q] & 0xfu) | ((csg + 1) << 8);
    c.in->ackIrqMask = ~0u;
    // Slots are reused only after an idle suspend or a terminate. Discard
    // the previous occupant's heap reply before handing the slot over.
    c.in->heapStart = c.in->heapEnd = 0;
    c.in->req = (c.in->req & ~(csMask | kCsTilerOom)) | (c.out->ack & kCsTilerOom) |
        kCsIdleSyncWait | kCsIdleEmpty | kCsStateStart | kCsExtractEvent;
    mask |= 1u << q;
  }
  s.in->allowCompute = gp.computeMask;
  s.in->allowFragment = gp.fragmentMask;
  s.in->allowOther = static_cast<uint32_t>(gp.tilerMask);
  s.in->endpointReq = (gp.maxCompute & 0xffu) | ((gp.maxFragment & 0xffu) << 8) | ((gp.maxTiler & 0xffu) << 16) | ((gp.priority & 0xfu) << 28);
  s.in->config = ctx.as;
  s.in->suspendBuf = sr.suspendVa;
  s.in->protmSuspendBuf = sr.protm.md ? sr.protmVa : 0;
  s.in->ackIrqMask = ~0u;
  s.in->csIrqAck = s.out->csIrqReq;
  s.in->doorbellReq = (s.in->doorbellReq & ~mask) | ((~s.out->doorbellAck) & mask);
  __asm__ volatile("dsb sy" ::: "memory");
  const uint32_t want = resume ? kCsgStateResume : kCsgStateStart;
  s.in->req = (s.in->req & ~(kCsgStateMask | kCsgEndpointConfig)) | want | ((s.out->ack ^ kCsgEndpointConfig) & kCsgEndpointConfig);
  ringGlobalDoorbell(csg);
  const bool started = waitUs(1000000, [&s, want] { return (s.out->ack & (kCsgStateMask | kCsgEndpointConfig)) == (want | (s.in->req & kCsgEndpointConfig)); });
  if (!started) {
    gPoisoned = true;
    printf("mali: group: slot %u did NOT %s (req %#x ack %#x)\n", csg, resume ? "resume" : "start", s.in->req, s.out->ack);
    faultReport();
    return false;
  }
  for (unsigned q = 0; q < queues; ++q) {
    CsView c;
    (void)csView(s, q, c);
    if (!waitUs(300000, [&c] { return (c.out->ack & kCsStateMask) == kCsStateStart; })) {
      printf("mali: group: slot %u stream %u did NOT start (req %#x ack %#x)\n", csg, q, c.in->req, c.out->ack);
      faultReport();
    }
  }
  gSlotGroup[csg] = &g;
  g.csg = csg;
  g.suspended = false;
  ++ctx.residentGroups;
  g.lastUse = ++gUseClock;
  static unsigned shown;
  CsView c0;
  if (shown++ < 32)
    printf("mali: group %u in slot %u: address space %u, %u queues, rings %#x bytes at %#llx.., syncobjs at %#llx, cs features %#x\n", g.id, csg, ctx.as, queues, g.q[0].ringSize,
           static_cast<unsigned long long>(g.q[0].ringVa), static_cast<unsigned long long>(g.syncVa), csView(s, 0, c0) ? c0.ctl->features : 0u);
  return true;
}

// Make room: take the least recently used group that sits idle in a slot out of it.
bool groupEvictIdle(const Group *except) {
  Group *victim = nullptr;
  for (unsigned i = 0; i < kMaxGroups; ++i) {
    Group *x = gSlotGroup[i];
    if (!x || x == except || !groupIdle(*x)) continue;
    if (!victim || x->lastUse < victim->lastUse) victim = x;
  }
  if (!victim) return false;
  groupStop(*victim, true);
  return !gPoisoned;
}

// 0: the group sits in a slot now; 1: every slot or address space is held by a group with work in flight (try again later); -1: it would not start.
int groupActivate(Group &g) {
  if (gPoisoned) return -1;
  g.lastUse = ++gUseClock;
  if (g.csg != kNoSlot) return 0;
  Ctx &ctx = *g.ctx;
  ++ctx.residentGroups;   // keeps the address space with the context while this goes on
  while (!ctxActivate(ctx))
    if (!groupEvictIdle(&g)) { --ctx.residentGroups; return 1; }
  unsigned csg = kNoSlot;
  for (;;) {
    for (unsigned i = 0; i < gGlbControl->groupNum && i < kMaxGroups && csg == kNoSlot; ++i)
      if (!gSlotGroup[i] && !(gSkipSlots & (1u << i))) csg = i;
    if (csg != kNoSlot) break;
    if (!groupEvictIdle(&g)) { --ctx.residentGroups; return 1; }
  }
  --ctx.residentGroups;
  return groupStart(g, csg) ? 0 : -1;
}

void groupDestroy(Group *g) {
  if (!g || !g->used) return;
  groupStop(*g);
  static unsigned shown;
  if (shown++ < 32) printf("mali: group %u destroyed\n", g->id);
  groupRelease(*g);
}

// A group's rings and syncobjs are made here; activate: put it into a slot at once (the kernel's own tests), else it gets one when it first has work.
Group *groupCreate(Ctx &ctx, const GroupParams &gp, void *owner = nullptr, bool activate = true) {
  const unsigned queues = gp.queues;
  if (!queues || queues > kMaxQueues) return nullptr;
  for (unsigned q = 0; q < queues; ++q)
    if (gp.ringSize[q] < 0x1000 || gp.ringSize[q] > 0x100000 || (gp.ringSize[q] & (gp.ringSize[q] - 1))) return nullptr;
  unsigned idx = 0;
  while (idx < kMaxGroupObjs && gGroup[idx].used) ++idx;
  if (idx == kMaxGroupObjs) { printf("mali: group: no free group\n"); return nullptr; }

  Group &g = gGroup[idx];
  memset(&g, 0, sizeof g);
  g.serial = ++gGroupSerial;
  g.used = true; g.id = idx + 1; g.ctx = &ctx; g.owner = owner; g.csg = kNoSlot; g.queues = queues; g.gp = gp; g.lastUse = ++gUseClock;
  bool ok = memAlloc(g.sync, 0x1000);
  if (ok) { g.syncVa = ctxKernelVa(ctx, 0x1000); ok = ctxBind(ctx, g.syncVa, g.sync, kLeafData); }
  for (unsigned q = 0; ok && q < queues; ++q) {
    Queue &qu = g.q[q];
    qu.ringSize = gp.ringSize[q];
    ok = memAlloc(qu.ring, qu.ringSize);
    if (ok) { qu.ringVa = ctxKernelVa(ctx, qu.ringSize); ok = ctxBind(ctx, qu.ringVa, qu.ring, kLeafData); }
  }
  if (!ok) { printf("mali: group: no memory for the rings\n"); groupRelease(g); return nullptr; }
  if (activate && groupActivate(g) != 0) {
    printf("mali: group: no free slot or address space\n");
    groupDestroy(&g);
    return nullptr;
  }
  return &g;
}

// Panthor's prepare_job_instrs() without profiling: flush, CALL the user's stream, wait for everything, bump the syncobj, error barrier.
// Returns the job's sequence number in *seqno, or false when the ring has no room (the caller waits and retries).
bool groupSubmit(Group &g, unsigned q, uint64_t csVa, uint32_t csSize, uint32_t latestFlush, uint64_t *seqno, bool *ringFull = nullptr) {
  if (ringFull) *ringFull = false;
  if (q >= g.queues) return false;
  Queue &qu = g.q[q];
  SlotView s;
  CsView c;
  if (g.csg == kNoSlot || !slotView(g.csg, s) || !csView(s, q, c)) return false;
  volatile RingInput *ri = reinterpret_cast<volatile RingInput *>(g.hw->iface[q].kva);
  volatile RingOutput *ro = reinterpret_cast<volatile RingOutput *>(g.hw->iface[q].kva + 0x1000);
  const unsigned regs = (c.ctl->features & 0xff) + 1;
  if (regs < 8) return false;
  const uint64_t extract = ro->extract;
  if (qu.ringSize < kJobBytes || extract > qu.insert) return false;
  if (qu.insert - extract > qu.ringSize - kJobBytes) {
    if (ringFull) *ringFull = true;
    return false;
  }
  const uint64_t addrReg = regs - 4, valReg = addrReg + 2;
  const unsigned waitAll = (1u << ((c.ctl->features >> 8) & 0xff)) - 1;
  const uint64_t syncVa = g.syncVa + q * 16;
  // mali-postflush=1 (short form mpf=1): after WAIT(all), clean the GPU's L2 and load/store caches into memory before the
  // syncobj says the job is done. The panel's scanout (the VOP) and the CPU read memory, not the GPU's caches, and Panthor's own job end has no
  // flush of its own: the last megabyte or two of a render target can still sit in the L2 when the job "completes".
  static unsigned postFlush = 99;
  if (postFlush == 99) {
    postFlush = 0;
    if (!PE_parse_boot_argn("mali-postflush", &postFlush, sizeof postFlush))
      PE_parse_boot_argn("mpf", &postFlush, sizeof postFlush);
    printf("mali: post-job GPU cache clean before fence=%u\n", postFlush ? 1U : 0U);
  }
  // mali-pre=1: Panthor's pre-job FLUSH_CACHE2 takes the latest flush ID and
  // the hardware skips the flush while that ID has not advanced.  A texture
  // the CPU or a copy just wrote can therefore stay hidden behind the GPU's
  // L2/load-store caches until they evict: the Calculator's first animated
  // digit, the Settings icons loaded with a page and the status-bar clock all
  // showed old texels for a few seconds.  Passing 0 means "always flush".
  static unsigned forcePreflush = 99;
  static unsigned preflushLogged;
  if (forcePreflush == 99) {
    forcePreflush = 0;
    PE_parse_boot_argn("mali-pre", &forcePreflush, sizeof forcePreflush);
    printf("mali: pre-job GPU cache flush always=%u\n", forcePreflush ? 1U : 0U);
  }
  const uint32_t flushId = forcePreflush ? 0 : latestFlush;
  if (preflushLogged++ < 8)
    printf("mali: preflush latest=%u using=%u\n", latestFlush, flushId);
  uint64_t instrs[kJobSlots] = {};
  unsigned n = 0;
  instrs[n++] = (2ull << 56) | (valReg << 48) | flushId;                           // MOV32 val, latest_flush
  instrs[n++] = (36ull << 56) | (valReg << 40) | 0x233;                            // FLUSH_CACHE2.clean_inv_all.no_wait.signal(0) val
  instrs[n++] = (1ull << 56) | (addrReg << 48) | csVa;                             // MOV48 addr, cs.start
  instrs[n++] = (2ull << 56) | (valReg << 48) | csSize;                            // MOV32 val, cs.size
  instrs[n++] = (3ull << 56) | (1u << 16);                                         // WAIT(0): the flush
  instrs[n++] = (32ull << 56) | (addrReg << 40) | (valReg << 32);                  // CALL addr, val
  instrs[n++] = (1ull << 56) | (addrReg << 48) | syncVa;                           // MOV48 addr, sync_addr
  instrs[n++] = (1ull << 56) | (valReg << 48) | 1;                                 // MOV48 val, 1
  instrs[n++] = (3ull << 56) | (static_cast<uint64_t>(waitAll) << 16);             // WAIT(all)
  if (postFlush) {
    // Stay inside the four unpreserved registers advertised to PanVK. Using
    // addrReg-1 would clobber a preserved user register between submissions.
    instrs[n++] = (2ull << 56) | (valReg << 48);                                   // MOV32 val, 0: always flush
    instrs[n++] = csFlushCaches(1, 1, 0, static_cast<unsigned>(valReg), 0);        // L2 + load/store clean, signal(0)
    instrs[n++] = (3ull << 56) | (1u << 16);                                       // WAIT(0): the flush
    instrs[n++] = (1ull << 56) | (valReg << 48) | 1;                               // restore the SYNC_ADD64 increment
  }
  instrs[n++] = (51ull << 56) | (addrReg << 40) | (valReg << 32) | 1;              // SYNC_ADD64.system_scope.nowait addr, val
  instrs[n++] = (47ull << 56);                                                     // ERROR_BARRIER
  const uint64_t start = qu.insert & (qu.ringSize - 1);
  const size_t first = (qu.ringSize - start) < kJobBytes ? (qu.ringSize - start) : kJobBytes;
  memcpy(qu.ring.kva + start, instrs, first);
  if (first < kJobBytes) memcpy(qu.ring.kva, reinterpret_cast<const uint8_t *>(instrs) + first, kJobBytes - first);
  __asm__ volatile("dsb sy" ::: "memory");
  qu.insert += kJobBytes;
  *seqno = ++qu.seqno;
  qu.rec[qu.seqno & 7] = JobRec{qu.seqno, csVa, csSize, latestFlush};
  ri->extract = ro->extract;
  ri->insert = qu.insert;
  __asm__ volatile("dsb sy" ::: "memory");
  gpuWrite(kDoorbell0 + 0x10000 * (g.csg + 1), 1);
  return true;
}

bool groupWait(Group &g, unsigned q, uint64_t seqno, unsigned timeoutUs) {
  volatile uint64_t *done = reinterpret_cast<volatile uint64_t *>(g.sync.kva + q * 16);
  bool complete = waitUs(timeoutUs, [done, seqno] { return *done >= seqno; });
  if (!complete) gPoisoned = true;
  return complete;
}

// Read a word of what a client mapped, through the kernel's mapping of the buffer (not for host buffers: they have none).
bool ctxRead64(const Ctx *c, uint64_t va, uint64_t *v) {
  if (!c) return false;
  for (unsigned i = 0; i < c->mapCount; ++i) {
    const MapRec &m = c->maps[i];
    if (va < m.va || va + 8 > m.va + m.size || !m.bo || !m.bo->kva) continue;
    *v = *reinterpret_cast<volatile uint64_t *>(m.bo->kva + m.boOffset + (va - m.va));
    return true;
  }
  return false;
}

// Panthor's CSG_STATUS_UPDATE: toggle the request bit, ring the slot's doorbell, wait for the firmware to answer. After it the queues' status words (the
// command pointer, why the queue is blocked, what it waits for) are current. False: the firmware did not answer in 50 ms.
bool csgStatusUpdate(unsigned csg) {
  SlotView s;
  if (!slotView(csg, s)) return false;
  const uint32_t bit = 1u << 5;
  s.in->req = (s.in->req & ~bit) | (~s.out->ack & bit);
  __asm__ volatile("dsb sy" ::: "memory");
  ringGlobalDoorbell(csg);
  return waitUs(50000, [&s] { return ((s.in->req ^ s.out->ack) & (1u << 5)) == 0; });
}

// The job a queue is on (the first one its syncobj has not reached): the kernel's own instructions for it from the ring (the MOV48 before the CALL
// holds the start of the user's stream), the record of the submit, and the first words of the user's stream if the kernel can read them.
void jobDump(Group &g, unsigned q, const char *why) {
  static unsigned shown;
  if (shown >= 12 || q >= g.queues) return;
  Queue &qu = g.q[q];
  const uint64_t done = *reinterpret_cast<volatile uint64_t *>(g.sync.kva + q * 16);
  const uint64_t seq = done + 1;
  if (seq > qu.seqno) return;
  ++shown;
  const JobRec &r = qu.rec[seq & 7];
  printf("mali: JOB [%s] group %u queue %u job %llu of %llu: record seq %llu cs va %#llx size %u flush %u\n", why, g.id, q, static_cast<unsigned long long>(seq),
         static_cast<unsigned long long>(qu.seqno), static_cast<unsigned long long>(r.seq), static_cast<unsigned long long>(r.va), r.size, r.flush);
  const uint64_t at = ((seq - 1) * kJobBytes) & (qu.ringSize - 1);
  const volatile uint64_t *w = reinterpret_cast<volatile uint64_t *>(qu.ring.kva + at);
  for (unsigned i = 0; i < 16; i += 4)
    printf("mali: JOB   ring %#llx: %016llx %016llx %016llx %016llx\n", static_cast<unsigned long long>(at + i * 8), static_cast<unsigned long long>(w[i]),
           static_cast<unsigned long long>(w[i + 1]), static_cast<unsigned long long>(w[i + 2]), static_cast<unsigned long long>(w[i + 3]));
  // the stream's address and size as the ring has them (instruction 2 is MOV48 addr, 3 is MOV32 size): the record of the job may be overwritten by now
  const uint64_t va = w[2] & 0xffffffffffffull;
  const uint32_t size = static_cast<uint32_t>(w[3] & 0xffffffffu);
  uint64_t v[4];
  for (unsigned i = 0; i < size / 8 && i < 160; i += 4) {
    unsigned n = 0;
    for (; n < 4 && i + n < size / 8 && ctxRead64(g.ctx, va + (i + n) * 8, &v[n]); ++n) {}
    if (!n) { printf("mali: JOB   user stream at %#llx: not readable by the kernel\n", static_cast<unsigned long long>(va + i * 8)); break; }
    printf("mali: JOB   user %#llx:", static_cast<unsigned long long>(va + i * 8));
    for (unsigned k = 0; k < n; ++k) printf(" %016llx", static_cast<unsigned long long>(v[k]));
    printf("\n");
  }
}

// Say what went wrong on the GPU as it happens: an MMU fault (which address space, which address) and a queue that faulted or died (what the firmware says).
// Polled, like everything else of this driver: after the calls that touch the groups and when a fence wait ran out.
void gpuFaultScan(const char *when) {
  static unsigned shown;
  static uint32_t lastFault[kMaxGroups][kMaxQueues], lastFatal[kMaxGroups][kMaxQueues];
  if (shown >= 80) return;
  const uint32_t raw = gpu(kMmuIntRaw);
  if (raw) {
    for (unsigned as = 0; as < kAsCount; ++as) {
      if (!(raw & ((1u << as) | (1u << (16 + as))))) continue;
      const uint32_t status = gpu(asReg(as, kAsFaultStatus));
      if (!status) continue;   // the raw bits at 16 + as are command-completed noise: only a non-zero fault status is a fault
      const uint64_t address = (static_cast<uint64_t>(gpu(asReg(as, kAsFaultAddress) + 4)) << 32) | gpu(asReg(as, kAsFaultAddress));
      gPoisoned=true;
      addressFaultReport(as,address);
      printf("mali: MMU %s in AS%u (%s): status %#x address %#llx, AS status %#x [%s]\n", (raw & (1u << (16 + as))) ? "bus fault" : "page fault", as,
             gAsCtx[as] ? "a client's" : "none", status, static_cast<unsigned long long>(address), gpu(asReg(as, kAsStatus)), when);
      ++shown;
      for (unsigned gi = 0; gi < kMaxGroupObjs; ++gi) {
        Group &gg = gGroup[gi];
        if (gg.used && gg.ctx && gg.ctx == gAsCtx[as] && gg.csg != kNoSlot)
          for (unsigned q = 0; q < gg.queues; ++q) jobDump(gg, q, "mmu fault");
      }
    }
    gpuWrite(kMmuIntClear, raw);
  }
  for (unsigned slot = 0; slot < kMaxGroups; ++slot) {
    Group *g = gSlotGroup[slot];
    SlotView s;
    if (!g || !slotView(slot, s)) continue;
    for (unsigned q = 0; q < g->queues; ++q) {
      CsView c;
      if (!csView(s, q, c)) continue;
      const uint32_t fault = c.out->fault, fatal = c.out->fatal;
      if ((fault && fault != lastFault[slot][q]) || (fatal && fatal != lastFatal[slot][q])) {
        printf("mali: group %u (slot %u, AS%u) queue %u: fault %#x (info %#llx) fatal %#x (info %#llx), %llu of %llu jobs done [%s]\n", g->id, slot, g->ctx->as, q, fault,
               static_cast<unsigned long long>(c.out->faultInfo), fatal, static_cast<unsigned long long>(c.out->fatalInfo),
               static_cast<unsigned long long>(*reinterpret_cast<volatile uint64_t *>(g->sync.kva + q * 16)), static_cast<unsigned long long>(g->q[q].seqno), when);
        lastFault[slot][q] = fault; lastFatal[slot][q] = fatal;
        ++shown;
      }
    }
  }
}

// ---- M3a self-test
struct TestBufs {
  Mem code, data;   // code at kCodeVa (64 bytes per program), data at kDataVa
};

bool testBufsCreate(Ctx &c, TestBufs &b) {
  if (!memAlloc(b.code, 0x2000) || !memAlloc(b.data, 0x1000)) return false;
  volatile uint32_t *w = reinterpret_cast<volatile uint32_t *>(b.data.kva);
  for (unsigned i = 0; i < 1024; ++i) w[i] = 0xdeadbeef;
  __asm__ volatile("dsb sy" ::: "memory");
  return ctxBind(c, kCodeVa, b.code, kLeafData) && ctxBind(c, kDataVa, b.data, kLeafData);
}
void testBufsDestroy(TestBufs &b) { memFree(b.code); memFree(b.data); }

// A user command stream of eight instructions: store two words at kDataVa + off, wait for the stores.
void testProgram(TestBufs &b, unsigned idx, uint32_t off, uint32_t v0, uint32_t v1) {
  volatile uint64_t *p = reinterpret_cast<volatile uint64_t *>(b.code.kva + idx * 64);
  const uint64_t program[8] = {csSetSb(3, 0), csMove48(0, kDataVa + off), csMove32(2, v0), csMove32(3, v1), csStore(2, 0, 3, 0), csWait(1u << 0), 0, 0};
  for (unsigned i = 0; i < 8; ++i) p[i] = program[i];
  __asm__ volatile("dsb sy" ::: "memory");
}
bool testCheck(TestBufs &b, uint32_t off, uint32_t v0, uint32_t v1) {
  volatile uint32_t *w = reinterpret_cast<volatile uint32_t *>(b.data.kva + off);
  return w[0] == v0 && w[1] == v1;
}
void jobFailure(Group &g, unsigned q, const char *what) {
  SlotView s; CsView c;
  printf("mali: m3: %s failed on group %u queue %u\n", what, g.csg, q);
  if (g.csg != kNoSlot && slotView(g.csg, s) && csView(s, q, c))
    printf("mali: m3: cs ack %#x fault %#x fatal %#x (info %#llx), syncobj %llu of %llu\n", c.out->ack, c.out->fault, c.out->fatal, static_cast<unsigned long long>(c.out->fatalInfo),
           static_cast<unsigned long long>(*reinterpret_cast<volatile uint64_t *>(g.sync.kva + q * 16)), static_cast<unsigned long long>(g.q[q].seqno));
  faultReport();
}

// One job: program, submit, wait for its fence, compare.
bool runJob(Group &g, TestBufs &b, unsigned q, unsigned program, uint32_t off, uint32_t v0, uint32_t v1) {
  testProgram(b, program, off, v0, v1);
  uint64_t seq = 0;
  if (!groupSubmit(g, q, kCodeVa + program * 64, 64, 0, &seq)) { jobFailure(g, q, "submit"); return false; }
  if (!groupWait(g, q, seq, 1000000)) { jobFailure(g, q, "wait"); return false; }
  if (!testCheck(b, off, v0, v1)) { jobFailure(g, q, "data check"); return false; }
  return true;
}

bool m3() {
  printf("mali: m3: contexts, groups, jobs, fences\n");
  bool ok = true;
  Ctx *c1 = ctxCreate();
  if (!c1) return false;
  TestBufs b1{};
  Group *g1 = nullptr, *g2 = nullptr, *g3 = nullptr;
  Ctx *c2 = nullptr, *c3 = nullptr;
  TestBufs b2{}, b3{};
  if (!testBufsCreate(*c1, b1) || !(g1 = groupCreate(*c1, defaultParams(3, 0x1000)))) { printf("mali: m3: FAILED to set up context 1\n"); ok = false; goto out; }

  // 1: one job on each of the three queues
  for (unsigned q = 0; q < 3 && ok; ++q) ok = runJob(*g1, b1, q, q, q * 16, 0x600d0000 + q, 0x12340000 + q);
  printf("mali: m3: one job per queue: %s\n", ok ? "OK" : "FAILED");
  if (!ok) goto out;

  // 2: forty jobs through a 4 KiB ring (128 bytes each): the ring wraps once
  for (unsigned j = 0; j < 40 && ok; ++j) ok = runJob(*g1, b1, 1, 8 + j, 0x400 + j * 8, 0x1000 + j, 0x2000 + j);
  printf("mali: m3: ring wrap, 40 jobs, queue 1 insert offset %llu: %s\n", static_cast<unsigned long long>(g1->q[1].insert), ok ? "OK" : "FAILED");
  if (!ok) goto out;

  // 3: twenty jobs queued back to back, one wait at the end
  {
    uint64_t last = 0;
    for (unsigned j = 0; j < 20 && ok; ++j) {
      testProgram(b1, 64 + j, 0x800 + j * 8, 0x3000 + j, 0x4000 + j);
      ok = groupSubmit(*g1, 2, kCodeVa + (64 + j) * 64, 64, 0, &last);
    }
    ok = ok && groupWait(*g1, 2, last, 2000000);
    for (unsigned j = 0; j < 20 && ok; ++j) ok = testCheck(b1, 0x800 + j * 8, 0x3000 + j, 0x4000 + j);
    printf("mali: m3: 20 queued jobs, fence %llu: %s\n", static_cast<unsigned long long>(last), ok ? "OK" : "FAILED");
    if (!ok) { jobFailure(*g1, 2, "burst"); goto out; }
  }

  // 4: a second context and group at the same time, the same virtual addresses backed by other memory
  c2 = ctxCreate();
  if (!c2 || !testBufsCreate(*c2, b2) || !(g2 = groupCreate(*c2, defaultParams(3, 0x1000)))) { printf("mali: m3: FAILED to set up context 2\n"); ok = false; goto out; }
  {
    testProgram(b1, 100, 0xc00, 0xa1a1a1a1, 0xa2a2a2a2);
    testProgram(b2, 100, 0xc00, 0xb1b1b1b1, 0xb2b2b2b2);
    uint64_t s1 = 0, s2 = 0;
    ok = groupSubmit(*g1, 0, kCodeVa + 100 * 64, 64, 0, &s1) && groupSubmit(*g2, 0, kCodeVa + 100 * 64, 64, 0, &s2) && groupWait(*g1, 0, s1, 1000000) && groupWait(*g2, 0, s2, 1000000);
    ok = ok && testCheck(b1, 0xc00, 0xa1a1a1a1, 0xa2a2a2a2) && testCheck(b2, 0xc00, 0xb1b1b1b1, 0xb2b2b2b2);
    printf("mali: m3: two groups at once (same VA, different memory): %s\n", ok ? "OK" : "FAILED");
    if (!ok) { jobFailure(*g1, 0, "context 1"); jobFailure(*g2, 0, "context 2"); goto out; }
  }

  // 5: tear down the first group and context, the second keeps working, a third one reuses slot 0 and address space 1
  groupDestroy(g1); g1 = nullptr;
  ctxDestroy(c1); c1 = nullptr;
  testBufsDestroy(b1);
  ok = runJob(*g2, b2, 1, 101, 0xd00, 0xc1c1c1c1, 0xc2c2c2c2);
  printf("mali: m3: group 2 after group 1 was destroyed: %s\n", ok ? "OK" : "FAILED");
  if (!ok) goto out;
  c3 = ctxCreate();
  if (!c3 || !testBufsCreate(*c3, b3) || !(g3 = groupCreate(*c3, defaultParams(2, 0x2000)))) { printf("mali: m3: FAILED to set up context 3\n"); ok = false; goto out; }
  ok = runJob(*g3, b3, 1, 5, 0x20, 0xe1e1e1e1, 0xe2e2e2e2) && runJob(*g2, b2, 2, 102, 0xe00, 0xf1f1f1f1, 0xf2f2f2f2);
  printf("mali: m3: a new group in the freed slot (group %u, address space %u): %s\n", g3->csg, c3->as, ok ? "OK" : "FAILED");

out:
  groupDestroy(g3); ctxDestroy(c3); testBufsDestroy(b3);
  groupDestroy(g2); ctxDestroy(c2); testBufsDestroy(b2);
  groupDestroy(g1); ctxDestroy(c1); testBufsDestroy(b1);
  printf("mali: m3 %s\n", ok ? "PASSED: contexts, groups, kernel-built jobs and syncobj fences work" : "FAILED");
  return ok;
}

IOLock *gLock;   // the driver's state is global and single threaded: every user client call takes it (waiting for a fence does not)

void serviceTilerOom(Group &g) {
  SlotView s;
  if (!slotView(g.csg, s)) return;
  const uint32_t irq = s.out->csIrqReq;
  const uint32_t pending = irq ^ s.in->csIrqAck;
  uint32_t handled = 0;
  for (unsigned q = 0; q < g.queues; ++q) {
    const uint32_t bit = 1u << q;
    CsView c;
    if (!(pending & bit) || !csView(s, q, c)) continue;
    const uint32_t ack = c.out->ack;
    const uint32_t req = c.in->req;
    if (!((req ^ ack) & kCsTilerOom)) continue;

    const uint64_t address = c.out->heapAddress;
    uint64_t chunk = 0;
    uint32_t count = 0;
    for (Heap &heap : gHeap) {
      if (!heap.used || heap.ctx != g.ctx || heap.ctxVa != address) continue;
      chunk = heapAddChunk(heap, 0);
      count = heap.chunkCount;
      break;
    }
    if (gPoisoned) return;

    // A zero reply lets firmware try to reclaim space when growth is capped
    // or allocation fails. The response and chunk header precede the ack.
    c.in->heapStart = c.in->heapEnd = chunk;
    __asm__ volatile("dsb sy" ::: "memory");
    c.in->req = (req & ~kCsTilerOom) | (ack & kCsTilerOom);
    handled |= bit;
    static unsigned reports;
    if (reports < 24) {
      ++reports;
      printf("mali: CS_TILER_OOM group=%u queue=%u heap=%#llx chunk=%#llx count=%u\n",
             g.id, q, static_cast<unsigned long long>(address), static_cast<unsigned long long>(chunk), count);
    }
  }
  if (!handled) return;
  s.in->csIrqAck = (s.in->csIrqAck & ~handled) | (irq & handled);
  s.in->doorbellReq = (s.in->doorbellReq & ~handled) | (~s.out->doorbellAck & handled);
  ringGlobalDoorbell(g.csg);
}

thread_call_t gTilerPoll;
bool gTilerPollPending;

// Mesa can wait on shared fences without a driver call. Start a worker on
// submit and keep polling only while a resident tiler group has work.
void armTilerPoll() {
  if (!gTilerPoll || gTilerPollPending || gPoisoned) return;
  gTilerPollPending = true;
  uint64_t deadline;
  clock_interval_to_deadline(1, NSEC_PER_MSEC, &deadline);
  thread_call_enter_delayed(gTilerPoll, deadline);
}

void pollTilerOom(thread_call_param_t, thread_call_param_t) {
  IOLockLock(gLock);
  gTilerPollPending = false;
  bool busy = false;
  for (unsigned slot = 0; !gPoisoned && slot < kMaxGroups; ++slot) {
    Group *g = gSlotGroup[slot];
    if (!g || !g->gp.maxTiler || groupIdle(*g)) continue;
    serviceTilerOom(*g);
    busy = true;
  }
  if (busy) armTilerPoll();
  IOLockUnlock(gLock);
}

bool m3b();               // the self-test through the user client's own entry point
bool serviceCreate();
void serviceRegister();



}  // namespace

// ========================================================================================================== M3b: the IOKit service and its user client
// A service with no provider matching: mali_start() makes it by hand, attaches it to the platform expert and registers it, so
// IOServiceGetMatchingService(IOServiceMatching("Mali")) finds it. Each IOServiceOpen makes an MaliClient, which owns what its
// process made (buffer objects, address spaces, groups) and gives all of it back when the process closes the connection or dies.

class MaliClient : public IOUserClient {
  OSDeclareDefaultStructors(MaliClient)

  // The handle table starts small and doubles when every handle is taken, up to kMaxBoHandles. It was a fixed 4096: the render server of an
  // Orange Pi 5 that opened the App Library (a blur per folder, a few hundred command buffers a second for half a minute) used all of them,
  // after which every BO_CREATE failed and PanVK reported OUT_OF_DEVICE_MEMORY from its command stream, descriptor and TLS pools: the frame was
  // left half drawn (black, white and magenta blocks, flicker as freed handles let some frames through).
  static constexpr unsigned kBoHandlesStart = 4096, kMaxBoHandles = 16384;
  task_t ownerTask = nullptr;   // the process that opened this connection (BO_CREATE_HOST wires its pages)
  Bo **bos = nullptr;      // handle - 1
  unsigned boCap = 0;      // entries of bos
  unsigned boScan = 0;     // every handle below this index is in use (a free one is looked for from here)
  unsigned boLive = 0;     // handles in use
  unsigned boClass[6] = {};   // handles in use by size: <= 4 KiB, <= 16 KiB, <= 64 KiB, <= 256 KiB, <= 2 MiB, more
  unsigned boNextReport = 1024;
  uint64_t boSubmits = 0;
  char boTrace[176] = {};  // mali-bo-trace: what the buffer objects did since the last group submit (+KiB made, -KiB freed)
  unsigned boTraceLen = 0;
  bool closed = false;
  bool readbackProbed = false;
  unsigned cpuViewReports = 0;
  char ownerName[17] = {};         // what the process is called, for the line the connection leaves when it closes
  int ownerPid = 0;               // distinguish a restarted render server from another connection in the same process
  uint64_t boLiveBytes = 0, boPeakBytes = 0, boHostBytes = 0, boCreated = 0;   // what it asked for: a process under a memory limit is killed for its footprint

  Bo *boFor(uint32_t handle) { return (bos && handle && handle <= boCap) ? bos[handle - 1] : nullptr; }
  unsigned boSlot();                       // a free index of bos, the table grown if need be; kMaxBoHandles if there is none
  void boAdded(const Bo *bo);              // accounting of a handle just filled
  void boRemoved(const Bo *bo);            // accounting of a handle just emptied (before the BO is released)
  void boTraceFlush();
  Ctx *vmFor(uint32_t id) { return (id && id <= kMaxCtx && gCtx[id - 1].used && gCtx[id - 1].owner == this) ? &gCtx[id - 1] : nullptr; }
  Group *groupFor(uint32_t id) { return (id && id <= kMaxGroupObjs && gGroup[id - 1].used && gGroup[id - 1].owner == this) ? &gGroup[id - 1] : nullptr; }
  void releaseAll();
  void readbackProbe(Group &g);
  void cpuViewProbe(Group &g, const char *stage);
  IOReturn dispatch(uint32_t selector, const uint8_t *in, uint32_t inSize, uint8_t *out, uint32_t outCap, uint32_t *outSize);
  IOReturn fenceWait(const mali_fence_wait_in &i, mali_fence_wait_out *o);
  IOReturn submitError(Group *g, const mali_group_submit_in &i, IOReturn status, bool ringFull = false);
  bool gopAllowed() const { return strcmp(ownerName, "backboardd") == 0; }
 public:
  const char *name() const { return ownerName; }
 private:
  IOReturn gopCall(const mali_gop_in &in, union mali_gop_out *out, uint32_t *outSize);

 public:
  using IOUserClient::initWithTask;
  using IOUserClient::clientMemoryForType;
  bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) override;
  IOReturn clientClose() override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
  void free() override;
};

OSDefineMetaClassAndStructors(MaliClient, IOUserClient)

extern "C" kmod_info_t g_kernel_kmod_info;

class LegacyMaliService : public IOService {
  OSDeclareDefaultStructors(LegacyMaliService)
 public:
  using IOService::newUserClient;
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(LegacyMaliService, IOService)

namespace {

LegacyMaliService *gService;

uint64_t gpu64(uint32_t lo) { return static_cast<uint64_t>(gpu(lo)) | (static_cast<uint64_t>(gpu(lo + 4)) << 32); }

void fillInfo(mali_dev_info &i) {
  memset(&i, 0, sizeof i);
  i.gpu_id = gpu(kGpuId); i.gpu_rev = gpu(0x280); i.csf_id = gpu(kCsfId);
  i.l2_features = gpu(kL2Features); i.tiler_features = gpu(kTilerFeatures); i.mem_features = gpu(kMemFeatures);
  i.mmu_features = gpu(kMmuFeatures); i.thread_features = gpu(kThreadFeatures); i.max_threads = gpu(kThreadMax);
  i.thread_max_workgroup_size = gpu(0xa4); i.thread_max_barrier_size = gpu(0xa8); i.coherency_features = gpu(kCoherencyFeatures);
  for (unsigned n = 0; n < 4; ++n) i.texture_features[n] = gpu(0xb0 + 4 * n);
  i.as_present = gpu(kAsPresent);
  i.shader_present = gpu64(kShaderPresent); i.l2_present = gpu64(kL2Present); i.tiler_present = gpu64(kTilerPresent);
  i.core_features = gpu(kCoreFeatures);
  SlotView s; CsView c;
  i.csg_slot_count = gGlbControl->groupNum;
  i.unpreserved_cs_reg_count = 4;
  if (slotView(0, s) && csView(s, 0, c)) {
    i.cs_slot_count = s.ctl->streamNum;
    i.cs_reg_count = (c.ctl->features & 0xff) + 1;
    i.scoreboard_slot_count = (c.ctl->features >> 8) & 0xff;
  }
  uint64_t freq;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  i.timestamp_frequency = freq;
  i.fw_version = gGlbControl->version;
  i.abi_version = 1;
}

}  // namespace

extern "C" void proc_selfname(char *buf, int size);
extern "C" int proc_selfpid(void);

IOReturn LegacyMaliService::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
  if (!handler) return kIOReturnBadArgument;
  {
    static unsigned seen;   // who opens a connection (the first few dozen): which processes got past the sandbox
    char name[17] = {};
    proc_selfname(name, sizeof name);
    const bool ui = !strcmp(name, "backboardd") || !strcmp(name, "SpringBoard");
    if (ui || seen < 64) { if (!ui) ++seen; printf("mali: connection opened by %s pid=%d\n", name, proc_selfpid()); }
  }
  MaliClient *client = OSTypeAlloc(MaliClient);
  if (!client) return kIOReturnNoMemory;
  bool attached = false;
  if (!client->initWithTask(owningTask, securityID, type) || !(attached = client->attach(this)) || !client->start(this)) {
    if (attached) client->detach(this);
    client->release();
    return kIOReturnError;
  }
  *handler = client;
  return kIOReturnSuccess;
}

bool MaliClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type) {
  if (!IOUserClient::initWithTask(owningTask, securityToken, type)) return false;
  ownerTask = owningTask;
  proc_selfname(ownerName, sizeof ownerName);
  ownerPid = proc_selfpid();
  bos = IONewZero(Bo *, kBoHandlesStart);
  boCap = bos ? kBoHandlesStart : 0;
  return bos != nullptr;
}

unsigned MaliClient::boSlot() {
  for (;;) {
    for (unsigned h = boScan; h < boCap; ++h)
      if (!bos[h]) { boScan = h; return h; }   // not h + 1: the caller may fail to fill it
    boScan = boCap;
    if (boCap >= kMaxBoHandles) return kMaxBoHandles;
    const unsigned cap = boCap * 2 > kMaxBoHandles ? kMaxBoHandles : boCap * 2;
    Bo **fresh = IONewZero(Bo *, cap);
    if (!fresh) return kMaxBoHandles;
    memcpy(fresh, bos, boCap * sizeof(Bo *));
    IODelete(bos, Bo *, boCap);
    bos = fresh;
    boCap = cap;
    printf("mali: %s: buffer handle table grown to %u\n", ownerName, cap);
  }
}

static unsigned boSizeClass(size_t size) {
  return size <= 0x1000 ? 0 : size <= 0x4000 ? 1 : size <= 0x10000 ? 2 : size <= 0x40000 ? 3 : size <= 0x200000 ? 4 : 5;
}

// mali-bo-trace=1: one line per group submit of the render server that has buffer objects made or freed since the last (about 20 of the render
// server's frames a second at the App Library): "+64" is a BO of 64 KiB made, "-4" one of 4 KiB freed. 0 (the default) prints nothing.
// It starts once the render server holds 480 handles (the lock screen at rest has about 440) and stops after 12000 events.
static bool boTraceWanted(const char *owner, unsigned live) {
  static unsigned on = 99, events;
  if (on == 99) { unsigned v = 0; PE_parse_boot_argn("mali-bo-trace", &v, sizeof v); on = v ? 1 : 0; }
  return on && live >= 480 && events < 12000 && strcmp(owner, "backboardd") == 0 && (++events, true);
}

void MaliClient::boTraceFlush() {
  if (!boTraceLen) return;
  printf("mali: bo trace %s submit %llu live %u:%s\n", ownerName, (unsigned long long)boSubmits, boLive, boTrace);
  boTraceLen = 0;
  boTrace[0] = 0;
}

void MaliClient::boAdded(const Bo *bo) {
  ++boLive;
  ++boClass[boSizeClass(bo->size)];
  if (boLive >= boNextReport) {
    printf("mali: %s holds %u buffer handles (%llu MiB of its own, %llu MiB over its own pages; <=4K %u <=16K %u <=64K %u <=256K %u <=2M %u more %u; table %u, submits %llu)\n",
           ownerName, boLive, (unsigned long long)(boLiveBytes >> 20), (unsigned long long)(boHostBytes >> 20), boClass[0], boClass[1], boClass[2], boClass[3], boClass[4], boClass[5],
           boCap, (unsigned long long)boSubmits);
    boNextReport += boNextReport < 4096 ? 1024 : 2048;
  }
  if (boTraceLen + 12 >= sizeof boTrace) boTraceFlush();
  if (boTraceWanted(ownerName, boLive))
    boTraceLen += snprintf(boTrace + boTraceLen, sizeof boTrace - boTraceLen, " +%llu%s", (unsigned long long)(bo->size >> 10), bo->host ? "h" : "");
}

void MaliClient::boRemoved(const Bo *bo) {
  if (boLive) --boLive;
  if (boClass[boSizeClass(bo->size)]) --boClass[boSizeClass(bo->size)];
  if (boTraceLen + 12 >= sizeof boTrace) boTraceFlush();
  if (boTraceWanted(ownerName, boLive + 1))
    boTraceLen += snprintf(boTrace + boTraceLen, sizeof boTrace - boTraceLen, " -%llu", (unsigned long long)(bo->size >> 10));
}

void MaliClient::cpuViewProbe(Group &g, const char *stage) {
  if (closed || strcmp(ownerName, "gpu-test") || gPoisoned || !g.ctx || current_task() != ownerTask || cpuViewReports>=3) return;
  ++cpuViewReports;
  unsigned scanned=0, found=0;
  const Bo *seen[8] = {};
  for (unsigned i=0;i<g.ctx->mapCount && scanned<64 && found<8;++i) {
    ++scanned;
    const MapRec &record=g.ctx->maps[i];
    const Bo *bo=record.bo;
    if (!bo || bo->host || !bo->md || !bo->kva || !bo->pages || bo->size<4096 || bo->size>65536) continue;
    bool duplicate=false;
    for (unsigned n=0;n<found;++n) if (seen[n]==bo) duplicate=true;
    if (duplicate) continue;
    // Reference an existing mapping only: never create/prefault a user map,
    // change its cache mode, or read a supplied userspace pointer here.
    IOMemoryMap *view=bo->md->createMappingInTask(ownerTask,0,kIOMapAnywhere|kIOMapReference);
    if (!view) continue;
    const uint64_t user=view->getVirtualAddress();
    if (view->getAddressTask()!=ownerTask || view->getMemoryDescriptor()!=bo->md ||
        !user || user>=(1ULL<<48) || view->getLength()<bo->size || bo->size>(1ULL<<48)-user) {
      view->release();continue;
    }
    seen[found++]=bo;
    printf("mali: CPU-view stage=%s GPUVA=%llx bytes=%llu user=%llx options=%x\n",stage,
           (unsigned long long)record.va,(unsigned long long)bo->size,(unsigned long long)user,(unsigned)view->getMapOptions());
    for (uint64_t off=0;off<bo->size;off+=(1UL<<PAGE_SHIFT)) {
      const uint64_t u=user+off,k=reinterpret_cast<uint64_t>(bo->kva)+off;
      uint64_t userPar,kernelPar;
      __asm__ volatile("at s1e0r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(userPar) : "r"(u) : "memory");
      __asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(kernelPar) : "r"(k) : "memory");
      const uint64_t expected=bo->pages[off>>12]&0x0000fffffffff000ULL;
      const bool same=!(userPar&1) && !(kernelPar&1) && expected &&
          (userPar&0x0000fffffffff000ULL)==expected && (kernelPar&0x0000fffffffff000ULL)==expected;
      printf("mali: CPU-view off=%llx expected-PA=%llx EL0-PAR=%llx EL1-PAR=%llx same-PA=%u\n",
             (unsigned long long)off,(unsigned long long)expected,(unsigned long long)userPar,(unsigned long long)kernelPar,same?1U:0U);
    }
    view->release();
  }
  printf("mali: CPU-view stage=%s scanned=%u mapped=%u; translation queries only, no cache/buffer writes\n",stage,scanned,found);
}

void MaliClient::readbackProbe(Group &g) {
  if (readbackProbed || strcmp(ownerName, "gpu-test") || !boSubmits || gPoisoned || !g.ctx) return;
  readbackProbed = true;
  unsigned windows = 0, found = 0;
  for (unsigned i = 0; i < g.ctx->mapCount && windows < 64 && found < 4; ++i) {
    const MapRec &map = g.ctx->maps[i];
    const Bo *bo = map.bo;
    if (!bo || bo->host || !bo->kva || map.size < 4096 || map.size > 65536 ||
        map.boOffset > bo->size || map.size > bo->size - map.boOffset) continue;
    for (uint64_t off = 0; off <= map.size - 4096 && windows < 64 && found < 4; off += 4096) {
      ++windows;
      const uint8_t *view = bo->kva + map.boOffset + off;
      uint64_t par;
      __asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(view) : "memory");
      if (par & 1) continue;
      pearl_gpu_readback sample;
      if (pearl_gpu_readback_sample(reinterpret_cast<const volatile uint32_t *>(view), 1024, &sample) || sample.other > 8) continue;
      ++found;
      printf("mali: readback sample GPUVA=%llx BO-offset=%llx bytes=%llu CPU-PAR=%llx correct=%u poison=%u other=%u\n",
             (unsigned long long)(map.va + off), (unsigned long long)(map.boOffset + off),
             (unsigned long long)bo->size, (unsigned long long)par, sample.correct, sample.poison, sample.other);
      printf("mali: readback head %08x %08x %08x %08x %08x %08x %08x %08x\n", sample.head[0], sample.head[1], sample.head[2], sample.head[3], sample.head[4], sample.head[5], sample.head[6], sample.head[7]);
      for (unsigned row = 0; row < 32; row += 4)
        printf("mali: readback correct-bits words%u..%u %08x %08x %08x %08x\n", row * 32, (row + 4) * 32 - 1,
               sample.correct_mask[row], sample.correct_mask[row + 1], sample.correct_mask[row + 2], sample.correct_mask[row + 3]);
    }
  }
  if (g.csg != kNoSlot) {
    const bool updated = csgStatusUpdate(g.csg);
    SlotView slot;
    if (slotView(g.csg, slot)) {
      for (unsigned q = 0; q < g.queues; ++q) {
        CsView cs;
        if (!csView(slot, q, cs)) continue;
        const uint64_t done = *reinterpret_cast<volatile uint64_t *>(g.sync.kva + q * 16);
        const volatile RingOutput *ring = reinterpret_cast<const volatile RingOutput *>(g.hw->iface[q].kva + 4096);
        printf("mali: readback queue=%u status-updated=%u done=%llu/%llu extract=%llx/%llx cs=%llx fault=%x fatal=%x scoreboards=%x blocked=%x\n",
               q, updated ? 1U : 0U, (unsigned long long)done, (unsigned long long)g.q[q].seqno,
               (unsigned long long)ring->extract, (unsigned long long)g.q[q].insert, (unsigned long long)cs.out->statusCmdPtr,
               cs.out->fault, cs.out->fatal, cs.out->statusScoreboards, cs.out->statusBlockedReason);
      }
    }
  }
  printf("mali: readback probe maps=%u windows=%u candidates=%u; no buffer/cache writes\n", g.ctx->mapCount, windows, found);
}

void MaliClient::releaseAll() {
  IOLockLock(gLock);
  if (!closed && (boCreated || !strcmp(ownerName, "backboardd")))
    printf("mali: %s pid=%d closes its connection: %llu buffers made, %llu MB of them alive at the end, %llu MB at most, %llu MB host imports total\n", ownerName, ownerPid,
           (unsigned long long)boCreated, (unsigned long long)(boLiveBytes >> 20), (unsigned long long)(boPeakBytes >> 20), (unsigned long long)(boHostBytes >> 20));
  closed = true;
  for (unsigned g = 0; g < kMaxGroupObjs; ++g)
    if (gGroup[g].used && gGroup[g].owner == this) groupDestroy(&gGroup[g]);
  for (unsigned i = 0; i < kMaxCtx; ++i)
    if (gCtx[i].used && gCtx[i].owner == this) ctxDestroy(&gCtx[i]);
  for (unsigned h = 0; bos && h < boCap; ++h)
    if (bos[h]) { boRelease(bos[h]); bos[h] = nullptr; }
  boLive = 0;
  memset(boClass, 0, sizeof boClass);
  IOLockUnlock(gLock);
}

IOReturn MaliClient::clientClose() {
  releaseAll();
  if (!isInactive()) (void)terminate();
  return kIOReturnSuccess;
}

void MaliClient::free() {
  releaseAll();
  if (bos) { IODelete(bos, Bo *, boCap); bos = nullptr; boCap = 0; }
  IOUserClient::free();
}

IOReturn MaliClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
  if (!options || !memory) return kIOReturnBadArgument;
  IOLockLock(gLock);
  IOMemoryDescriptor *md = nullptr;
  IOOptionBits mapOptions = kIOMapWriteCombineCache;
  bool retained = false;
  if (!closed) {
    if (type == MALI_MAP_SCANOUT) {
      if (native_gop_handoff_memory && gopAllowed()) { md = native_gop_handoff_memory(); retained = md != nullptr; }   // retained by the display driver for us
    } else if (type & MALI_MAP_SYNCOBJ) {
      Group *g = groupFor(type & 0xff);
      if (g) { md = g->sync.md; mapOptions |= kIOMapReadOnly; }
    } else if (Bo *bo = boFor(type)) {
      md = bo->host ? nullptr : bo->md;   // pages the caller owns have a view of their own already
    }
  }
  if (md && !retained) md->retain();
  IOLockUnlock(gLock);
  if (!md) return kIOReturnNotFound;
  *options = mapOptions;
  *memory = md;
  return kIOReturnSuccess;
}

IOReturn MaliClient::gopCall(const mali_gop_in &in, union mali_gop_out *out, uint32_t *outSize) {
  if (!native_gop_handoff_call) return kIOReturnUnsupported;   // the display driver is not linked in
  if (!gopAllowed()) return kIOReturnNotPermitted;
  switch (in.op) {
    case MALI_GOP_MODE: {
      const IOReturn r = native_gop_handoff_call(0, ownerTask, nullptr, 0, &out->mode, sizeof out->mode);
      if (r == kIOReturnSuccess) *outSize = sizeof out->mode;
      return r;
    }
    case MALI_GOP_WAIT: {
      uint64_t timeoutMs = in.arg;
      const IOReturn r = native_gop_handoff_call(2, ownerTask, &timeoutMs, sizeof timeoutMs, &out->swap, sizeof out->swap);
      if (r == kIOReturnSuccess) *outSize = sizeof out->swap;
      return r;
    }
    case MALI_GOP_COMPLETE: {
      struct { uint64_t sequence; uint32_t status, reserved; } done = {in.arg, in.status, 0};
      return native_gop_handoff_call(3, ownerTask, &done, sizeof done, nullptr, 0);
    }
    default: return kIOReturnBadArgument;
  }
}

IOReturn MaliClient::fenceWait(const mali_fence_wait_in &i, mali_fence_wait_out *o) {
  uint64_t done = 0, serial = 0;
  IOLockLock(gLock);
  Group *g = closed ? nullptr : groupFor(i.group);
  const bool valid = g && i.queue < g->queues && g->sync.kva;
  if (valid) {
    serial = g->serial;
    done = *reinterpret_cast<volatile uint64_t *>(g->sync.kva + i.queue * 16);
  }
  IOLockUnlock(gLock);
  if (!valid) return kIOReturnBadArgument;
  uint64_t waited = 0;
  while (done < i.seqno && waited < i.timeout_us) {
    if (waited < 200) { IODelay(10); waited += 10; }
    else { IOSleep(1); waited += 1000; }
    // GROUP_DESTROY/clientClose can release the sync mapping while this wait
    // sleeps. Copy its value under the lock and reject a reused group ID.
    IOLockLock(gLock);
    g = closed ? nullptr : groupFor(i.group);
    if (!g || g->serial != serial || !g->sync.kva) {
      IOLockUnlock(gLock);
      return kIOReturnNotAttached;
    }
    done = *reinterpret_cast<volatile uint64_t *>(g->sync.kva + i.queue * 16);
    IOLockUnlock(gLock);
  }
  o->done_seqno = done;
  o->signaled = done >= i.seqno;
  if (!o->signaled) {
    IOLockLock(gLock);
    gpuFaultScan("a fence wait ran out");
    IOLockUnlock(gLock);
  }
  return kIOReturnSuccess;
}

// How long the calls take and how long they wait for the driver's lock. A poster extension that has not checked in within a few seconds of its
// launch is killed (RunningBoard, "extension check-in timeout"), and in gpu43 its main thread sat inside these calls. Counted per selector; the
// slow ones are named, with the process, as they happen, and a table of the totals follows every ten seconds.
namespace {
struct CallStat { uint64_t n, ticks, waitTicks, maxTicks; };
CallStat gCallStat[MALI_SELECTOR_COUNT];
uint64_t gCallStatShown;
uint64_t gCallStatFreq;

inline uint64_t cntvct() {
  uint64_t v;
  __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
  return v;
}

// A group in a slot with jobs that do not finish: the user side polls the syncobj without telling us, so the driver looks for itself, at most once a
// second, on any call. Says where the group stands (slot, address space, per queue: jobs done / given, ring extract / insert, what the firmware reports).
void gpuStallScan() {
  static uint64_t last, since[kMaxGroupObjs], reported[kMaxGroupObjs], lastSum[kMaxGroupObjs];
  static unsigned shown;
  if (shown >= 60) return;
  if (!gCallStatFreq) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(gCallStatFreq));
  const uint64_t now = cntvct();
  if (last && now - last < gCallStatFreq) return;
  last = now;
  for (unsigned slot = 0; slot < kMaxGroups; ++slot) {
    Group *g = gSlotGroup[slot];
    if (!g || g->id == 0 || g->id > kMaxGroupObjs) continue;
    const unsigned idx = g->id - 1;
    bool pending = false;
    uint64_t sum = 0;
    for (unsigned q = 0; q < g->queues; ++q) {
      const volatile uint64_t *done = reinterpret_cast<volatile uint64_t *>(g->sync.kva + q * 16);
      if (*done < g->q[q].seqno) pending = true;
      sum += *done;
    }
    if (!pending) { since[idx] = 0; reported[idx] = 0; lastSum[idx] = sum; continue; }
    // only a group that finished nothing since the last look is stuck: a busy one is always "pending" at a glance
    if (!since[idx] || sum != lastSum[idx]) { since[idx] = now; reported[idx] = 0; lastSum[idx] = sum; continue; }
    if (now - since[idx] < 2 * gCallStatFreq || (reported[idx] && now - reported[idx] < 4 * gCallStatFreq)) continue;
    reported[idx] = now;
    SlotView s;
    if (!slotView(slot, s)) continue;
    printf("mali: STALL group %u in slot %u (AS%u) for %llu s: csg req %#x ack %#x state %#x endpoint %#x/%#x\n", g->id, slot, g->ctx ? g->ctx->as : 0u,
           static_cast<unsigned long long>((now - since[idx]) / gCallStatFreq), s.in->req, s.out->ack, s.out->statusState, s.out->statusEndpointCurrent, s.out->statusEndpointReq);
    ++shown;
    if (shown <= 24) printf("mali: STALL   status update %s\n", csgStatusUpdate(slot) ? "answered" : "NOT answered in 50 ms");
    for (unsigned q = 0; q < g->queues; ++q) {
      CsView c;
      if (!csView(s, q, c)) continue;
      const volatile RingInput *ri = reinterpret_cast<volatile RingInput *>(g->hw->iface[q].kva);
      const volatile RingOutput *ro = reinterpret_cast<volatile RingOutput *>(g->hw->iface[q].kva + 0x1000);
      printf("mali: STALL   queue %u: jobs %llu of %llu, ring extract %#llx insert %#llx active %u, cs req %#x ack %#x, cmd %#llx blocked %u wait %#x, fault %#x fatal %#x\n", q,
             static_cast<unsigned long long>(*reinterpret_cast<volatile uint64_t *>(g->sync.kva + q * 16)), static_cast<unsigned long long>(g->q[q].seqno),
             static_cast<unsigned long long>(ro->extract), static_cast<unsigned long long>(ri->insert), ro->active, c.in->req, c.out->ack,
             static_cast<unsigned long long>(c.out->statusCmdPtr), c.out->statusBlockedReason, c.out->statusWait, c.out->fault, c.out->fatal);
      if (shown <= 24) printf("mali: STALL   queue %u: sync wait ptr %#llx value %#x%08x, scoreboards %#x, req resource %#x\n", q, static_cast<unsigned long long>(c.out->statusWaitSyncPtr),
                              c.out->statusWaitSyncValueHi, c.out->statusWaitSyncValue, c.out->statusScoreboards, c.out->statusReqResource);
      jobDump(*g, q, "stall");
    }
    printf("mali: STALL   mmu AS%u: fault status %#x, status %#x; job irq raw %#x, mcu %u\n", g->ctx ? g->ctx->as : 0u, g->ctx ? gpu(asReg(g->ctx->as, kAsFaultStatus)) : 0u,
           g->ctx ? gpu(asReg(g->ctx->as, kAsStatus)) : 0u, gpu(kJobIntRaw), gpu(kMcuStatus));
  }
}

void callStatRecord(uint32_t selector, uint64_t began, uint64_t locked, uint64_t ended) {
  if (!gCallStatFreq) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(gCallStatFreq));
  CallStat &c = gCallStat[selector];
  const uint64_t took = ended - began;
  c.n++; c.ticks += took; c.waitTicks += locked - began;
  if (took > c.maxTicks) c.maxTicks = took;
  const uint64_t ms = took * 1000 / gCallStatFreq;
  static unsigned shown;
  if (ms >= 40 && shown < 120) {
    char name[17] = {};
    proc_selfname(name, sizeof name);
    ++shown;
    printf("mali: slow call %s sel %u: %llu ms, waited %llu ms for the lock\n", name, selector, (unsigned long long)ms,
           (unsigned long long)((locked - began) * 1000 / gCallStatFreq));
  }
  if (!gCallStatShown) gCallStatShown = ended;
  if (ended - gCallStatShown >= 10 * gCallStatFreq) {
    gCallStatShown = ended;
    for (unsigned half = 0; half < 2; ++half) {
      char line[220];
      size_t used = 0;
      line[0] = 0;
      for (unsigned i = half * 7; i < MALI_SELECTOR_COUNT && i < half * 7 + 7; ++i) {
        const CallStat &t = gCallStat[i];
        if (!t.n) continue;
        used += snprintf(line + used, sizeof line - used, " %u:%llux %llu/%llu/%llums", i, (unsigned long long)t.n, (unsigned long long)(t.ticks * 1000 / gCallStatFreq),
                         (unsigned long long)(t.waitTicks * 1000 / gCallStatFreq), (unsigned long long)(t.maxTicks * 1000 / gCallStatFreq));
        if (used >= sizeof line) break;
      }
      if (line[0]) printf("mali: calls (selector:count total/lock-wait/max):%s\n", line);
      static uint64_t lastBind[2];
      if (gBindPages[0] != lastBind[0] || gBindPages[1] != lastBind[1]) {
        lastBind[0] = gBindPages[0]; lastBind[1] = gBindPages[1];
        printf("mali: client mappings so far: %llu pages cached, %llu pages uncached, of them %llu 2 MiB blocks (%llu MiB); buffers of 2 MiB or more: %llu in one aligned run, %llu in scattered pages; pool %u of %u granules in use (peak %u), %llu buffers from it, %llu it had no room for\n",
               static_cast<unsigned long long>(gBindPages[0]), static_cast<unsigned long long>(gBindPages[1]), static_cast<unsigned long long>(gBindBlocks),
               static_cast<unsigned long long>(gBindBlocks * 2), static_cast<unsigned long long>(gBoContig[0]), static_cast<unsigned long long>(gBoContig[1]), gBoPool.inUse, gBoPool.granules, gBoPool.peak,
               static_cast<unsigned long long>(gPoolHits), static_cast<unsigned long long>(gPoolMisses));
      }
    }
  }
}
}  // namespace

IOReturn MaliClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) {
  if (!a || selector >= MALI_SELECTOR_COUNT) return kIOReturnBadArgument;
  uint32_t outSize = 0;
  IOReturn r;
  const uint64_t began = cntvct();
  uint64_t locked = began;
  if (selector == MALI_GOP) {
    // Like the fence wait, outside the driver's lock: a wait for a frame can take up to a second.
    mali_gop_in in;
    union mali_gop_out out;
    memset(&out, 0, sizeof out);
    if (a->structureInputSize < sizeof in || !a->structureInput) return kIOReturnBadArgument;
    memcpy(&in, a->structureInput, sizeof in);
    r = gopCall(in, &out, &outSize);
    if (r == kIOReturnSuccess && outSize) {
      if (!a->structureOutput || a->structureOutputSize < outSize) return kIOReturnBadArgument;
      memcpy(a->structureOutput, &out, outSize);
    }
  } else if (selector == MALI_FENCE_WAIT) {
    mali_fence_wait_in in;
    mali_fence_wait_out out;
    if (a->structureInputSize < sizeof in || a->structureOutputSize < sizeof out || !a->structureInput || !a->structureOutput) return kIOReturnBadArgument;
    memcpy(&in, a->structureInput, sizeof in);
    r = fenceWait(in, &out);
    if (r == kIOReturnSuccess) { memcpy(a->structureOutput, &out, sizeof out); outSize = sizeof out; }
  } else {
    IOLockLock(gLock);
    locked = cntvct();
    for (unsigned tries = 0;; ++tries) {
      r = closed ? static_cast<IOReturn>(kIOReturnNotAttached)
                 : dispatch(selector, static_cast<const uint8_t *>(a->structureInput), a->structureInputSize, static_cast<uint8_t *>(a->structureOutput), a->structureOutputSize, &outSize);
      if (selector == MALI_GROUP_SUBMIT && r == kIOReturnSuccess) armTilerPoll();
      if (selector == MALI_GROUP_SUBMIT || selector == MALI_GROUP_DESTROY) gpuFaultScan(selector == MALI_GROUP_SUBMIT ? "after a submit" : "after a group destroy");
      gpuStallScan();
      // Only a live submit with temporarily busy slots can make progress by
      // waiting. A poisoned GPU cannot recover here; retrying every selector
      // stalls BO cleanup/device discovery for ten seconds after a fault.
      if (r != kIOReturnNotReady || selector != MALI_GROUP_SUBMIT || gPoisoned || tries >= 10000) break;
      IOLockUnlock(gLock);
      IOSleep(1);
      IOLockLock(gLock);
    }
    IOLockUnlock(gLock);
  }
  if (r == kIOReturnSuccess) a->structureOutputSize = outSize;
  if (selector != MALI_LOG && selector != MALI_GOP) callStatRecord(selector, began, locked, cntvct());   // (a wait for a frame is mostly idle time)
  return r;
}

#define NEED_IN(T, name) \
  T name; \
  if (!in || inSize < sizeof(T)) return kIOReturnBadArgument; \
  memcpy(&name, in, sizeof(T))
// Validate the reply before creating resources or publishing GPU work. A
// failed call must not leave an unreachable handle or execute a hidden job.
#define NEED_OUT(T) \
  do { \
    if (!out || outCap < sizeof(T)) return kIOReturnBadArgument; \
  } while (0)
#define PUT_OUT(T, value) \
  do { \
    NEED_OUT(T); \
    memcpy(out, &(value), sizeof(T)); \
    *outSize = sizeof(T); \
  } while (0)

IOReturn MaliClient::submitError(Group *g, const mali_group_submit_in &i, IOReturn status, bool ringFull) {
  static unsigned pressureReports, errorReports;
  unsigned &reports = status == kIOReturnNotReady ? pressureReports : errorReports;
  if (reports++ >= (status == kIOReturnNotReady ? 4U : 16U)) return status;
  uint64_t insert = 0, extract = 0, done = 0, seq = 0;
  if (g && i.queue < g->queues) {
    insert = g->q[i.queue].insert;
    seq = g->q[i.queue].seqno;
    if (g->sync.kva) done = *reinterpret_cast<volatile uint64_t *>(g->sync.kva + i.queue * 16);
    if (g->hw && g->hw->iface[i.queue].kva)
      extract = reinterpret_cast<volatile RingOutput *>(g->hw->iface[i.queue].kva + 0x1000)->extract;
  }
  const MapRec *map = nullptr;
  if (g && g->ctx) for (unsigned n = 0; n < g->ctx->mapCount; ++n) {
    const MapRec &candidate = g->ctx->maps[n];
    if (candidate.va <= i.cs_va && i.cs_va - candidate.va < candidate.size) { map = &candidate; break; }
  }
  unsigned handle = 0;
  uint64_t offset = 0, pa = 0;
  if (map && map->bo) {
    for (unsigned h = 0; bos && h < boCap; ++h) if (bos[h] == map->bo) { handle = h + 1; break; }
    offset = map->boOffset + (i.cs_va - map->va);
    if (map->bo->pages && offset < map->bo->size) pa = map->bo->pages[offset >> 12] + (offset & 0xfff);
  }
  const unsigned as = g && g->ctx ? g->ctx->as : 0;
  printf("mali: submit rejected status=%#x ring-full=%u group=%u queue=%u insert=%llx extract=%llx done=%llu seq=%llu cs=%llx bytes=%u map=%llx+%llx handle=%u bo-off=%llx pa=%llx MMU-raw=%x AS%u fault=%x address=%llx\n",
      status, ringFull ? 1U : 0U, i.group, i.queue, static_cast<unsigned long long>(insert), static_cast<unsigned long long>(extract),
      static_cast<unsigned long long>(done), static_cast<unsigned long long>(seq), static_cast<unsigned long long>(i.cs_va), i.cs_size,
      static_cast<unsigned long long>(map ? map->va : 0), static_cast<unsigned long long>(map ? map->size : 0), handle,
      static_cast<unsigned long long>(offset), static_cast<unsigned long long>(pa), gpu(kMmuIntRaw), as, gpu(asReg(as, kAsFaultStatus)),
      static_cast<unsigned long long>(gpu64(asReg(as, kAsFaultAddress))));
  return status;
}

IOReturn MaliClient::dispatch(uint32_t selector, const uint8_t *in, uint32_t inSize, uint8_t *out, uint32_t outCap, uint32_t *outSize) {
  if (gPoisoned) return kIOReturnNotReady;
  switch (selector) {
    case MALI_DEV_QUERY: {
      mali_dev_info info;
      fillInfo(info);
      PUT_OUT(mali_dev_info, info);
      return kIOReturnSuccess;
    }
    case MALI_VM_CREATE: {
      NEED_IN(mali_vm_create_in, i);
      NEED_OUT(mali_vm_create_out);
      Ctx *c = ctxCreate(i.user_va_range, this);
      if (!c) return kIOReturnNoResources;
      mali_vm_create_out o = {c->id, 0, c->userVaRange};
      PUT_OUT(mali_vm_create_out, o);
      return kIOReturnSuccess;
    }
    case MALI_VM_DESTROY: {
      NEED_IN(mali_vm_destroy_in, i);
      Ctx *c = vmFor(i.vm);
      if (!c) return kIOReturnBadArgument;
      for (unsigned g = 0; g < kMaxGroupObjs; ++g)
        if (gGroup[g].used && gGroup[g].ctx == c) return kIOReturnBusy;
      ctxDestroy(c);
      return kIOReturnSuccess;
    }
    case MALI_BO_CREATE: {
      NEED_IN(mali_bo_create_in, i);
      NEED_OUT(mali_bo_create_out);
      if (!i.size || i.size > (1ull << 32)) return kIOReturnBadArgument;
      const unsigned h = boSlot();
      if (h == kMaxBoHandles) {
        static unsigned full;
        if (full++ < 8) printf("mali: %s: buffer refused: all %u handles in use (live %u, %llu MiB)\n", ownerName, kMaxBoHandles, boLive, (unsigned long long)(boLiveBytes >> 20));
        return kIOReturnNoResources;
      }
      Bo *bo = boCreate(static_cast<size_t>(i.size), this);
      if (!bo) return kIOReturnNoMemory;
      bos[h] = bo;
      boAdded(bo);
      boCreated++;
      if (bo->size >= (4ull << 20)) {   // what a client's memory is made of: the big ones, by process and handle (the first few dozen)
        static unsigned big;
        if (big++ < 160) printf("mali: %s makes buffer %u of %llu KiB (%llu MiB alive now)\n", ownerName, h + 1, (unsigned long long)(bo->size >> 10), (unsigned long long)(boLiveBytes >> 20));
      }
      boLiveBytes += bo->size;
      if (boLiveBytes > boPeakBytes) boPeakBytes = boLiveBytes;
      mali_bo_create_out o = {h + 1, 0, bo->size};
      PUT_OUT(mali_bo_create_out, o);
      return kIOReturnSuccess;
    }
    case MALI_LOG: {
      NEED_IN(mali_log_in, i);
      i.text[sizeof i.text - 1] = 0;
      printf("mali: user: %s\n", i.text);
      return kIOReturnSuccess;
    }
    case MALI_BO_CREATE_HOST: {
      NEED_IN(mali_bo_create_host_in, i);
      NEED_OUT(mali_bo_create_out);
      const unsigned h = boSlot();
      if (h == kMaxBoHandles) { printf("mali: host bo refused: all %u handles in use\n", (unsigned)kMaxBoHandles); return kIOReturnNoResources; }
      if (!i.size || (i.ptr | i.size) & 0xfff || i.size > (1ull << 30)) {
        printf("mali: host bo refused by the call: ptr %#llx size %#llx\n", (unsigned long long)i.ptr, (unsigned long long)i.size);
        return kIOReturnBadArgument;
      }
      Bo *bo = boCreateHost(ownerTask, i.ptr, i.size, this);
      if (!bo) return kIOReturnNoMemory;
      bos[h] = bo;
      boAdded(bo);
      boHostBytes += bo->size;
      mali_bo_create_out o = {h + 1, 0, bo->size};
      PUT_OUT(mali_bo_create_out, o);
      return kIOReturnSuccess;
    }
    case MALI_BO_DESTROY: {
      NEED_IN(mali_bo_destroy_in, i);
      Bo *bo = boFor(i.handle);
      if (!bo) return kIOReturnBadArgument;
      if (!bo->host && !bo->hostCopy) boLiveBytes -= bo->size;
      bos[i.handle - 1] = nullptr;
      if (i.handle - 1 < boScan) boScan = i.handle - 1;
      boRemoved(bo);
      boRelease(bo);
      return kIOReturnSuccess;
    }
    case MALI_VM_BIND: {
      NEED_IN(mali_vm_bind_in, i);
      Ctx *c = vmFor(i.vm);
      if (!c) return kIOReturnBadArgument;
      if (i.op == MALI_BIND_MAP) return ctxMapBo(*c, boFor(i.bo), i.bo_offset, i.va, i.size, i.flags);
      if (i.op == MALI_BIND_UNMAP) return ctxUnmap(*c, i.va, i.size);
      return kIOReturnBadArgument;
    }
    case MALI_GROUP_CREATE: {
      NEED_IN(mali_group_create_in, i);
      NEED_OUT(mali_group_create_out);
      Ctx *c = vmFor(i.vm);
      const uint64_t shaders = gpu64(kShaderPresent), tilers = gpu64(kTilerPresent);
      if (!c || !i.queue_count || i.queue_count > kMaxQueues) return kIOReturnBadArgument;
      if ((i.compute_core_mask & ~shaders) || (i.fragment_core_mask & ~shaders) || (i.tiler_core_mask & ~tilers)) return kIOReturnBadArgument;
      if (!i.compute_core_mask || !i.fragment_core_mask || !i.tiler_core_mask) return kIOReturnBadArgument;
      if (i.max_compute_cores > __builtin_popcountll(i.compute_core_mask) || i.max_fragment_cores > __builtin_popcountll(i.fragment_core_mask) ||
          i.max_tiler_cores > __builtin_popcountll(i.tiler_core_mask) || i.group_priority > 15) return kIOReturnBadArgument;
      GroupParams p{};
      p.queues = i.queue_count;
      for (unsigned q = 0; q < kMaxQueues; ++q) { p.ringSize[q] = i.ring_size[q]; p.queuePriority[q] = i.priority[q] > 15 ? 15 : i.priority[q]; }
      p.computeMask = i.compute_core_mask; p.fragmentMask = i.fragment_core_mask; p.tilerMask = i.tiler_core_mask;
      p.maxCompute = i.max_compute_cores; p.maxFragment = i.max_fragment_cores; p.maxTiler = i.max_tiler_cores; p.priority = i.group_priority;
      Group *g = groupCreate(*c, p, this, false);   // it gets a slot when it first has work
      if (!g) return kIOReturnNoResources;
      mali_group_create_out o = {g->id, 0};
      PUT_OUT(mali_group_create_out, o);
      return kIOReturnSuccess;
    }
    case MALI_HEAP_CREATE: {
      NEED_IN(mali_heap_create_in, i);
      NEED_OUT(mali_heap_create_out);
      Ctx *c = vmFor(i.vm);
      if (!c) return kIOReturnBadArgument;
      mali_heap_create_out o = {};
      const int slot = heapCreate(*c, i.initial_chunk_count, i.chunk_size, i.max_chunks, this, &o.ctx_va, &o.first_chunk_va);
      if (slot < 0) return kIOReturnNoMemory;
      o.handle = static_cast<uint32_t>(slot) + 1;
      PUT_OUT(mali_heap_create_out, o);
      return kIOReturnSuccess;
    }
    case MALI_HEAP_DESTROY: {
      NEED_IN(mali_heap_destroy_in, i);
      if (!i.handle || i.handle > kMaxHeaps || !gHeap[i.handle - 1].used || gHeap[i.handle - 1].owner != this) return kIOReturnBadArgument;
      Heap &heap = gHeap[i.handle - 1];
      for (Group *g : gSlotGroup)
        if (g && g->ctx == heap.ctx && !groupIdle(*g)) return kIOReturnBusy;
      heapFree(heap);
      return gPoisoned ? kIOReturnTimeout : kIOReturnSuccess;
    }
    case MALI_GROUP_DESTROY: {
      NEED_IN(mali_group_destroy_in, i);
      Group *g = groupFor(i.group);
      if (!g) return kIOReturnBadArgument;
      cpuViewProbe(*g,"after-user-readback");
      readbackProbe(*g);
      groupDestroy(g);
      return kIOReturnSuccess;
    }
    case MALI_GROUP_SUBMIT: {
      NEED_IN(mali_group_submit_in, i);
      NEED_OUT(mali_group_submit_out);
      Group *g = groupFor(i.group);
      if (!g || i.queue >= g->queues || !i.cs_size || (i.cs_size & 7) || (i.cs_va & 63) || i.cs_va >= g->ctx->userVaRange)
        return submitError(g, i, kIOReturnBadArgument);
      mali_group_submit_out o = {0};
      const int act = groupActivate(*g);
      if (act > 0) return submitError(g, i, kIOReturnNotReady);   // every slot has a busy group in it: externalMethod waits and calls again
      if (act < 0) return submitError(g, i, kIOReturnNoResources);
      if (boSubmits==0 || boSubmits==3) cpuViewProbe(*g,"before-submit");
      bool ringFull = false;
      if (!groupSubmit(*g, i.queue, i.cs_va, i.cs_size, i.latest_flush, &o.seqno, &ringFull))
        return submitError(g, i, ringFull ? kIOReturnNotReady : kIOReturnNoSpace, ringFull);
      ++boSubmits;
      boTraceFlush();
      PUT_OUT(mali_group_submit_out, o);
      return kIOReturnSuccess;
    }
    default:
      return kIOReturnUnsupported;
  }
}

namespace {

// ---- M3b self-test: the same entry point userland uses, called from the kernel with kernel buffers
IOReturn kcall(IOUserClient *client, uint32_t selector, const void *in, uint32_t inSize, void *out, uint32_t outSize) {
  IOExternalMethodArguments a;
  memset(&a, 0, sizeof a);
  a.version = kIOExternalMethodArgumentsCurrentVersion;
  a.selector = selector;
  a.structureInput = in; a.structureInputSize = inSize;
  a.structureOutput = out; a.structureOutputSize = outSize;
  return client->externalMethod(selector, &a, nullptr, nullptr, nullptr);
}
#define KIN(client, sel, in) kcall(client, sel, &(in), sizeof(in), nullptr, 0)
#define KINOUT(client, sel, in, out) kcall(client, sel, &(in), sizeof(in), &(out), sizeof(out))

struct KMap {
  IOMemoryDescriptor *md;
  IOMemoryMap *map;
  volatile uint32_t *p;
};
bool kmapType(IOUserClient *client, uint32_t type, KMap &m) {
  IOOptionBits options = 0;
  m = KMap{};
  if (client->clientMemoryForType(type, &options, &m.md) != kIOReturnSuccess || !m.md) return false;
  m.map = m.md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | (options & (kIOMapCacheMask | kIOMapReadOnly)));
  if (!m.map) { m.md->release(); m.md = nullptr; return false; }
  m.p = reinterpret_cast<volatile uint32_t *>(m.map->getVirtualAddress());
  return true;
}
void kunmap(KMap &m) {
  if (m.map) m.map->release();
  if (m.md) m.md->release();
  m = KMap{};
}

constexpr uint64_t kUcDataVa = 0x30000000ULL;   // the 1 MiB buffer must not run into the code buffer at kCodeVa

bool m3b() {
  printf("mali: m3b: the user client, driven from the kernel\n");
  const unsigned boBefore = gBoLive;
  bool ok = true;
  IOUserClient *a = nullptr, *b = nullptr;
  if (gService->newUserClient(kernel_task, nullptr, 0, &a) != kIOReturnSuccess || gService->newUserClient(kernel_task, nullptr, 1, &b) != kIOReturnSuccess || !a || !b) {
    printf("mali: m3b: newUserClient failed\n");
    return false;
  }
  IOReturn r;
  mali_dev_info info;
  r = kcall(a, MALI_DEV_QUERY, nullptr, 0, &info, sizeof info);
  printf("mali: m3b: DEV_QUERY %#x: gpu id %#x, %u groups of %u queues, %u registers, %u scoreboards, shaders %#llx tiler %#llx, timestamp %llu Hz, firmware %#x\n", r, info.gpu_id,
         info.csg_slot_count, info.cs_slot_count, info.cs_reg_count, info.scoreboard_slot_count, static_cast<unsigned long long>(info.shader_present),
         static_cast<unsigned long long>(info.tiler_present), static_cast<unsigned long long>(info.timestamp_frequency), info.fw_version);
  ok = r == kIOReturnSuccess && info.gpu_id == gpu(kGpuId) && info.cs_reg_count >= 8;

  mali_vm_create_in vmIn = {0};
  mali_vm_create_out vm = {};
  r = KINOUT(a, MALI_VM_CREATE, vmIn, vm);
  printf("mali: m3b: VM_CREATE %#x: vm %u, user range %#llx\n", r, vm.vm, static_cast<unsigned long long>(vm.user_va_range));
  ok = ok && r == kIOReturnSuccess;

  mali_bo_create_in boIn = {0x2000, 0, 0};
  mali_bo_create_out code = {}, data = {};
  r = KINOUT(a, MALI_BO_CREATE, boIn, code);
  boIn.size = 0x100000;
  const IOReturn r2 = KINOUT(a, MALI_BO_CREATE, boIn, data);
  mali_bo_create_in zeroIn = {0, 0, 0};
  mali_bo_create_out junk = {};
  const IOReturn rz = KINOUT(a, MALI_BO_CREATE, zeroIn, junk);
  printf("mali: m3b: BO_CREATE code %#x (handle %u, %#llx B), data %#x (handle %u, %#llx B), a zero size %#x (wanted bad argument %#x)\n", r, code.handle,
         static_cast<unsigned long long>(code.size), r2, data.handle, static_cast<unsigned long long>(data.size), rz, kIOReturnBadArgument);
  ok = ok && r == kIOReturnSuccess && r2 == kIOReturnSuccess && rz == kIOReturnBadArgument && data.size == 0x100000;

  mali_vm_bind_in bind = {vm.vm, MALI_BIND_MAP, code.handle, MALI_BIND_READONLY | MALI_BIND_UNCACHED, 0, kCodeVa, 0x2000};
  const IOReturn rb1 = KIN(a, MALI_VM_BIND, bind);
  bind = {vm.vm, MALI_BIND_MAP, data.handle, MALI_BIND_UNCACHED | MALI_BIND_NOEXEC, 0, kUcDataVa, 0x100000};
  const IOReturn rb2 = KIN(a, MALI_VM_BIND, bind);
  bind = {vm.vm, MALI_BIND_MAP, data.handle, 0, 0, kUcDataVa + 0x80000, 0x1000};                 // inside the mapping above
  const IOReturn rb3 = KIN(a, MALI_VM_BIND, bind);
  bind = {vm.vm, MALI_BIND_MAP, data.handle, 0, 0x200000, kKernelVaBase - 0x10000, 0x1000};      // past the buffer's end
  const IOReturn rb4 = KIN(a, MALI_VM_BIND, bind);
  printf("mali: m3b: VM_BIND code %#x, data %#x, overlapping %#x (wanted no space %#x), past the end %#x (wanted bad argument %#x)\n", rb1, rb2, rb3, kIOReturnNoSpace, rb4, kIOReturnBadArgument);
  ok = ok && rb1 == kIOReturnSuccess && rb2 == kIOReturnSuccess && rb3 == kIOReturnNoSpace && rb4 == kIOReturnBadArgument;
  if (!ok) goto out;

  {
    KMap codeMap, dataMap, syncMap;
    const bool mapped = kmapType(a, code.handle, codeMap) && kmapType(a, data.handle, dataMap);
    printf("mali: m3b: the buffers mapped into the kernel's own map for checking: %s\n", mapped ? "OK" : "FAILED");
    if (!mapped) { kunmap(codeMap); kunmap(dataMap); ok = false; goto out; }
    for (unsigned i = 0; i < 0x100000 / 4; ++i) dataMap.p[i] = 0xdeadbeef;
    volatile uint64_t *prog = reinterpret_cast<volatile uint64_t *>(codeMap.p);
    auto program = [&](unsigned idx, uint64_t va, uint32_t v0, uint32_t v1) {
      const uint64_t p[8] = {csSetSb(3, 0), csMove48(0, va), csMove32(2, v0), csMove32(3, v1), csStore(2, 0, 3, 0), csWait(1u << 0), 0, 0};
      for (unsigned k = 0; k < 8; ++k) prog[idx * 8 + k] = p[k];
      __asm__ volatile("dsb sy" ::: "memory");
    };

    mali_group_create_in gIn = {};
    gIn.vm = vm.vm; gIn.queue_count = 3;
    for (unsigned q = 0; q < 3; ++q) gIn.ring_size[q] = 0x1000;
    gIn.compute_core_mask = gIn.fragment_core_mask = gpu(kShaderPresent); gIn.tiler_core_mask = gpu(kTilerPresent);
    gIn.max_compute_cores = gIn.max_fragment_cores = 4; gIn.max_tiler_cores = 1; gIn.group_priority = 15;
    mali_group_create_out grp = {};
    r = KINOUT(a, MALI_GROUP_CREATE, gIn, grp);
    printf("mali: m3b: GROUP_CREATE %#x: group %u in slot %u\n", r, grp.group, grp.csg_slot);
    ok = r == kIOReturnSuccess;
    if (!ok) { kunmap(codeMap); kunmap(dataMap); goto out; }
    const bool syncOk = kmapType(a, MALI_MAP_SYNCOBJ | grp.group, syncMap);
    printf("mali: m3b: the group's syncobj page mapped: %s\n", syncOk ? "OK" : "FAILED");
    ok = syncOk;

    // submit by handle, wait through FENCE_WAIT, check the data through the mapping of the buffer
    auto job = [&](unsigned q, unsigned idx, uint64_t va, uint32_t v0, uint32_t v1, uint32_t bufOff) -> bool {
      program(idx, va, v0, v1);
      mali_group_submit_in s = {grp.group, q, kCodeVa + idx * 64, 64, 0};
      mali_group_submit_out so = {};
      const IOReturn rs = KINOUT(a, MALI_GROUP_SUBMIT, s, so);
      mali_fence_wait_in w = {grp.group, q, so.seqno, 1000000};
      mali_fence_wait_out wo = {};
      const IOReturn rw = rs == kIOReturnSuccess ? KINOUT(a, MALI_FENCE_WAIT, w, wo) : rs;
      const uint32_t off = bufOff / 4;
      const bool good = rs == kIOReturnSuccess && rw == kIOReturnSuccess && wo.signaled && dataMap.p[off] == v0 && dataMap.p[off + 1] == v1;
      if (!good) printf("mali: m3b: job on queue %u at %#llx: submit %#x wait %#x signaled %u done %llu seqno %llu data %#x %#x (wanted %#x %#x)\n", q, static_cast<unsigned long long>(va), rs, rw,
                        wo.signaled, static_cast<unsigned long long>(wo.done_seqno), static_cast<unsigned long long>(so.seqno), dataMap.p[off], dataMap.p[off + 1], v0, v1);
      return good;
    };
    for (unsigned q = 0; q < 3 && ok; ++q) ok = job(q, q, kUcDataVa + 0x100 + q * 16, 0x71000000 + q, 0x72000000 + q, 0x100 + q * 16);
    ok = ok && job(2, 3, kUcDataVa + 0xff000, 0x73000000, 0x74000000, 0xff000);                    // the last page of the 1 MiB buffer: the scatter list is right
    printf("mali: m3b: jobs by handle on three queues and the buffer's last page: %s\n", ok ? "OK" : "FAILED");
    for (unsigned j = 0; ok && j < 36; ++j) ok = job(1, 8 + j, kUcDataVa + 0x400 + j * 8, 0x75000000 + j, 0x76000000 + j, 0x400 + j * 8);
    printf("mali: m3b: 36 more jobs on queue 1 (the 4 KiB ring wraps), syncobj page says %llu: %s\n",
           static_cast<unsigned long long>(syncOk ? *reinterpret_cast<volatile uint64_t *>(syncMap.p + 4) : 0), ok ? "OK" : "FAILED");

    // a hole in the middle of the mapping, the rest still there; the hole's page mapped again elsewhere
    bind = {vm.vm, MALI_BIND_UNMAP, 0, 0, 0, kUcDataVa + 0x1000, 0x1000};
    const IOReturn ru1 = KIN(a, MALI_VM_BIND, bind);
    bind = {vm.vm, MALI_BIND_UNMAP, 0, 0, 0, kUcDataVa + 0x1000, 0x1000};
    const IOReturn ru2 = KIN(a, MALI_VM_BIND, bind);
    bind = {vm.vm, MALI_BIND_MAP, data.handle, MALI_BIND_UNCACHED | MALI_BIND_NOEXEC, 0x1000, kUcDataVa + 0x400000, 0x1000};
    const IOReturn rm = KIN(a, MALI_VM_BIND, bind);
    printf("mali: m3b: unmap a page %#x, unmap it again %#x (wanted not found %#x), map that page elsewhere %#x\n", ru1, ru2, kIOReturnNotFound, rm);
    ok = ok && ru1 == kIOReturnSuccess && ru2 == kIOReturnNotFound && rm == kIOReturnSuccess;
    ok = ok && job(0, 60, kUcDataVa + 0x400000 + 0x10, 0x77000000, 0x78000000, 0x1010);       // lands at offset 0x1000 + 0x10 of the buffer
    ok = ok && job(0, 61, kUcDataVa + 0x2000, 0x79000000, 0x7a000000, 0x2000) && job(0, 62, kUcDataVa + 0xfe000, 0x7b000000, 0x7c000000, 0xfe000);   // both sides of the hole still work
    printf("mali: m3b: jobs around the hole and through the remapped page: %s\n", ok ? "OK" : "FAILED");

    // another client may not touch these handles
    mali_group_submit_in foreign = {grp.group, 0, kCodeVa, 64, 0};
    mali_group_submit_out fo = {};
    const IOReturn rf1 = KINOUT(b, MALI_GROUP_SUBMIT, foreign, fo);
    mali_vm_destroy_in fv = {vm.vm, 0};
    const IOReturn rf2 = KIN(b, MALI_VM_DESTROY, fv);
    KMap stolen;
    const bool rf3 = kmapType(b, data.handle, stolen);
    kunmap(stolen);
    printf("mali: m3b: a second client: submit %#x, vm destroy %#x (both wanted bad argument %#x), mapping the first client's buffer %s (wanted refused)\n", rf1, rf2, kIOReturnBadArgument, rf3 ? "worked" : "refused");
    ok = ok && rf1 == kIOReturnBadArgument && rf2 == kIOReturnBadArgument && !rf3;

    kunmap(syncMap); kunmap(dataMap); kunmap(codeMap);
    // destroy in the wrong order: the vm refuses while a group uses it
    mali_vm_destroy_in dv = {vm.vm, 0};
    const IOReturn rbusy = KIN(a, MALI_VM_DESTROY, dv);
    printf("mali: m3b: VM_DESTROY while a group uses it: %#x (wanted busy %#x)\n", rbusy, kIOReturnBusy);
    ok = ok && rbusy == kIOReturnBusy;
    // leave the group, the address space and both buffers to the connection closing: that is what a dying process does
  }
out:
  r = a->clientClose();
  a->release();
  b->clientClose();
  b->release();
  bool clean = gBoLive == boBefore;
  for (unsigned g = 0; g < kMaxGroupObjs; ++g) clean = clean && !gGroup[g].used;
  for (unsigned i = 0; i < kMaxCtx; ++i) clean = clean && !gCtx[i].used;
  printf("mali: m3b: both connections closed (%#x): groups, address spaces and buffers all gone: %s (live buffers %u, wanted %u)\n", r, clean ? "yes" : "NO", gBoLive, boBefore);
  ok = ok && clean;
  printf("mali: m3b %s\n", ok ? "PASSED: the user client creates, binds, submits, waits, refuses strangers and cleans up after a closed connection" : "FAILED");
  return ok;
}

/* The same true RUN_FRAGMENT jobs as G7, submitted through the user ABI. */
bool m3c() {
  IOUserClient *client=nullptr;
  if (gService->newUserClient(kernel_task,nullptr,0,&client)!=kIOReturnSuccess || !client) return false;
  KMap views[4]={};mali_bo_create_out bos[4]={};mali_vm_create_out vm={};
  mali_vm_create_in vmIn={0};mali_group_create_out group={};
  bool ok=KINOUT(client,MALI_VM_CREATE,vmIn,vm)==kIOReturnSuccess;
  const uint64_t addresses[]={0x10000000,0x10028000,0x10030000,0x10004000};
  const uint64_t lengths[]={16384,16384,98304,16384};
  for (unsigned i=0;i<4 && ok;++i) {
    mali_bo_create_in request={lengths[i],0,0};
    ok=KINOUT(client,MALI_BO_CREATE,request,bos[i])==kIOReturnSuccess;
    if (ok) ok=kmapType(client,bos[i].handle,views[i]);
    mali_vm_bind_in bind={vm.vm,MALI_BIND_MAP,bos[i].handle,
      static_cast<uint32_t>(MALI_BIND_UNCACHED|MALI_BIND_NOEXEC|(i<2?MALI_BIND_READONLY:0)),0,addresses[i],lengths[i]};
    if (ok) ok=KIN(client,MALI_VM_BIND,bind)==kIOReturnSuccess;
  }
  if (ok) {
    auto copy=[](volatile uint32_t *dst,const void *src,size_t bytes) {
      const uint8_t *in=static_cast<const uint8_t *>(src);volatile uint8_t *out=reinterpret_cast<volatile uint8_t *>(dst);
      for (size_t i=0;i<bytes;++i) out[i]=in[i];
    };
    /* User ABI requires every CS start to be 64-byte aligned. G7's packed
     * 152-byte streams can be contiguous in its direct ring, but not here. */
    for(unsigned i=0;i<3;++i)copy(views[0].p+i*48,pearl_clear_cs[i],sizeof(pearl_clear_cs[i]));
    for (unsigned i=0;i<3;++i) copy(views[1].p+i*64,pearl_clear_fbd[i],sizeof(pearl_clear_fbd[i]));
    copy(views[1].p+1024,pearl_clear_samples,sizeof(pearl_clear_samples));
    for (unsigned i=0;i<98304/4;++i) views[2].p[i]=0xa5a5a5a5;
    for (unsigned i=0;i<16384/4;++i) views[3].p[i]=0xa5a5a5a5;
    views[3].p[1]=0;
    __asm__ volatile("dsb sy" ::: "memory");
    mali_group_create_in params={};params.vm=vm.vm;params.queue_count=1;params.ring_size[0]=4096;
    params.compute_core_mask=params.fragment_core_mask=gpu(kShaderPresent);params.tiler_core_mask=1;
    params.max_compute_cores=params.max_fragment_cores=params.max_tiler_cores=1;params.group_priority=15;
    ok=KINOUT(client,MALI_GROUP_CREATE,params,group)==kIOReturnSuccess;
  }
  for (unsigned round=0;round<3 && ok;++round) {
    mali_group_submit_in submit={group.group,0,addresses[0]+round*192,sizeof(pearl_clear_cs[0]),0};
    mali_group_submit_out seq={};
    IOReturn submitted=KINOUT(client,MALI_GROUP_SUBMIT,submit,seq);ok=submitted==kIOReturnSuccess;
    if(!ok){printf("mali: m3c submit refused round=%u status=%08x va=%llx\n",round+1,submitted,static_cast<unsigned long long>(submit.cs_va));break;}
    mali_fence_wait_in wait={group.group,0,seq.seqno,3000000};mali_fence_wait_out done={};
    if (ok) ok=KINOUT(client,MALI_FENCE_WAIT,wait,done)==kIOReturnSuccess && done.signaled && done.done_seqno>=seq.seqno;
    if (!ok) {gPoisoned=true;break;}
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t marker=views[3].p[0],error=views[3].p[1];
    bool markerOk=marker==0x434c5231U+round && !error,pixelsOk=true,guardsOk=true;
    printf("mali: m3c round=%u seq=%llu done=%llu marker=%08x error=%08x first=%08x\n",
      round+1,static_cast<unsigned long long>(seq.seqno),static_cast<unsigned long long>(done.done_seqno),
      marker,error,views[2].p[64]);
    const volatile uint8_t *pixels=reinterpret_cast<volatile uint8_t *>(views[2].p);
    for (unsigned off=0;off<98304 && pixelsOk;++off) {
      unsigned slot=off/32768,byte=off%32768;const unsigned *c=pearl_clear_cases[slot];unsigned expected=0xa5;
      if (slot<=round && byte>=256) {unsigned pos=byte-256,row=pos/c[2],col=pos%c[2];if(row<c[1]&&col<c[0]*4)expected=(c[3]>>((col&3)*8))&255;}
      if (pixels[off]!=expected) {printf("mali: m3c mismatch round=%u byte=%u got=%02x wanted=%02x\n",round+1,off,pixels[off],expected);pixelsOk=false;}
    }
    for(unsigned i=2;i<16384/4 && guardsOk;++i)if(views[3].p[i]!=0xa5a5a5a5){
      printf("mali: m3c sync guard round=%u word=%u got=%08x\n",round+1,i,views[3].p[i]);guardsOk=false;
    }
    ok=markerOk&&pixelsOk&&guardsOk;
    printf("YukinoXNU: GPU G8 ABI fragment round=%u %ux%u all-pixels+guards %s\n",round+1,pearl_clear_cases[round][0],pearl_clear_cases[round][1],ok?"PASS":"FAIL");
  }
  if(group.group && !gPoisoned){mali_group_destroy_in destroy={group.group,0};ok=(KIN(client,MALI_GROUP_DESTROY,destroy)==kIOReturnSuccess)&&ok;}
  for(unsigned i=0;i<4;++i)kunmap(views[i]);
  client->clientClose();client->release();
  printf("YukinoXNU: GPU G8 ABI fragment result=%u; 5376 pixels, lifecycle %s\n",ok&&!gPoisoned, gPoisoned?"retained":"clean");
  return ok&&!gPoisoned;
}

bool serviceCreate() {
  gService = OSTypeAlloc(LegacyMaliService);
  if (!gService || !gService->init() || !gService->attach(IOService::getResourceService()) || !gService->start(IOService::getResourceService())) {
    printf("mali: could not make the service\n");
    return false;
  }
  return true;
}

// The sandbox's profiles of the original OS name no class of this driver, so every process but launchd (the init process of the test
// program is the exception) is refused an open of the service. The service names the processes that get it in place of the sandbox's verdict
// (the kernel's native_sandbox_grant, UniXNU's zzw-native-adreno-sandbox-grant: a comma-separated list of process names). The test program
// and the child it forks; boot-arg mali-grant=name[,name...] names others (the render server will be one, M4).

// ---- The registry-visible accelerator for the original Metal discovery -------------------------------------------------------------------------------
// IOServiceMatching("IOAcceleratorES") -> MetalPluginName -> /System/Library/Extensions/<name>.bundle -> its principal class -> initWithAcceleratorPort:.
// The class is named after Apple's AGXAccelerator on purpose (the original sandbox profiles name that class), and derives from IOAcceleratorES
// exactly as the original base is laid out (nothing beyond IOService: 136 bytes, no operational overrides). The original kernel gets that parent
// from IOGPUFamily; this kernel has no such kext in the root, so the parent is made at run time as well, with the same name and base layout.
// Same recipe as UniXNU-sheng's NativeAdrenoAccelerator + GpuPowerProbe::publishMetal, minus the static-initializer staging.
class AccelMeta;
const OSMetaClass *gAccelMeta;

/* Minimal accelerator-port user client.  The Metal plugin does the real GPU
 * work through MaliService; the IOAcceleratorES port only has to open. */
class MaliAccelClient : public IOUserClient {
  OSDeclareDefaultStructors(MaliAccelClient)
 public:
  bool initWithTask(task_t owningTask, void *securityToken, UInt32 type) override;
  bool start(IOService *provider) override;
  IOReturn clientClose() override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
      IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-variable"
OSDefineMetaClassAndStructors(MaliAccelClient, IOUserClient)
#pragma clang diagnostic pop

bool MaliAccelClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type) {
  printf("mali: metal: accel client init type=%u\n", type);
  return IOUserClient::initWithTask(owningTask, securityToken, type);
}
bool MaliAccelClient::start(IOService *provider) {
  printf("mali: metal: accel client start provider=%p\n", provider);
  return IOUserClient::start(provider);
}
IOReturn MaliAccelClient::clientClose() {
  terminate();
  return kIOReturnSuccess;
}
IOReturn MaliAccelClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) {
  printf("mali: metal: accel client externalMethod sel=%u\n", selector);
  return IOUserClient::externalMethod(selector, arguments, dispatch, target, reference);
}

class MaliAccelerator : public IOService {
 public:
  MaliAccelerator();
  virtual const OSMetaClass *getMetaClass() const override { return gAccelMeta; }
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
 protected:
  virtual ~MaliAccelerator() override;
};

class AccelMeta : public OSMetaClass {
 public:
  // The base class keeps operator new private (its instances are static members); this one is built in place.
  static void *operator new(size_t, void *where) { return where; }
  AccelMeta(const char *name, const OSMetaClass *super) : OSMetaClass(name, super, sizeof(IOService)) {}
  virtual OSObject *alloc() const override { return new MaliAccelerator; }
  void constructed() const { instanceConstructed(); }
  void destructed() const { instanceDestructed(); }
};

MaliAccelerator::MaliAccelerator() : IOService(gAccelMeta) { static_cast<const AccelMeta *>(gAccelMeta)->constructed(); }
MaliAccelerator::~MaliAccelerator() { static_cast<const AccelMeta *>(gAccelMeta)->destructed(); }

IOReturn MaliAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) {
  printf("mali: metal: newUserClient type=%u\n", type);
  if (!handler) return kIOReturnBadArgument;
  MaliAccelClient *client = OSTypeAlloc(MaliAccelClient);
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithTask(owningTask, securityID, type) || !client->start(this)) {
    client->release();
    return kIOReturnError;
  }
  *handler = client;
  return kIOReturnSuccess;
}

IOService *gAccelerator;

void publishAccelerator() {
  char plugin[32] = "PearlMetal", klass[32] = "PearlMetalDevice", grant[512] = "backboardd,iconservicesagen,Preferences,SpringBoard,PosterBoard,PaperBoard,LegacyPoster,mediaserverd,WidgetRenderer_D,AegirPoster,KaleidoscopePost,CollectionsPoste,PhotosPosterProv,MercuryPosterExt,GradientPosterEx,EmojiPosterExten,ExtragalacticPos,HelloPosterExten,PridePosterExten,UnityPosterExten,com.apple.WebKit,WebSheet,MobileSafari,SafariViewServic,MobileSlideShow";   // names are compared up to 16 characters: the wallpaper extensions render too (which of them is on the lock screen depends on the Data volume, so all of them are named)
  PE_parse_boot_argn("mali-plugin", plugin, sizeof plugin);
  PE_parse_boot_argn("mali-plugin-grant", grant, sizeof grant);
  // The original parent comes from IOGPUFamily. It is a kext in Apple's kernel, not in this kernel and not on this root; a missing or
  // unloadable kext is expected and the parent is made below instead. A loaded one is used unchanged (its layout must still be IOService).
  const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
  const OSSymbol *name = OSSymbol::withCString("IOAcceleratorES");
  const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
  OSSafeReleaseNULL(name);
  if (parent && parent->getClassSize() != sizeof(IOService)) {
    printf("mali: metal: IOAcceleratorES is %u bytes, not the %lu of the original base\n", parent->getClassSize(), (unsigned long)sizeof(IOService));
    return;
  }
  if (!parent) printf("mali: metal: IOGPUFamily load %#x, no IOAcceleratorES; publishing a private base\n", loaded);
  void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
  if (!handle) { printf("mali: metal: preModLoad failed\n"); return; }
  alignas(16) static unsigned char esStorage[sizeof(AccelMeta)];
  if (!parent) {
    parent = new (static_cast<void *>(esStorage)) AccelMeta("IOAcceleratorES", IOService::metaClass);
  }
  alignas(16) static unsigned char metaStorage[sizeof(AccelMeta)];
  gAccelMeta = new (static_cast<void *>(metaStorage)) AccelMeta("AGXAccelerator", parent);
  const OSReturn registered = OSMetaClass::postModLoad(handle);
  if (registered) { printf("mali: metal: could not register the class (%#x)\n", registered); return; }
  gAccelerator = static_cast<IOService *>(gAccelMeta->alloc());
  if (!gAccelerator || !gAccelerator->init()) { printf("mali: metal: no accelerator object\n"); return; }
  gAccelerator->setProperty("MetalPluginName", plugin);
  gAccelerator->setProperty("MetalPluginClassName", klass);
  gAccelerator->setProperty("NativeSandboxGrantProcess", grant);
  if (!gAccelerator->attach(IOService::getPlatform())) { printf("mali: metal: attach failed\n"); return; }
  gAccelerator->registerService();
  printf("mali: metal: AGXAccelerator (an IOAcceleratorES) registered, plugin %s class %s, sandbox grant %s\n", plugin, klass, grant);
}

void serviceRegister() {
  char grant[512] = "gpu-test,backboardd,iconservicesagen,Preferences,SpringBoard,PosterBoard,PaperBoard,LegacyPoster,mediaserverd,WidgetRenderer_D,AegirPoster,KaleidoscopePost,CollectionsPoste,PhotosPosterProv,MercuryPosterExt,GradientPosterEx,EmojiPosterExten,ExtragalacticPos,HelloPosterExten,PridePosterExten,UnityPosterExten,com.apple.WebKit,WebSheet,MobileSafari,SafariViewServic,MobileSlideShow";
  PE_parse_boot_argn("mali-grant", grant, sizeof grant);
  gService->setProperty("NativeSandboxGrantProcess", grant);
  gService->registerService();
  printf("mali: service \"%s\" registered: userland can open it (IOServiceGetMatchingService); sandbox grant: %s\n", MALI_SERVICE, grant);
  unsigned metal = 0;
  PE_parse_boot_argn("mali-metal", &metal, sizeof metal);
  if (metal) publishAccelerator();
}

}  // namespace

/* The xaga GPU driver registers MaliService itself; this publishes only the
 * IOAcceleratorES node that tells Metal which plug-in provides the device. */
extern "C" void
pearl_publish_metal_accelerator(void)
{
  publishAccelerator();
}

// The owner's test program and what it loads (MaliMetal's usertest/build.sh makes gpu_files.inc: signed Mach-Os, the big ones as zlib streams) for
// boot-arg evb10-exec=1 of the userland hook (UniXNU-evb10 patches/xnu/evb10-userland-mounts.patch), which writes them to the Data volume and starts the first one as
// the init process. Without the .inc there are no files.
struct TestFile {
  const char *name;
  const unsigned char *data;
  size_t size;      // as carried
  size_t rawSize;   // inflated size; 0: carried as is
};
#if __has_include("gpu_files.inc")
#include "gpu_files.inc"   // static const TestFile kTestFiles[]; static const unsigned kTestFileCount
#else
static const TestFile kTestFiles[1] = {{nullptr, nullptr, 0, 0}};
static const unsigned kTestFileCount = 0;
#endif

// The GPU addon the loader placed after the trust caches (/chosen/memory-map/GpuAddon; MaliMetal's metal-plugin/make-addon.py makes it, `unixnu build
// payload --gpu-addon` carries it): the Metal plugin bundle the kernel writes into the Data volume and union-mounts over /System/Library/Extensions.
// Boot memory, never freed here. Returns 0 without one. (UniXNU's NativeRamBlock has the same function; this kernel has no RamBlock driver.)
extern "C" int mali_gpu_addon(const uint8_t **data, uint64_t *bytes) {
  if (!data || !bytes) return 0;
  *data = nullptr;
  *bytes = 0;
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (!map) return 0;
  OSData *range = OSDynamicCast(OSData, map->getProperty("GpuAddon"));
  uint64_t physical = 0, size = 0;
  if (range && range->getLength() == 16) {
    memcpy(&physical, range->getBytesNoCopy(), 8);
    memcpy(&size, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  map->release();
  if (!size || size > (UINT64_C(64) << 20) || (physical & 4095)) return 0;
  *data = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(physical));
  if (!*data) return 0;
  *bytes = size;
  return 1;
}

// The test program of another driver follows the owner's (Rk3588Vdec's VideoToolbox test, scripts/data/Rk3588Vdec/usertest of the SoC repository). This weak
// definition is the answer of a kernel that does not carry it; with no gpu_files.inc, that program is the first file and so the init process.
extern "C" __attribute__((weak)) int vdec_test_file(unsigned, const char **, const uint8_t **, size_t *, size_t *) { return -1; }

extern "C" int mali_test_file(unsigned index, const char **name, const uint8_t **data, size_t *size, size_t *rawSize) {
  if (index >= kTestFileCount) return vdec_test_file(index - kTestFileCount, name, data, size, rawSize);
  *name = kTestFiles[index].name;
  *data = kTestFiles[index].data;
  *size = kTestFiles[index].size;
  *rawSize = kTestFiles[index].rawSize;
  return 0;
}

// ---- the display's fence: a swap may flip the panel to a surface only once the GPU work submitted before the swap is done ----
// mali_fence_take: the groups' queues that still have jobs running, as triples { serial, seqno, group << 8 | queue }, at most cap of them;
// returns the count, -1 when the driver is busy with a call (try again), -2 when there are more than cap (then the fence is "all idle", count ~0).
// mali_fence_done: 1 when all of them have reached their seqno (a group that is gone counts as done), 0 when not, -1 when the driver is busy.
extern "C" int mali_fence_take(uint64_t *entries, unsigned cap) {
  if (!gLock || !IOLockTryLock(gLock)) return -1;
  unsigned n = 0;
  int result = 0;
  for (unsigned g = 0; g < kMaxGroupObjs && result == 0; ++g) {
    Group &gr = gGroup[g];
    if (!gr.used || !gr.sync.kva) continue;
    // Only the render server's work is what a frame waits for: a poster extension or an app whose job is stalled (a GPU that waits on a
    // sync nobody signals, a group that is not running) must not hold the panel's frames back.
    if (!gr.owner || strcmp(static_cast<MaliClient *>(gr.owner)->name(), "backboardd") != 0) continue;
    for (unsigned q = 0; q < gr.queues; ++q) {
      const uint64_t done = *reinterpret_cast<volatile uint64_t *>(gr.sync.kva + q * 16);
      if (done >= gr.q[q].seqno) continue;
      if (n == cap) { result = -2; break; }
      entries[3 * n] = gr.serial; entries[3 * n + 1] = gr.q[q].seqno; entries[3 * n + 2] = (static_cast<uint64_t>(g) << 8) | q;
      ++n;
    }
  }
  IOLockUnlock(gLock);
  return result ? result : static_cast<int>(n);
}

extern "C" int mali_fence_done(const uint64_t *entries, unsigned count) {
  if (!gLock || !IOLockTryLock(gLock)) return -1;
  int pending = 0;
  if (count == ~0u) {
    for (unsigned g = 0; g < kMaxGroupObjs && !pending; ++g) {
      Group &gr = gGroup[g];
      if (!gr.used || !gr.sync.kva) continue;
      if (!gr.owner || strcmp(static_cast<MaliClient *>(gr.owner)->name(), "backboardd") != 0) continue;
      for (unsigned q = 0; q < gr.queues; ++q)
        if (*reinterpret_cast<volatile uint64_t *>(gr.sync.kva + q * 16) < gr.q[q].seqno) { pending = 1; break; }
    }
  } else {
    for (unsigned i = 0; i < count && !pending; ++i) {
      const unsigned g = static_cast<unsigned>(entries[3 * i + 2] >> 8), q = entries[3 * i + 2] & 0xff;
      if (g >= kMaxGroupObjs) continue;
      Group &gr = gGroup[g];
      if (!gr.used || gr.serial != entries[3 * i] || !gr.sync.kva || q >= gr.queues) continue;
      if (*reinterpret_cast<volatile uint64_t *>(gr.sync.kva + q * 16) < entries[3 * i + 1]) pending = 1;
    }
  }
  IOLockUnlock(gLock);
  return pending ? 0 : 1;
}

// What a fence that gave up was waiting for (the first few times only): which group of whom, how far it got, how long ago it last ran.
extern "C" void mali_fence_describe(const uint64_t *entries, unsigned count) {
  static unsigned told;
  if (told >= 12 || !gLock || !IOLockTryLock(gLock)) return;
  if (count == ~0u) {
    printf("mali: fence gave up: more waiting queues than it tracks\n");
    ++told;
  } else {
    for (unsigned i = 0; i < count && told < 12; ++i) {
      const unsigned g = static_cast<unsigned>(entries[3 * i + 2] >> 8), q = entries[3 * i + 2] & 0xff;
      if (g >= kMaxGroupObjs) continue;
      Group &gr = gGroup[g];
      if (!gr.used || gr.serial != entries[3 * i] || !gr.sync.kva || q >= gr.queues) continue;
      const uint64_t done = *reinterpret_cast<volatile uint64_t *>(gr.sync.kva + q * 16);
      if (done >= entries[3 * i + 1]) continue;
      printf("mali: fence gave up: group %u of %s queue %u at job %llu of %llu, slot %s%u, last scheduled %llu groups ago\n", gr.id,
             gr.owner ? static_cast<MaliClient *>(gr.owner)->name() : "?", q, static_cast<unsigned long long>(done),
             static_cast<unsigned long long>(entries[3 * i + 1]), gr.csg == kNoSlot ? "none " : "", gr.csg == kNoSlot ? 0u : gr.csg,
             static_cast<unsigned long long>(gUseClock - gr.lastUse));
      ++told;
    }
  }
  IOLockUnlock(gLock);
}

// The host's own cache clean (GPU_CMD FLUSH_CACHES: L2 and load/store cache clean), for the display's check that the GPU's output reached memory.
extern "C" bool mali_clean_caches(void) {
  if (!gLock || !gGpu) return false;
  IOLockLock(gLock);
  gpuWrite(kIntClear, 1u << 17);
  gpuWrite(kCmd, 4u | ((1u | (1u << 4)) << 8));
  const bool done = waitUs(200000, [] { return (gpu(kIntRaw) & (1u << 17)) != 0; });
  IOLockUnlock(gLock);
  return done;
}

// mali-sample=1: every two seconds, watch GPU_STATUS.ACTIVE for 200 ms as fast as the bus allows and say how much of the time the GPU
// was busy, how long one burst of work lasts and how long the gaps between bursts are. That tells whether the frames are bound by the GPU
// itself (busy nearly all the time) or by what feeds it (bursts short, gaps long).
thread_call_t gSampleCall;
void gpuActivityTick(thread_call_param_t, thread_call_param_t) {
  uint64_t freq;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  // The speed of the core this runs on: a chain of dependent adds retires one per cycle on the Cortex-A55 and A76 alike.
  unsigned long long mhz[3] = {};
  for (unsigned pass = 0; pass < 3; ++pass) {
    uint64_t chain = 0;
    const uint64_t t0 = cntvct();
    for (uint64_t i = 0; i < 4000000; ++i) __asm__ volatile("add %0, %0, #1" : "+r"(chain));
    const uint64_t t1 = cntvct();
    mhz[pass] = t1 > t0 ? 4000000ull * freq / (t1 - t0) / 1000000 : 0;
  }
  printf("mali: cpu %u speed %llu / %llu / %llu MHz (dependent adds)\n", static_cast<unsigned>(cpu_number()), mhz[0], mhz[1], mhz[2]);
  const uint64_t submits0 = gCallStat[MALI_GROUP_SUBMIT].n;
  const uint64_t begin = cntvct();
  uint64_t now = begin, runStart = 0, gapStart = begin, samples = 0, active = 0, runs = 0, runTicks = 0, longest = 0, gaps = 0, gapTicks = 0;
  bool was = false;
  do {
    now = cntvct();
    const bool on = (gpu(kStatus) & 1) != 0;
    ++samples;
    if (on) ++active;
    if (on && !was) { ++runs; runStart = now; gapTicks += now - gapStart; ++gaps; }
    if (!on && was) { const uint64_t r = now - runStart; runTicks += r; if (r > longest) longest = r; gapStart = now; }
    was = on;
  } while (now - begin < freq / 5);
  const uint64_t us = 1000000 / freq ? 1000000 / freq : 1;
  (void)us;
  const unsigned long long busyPermille = samples ? active * 1000 / samples : 0;
  printf("mali: activity over 200 ms: busy %llu.%llu%% (%llu samples), %llu bursts, burst mean %llu us longest %llu us, gap mean %llu us, submits %llu\n",
         busyPermille / 10, busyPermille % 10, static_cast<unsigned long long>(samples), static_cast<unsigned long long>(runs),
         static_cast<unsigned long long>(runs ? runTicks * 1000000 / freq / runs : 0), static_cast<unsigned long long>(longest * 1000000 / freq),
         static_cast<unsigned long long>(gaps > 1 ? gapTicks * 1000000 / freq / (gaps - 1) : 0),
         static_cast<unsigned long long>(gCallStat[MALI_GROUP_SUBMIT].n - submits0));
  if (active * 2 > samples && gLock && IOLockTryLock(gLock)) {
    gpuStallScan();
    IOLockUnlock(gLock);
  }
  static unsigned stuckTicks;
  if (busyPermille > 900 && gCallStat[MALI_GROUP_SUBMIT].n == submits0) {
    if (++stuckTicks >= 3) panic("GPU busy at 100%% with no new submits (stall dump above)");
  } else stuckTicks = 0;
  uint64_t deadline;
  clock_interval_to_deadline(1800, NSEC_PER_MSEC, &deadline);
  thread_call_enter_delayed(gSampleCall, deadline);
}

extern "C" int pearl_native_start(int (*powered)(void *), void *cookie) {
  static bool started;
  if (started || !powered || !powered(cookie)) return 0;
  started = true;
  gPowered = powered; gPowerCookie = cookie; gLevel = 7;
  gGpu = reinterpret_cast<volatile uint32_t *>(ml_io_map(kGpuPhys, kGpuMapSize));
  if (!gGpu || !powered(cookie)) return 0;
  if (gpu(kGpuId) != 0xa8670004U || gpu(kMmuFeatures) != 0x2830 || gpu(kMcuStatus)) return 0;
  identify(); boPoolInit();
  // Once reset or DMA state is touched, failure retains the GPUEB reference.
  if (!softReset()) return -1;
  gpuWrite(kIntMask, 0); gpuWrite(kJobIntMask, 0); gpuWrite(kMmuIntMask, 0);
  gpuWrite(0x304, 31); // Same non-coherent contract as the verified G3..G7 path.
  gpuWrite(kL2PwrOn, 1);
  if (!waitUs(100000, [] { return gpu(kL2Ready) == 1 && gpu(kL2PwrTrans) == 0; })) return -1;
  if (!loadFirmware() || !asEnable(0, gMcuVm.pool.pa) || !startMcu() || !globalInterface()) return -1;
  for(unsigned pass=1;pass<=3;++pass){
    printf("YukinoXNU: GPU G8 MMU/lifecycle stress pass=%u/3\n",pass);
    if(!m3())return -1;
  }
  gLock = IOLockAlloc();
  if (!gLock || !serviceCreate() || !m3b() || !m3c()) return -1;
  gTilerPoll = thread_call_allocate_with_options(pollTilerOom, nullptr,
      THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
  if (!gTilerPoll) printf("mali: CS_TILER_OOM worker unavailable\n");
  serviceRegister();
  int sample = 0;
  PE_parse_boot_argn("mali-sample", &sample, sizeof(sample));
  if (sample) {
    gSampleCall = thread_call_allocate(gpuActivityTick, nullptr);
    if (gSampleCall) {
      uint64_t deadline;
      clock_interval_to_deadline(2000, NSEC_PER_MSEC, &deadline);
      thread_call_enter_delayed(gSampleCall, deadline);
    }
  }
  printf("YukinoXNU: GPU G8 native Panthor ABI selftest PASS; persistent GPUEB owner; desktop pending\n");
  return 1;
}
