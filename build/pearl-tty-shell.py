#!/usr/bin/env python3
"""Talk to the Pearl CDC-ACM shell over /dev/ttyACM0.

The device side is pearl_usb.c: a line shell on the CDC data endpoint with
HELP/ECHO/CAT/PUT/PUTBATCH/MKDIR/RM/CHMOD/SYNC.  PUT is binary: the host sends

    put <remote-path> <size> <octal-mode>\n

waits for READY, writes exactly <size> bytes, then waits for OK.

PUTBATCH transfers a whole tree in one command: after "putbatch" the host
sends "F <mode> <size> <path>" (followed by the exact payload), "D <mode>
<path>", or "L <path>" (followed by the target line), then "END".  The device
answers "OK <files> <dirs> <links> <errors>".  "quiet" stops the console log
stream so the shell responses stay readable during the transfer.
"""
import argparse
import os
import select
import stat
import sys
import termios
import time
import tty
from pathlib import Path

PROMPT = b"PEARL> "
DEFAULT_PORT = "/dev/ttyACM0"


class PearlShell:
    def __init__(self, port: str, timeout: float = 15.0):
        self.port = port
        self.timeout = timeout
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_SYNC)
        tty.setraw(self.fd, termios.TCSANOW)
        self.buffer = bytearray()

    def close(self):
        os.close(self.fd)

    def _read_some(self, timeout: float):
        ready, _, _ = select.select([self.fd], [], [], timeout)
        if not ready:
            return b""
        return os.read(self.fd, 4096)

    def _read_until(self, marker: bytes, timeout: float):
        deadline = time.monotonic() + timeout
        while marker not in self.buffer:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError(f"waiting for {marker!r}; got {bytes(self.buffer)[-400:]!r}")
            chunk = self._read_some(min(left, 0.5))
            if chunk:
                self.buffer.extend(chunk)
        at = self.buffer.index(marker) + len(marker)
        result = bytes(self.buffer[:at])
        del self.buffer[:at]
        return result

    def _send_line(self, text: str):
        """Send a command line whose wire length is not a multiple of 64.

        The device QMU only completes an RX GPD on a short packet; a full
        packet leaves the line stuck until the next byte.  CR is ignored by
        the device's line parser, so pad the line before the newline.
        """
        raw = text.encode("utf-8")
        pad = 0
        while (len(raw) + pad + 1) % 64 == 0:
            pad += 1
        self._write_all(raw + b"\r" * pad + b"\n")

    def _write_all(self, data: bytes, timeout: float = 30.0,
                   chunk: int = 4096):
        view = memoryview(data)
        while view:
            _, writable, _ = select.select([], [self.fd], [], timeout)
            if not writable:
                raise TimeoutError(
                    f"tty write stalled, {len(view)} bytes left; "
                    f"device said {bytes(self.buffer)[-300:]!r}")
            written = os.write(self.fd, view[:chunk])
            view = view[written:]

    def sync_prompt(self, timeout: float = None):
        """Send a newline, then drain the initial prompt/log burst."""
        self.buffer.clear()
        self._write_all(b"\n")
        end = time.monotonic() + (timeout or 0.5)
        while time.monotonic() < end:
            self.buffer.extend(self._read_some(0.1))
        return bytes(self.buffer)

    def command(self, line: str, timeout: float = None):
        """Send one line and read until the output goes idle.

        The device can have several prompt copies in flight (DTR reprint,
        empty-line prompt); waiting for the first prompt races with them.
        A short idle window after the command captures the actual response.
        """
        self.buffer.clear()
        self._send_line(line)
        deadline = time.monotonic() + (timeout or 5.0)
        out = bytearray()
        last = time.monotonic()
        while time.monotonic() < deadline:
            chunk = self._read_some(0.2)
            if chunk:
                out.extend(chunk)
                last = time.monotonic()
            elif out and time.monotonic() - last >= 0.35:
                break
        return bytes(out)

    def put(self, local: Path, remote: str, mode: int, timeout: float = None):
        data = local.read_bytes()
        self._send_line(f"put {remote} {len(data)} {mode:04o}")
        self._read_until(b"READY", timeout or self.timeout)
        self._write_all(data, chunk=4095)
        self._write_all(b"\x00")
        result = self._read_until(b"OK", timeout or self.timeout)
        self._read_until(PROMPT, timeout or self.timeout)
        return result

    def _drain(self):
        while True:
            chunk = self._read_some(0)
            if not chunk:
                return
            self.buffer.extend(chunk)

    def _wait_line(self, prefix: bytes, timeout: float):
        """Wait for a line starting with prefix, collecting earlier lines."""
        deadline = time.monotonic() + timeout
        collected = bytearray()
        while time.monotonic() < deadline:
            while b"\n" in self.buffer:
                line, _, rest = bytes(self.buffer).partition(b"\n")
                del self.buffer[:len(line) + 1]
                if line.startswith(prefix):
                    return line, bytes(collected)
                collected.extend(line + b"\n")
            chunk = self._read_some(0.2)
            if chunk:
                self.buffer.extend(chunk)
        raise TimeoutError(
            f"waiting for line {prefix!r}; got {bytes(collected)[-400:]!r} "
            f"and {bytes(self.buffer)[-400:]!r}")

    def _wait_ack(self, seq: int, timeout: float):
        want = f"A {seq}".encode("ascii")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            while b"\n" in self.buffer:
                line, _, rest = bytes(self.buffer).partition(b"\n")
                del self.buffer[:len(line) + 1]
                text = line.decode("utf-8", "replace").strip()
                if line == want:
                    return
                if text.startswith("ERR"):
                    print("device:", text, flush=True)
                    if text == "ERR timeout":
                        raise TimeoutError("device aborted batch after RX idle timeout")
                elif text and text not in ("BATCH", "PEARL>"):
                    print("device:", text, flush=True)
            chunk = self._read_some(0.2)
            if chunk:
                self.buffer.extend(chunk)
        raise TimeoutError(
            f"waiting for {want!r}; got {bytes(self.buffer)[-400:]!r}")

    def put_tree(self, local_dir: Path, remote_dir: str, timeout: float = None,
                 skip_links: bool = False, verbose: bool = False):
        """Batch-upload a tree with quiet + putbatch (per-entry ACK)."""
        remote_base = remote_dir.rstrip("/")
        entries = []
        for path in local_dir.rglob("*"):
            st = path.lstat()
            rel = path.relative_to(local_dir).as_posix()
            remote = remote_base + "/" + rel
            depth = rel.count("/")
            if stat.S_ISLNK(st.st_mode):
                if skip_links:
                    continue
                entries.append((depth, 1, rel, "link", path, remote, st))
            elif stat.S_ISDIR(st.st_mode):
                entries.append((depth, 0, rel, "dir", path, remote, st))
            elif stat.S_ISREG(st.st_mode):
                entries.append((depth, 2, rel, "file", path, remote, st))
        entries.sort(key=lambda entry: entry[:3])

        total_bytes = sum(e[6].st_size for e in entries if e[3] == "file")
        total_files = sum(1 for e in entries if e[3] == "file")
        done_bytes = 0
        done_files = 0
        started = time.monotonic()
        last_report = started

        self.command("quiet", timeout=5)
        self._send_line("putbatch")
        self._wait_line(b"BATCH", 10)

        errors = []
        seq = 0
        ack_timeout = timeout or 30.0
        for _, _, rel, kind, path, remote, st in entries:
            if verbose:
                print(f"sending {kind} {remote}", flush=True)
            try:
                if kind == "dir":
                    self._send_line(f"D 0755 {remote}")
                elif kind == "link":
                    target = os.readlink(path)
                    self._send_line(f"L {remote}")
                    self._send_line(target)
                else:
                    data = path.read_bytes()
                    mode = stat.S_IMODE(st.st_mode)
                    self._send_line(f"F {mode:04o} {len(data)} {remote}")
                    self._write_all(data, chunk=4095)
                    self._write_all(b"\x00\n")
                    done_bytes += len(data)
                    done_files += 1
                seq += 1
                self._wait_ack(seq, ack_timeout)
            except Exception as error:
                raise RuntimeError(
                    f"batch stalled at entry {seq} ({kind} {remote}): {error}") from error
            now = time.monotonic()
            if now - last_report >= 2.0:
                rate = done_bytes / max(now - started, 1e-6) / 1024
                print(
                    f"[{done_files}/{total_files} files, {seq}/{len(entries)} entries] "
                    f"{done_bytes}/{total_bytes} bytes "
                    f"({100.0 * done_bytes / max(total_bytes, 1):.1f}%) "
                    f"{rate:.0f} KiB/s",
                    flush=True,
                )
                last_report = now

        self._send_line("END")
        line, extra = self._wait_line(b"OK ", timeout or 300)
        for raw in extra.splitlines():
            text = raw.decode("utf-8", "replace").strip()
            if text and not text.startswith("BATCH") and not text.startswith("PEARL"):
                errors.append(text)
                print("device:", text, flush=True)
        fields = line.split()
        files = int(fields[1]) if len(fields) > 1 else 0
        dirs = int(fields[2]) if len(fields) > 2 else 0
        links = int(fields[3]) if len(fields) > 3 else 0
        err_count = int(fields[4]) if len(fields) > 4 else 0
        elapsed = max(time.monotonic() - started, 1e-6)
        print(
            f"batch done: files={files} dirs={dirs} links={links} "
            f"errors={err_count} bytes={done_bytes} in {elapsed:.1f}s "
            f"({done_bytes / elapsed / 1024:.0f} KiB/s)",
            flush=True,
        )
        return files, dirs, links, err_count, errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default=DEFAULT_PORT)
    parser.add_argument("--timeout", type=float, default=15.0)
    parser.add_argument("--trace", action="store_true")
    sub = parser.add_subparsers(dest="command", required=True)

    sub.add_parser("sync")
    p = sub.add_parser("cmd")
    p.add_argument("line", nargs=argparse.REMAINDER)

    p = sub.add_parser("cat")
    p.add_argument("path")

    p = sub.add_parser("put")
    p.add_argument("local", type=Path)
    p.add_argument("remote")
    p.add_argument("mode", nargs="?", default="0644")

    p = sub.add_parser("put-tree")
    p.add_argument("local", type=Path)
    p.add_argument("remote")
    p.add_argument("--no-links", action="store_true")
    p.add_argument("--verbose", action="store_true")

    args = parser.parse_args()
    shell = PearlShell(args.port, args.timeout)
    try:
        shell.sync_prompt()
        if args.trace:
            shell.command("trace on", timeout=5)
        if args.command == "sync":
            print("PEARL shell ready")
        elif args.command == "cmd":
            line = " ".join(args.line)
            out = shell.command(line)
            sys.stdout.buffer.write(out)
            sys.stdout.buffer.flush()
        elif args.command == "cat":
            out = shell.command("cat " + args.path)
            sys.stdout.buffer.write(out)
            sys.stdout.buffer.flush()
        elif args.command == "put":
            mode = int(args.mode, 8)
            shell.put(args.local, args.remote, mode)
            print(f"uploaded {args.local} -> {args.remote} mode {mode:04o}")
        elif args.command == "put-tree":
            files, dirs, links, err_count, errors = shell.put_tree(
                args.local, args.remote, 60.0,
                skip_links=args.no_links, verbose=args.verbose)
            print(
                f"uploaded {files} files, {dirs} dirs, {links} links "
                f"to {args.remote} ({err_count} errors)",
                flush=True,
            )
            if err_count:
                sys.exit(1)
    finally:
        shell.close()


if __name__ == "__main__":
    main()
