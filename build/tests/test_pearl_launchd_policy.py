#!/usr/bin/env python3
"""Check finite launchd policy merging and its actual RAMFS seed archive."""
import copy
import hashlib
import importlib.util
import os
from pathlib import Path
import plistlib
import stat
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / 'out/pearl/apfs-policy-tests'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


policy = load('pearl_boot_policy_test', ROOT / 'build/pearl-apfs/boot-policy.py')
assembly = load('pearl_policy_seed_test', ROOT / 'build/prepare-ios-root-apfs.py')


class BootPolicyTests(unittest.TestCase):
    def setUp(self):
        WORK.mkdir(parents=True, exist_ok=True)
        self.directory = tempfile.TemporaryDirectory(prefix='case-', dir=WORK)
        self.work = Path(self.directory.name)
        self.nodes = {'': {'path': '', 'mode': stat.S_IFDIR | 0o755,
                          'uid': 0, 'gid': 0, 'size': 0, 'xattrs': [], 'link': ''}}

    def tearDown(self):
        self.directory.cleanup()

    def existing(self, values):
        source = self.work / 'original-disabled.plist'
        data = plistlib.dumps(values, fmt=plistlib.FMT_BINARY)
        source.write_bytes(data)
        self.nodes[policy.POLICY_PATH] = {'path': policy.POLICY_PATH,
            'mode': stat.S_IFREG | 0o644, 'uid': 0, 'gid': 0,
            'size': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
            'source_file': str(source), 'xattrs': [], 'link': ''}
        return source

    def test_exact_labels_and_preservation_without_input_mutation(self):
        previous = {'org.example.keep-disabled': True, 'org.example.keep-enabled': False,
                    'org.example.legacy': {'Disabled': False, 'Reason': 'retained'},
                    'com.apple.CommCenter': False}
        snapshot = copy.deepcopy(previous)
        merged = policy.merge_disabled_state(previous)
        self.assertEqual(previous, snapshot)
        self.assertEqual({key: merged[key] for key in previous if key not in policy.COMMCENTER_LABELS},
                         {key: previous[key] for key in previous if key not in policy.COMMCENTER_LABELS})
        self.assertEqual(set(merged) - set(previous), set(policy.COMMCENTER_LABELS) - set(previous))
        self.assertTrue(all(merged[label] is True for label in policy.COMMCENTER_LABELS))
        self.assertEqual(set(policy.merge_disabled_state({})), set(policy.COMMCENTER_LABELS))

    def test_actual_seed_carries_root_policy_and_keeps_cache_bytes(self):
        source = self.existing({'org.example.stays-enabled': False})
        original = source.read_bytes()
        cache_path = 'System/Library/xpc/launchd.plist'
        self.nodes[cache_path] = {'path': cache_path, 'mode': stat.S_IFREG | 0o644,
                                 'uid': 0, 'gid': 0, 'source_file': str(source),
                                 'size': len(original), 'sha256': hashlib.sha256(original).hexdigest()}
        before_cache = copy.deepcopy(self.nodes[cache_path])
        receipt = policy.apply_commcenter_boot_policy(self.nodes, self.work)
        seed, seed_receipt = assembly.seed_tar(self.nodes, self.work)
        with tarfile.open(seed) as archive:
            info = archive.getmember('db/com.apple.xpc.launchd/disabled.plist')
            self.assertEqual((info.uid, info.gid, info.mode), (0, 0, 0o644))
            values = plistlib.loads(archive.extractfile(info).read())
            self.assertIs(values['org.example.stays-enabled'], False)
            self.assertTrue(all(values[label] is True for label in policy.COMMCENTER_LABELS))
            for name in ('db', 'db/com.apple.xpc.launchd'):
                info = archive.getmember(name)
                self.assertTrue(info.isdir())
                self.assertEqual((info.uid, info.gid, info.mode), (0, 0, 0o755))
        self.assertEqual(self.nodes[cache_path], before_cache)
        self.assertEqual(source.read_bytes(), original)
        self.assertFalse(receipt['hardware_runtime_verified'])
        self.assertFalse(receipt['original_launchd_and_service_cache_modified'])
        self.assertEqual(seed_receipt['launchd_boot_policy']['sha256'],
                         hashlib.sha256(plistlib.dumps(values, fmt=plistlib.FMT_XML, sort_keys=True)).hexdigest())

    def test_seed_has_mcm_parent_directories_without_synthetic_containers(self):
        seed, _ = assembly.seed_tar(self.nodes, self.work)
        with tarfile.open(seed) as archive:
            for name, owner in (('containers/Shared/SystemGroup', 0),
                                ('containers/Data/System', 0),
                                ('containers/Temp', 0),
                                ('containers/Bundle', 33),
                                ('containers/Bundle/Application', 33)):
                entry = archive.getmember(name)
                self.assertTrue(entry.isdir())
                self.assertEqual((entry.uid, entry.gid, entry.mode), (owner, owner, 0o755))
            self.assertFalse(any('systemgroup.com.apple.lsd' in entry.name for entry in archive))
        self.nodes['private/var/containers/Shared'] = {
            'path': 'private/var/containers/Shared', 'mode': stat.S_IFLNK | 0o777,
            'uid': 0, 'gid': 0, 'link': '/outside'}
        before = copy.deepcopy(self.nodes)
        with self.assertRaises(ValueError):
            assembly.add_container_seed(self.nodes)
        self.assertEqual(self.nodes, before)

    def test_unsafe_types_paths_and_size_fail_without_node_changes(self):
        for malformed in ([], {'bad': 1}, {'bad': 'true'}, {'bad': {'Disabled': 1}},
                          {'../service': True}, {'nul\x00label': True}, {'long' * 80: True}):
            with self.subTest(value=repr(malformed)), self.assertRaises(ValueError):
                policy.merge_disabled_state(malformed)
        with self.assertRaises(ValueError):
            policy.merge_disabled_state({str(index): True for index in range(policy.MAX_ENTRIES + 1)})
        self.nodes['private/var/db'] = {'path': 'private/var/db', 'mode': stat.S_IFLNK | 0o777,
                                       'uid': 0, 'gid': 0, 'link': '/elsewhere'}
        previous = copy.deepcopy(self.nodes)
        with self.assertRaises(ValueError):
            policy.apply_commcenter_boot_policy(self.nodes, self.work)
        self.assertEqual(self.nodes, previous)

    def test_existing_state_hash_ownership_and_workspace_are_checked(self):
        source = self.existing({'org.example.original': False})
        self.nodes[policy.POLICY_PATH]['uid'] = 501
        with self.assertRaises(ValueError):
            policy.apply_commcenter_boot_policy(self.nodes, self.work)
        self.nodes[policy.POLICY_PATH]['uid'] = 0
        source.write_bytes(b'changed')
        with self.assertRaises(ValueError):
            policy.apply_commcenter_boot_policy(self.nodes, self.work)
        with self.assertRaises(ValueError):
            policy.apply_commcenter_boot_policy({}, Path('/tmp'))
        (self.work / 'ios-20H392.apfs').touch()
        with self.assertRaises(ValueError):
            policy.apply_commcenter_boot_policy({}, self.work)


if __name__ == '__main__':
    unittest.main()
