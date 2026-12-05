#!/usr/bin/env python3
"""Test classification of exported crash reports using synthetic fixtures."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / 'pearl-ips-summary.py'


class PearlIPsSummaryTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def report(self, filename, body, *, header=None):
        path = self.root / filename
        content = f'{json.dumps(header)}\n' if header is not None else ''
        path.write_text(content + json.dumps(body, indent=2), encoding='utf-8')
        return path

    def summary(self, *args):
        text = subprocess.check_output([sys.executable, '-B', SCRIPT, *args], text=True)
        self.assertNotIn('DO-NOT-PRINT', text)
        return json.loads(text)

    def test_groups_repeated_crash_without_leaking_payload_or_duplicate(self):
        body = {'procName': 'identityservicesd', 'exception': {'type': 'EXC_CRASH', 'signal': 'SIGABRT'},
                'termination': {'namespace': 'SIGNAL', 'code': 6, 'indicator': 'DO-NOT-PRINT'},
                'crashReporterKey': 'DO-NOT-PRINT', 'faultingThread': 0,
                'threads': [{'frames': [{'symbol': '__pthread_kill'}, {'symbol': 'abort'},
                                        {'symbol': '-[IDSGroupAgent registerAgent]'}]}]}
        a = self.report('a.ips', body, header={'bug_type': '309', 'incident_id': 'one',
                                              'timestamp': '2026-11-27 13:15:10.00 +0800'})
        self.report('a.ips.synced', body, header={'bug_type': '309', 'incident_id': 'one'})
        self.report('b.ips', {**body, 'captureTime': '2026-11-27T05:16:10Z', 'incident': 'two'})
        (self.root / 'broken.ips').write_text('{DO-NOT-PRINT')
        d = self.summary(self.root, a)
        self.assertEqual(d['files'], {'parsed': 3, 'unreadable': 1, 'duplicate': 1, 'matched': 2})
        self.assertEqual(len(d['groups']), 1)
        group, = d['groups']
        self.assertEqual((group['count'], group['stack_site'], group['last']),
                         (2, '-[IDSGroupAgent registerAgent]', '2026-11-27T05:16:10+00:00'))

    def test_jetsam_and_panic_are_not_app_crashes(self):
        self.report('memory.ips', {'processes': [{'name': 'MobileSlideShow', 'rpages': 500}]},
                    header={'bug_type': '298'})
        self.report('panic-full.ips', {'panicString': 'DO-NOT-PRINT'}, header={'bug_type': '210'})
        self.report('analytics-only.ips', {'bug_type': '225'})
        groups = {g['kind']: g for g in self.summary(self.root)['groups']}
        self.assertEqual(set(groups), {'jetsam', 'panic', 'other'})
        self.assertEqual(groups['jetsam']['process'], '(unknown)')
        self.assertEqual(groups['panic']['process'], 'kernel')

    def test_focuses_on_named_process_and_classifies_watchdogs(self):
        photos = {'procName': 'MobileSlideShow', 'termination': {'namespace': 'FRONTBOARD', 'code': '0x8BADF00D'}}
        self.report('photos-watchdog.ips', photos)
        self.report('photos-crash.ips', {'procName': 'MobileSlideShow', 'exception': {'type': 'EXC_BAD_ACCESS'},
                                        'threads': [{'triggered': True, 'frames': [{'symbol': 'initLibrary'}]}]})
        self.report('assetsd-resource.ips', {'procName': 'assetsd', 'exception': {'type': 'EXC_RESOURCE'}})
        self.report('background.ips', {'procName': 'lsd', 'exception': {'type': 'EXC_BREAKPOINT'}})
        result = self.summary('--process', 'mobileslideshow', '--process', 'assetsd', self.root)
        self.assertEqual(result['files']['matched'], 3)
        groups = {g['kind']: g for g in result['groups']}
        self.assertEqual(groups['watchdog']['code'], '0x8badf00d')
        self.assertEqual(groups['crash']['stack_site'], 'initLibrary')
        self.assertEqual(groups['resource']['process'], 'assetsd')


if __name__ == '__main__':
    unittest.main()
