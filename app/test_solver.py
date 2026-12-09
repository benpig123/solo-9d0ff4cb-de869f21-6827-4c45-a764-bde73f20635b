"""Acceptance tests for the water-hammer solver (run with: python -I -m unittest).

Covers the numerical requirements in the task statement:
  * tc = 0.5, C = 0.5: h(t=1) ~ 0.76746, h(t=4) ~ -0.72249 (|err| <= 0.002)
  * tc = 0.5, C = 0 (removed): h(t=1) = 1, h(t=4) = -1 (|err| <= 0.002)
  * tc = 0.5, C = 1e-6 vs removed: pointwise difference <= 0.002
  * output grid: t in [0, 4], step 1/128, 513 samples
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from solver import OUTPUT_DT, SAMPLES, T_END, simulate  # noqa: E402

TOL = 0.002


def idx(t):
    return round(t / OUTPUT_DT)


class OutputShapeTests(unittest.TestCase):
    def test_grid(self):
        out = simulate(0.5, 0.5)
        self.assertEqual(len(out["times"]), SAMPLES)
        self.assertEqual(len(out["pressure"]), SAMPLES)
        self.assertEqual(len(out["volume_change"]), SAMPLES)
        self.assertAlmostEqual(out["times"][0], 0.0)
        self.assertAlmostEqual(out["times"][-1], T_END)
        self.assertAlmostEqual(out["times"][1] - out["times"][0], OUTPUT_DT)

    def test_initial_conditions(self):
        out = simulate(0.5, 0.5)
        self.assertEqual(out["pressure"][0], 0.0)
        self.assertEqual(out["volume_change"][0], 0.0)


class BenchmarkTests(unittest.TestCase):
    def test_with_accumulator(self):
        out = simulate(0.5, 0.5)
        self.assertLessEqual(abs(out["pressure"][idx(1.0)] - 0.76746), TOL)
        self.assertLessEqual(abs(out["pressure"][idx(4.0)] - (-0.72249)), TOL)

    def test_accumulator_removed(self):
        out = simulate(0.5, 0.0)
        self.assertLessEqual(abs(out["pressure"][idx(1.0)] - 1.0), TOL)
        self.assertLessEqual(abs(out["pressure"][idx(4.0)] - (-1.0)), TOL)
        # without compliance the stored volume stays zero
        self.assertTrue(all(v == 0.0 for v in out["volume_change"]))

    def test_tiny_compliance_matches_removed_pointwise(self):
        ref = simulate(0.5, 0.0)
        tiny = simulate(0.5, 1e-6)
        worst = max(abs(a - b) for a, b in zip(ref["pressure"], tiny["pressure"]))
        self.assertLessEqual(worst, TOL)

    def test_volume_equals_compliance_times_pressure(self):
        out = simulate(0.5, 0.5)
        for h, v in zip(out["pressure"], out["volume_change"]):
            self.assertAlmostEqual(v, 0.5 * h, places=12)

    def test_max_reading_reported(self):
        out = simulate(0.5, 0.5)
        self.assertAlmostEqual(out["max_pressure_reading"],
                               max(abs(h) for h in out["pressure"]), places=12)

    def test_other_closure_times_stay_bounded_and_symmetric_removed(self):
        for tc in (0.25, 0.5, 1.0):
            out = simulate(tc, 0.0)
            # frictionless, no accumulator: classic +/-1 Joukowsky swing
            self.assertAlmostEqual(out["max_pressure_reading"], 1.0, places=6)
            self.assertLessEqual(abs(out["pressure"][idx(4.0)] - (-1.0)), TOL)


if __name__ == "__main__":
    unittest.main(verbosity=2)
