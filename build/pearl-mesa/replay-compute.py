#!/usr/bin/env python3
"""Build and run the matching host backend on captured lowered compute NIR."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess

ROOT = Path(__file__).resolve().parents[2]
HOST = ROOT / 'out/pearl/mesa-host-local'
DEFAULT_OUT = ROOT / 'out/pearl/compute-replay'
FIELDS = (
    'gpu_id', 'gpu_variant', 'is_blend', 'is_blit', 'no_idvs', 'view_mask',
    'robust2_modes', 'robust_descriptors', 'pushable_ubos', 'has_varying_layout',
    'trust_varying_flat_highp_types', 'fau_max_amount', 'fau_offset',
    'use_ld_var_buf',
)


def build(output, jobs):
    env = os.environ.copy()
    env['PYTHONPATH'] = str(ROOT / 'out/pearl/mesa-python') + os.pathsep + env.get('PYTHONPATH', '')
    env['CCACHE_DIR'] = str(ROOT / 'out/pearl/ccache')
    targets = [
        'src/panfrost/compiler/libpanfrost_compiler.a',
        'src/panfrost/compiler/bifrost/libpanfrost_bifrost.a',
    ]
    with (output / 'build.log').open('w') as log:
        subprocess.run(['ninja', '-C', str(HOST), '-j' + str(jobs), *targets],
                       stdout=log, stderr=subprocess.STDOUT, check=True, env=env)
        entry = next(x for x in json.loads((HOST / 'compile_commands.json').read_text())
                     if x['file'].endswith('/bi_ra.c'))
        command = shlex.split(entry['command'])
        if Path(command[0]).name == 'ccache':
            command.pop(0)
        # Use the backend's exact generated-header and feature flags.
        flags = []
        skip = False
        for arg in command[1:]:
            if skip:
                skip = False
                continue
            if arg in ('-MQ', '-MF', '-o'):
                skip = True
            elif arg not in ('-MD', '-c') and not arg.endswith('/bi_ra.c'):
                flags.append(arg)
        obj = output / 'replay-compute.o'
        subprocess.run([command[0], *flags, '-g', '-c',
                        str(ROOT / 'build/pearl-mesa/replay-compute.c'),
                        '-o', str(obj)], cwd=HOST, stdout=log,
                       stderr=subprocess.STDOUT, check=True, env=env)
        # This existing executable links precisely the backend/NIR/util group.
        lines = (HOST / 'build.ninja').read_text().splitlines()
        index = next(i for i, line in enumerate(lines)
                     if line.startswith('build src/panfrost/bifrost_compiler:'))
        link_flags = shlex.split(lines[index + 1].split('=', 1)[1])
        binary = output / 'replay-compute'
        subprocess.run(['c++', str(obj), *link_flags, '-o', str(binary)],
                       cwd=HOST, stdout=log, stderr=subprocess.STDOUT, check=True, env=env)
    return binary


def run(binary, nir, metadata, output, timeout):
    meta = json.loads(metadata.read_text())
    if meta.get('capture_version') != 1 or meta.get('kind') != 'lowered_compute_nir':
        raise ValueError('Expected a version 1 lowered_compute_nir capture')
    values = []
    for field in FIELDS:
        value = meta[field]
        if not isinstance(value, int) or not 0 <= value <= 0xffffffff:
            raise ValueError('Invalid unsigned compile input: ' + field)
        values.append(str(int(value)))
    binary_output = output / (nir.name + '.mali')
    command = [str(binary), str(nir), str(binary_output), *values]
    with (output / (nir.name + '.stderr')).open('w') as err:
        result = subprocess.run(command, capture_output=False,
                                stdout=subprocess.PIPE, stderr=err,
                                text=True, timeout=timeout, check=True)
    (output / (nir.name + '.stdout')).write_text(result.stdout)
    stats = json.loads(result.stdout.strip().splitlines()[-1])
    stats['nir_sha256'] = hashlib.sha256(nir.read_bytes()).hexdigest()
    stats['metadata_sha256'] = hashlib.sha256(metadata.read_bytes()).hexdigest()
    stats['binary_sha256'] = hashlib.sha256(binary_output.read_bytes()).hexdigest()
    stats['binary'] = str(binary_output)
    stats['command'] = command
    (output / (nir.name + '.stats.json')).write_text(json.dumps(stats, indent=2) + '\n')
    print(json.dumps(stats, indent=2))
    return stats


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('nir', type=Path, nargs='?')
    parser.add_argument('--metadata', type=Path)
    parser.add_argument('--out', type=Path, default=DEFAULT_OUT)
    parser.add_argument('--jobs', type=int, default=8)
    parser.add_argument('--timeout', type=float, default=300)
    parser.add_argument('--self-test', action='store_true')
    parser.add_argument('--no-build', action='store_true')
    args = parser.parse_args()
    output = args.out.resolve()
    output.mkdir(parents=True, exist_ok=True)
    binary = output / 'replay-compute'
    if not args.no_build:
        binary = build(output, args.jobs)
    if args.self_test:
        nir = output / 'roundtrip.nir'
        metadata = output / 'roundtrip.nir.json'
        subprocess.run([str(binary), '--generate-nir', str(nir)], check=True)
        meta = dict.fromkeys(FIELDS, 0)
        meta.update(capture_version=1, kind='lowered_compute_nir',
                    gpu_id=0xa8670004, fau_max_amount=128)
        metadata.write_text(json.dumps(meta, indent=2) + '\n')
        first = run(binary, nir, metadata, output, args.timeout)
        second = run(binary, nir, metadata, output, args.timeout)
        if first['binary_sha256'] != second['binary_sha256']:
            raise RuntimeError('Identical lowered NIR produced different binaries')
        print('Roundtrip compute replay passed; repeated binaries are identical.')
    elif args.nir:
        nir = args.nir.resolve()
        metadata = (args.metadata.resolve() if args.metadata else
                    nir.with_name(nir.name + '.json'))
        run(binary, nir, metadata, output, args.timeout)
    else:
        parser.error('Provide a captured NIR or --self-test')


if __name__ == '__main__':
    main()
