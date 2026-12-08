#!/usr/bin/env python3
"""Check the Pearl CDC framing and the kernel's receive length checks."""

import os
import runpy
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_pearl_usb import DRIVER, ROOT, function


HOST = runpy.run_path(str(ROOT / "build/pearl-kdp.py"))


def packet(body=b""):
    return struct.pack("<BBHI", 0, 1, 8 + len(body), 0) + body


class PearlKdpTests(unittest.TestCase):
    def test_lk_preserves_composite_usb_in_the_kdp_boot_profile(self):
        source = r"""
#include <assert.h>
#include <string.h>
#include <lk/pearl_options.h>
#include <lk/xnu.h>
#include <lk/xnu_abi.h>
int main(void) {
    struct lk_xnu_boot_args args={0};
    struct lk_xnu_boot boot={.args=(lk_uptr)&args};
    strcpy(args.command_line,"-v debug=0x9 yukino-usb=2");
    assert(!lk_xnu_patch_options(&boot,LK_PEARL_USB_DEBUG));
    assert(!strcmp(args.command_line,"-v debug=0x88 yukino-usb=2 -usb-both"));
    strcpy(args.command_line,"-v debug=0x88 yukino-usb=2 -usb-both");
    assert(!lk_xnu_patch_options(&boot,LK_PEARL_USB_DEBUG));
    assert(!strcmp(args.command_line,"-v debug=0x88 yukino-usb=2 -usb-both"));
    const char tail[]=" -v debug=0x9 yukino-usb=2 yukino-watchdog-test=1";
    memset(args.command_line, 'x', 593 - strlen(tail));
    strcpy(args.command_line + 593 - strlen(tail),tail);
    assert(!lk_xnu_patch_options(&boot,LK_PEARL_USB_DEBUG));
    assert(strlen(args.command_line)==604);
    assert(strstr(args.command_line," yukino-watchdog-test=1 "));
    assert(strstr(args.command_line,"-v debug=0x88 yukino-usb=2 -usb-both"));
    assert(!strstr(args.command_line,"debug=0x9"));
    assert(!lk_xnu_patch_options(&boot,LK_PEARL_USB_APPLE));
    assert(strlen(args.command_line)==604);
    assert(strstr(args.command_line," yukino-watchdog-test=1 "));
    assert(strstr(args.command_line,"-v debug=0x8 yukino-usb=2 -usb-apple"));
    assert(!strstr(args.command_line,"-usb-both")&&!strstr(args.command_line,"kdp_match_name="));
}
"""
        with tempfile.TemporaryDirectory() as temp:
            code, executable = Path(temp) / "args.c", Path(temp) / "args"
            code.write_text(source)
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-ffunction-sections",
                            "-Wl,--gc-sections", "-I", str(ROOT / "application/include"),
                            str(code), str(ROOT / "application/xnu/boot_args.c"),
                            "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=5)

    def test_serial_round_trip_resynchronizes_after_corruption(self):
        frame = HOST["ethernet_frame"](packet(b"KDP DONE\n"), 50000)
        encoded = HOST["serial_frame"](frame)
        self.assertNotEqual(len(encoded) % 64, 0)
        bad = bytearray(encoded)
        bad[14] ^= 1
        oversized = struct.pack("<4sBBHI", b"KDPF", 1, 0, 1400, 0)
        stream = b"PEARL> " + bad + oversized + bytes(1400) + encoded
        decoder = HOST["SerialReplies"]()
        self.assertEqual([frame], [value for byte in stream for value in decoder.feed(bytes((byte,)))])
        self.assertFalse(decoder.done)
        self.assertEqual([], list(decoder.feed(b"KDP DONE\nPEARL> ")))
        self.assertTrue(decoder.done)
        decoder = HOST["SerialReplies"]()
        self.assertEqual([], list(decoder.feed(b"PEARL> KDP BU")))
        self.assertEqual([], list(decoder.feed(b"SY\nPEARL> ")))
        self.assertTrue(decoder.busy)
        self.assertFalse(decoder.done)

    def test_reply_routes_only_to_the_connected_client(self):
        payload = packet()
        frame = bytearray(HOST["ethernet_frame"](payload, 50000))
        frame[26:34] = HOST["PEARL_IP"] + HOST["HOST_IP"]
        struct.pack_into("!HH", frame, 34, HOST["KDP_PORT"], 50000)
        self.assertEqual(HOST["reply_payload"](frame, 50000), payload)
        self.assertIsNone(HOST["reply_payload"](frame, 50001))
        frame[39] += 1
        self.assertIsNone(HOST["reply_payload"](frame, 50000))

    def test_kernel_rejects_inconsistent_nested_lengths(self):
        frame = HOST["ethernet_frame"](packet(), 50000)
        driver = DRIVER.read_text()
        checks = function(driver, "pearl_kdp_valid_frame") + "\n" + function(driver, "pearl_kdp_receive_byte")
        serialized = HOST["serial_frame"](frame)
        wire = ",".join(map(str, serialized))
        source = """#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <zlib.h>
typedef uint64_t kdp_hdr_t;
#define PEARL_KDP_FRAME_HEADER 42U
#define PEARL_KDP_FRAME_MAX 1242U
#define KDP_REMOTE_PORT 41139U
#define PEARL_KDPF_HEADER 12U
static const uint8_t pearl_kdpf_magic[] = {'K', 'D', 'P', 'F'};
static unsigned pearl_kdp_rx_used, pearl_kdp_rx_length;
static uint8_t pearl_kdp_rx[PEARL_KDPF_HEADER + PEARL_KDP_FRAME_MAX];
""" + checks + """
int main(void) {
    uint8_t frame[] = {""" + ",".join(map(str, frame)) + """};
    assert(pearl_kdp_valid_frame(frame, sizeof(frame)));
    assert(!pearl_kdp_valid_frame(frame, sizeof(frame) - 1));
    unsigned controls[] = { 13, 14, 17, 21, 23, 37, 39, 44 };
    for (unsigned i = 0; i < sizeof(controls)/sizeof(*controls); ++i) {
        frame[controls[i]] ^= 1;
        assert(!pearl_kdp_valid_frame(frame, sizeof(frame)));
        frame[controls[i]] ^= 1;
    }
    uint8_t wire[] = {""" + wire + """};
    wire[8] ^= 1;
    for (unsigned i = 0; i < sizeof(wire); ++i)
        assert(!pearl_kdp_receive_byte(wire[i]));
    wire[8] ^= 1;
    for (unsigned i = 0; i + 1 < sizeof(wire); ++i)
        assert(!pearl_kdp_receive_byte(wire[i]));
    assert(pearl_kdp_receive_byte(wire[sizeof(wire) - 1]) == sizeof(frame));
}
"""
        with tempfile.TemporaryDirectory() as temp:
            code, executable = Path(temp) / "frame.c", Path(temp) / "frame"
            code.write_text(source)
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                            "-Werror", str(code), "-lz", "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
