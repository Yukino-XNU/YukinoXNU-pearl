#!/usr/bin/env python3
"""Build the Apple Device Tree for the pearl XNU bring-up (MediaTek MT6896).

Structure follows ios-nabu's tools/mkadt.py (the tree their XNU 8796 boot path
actually reads) with pearl values taken from the mainline board DT and the
vendor Android DT:

  GICv3 distributor 0x0C000000/0x40000, redistributor 0x0C040000/0x200000,
  virtual timer INTID 27 (PPI 11), timebase 13 MHz, DRAM window at
  0xC0000000/0x10000000, boot framebuffer 0xFE14F000 (1088 x 2460, 4352 B/line).

The kernel-managed RAM window is a 256 MiB run the LK memory map marks as
normal memory below the first carve-out; the UFS and display driver nodes are
left out on purpose, so only the generic platform, CPU, timer and framebuffer
console paths run.

The /product node is copied from the iPhone X (D22AP) device tree of the
target IPSW: the same userland identity that ios-nabu boots.

Usage: mkadt-pearl.py OUT.adt [--dram-base HEX] [--dram-size HEX] [--dump]
"""
import argparse
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adt  # noqa: E402

# Panic log region carved from the top of the DRAM window and exposed to XNU
# as /pram + /chosen/embedded-panic-log-size (ios-sweet showed XNU needs it).
PANIC_LOG_SIZE = 0x100000

DRAM_BASE = 0x80000000
DRAM_SIZE = 0x280000000

SOC_BASE = 0x0C000000          # MTK gic500 block; /arm-io children are relative to it
SOC_SIZE = 0x00400000
GICD, GICD_SIZE = 0x0C000000, 0x00040000
GICR, GICR_SIZE = 0x0C040000, 0x00200000
VTIMER_INTID = 27              # architected virtual timer, PPI 11
TIMEBASE = 13000000            # clk13m

FB, FB_SIZE = 0xFE14F000, 0x1EB0000     # "Display Reserved" in the LK memory map
FB_W, FB_H, FB_STRIDE = 1088, 2460, 1088 * 4

ECID = 0x504541524C000001      # 'PEARL' + 1, synthetic platform seed
CHIP_ID = 0x8015               # A11, the chip the iPhone X userland expects

# APT of the iPhone X (D22AP) device tree, extracted from the target IPSW:
#   adt.py unwrap Firmware/all_flash/DeviceTree.d22ap.im4p refs/d22ap.adt
D22AP_ADT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../refs/d22ap.adt')

BOOT_MANIFEST_HASH = hashlib.sha384(b'pearl boot manifest').digest()

u32 = lambda *v: struct.pack('<%dI' % len(v), *v)
u64 = lambda *v: struct.pack('<%dQ' % len(v), *v)
cstr = lambda s: s.encode() + b'\0'


def node(name, props=(), children=()):
    n = adt.Node()
    n.props = [('name', 0, cstr(name))] + [(k, 0, v) for k, v in props]
    n.children = list(children)
    return n


def product_props(path=D22AP_ADT):
    """/product properties of the real D22AP tree, without placeholders."""
    if not os.path.exists(path):
        print(f'warning: {path} missing, no /product node', file=sys.stderr)
        return None
    root, _ = adt.parse(open(path, 'rb').read())
    for child in root.children:
        if dict((k, v) for k, _, v in child.props).get('name') == b'product\0':
            return [(k, v) for k, flags, v in child.props if not flags and k not in ('name', 'AAPL,phandle')]
    raise SystemExit(f'{path}: no /product node')


def build(dram_base=DRAM_BASE, dram_size=DRAM_SIZE, seed=None):
    # Carve the panic log off the top so the kernel never allocates over it.
    panic_base = dram_base + dram_size - PANIC_LOG_SIZE
    dram_size -= PANIC_LOG_SIZE
    seed = seed if seed is not None else os.urandom(64)
    phandle = iter(range(1, 1000))
    ph = lambda: ('AAPL,phandle', u32(next(phandle)))

    chosen = node('chosen', [
        ph(),
        ('dram-base', u64(dram_base)),
        ('dram-size', u64(dram_size)),
        ('random-seed', seed),
        ('debug-enabled', u32(1)),
        ('embedded-panic-log-size', u32(PANIC_LOG_SIZE)),
        ('firmware-version', cstr('pearl-shim')),
        ('system-firmware-version', cstr('pearl-shim')),
        ('boot-manifest-hash', BOOT_MANIFEST_HASH),
        ('crypto-hash-method', cstr('sha2-384')),
        # 1080x2460 @3x: the iPhone X-class point canvas the userland lays out for.
        ('display-scale', u32(3)),
        ('unique-chip-id', struct.pack('<Q', ECID)),
        ('chip-id', u32(CHIP_ID)),
        # dev-fused, undemoted board (0, 0, 1, 1), same as the iPhone X tree says.
        ('certificate-production-status', u32(0)),
        ('effective-production-status-ap', u32(0)),
        ('certificate-security-mode', u32(1)),
        ('effective-security-mode-sep', u32(1)),
    ], [node('memory-map', [ph()]),
        # SIP relaxed like `csrutil disable`; lp-sip1: unsealed root allowed.
        node('asmb', [ph(), ('lp-sip0', u64(0x6f)), ('lp-sip1', u32(1))])])

    # MT6896: cores 0-3 are Cortex-A55 at 0x000..0x300, 4-7 Cortex-A78 at
    # 0x400..0x700 (mt6895.dtsi). reg is the MPIDR Affinity1 value.
    frequencies = [2000000000] * 4 + [2750000000] * 4
    cpu_nodes = [node(f'cpu{core}', [
        ph(),
        ('device_type', cstr('cpu')),
        # The kernel's CPU personality matches this string; keep it.
        ('compatible', cstr('qcom,kryo485') + cstr('ARM,v8')),
        ('reg', u32(core << 8)),
        ('cpu-id', u32(core)),
        ('cluster-id', u32(0)),
        ('cluster-type', u32(0)),
        ('die-cluster-id', u32(0)),
        ('cluster-core-id', u32(core)),
        # MT6895: cpu0-3 are Cortex-A55 (efficiency), cpu4-7 Cortex-A78
        # (performance). XNU's topology parser reads cluster-type ('E'/'P') and
        # the cache geometry for scheduling decisions.
        ('cluster-type', u32(ord('E') if core < 4 else ord('P'))),
        ('l2-cache-size', u32(128 * 1024 if core < 4 else 512 * 1024)),
        ('l2-cache-id', u32(core)),
        ('l2-cache-line-size', u32(64)),
        ('l3-cache-size', u32(4 * 1024 * 1024)),
        ('l3-cache-id', u32(0)),
        ('l3-cache-line-size', u32(64)),
        ('state', cstr('running' if core == 0 else 'stopped')),
        ('timebase-frequency', u32(TIMEBASE)),
        ('clock-frequency', u32(frequencies[core])),
        ('bus-frequency', u32(100000000)),
        ('memory-frequency', u32(2133000000)),
        ('peripheral-frequency', u32(TIMEBASE)),
        ('fixed-frequency', u32(TIMEBASE)),
    ]) for core in range(8)]
    cpus = node('cpus', [ph(), ('#address-cells', u32(1)), ('#size-cells', u32(0))], cpu_nodes)

    gic = node('gic', [
        ph(),
        ('compatible', cstr('arm,gic-v3')),
        ('interrupt-controller', b''),
        ('virtual-timer-intid', u32(VTIMER_INTID)),
        ('reg', u64(GICD - SOC_BASE, GICD_SIZE, GICR - SOC_BASE, GICR_SIZE)),
    ])
    arm_io = node('arm-io', [
        ph(),
        ('device_type', cstr('pearl-io')),
        ('compatible', cstr('pearl-io') + cstr('arm-io')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
        ('ranges', u64(0, SOC_BASE, SOC_SIZE)),
    ], [gic,
        # No PMU here; watchdogd otherwise stages through the PMU registers.
        node('wdt', [ph(), ('no-pmu', u32(1))]),
        # Built-in AppleCLCD (IOMobileFramebuffer, CPU renderer) matches this
        # nub by compatible "pearl,display"; iOS counts /arm-io children with
        # device_type display-subsystem and reads the canvas size here.
        node('disp0', [
            ph(),
            ('compatible', cstr('pearl,display')),
            ('device_type', cstr('display-subsystem')),
            ('reg', u64(FB, FB_SIZE)),
            ('canvas-width', u32(FB_W)),
            ('canvas-height', u32(FB_H)),
            ('framebuffer-pitch', u32(FB_STRIDE)),
        ])])

    fbcon = node('pearl-fbcon', [
        ph(),
        ('reg', u64(FB, FB_SIZE)),
        ('width', u32(FB_W)),
        ('height', u32(FB_H)),
        ('stride', u32(FB_STRIDE)),
    ])

    # MTK UFSHCI host (nai_ufs): bsd/dev/nabu_ufs.c looks this node up for its
    # register window and drives the host the bootloader left running.
    pearl_ufs = node('pearl-ufs', [
        ph(),
        ('reg', u64(0x112B0000, 0x10000)),
    ])

    defaults = node('defaults', [ph(), ('no-effaceable-storage', u32(1))])
    buttons = node('buttons', [ph(), ('button-names', cstr('volup') + cstr('voldown') + cstr('hold')),
                               ('opposed-power-vol-buttons', u32(1)),
                               ('home-button-type', u32(2))])
    product = product_props()
    products = [node('product', [ph()] + product)] if product else []

    root_compatible = (cstr('D22AP') + cstr('iPhone10,3') + cstr('xiaomi,pearl')
                       + cstr('mediatek,mt6895') + cstr('AppleARM'))
    # Panic log region: /pram reg = <phys size>, just above the dram window we
    # expose, so XNU maps it but never allocates into it.
    pram = node('pram', [ph(), ('reg', u64(panic_base) + u64(PANIC_LOG_SIZE))])
    return node('device-tree', [
        ph(),
        ('compatible', root_compatible),
        ('model', cstr('iPhone10,3')),
        ('target-type', cstr('D22')),
        ('target-sub-type', cstr('D22AP')),
        ('manufacturer', cstr('Apple Inc.')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
    ], [chosen, defaults, cpus, arm_io, fbcon, pearl_ufs, buttons, pram] + products)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output')
    parser.add_argument('--dram-base', type=lambda v: int(v, 0), default=DRAM_BASE)
    parser.add_argument('--dram-size', type=lambda v: int(v, 0), default=DRAM_SIZE)
    parser.add_argument('--dump', action='store_true')
    args = parser.parse_args()
    root = build(args.dram_base, args.dram_size)
    blob = adt.serialize(root)
    with open(args.output, 'wb') as stream:
        stream.write(blob)
    print(f'pearl ADT: {len(blob)} bytes, dram {args.dram_base:#x}+{args.dram_size:#x}, '
          f'fb {FB:#x} {FB_W}x{FB_H}@{FB_STRIDE}, timebase {TIMEBASE}, '
          f'product {"yes" if product_props() else "no"}')
    if args.dump:
        adt.dump(adt.parse(blob)[0])


if __name__ == '__main__':
    main()
