#!/usr/bin/env python3
"""Check targeted cache changes using the captured original a3 launchd jobs."""
import copy
import importlib.util
from pathlib import Path
import plistlib
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('pearl_startup_trace_test', ROOT / 'build/pearl-startup-trace/prepare.py')
trace = importlib.util.module_from_spec(spec)
spec.loader.exec_module(trace)


class StartupTraceTests(unittest.TestCase):
    def test_actual_cache_merge_preserves_services_arguments_and_existing_dylibs(self):
        path = ROOT / 'out/pearl/apfs-a3-work/system/System/Library/xpc/launchd.plist'
        cache = plistlib.loads(path.read_bytes())
        key = next(iter(trace.JOBS))
        cache['LaunchDaemons'][key]['EnvironmentVariables'] = {'KEEP': 'yes', 'DYLD_INSERT_LIBRARIES': '/usr/lib/retained.dylib'}
        before = copy.deepcopy(cache)
        original = plistlib.dumps(cache)
        revised = trace.augment_launchd_cache(original)
        after = plistlib.loads(revised)
        for name in trace.JOBS:
            job = after['LaunchDaemons'][name]
            self.assertIn(trace.LIBRARY, job['EnvironmentVariables']['DYLD_INSERT_LIBRARIES'].split(':'))
            self.assertEqual(job['ProgramArguments'], before['LaunchDaemons'][name]['ProgramArguments'])
            self.assertEqual(job['MachServices'] if 'MachServices' in job else None,
                             before['LaunchDaemons'][name].get('MachServices'))
        self.assertEqual(after['LaunchDaemons'][key]['EnvironmentVariables']['KEEP'], 'yes')
        self.assertIn('/usr/lib/retained.dylib', after['LaunchDaemons'][key]['EnvironmentVariables']['DYLD_INSERT_LIBRARIES'])
        restored = copy.deepcopy(after)
        for name in trace.JOBS:
            restored['LaunchDaemons'][name] = before['LaunchDaemons'][name]
        self.assertEqual(restored, before)
        self.assertEqual(plistlib.loads(trace.augment_launchd_cache(revised)), after)

    def test_wrong_service_or_environment_rejected(self):
        for change in ('identity', 'environment'):
            cache = plistlib.loads((ROOT / 'out/pearl/apfs-a3-work/system/System/Library/xpc/launchd.plist').read_bytes())
            job = cache['LaunchDaemons'][next(iter(trace.JOBS))]
            if change == 'identity': job['ProgramArguments'] = ['/wrong/program']
            else: job['EnvironmentVariables'] = []
            with self.subTest(change=change), self.assertRaises(ValueError):
                trace.augment_launchd_cache(plistlib.dumps(cache))


if __name__ == '__main__': unittest.main()
