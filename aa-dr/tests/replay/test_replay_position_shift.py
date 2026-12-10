"""GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md) on the synthetic
drive of test_replay_beta.py, seen by a receiver that reports every fix 1.25 s
late (the age the product takes for a fix whose LDS write time it does not
know). build/replay_beta drives the real pipeline, controller and adapter;
the sent coordinates are compared with where the synthetic car is at the send.
Synthetic data only: not vehicle, phone or DHU evidence.
"""
import json
import math
import os
import struct
import subprocess
import tempfile
import unittest

import test_replay_beta as base

LAG_M = base.GPS_LAG_S * 40.0 / 3.6      # how far the cruising car goes in the receiver's lag


@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built (make test-replay-beta)")
class PositionShiftReplay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-replay-shift-")
        cls.trip = os.path.join(cls.tmp.name, "logs")
        os.mkdir(cls.trip)
        base.write_fixture(cls.trip, gps_lag_s=base.GPS_LAG_S)
        cls.states = base.truth()
        cls.runs = {name: cls.replay(name, *args) for name, args in (
            ("default", ()), ("on", ("--position-shift", "on")), ("off", ("--position-shift", "off")),
            ("no-table", ("--position-shift", "on", "--stale-speed", "off")))}

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def replay(cls, name, *args):
        prefix = os.path.join(cls.tmp.name, name)
        p = subprocess.run([base.TOOL, "--trip", cls.trip, "--real-only", "--check", "--report", prefix + ".json",
                            "--csv", prefix + ".csv", "--payload-out", prefix + ".payload", "--shift-out", prefix + ".shift",
                            "--journal", prefix + ".jsonl"] + list(args),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=300)
        assert p.returncode == 0, p.stderr
        with open(prefix + ".payload") as f:
            sends = [(int(t), int(mode), int(choice), bytes.fromhex(data)) for t, mode, choice, data in map(str.split, f)]
        with open(prefix + ".shift") as f:
            shifts = [tuple(int(x) for x in line.split()) for line in f]
        with open(prefix + ".jsonl") as f:
            journal = f.read()
        with open(prefix + ".json") as f:
            report = json.load(f)
        return dict(sends=sends, shifts=shifts, journal=journal, report=report)

    def error_m(self, send):
        """Distance of the sent place from the car at the send, and how far
        ahead of the car it is along the car's course."""
        t, _, _, data = send
        lat, lon = struct.unpack_from("<ii", data, 8)
        _, want_lat, want_lon, heading, _ = self.states[int(round(t / 1e7))]
        m, p = base.meters_per_degree(want_lat)
        north, east = (lat / 1e7 - want_lat) * m, (lon / 1e7 - want_lon) * p
        h = math.radians(heading)
        return math.hypot(north, east), north * math.cos(h) + east * math.sin(h)

    def fixes(self, run, start, end):
        return [s for s in self.runs[run]["sends"] if s[1] == 1 and start <= s[0] / 1e9 < end]

    def test_default_is_on(self):
        self.assertEqual(self.runs["default"], self.runs["on"])

    def test_a_moving_fix_is_sent_where_the_car_is(self):
        # 40 km/h, straight before and after the curve: the stock fix is
        # 13.9 m behind the car, the moved one is at the car.
        for start, end in ((40, 99), (113, 199)):
            on, off = self.fixes("on", start, end), self.fixes("off", start, end)
            self.assertGreater(len(on), 50)
            self.assertEqual(len(on), len(off))
            for a, b in zip(on, off):
                self.assertEqual(a[2], 9, a)
                self.assertLess(self.error_m(a)[0], 0.5, a)
                self.assertEqual(b[2], 0, b)
                self.assertAlmostEqual(self.error_m(b)[1], -LAG_M, delta=0.5, msg=b)
        # In the 90 degree curve (radius 71 m) the move follows the turn.
        on, off = self.fixes("on", 102, 110), self.fixes("off", 102, 110)
        self.assertEqual(len(on), 8)
        for a, b in zip(on, off):
            self.assertLess(self.error_m(a)[0], 1.0, a)
            self.assertGreater(self.error_m(b)[0], LAG_M - 0.7, b)

    def test_only_the_coordinates_differ_from_off(self):
        on, off = self.runs["on"]["sends"], self.runs["off"]["sends"]
        self.assertEqual([s[:2] for s in on], [s[:2] for s in off])
        self.assertFalse([s for s in off if s[2] == 9])
        moved = 0
        for a, b in zip(on, off):
            if a[2] == 3:
                # A replaced position of the outage: an estimate of its own.
                self.assertEqual(b[2], 3)
                continue
            self.assertEqual(a[3][:8] + a[3][16:], b[3][:8] + b[3][16:], (a, b))   # time, accuracy, speed, bearing ...
            if a[3] != b[3]:
                moved += 1
                self.assertEqual(a[2], 9 if b[2] == 0 else b[2], (a, b))
            else:
                self.assertEqual(a[2], b[2], (a, b))
        self.assertGreater(moved, 150)

    def test_the_outage_starts_and_ends_at_the_car(self):
        # The tunnel (200..225 s, slowing from 40 to 25 km/h): every replaced
        # position follows the car, where the stock-anchored estimate stays
        # the receiver's lag behind.
        errors = {}
        for run in ("on", "off"):
            replaced = [s for s in self.runs[run]["sends"] if s[2] == 3]
            self.assertGreater(len(replaced), 20)
            self.assertTrue(all(base.TUNNEL[0] <= s[0] / 1e9 < base.TUNNEL[1] for s in replaced))
            errors[run] = [self.error_m(s) for s in replaced]
        self.assertLess(max(e for e, _ in errors["on"]), 3.0)
        self.assertLess(max(along for _, along in errors["off"]), -LAG_M + 3.0)
        # The first send of the loss carries the frozen fix, moved as well.
        first = {run: next(s for s in self.runs[run]["sends"] if s[1] == 0) for run in ("on", "off")}
        self.assertEqual((first["on"][2], first["off"][2]), (8, 8))
        self.assertLess(self.error_m(first["on"])[0], 1.5)
        self.assertAlmostEqual(self.error_m(first["off"])[1], -LAG_M - 40.0 / 3.6, delta=1.0)

    def test_the_outage_jump_is_between_sent_places(self):
        # real_outage_list: the jump from the last LOCATION sent in the outage
        # to the fix sent next, as the phone sees it; the distance to that
        # fix's stock coordinates is kept beside it when the fix was moved.
        def apart(a, b):   # drive_record_log.h jump()
            (lat0, lon0), (lat1, lon1) = (tuple(v / 1e7 for v in struct.unpack_from("<ii", s[3], 8)) for s in (a, b))
            m = 6371008.8 * math.pi / 180.0
            return math.hypot((lat1 - lat0) * m, (lon1 - lon0) * m * math.cos(math.radians(0.5 * (lat0 + lat1))))
        ends = {}
        for run in ("on", "off"):
            sends = self.runs[run]["sends"]
            last = max(i for i, s in enumerate(sends) if s[1] == 0)
            ends[run] = sends[last], sends[last + 1]
            outage, = (o for o in self.runs[run]["report"]["real_outage_list"] if o["jump_m"] is not None)
            # An unmoved fix is measured at its decoded position: the sent bytes within their 1e-7 deg step.
            self.assertAlmostEqual(outage["jump_m"], apart(*ends[run]), delta=0.002 if run == "on" else 0.02, msg=run)
            # The summary of the returns is over the same pairs of sends (one
            # here). The distance from the last replaced send to the recorded
            # GPS track at the time of the next send (it moves with the track's
            # timing, not with what was sent) has its own name; return_jump_m
            # is that number under its old name.
            real = self.runs[run]["report"]["real_outages"]
            self.assertEqual(real["return_sent_jump_m"],
                             {"n": 1, "median": outage["jump_m"], "p90": outage["jump_m"], "max": outage["jump_m"]}, run)
            self.assertIsNotNone(real["return_track_error_m"], run)
            self.assertEqual(real["return_track_error_m"], real["return_jump_m"], run)
            if run == "off":
                self.assertNotIn("stock_jump_m", outage)
                continue
            # The returning fix (25 km/h) left moved, 8.7 m ahead of its stock
            # place: the two sent places are the car's way between the sends apart.
            self.assertEqual(ends["on"][1][2], 9)
            way = 25.0 / 3.6 * (ends["on"][1][0] - ends["on"][0][0]) / 1e9
            self.assertAlmostEqual(outage["jump_m"], way, delta=3.0)
        stock = self.runs["off"]["sends"][self.runs["on"]["sends"].index(ends["on"][1])]
        self.assertEqual(stock[:2], ends["on"][1][:2])
        outage, = (o for o in self.runs["on"]["report"]["real_outage_list"] if o["jump_m"] is not None)
        self.assertAlmostEqual(outage["stock_jump_m"], apart(ends["on"][0], stock), delta=0.002)
        self.assertGreater(abs(outage["stock_jump_m"] - outage["jump_m"]), 3.0)

    def test_what_moved_each_send(self):
        # --shift-out: t, mode, class, choice, source (-1: not considered),
        # age ms, why. Cruise: the motion table, with the age the product
        # takes without an LDS write time.
        for run, source in (("on", 1), ("no-table", 2)):
            rows = [r for r in self.runs[run]["shifts"] if r[1] == 1 and 40 <= r[0] / 1e9 < 199]
            self.assertGreater(len(rows), 150)
            for r in rows:
                self.assertEqual((r[2], r[3], r[4]), (2, 9, source), r)
                self.assertAlmostEqual(r[5], 1000 * base.GPS_LAG_S, delta=20, msg=r)
        self.assertEqual({r[4] for r in self.runs["off"]["shifts"]}, {-1})
        # Without the motion table (no stale-speed candidate) the fix's own
        # GPS speed moves it: as good on a steady straight.
        for s in self.fixes("no-table", 40, 99):
            self.assertLess(self.error_m(s)[0], 1.0, s)
        # A replaced position is advanced by the age of its estimate.
        replaced = [r for r in self.runs["on"]["shifts"] if r[3] == 3]
        self.assertTrue(replaced and all(r[4] == 4 and r[5] <= 1000 for r in replaced), replaced[:3])

    def test_summary_counts(self):
        def summary(run):
            rows = [json.loads(line) for line in self.runs[run]["journal"].splitlines() if '"kind":"beta_summary"' in line]
            self.assertTrue(rows)
            return rows[-1]
        on = summary("on")
        sends = self.runs["on"]["sends"]
        moved = sum(1 for s in sends if s[2] == 9)
        self.assertEqual(on["position_shift"][:2], [moved, 0])
        by_source = [sum(1 for r in self.runs["on"]["shifts"] if r[4] == k) for k in (1, 2, 3, 4)]
        self.assertEqual(on["position_shift"][2:], by_source)
        self.assertNotIn("position_shift", summary("off"))
        self.assertNotIn("position_shift", self.runs["off"]["journal"])


if __name__ == "__main__":
    unittest.main()
