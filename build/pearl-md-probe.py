#!/usr/bin/env python3
"""Trigger the Pearl MT6895 modem owner thread and capture the full live console.

Never sends 'quiet': that command makes pearl_usb.c drop console records
without streaming them, which hides exactly the YukinoXNU: MODEM lines this
probe exists to collect.
"""
import argparse, os, select, sys, termios, time, tty

def send_line(fd, text):
    raw = text.encode()
    pad = 0
    while (len(raw) + pad + 1) % 64 == 0:
        pad += 1
    os.write(fd, raw + b"\r" * pad + b"\n")

def pump(fd, seconds, sink):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        ready, _, _ = select.select([fd], [], [], 0.2)
        if ready:
            try:
                chunk = os.read(fd, 16384)
            except OSError:
                return False
            if not chunk:
                return False
            sink.extend(chunk)
    return True

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--seconds", type=float, default=55.0)
    ap.add_argument("--output", default="out/pearl/modem-probe.log")
    ap.add_argument("--command", default="modem start")
    args = ap.parse_args()

    fd = os.open(args.port, os.O_RDWR | os.O_NOCTTY | os.O_SYNC)
    tty.setraw(fd, termios.TCSANOW)
    sink = bytearray()
    pump(fd, 0.5, sink)
    send_line(fd, args.command)
    alive = pump(fd, args.seconds, sink)
    os.close(fd)

    text = sink.decode("utf-8", "replace")
    with open(args.output, "w") as stream:
        stream.write(text)
    print(f"stream alive at end: {alive}; captured {len(sink)} bytes -> {args.output}")
    for line in text.splitlines():
        if "MODEM" in line or "DPMAIF" in line:
            print(line[:220])
    return 0

if __name__ == "__main__":
    sys.exit(main())
