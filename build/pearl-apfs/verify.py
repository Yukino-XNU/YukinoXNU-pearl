#!/usr/bin/env python3
"""Real host archive/client tests and ARM64 signature checks, all in the workspace."""
import argparse
import copy
import hashlib
import io
import json
import os
from pathlib import Path
import stat
import struct
import subprocess
import tarfile
import tempfile
import build as builder
import macho

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent


def run(command, success=True, environment=None):
    result = subprocess.run(list(map(str, command)), capture_output=True, text=True, env=environment)
    if (result.returncode == 0) != success:
        raise AssertionError('unexpected result: %s\n%s\n%s' % (command, result.stdout[-2000:], result.stderr[-2000:]))
    return result


def tar_bytes(entries, pax=False):
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode='w', format=tarfile.PAX_FORMAT if pax else tarfile.USTAR_FORMAT) as archive:
        for name, kind, content in entries:
            entry = tarfile.TarInfo(name)
            entry.uid, entry.gid, entry.mode = os.getuid(), os.getgid(), 0o750 if kind == 'dir' else 0o640
            if kind == 'dir': entry.type = tarfile.DIRTYPE
            elif kind == 'symlink': entry.type, entry.linkname = tarfile.SYMTYPE, content
            elif kind == 'hardlink': entry.type, entry.linkname = tarfile.LNKTYPE, content
            elif kind == 'device': entry.type, entry.devmajor, entry.devminor = tarfile.CHRTYPE, 1, 3
            else: entry.size = len(content)
            archive.addfile(entry, io.BytesIO(content) if kind == 'file' else None)
    return stream.getvalue()


def envelope(tar, entries, file_bytes):
    header = struct.pack('<8sIIQQ', b'PVARTAR1', 1, 32, 0, 0)
    footer = struct.pack('<8sQQQ', b'PVAREND1', len(tar), entries, file_bytes)
    return header + tar + footer + hashlib.sha256(header + tar + footer).digest()


def fixture(root):
    root.mkdir()
    (root / 'mobile').mkdir(mode=0o750)
    content = bytes(range(256)) * 800
    (root / 'mobile/preferences').write_bytes(content)
    os.chmod(root / 'mobile/preferences', 0o640)
    os.utime(root / 'mobile/preferences', ns=(1735689600123456789, 1735689600987654321))
    os.link(root / 'mobile/preferences', root / 'mobile/hardlink')
    os.symlink('preferences', root / 'mobile/symlink')
    os.setxattr(root / 'mobile/preferences', 'user.pearl.binary', b'binary\0value\xff')
    (root / 'mobile/中文名字').write_bytes(b'UTF8 names survive the C locale')
    (root / 'tmp').mkdir(mode=0o777)
    (root / 'tmp/volatile').write_bytes(b'not persisted')
    return content


def verify(output, seed):
    temporary_root = output / 'verification-temp'
    temporary_root.mkdir(parents=True, exist_ok=True)
    environment = os.environ.copy()
    results = []
    with tempfile.TemporaryDirectory(prefix='run-', dir=temporary_root) as temporary:
        work = Path(temporary)
        environment['TMPDIR'] = str(work)
        host = work / 'varstore-host'
        flags = ['/usr/bin/clang-23', '-std=c11', '-D_GNU_SOURCE', '-O2', '-Wall', '-Wextra', '-Werror',
                 '-Wno-deprecated-declarations', '-I' + str(builder.ABI.parent)]
        common = [HERE / file for file in ('archive.c', 'restore.c', 'common.c', 'backend.c')]
        run(flags + common + [HERE / 'platform.c', HERE / 'watch.c', HERE / 'varstore.c', '-larchive', '-lcrypto', '-o', host], environment=environment)
        source, destination, outside = work / 'source', work / 'destination', work / 'outside'
        content = fixture(source)
        destination.mkdir(); outside.mkdir()
        (outside / 'keep').write_bytes(b'outside unchanged')
        os.symlink(outside, destination / 'mobile')
        (destination / 'keep-until-validated').write_bytes(b'seed removed only after complete checks')
        archive = work / 'roundtrip.pvar'
        run([host, 'save-file', source, archive])
        data = archive.read_bytes()
        with tarfile.open(fileobj=io.BytesIO(data[32:-64])) as tar:
            regular = [entry for entry in tar if entry.isreg()]
            assert all(entry.uid == os.getuid() and entry.gid == os.getgid() for entry in regular)
        run([host, 'load-file', destination, archive])
        assert (destination / 'mobile/preferences').read_bytes() == content
        assert os.getxattr(destination / 'mobile/preferences', 'user.pearl.binary') == b'binary\0value\xff'
        assert os.readlink(destination / 'mobile/symlink') == 'preferences'
        assert (destination / 'mobile/preferences').stat().st_ino == (destination / 'mobile/hardlink').stat().st_ino
        assert stat.S_IMODE((destination / 'mobile/preferences').stat().st_mode) == 0o640
        assert (destination / 'mobile/preferences').stat().st_mtime_ns == 1735689600987654321
        assert (destination / 'mobile/中文名字').read_bytes() == b'UTF8 names survive the C locale'
        assert not (destination / 'tmp/volatile').exists() and not (destination / 'keep-until-validated').exists()
        assert (outside / 'keep').read_bytes() == b'outside unchanged'
        results.append('PAX roundtrip: file bytes, binary xattrs, UID/GID metadata, permissions, nanosecond mtime, UTF8, symlink/hardlink, volatile skip, existing symlink containment')

        negative_root = work / 'negative'; negative_root.mkdir()
        marker = negative_root / 'keep-until-validated'; marker.write_bytes(b'retain')
        def reject(name, payload):
            target = work / (name + '.pvar'); target.write_bytes(payload)
            run([host, 'load-file', negative_root, target], success=False)
            assert marker.read_bytes() == b'retain' and list(negative_root.iterdir()) == [marker]
            assert (outside / 'keep').read_bytes() == b'outside unchanged'
            results.append(name)
        corrupt = bytearray(data); corrupt[len(corrupt) // 2] ^= 1
        reject('SHA corruption', corrupt)
        reject('truncated payload', data[:-17])
        reject('legacy RDWVAR rejected', b'RDWVAR\0\0' + data[8:])
        bad = bytearray(data); struct.pack_into('<I', bad, 8, 2); bad[-32:] = hashlib.sha256(bad[:-32]).digest()
        reject('unknown archive version', bad)
        reject('absolute path', envelope(tar_bytes([('/escape', 'file', b'x')]), 1, 1))
        reject('dotdot path', envelope(tar_bytes([('a/../escape', 'file', b'x')]), 1, 1))
        reject('missing parent', envelope(tar_bytes([('missing/file', 'file', b'x')]), 1, 1))
        reject('duplicate path', envelope(tar_bytes([('same', 'file', b'x'), ('same', 'file', b'y')]), 2, 2))
        reject('symlink ancestor escape', envelope(tar_bytes([('escape', 'symlink', str(outside)), ('escape/pwn', 'file', b'x')]), 2, 1))
        reject('hardlink outside', envelope(tar_bytes([('link', 'hardlink', '../outside/keep')]), 1, 0))
        reject('hardlink forward reference', envelope(tar_bytes([('link', 'hardlink', 'later'), ('later', 'file', b'x')]), 2, 1))
        reject('device node', envelope(tar_bytes([('device', 'device', '')]), 1, 0))
        reject('overlong component', envelope(tar_bytes([('a' * 256, 'file', b'x')], pax=True), 1, 1))
        hierarchy = [('/'.join(['a'] * depth), 'dir', '') for depth in range(1, 34)]
        reject('depth limit', envelope(tar_bytes(hierarchy, pax=True), len(hierarchy), 0))
        reject('entry budget', envelope(tar_bytes([]), 65537, 0))
        reject('file byte budget', envelope(tar_bytes([]), 0, (192 << 20) + 1))
        raw = bytearray(tar_bytes([('file', 'file', b'x')])); raw[0] ^= 1
        reject('tar checksum corruption with valid SHA', envelope(raw, 1, 1))
        raw = bytearray(tar_bytes([('file', 'file', b'x')])); raw[124:136] = b'77777777777\0'; raw[148:156] = b'        '
        raw[148:156] = ('%06o\0 ' % sum(raw[:512])).encode()
        reject('oversize physical tar entry', envelope(raw, 1, 1))
        oversized = work / 'oversized-source'; oversized.mkdir()
        with (oversized / 'huge').open('wb') as file: file.truncate((192 << 20) + 1)
        failed_output = work / 'oversized-output'
        run([host, 'save-file', oversized, failed_output], success=False)
        assert not failed_output.exists()
        protected = work / 'existing-output'; protected.write_bytes(b'never truncated')
        run([host, 'save-file', source, protected], success=False)
        assert protected.read_bytes() == b'never truncated'
        results.append('save byte limit and existing output preservation')

        if seed and seed.is_file():
            adjusted = work / 'seed-own-uid.tar'
            seed_destination = work / 'seed-destination'; seed_destination.mkdir()
            with tarfile.open(seed) as original, tarfile.open(adjusted, 'w', format=tarfile.USTAR_FORMAT) as target:
                members = original.getmembers()
                for member in members:
                    entry = copy.copy(member); entry.uid, entry.gid = os.getuid(), os.getgid()
                    target.addfile(entry, original.extractfile(member) if member.isreg() else None)
            run([host, 'seed', seed_destination, adjusted])
            with tarfile.open(seed) as original:
                for entry in original:
                    target = seed_destination / entry.name.rstrip('/')
                    if entry.isreg(): assert target.read_bytes() == original.extractfile(entry).read()
                    elif entry.issym(): assert os.readlink(target) == entry.linkname
                    else: assert target.is_dir()
                    if not entry.issym(): assert stat.S_IMODE(target.stat().st_mode) == entry.mode
            results.append('stock USTAR seed content/modes/links extracted after host UID/GID adaptation')

        backend = work / 'backend-test'
        run(flags + common + [HERE / 'watch.c', HERE / 'backend_test.c', '-larchive', '-lcrypto', '-o', backend], environment=environment)
        protocol_destination = work / 'protocol-destination'; protocol_destination.mkdir()
        client = run([backend, source, protocol_destination])
        results.append(client.stdout.strip())
        manifest = json.loads((output / 'manifest.json').read_text())
        signatures = {}
        for name in ('launchd', 'pearl-varstore'):
            binary = output / name
            signatures[name] = macho.verify(binary)
            assert signatures[name] == manifest['binaries'][name]['macho']
            assert builder.sha(binary) == next(item['sha256'] for item in manifest['files'] if item['file'] == name)
            corrupt = bytearray(binary.read_bytes()); corrupt[4096] ^= 1
            bad = work / (name + '-corrupt'); bad.write_bytes(corrupt)
            try: macho.verify(bad)
            except ValueError as error: assert 'signature mismatch' in str(error)
            else: raise AssertionError('corrupt executable accepted')
        results.append('both signed ARM64 executables: all code pages checked; tampered code pages rejected')
    record = {'passed': True, 'checks': results, 'signed_executables': signatures,
              'seed': {'path': str(seed), 'sha256': builder.sha(seed), 'bytes': seed.stat().st_size} if seed and seed.is_file() else None,
              'host_uid_gid_adaptation_only': True, 'hardware_verified': False}
    (output / 'verification.json').write_text(json.dumps(record, indent=2) + '\n')
    print('APFS init/varstore: %d host archive/client/signature checks passed' % len(results), flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=ROOT / 'out/pearl/apfs-init-bundle')
    parser.add_argument('--seed', type=Path, default=ROOT / 'out/pearl/apfs-work/generated/var_seed.tar')
    args = parser.parse_args()
    verify(args.out.resolve(), args.seed.resolve())
