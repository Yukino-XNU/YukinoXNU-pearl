#!/usr/bin/env python3
"""Drive `modem stopat/trace/start` over the Pearl CDC shell to bisect a wedge.

Never sends 'quiet': pearl_usb.c drops console records under quiet, which would
hide exactly the diagnostics being collected here.
"""
import argparse
import os
import re
import select
import sys
import termios
import time
import tty


def send(fd, command):
    raw = command.encode()
    padding = b"\r" if (len(raw) + 1) % 64 == 0 else b""
    remaining = memoryview(raw + padding + b"\n")
    deadline = time.monotonic() + 2.0
    while remaining:
        _, writable, _ = select.select([], [fd], [], max(0, deadline - time.monotonic()))
        if not writable or time.monotonic() >= deadline:
            raise TimeoutError(f"CDC write timed out sending {command!r}")
        try:
            remaining = remaining[os.write(fd, remaining):]
        except BlockingIOError:
            continue


def read_for(fd, seconds, log, pattern=None):
    deadline = time.monotonic() + seconds
    pending = b""
    while (left := deadline - time.monotonic()) > 0:
        ready, _, _ = select.select([fd], [], [], left)
        if not ready:
            break
        try:
            chunk = os.read(fd, 16384)
        except BlockingIOError:
            continue
        if not chunk:
            raise OSError("CDC disconnected")
        if log:
            log.write(chunk)
        if pattern is None:
            continue
        lines = (pending + chunk).split(b"\n")
        pending = lines.pop()
        for line in lines:
            match = pattern.search(line.decode("utf-8", "replace").rstrip())
            if match:
                return match
    return None


def ask(fd, command, log, pattern, timeout=2.0):
    if log:
        log.write(f"\n>>> {command}\n".encode())
    send(fd, command)
    return read_for(fd, timeout, log, pattern)


TRACE = re.compile(
    r"modem trace stage=(\d+) sub=\d+ at=\d+ms done=(\d+) err=(-?\d+) state=\d+ stopat=(\d+)$"
)


def run(fd, stopat, wait, log):
    tty.setraw(fd, termios.TCSANOW)
    read_for(fd, 0.25, log)
    reply = ask(fd, f"modem stopat {stopat}", log, re.compile(r"stopat=(\d+) running=\d+$"))
    if not reply or int(reply[1]) != stopat:
        raise TimeoutError(f"no acknowledgement for stopat {stopat}")
    print("stopat ->", reply[0], flush=True)

    reply = ask(fd, "modem start", log, re.compile(r"(?:OK started|ERR -?\d+)$"))
    if not reply:
        raise TimeoutError("no acknowledgement for modem start")
    print("start  ->", reply[0], flush=True)
    if reply[0] != "OK started":
        return 1

    deadline = time.monotonic() + wait
    last = None
    while (left := deadline - time.monotonic()) > 0:
        reply = ask(fd, "modem trace", log, TRACE, min(left, 1.0))
        if reply and int(reply[4]) == stopat:
            if last is None or reply[0] != last[0]:
                print(reply[0], flush=True)
            last = reply
            if reply[2] == "1":
                return 0 if int(reply[1]) == stopat and reply[3] == "-99" else 1
        time.sleep(0.15)
    print("No terminal trace before timeout", file=sys.stderr)
    return 2


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyACM0")
    ap.add_argument("--stopat", type=int, required=True)
    ap.add_argument("--wait", type=float, default=12.0)
    ap.add_argument("--log", help="append the raw CDC transcript to this file")
    args = ap.parse_args()

    if not 1 <= args.stopat <= 40 or args.wait <= 0:
        ap.error("stopat must be 1–40 and wait must be positive")
    log = None
    try:
        if args.log:
            log = open(args.log, "ab", buffering=0)
        fd = os.open(args.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            return run(fd, args.stopat, args.wait, log)
        finally:
            os.close(fd)
    except (OSError, termios.error) as err:
        print(f"CDC: {err}", file=sys.stderr)
        return 2
    finally:
        if log:
            log.close()


if __name__ == "__main__":
    sys.exit(main())
