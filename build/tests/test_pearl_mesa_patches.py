#!/usr/bin/env python3
"""Reject inconsistent prepared trees and extend overlapping Mesa patches."""
import difflib
import importlib.util
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('pearl_panvk', ROOT / 'build/pearl-panvk.py')
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)


class PatchSeriesTests(unittest.TestCase):
    def test_pearl_names_are_staged_without_changing_upstream_or_service_abi(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'upstream.c'
            destination = Path(directory) / 'pearl.c'
            upstream = ('#define HAKIOS_SERVICE "MaliService"\n'
                        'const char *node = "hakios:render";\n'
                        '/* darwin-drm(xaga); hakios.mali610.cpp */\n')
            source.write_text(upstream)
            builder.prepare_drm_source(source, destination)
            self.assertEqual(source.read_text(), upstream)
            self.assertIn('#define PEARL_GPU_SERVICE "MaliService"', destination.read_text())
            self.assertIn('"pearl:render"', destination.read_text())
            self.assertNotIn('hakios', destination.read_text().lower())
            modified = destination.stat().st_mtime_ns
            builder.prepare_drm_source(source, destination)
            self.assertEqual(modified, destination.stat().st_mtime_ns)

    def prepare(self, root, count):
        source, patches = root / 'source', root / 'patches'
        (source / 'src').mkdir(parents=True)
        patches.mkdir()
        states = ['head\nvalue=0\ntail\n', 'head\nvalue=1\ntail\n', 'head\nvalue=2\ntail\n']
        edits = [('src/state.c', states[0], states[1]),
                 ('src/helper.h', '', 'helper\n'),
                 ('src/state.c', states[1], states[2])]
        for i, (name, before, after) in enumerate(edits):
            (patches / f'{i:04}.patch').write_text(''.join(difflib.unified_diff(
                before.splitlines(True), after.splitlines(True),
                fromfile='a/' + name, tofile='b/' + name)))
        (source / 'src/state.c').write_text(states[2] if count == 3 else states[count != 0])
        if count >= 2:
            (source / 'src/helper.h').write_text('helper\n')
        builder.ROOT = root
        return source, patches

    def test_all_prefixes_and_repeated_build(self):
        for count in range(4):
            with self.subTest(prefix=count), tempfile.TemporaryDirectory() as directory:
                source, patches = self.prepare(Path(directory), count)
                applied = builder.prepare_local_patches(source, patches)
                self.assertEqual(len(applied), 3)
                self.assertEqual((source / 'src/state.c').read_text(), 'head\nvalue=2\ntail\n')
                self.assertEqual((source / 'src/helper.h').read_text(), 'helper\n')
                before = {p.name: p.read_bytes() for p in (source / 'src').iterdir()}
                self.assertEqual(builder.prepare_local_patches(source, patches), applied)
                self.assertEqual(before, {p.name: p.read_bytes() for p in (source / 'src').iterdir()})

    def test_nonprefix_and_modified_context_leave_source_untouched(self):
        for modified in (False, True):
            with self.subTest(modified=modified), tempfile.TemporaryDirectory() as directory:
                source, patches = self.prepare(Path(directory), 0)
                if modified:
                    (source / 'src/state.c').write_text('changed-head\nvalue=1\ntail\n')
                else:
                    (source / 'src/helper.h').write_text('helper\n')
                before = {p.name: p.read_bytes() for p in (source / 'src').iterdir()}
                with self.assertRaises(RuntimeError):
                    builder.prepare_local_patches(source, patches)
                self.assertEqual(before, {p.name: p.read_bytes() for p in (source / 'src').iterdir()})

    def test_patch_target_cannot_escape_source(self):
        with tempfile.TemporaryDirectory() as directory:
            source, patches = self.prepare(Path(directory), 0)
            (patches / '0004.patch').write_text('--- a/../escape\n+++ b/../escape\n@@ -0,0 +1 @@\n+bad\n')
            with self.assertRaises(ValueError):
                builder.prepare_local_patches(source, patches)


if __name__ == '__main__':
    unittest.main()
