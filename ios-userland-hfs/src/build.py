#!/usr/bin/env python3
"""One-click iOS userland HFS image builder.

The default flow is:

  pinned IPSW -> OS/SystemOS/AppOS DMGs -> read-only APFS mounts
  -> merged userspace tree -> journaled HFSX image
  -> optional Android sparse image + JSON report

It never writes a phone, block device, or an existing image.  Apple binaries
are copied from the IPSW; this project only supplies the conversion code.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / 'src'
TOOLS = ROOT / '.tools/bin'
CONFIG = ROOT / 'config/source.json'


def run(args):
    print('+ ' + ' '.join(str(a) for a in args), flush=True)
    subprocess.run([str(a) for a in args], check=True)


def sha256(path):
    value = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(8 * 1024 * 1024), b''):
            value.update(block)
    return value.hexdigest()


def check_environment(require_tools=False):
    missing = [name for name in ('python3', 'cc', 'c++', 'cmake', 'make',
                                 'pkg-config', 'curl', 'dpkg-deb',
                                 'fusermount3')
               if not shutil.which(name)]
    if missing:
        raise SystemExit(
            'missing host command(s): ' + ', '.join(missing) + '\n'
            'On Debian/Ubuntu run:\n'
            '  sudo apt-get install -y build-essential cmake pkg-config '
            'libfuse3-dev zlib1g-dev libbz2-dev curl ca-certificates '
            'python3 hfsprogs\n'
            'hfsprogs is only needed if the pinned package fallback is not used.')
    if require_tools:
        for name in ('apfs-fuse', 'hfs-image', 'hfs-read', 'mkfs.hfsplus',
                     'fsck.hfsplus'):
            if not (TOOLS / name).exists():
                raise SystemExit('missing built tool: ' + str(TOOLS / name))


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--ipsw', type=Path, help='existing matching IPSW')
    parser.add_argument('--profile', choices=('clean', 'gui', 'desktop'),
                        default='desktop')
    parser.add_argument('--format', choices=('hfs', 'sparse', 'both'),
                        default='both', help='output image format (default: both)')
    parser.add_argument('--jobs', type=int, default=min(os.cpu_count() or 1, 8))
    parser.add_argument('--output-dir', type=Path, default=ROOT / 'out')
    parser.add_argument('--size-mib', type=int)
    parser.add_argument('--plan-only', action='store_true',
                        help='validate inputs and print the plan without writing an image')
    parser.add_argument('--check', action='store_true',
                        help='check host requirements and exit')
    parser.add_argument('--bootstrap-only', action='store_true',
                        help='build the host tools and exit')
    parser.add_argument('--force-tools', action='store_true')
    parser.add_argument('--reuse-hfs', action='store_true',
                        help='reuse an existing HFS image and only regenerate outputs')
    args = parser.parse_args()
    if args.jobs < 1 or args.jobs > 128:
        parser.error('--jobs must be between 1 and 128')

    check_environment()
    if args.check:
        print('host check passed')
        return

    run([sys.executable, str(SRC / 'bootstrap_tools.py'), '--jobs', args.jobs] +
        (['--force'] if args.force_tools else []))
    if args.bootstrap_only:
        return
    check_environment(require_tools=True)

    pin = json.loads(CONFIG.read_text())
    fetch = [sys.executable, str(SRC / 'fetch_ipsw.py'), 'fetch']
    if args.ipsw:
        fetch += ['--ipsw', args.ipsw]
    run(fetch)
    extract = [sys.executable, str(SRC / 'fetch_ipsw.py'), 'extract']
    if args.ipsw:
        extract += ['--ipsw', args.ipsw]
    run(extract)

    args.output_dir.mkdir(parents=True, exist_ok=True)
    stem = f"userland-{pin['build']}-{args.profile}"
    hfs = args.output_dir / (stem + '.hfs')
    if hfs.exists() or hfs.is_symlink():
        if not args.reuse_hfs:
            raise SystemExit('refusing to overwrite existing image: ' + str(hfs))
        print('reusing existing HFS: ' + str(hfs))
    else:
        prepare = [sys.executable, str(SRC / 'prepare_root.py'),
                   '--profile', args.profile, '--output', hfs]
        if args.size_mib:
            prepare += ['--size-mib', args.size_mib]
        if args.plan_only:
            prepare.append('--plan-only')
        run(prepare)
    if args.plan_only:
        return

    report = {
        'profile': args.profile,
        'format': args.format,
        'firmware': pin,
        'hfs': str(hfs),
        'hfs_bytes': hfs.stat().st_size,
        'hfs_sha256': sha256(hfs),
        'apple_binaries_modified': False,
        'host_privileges_required': False,
    }
    if args.format in ('sparse', 'both'):
        sparse = args.output_dir / (stem + '.rawsparse.img')
        if sparse.exists() or sparse.is_symlink():
            if not args.reuse_hfs:
                raise SystemExit('refusing to overwrite existing image: ' + str(sparse))
            sparse.unlink()
        run([sys.executable, str(SRC / 'sparse.py'), hfs, sparse])
        report.update({
            'sparse': str(sparse),
            'sparse_bytes': sparse.stat().st_size,
            'sparse_sha256': sha256(sparse),
        })
    (args.output_dir / (stem + '.json')).write_text(
        json.dumps(report, indent=2) + '\n')
    print('\nDone:')
    print('  HFS:    ' + str(hfs))
    if args.format in ('sparse', 'both'):
        print('  sparse: ' + str(args.output_dir / (stem + '.rawsparse.img')))
    print('  report: ' + str(args.output_dir / (stem + '.json')))


if __name__ == '__main__':
    try:
        main()
    except subprocess.CalledProcessError as error:
        raise SystemExit(f'command failed ({error.returncode}): {error.cmd}')
