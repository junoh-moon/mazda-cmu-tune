"""G3 garage chain across an upgrade INSTALL (validation/G3_INSTALL_KEEP_2026-11-25.md).

The car log of 2026-11-24 (boots 68 -> 69-72 -> 73): a drive ends with a
parked S record in a garage, the next boots only stand there (the ignition
on, no wheel motion, no GPS), an upgrade INSTALL runs in one of them, and the
drive after it leaves the garage. Before this change the INSTALL removed the
previous-product-boot token, so the drive got no garage heading
(CARRIED_UNVERIFIED not_prev_boot) although nothing had moved the car.

SYNTHETIC journals in the vehicle format (no position or identifier of the
car log): boot A is the garage drive of test_replay_g3_garage, the standing
boots S1 and S2 have every wheel at exactly zero and only NO_FIX polls, boot B
is that test's garage exit. build/replay_beta replays every boot with ONE
store directory (the real G3 tracker, store thread, token and send window);
between S2 and B the REAL install.sh (synthetic packaging fixture, --mode=BETA
over an earlier installation, boot id = S2) runs on that store directory's
token, worker-boot file and record.
Negative cases: S2 rolled 3 m (token and departure mark of S2), first install,
a bundle with another record format, a token of another boot, an install in a
boot whose worker did not run.
Synthetic receipt-time data only: not vehicle, phone or DHU evidence.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

import test_replay_beta as base
import test_replay_g3_garage as garage

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "packaging"))
import test_synthetic_install  # noqa: E402

BOOT_S1 = "00000000-0000-4000-8000-0000000000e1"
BOOT_S2 = "00000000-0000-4000-8000-0000000000e2"
BOOT_S3 = "00000000-0000-4000-8000-0000000000e3"   # a boot whose worker never ran
BOOT_X = "00000000-0000-4000-8000-0000000000e9"
STAND_END = 60.0
FILES = ("g3-last-start", "g3-worker-boot", "g3-heading.v1")


def replay(trip, store, prefix):
    p = subprocess.run(
        [base.TOOL, "--trip", trip, "--real-only", "--report", prefix + ".json", "--csv", prefix + ".csv",
         "--journal", prefix + ".jsonl", "--g3", "on", "--g3-store", store, "--g3-garage", "on",
         "--g3-send", "on", "--g3-out", prefix + ".g3.jsonl", "--g3-send-out", prefix + ".sends.jsonl"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=600)
    assert p.returncode == 0, p.stderr
    return dict(g3=garage.rows(prefix + ".g3.jsonl"), sends=garage.rows(prefix + ".sends.jsonl"))


def read(store, name):
    path = os.path.join(store, name)
    return open(path).read() if os.path.exists(path) else None


def install(store, boot, first=False, record_version=None):
    """The real install.sh (BETA, persistent) in boot `boot` over the store's G3 files."""
    fx = test_synthetic_install.SyntheticPackagingTests()
    fx.setUp()
    try:
        fx.run_script("install.sh", "--mode=BETA")              # the installation to upgrade
        (fx.root / "proc/sys/kernel/random/boot_id").write_text(boot + "\n")
        logs = fx.root / "data_persist/mx5-aa-dr/logs"
        for name in FILES:
            if (logs / name).exists():
                (logs / name).unlink()
            if os.path.exists(os.path.join(store, name)):
                shutil.copyfile(os.path.join(store, name), str(logs / name))
        if first:
            (fx.root / "data_persist/mx5-aa-dr/installed.txt").unlink()
        if record_version is not None:
            common = fx.bundle / "common.sh"
            text = common.read_text()
            assert "\nG3_RECORD_VERSION=1\n" in text
            common.write_text(text.replace("\nG3_RECORD_VERSION=1\n", "\nG3_RECORD_VERSION=%d\n" % record_version))
        out = fx.run_script("install.sh", "--mode=BETA").stdout
        for name in FILES:
            target = os.path.join(store, name)
            if (logs / name).exists():
                shutil.copyfile(str(logs / name), target)
            elif os.path.exists(target):
                os.unlink(target)
        return out
    finally:
        fx.doCleanups()


def loaded(run):
    return [(r["g3"], r["reason"], r["prev"]) for r in run["g3"] if r["kind"] == "g3_store" and
            r["event"] in ("loaded", "missing", "rejected")]


@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built")
class G3InstallChainReplay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-g3-install-")
        root = cls.tmp.name
        trips = {}
        for name in ("a", "s1", "s2", "s2moved", "b"):
            trips[name] = os.path.join(root, name)
            os.mkdir(trips[name])
        states_a = garage.write_trip(trips["a"], garage.BOOT_A, garage.speed_a, garage.yaw_a, 90.0, garage.A_END,
                                     0.0, garage.A_LOST, reverse_at=((12.0, 1), (12.1, 0)))
        park = states_a[-1]
        stand = dict(lat0=park[1], lon0=park[2], utc0=1700001800)
        zero = lambda t: 0.0
        garage.write_trip(trips["s1"], BOOT_S1, zero, zero, park[3], STAND_END, 1e9, None, **stand)
        garage.write_trip(trips["s2"], BOOT_S2, zero, zero, park[3], STAND_END, 1e9, None, **stand)
        # S2 rolls 3 m at 2 km/h (20-25.4 s) without turning.
        roll = lambda t: 2.0 if 20.0 <= t < 25.4 else 0.0
        garage.write_trip(trips["s2moved"], BOOT_S2, roll, zero, park[3], STAND_END, 1e9, None, **stand)
        cls.states_b = garage.write_trip(trips["b"], garage.BOOT_B, garage.speed_b, garage.yaw_b, park[3],
                                         garage.B_END, garage.B_EXIT, None, lat0=park[1], lon0=park[2],
                                         utc0=1700003600)
        # The common chain: A drives and parks, S1 and S2 stand.
        chain = os.path.join(root, "store-chain")
        os.mkdir(chain)
        cls.a = replay(trips["a"], chain, os.path.join(root, "a"))
        cls.record_a = read(chain, "g3-heading.v1")
        cls.s1 = replay(trips["s1"], chain, os.path.join(root, "s1"))
        cls.token_s1 = read(chain, "g3-last-start")
        before_s2 = os.path.join(root, "store-before-s2")
        shutil.copytree(chain, before_s2)
        cls.s2 = replay(trips["s2"], chain, os.path.join(root, "s2"))
        cls.after_s2 = dict((name, read(chain, name)) for name in FILES)
        cls.runs = {}
        variants = {
            "keep": dict(),
            "first": dict(first=True),
            "format": dict(record_version=2),
            "other_token": dict(token=BOOT_X),
            "no_worker": dict(boot=BOOT_S3),
            "moved": dict(moved=True),
        }
        for name, v in variants.items():
            store = os.path.join(root, "store-" + name)
            if v.get("moved"):
                shutil.copytree(before_s2, store)
                cls.s2moved = replay(trips["s2moved"], store, os.path.join(root, "s2moved"))
                cls.after_s2moved = dict((n, read(store, n)) for n in FILES)
            else:
                shutil.copytree(chain, store)
            if v.get("token"):
                with open(os.path.join(store, "g3-last-start"), "w") as f:
                    f.write("mx5g3start 1 %s\n" % v["token"])
            out = install(store, v.get("boot", BOOT_S2), first=v.get("first", False),
                          record_version=v.get("record_version"))
            token = read(store, "g3-last-start")
            run = replay(trips["b"], store, os.path.join(root, "b-" + name))
            cls.runs[name] = dict(out=out, token=token, b=run)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_the_standing_boots_leave_the_drive_token(self):
        self.assertEqual(self.record_a.split()[3:6], [garage.BOOT_A, "S", "7"])
        self.assertEqual(loaded(self.s1), [("CARRIED", "chain_depart", garage.BOOT_A[:8])])
        self.assertEqual(loaded(self.s2), [("CARRIED", "chain_depart", garage.BOOT_A[:8])])
        self.assertEqual(self.token_s1, "mx5g3start 1 %s\n" % garage.BOOT_A)
        self.assertEqual(self.after_s2["g3-last-start"], "mx5g3start 1 %s\n" % garage.BOOT_A)
        self.assertEqual(self.after_s2["g3-worker-boot"], "mx5g3worker 1 %s\n" % BOOT_S2)
        self.assertEqual(self.after_s2["g3-heading.v1"], self.record_a)       # no write while standing
        for run in (self.s1, self.s2):
            self.assertFalse([r for r in run["g3"] if r["kind"] == "g3_store" and r["event"] in ("token", "written")])

    def test_upgrade_install_keeps_the_chain_and_the_exit_gets_the_heading(self):
        keep = self.runs["keep"]
        self.assertIn("Kept the garage heading chain", keep["out"])
        self.assertEqual(keep["token"], "mx5g3start 1 %s\n" % garage.BOOT_A)
        b = keep["b"]
        self.assertEqual(loaded(b), [("CARRIED", "chain_depart", garage.BOOT_A[:8])])
        start = [r for r in b["g3"] if r["kind"] == "g3_send" and r["event"] == "start"]
        self.assertEqual(len(start), 1)
        overlaid = [s for s in b["sends"] if s.get("g3_bearing")]
        self.assertGreaterEqual(len(overlaid), 1, b["g3"])
        for s in overlaid:
            err = garage.wrap180(s["sent"][1] / 1e6 - self.states_b[int(round(s["t_ns"] / 1e9 / 0.01))][3])
            self.assertLess(abs(err), 5.0, s)

    def assert_refused(self, name, reason="not_prev_boot", prev="none"):
        run = self.runs[name]
        self.assertNotIn("Kept the garage heading chain", run["out"])
        self.assertIsNone(run["token"])
        b = run["b"]
        self.assertEqual(loaded(b)[0][1:], (reason, prev))
        self.assertNotEqual(loaded(b)[0][0], "CARRIED")
        self.assertFalse([s for s in b["sends"] if s["choice"] == 6 or s.get("g3_bearing")])
        self.assertFalse([r for r in b["g3"] if r["kind"] == "g3_send" and r["event"] == "start"])

    def test_first_install_removes_the_token(self):
        self.assert_refused("first")

    def test_another_record_format_removes_the_token(self):
        self.assert_refused("format")

    def test_a_token_of_another_boot_is_removed(self):
        self.assert_refused("other_token")

    def test_an_install_in_a_boot_whose_worker_did_not_run_removes_the_token(self):
        self.assert_refused("no_worker")

    def test_motion_since_the_record_removes_the_token(self):
        # S2 rolled 3 m: its own token (moved) landed and the record on disk is
        # S2's (the departure mark, then its own parked S after the roll); the
        # install removes the token and B carries nothing.
        self.assertEqual(self.after_s2moved["g3-last-start"], "mx5g3start 1 %s\n" % BOOT_S2)
        self.assertEqual(self.after_s2moved["g3-heading.v1"].split()[3], BOOT_S2)
        marks = [r for r in self.s2moved["g3"] if r["kind"] == "g3_store" and r["event"] == "written" and r["st"] == "M"]
        self.assertEqual(len(marks), 1)
        run = self.runs["moved"]
        self.assertNotIn("Kept the garage heading chain", run["out"])
        self.assertIsNone(run["token"])
        self.assertNotEqual(loaded(run["b"])[0][0], "CARRIED")
        self.assertFalse([s for s in run["b"]["sends"] if s["choice"] == 6 or s.get("g3_bearing")])


if __name__ == "__main__":
    unittest.main()
