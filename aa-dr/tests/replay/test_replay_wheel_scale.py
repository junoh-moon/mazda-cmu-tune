"""Self-learning wheel scale (validation/WHEEL_SCALE_2026-12-11.md) in
build/replay_beta: the learner, the store carried between runs, and the
synthetic wheel factor, on SYNTHETIC drives written by test_replay_beta.py.
The learning drive: about 8 km at 72 km/h on the shared fixture route (one
90 degree curve), every fix with its LDS write time (lds_wait_s 0.65 s) and
wheels that read 1 % slow, a 20 s stop at about 3 km, a 40 s GPS outage soon
after the stop and then about 4 km more (5 km of learning evidence come only
after the outage). Synthetic data only: not vehicle, phone or DHU evidence.
"""
import json
import math
import os
import struct
import subprocess
import tempfile
import unittest
import zlib

import test_replay_beta as base

CRUISE = 72.0
STOP = (170.0, 190.0)       # standing still
OUTAGE = (210.0, 250.0)     # GPS mode 0
END = 445.0
PARK = (455.0, 465.0)       # the chain fixture parks at the end


def speed_at(t, park=False):
    """km/h: up to 72 at 2 m/s2, the stop, 72 again; with park, a final stop."""
    if t < 5:
        return 0.0
    if t < 15:
        return 7.2 * (t - 5)
    if t < STOP[0] - 10:
        return CRUISE
    if t < STOP[0]:
        return CRUISE - 7.2 * (t - STOP[0] + 10)
    if t < STOP[1]:
        return 0.0
    if t < STOP[1] + 10:
        return 7.2 * (t - STOP[1])
    if park and t >= PARK[0]:
        return 0.0
    if park and t >= PARK[0] - 10:
        return CRUISE - 7.2 * (t - PARK[0] + 10)
    return CRUISE


def store_line(k_ppm, sg_dm=0, sw_dm=0, writes=0):
    """A wheel-scale.v1 line; the CRC covers the bytes before the space that
    precedes it (ruling T4-e)."""
    body = "MX5WS 1 %d %d %d %d" % (k_ppm, sg_dm, sw_dm, writes)
    return "%s %08x\n" % (body, zlib.crc32(body.encode()) & 0xFFFFFFFF)


@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built (make test-replay-beta)")
class WheelScaleReplay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-replay-ws-")

        def fixture(name, **kw):
            d = os.path.join(cls.tmp.name, name)
            os.mkdir(d)
            base.write_fixture(d, **kw)
            return d
        cls.base_trip = fixture("base")
        drive = dict(speed=speed_at, window=OUTAGE, end=END, lds_wait_s=0.65)
        cls.trip = fixture("drive", wheel_gain=1 / 1.01, **drive)
        cls.gain1_trip = fixture("gain1", **drive)
        cls.park_trip = fixture("park", wheel_gain=1 / 1.01, **dict(
            drive, speed=lambda t: speed_at(t, park=True), end=PARK[1]))
        cls.runs = 0

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def replay(self, *args, trip=None):
        type(self).runs += 1
        prefix = os.path.join(self.tmp.name, "run%d" % self.runs)
        p = subprocess.run([base.TOOL, "--trip", self.trip if trip is None else trip, "--real-only",
                            "--report", prefix + ".json", "--csv", prefix + ".csv",
                            "--payload-out", prefix + ".payload", "--record-out", prefix + ".rec",
                            "--journal", prefix + ".jsonl"] + list(args),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=300)
        self.assertEqual(p.returncode, 0, p.stderr)
        out = {}
        for key in ("csv", "payload", "rec"):
            with open(prefix + "." + key) as f:
                out[key] = f.read()
        with open(prefix + ".json") as f:
            out["report"] = json.load(f)
        with open(prefix + ".jsonl") as f:
            out["rows"] = [r for r in map(json.loads, f) if r.get("kind") == "wheel_scale"]
        out["sends"] = [line.split() for line in out["payload"].splitlines()]
        return out

    def store(self, content=None):
        d = tempfile.mkdtemp(dir=self.tmp.name)
        if content is not None:
            with open(os.path.join(d, "wheel-scale.v1"), "w") as f:
                f.write(content)
        return d

    def start(self, run):
        rows = [r for r in run["rows"] if r["event"] == "start"]
        self.assertEqual(len(rows), 1, run["rows"])
        return rows[0]

    def test_off_matches_without_option_on_base_fixture(self):
        # No LDS write times: every fix is untimed, k stays 1.000 (and below
        # 5 km of evidence it would not move anyway).
        off = self.replay("--wheel-scale", "off", trip=self.base_trip)
        on = self.replay("--wheel-scale", "on", trip=self.base_trip)
        for key in ("payload", "csv", "rec"):
            self.assertEqual(off[key], on[key], key)
        self.assertGreater(len(on["sends"]), 200)
        self.assertNotIn("wheel_scale", off["report"])
        self.assertEqual(on["report"]["wheel_scale"]["k_end"], 1.0)
        self.assertEqual(off["rows"], [])

    def test_learns_ratio(self):
        ws = self.replay()["report"]["wheel_scale"]
        self.assertEqual(ws["load"], "missing")
        self.assertEqual(ws["k_start"], 1.0)
        self.assertAlmostEqual(ws["k_end"], 1.01, delta=0.001)
        self.assertGreaterEqual(ws["blocks"]["merged"], 5)
        self.assertEqual(len(ws["pairs"]), 12)
        self.assertGreater(ws["accepted_m"], 5000)
        self.assertAlmostEqual(ws["accepted_m"], ws["pairs"][0] * 20 / 1.01, delta=ws["pairs"][0] * 0.1)

    def test_store_written_once_at_stop(self):
        d = self.store()
        run = self.replay("--wheel-scale-store", d)
        stores = [r for r in run["rows"] if r["event"] == "store"]
        written = [r for r in stores if r["result"] == "written"]
        self.assertEqual(len(written), 1, stores)
        self.assertEqual(written[0]["sync"], 0)
        self.assertTrue(STOP[0] + 5 <= written[0]["t_ns"] / 1e9 < STOP[1], written)
        for r in stores:  # no store row while the wheels move
            self.assertEqual(speed_at(r["t_ns"] / 1e9), 0.0, r)
        self.assertEqual(run["report"]["wheel_scale"]["writes"], 1)
        self.assertEqual(run["report"]["wheel_scale"]["store_failed"], 0)
        again = self.start(self.replay("--wheel-scale-store", d))
        self.assertEqual(again["load"], "ok")
        self.assertEqual(again["writes"], 1)

    def test_on_changes_only_replacements(self):
        # k = 1.02 with no evidence carried: no detector, and k does not move
        # before 5 km of this run's evidence (after the outage).
        on = self.replay("--wheel-scale-store", self.store(store_line(1020000)))
        off = self.replay("--wheel-scale", "off")
        self.assertEqual(self.start(on)["load"], "ok")
        self.assertEqual(on["report"]["wheel_scale"]["k_start"], 1.02)
        keep = lambda run: [s for s in run["sends"] if s[2] not in ("3", "8")]
        self.assertEqual(keep(on), keep(off))
        self.assertEqual(len(on["sends"]), len(off["sends"]))

        def replaced_m(run):
            rows = [s for s in run["sends"] if s[2] == "3" and OUTAGE[0] <= int(s[0]) / 1e9 < OUTAGE[1]]
            self.assertGreater(len(rows), 30)
            (lat0, lon0), (lat1, lon1) = (struct.unpack_from("<ii", bytes.fromhex(s[3]), 8) for s in (rows[0], rows[-1]))
            m, p = base.meters_per_degree(lat0 / 1e7)
            return (rows[0][0], rows[-1][0]), math.hypot((lat1 - lat0) / 1e7 * m, (lon1 - lon0) / 1e7 * p)
        span_on, d_on = replaced_m(on)
        span_off, d_off = replaced_m(off)
        self.assertEqual(span_on, span_off)
        self.assertAlmostEqual(d_on / d_off, 1.02, delta=0.003)

    def test_chain_carry(self):
        # The chain fixture parks at the end: the last stop stores the state
        # the run ended with.
        d = self.store()
        first = self.replay("--wheel-scale-store", d, trip=self.park_trip)["report"]["wheel_scale"]
        self.assertAlmostEqual(first["k_end"], 1.01, delta=0.001)
        second = self.replay("--wheel-scale-store", d, trip=self.park_trip)
        self.assertEqual(self.start(second)["load"], "ok")
        self.assertEqual(second["report"]["wheel_scale"]["load"], "ok")
        self.assertAlmostEqual(second["report"]["wheel_scale"]["k_start"], first["k_end"], delta=1e-6)

    def test_bad_store_starts_at_one(self):
        good = store_line(1010000, 101000, 100000, 3)
        corrupt = good.replace(" 1010000 ", " 1010001 ")
        for content, load in ((corrupt, "corrupt"), (store_line(1031000), "range"), (None, "missing")):
            with self.subTest(load=load):
                run = self.replay("--wheel-scale-store", self.store(content), trip=self.base_trip)
                row = self.start(run)
                self.assertEqual(row["load"], load)
                self.assertEqual(row["k"], 1.0)
                self.assertEqual(run["report"]["wheel_scale"]["k_start"], 1.0)
        self.assertEqual(self.start(self.replay("--wheel-scale-store", self.store(good),
                                                trip=self.base_trip))["load"], "ok")

    def test_position_shift_off_still_learns(self):
        ws = self.replay("--position-shift", "off", "--wheel-scale", "on")["report"]["wheel_scale"]
        self.assertAlmostEqual(ws["k_end"], 1.01, delta=0.001)

    def test_wheel_factor(self):
        plain = self.replay()
        self.assertEqual(self.replay("--wheel-factor", "1.0")["payload"], plain["payload"])
        ws = self.replay("--wheel-factor", "0.98", trip=self.gain1_trip)["report"]["wheel_scale"]
        self.assertAlmostEqual(ws["k_end"], 1 / 0.98, delta=0.002)
        for bad in ("0.89", "1.11", "x"):
            p = subprocess.run([base.TOOL, "--trip", self.trip, "--wheel-factor", bad],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
            self.assertEqual(p.returncode, 2, bad)


if __name__ == "__main__":
    unittest.main()
