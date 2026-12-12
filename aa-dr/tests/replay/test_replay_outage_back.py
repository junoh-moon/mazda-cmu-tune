"""The later GPS reference R_back per outage (wheel-scale SPEC A3) in the
build/replay_beta report: real_outage_back and real_outage_back_summary, on
SYNTHETIC drives written by test_replay_beta.py. The drive: 40 km/h from
15 s on, the shared fixture route (one 90 degree curve at 100-110 s, then
straight south), every fix with its LDS write time (lds_wait_s 0.65 s, so
each fix shows where the car was 1.25 s before its POSITION) and its
send-time class FIX as the row's last key, as runtime.cpp writes it.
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

LDS_WAIT_S = 0.65
END = 260.0
SHORT = (200.0, 225.0)  # 25 s of GPS mode 0
LONG = (200.0, 245.0)   # 45 s: a long outage (>= 40 s)
KV_40 = 1.00456         # the scorer's reference scale at 40 km/h (ex2.py kv)

# The report of today (before real_outage_back): every top-level key, in
# order, with its JSON type on the SHORT drive.
OLD_KEYS = [
    ("tool", str), ("schema", int), ("domain", str), ("note", str), ("input", dict), ("config", dict),
    ("windows", dict), ("replaced_sends", int), ("replaced_with_gps", int), ("coverage", type(None)),
    ("position_error_m", dict), ("speed_error_vs_wheel_mps", dict), ("speed_error_vs_gps_kmh", dict),
    ("bearing_error_deg", dict), ("first_replacement_after_outage_start_s", dict), ("longest_engaged_s", float),
    ("engaged_exits", dict), ("never_engaged", dict), ("mode0_original_reasons", dict), ("recorded_classes", dict),
    ("no_fix_speed_error_vs_wheel_mps", dict), ("beta_transitions", list), ("reverse_latch", dict),
    ("real_outages", dict), ("real_outage_list", list), ("wheel_scale", dict), ("worst_margin", list),
    ("violations", list), ("violation_count", int), ("check", str)]
OLD_OUTAGE_KEYS = ["loss_s", "duration_s", "jump_m", "cross_m", "map", "wheel_steps", "gyro_steps", "tight_steps",
                   "stock_jump_m"]
ENTRY_KEYS = ["loss_s", "dur_s", "nrep", "long", "dloss_m", "e_back_al_m", "e_back_cr_m", "e_back_spread_m",
              "src_n", "r5_al_m", "r4_al_m", "b_m", "src_gap_n"]
SUMMARY_KEYS = ["n_all", "n_long", "rback_n_all", "rback_n_long", "rback_median_abs_al_m_all",
                "rback_median_abs_al_m_long", "ahead5_all", "ahead5_long", "r5_n", "r5_backward5_all",
                "r5_backward5_long", "first_fix_median_abs_al_m_all", "first_fix_median_abs_al_m_long",
                "src_gap_n_all", "src_gap_n_long", "rback_gap_unscored_all", "rback_gap_unscored_long"]


def speed40(t):
    """km/h: up to 40 at 4 km/h per s, then 40 to the end (also in the tunnel)."""
    if t < 5:
        return 0.0
    if t < 15:
        return 4.0 * (t - 5)
    return 40.0


def ns(t):
    return int(round(t * 1e9))


def fix_T(hook_s):
    """The scorer's fix time of a FIX polled at hook_s (ex2.py track): its LDS
    latitude write time minus the receiver's 0.60 s, in the same arithmetic."""
    return ns(hook_s - LDS_WAIT_S) * 1e-9 - 0.60


def state_at(states, t):
    """The fixture truth at t (linear between its 10 ms states)."""
    i = int(t / 0.01)
    a, b = states[i], states[i + 1]
    f = (t - a[0]) / (b[0] - a[0])
    return a[1] + f * (b[1] - a[1]), a[2] + f * (b[2] - a[2]), a[3]


def mark_fix_class(directory):
    """Append "class": 2 (adapter POSITION_FIX) to every FIX POSITION row of
    the trace, the last key as in runtime.cpp format_observation; the shared
    fixture writes no class."""
    path = os.path.join(directory, "trace.0.jsonl")
    with open(path) as f:
        lines = f.read().splitlines(True)
    for i, line in enumerate(lines):
        row = json.loads(line)
        if row.get("kind") == "position" and row["mode"] == 1 and row["utc_s"]:
            row["class"] = 2
            lines[i] = json.dumps(row, separators=(",", ":")) + "\n"
    with open(path, "w") as f:
        f.writelines(lines)


def drop_wheels(start, end):
    """A drive edit: the wheel samples recorded in [start, end) s removed, so
    the wheel record has one gap of end - start + 0.1 s (10 Hz)."""
    def edit(directory):
        path = os.path.join(directory, "trace.0.jsonl")
        with open(path) as f:
            rows = [json.loads(line) for line in f]
        for row in rows:
            if row.get("kind") == "motion_batch":
                row["events"] = [e for e in row["events"] if not (e[0] == 1 and ns(start) <= e[2] < ns(end))]
        with open(path, "w") as f:
            for row in rows:
                f.write(json.dumps(row, separators=(",", ":")) + "\n")
    return edit


def last_send_along(sends):
    """t_last and the along-track error (m) of the outage's last replaced send
    against the fixture truth then."""
    j = [i for i, x in enumerate(sends) if x[1] == 0][-1]
    t_last, lat, lon = sends[j][0], sends[j][3], sends[j][4]
    tlat, tlon, heading = state_at(base.truth(speed40, END), t_last)
    m, p = base.meters_per_degree(base.LAT0)
    h = math.radians(heading)
    return t_last, (lat - tlat) * m * math.cos(h) + (lon - tlon) * p * math.sin(h)


def source_fix_times(window):
    """The scorer's source fixes: every quality fix 5-20 s after the first
    fix after the return (that first fix has no quality triplet)."""
    hooks = [k + 0.37 for k in range(2, int(END)) if k + 0.37 >= window[1]]
    T1 = fix_T(hooks[0])
    return [fix_T(t) for t in hooks[1:-1] if T1 + 5 <= fix_T(t) <= T1 + 20]


def median(xs):
    xs = sorted(xs)
    n = len(xs)
    return xs[n // 2] if n % 2 else 0.5 * (xs[n // 2 - 1] + xs[n // 2])


@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built (make test-replay-beta)")
class OutageBackReplay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-replay-back-")
        cls.short = cls.run_drive("short", SHORT)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def run_drive(cls, name, window, edit=None, fix_class=True):
        d = os.path.join(cls.tmp.name, name)
        os.mkdir(d)
        base.write_fixture(d, speed=speed40, window=window, end=END, lds_wait_s=LDS_WAIT_S)
        if fix_class:
            mark_fix_class(d)
        if edit:
            edit(d)
        report, payload = os.path.join(d, "report.json"), os.path.join(d, "payload.txt")
        p = subprocess.run([base.TOOL, "--trip", d, "--real-only", "--report", report, "--payload-out", payload],
                           capture_output=True, text=True)
        if p.returncode != 0:
            raise AssertionError(p.stderr)
        with open(report) as f:
            r = json.load(f)
        sends = []
        with open(payload) as f:
            for line in f:
                s = line.split()
                lat, lon = struct.unpack_from("<ii", bytes.fromhex(s[3]), 8)
                sends.append((int(s[0]) * 1e-9, int(s[1]), int(s[2]), lat / 1e7, lon / 1e7))
        return r, sends

    def test_keys_present_and_old_keys_kept(self):
        r, _ = self.short
        keys = list(r)
        old = [k for k, _ in OLD_KEYS]
        self.assertEqual([k for k in keys if k in old], old)
        for k, kind in OLD_KEYS:
            self.assertIsInstance(r[k], kind, k)
        self.assertEqual(list(r["real_outage_list"][0]), OLD_OUTAGE_KEYS)
        at = keys.index("real_outage_list")
        self.assertEqual(keys[at + 1:at + 3], ["real_outage_back", "real_outage_back_summary"])
        self.assertEqual(len(r["real_outage_back"]), 1)
        self.assertEqual(list(r["real_outage_back"][0]), ENTRY_KEYS)
        self.assertEqual(list(r["real_outage_back_summary"]), SUMMARY_KEYS)

    def test_back_reference_on_straight_road(self):
        r, sends = self.short
        s = r["real_outage_back_summary"]
        self.assertEqual((s["n_all"], s["n_long"], s["rback_n_all"]), (1, 0, 1))
        e = r["real_outage_back"][0]
        self.assertEqual(e["long"], 0)
        self.assertGreaterEqual(e["src_n"], 3)
        # The last replaced send of the outage, against the fixture truth then.
        lost = [i for i, x in enumerate(sends) if x[1] == 0]
        j = lost[-1]
        self.assertEqual(sends[j][2], 3)
        self.assertEqual(sends[j + 1][1], 1)
        t_last, lat, lon = sends[j][0], sends[j][3], sends[j][4]
        states = base.truth(speed40, END)
        tlat, tlon, heading = state_at(states, t_last)
        m, p = base.meters_per_degree(base.LAT0)
        h = math.radians(heading)
        along = (lat - tlat) * m * math.cos(h) + (lon - tlon) * p * math.sin(h)
        # The source fixes: every quality fix 5-20 s after the first fix
        # after the return (the first post fix has no quality triplet).
        hooks = [k + 0.37 for k in range(2, int(END)) if k + 0.37 >= SHORT[1]]
        T1 = fix_T(hooks[0])
        src = [fix_T(t) for t in hooks[1:-1] if T1 + 5 <= fix_T(t) <= T1 + 20]
        self.assertEqual(e["src_n"], len(src))
        v = 40 / 3.6
        closed = median([along - v * (1 - KV_40) * (T - t_last) for T in src])
        self.assertAlmostEqual(e["e_back_al_m"], closed, delta=0.05)
        self.assertAlmostEqual(s["rback_median_abs_al_m_all"], abs(closed), delta=0.05)
        self.assertEqual(s["ahead5_all"], 0)

    def test_long_outage_counted(self):
        r, _ = self.run_drive("long", LONG)
        s = r["real_outage_back_summary"]
        self.assertEqual((s["n_all"], s["n_long"]), (1, 1))
        self.assertEqual(s["rback_n_long"], 1)
        self.assertEqual(r["real_outage_back"][0]["long"], 1)
        self.assertIsNotNone(s["rback_median_abs_al_m_long"])

    def test_rows_without_class_give_no_reference(self):
        """POSITION rows without the recorded class (journals from before the
        key) hold no valid fix, as in the study scorer: the outage is still
        listed and R5 still measured, but there is no reference."""
        r, _ = self.run_drive("noclass", SHORT, fix_class=False)
        e = r["real_outage_back"][0]
        self.assertEqual([e[k] for k in ("e_back_al_m", "src_n", "r4_al_m", "b_m")], [None] * 4)
        self.assertIsNotNone(e["r5_al_m"])
        s = r["real_outage_back_summary"]
        self.assertEqual((s["n_all"], s["rback_n_all"], s["r5_n"]), (1, 0, 1))

    def test_r5_backward(self):
        """The first fix after the return 6 m back along the road: the screen
        jumps 6 m backward against the wheel distance."""
        first = ns(next(k + 0.37 for k in range(2, int(END)) if k + 0.37 >= SHORT[1]))

        def shift_first_fix(d):
            states = base.truth(speed40, END)
            m, p = base.meters_per_degree(base.LAT0)
            path = os.path.join(d, "trace.0.jsonl")
            with open(path) as f:
                lines = f.read().splitlines(True)
            call = None
            for i, line in enumerate(lines):
                row = json.loads(line)
                if row.get("kind") == "position" and row["mono_ns"] == first:
                    h = math.radians(row["heading"])
                    row["lat"] -= 6 * math.cos(h) / m
                    row["lon"] -= 6 * math.sin(h) / p
                    call, lat, lon = row["call"], row["lat"], row["lon"]
                elif row.get("kind") == "send" and row["call"] == call:
                    b = bytearray(bytes.fromhex(row["original_hex"]))
                    struct.pack_into("<ii", b, 8, int(round(lat * 1e7)), int(round(lon * 1e7)))
                    row["original_hex"] = b.hex()
                else:
                    continue
                lines[i] = json.dumps(row, separators=(",", ":")) + "\n"
            self.assertIsNotNone(call)
            with open(path, "w") as f:
                f.writelines(lines)

        r, _ = self.run_drive("r5", SHORT, shift_first_fix)
        b = self.short[0]
        self.assertEqual(b["real_outage_back_summary"]["r5_backward5_all"], 0)
        s = r["real_outage_back_summary"]
        self.assertEqual((s["r5_n"], s["r5_backward5_all"], s["r5_backward5_long"]), (1, 1, 0))
        self.assertAlmostEqual(r["real_outage_back"][0]["r5_al_m"] - b["real_outage_back"][0]["r5_al_m"], -6.0,
                               delta=0.2)

    def test_wheel_gap_before_every_reference(self):
        """Review round 1 (Task 13): the wheel record lost from 226 s to just
        before 227 s, after the return. Every source fix lies past the gap, so
        no walk back has its full wheel distance from the last send: the
        outage is reported unscored. Before the fix it scored E_back_al
        -11.7 m (1.1 s at 40 km/h missing from every walk), against +0.58 m
        without the gap."""
        r, sends = self.run_drive("gap_all", SHORT, drop_wheels(226.0, 227.0))
        e, s = r["real_outage_back"][0], r["real_outage_back_summary"]
        b, base_sends = self.short[0]["real_outage_back"][0], self.short[1]
        self.assertIsNone(e["e_back_al_m"])
        self.assertEqual([x for x in sends if x[1] == 0][-1], [x for x in base_sends if x[1] == 0][-1])
        self.assertEqual((b["src_gap_n"], self.short[0]["real_outage_back_summary"]["rback_gap_unscored_all"]), (0, 0))
        self.assertEqual(e["src_n"], b["src_n"])
        self.assertEqual(e["src_gap_n"], e["src_n"])
        self.assertEqual([e[k] for k in ("e_back_cr_m", "e_back_spread_m", "b_m")], [None] * 3)
        self.assertEqual((e["r5_al_m"], e["r4_al_m"]), (b["r5_al_m"], b["r4_al_m"]))  # the return is before the gap
        self.assertEqual((s["n_all"], s["rback_n_all"], s["rback_gap_unscored_all"], s["rback_gap_unscored_long"],
                          s["src_gap_n_all"], s["src_gap_n_long"]), (1, 0, 1, 0, e["src_n"], 0))
        self.assertIsNone(s["rback_median_abs_al_m_all"])

    def test_wheel_gap_inside_reference_window(self):
        """A gap from 238 s to just before 239 s: the source fixes before it
        keep their full wheel distance and score the outage; the later ones
        are dropped and counted."""
        r, sends = self.run_drive("gap_late", SHORT, drop_wheels(238.0, 239.0))
        e, s = r["real_outage_back"][0], r["real_outage_back_summary"]
        src = source_fix_times(SHORT)
        # The wheel samples on either side of the gap are at 237.903 s and
        # 239.003 s: a fix time up to 238.403 s keeps its wheel distance
        # (within the 0.5 s hold), none falls in [238.403, 239.003).
        kept = [T for T in src if T < 238.403]
        self.assertEqual((e["src_n"], e["src_gap_n"], len(kept)), (len(src), len(src) - len(kept), 10))
        t_last, along = last_send_along(sends)
        v = 40 / 3.6
        closed = median([along - v * (1 - KV_40) * (T - t_last) for T in kept])
        self.assertAlmostEqual(e["e_back_al_m"], closed, delta=0.05)
        self.assertEqual((s["rback_n_all"], s["rback_gap_unscored_all"], s["src_gap_n_all"]),
                         (1, 0, len(src) - len(kept)))


if __name__ == "__main__":
    unittest.main()
