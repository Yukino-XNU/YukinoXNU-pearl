#!/usr/bin/env python3
"""Exercise bounded capture against real filesystem conflicts and byte limits."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MESA = ROOT / 'out/pearl/mesa-source'

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "util/pearl_compiler_capture.h"
int64_t os_time_get_nano(void) { return 12345678; }
int main(int argc, char **argv) {
 assert(argc == 2);
 const char data[] = "exact shader bytes";
 char path[512];
 struct pearl_capture_ticket ticket = pearl_capture_begin();
 if (!strcmp(argv[1], "exclusive")) {
  assert(pearl_capture_save(ticket, "nir", data, sizeof(data), path));
  char original[512]; strcpy(original, path);
  assert(!pearl_capture_save(ticket, "nir", "changed", 8, path));
  FILE *file = fopen(original, "rb"); assert(file);
  char readback[sizeof(data)]; assert(fread(readback, 1, sizeof(readback), file) == sizeof(readback));
  assert(!memcmp(data, readback, sizeof(data)) && fgetc(file) == EOF); fclose(file);
  struct stat status; assert(!stat(original, &status) && (status.st_mode & 07777) == 0600);
 } else if (!strcmp(argv[1], "total")) {
  char *large = calloc(1, PEARL_CAPTURE_BLOB_LIMIT); assert(large);
  assert(!pearl_capture_save(ticket, "nir", large, PEARL_CAPTURE_BLOB_LIMIT + 1, path));
  for (unsigned i = 0; i < 4; ++i) {
   struct pearl_capture_ticket next = pearl_capture_begin();
   assert(pearl_capture_save(next, "nir", large, PEARL_CAPTURE_BLOB_LIMIT, path));
  }
  assert(!pearl_capture_save(pearl_capture_begin(), "nir", data, sizeof(data), path));
  free(large);
 } else if (!strcmp(argv[1], "count")) {
  for (unsigned i = 1; i < PEARL_CAPTURE_COUNT_LIMIT; ++i) pearl_capture_begin();
  assert(!pearl_capture_save(pearl_capture_begin(), "nir", data, sizeof(data), path));
 } else if (!strcmp(argv[1], "mode")) {
  assert(!mkdir(PEARL_CAPTURE_TEST_ROOT, 0700));
  assert(!chmod(PEARL_CAPTURE_TEST_ROOT, 0777));
  assert(!pearl_capture_save(ticket, "nir", data, sizeof(data), path));
 } else if (!strcmp(argv[1], "symlink")) {
  assert(!symlink("/tmp", PEARL_CAPTURE_TEST_ROOT));
  assert(!pearl_capture_save(ticket, "nir", data, sizeof(data), path));
 } else if (!strcmp(argv[1], "name")) {
  char name[97], source[200]; memset(source, 'x', sizeof(source)); source[199] = 0;
  pearl_capture_name(name, source); assert(strlen(name) == 96);
  pearl_capture_name(name, "entry\n\"\\\t"); assert(!strcmp(name, "entry____"));
  pearl_capture_name(name, NULL); assert(!name[0]);
 } else assert(0);
 return 0;
}
'''


class CaptureTests(unittest.TestCase):
    def test_real_filesystem_and_hard_bounds(self):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            (work / 'capture.c').write_text(HARNESS)
            # Run each failure case in a fresh process, so the per-process
            # counters have the same lifetime as a real PanVK client.
            for case in ('exclusive', 'total', 'count', 'mode', 'symlink', 'name'):
                with self.subTest(case=case):
                    destination = work / ('capture-' + case)
                    binary = work / ('test-' + case)
                    subprocess.run([
                        os.environ.get('HOST_CC', 'cc'), '-std=gnu11', '-O2',
                        '-Wall', '-Wextra', '-Werror', '-D_GNU_SOURCE',
                        '-fsanitize=address,undefined',
                        '-DPEARL_CAPTURE_TEST_ROOT="' + str(destination) + '"',
                        '-I' + str(MESA / 'src'),
                        '-I' + str(MESA / 'include'),
                        str(work / 'capture.c'),
                        '-o', str(binary)
                    ], check=True)
                    subprocess.run([str(binary), case], check=True, timeout=20)
                    if case in ('count', 'name'):
                        self.assertFalse(destination.exists())
                    elif case == 'total':
                        self.assertEqual(sum(p.stat().st_size for p in destination.iterdir()), 32 * 1024 * 1024)
                    elif case == 'mode':
                        self.assertEqual(list(destination.iterdir()), [])
                    elif case == 'symlink':
                        self.assertTrue(destination.is_symlink())


if __name__ == '__main__':
    unittest.main()
