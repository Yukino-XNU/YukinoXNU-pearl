"""Whole-kernel regression for early logging across loader relocations."""
from pathlib import Path
import hashlib
import json
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[2]


class BootstrapTests(unittest.TestCase):
    def run_kernel(self, batch, physical):
        subprocess.run(["python3", "build/tests/pearl_bootstrap_qemu.py", batch, physical],
                       cwd=ROOT, stdout=subprocess.DEVNULL, check=True, timeout=15)
        report = json.loads((ROOT / f"out/pearl/qemu-native-{batch}-{physical}/result.json").read_text())
        self.assertEqual(report["native_sha256"],
                         hashlib.sha256((ROOT / report["native"]).read_bytes()).hexdigest())
        return report

    def test_frozen_kernels_reproduce_relocation_dependent_pstore_abort(self):
        good = self.run_kernel("83", "0x44000000")
        self.assertTrue(good["stage04"])
        self.assertEqual(good["returncode"], 0)
        for batch in ("83", "86"):
            bad = self.run_kernel(batch, "0x4a000000")
            self.assertFalse(bad["stage04"])
            self.assertIn("STAGE: 0000000000000003 ", bad["output"])
            self.assertIn("...with FAR 0x48120000", bad["first_exception"])
            self.assertIn("Data Abort", bad["first_exception"])
        print("PASS: unmodified83 boots past04 at44000000; relocated83/86 both abort on unmapped48120000 before04")

    def test_current_kernel_reaches_c_with_or_without_pstore_identity_alias(self):
        for physical in ("0x44000000", "0x4a000000"):
            result = self.run_kernel("current", physical)
            self.assertTrue(result["stage04"], result["output"] + result["first_exception"])
            self.assertEqual(result["returncode"], 0)
            self.assertNotIn("Data Abort", result["first_exception"])
            if physical == "0x4a000000":
                self.assertIn("STAGE: 00000000000000fc 0000000048120000 0000000048120000 ", result["output"])
        print("PASS: actual linked current kernel reaches04 at both relocations; absent early sink is skipped without data abort")


if __name__ == "__main__":
    unittest.main()
