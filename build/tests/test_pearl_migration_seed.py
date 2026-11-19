"""Check the APFS boot seed against the established HFS migration contract."""
import importlib.util
import json
from pathlib import Path
import plistlib
import stat
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(result)
    return result


class MigrationSeedTest(unittest.TestCase):
    def test_actual_boot_tar_matches_hfs_anyhost_and_currenthost_state(self):
        apfs = module('migration_apfs_builder', ROOT/'build/prepare-ios-root-apfs.py')
        hfs = module('migration_hfs_builder', ROOT/'build/prepare-ios-root.py')
        identity = module('migration_identity', ROOT/'build/ios-identity.py')
        pin = json.loads((ROOT/'ipsw/source.json').read_text())
        manifest = ROOT/'ipsw/extracted'/pin['build']/'BuildManifest.plist'
        host_uuid = identity.platform_uuid(manifest, pin)
        verified = {'firmware': pin, 'platform_uuid': host_uuid}
        with tempfile.TemporaryDirectory(prefix='migration-seed-', dir=ROOT/'out/pearl') as directory:
            work = Path(directory)
            legacy = {}
            expected_paths = hfs.migration_state(legacy, pin['build'], host_uuid, work/'hfs')
            nodes = {}
            apfs.add_directory(nodes, '', 0, 0, 0o755)
            state = apfs.add_gui_seed(nodes, work/'apfs', verified)
            seed, _ = apfs.seed_tar(nodes, work/'apfs')
            self.assertEqual(set(state['preference_paths']), {p.lstrip('/') for p in expected_paths})
            self.assertEqual(len(expected_paths), 3)
            with tarfile.open(seed) as archive:
                for path in expected_paths:
                    with self.subTest(path=path):
                        row = nodes[path.lstrip('/')]
                        self.assertEqual((row['uid'], row['gid'], row['mode']),
                                         (501, 501, stat.S_IFREG | 0o600))
                        item = archive.getmember(path.removeprefix('/private/var/'))
                        self.assertEqual((item.uid, item.gid, item.mode), (501, 501, 0o600))
                        actual = plistlib.loads(archive.extractfile(item).read())
                        expected = plistlib.loads(Path(legacy[path][5]).read_bytes())
                        self.assertEqual(actual, expected)
                directory_entry = archive.getmember('mobile/Library/Preferences/ByHost')
                self.assertEqual((directory_entry.uid, directory_entry.gid, directory_entry.mode),
                                 (501, 501, 0o755))
                disabled = plistlib.loads(archive.extractfile('db/com.apple.xpc.launchd/disabled.plist').read())
                self.assertTrue(disabled['com.apple.CommCenter'])
                self.assertTrue(disabled['com.apple.CommCenterMobileHelper'])
                self.assertTrue(disabled['com.apple.CommCenterRootHelper'])


if __name__ == '__main__':
    unittest.main()
