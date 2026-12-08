#!/usr/bin/env python3
"""Capture Pearl modem diagnostics and serial AT responses over a bounded soak.

Keeps console output enabled and waits for the shell prompt after each command,
including the response printed after AT rc. Stops on the first AT failure so
the transport snapshots bracket that failure instead of flooding more requests.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import select
import sys
import termios
import time
import tty

_spec = importlib.util.spec_from_file_location("pearl_md_bisect", Path(__file__).with_name("pearl-md-bisect.py"))
_bisect = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_bisect)
send = _bisect.send


class Shell:
    def __init__(self, fd, log):
        self.fd = fd
        self.log = log

    def read(self, seconds, until=None):
        deadline = time.monotonic() + seconds
        reply = bytearray()
        while (left := deadline - time.monotonic()) > 0:
            ready, _, _ = select.select([self.fd], [], [], left)
            if not ready:
                break
            try:
                chunk = os.read(self.fd, 16384)
            except BlockingIOError:
                continue
            if not chunk:
                raise OSError("CDC disconnected")
            self.log.write(chunk)
            reply.extend(chunk)
            if until and until.search(reply):
                return bytes(reply)
        if until:
            raise TimeoutError("CDC command did not complete")
        return bytes(reply)

    def command(self, command, timeout=3):
        self.log.write(f"\n>>> {time.monotonic():.3f} {command}\n".encode())
        send(self.fd, command)
        return self.read(timeout, re.compile(rb"PEARL> "))

    def snapshot(self):
        status = self.command("modem status")
        match = re.search(rb"modem cfg=.*?state=(\d+) [^\r\n]*", status)
        if not match:
            raise RuntimeError("missing modem status")
        diag = self.command("modem diag")
        if b"modem diag end" not in diag:
            raise RuntimeError("image does not implement modem diag")
        print(match[0].decode(errors="replace"), flush=True)
        for line in diag.decode(errors="replace").splitlines():
            at = line.find("modem ")
            if at >= 0:
                print(line[at:], flush=True)
        return int(match[1])


def run(args, summary):
    fd = os.open(args.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    saved = termios.tcgetattr(fd)
    try:
        tty.setraw(fd, termios.TCSANOW)
        with args.log.open("ab", buffering=0) as log:
            shell = Shell(fd, log)
            shell.read(0.3)
            # Finish any old line and consume its prompt before the first query.
            shell.command("echo md-watch")
            if args.start:
                reply = shell.command("modem start")
                if b"OK started" not in reply:
                    raise RuntimeError("modem start refused")
                for _ in range(40):
                    state = shell.snapshot()
                    if state == 4:
                        break
                    if state == 5:
                        raise RuntimeError("modem entered exception")
                    shell.read(1)
                else:
                    raise TimeoutError("modem did not reach READY")
                shell.read(8)  # leave the READY self-test time to finish

            start = time.monotonic()
            index = 0
            while True:
                due = start + index * args.interval
                if (left := due - time.monotonic()) > 0:
                    shell.read(left)
                print(f"sample {index} elapsed={time.monotonic() - start:.1f}s", flush=True)
                if shell.snapshot() != 4:
                    raise RuntimeError("modem is not READY")
                reply = shell.command("modem at " + args.at_command, timeout=11)
                match = re.search(rb"AT rc=(-?\d+)", reply)
                result = int(match[1]) if match else None
                summary["samples"].append({"elapsed": round(time.monotonic() - start, 3), "rc": result})
                print("AT rc=", result, flush=True)
                shell.snapshot()
                if result != 0:
                    raise RuntimeError(f"AT failed: rc={result}")
                if time.monotonic() - start >= args.duration:
                    break
                index += 1
            summary["passed"] = True
    finally:
        try:
            termios.tcsetattr(fd, termios.TCSANOW, saved)
        finally:
            os.close(fd)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="/dev/ttyACM0")
    parser.add_argument("--start", action="store_true", help="trigger the manually configured owner")
    parser.add_argument("--duration", type=float, default=300)
    parser.add_argument("--interval", type=float, default=15)
    parser.add_argument("--at-command", default="AT", help="one AT command per sample (default: AT)")
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--report", type=Path, required=True)
    args = parser.parse_args()
    if args.duration < 0 or args.interval <= 0:
        parser.error("duration must be nonnegative and interval positive")
    if not args.at_command.startswith("AT") or any(c in args.at_command for c in "\r\n"):
        parser.error("at-command must be one AT line")
    if args.log.resolve() == args.report.resolve():
        parser.error("log and report need different paths")
    for path in (args.log, args.report):
        if path.exists():
            parser.error(f"output already exists: {path}")
        path.parent.mkdir(parents=True, exist_ok=True)
    summary = {"passed": False, "samples": [], "duration": args.duration,
               "interval": args.interval, "at_command": args.at_command}
    try:
        run(args, summary)
    except (OSError, RuntimeError, TimeoutError, termios.error) as error:
        summary["error"] = str(error)
        print(error, file=sys.stderr)
    finally:
        args.report.write_text(json.dumps(summary, indent=2) + "\n")
    return 0 if summary["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
