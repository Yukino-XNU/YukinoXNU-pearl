#!/usr/bin/env python3
"""Compare actual Mesa LCRA functions, including graphs used to predict spills."""
import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = Path('src/panfrost/compiler/bifrost/bi_ra.c')


@dataclass
class Configuration:
    mesa_source: Path = ROOT / 'out/pearl/mesa-source'
    reference_source: Path | None = None
    candidate_source: Path | None = None
    nodearray_dir: Path | None = None
    patch: Path | None = None


CONFIG = Configuration()


def c_mask(source):
    """Keep offsets while hiding braces in comments and quoted literals."""
    pattern = r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\''
    return re.sub(pattern, lambda m: re.sub(r'[^\n]', ' ', m[0]), source,
                  flags=re.DOTALL)


def balanced_end(mask, start, opening, closing):
    depth = 0
    for i in range(start, len(mask)):
        depth += (mask[i] == opening) - (mask[i] == closing)
        if depth == 0:
            return i + 1
    raise ValueError(f'Unbalanced {opening} at offset {start}')


def actual_function(source, name):
    mask = c_mask(source)
    pattern = rf'(?m)^[ \t]*static\s+[^;{{}}]*?\b{re.escape(name)}\s*\('
    for match in re.finditer(pattern, mask):
        paren = mask.index('(', match.start())
        after = balanced_end(mask, paren, '(', ')')
        while after < len(mask) and mask[after].isspace():
            after += 1
        if after < len(mask) and mask[after] == '{':
            return source[match.start():balanced_end(mask, after, '{', '}')]
    raise ValueError(f'Actual static function {name} was not found')


def actual_state(source):
    mask = c_mask(source)
    match = re.search(r'\bstruct\s+lcra_state\s*\{', mask)
    if not match:
        raise ValueError('Actual struct lcra_state was not found')
    brace = mask.index('{', match.start())
    end = balanced_end(mask, brace, '{', '}')
    return source[match.start():end] + ';'


def actual_solver(source, prefix):
    functions = {}

    def collect(name):
        if name in functions:
            return
        body = actual_function(source, name)
        functions[name] = None
        for dependency in re.findall(r'\b(lcra_\w+)\s*\(', c_mask(body)):
            if dependency != name:
                collect(dependency)
        functions[name] = body

    collect('lcra_test_linear')
    collect('lcra_solve')
    # Dependencies precede their callers, so no replacement prototypes or
    # handwritten solver implementation enter the comparison.
    ordered = []
    emitted = set()

    def emit(name):
        if name in emitted:
            return
        emitted.add(name)
        body = functions[name]
        for dependency in re.findall(r'\b(lcra_\w+)\s*\(', c_mask(body)):
            if dependency != name:
                emit(dependency)
        ordered.append(body)

    emit('lcra_test_linear')
    emit('lcra_solve')
    code = actual_state(source) + '\n\n' + '\n\n'.join(ordered)
    names = {'lcra_state', *functions}
    return re.sub(r'\b(?:' + '|'.join(sorted(names)) + r')\b',
                  lambda m: prefix + m[0], code)


def sources(directory):
    config = CONFIG
    if config.reference_source or config.candidate_source:
        if not (config.reference_source and config.candidate_source):
            raise ValueError('Provide both --reference-source and --candidate-source')
        return (config.reference_source.read_text(),
                config.candidate_source.read_text())

    if config.patch:
        patch = config.patch.resolve()
    else:
        patches = sorted((ROOT / 'build/pearl-mesa').glob('0003-*.patch'))
        if len(patches) != 1:
            raise ValueError('Expected one build/pearl-mesa/0003-*.patch; '
                             'use --patch or an explicit source pair')
        patch = patches[0]

    # A prepared Mesa tree can already contain 0003. Compare that candidate
    # with an isolated reversed copy; an unprepared tree is the reference and
    # gets an isolated forward application instead.
    patch_text = patch.read_text()
    paths = {Path(p) for p in re.findall(r'^\+\+\+ b/([^\t\n]+)', patch_text,
                                       flags=re.MULTILINE)}
    paths.add(SOURCE)
    for path in paths:
        if path.is_absolute() or '..' in path.parts:
            raise ValueError(f'Unexpected patch path {path}')
    reference = directory / 'reference'
    candidate = directory / 'candidate'
    for target in (reference, candidate):
        for path in paths:
            destination = target / path
            destination.parent.mkdir(parents=True, exist_ok=True)
            original = config.mesa_source / path
            if original.is_file():
                destination.write_bytes(original.read_bytes())

    # --forward prevents GNU patch from silently reversing the requested
    # direction when --batch finds the other side of an already applied hunk.
    command = ['patch', '--batch', '--forward', '--fuzz=0', '-p1', '-i', str(patch)]
    reverse = subprocess.run([*command, '--reverse'], cwd=reference,
                             capture_output=True, text=True)
    if reverse.returncode == 0:
        return ((reference / SOURCE).read_text(),
                (candidate / SOURCE).read_text())
    forward = subprocess.run(command, cwd=candidate,
                             capture_output=True, text=True)
    if forward.returncode:
        raise ValueError('0003 could neither be reversed nor applied:\n' +
                         reverse.stdout + reverse.stderr +
                         forward.stdout + forward.stderr)
    return ((config.mesa_source / SOURCE).read_text(),
            (candidate / SOURCE).read_text())


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define static_assert _Static_assert
#include "util/bitset.h"
#include "nodearray.h"

REFERENCE_FUNCTIONS
CANDIDATE_FUNCTIONS

static uint32_t random_state = 0xa8670004;
static uint32_t random32(void)
{
   random_state ^= random_state << 13;
   random_state ^= random_state >> 17;
   return random_state ^= random_state << 5;
}
static uint64_t random64(void)
{
   return (uint64_t)random32() << 32 | random32();
}
static void init_row(nodearray *row, unsigned n, bool dense)
{
   if (dense) {
      row->dense = calloc(NODEARRAY_DENSE_ALIGN(n), sizeof(nodearray_value));
      row->size = n;
      row->sparse_capacity = ~0U;
      assert(row->dense);
   } else {
      row->sparse = calloc(n, sizeof(nodearray_sparse));
      row->sparse_capacity = n;
      assert(row->sparse);
   }
}
static void put(nodearray *row, unsigned j, nodearray_value value)
{
   if (nodearray_is_sparse(row)) {
      if (value)
         row->sparse[row->size++] = nodearray_encode(j, value);
   } else {
      row->dense[j] = value;
   }
}
int main(void)
{
   unsigned successes = 0, failures = 0, batch_states = 0;
   uint64_t dense_rows = 0, sparse_rows = 0, forced_high = 0;
   uint64_t self_constraints = 0, ignored_high_bits = 0, zero_affinities = 0;
   bool forced_seen[80] = {0};
   for (unsigned trial = 0; trial < 10000; ++trial) {
      unsigned n = 1 + random32() % 128;
      struct reference_lcra_state old = {0};
      struct candidate_lcra_state new = {0};
      old.node_count = new.node_count = n;
      old.linear = calloc(n, sizeof(nodearray));
      new.linear = calloc(n, sizeof(nodearray));
      old.affinity = calloc(n, sizeof(uint64_t));
      new.affinity = calloc(n, sizeof(uint64_t));
      old.solutions = calloc(n, sizeof(unsigned));
      new.solutions = calloc(n, sizeof(unsigned));
      new.batch_spilled = BITSET_CALLOC(n);
      assert(old.linear && new.linear && old.affinity && new.affinity &&
             old.solutions && new.solutions && new.batch_spilled);

      bool batching = trial % 3 != 0;
      batch_states += batching;
      for (unsigned i = 0; i < n; ++i) {
         if (batching && random32() % 6 == 0)
            BITSET_SET(new.batch_spilled, i);
         uint64_t affinity = random64();
         if (trial % 8 == 0)
            affinity = UINT64_MAX;
         if (trial % 8 == 1)
            affinity &= 0xffff00000000ffffULL;
         if (trial % 8 == 2)
            affinity &= 0x5555555555555555ULL;
         if (random32() % 15 == 0)
            affinity = 0;
         zero_affinities += !affinity;
         old.affinity[i] = new.affinity[i] = affinity;
         unsigned solution = random32() % 10 == 0 ? random32() % 80 : ~0U;
         forced_high += solution >= 64 && solution < 80;
         if (solution < 80)
            forced_seen[solution] = true;
         old.solutions[i] = new.solutions[i] = solution;
         if (BITSET_TEST(new.batch_spilled, i)) {
            old.affinity[i] = 0;
            old.solutions[i] = ~0U;
            /* Runtime clears these solutions. Also exercise the stronger
             * contract that ignored, already assigned nodes are harmless. */
            if (trial % 2 == 0)
               new.solutions[i] = ~0U;
         }
         bool dense = random32() & 1;
         dense_rows += dense;
         sparse_rows += !dense;
         init_row(&old.linear[i], n, dense);
         init_row(&new.linear[i], n, dense);
      }

      for (unsigned i = 0; i < n; ++i) {
         for (unsigned j = 0; j < n; ++j) {
            nodearray_value value = random32() % 6 == 0 ? random32() : 0;
            if (trial % 17 == 0)
               value &= 0x8000; /* Bit 15 denotes no supported bias. */
            ignored_high_bits += (value & 0x8000) != 0;
            self_constraints += i == j && value != 0;
            put(&new.linear[i], j, value);
            /* Remove every edge to a temporarily spilled node in the
             * reference graph, without changing either actual solver. */
            if (!BITSET_TEST(new.batch_spilled, i) &&
                !BITSET_TEST(new.batch_spilled, j))
               put(&old.linear[i], j, value);
         }
      }

      unsigned target = random32() % n;
      if (!BITSET_TEST(new.batch_spilled, target)) {
         unsigned saved = old.solutions[target];
         unsigned candidate = random32() % 80;
         old.solutions[target] = new.solutions[target] = candidate;
         assert(reference_lcra_test_linear(&old, old.solutions, target) ==
                candidate_lcra_test_linear(&new, new.solutions, target));
         old.solutions[target] = new.solutions[target] = saved;
      }

      unsigned sentinel = random32();
      old.spill_node = new.spill_node = sentinel;
      bool old_ok = reference_lcra_solve(&old);
      bool new_ok = candidate_lcra_solve(&new);
      assert(old_ok == new_ok && old.spill_node == new.spill_node);
      for (unsigned i = 0; i < n; ++i)
         if (!BITSET_TEST(new.batch_spilled, i))
            assert(old.solutions[i] == new.solutions[i]);
      successes += old_ok;
      failures += !old_ok;

      for (unsigned i = 0; i < n; ++i) {
         nodearray_reset(&old.linear[i]);
         nodearray_reset(&new.linear[i]);
      }
      free(old.linear);
      free(new.linear);
      free(old.affinity);
      free(new.affinity);
      free(old.solutions);
      free(new.solutions);
      free(new.batch_spilled);
   }
   assert(successes && failures && dense_rows && sparse_rows && forced_high &&
          batch_states && self_constraints && ignored_high_bits && zero_affinities);
   for (unsigned r = 0; r < 80; ++r)
      assert(forced_seen[r]);
   printf("PanVK RA: 10000 actual solver states match: successes=%u failures=%u "
          "batch_states=%u dense_rows=%llu sparse_rows=%llu\n",
          successes, failures, batch_states, (unsigned long long)dense_rows,
          (unsigned long long)sparse_rows);
   return 0;
}
'''


class RegisterAllocatorTests(unittest.TestCase):
    def test_actual_solver_equivalence(self):
        with tempfile.TemporaryDirectory(prefix='pearl-register-allocator-') as name:
            directory = Path(name)
            reference, candidate = sources(directory)
            self.assertNotIn('batch_spilled', actual_state(reference),
                             'Reference must precede the batch-spill patch')
            self.assertIn('batch_spilled', actual_state(candidate),
                          'Candidate must contain the actual batch-spill solver')
            code = HARNESS.replace('REFERENCE_FUNCTIONS',
                                   actual_solver(reference, 'reference_'))
            code = code.replace('CANDIDATE_FUNCTIONS',
                                actual_solver(candidate, 'candidate_'))
            harness = directory / 'allocator.c'
            harness.write_text(code)
            binary = directory / 'allocator'
            nodearray = CONFIG.nodearray_dir or CONFIG.mesa_source / SOURCE.parent
            # nodearray.h includes the Mesa utility bitset headers, so retain
            # the real header implementation for both sides of the comparison.
            mesa_src = CONFIG.mesa_source / 'src'
            subprocess.run([os.environ.get('HOST_CC', 'cc'), '-std=gnu11', '-O2',
                            '-g', '-Wall', '-Wextra', '-Werror',
                            '-Wno-misleading-indentation', '-Wno-sign-compare',
                            '-fsanitize=undefined', '-I' + str(nodearray),
                            '-I' + str(mesa_src), str(harness), '-o', str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True, timeout=40)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument('--mesa-source', type=Path, default=CONFIG.mesa_source)
    parser.add_argument('--reference-source', type=Path)
    parser.add_argument('--candidate-source', type=Path)
    parser.add_argument('--nodearray-dir', type=Path)
    parser.add_argument('--patch', type=Path)
    args, remaining = parser.parse_known_args()
    CONFIG = Configuration(**vars(args))
    unittest.main(argv=[__file__, *remaining])
