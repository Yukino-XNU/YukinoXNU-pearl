"""Do not attribute replayed Metal timings to a current display capture."""
import importlib.util
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('display_sample', ROOT / 'build/pearl-display-sample.py')
sample = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sample)


class DisplaySampleTests(unittest.TestCase):
    def test_timing_window_uses_device_clock_and_elapsed_capture(self):
        rows = [
            {'elapsed': .02, 'response': {'verb': 'UPTIME', 'ns': '1400000000000'}},
            {'elapsed': 20.02, 'response': {'verb': 'UPTIME', 'ns': '1420000000000'}},
            {'elapsed': 30.02, 'response': {'verb': 'DISPREGS'}},
        ]
        window = sample.capture_uptime_window(rows)
        self.assertEqual(window, (1400000000000, 1430000000000))
        # A newly delivered timeline can still describe a commit 20 minutes ago.
        self.assertFalse(sample.phase_in_window({'t': 2000000, 'ctc': 80}, window))
        self.assertTrue(sample.phase_in_window({'t': 14000100, 'ctc': 80}, window))
        # Include a completion within the window whose commit preceded it.
        self.assertTrue(sample.phase_in_window({'t': 13999950, 'ctc': 80}, window))
        self.assertFalse(sample.phase_in_window({'t': 14400000, 'ctc': 80}, window))
        self.assertFalse(sample.phase_in_window({'t': 14000100, 'ctc': -1}, window))
        self.assertFalse(sample.phase_in_window({'ctc': 80}, window))

    def test_missing_clock_never_produces_current_latency(self):
        self.assertIsNone(sample.capture_uptime_window([]))
        self.assertIsNone(sample.capture_uptime_window(
            [{'elapsed': 1, 'response': {'verb': 'DISPREGS'}}]))
        self.assertFalse(sample.phase_in_window({'t': 100, 'ctc': 80}, None))

    def test_blit_summary_deltas(self):
        rows = [
            {'arg': 'blit', 'response': {
                'jobs': '100', 'blit_ns': '500000000', 'blit_max_us': '7500',
                'tail_ns': '100000000', 'tail_max_us': '2000',
                'flush_ns': '300000000', 'flush_max_us': '1500', 'slice_max_us': '6000'}},
            {'arg': 'blit', 'response': {
                'jobs': '200', 'blit_ns': '1100000000', 'blit_max_us': '8200',
                'tail_ns': '220000000', 'tail_max_us': '2400',
                'flush_ns': '700000000', 'flush_max_us': '1800', 'slice_max_us': '6500'}},
        ]
        summary = sample.summarize_blit(rows)
        self.assertEqual(summary['jobs'], 100)
        self.assertAlmostEqual(summary['avg_blit_ms'], 6.0)
        self.assertAlmostEqual(summary['avg_tail_ms'], 1.2)
        self.assertAlmostEqual(summary['avg_flush_work_ms'], 4.0)
        self.assertAlmostEqual(summary['blit_max_ms'], 8.2)
        self.assertAlmostEqual(summary['slice_max_ms'], 6.5)


if __name__ == '__main__':
    unittest.main()
