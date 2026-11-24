#!/usr/bin/env python3
"""Build the small host tool set used by the image pipeline.

Only Linux x86-64 is supported.  The APFS reader and the HFS population
helper are built from the pinned sources in `vendor/`.  `mkfs.hfsplus` and
`fsck.hfsplus` come from the host `hfsprogs` package when present; otherwise a
pinned Ubuntu package is downloaded and extracted without root.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VENDOR = ROOT / 'vendor'
BUILD = ROOT / '.tools/build'
PREFIX = ROOT / '.tools'
BIN = PREFIX / 'bin'
REQUIRED = ('cc', 'c++', 'cmake', 'make', 'pkg-config')


def log(message):
    print(message, flush=True)


def need_commands(names):
    missing = [name for name in names if not shutil.which(name)]
    if missing:
        raise SystemExit(
            'missing host command(s): ' + ', '.join(missing) + '\n'
            'On Debian/Ubuntu install:\n'
            '  sudo apt-get install -y build-essential cmake pkg-config '
            'libfuse3-dev zlib1g-dev libbz2-dev')


def run(args, **kwargs):
    log('+ ' + ' '.join(str(a) for a in args))
    subprocess.run([str(a) for a in args], check=True, **kwargs)


def digest(path):
    value = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(8 * 1024 * 1024), b''):
            value.update(block)
    return value.hexdigest()


def cmake(source, build):
    build.mkdir(parents=True, exist_ok=True)
    run(['cmake', '-S', source, '-B', build,
         '-DCMAKE_BUILD_TYPE=Release',
         '-DCMAKE_POLICY_VERSION_MINIMUM=3.5',
         '-DUSE_FUSE3=ON'])


def build_apfs(jobs):
    source = VENDOR / 'apfs-fuse'
    out = BUILD / 'apfs'
    cmake(source, out)
    run(['cmake', '--build', out, '--target', 'apfs-fuse', '-j', jobs])
    binary = out / 'apfs-fuse'
    if not binary.is_file():
        raise SystemExit('apfs-fuse build did not produce a binary')
    shutil.copy2(binary, BIN / 'apfs-fuse')


def build_hfs(jobs):
    source = VENDOR / 'libdmg-hfsplus'
    out = BUILD / 'hfsplus'
    cmake(source, out)
    run(['cmake', '--build', out, '--target', 'hfsplus', '-j', jobs])
    libhfs = out / 'hfs' / 'libhfs.a'
    libcommon = out / 'common' / 'libcommon.a'
    if not libhfs.is_file() or not libcommon.is_file():
        raise SystemExit('libdmg-hfsplus build did not produce static libraries')
    include = source / 'includes'
    for name in ('hfs-image', 'hfs-read'):
        source_file = ROOT / 'src' / (name.replace('-', '_') + '.c')
        # hfs-image.c and hfs-read.c keep the source names used by the
        # upstream build; allow both spellings.
        if not source_file.is_file():
            source_file = ROOT / 'src' / (name + '.c')
        run(['cc', '-O2', '-Wall', '-Wextra', '-Werror', '-I', include,
             source_file, libhfs, libcommon, '-lz', '-o', BIN / name])


def install_hfsprogs():
    for name in ('mkfs.hfsplus', 'fsck.hfsplus'):
        found = shutil.which(name)
        if found:
            target = BIN / name
            if target.exists() or target.is_symlink():
                target.unlink()
            target.symlink_to(found)
            log(f'{name}: system {found}')
    if (BIN / 'mkfs.hfsplus').exists() and (BIN / 'fsck.hfsplus').exists():
        return

    pin = json.loads((ROOT / 'config/hfsprogs.json').read_text())
    cache = PREFIX / 'cache'
    cache.mkdir(parents=True, exist_ok=True)
    deb = cache / Path(pin['url']).name
    if not deb.is_file() or digest(deb) != pin['sha256']:
        if deb.exists():
            deb.unlink()
        log('downloading ' + pin['url'])
        request = urllib.request.Request(pin['url'], headers={'User-Agent': 'ios-userland-hfs/1'})
        with urllib.request.urlopen(request, timeout=120) as source, deb.open('wb') as target:
            shutil.copyfileobj(source, target)
    if deb.stat().st_size <= 0 or digest(deb) != pin['sha256']:
        raise SystemExit('hfsprogs package checksum mismatch')
    extracted = PREFIX / 'hfsprogs'
    if extracted.exists():
        shutil.rmtree(extracted)
    run(['dpkg-deb', '-x', deb, extracted])
    for name in ('mkfs.hfsplus', 'fsck.hfsplus'):
        found = extracted / 'sbin' / name
        if not found.is_file():
            found = extracted / 'usr/sbin' / name
        if not found.is_file():
            raise SystemExit('hfsprogs package does not contain ' + name)
        target = BIN / name
        if target.exists() or target.is_symlink():
            target.unlink()
        target.symlink_to(found)
        log(f'{name}: {found}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--jobs', type=int, default=min(os.cpu_count() or 1, 8))
    parser.add_argument('--force', action='store_true')
    args = parser.parse_args()
    if sys.platform != 'linux' or not sys.maxsize > 2**32:
        raise SystemExit('this builder requires 64-bit Linux')
    need_commands(REQUIRED)
    need_commands(('dpkg-deb',))
    BIN.mkdir(parents=True, exist_ok=True)
    BUILD.mkdir(parents=True, exist_ok=True)
    if args.force or not (BIN / 'apfs-fuse').is_file():
        build_apfs(args.jobs)
    if args.force or not (BIN / 'hfs-image').is_file() or not (BIN / 'hfs-read').is_file():
        build_hfs(args.jobs)
    install_hfsprogs()
    receipt = {
        'platform': 'linux-x86_64',
        'sources': {
            'apfs-fuse': 'vendor/apfs-fuse',
            'libdmg-hfsplus': 'vendor/libdmg-hfsplus',
        },
        'bin': sorted(path.name for path in BIN.iterdir() if path.is_file() or path.is_symlink()),
        'host_privileges_required': False,
    }
    (PREFIX / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    log('host tools ready: ' + str(BIN))


if __name__ == '__main__':
    main()
