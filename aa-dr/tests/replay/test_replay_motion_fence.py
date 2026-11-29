"""--motion-fence runtime of build/replay_beta: the runtime's MODEL session/bus fence for wheel and yaw.

On the car (runtime.cpp drain_motion) a wheel or yaw event the session/bus
fence does not admit never reaches the pipeline; the raw wheel watch still
sees it. A late AA session after unobserved driving (2026-11-22 upload,
boot 68: a wireless session 409 s into the boot after 753 m) therefore
leaves the MODEL with 0 m at the session start. The replay reproduces that
only with --motion-fence runtime (the default feeds every recorded event).

SYNTHETIC garage chain (tests/replay/test_replay_g3_garage.py boot A, then a
variant of its boot B): the recorded shadow_session/shadow_bus rows close the
bus until SESSION_S (a CHANGED boundary then admits input) and the collector
rows before SESSION_S are dropped (no LOCATION send before the session).
  still: boot B stands until the session, as in the garage test.
  moved: boot B rolls 6 m with an 86 deg turn at 15-18 s, before the
         session, and stands again at it.
Synthetic receipt-time data only: not vehicle, phone or DHU evidence.
"""
import json
import math
import os
import shutil
import subprocess
import tempfile
import unittest

import test_replay_beta as base
import test_replay_g3_garage as garage

SESSION_S = 35.0
ROLL = (15.0, 18.0)       # 7.2 km/h (2 m/s): 6 m, turning 0.5 rad/s: 86 deg


def speed_moved(t):
    return 7.2 if ROLL[0] <= t < ROLL[1] else garage.speed_b(t)


def yaw_moved(t):
    return 0.5 if ROLL[0] <= t < ROLL[1] else garage.yaw_b(t)


def boundary(kind, t, available, reset=False):
    ns = int(round(t * 1e9))
    return json.dumps(dict(kind=kind, mono_ns=ns, domain="model", assist_ready=False, reset=reset,
                           input_available=available, raw_since_ns=ns), separators=(",", ":")) + "\n"


def late_session(trip):
    """The bus fence closed until SESSION_S; no POSITION/SEND before it."""
    with open(os.path.join(trip, "trace.0.jsonl"), "a") as f:
        f.write(boundary("shadow_session", 0.6, True))
        f.write(boundary("shadow_bus", 0.6, False))
        f.write(boundary("shadow_bus", SESSION_S, True, reset=True))
    path = os.path.join(trip, "collector.0.jsonl")
    with open(path) as f:
        lines = f.readlines()
    with open(path, "w") as f:
        for line in lines:
            r = json.loads(line)
            if r.get("kind") != "position_poll" or r["receipt_ns"] >= int(SESSION_S * 1e9):
                f.write(line)


@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built")
class MotionFence(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-motion-fence-")
        root = cls.tmp.name
        trip_a = os.path.join(root, "a")
        os.mkdir(trip_a)
        states_a = garage.write_trip(trip_a, garage.BOOT_A, garage.speed_a, garage.yaw_a, 90.0, garage.A_END, 0.0,
                                     garage.A_LOST, reverse_at=((12.0, 1), (12.1, 0)))
        cls.park_heading = states_a[-1][3]
        cls.trips = {}
        for name, speed, yaw in (("still", garage.speed_b, garage.yaw_b), ("moved", speed_moved, yaw_moved)):
            trip = os.path.join(root, name)
            os.mkdir(trip)
            garage.write_trip(trip, garage.BOOT_B, speed, yaw, cls.park_heading, garage.B_END, garage.B_EXIT, None,
                              lat0=states_a[-1][1], lon0=states_a[-1][2], utc0=1700003600)
            late_session(trip)
            cls.trips[name] = trip
        # Boot A's garage record and token, the store every boot-B run starts from.
        cls.store_a = os.path.join(root, "store-a")
        os.mkdir(cls.store_a)
        cls.replay(trip_a, cls.store_a, os.path.join(root, "a-run"), "feed")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def replay(cls, trip, store, prefix, fence, garage_on=True):
        p = subprocess.run(
            [base.TOOL, "--trip", trip, "--real-only", "--report", prefix + ".json", "--g3", "on",
             "--g3-store", store, "--g3-garage", "on" if garage_on else "off", "--g3-send", "on",
             "--g3-out", prefix + ".g3.jsonl", "--g3-send-out", prefix + ".sends.jsonl", "--motion-fence", fence],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=600)
        assert p.returncode == 0, p.stderr
        return dict(g3=garage.rows(prefix + ".g3.jsonl"), sends=garage.rows(prefix + ".sends.jsonl"))

    def boot_b(self, name, fence, garage_on=True):
        root = self.tmp.name
        store = os.path.join(root, "store-%s-%s-%d" % (name, fence, garage_on))
        shutil.copytree(self.store_a, store)
        return self.replay(self.trips[name], store, os.path.join(root, "%s-%s-%d" % (name, fence, garage_on)), fence,
                        garage_on)

    @staticmethod
    def first(out):
        return [r for r in out["g3"] if r["kind"] == "g3_first" and r["event"] == "start"][0]

    def test_fenced_motion_does_not_reach_the_pipeline(self):
        # Feeding as recorded integrates the pre-session roll; the fence does not.
        self.assertGreater(self.first(self.boot_b("moved", "feed", False))["m_b"], 5.5)
        self.assertEqual(self.first(self.boot_b("moved", "runtime", False))["m_b"], 0.0)

    # G3 moved_before_session (runtime/g3_heading.h G3_PRE_SESSION_*).
    def test_moved_before_the_session_refuses_the_carried_heading(self):
        b = self.boot_b("moved", "runtime")
        loaded = [r for r in b["g3"] if r["kind"] == "g3_store" and r["event"] == "loaded"]
        self.assertEqual([(r["g3"], r["reason"]) for r in loaded], [("CARRIED", "chain_depart")])
        checked = [r for r in b["g3"] if r["kind"] == "g3_store" and r.get("reason") == "moved_before_session"]
        self.assertEqual(len(checked), 1, b["g3"])
        self.assertEqual((checked[0]["g3"], checked[0]["why"], checked[0]["m_b"]), ("REJECTED", "moved", 0.0))
        self.assertLess(checked[0]["mono_ns"], int(SESSION_S * 1e9))   # at 2 m, before the session
        first = self.first(b)
        self.assertEqual((first["g3"], first["reason"]), ("REJECTED", "moved_before_session"))
        self.assertGreater(first["m_pre"], 5.5)
        self.assertLess(first["m_pre"], 6.5)
        self.assertFalse([s for s in b["sends"] if s["choice"] == 6 or s.get("g3_bearing")])
        self.assertFalse([r for r in b["g3"] if r["kind"] == "g3_send" and r["event"] == "start"])

    def test_standing_before_the_session_still_sends_the_heading(self):
        b = self.boot_b("still", "runtime")
        first = self.first(b)
        self.assertEqual((first["g3"], first["reason"], first["m_pre"]), ("CARRIED", "chain_depart", 0.0))
        self.assertFalse([r for r in b["g3"] if r.get("reason") == "moved_before_session"])
        overlaid = [s for s in b["sends"] if s.get("g3_bearing")]
        self.assertGreaterEqual(len(overlaid), 1, b["g3"])
        for s in overlaid:
            self.assertLess(s["t_ns"], int(garage.B_EXIT * 1e9))


if __name__ == "__main__":
    unittest.main()
