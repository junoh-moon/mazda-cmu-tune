"""Check physical verdict policy independently of machine speed."""

from contextlib import redirect_stdout
import io
import os
import operator
import time
import unittest
from unittest.mock import patch

import physical_timing


class Deadline(unittest.TestCase):
    def run_score(self, lane, disturbances, values):
        attempts = []
        output = io.StringIO()

        def measure(window):
            index = len(attempts)
            attempts.append(index)
            window.score("response seconds", values[index], 1, operator.lt, watch=disturbances[index])

        with patch.dict(os.environ, {"MX5_PHYSICAL_LANE": lane}), redirect_stdout(output), \
                patch.object(physical_timing.Attempt, "disturbance", side_effect=lambda watch: watch):
            try:
                physical_timing.physical_attempts(measure)
            except AssertionError as exc:
                return attempts, output.getvalue(), str(exc)
        return attempts, output.getvalue(), ""

    def test_run_queue_excludes_monitoring_threads(self):
        with physical_timing.Watch() as watch:
            time.sleep(.025)
        observer_tids = {str(thread.native_id) for thread in watch.threads}
        measured_tids = {tid for tid, _ in watch.waits}
        self.assertFalse(observer_tids & measured_tids, "monitor threads are not on the scored chain")

    def test_shared_reports_overage_without_failing(self):
        attempts, output, error = self.run_score("", [""], [2])
        self.assertEqual(attempts, [0])
        self.assertIn("PHYSICAL not-judged response seconds 2 < 1", output)
        self.assertEqual(error, "")

    def test_shared_also_reports_in_bound_score(self):
        _, output, error = self.run_score("", [""], [0.5])
        self.assertIn("PHYSICAL ok response seconds 0.5 < 1", output)
        self.assertEqual(error, "")

    def test_lane_passes_even_with_disturbance(self):
        attempts, _, error = self.run_score("1", ["canary"], [0.5])
        self.assertEqual((attempts, error), ([0], ""))

    def test_lane_retries_disturbed_overage(self):
        attempts, output, error = self.run_score("1", ["canary", ""], [2, 0.5])
        self.assertEqual((attempts, error), ([0, 1], ""))
        self.assertIn("PHYSICAL retry", output)

    def test_lane_fails_clean_overage_on_first_attempt(self):
        attempts, _, error = self.run_score("1", [""], [2])
        self.assertEqual(attempts, [0])
        self.assertEqual(error, "physical verdict failed: response seconds 2 < 1")

    def test_lane_names_three_disturbed_failures(self):
        attempts, _, error = self.run_score("1", ["canary"] * 3, [2] * 3)
        self.assertEqual(attempts, [0, 1, 2])
        self.assertEqual(error, "physical verdict undecided on all three attempts: response seconds")


if __name__ == "__main__":
    unittest.main()
