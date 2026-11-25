#!/usr/bin/env python3
"""Bridge LLDB's local KDP UDP socket to a Pearl CDC debugger session."""

import argparse
import binascii
import runpy
import select
import socket
import struct
import sys
from pathlib import Path


KDP_PORT = 41139
KDP_MAX = 1200
FRAME_HEADER = 42
KDPF_HEADER = struct.Struct("<4sBBHI")
KDPF_MAGIC = b"KDPF"
HOST_MAC = bytes.fromhex("020000000001")
PEARL_MAC = bytes.fromhex("020000000002")
HOST_IP = socket.inet_aton("192.0.2.1")
PEARL_IP = socket.inet_aton("192.0.2.2")
DONE = b"KDP DONE\n"
BUSY = b"KDP BUSY\n"


def valid_kdp(packet):
    return 8 <= len(packet) <= KDP_MAX and int.from_bytes(packet[2:4], "little") == len(packet)


def ethernet_frame(packet, source_port):
    udp_length = 8 + len(packet)
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + udp_length, 0, 0, 64, 17,
                     0, HOST_IP, PEARL_IP)
    words = sum(struct.unpack("!10H", ip))
    checksum = (~((words & 0xffff) + (words >> 16))) & 0xffff
    ip = ip[:10] + struct.pack("!H", checksum) + ip[12:]
    return (PEARL_MAC + HOST_MAC + b"\x08\x00" + ip +
            struct.pack("!HHHH", source_port, KDP_PORT, udp_length, 0) + packet)


def reply_payload(frame, client_port):
    if not FRAME_HEADER + 8 <= len(frame) <= FRAME_HEADER + KDP_MAX:
        return None
    if frame[12:15] != b"\x08\x00\x45" or frame[23] != 17:
        return None
    if frame[26:34] != PEARL_IP + HOST_IP:
        return None
    ip_length = struct.unpack_from("!H", frame, 16)[0]
    source, destination, udp_length = struct.unpack_from("!HHH", frame, 34)
    if (ip_length, source, destination, udp_length) != (
            len(frame) - 14, KDP_PORT, client_port, len(frame) - 34):
        return None
    payload = frame[FRAME_HEADER:]
    return payload if valid_kdp(payload) else None


def serial_frame(frame):
    wire = KDPF_HEADER.pack(KDPF_MAGIC, 1, 0, len(frame), binascii.crc32(frame)) + frame
    # MTU3 CDC OUT completes a short packet. Padding is outside KDPF.
    return wire if len(wire) % 64 else wire + b"\0"


class SerialReplies:
    def __init__(self):
        self.data = bytearray()
        self.text = b""
        self.done = False
        self.busy = False

    def feed(self, chunk):
        self.data.extend(chunk)
        while self.data:
            offset = self.data.find(KDPF_MAGIC)
            if offset:
                discard = offset if offset > 0 else max(0, len(self.data) - 3)
                self.text = self.text + self.data[:discard]
                self.done |= DONE in self.text
                self.busy |= BUSY in self.text
                self.text = self.text[-max(len(DONE), len(BUSY)):]
                del self.data[:discard]
            if offset < 0 or len(self.data) < KDPF_HEADER.size:
                return
            _, version, flags, length, crc = KDPF_HEADER.unpack_from(self.data)
            if version != 1 or flags or not 0 < length <= FRAME_HEADER + KDP_MAX:
                del self.data[:len(KDPF_MAGIC)]
                self.text = b""
                continue
            end = KDPF_HEADER.size + length
            if len(self.data) < end:
                return
            frame = bytes(self.data[KDPF_HEADER.size:end])
            del self.data[:end]
            self.text = b""
            if binascii.crc32(frame) == crc:
                yield frame


def bridge(udp, shell):
    replies = SerialReplies()
    client = None
    while True:
        ready, _, _ = select.select([udp, shell.fd], [], [])
        if udp in ready:
            message, source = udp.recvfrom(KDP_MAX + 1)
            if valid_kdp(message) and client in (None, source):
                client = source
                shell._write_all(serial_frame(ethernet_frame(message, source[1])), timeout=2)
        if shell.fd in ready:
            chunk = shell._read_some(0)
            if not chunk:
                raise ConnectionError("Pearl CDC disconnected")
            for frame in replies.feed(chunk):
                if client:
                    payload = reply_payload(frame, client[1])
                    if payload is not None:
                        udp.sendto(payload, client)
            if replies.busy:
                raise RuntimeError("Pearl could not enter KDP. Retry when USB and the watchdog are idle.")
            if replies.done:
                return


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tty", required=True, help="Pearl's CDC-ACM device")
    parser.add_argument("--port", type=int, default=KDP_PORT, help="local UDP port")
    parser.add_argument("--listen", action="store_true", help="wait for a separate CDC DEBUGGER command")
    args = parser.parse_args()
    shell_type = runpy.run_path(str(Path(__file__).with_name("pearl-tty-shell.py")))["PearlShell"]
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.bind(("127.0.0.1", args.port))
        shell = shell_type(args.tty)
        try:
            shell.sync_prompt()
            if b"OK\n" not in shell.command("quiet", timeout=3):
                raise RuntimeError("Pearl CDC shell did not acknowledge quiet")
            if not args.listen:
                shell._send_line("kdp")
                shell._read_until(b"KDP READY\n", 4)
            else:
                print("Waiting for the CDC DEBUGGER command.", flush=True)
            print(f"LLDB command: kdp-remote 127.0.0.1:{udp.getsockname()[1]}", flush=True)
            bridge(udp, shell)
        finally:
            shell.close()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, RuntimeError) as error:
        sys.exit(str(error))
