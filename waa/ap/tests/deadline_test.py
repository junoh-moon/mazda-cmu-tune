"""Check interval accounting and shared versus reserved verdict handling."""

import os
import unittest
from unittest.mock import patch

import deadline


class Deadline(unittest.TestCase):
    def test_only_the_measured_interval_qualifies(self):
        self.assertTrue(deadline.interval_qualifies("response", 1, .110, .080, .020, .020))
        self.assertFalse(deadline.interval_qualifies("response", 1, .160, .080, .020, .020))

    def test_shared_window_is_attempted_once(self):
        attempts = []
        with patch.dict(os.environ, {"MX5_PHYSICAL_LANE": ""}):
            deadline.physical_attempts("response", lambda n: attempts.append(n) or False)
        self.assertEqual(attempts, [1])

    def test_reserved_lane_retries_and_requires_a_verdict(self):
        attempts = []
        with patch.dict(os.environ, {"MX5_PHYSICAL_LANE": "1"}):
            deadline.physical_attempts("response", lambda n: attempts.append(n) or n == 2)
            self.assertEqual(attempts, [1, 2])
            with self.assertRaisesRegex(AssertionError, "response.*three attempts"):
                deadline.physical_attempts("response", lambda n: False)

    def test_qualified_failure_ends_both_modes(self):
        for lane in ("", "1"):
            attempts = []

            def fail(n):
                attempts.append(n)
                return deadline.physical_deadline("response", n, 2.6, 2.5, .05, .1, 2.5)

            with patch.dict(os.environ, {"MX5_PHYSICAL_LANE": lane}):
                with self.assertRaisesRegex(AssertionError, "physical deadline"):
                    deadline.physical_attempts("response", fail)
            self.assertEqual(attempts, [1])


if __name__ == "__main__":
    unittest.main()
