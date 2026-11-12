#!/usr/bin/env python3
"""Generate the bounded G610 arithmetic probe from frozen Mesa v10 inputs."""
import argparse
import hashlib
import importlib
import json
from pathlib import Path
import struct
import sys
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
REFERENCE = ROOT / "out/pearl/gpu-reference/mesa-v10-875160e"
CODE, DESC, DATA, FENCE = 0x10010000, 0x10014000, 0x10018000, 0x10004000
OPERANDS = [(0x13, 0x17), (0xfffffff0, 0x31), (0x12345678, 0x10203040)]
ASSEMBLY = ["MOV.i32 r0, u0", "MOV.i32 r1, u1", "MOV.i32 r2, u2",
            "IADD.u32 r2, r2, u3", "STORE.i32.slot0.end @r2, r0, offset:0"]
GRID_ASSEMBLY = ["MOV.i32 r0, u0", "MOV.i32 r1, u1", "MOV.i32 r4, r60",
                 "IADD.u32 r2, r4, u2", "IADD.u32 r5, r4, r4",
                 "IADD.u32 r5, r5, r5", "IADD.u32 r0, r0, r5",
                 "STORE.i32.slot0.end @r2, r0, offset:0"]
GRID_CASES = [(1, 32, 0x13), (32, 4, 0xfffffff0), (64, 4, 0x12345678)]


def generate(reference):
    manifest = json.loads((reference / "sources.json").read_text())
    if manifest["commit"] != "875160ed32cc5bc32777fa04870a0a57ed38c987":
        raise ValueError("unexpected Mesa revision")
    for name, digest in manifest["files"].items():
        if hashlib.sha256((reference / Path(name).name).read_bytes()).hexdigest() != digest:
            raise ValueError("modified Mesa input: " + name)
    xml = ET.parse(reference / "v10.xml").getroot()
    assert xml.get("arch") == "10"
    enums = {e.get("name"): {v.get("name"): int(v.get("value"), 0)
                            for v in e.findall("value")} for e in xml.findall("enum")}
    structs = {s.get("name"): s for s in xml.findall("struct")}

    def pack(name, values):
        s = structs[name]; bits = 0
        assert set(values) <= {f.get("name") for f in s.findall("field")}
        for f in s.findall("field"):
            value = values.get(f.get("name"), f.get("default", "0"))
            if isinstance(value, str):
                value = enums.get(f.get("type"), {}).get(value, value)
                if isinstance(value, str):
                    value = {"true": 1, "false": 0}.get(value, value)
                    if isinstance(value, str):
                        value = int(value, 0)
            mod = f.get("modifier", "")
            if mod == "minus(1)": value -= 1
            elif mod == "log2":
                assert value > 0 and not value & (value - 1)
                value = value.bit_length() - 1
            else: assert not mod, mod
            start = f.get("start").split(":")
            shift = int(start[0]) if len(start) == 1 else int(start[0]) * 32 + int(start[1])
            assert 0 <= value < 1 << int(f.get("size")), (name, f.get("name"), value)
            bits |= value << shift
        return bits.to_bytes(int(s.get("size", "1")) * 4, "little")

    sys.path.insert(0, str(reference.resolve()))
    assembler = importlib.import_module("asm")
    shader = b"".join(struct.pack("<Q", assembler.parse_asm(line)) for line in ASSEMBLY)
    grid_shader = b"".join(struct.pack("<Q", assembler.parse_asm(line)) for line in GRID_ASSEMBLY)
    spd = pack("Shader Program", {"Stage": "Compute", "Register allocation": "32 Per Thread", "Binary": CODE})
    grid_spd = pack("Shader Program", {"Stage": "Compute", "Register allocation": "32 Per Thread",
                                     "Binary": CODE+256, "Preload": 1 << 12})
    tsd = pack("Local Storage", {"WLS Instances": 0x80000000})

    def instruction(name, **fields):
        return int.from_bytes(pack("CS " + name, {k.replace("_", " "): v for k, v in fields.items()}), "little")

    def move64(reg, value):
        if value < 1 << 48:
            return [instruction("MOVE48", Destination=reg, Immediate=value)]
        return [instruction("MOVE32", Destination=reg, Immediate=value & 0xffffffff),
                instruction("MOVE32", Destination=reg+1, Immediate=value >> 32)]

    def stream(i, grid=False):
        cs = [instruction("SET_SB_ENTRY", Endpoint_entry=0, Other_entry=1),
              instruction("REQ_RESOURCE", Compute=1),
              instruction("MOVE32", Destination=40, Immediate=0),
              instruction("FLUSH_CACHE2", **{"L2_flush_mode": "Clean and invalidate",
                          "LSC_flush_mode": "Clean and invalidate", "Other_flush_mode": "Invalidate",
                          "Latest_Flush_ID": 40, "Signal_slot": 1}),
              instruction("WAIT", Wait_mask=2)]
        # FAU count is in 64-bit words: two words contain pointer + two u32 operands.
        fau = DESC + (512 if grid else 256) + i*64
        for reg, value in [(0, 0), (8, (2 << 56) | fau),
                           (16, DESC+(128 if grid else 0)), (24, DESC+64)]:
            cs += move64(reg, value)
        wg = int.from_bytes(pack("Compute size workgroup", {
            "Workgroup size X": GRID_CASES[i][0] if grid else 1,
            "Workgroup size Y": 1, "Workgroup size Z": 1}), "little")
        for reg, value in [(32, 0), (33, wg), (34, 0), (35, 0), (36, 0),
                           (37, GRID_CASES[i][1] if grid else 1), (38, 1), (39, 1)]:
            cs.append(instruction("MOVE32", Destination=reg, Immediate=value))
        cs += [instruction("RUN_COMPUTE", Task_increment=1, Task_axis="X"),
               instruction("WAIT", Wait_mask=1),
               instruction("FLUSH_CACHE2", **{"L2_flush_mode": "Clean", "LSC_flush_mode": "Clean",
                           "Latest_Flush_ID": 40, "Signal_slot": 1}),
               instruction("WAIT", Wait_mask=2), instruction("REQ_RESOURCE")]
        cs += move64(40, FENCE)
        cs += [instruction("MOVE32", Destination=42, Immediate=(0x47524931 if grid else 0x53484401)+i),
               instruction("SYNC_SET32", Address=40, Data=42, Error_propagate=1, Signal_slot=1),
               instruction("WAIT", Wait_mask=2)]
        return cs
    streams = [stream(i) for i in range(3)]
    grids = [stream(i, True) for i in range(3)]
    assert len({len(s) for s in streams}) == 1
    lines = ["/* Generated by build/prepare-pearl-compute.py from pinned Mesa v10. */", "#pragma once"]
    for name, blob in [("shader", shader), ("spd", spd), ("tsd", tsd),
                       ("grid_shader", grid_shader), ("grid_spd", grid_spd)]:
        lines += ["static const unsigned char pearl_compute_" + name + "[]={",
                  "    " + ",".join(f"0x{b:02x}" for b in blob) + ",", "};"]
    lines += ["static const unsigned pearl_compute_operands[3][2]={" +
              ",".join("{0x%xU,0x%xU}" % v for v in OPERANDS) + "};",
              f"static const unsigned long long pearl_compute_cs[3][{len(streams[0])}]={{"]
    lines += ["    {" + ",".join(f"0x{v:016x}ULL" for v in cs) + "}," for cs in streams]
    lines += ["};", "#define PEARL_COMPUTE_CS_BYTES ((unsigned)sizeof(pearl_compute_cs[0]))"]
    lines += ["static const unsigned pearl_grid_cases[3][3]={" +
              ",".join("{%uU,%uU,0x%xU}" % c for c in GRID_CASES) + "};",
              f"static const unsigned long long pearl_grid_cs[3][{len(grids[0])}]={{"]
    lines += ["    {" + ",".join(f"0x{v:016x}ULL" for v in cs) + "}," for cs in grids]
    lines += ["};"]
    report = {"mesa_commit": manifest["commit"], "assembly": ASSEMBLY, "shader_hex": shader.hex(),
              "spd_hex": spd.hex(), "tsd_hex": tsd.hex(), "cs_bytes": len(streams[0])*8,
              "operands": OPERANDS, "grid_assembly": GRID_ASSEMBLY, "grid_cases": GRID_CASES,
              "grid_shader_hex": grid_shader.hex(), "source_hashes": manifest["files"], "hardware_verified": False}
    return "\n".join(lines) + "\n", report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, default=REFERENCE)
    parser.add_argument("--output", type=Path, default=ROOT / "application/include/lk/pearl_compute.h")
    parser.add_argument("--report", type=Path, default=ROOT / "out/pearl/gpu-reference/pearl-compute.json")
    args = parser.parse_args()
    header, report = generate(args.reference)
    args.output.parent.mkdir(parents=True, exist_ok=True); args.output.write_text(header)
    args.report.parent.mkdir(parents=True, exist_ok=True); args.report.write_text(json.dumps(report, indent=2)+"\n")
    print("Mesa v10 shader bytes", len(bytes.fromhex(report["shader_hex"])), "CS bytes", report["cs_bytes"])
