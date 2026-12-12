#!/usr/bin/env python3
"""Observe Pearl's Bluetooth diagnostic or retained H4 worker without a second owner."""
import argparse
import errno
import importlib.util
import json
import os
from pathlib import Path
import re
import sys
import termios
import time
import tty

spec = importlib.util.spec_from_file_location(
    "pearl_md_watch", Path(__file__).with_name("pearl-md-watch.py"))
watch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(watch)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="/dev/ttyACM0")
    parser.add_argument("--seconds", type=float, default=150)
    parser.add_argument("--live", action="store_true", help="expect retained controller and factory address match")
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--report", type=Path, required=True)
    args = parser.parse_args()
    if not 0 < args.seconds <= 600:
        parser.error("seconds must be in 0..600")
    if args.log.resolve() == args.report.resolve():
        parser.error("log and report must differ")
    for path in (args.log, args.report):
        if path.exists():
            parser.error(f"output exists: {path}")
        path.parent.mkdir(parents=True, exist_ok=True)
    summary = {"passed": False, "samples": [], "seconds": args.seconds}
    fd = None
    saved = None
    try:
        until = time.monotonic() + 55
        while True:
            try:
                fd = os.open(args.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
                break
            except FileNotFoundError:
                if time.monotonic() >= until:
                    raise TimeoutError("Pearl CDC did not enumerate")
                time.sleep(0.2)
        saved = termios.tcgetattr(fd)
        tty.setraw(fd, termios.TCSANOW)
        with args.log.open("xb", buffering=0) as log:
            shell = watch.Shell(fd, log)
            shell.read(0.3)
            shell.command("echo bt-watch")
            start = time.monotonic()
            while time.monotonic() - start < args.seconds:
                reply = shell.command("bluetooth status", timeout=4)
                match = re.search(rb"bluetooth running=[^\r\n]*", reply)
                if not match:
                    raise RuntimeError("missing Bluetooth diagnostic interface")
                text = match[0].decode()
                row = dict(re.findall(r"(\w+)=(-?[0-9a-f]+)", text))
                for name in ("transport", "bridge"):
                    extra = re.search(rb"bluetooth " + name.encode() + rb" [^\r\n]*", reply)
                    if extra:
                        row[name] = dict(re.findall(r"(\w+)=(-?[0-9a-f]+)", extra[0].decode()))
                row["elapsed"] = round(time.monotonic() - start, 3)
                summary["samples"].append(row)
                print(text, flush=True)
                if args.live:
                    transport = row.get("transport", {})
                    bridge = row.get("bridge", {})
                    if row.get("live") == "1" and transport.get("error", "0") != "0":
                        raise RuntimeError("Bluetooth worker failed with parent retained")
                    if summary.get("retained_seen") and (row.get("live") != "1" or
                            transport.get("worker") != "1"):
                        raise RuntimeError("Bluetooth retained session stopped")
                    healthy = (row.get("live") == "1" and row.get("match") == "1" and
                            row.get("version") == "1" and row.get("error") == "0" and
                            transport.get("worker") == "1" and bridge.get("ready") == "1")
                    # Reset may briefly invalidate the match while its real
                    # set/readback transaction runs. Worker errors fail above;
                    # the final sample must nevertheless have a valid match.
                    summary["completed"] = healthy
                    if healthy:
                        summary["retained_seen"] = True
                if not args.live and row.get("restored") == "1":
                    if row.get("error") != "0" or row.get("version") != "1" or row.get("off") != "1":
                        raise RuntimeError("Bluetooth diagnostic failed despite confirmed cleanup")
                    summary["completed"] = True
                if row.get("running") == "0" and row.get("restored") == "0" and row.get("stage") != "0" and row.get("live") != "1":
                    raise RuntimeError("Bluetooth exited with uncertain cleanup")
                shell.read(min(5, max(0, args.seconds - (time.monotonic() - start))))
            summary["passed"] = bool(summary.get("completed"))
            if not summary["passed"]:
                summary["error"] = "Bluetooth did not finish"
    except (OSError, RuntimeError, TimeoutError, termios.error) as error:
        summary["error"] = str(error)
        print(error, file=sys.stderr)
    finally:
        if fd is not None:
            try:
                if saved is not None:
                    termios.tcsetattr(fd, termios.TCSANOW, saved)
            except termios.error as error:
                if error.args[0] not in (errno.EIO, errno.ENODEV):
                    raise
                summary["passed"] = False
                summary.setdefault("error", "CDC disconnected")
            finally:
                os.close(fd)
        args.report.write_text(json.dumps(summary, indent=2) + "\n")
    return 0 if summary["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
