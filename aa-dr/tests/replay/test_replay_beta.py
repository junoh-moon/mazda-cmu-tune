"""BETA replay harness checks on a SYNTHETIC journal (no private trip data).

The fixture is generated here: a known drive (acceleration, straight
cruise, one curve, a 25 s tunnel with a deceleration and GPS mode 0, GPS
return) written as trace.0.jsonl motion_batch rows and collector.0.jsonl
position_poll rows in the vehicle journal format. build/replay_beta then
drives the real Pipeline, BetaController/bridge and adapter with a fake OEM
send. Synthetic receipt-time data only: not vehicle, phone or DHU evidence.
"""
import csv
import gzip
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

BUILD = os.environ.get("MX5DR_TEST_BUILD", os.path.join(os.path.dirname(__file__), "..", "..", "build"))
TOOL = os.path.join(BUILD, "replay_beta")
BOOT = "00000000-0000-4000-8000-0000000000b7"
YAW_RAD_PER_COUNT = -0.000658615  # research_model_profile()
LAT0, LON0 = 35.0, 135.0
TUNNEL = (200.0, 225.0)
NO_FIX_END = 30.0  # polls before this are NO_FIX (mode 1, utc_s 0, stored fix)
END = 260.0


def speed_kmh(t):
    if t < 5:
        return 0.0
    if t < 15:
        return 4.0 * (t - 5)
    if TUNNEL[0] + 5 <= t < TUNNEL[0] + 15:
        return 40.0 - 1.5 * (t - TUNNEL[0] - 5)  # decelerates 40 -> 25 in the tunnel
    if t >= TUNNEL[0] + 15:
        return 25.0
    return 40.0


def yaw_rate(t):
    # A 90 degree right curve between 100 and 110 s (clockwise is positive).
    return math.pi / 2 / 10 if 100 <= t < 110 else 0.0


# v1.0.7 (validation/WHEEL_HEADING_V107_2026-11-08.md): in a GPS outage BETA
# turns with the front wheels (slot 0 - slot 1, 1.50 m track, eps fallback
# -0.055 %), so the synthetic wheels report the same turn as the yaw.
WHEEL_TRACK_M, WHEEL_EPS = 1.50, -0.00055


def wheel_raws(kmh, rate):
    """Four VIM wheel raws (0.01 km/h + 10000) for a car at kmh turning at rate rad/s."""
    raw = int(round(kmh * 100 + 10000))
    if kmh <= 0:
        return [raw] * 4
    d = (rate * WHEEL_TRACK_M + WHEEL_EPS * kmh / 3.6) * 3.6 * 100  # front difference, raw counts
    front = int(round(raw + d / 2))
    return [front, front - int(round(d)), raw, raw]


def meters_per_degree(lat):
    m = 111132.954 - 559.822 * math.cos(2 * math.radians(lat))
    p = 111412.84 * math.cos(math.radians(lat))
    return m, p


def truth(speed=speed_kmh, end=END):
    """Integrated truth at 10 ms: list of (t, lat, lon, heading_deg, kmh)."""
    out, north, east, heading, dt = [], 0.0, 0.0, math.radians(90), 0.01
    for i in range(int(end / dt) + 1):
        t = i * dt
        m, p = meters_per_degree(LAT0)
        out.append((t, LAT0 + north / m, LON0 + east / p, math.degrees(heading) % 360, speed(t)))
        v = speed(t) / 3.6
        mid = heading + yaw_rate(t) * dt / 2
        north += v * math.cos(mid) * dt
        east += v * math.sin(mid) * dt
        heading += yaw_rate(t) * dt
    return out


# What the product takes as the age of a fix whose LDS write time it does not
# know (adapter.h GPS_LAG_DEFAULT_NS; validation/GPS_LAG_SHIFT_2026-12-11.md).
GPS_LAG_S = 1.25


def original_hex(poll, t):
    """The OEM LOCATION bytes of a poll (replay_beta synth_original)."""
    b = bytearray(b"\xa5" * 48)
    ms = int(round(t * 1e9)) // 1000000
    struct.pack_into("<Q", b, 0, poll["utc_s"] * 1000 + ms % 1000 if poll["utc_s"] else ms)
    struct.pack_into("<ii", b, 8, int(round(poll["lat"] * 1e7)), int(round(poll["lon"] * 1e7)))
    b[16] = 1 if poll["mode"] else 0
    struct.pack_into("<I", b, 20, 5000 if poll["mode"] else 0)
    b[24], b[32], b[40] = 1, 1, 1
    struct.pack_into("<i", b, 28, 0)
    struct.pack_into("<I", b, 36, int(round(max(0.0, poll["kmh"] / 3.6) * 1000)))
    struct.pack_into("<I", b, 44, int(round(poll["heading"] % 360 * 1e6)))
    return b.hex()


def adapter_rows(call, t, poll, lds_wait_s):
    """The adapter POSITION and LOCATION send rows of a poll (runtime.cpp
    format_observation). A FIX carries the LDS association whose fields were
    written lds_wait_s before the POSITION hook."""
    ns = lambda s: int(round(s * 1e9))
    fix = poll["mode"] == 1 and poll["utc_s"] != 0
    accuracy = 1.0 if poll["mode"] else 99.0
    row = {"kind": "position", "call": call, "generation": 1, "mono_ns": ns(t), "mode": poll["mode"],
           "utc_s": poll["utc_s"], "lat": poll["lat"], "lon": poll["lon"], "heading": poll["heading"],
           "kmh": poll["kmh"], "altitude_m": 0, "horizontal": accuracy, "vertical": accuracy, "reason": 0,
           "request": {"result": "ok" if fix else "not_found"}}
    if fix:
        written = ns(t - lds_wait_s)
        row["lds_association"] = {
            "result": "matched_locked_for_send", "stage": "locked_for_send", "call": call, "generation": 1,
            "revision": 1, "layout": 3, "source_instance": 1, "record_sequence": call,
            "locked_observed_ns": ns(t) - 10000000, "map_loss_epoch": 0, "cache_lifetime": 1,
            "write_sequence": call, "request": [call, 1], "worker": [1, 1], "fields": [[call, written]] * 9,
            "heading_presence": "present", "heading_rmc_status": "a"}
    send = {"kind": "send", "call": call, "mono_ns": ns(t) + 1000000, "type": 1, "length": 48,
            "original_hex": original_hex(poll, t)}
    return "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in (row, send))


def write_fixture(directory, tunnel=True, speed=speed_kmh, window=TUNNEL, end=END, yaw_end=None, gps_lag_s=0.0,
                  lds_wait_s=None, wheel_gain=1.0, yaw_offset=0.0, gear=True):
    """yaw_end: the yaw stream stops after this time (ignition off) while the
    wheel stream goes on to `end`. gps_lag_s: every poll reports where the car
    was that long ago, as the real receiver does (0: a receiver without lag,
    the fixture the pins of the other features were measured on).
    lds_wait_s: the trace also has the adapter POSITION and send rows of every
    poll, each FIX with an LDS latitude write lds_wait_s before the POSITION,
    and the fix lags by the receiver's 0.60 s plus that wait (gps_lag_s then
    does not apply). wheel_gain: the wheels report the speed times this.
    yaw_offset: the yaw stream reads that many counts above the fixed zero,
    moving and standing alike. gear=False: no REVERSE message at all, so BETA's
    heading rests on the assumed forward state for the whole drive."""
    if lds_wait_s is not None:
        gps_lag_s = 0.60 + lds_wait_s
    states = truth(speed, end)
    ns = lambda t: int(round(t * 1e9))
    with open(os.path.join(directory, "trace.0.jsonl"), "w") as f:
        f.write(json.dumps({"kind": "boot", "schema": 1, "pid": 1, "mono_ns": ns(0.5), "boot_id": BOOT,
                            "mode": 5, "assist_ready": False}, separators=(",", ":")) + "\n")
        events, seq = [], 0
        for k in range(100, int(end * 10) + 1):  # 10 Hz from 10.0 s
            t = k / 10.0 + 0.003
            if gear and k in (120, 121):
                # Change-only REVERSE messages while the yaw stream runs: reverse
                # then forward, so the producer has been seen leaving reverse
                # (BETA_DECISIONS 3.4; a single forward message no longer seeds
                # BETA). A REVERSE queued before the first yaw window would be
                # dropped by the MISSING_SENSOR reset and never latch.
                seq += 1
                events.append([3, seq, ns(t - 0.05), 0, 0, 0, 0, 0, 0, 1 if k == 120 else 0])
            kmh = speed(t)
            seq += 1
            events.append([1, seq, ns(t), 0] + wheel_raws(kmh * wheel_gain, yaw_rate(t)) + [0, 0])
            if yaw_end is not None and t > yaw_end:
                continue
            seq += 1
            # The yaw callback at t closes the mean window that began 100 ms earlier.
            # Straight is the fixed BETA yaw zero 2048 (BETA_DECISIONS 3.5).
            mean = 2048 + yaw_offset + yaw_rate(t - 0.05) / YAW_RAD_PER_COUNT
            events.append([2, seq, ns(t + 0.001), 0, int(round(5 * mean)), 0, 0, 0, 5, 0])
        for i in range(0, len(events), 20):
            f.write(json.dumps({"kind": "motion_batch", "schema": 1, "epoch": 77,
                                "producer_time_status": "unknown", "events": events[i:i + 20]},
                               separators=(",", ":")) + "\n")
    with open(os.path.join(directory, "collector.0.jsonl"), "w") as f:
        f.write(json.dumps({"stream": "collector", "kind": "collector_boot", "schema": 1, "boot_id": BOOT},
                           separators=(",", ":")) + "\n")
        frozen, polls = None, []
        for k in range(2, int(end)):
            t = k + 0.37
            s = states[max(0, int(round((t - gps_lag_s) / 0.01)))]
            row = {"stream": "collector", "kind": "position_poll", "receipt_ns": ns(t), "mode": 1,
                   "utc_s": 1700000000 + k, "lat": s[1], "lon": s[2], "heading": round(s[3], 1),
                   "kmh": round(s[4]), "request_provenance": False}
            if t < NO_FIX_END:
                # No fix since boot (shadow.5): mode 1, utc_s 0 and a stored
                # stale fix about 300 m away, while the car already moves.
                row.update(utc_s=0, lat=LAT0 + 0.0027, lon=LON0, heading=335, kmh=4)
            elif tunnel and window[0] <= t < window[1]:
                row = dict(frozen, receipt_ns=ns(t), mode=0)
            else:
                frozen = row
            f.write(json.dumps(row, separators=(",", ":")) + "\n")
            polls.append((t, row))
    if lds_wait_s is not None:
        with open(os.path.join(directory, "trace.0.jsonl"), "a") as f:
            for call, (t, row) in enumerate(polls, 1):
                f.write(adapter_rows(call, t, row, lds_wait_s))


@unittest.skipUnless(os.access(TOOL, os.X_OK), "build/replay_beta not built (make test-replay-beta)")
class ReplayBetaSynthetic(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-replay-beta-")
        cls.trip = os.path.join(cls.tmp.name, "logs")
        os.mkdir(cls.trip)
        write_fixture(cls.trip)
        # The same drive seen by a receiver that lags like the real one.
        cls.lag_trip = os.path.join(cls.tmp.name, "lag-logs")
        os.mkdir(cls.lag_trip)
        write_fixture(cls.lag_trip, gps_lag_s=GPS_LAG_S)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_tool(self, *args, expect=0, trip=None):
        report = os.path.join(self.tmp.name, "report.json")
        rows = os.path.join(self.tmp.name, "sends.csv")
        p = subprocess.run([TOOL, "--trip", self.trip if trip is None else trip, "--report", report, "--csv", rows] + list(args),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=300)
        self.assertEqual(p.returncode, expect, p.stderr)
        with open(report) as f:
            data = json.load(f)
        with open(rows) as f:
            sends = list(csv.DictReader(f))
        return data, sends, p.stderr

    def test_pseudo_outage_sweep_passes_check(self):
        # The product default moves every fix to the present (GPS lag shift), so
        # the drive is the one a lagging receiver reports: on the receiver
        # without lag the estimate would turn GPS_LAG_S late in the curve.
        r, sends, _ = self.run_tool("--sweep", "20:190:5", "--durations", "10,30,60", "--check", trip=self.lag_trip)
        self.assertEqual(r["check"], "pass")
        self.assertEqual(r["windows"]["crashed"], 0)
        self.assertGreaterEqual(r["windows"]["engaged"], 40)
        self.assertGreater(r["replaced_with_gps"], 300)
        self.assertGreaterEqual(r["coverage"], 0.95)
        self.assertLess(r["position_error_m"]["all"]["p90"], 10.0)
        # G1: the replaced speed is the wheel speed (scale error only).
        self.assertLess(r["speed_error_vs_wheel_mps"]["max"], 0.6)
        # G2: travel bearing from the anchor course and yaw.
        self.assertLess(r["bearing_error_deg"]["all"]["p90"], 3.0)
        # Tunnel mode (v1.0.0-beta.6): the 60 s limit no longer ends an outage;
        # a pseudo outage (at most 60 s) can run into the recorded tunnel, so the
        # longest engaged window is bounded by their union, not by 60 s.
        self.assertGreater(r["longest_engaged_s"], 60.0)
        self.assertLessEqual(r["longest_engaged_s"], 60.0 + (TUNNEL[1] - TUNNEL[0]))
        for row in sends:
            if int(row["window"]) >= 0:
                self.assertGreaterEqual(float(row["entry_kmh"]), 0)
            if row["choice"] == "3":
                self.assertEqual(row["mode"], "0")
                self.assertEqual(row["payload_ok"], "1")
                self.assertTrue(0 < float(row["accuracy_m"]) <= 40.0)
        # The first DR replacement of every outage comes with the second
        # mode-0 call: the adapter revokes the generation at the mode change
        # (the first mode-0 send carries at most the wheel speed, choice 8).
        self.assertEqual(r["first_replacement_after_outage_start_s"]["max"], 1.0)

    def test_stale_speed_off_and_on_differ_only_in_overlaid_speed(self):
        # validation/STALE_SPEED_2026-11-25.md: with --stale-speed off every
        # send is the pre-change product's; with it on only hasSpeed (32) and
        # speed (36..39) of choice-7/8 sends may differ, and the first mode-0
        # send of the recorded tunnel is choice 8.
        def payloads(flag):
            out = os.path.join(self.tmp.name, "payload-%s.txt" % flag)
            # Without the GPS lag shift: it moves the coordinates by the motion
            # table that comes with the stale-speed candidate, and by the GPS
            # speed without it (test_replay_position_shift.py).
            self.run_tool("--real-only", "--check", "--stale-speed", flag, "--payload-out", out,
                          "--position-shift", "off")
            with open(out) as f:
                return [line.split() for line in f]
        on, off = payloads("on"), payloads("off")
        self.assertEqual([r[:2] for r in on], [r[:2] for r in off])
        self.assertFalse([r for r in off if r[2] in ("7", "8")])
        first_lost = [i for i, r in enumerate(on) if r[1] == "0" and (i == 0 or on[i - 1][1] != "0")]
        self.assertTrue(first_lost)
        self.assertTrue(all(on[i][2] == "8" for i in first_lost), [on[i] for i in first_lost])
        for a, b in zip(on, off):
            x, y = bytes.fromhex(a[3]), bytes.fromhex(b[3])
            if a[2] in ("7", "8"):
                self.assertEqual(b[2], "0" if a[2] == "7" else b[2], (a, b))
                self.assertFalse([i for i in range(48) if x[i] != y[i] and i != 32 and not 36 <= i <= 39], (a, b))
            else:
                self.assertEqual(a, b)

    def test_wheel_stale_outage_entry(self):
        # The wheels and gyro follow the synthetic 90-degree turn at 100..110 s.
        # The receiver freezes at its last trusted position until it reports loss.
        states = truth(end=116)
        for case, freeze, expected in (("frozen", 98, "fresh_at_stale"), ("fallback", 98, "fallback_at_stale"),
                                       ("cancel", 80, "budget"), ("expired", 48, "age"), ("ordinary", 110, "fresh"),
                                       ("frozen-1.0.16", 98, "fresh")):
            with self.subTest(case=case), tempfile.TemporaryDirectory() as trip:
                write_fixture(trip, window=(110, 116), end=116)
                collector = os.path.join(trip, "collector.0.jsonl")
                with open(collector) as f:
                    rows = [json.loads(line) for line in f]
                trusted = states[(freeze - 1) * 100 + 37]
                for row in rows[1:]:
                    sec = row["receipt_ns"] // 10**9
                    if case == "fallback" and 94 < sec < freeze:
                        # The seed is four seconds old when the wheels first contradict GPS.
                        row["utc_s"] = 1700000094
                    if freeze <= sec < 110:
                        if case == "cancel" and sec >= 92:
                            # Two usable fixes re-establish an accepted position.
                            # Repeating its UTC then lets its budget exceed 40 m.
                            if sec > 93:
                                row["utc_s"] = 1700000093
                        else:
                            row.update(lat=trusted[1], lon=trusted[2], kmh=0, heading=0)
                with open(collector, "w") as f:
                    for row in rows:
                        f.write(json.dumps(row, separators=(",", ":")) + "\n")
                payload = os.path.join(trip, "payload")
                journal = os.path.join(trip, "journal")
                evidence = "off" if case == "frozen-1.0.16" else "on"
                # The pins below were measured on the receiver without lag and
                # without the GPS lag shift (its outage entry on a lagging
                # receiver: test_replay_position_shift.py).
                self.run_tool("--trip", trip, "--real-only", "--payload-out", payload, "--journal", journal,
                              "--wheel-evidence", evidence, "--position-shift", "off")
                with open(journal) as f:
                    anchors = [json.loads(line) for line in f if '"kind":"beta_anchor"' in line]
                entries = [a for a in anchors if "entry" in a]
                self.assertEqual(len(entries), 1)
                self.assertEqual("eps" in entries[0], evidence == "on")
                self.assertEqual(any("w" in a for a in anchors), evidence == "on")
                age, budget, reason = entries[0]["entry"]
                with open(payload) as f:
                    sends = [line.split() for line in f]
                lost = [(int(choice), bytes.fromhex(data)) for _, mode, choice, data in sends if mode == "0"]
                self.assertEqual(reason, expected, (case, age, budget, [c for c, _ in lost]))
                if case == "frozen-1.0.16":
                    # Measured with 54ff742a on this frozen turn. The speed overlay still runs.
                    self.assertEqual(entries[0]["entry"], [1, 23.64, "fresh"])
                    self.assertEqual([a["gate"] for a in anchors if freeze <= a["mono_ns"] // 10**9 < 110],
                                     ["ACCEPTED"] * 12)
                    self.assertEqual([choice for t, _, choice, _ in sends if freeze <= int(t) // 10**9 < 110],
                                     ["7"] * 12)
                elif case == "ordinary":
                    # All six actual outgoing LOCATION payloads of this loss on 201bdc0a.
                    self.assertEqual(hashlib.sha256(b"".join(b for _, b in lost)).hexdigest(),
                                     "61e67384ad4eb5209cb35a18187204e098a6484b7945a0a3627e5375eec8c6de")
                elif case in ("frozen", "fallback"):
                    self.assertEqual(age, 13 if case == "frozen" else 16)
                    self.assertEqual(entries[0]["gate"], "ENTRY_FRESH" if case == "frozen" else "ENTRY_FALLBACK")
                    self.assertGreater(budget, 40)
                    for t, mode, choice, data in sends:
                        if freeze <= int(t) // 10**9 < 110:
                            self.assertEqual((mode, choice), ("1", "7"))
                            lat, lon = struct.unpack_from("<ii", bytes.fromhex(data), 8)
                            self.assertEqual((lat, lon), tuple(round(x * 1e7) for x in trusted[1:3]))
                    self.assertEqual([c for c, _ in lost], [8, 3, 3, 3, 3, 3])
                    first = lost[1][1]
                    lat, lon = struct.unpack_from("<ii", first, 8)
                    _, want_lat, want_lon, heading, _ = states[11137]
                    m, p = meters_per_degree(want_lat)
                    self.assertLess(math.hypot((lat / 1e7 - want_lat) * m, (lon / 1e7 - want_lon) * p), 6)
                    self.assertEqual(first[40], 1)
                    self.assertAlmostEqual(struct.unpack_from("<I", first, 44)[0] / 1e6, heading, delta=2)
                else:
                    self.assertEqual(age, 17 if case == "cancel" else 63)
                    self.assertNotIn(3, [c for c, _ in lost])

    def test_unusable_return_between_stock_losses(self):
        with tempfile.TemporaryDirectory() as trip:
            write_fixture(trip, tunnel=False, end=116)
            collector = os.path.join(trip, "collector.0.jsonl")
            with open(collector) as f:
                rows = [json.loads(line) for line in f]
            for row in rows[1:]:
                sec = row["receipt_ns"] // 10**9
                if sec == 89:
                    frozen = row
                if sec >= 90:
                    row.update(lat=frozen["lat"], lon=frozen["lon"], heading=frozen["heading"], kmh=0)
                    if 94 <= sec < 102 or sec >= 110:
                        row["mode"] = 0
                    elif sec == 102:
                        row["utc_s"] = 0
            with open(collector, "w") as f:
                for row in rows:
                    f.write(json.dumps(row, separators=(",", ":")) + "\n")
            payload = os.path.join(trip, "payload")
            journal = os.path.join(trip, "journal")
            self.run_tool("--trip", trip, "--real-only", "--payload-out", payload, "--journal", journal)
            with open(journal) as f:
                entries = [json.loads(line) for line in f if '"entry":' in line]
            with open(payload) as f:
                choices = [int(choice) for t, mode, choice, _ in map(str.split, f)
                           if mode == "0" and int(t) >= 110 * 10**9]
            self.assertEqual(choices, [8, 3, 3, 3, 3, 3], entries[-1]["entry"])
            self.assertEqual([row["gate"] for row in entries], ["ENTRY_FRESH", "ENTRY_FRESH"])
            self.assertEqual(entries[-1]["entry"][0], 21)

    def test_g11_switches_give_the_1015_journal(self):
        # G11 against 1.0.15 (2026-11-25): --stale-speed off writes no beta_loss
        # row and no speed_check field; --summary-names old writes the summary
        # and state names before d83128c. The values are those of the new names.
        def journal(*flags):
            out = os.path.join(self.tmp.name, "journal-%s.jsonl" % "-".join(flags))
            self.run_tool("--real-only", "--journal", out, *flags)
            with open(out) as f:
                return f.read()
        new = journal()
        old = journal("--stale-speed", "off", "--summary-names", "old")
        self.assertIn('"kind":"beta_loss"', new)
        self.assertIn('"replaced_result_nonzero":', new)
        self.assertNotIn('"kind":"beta_loss"', old)
        self.assertNotIn('"speed_check":', old)
        self.assertNotIn('_result_nonzero', old)
        self.assertNotIn('"overlay_speed_mps"', old)
        self.assertIn('"replaced_nonzero":', old)
        self.assertIn('"speed_overlay_nonzero":', old)
        self.assertIn(',"speed_mps":', old)

    def test_t30_pre_off_gives_the_1015_t30_row(self):
        # G11 with the garage carry on (2026-11-25): --t30-pre off leaves m_pre
        # out of the g3_first t30 row (19cda0f); the start row keeps it.
        def rows(*flags):
            out = os.path.join(self.tmp.name, "g3-%s.jsonl" % "-".join(flags or ("default",)))
            store = os.path.join(self.tmp.name, "store-%s" % "-".join(flags or ("default",)))
            os.mkdir(store)
            self.run_tool("--real-only", "--g3", "on", "--g3-garage", "on", "--g3-store", store, "--g3-out", out, *flags)
            with open(out) as f:
                return [json.loads(l) for l in f if '"kind":"g3_first"' in l]
        new, old = rows(), rows("--t30-pre", "off")
        pick = lambda rs, e: [r for r in rs if r["event"] == e]
        self.assertEqual(len(pick(new, "t30")), 1)
        self.assertIn("m_pre", pick(new, "t30")[0])
        self.assertNotIn("m_pre", pick(old, "t30")[0])
        self.assertIn("m_pre", pick(old, "start")[0])
        self.assertEqual({k: v for k, v in pick(new, "t30")[0].items() if k != "m_pre"}, pick(old, "t30")[0])

    def test_real_tunnel_follows_wheel_speed_and_stops_at_gps_return(self):
        r, sends, _ = self.run_tool("--real-only", "--check")
        self.assertEqual(r["check"], "pass")
        # Send-time classes (BETA_DECISIONS 1-2): NO_FIX (mode 1, utc_s 0)
        # gets only the wheel speed once wheel data exists (from 10 s); the
        # stored position is never replaced; FIX is untouched.
        classes = r["recorded_classes"]
        self.assertEqual(classes["NO_FIX"]["sends"], 28)
        self.assertEqual(classes["NO_FIX"]["replaced"], 0)
        self.assertGreaterEqual(classes["NO_FIX"]["speed_only"], 15)
        self.assertEqual(classes["FIX"]["replaced"] + classes["FIX"]["speed_only"], 0)
        self.assertEqual(classes["LOST"]["sends"], 25)
        transitions = [(t["from"], t["to"]) for t in r["beta_transitions"]]
        self.assertEqual(transitions[:3], [("DISABLED", "ARMED"), ("ARMED", "NO_FIX"),
                                           ("NO_FIX", "SPEED_ENGAGED")])
        self.assertIn(("ARMED", "GPS_LOST"), transitions)
        self.assertGreater(r["reverse_latch"]["moving_latched_s"], 200)
        real = r["real_outages"]
        self.assertEqual(real["runs"], 1)
        self.assertGreater(real["replaced"], 5)
        self.assertGreater(real["longest_engaged_s"], 5.0)
        replaced = [row for row in sends if row["choice"] == "3"]
        self.assertTrue(all(TUNNEL[0] <= float(row["t_s"]) < TUNNEL[1] for row in replaced))
        # Speed changes inside the tunnel reach the replaced LOCATION (G1).
        speed = {int(float(row["t_s"])): float(row["speed_mps"]) for row in replaced}
        early = [v for t, v in speed.items() if t <= TUNNEL[0] + 5]
        late = [v for t, v in speed.items() if t >= TUNNEL[0] + 15]
        self.assertTrue(early and late, speed)
        self.assertGreater(min(early) - max(late), 3.0)
        for row in replaced:
            self.assertLess(abs(float(row["speed_mps"]) - float(row["wheel_mps"])), 0.6, row)
        # After the return: the stock fix again, its place moved to the
        # present (choice 9) or as it is.
        after = [row for row in sends if float(row["t_s"]) >= TUNNEL[1]]
        self.assertTrue(after and all(row["choice"] in ("0", "9") for row in after))
        self.assertIn("9", [row["choice"] for row in after])
        # Tunnel mode (v1.0.0-beta.6): no budget withdrawal; the replacement
        # runs until the GPS return and a return jump is measured and reported.
        self.assertNotIn(("ENGAGED", "WITHDRAWN"), transitions)
        self.assertIn(("ENGAGED", "ARMED"), transitions)
        self.assertIsNotNone(real["return_jump_m"])
        self.assertEqual(real["return_sent_jump_m"]["n"], 1)

    def test_no_replacement_reports_no_return_jump(self):
        # NO_FIX overlays then FIX, no mode 0: a speed-only send before the
        # first fix carries no position, so there is no return jump (it was
        # once reported as n=1 with about 1.2e7 m from unset coordinates).
        trip = os.path.join(self.tmp.name, "no_tunnel")
        os.mkdir(trip)
        write_fixture(trip, tunnel=False)
        report = os.path.join(self.tmp.name, "no_tunnel.json")
        p = subprocess.run([TOOL, "--trip", trip, "--real-only", "--report", report, "--check"],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=300)
        self.assertEqual(p.returncode, 0, p.stderr)
        with open(report) as f:
            r = json.load(f)
        self.assertGreater(r["recorded_classes"]["NO_FIX"]["speed_only"], 0)
        self.assertEqual(r["real_outages"]["replaced"], 0)
        self.assertIsNone(r["real_outages"]["return_jump_m"])
        self.assertIsNone(r["real_outages"]["return_sent_jump_m"])
        self.assertIsNone(r["real_outages"]["return_track_error_m"])

    def test_check_fails_on_low_coverage(self):
        # GPS shifted by 3 s (about 30 m at 40 km/h) cannot be covered.
        r, _, err = self.run_tool("--t0", "60,150", "--durations", "20", "--truth-lag-ms", "3000",
                                  "--check", expect=1)
        self.assertEqual(r["check"], "fail")
        self.assertIn("coverage of reported accuracy", err)

    def run_private_trip(self, trip, sweep, fault_args=(), *, fault_cap="on"):
        env = dict(os.environ, MX5DR_TRIP_SWEEP=sweep)
        if trip is None:
            env.pop("MX5DR_TRIP_DIR", None)
        else:
            env["MX5DR_TRIP_DIR"] = str(trip)
        with tempfile.TemporaryDirectory() as scratch:
            build = Path(scratch)
            binary = build / "replay_beta"
            if not fault_args:
                binary.symlink_to(Path(TOOL).resolve())
            else:
                # Inject a fault in one invocation and still run the real checker.
                binary.write_text(
                    "#!/usr/bin/env python3\n"
                    "import os, sys\n"
                    "args = sys.argv[1:]\n"
                    "cap = args[args.index('--acc-cap') + 1]\n"
                    "assert cap in ('on', 'off'), cap\n"
                    f"if cap == {fault_cap!r}: args.extend({fault_args!r})\n"
                    f"os.execv({str(Path(TOOL).resolve())!r}, ['replay_beta', *args])\n"
                )
                binary.chmod(0o700)
            p = subprocess.run(["make", "-s", "-o", str(binary), f"BUILD={build}", "test-replay-trip"],
                               cwd=Path(__file__).resolve().parents[2], env=env,
                               capture_output=True, text=True, timeout=300)
            reports = []
            for name in ("replay_beta_trip_40m_ceiling.json", "replay_beta_trip.json"):
                report = build / name
                reports.append(json.loads(report.read_text()) if report.exists() else None)
            return p, *reports

    def write_private_trip_with_gps_offset(self, trip, offset_m):
        # Shift the reference GPS north 30 s into the injected loss. The
        # entry fix and the synthetic wheels still agree.
        write_fixture(trip, tunnel=False)
        collector = Path(trip) / "collector.0.jsonl"
        rows = [json.loads(line) for line in collector.read_text().splitlines()]
        for row in rows[1:]:
            if row["receipt_ns"] >= 160 * 10**9:
                row["lat"] += offset_m / meters_per_degree(row["lat"])[0]
        collector.write_text("".join(json.dumps(row) + "\n" for row in rows))
        return collector

    def run_private_trip_with_gps_offset(self, offset_m, fault_args=(), *, fault_cap="on"):
        with tempfile.TemporaryDirectory() as trip:
            self.write_private_trip_with_gps_offset(trip, offset_m)
            return self.run_private_trip(trip, "130:130:1", fault_args, fault_cap=fault_cap)

    def test_private_trip_labels_25m_tunnel_cap_off_with_40m_ceiling_in_force(self):
        p, ceiling, shipped = self.run_private_trip_with_gps_offset(30)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertGreaterEqual(ceiling["coverage"], 0.95)
        self.assertLess(shipped["coverage"], 0.95)
        self.assertIn(
            f"25 m tunnel cap off, 40 m ceiling in force: coverage={ceiling['coverage']}", p.stdout)
        self.assertIn(f"shipped (25 m tunnel cap): coverage={shipped['coverage']}", p.stdout)
        self.assertEqual(shipped["check"], "pass")
        self.assertEqual(ceiling["replaced_with_gps"], shipped["replaced_with_gps"])
        self.assertEqual(ceiling["position_error_m"]["all"], shipped["position_error_m"]["all"])
        budget = ceiling["pre_cap_budget"]
        self.assertEqual(budget["n"], ceiling["replaced_with_gps"])
        self.assertIn(f"estimator pre-cap budget: coverage={budget['coverage']}", p.stdout)
        radii = budget["radius_m"]
        self.assertIn(
            f"radius min/median/max={radii['min']}/{radii['median']}/{radii['max']} m", p.stdout)
        self.assertEqual(budget["coverage"], 1.0)
        self.assertLess(radii["min"], radii["median"])
        self.assertLess(radii["median"], radii["max"])
        self.assertGreater(radii["max"], 40)

    def test_private_trip_rejects_low_coverage_with_25m_tunnel_cap_off_and_40m_ceiling_in_force(self):
        p, ceiling, shipped = self.run_private_trip_with_gps_offset(80)
        self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertLess(ceiling["coverage"], 0.95)
        self.assertIn("coverage of reported accuracy", p.stderr)
        self.assertIn("< 0.950", p.stderr)
        self.assertIn(
            f"25 m tunnel cap off, 40 m ceiling in force: coverage={ceiling['coverage']}", p.stdout)
        self.assertIn(f"shipped (25 m tunnel cap): coverage={shipped['coverage']}", p.stdout)
        self.assertGreater(ceiling["pre_cap_budget"]["coverage"], ceiling["coverage"])

    def test_private_trip_rejects_capped_payload_violations(self):
        p, _, shipped = self.run_private_trip_with_gps_offset(
            0, ("--self-test-corrupt", "payload"))
        self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(shipped["check"], "fail")
        self.assertIn("OEM send contract (one call, result, choice) broken", p.stderr)

    def test_private_trip_rejects_no_judged_sends_in_either_run(self):
        for cap in ("on", "off"):
            with self.subTest(cap=cap):
                p, ceiling, shipped = self.run_private_trip_with_gps_offset(
                    0, ("--sweep", "999:999:1"), fault_cap=cap)
                empty, populated = (shipped, ceiling) if cap == "on" else (ceiling, shipped)
                self.assertEqual(empty["replaced_with_gps"], 0)
                self.assertGreater(populated["replaced_with_gps"], 0)
                self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
                self.assertIn("no replaced sends with GPS", p.stderr)

    def test_private_trip_rejects_damaged_newest_collector_rotation(self):
        # Reproduce the review fixture: losing the newest rotation removes
        # the large reference errors and used to turn 0.719 into 1.000.
        with tempfile.TemporaryDirectory() as trip:
            collector = self.write_private_trip_with_gps_offset(trip, 80)
            rows = collector.read_bytes().splitlines(keepends=True)
            split = next(i for i, row in enumerate(rows)
                         if json.loads(row).get("receipt_ns", 0) >= 160 * 10**9)
            (collector.parent / "collector.1.jsonl").write_bytes(b"".join(rows[:split]))
            collector.write_bytes(b"".join(rows[split:]))
            p, ceiling, _ = self.run_private_trip(trip, "130:130:1")
            self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
            self.assertEqual(ceiling["coverage"], 0.7)      # 0.719 before the GPS lag shift
            self.assertEqual(ceiling["replaced_with_gps"], 160)

            for damage, error in (("unreadable", "cannot read"),
                                  ("truncated", "incomplete JSONL record"),
                                  ("truncated with newline", "incomplete JSONL record")):
                with self.subTest(damage=damage):
                    collector.unlink()
                    if damage == "unreadable":
                        # Fail opening the discovered path even when the test runs as root.
                        collector.symlink_to("unavailable")
                    else:
                        collector.write_bytes(rows[split][:22] + (b"\n" if damage.endswith("newline") else b""))
                    p, ceiling, shipped = self.run_private_trip(trip, "130:130:1")
                    self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
                    self.assertIn(error, p.stderr)
                    self.assertIn("collector.0.jsonl", p.stderr)
                    self.assertIsNone(ceiling)
                    self.assertIsNone(shipped)

            collector.write_bytes(rows[split][:22])
            report, _, _ = self.run_tool("--sweep", "130:130:1", "--check", trip=trip)
            self.assertEqual(report["check"], "pass")
            self.assertEqual(report["coverage"], 1.0)
            # 115 before the GPS lag shift: a fix is now compared at the time it
            # was measured, 1.25 s before its receipt, so the truth ends earlier.
            self.assertEqual(report["replaced_with_gps"], 112)
            self.assertNotIn("pre_cap_budget", report)

    def test_replay_reads_retained_trace_and_collector_rotations(self):
        # Packaging retains trace.4+ and collector.2+ as gzip. Keep the
        # boot header in the older file and the remaining rows in the next.
        with tempfile.TemporaryDirectory() as trip:
            for stem, rotation in (("trace", 4), ("collector", 2)):
                rows = Path(self.trip, stem + ".0.jsonl").read_bytes().splitlines(keepends=True)
                mid = len(rows) // 2
                Path(trip, f"{stem}.{rotation}.jsonl.gz").write_bytes(gzip.compress(b"".join(rows[:mid])))
                Path(trip, f"{stem}.{rotation - 1}.jsonl").write_bytes(b"".join(rows[mid:]))
            args = ("--strict-journal", "--sweep", "60:60:1", "--durations", "10")
            original, sends, _ = self.run_tool(*args)
            replay, rotated_sends, _ = self.run_tool(*args, trip=trip)
            self.assertEqual(rotated_sends, sends)
            self.assertEqual(replay["input"]["boot_id"], original["input"]["boot_id"])
            damaged = Path(trip, "collector.2.jsonl.gz")
            damaged.write_bytes(damaged.read_bytes()[:-4])
            p = subprocess.run([TOOL, "--trip", trip, *args], capture_output=True, text=True)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn(damaged.name, p.stderr)
            # --journal-gz off (G11 against a baseline up to 1.0.21): the
            # archives are not opened, the result is that of the plain files.
            off = subprocess.run([TOOL, "--trip", trip, *args, "--journal-gz", "off"],
                                 capture_output=True, text=True)
            self.assertNotIn(damaged.name, off.stderr)
            with tempfile.TemporaryDirectory() as plain:
                for f in Path(trip).iterdir():
                    if not f.name.endswith(".gz"):
                        Path(plain, f.name).write_bytes(f.read_bytes())
                ref = subprocess.run([TOOL, "--trip", plain, *args], capture_output=True, text=True)
            self.assertEqual((off.returncode, off.stdout.replace(trip, "T"), off.stderr.replace(trip, "T")),
                             (ref.returncode, ref.stdout.replace(plain, "T"), ref.stderr.replace(plain, "T")))

    def test_private_trip_rejects_cut_raw_gzip_member(self):
        with tempfile.TemporaryDirectory() as trip:
            write_fixture(trip, tunnel=False)
            row = json.dumps({"kind": "raw_block", "boot_id": BOOT}).encode() + b"\n"
            (Path(trip) / "raw.0.jsonl.gz").write_bytes(gzip.compress(row)[:-1])
            p, ceiling, shipped = self.run_private_trip(trip, "130:130:1")
            self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
            self.assertIn("incomplete gzip member", p.stderr)
            self.assertIn("raw.0.jsonl.gz", p.stderr)
            self.assertIsNone(ceiling)
            self.assertIsNone(shipped)

    def test_private_trip_rejects_no_judged_positions(self):
        # One sweep is outside the recording. The other starts before the
        # first usable GPS fix, so there is no GPS reference for a replacement.
        for sweep, windows in (("999:999:1", 0), ("5:5:1", 5)):
            with self.subTest(sweep=sweep):
                p, ceiling, shipped = self.run_private_trip(self.trip, sweep)
                self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
                self.assertIn("no replaced sends with GPS", p.stderr)
                for report in (ceiling, shipped):
                    self.assertEqual(report["windows"]["requested"], windows)
                    self.assertEqual(report["replaced_with_gps"], 0)
                    self.assertIsNone(report["coverage"])

    def test_private_trip_rejects_missing_input(self):
        with tempfile.TemporaryDirectory() as trip:
            for source, error in ((None, "MX5DR_TRIP_DIR is required"),
                                  (Path(trip) / "missing", "no trace.*.jsonl")):
                with self.subTest(source=source):
                    p, _, _ = self.run_private_trip(source, "130:130:1")
                    self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
                    self.assertIn(error, p.stderr)

    def test_check_detects_corrupted_payload_accuracy_and_mode(self):
        # Since the NO_FIX speed overlay the first changed sends are NO_FIX
        # ones, so a corrupted byte 0 is first reported there.
        for case, text in (("payload", "position replaced on a NO_FIX send (original mode 1)"),
                           ("accuracy", "outside (0,40]"),
                           # a relabelled speed overlay is a FIX send with changed bytes
                           ("mode", "FIX send: bytes outside the fields allowed for this class differ")):
            r, _, err = self.run_tool("--t0", "60", "--durations", "10", "--check",
                                      "--self-test-corrupt", case, expect=1)
            self.assertEqual(r["check"], "fail", case)
            self.assertIn(text, err, case)

    def test_without_valid_gps_window_is_skipped(self):
        r, _, _ = self.run_tool("--t0", "1,210", "--durations", "10", "--check")
        self.assertEqual(r["windows"]["skipped_no_gps"], 2)
        self.assertEqual(r["replaced_with_gps"], 0)

    def test_engagement_policy_comparison_and_heading_journal(self):
        for policy in ("continuous", "legacy", "latest-course"):
            journal = os.path.join(self.tmp.name, "anchors.jsonl")
            r, _, _ = self.run_tool("--engagement", policy, "--real-only", "--journal", journal, "--check")
            self.assertEqual(r["config"]["engagement"], policy)
            with open(journal) as f:
                anchors = [json.loads(line) for line in f if '"kind":"beta_anchor"' in line]
            accepted = [a for a in anchors if a["gate"] == "ACCEPTED"]
            self.assertTrue(accepted)
            if policy == "continuous":
                entries = [a for a in anchors if a["gate"].startswith("ENTRY_")]
                self.assertTrue(entries)
                self.assertTrue(all("eps" in a and len(a["eps"]) == 2 for a in entries))
                self.assertTrue(all(a["eps"][1] > 0 for a in entries))
                seed = next(a for a in accepted if a["h"][0] == 1)
                self.assertAlmostEqual(seed["w"] / 10, speed_kmh(seed["mono_ns"] / 1e9), delta=0.5)
            # Compact "h":[source code, heading 0.1 deg, uncertainty 0.1 deg(,
            # GPS weight %)] keeps every decision within the persistent log
            # rate budget. Codes: 1 seed, 2 blend, 3 yaw, 4 reverse, 5 resync,
            # 9 legacy (navigation::beta_heading_source_code).
            self.assertTrue(all("domain" not in a for a in anchors))
            self.assertTrue(all(0 <= a["h"][1] < 3600 and a["h"][2] >= 0 for a in accepted))
            self.assertTrue(all(len(a["h"]) == (4 if a["h"][0] == 2 else 3) for a in accepted))
            codes = {a["h"][0] for a in accepted}
            if policy == "legacy":
                self.assertEqual(codes, {9})
            else:
                self.assertTrue(codes <= {1, 2, 3, 4, 5}, codes)
                self.assertIn(1, codes)


# Stopped accuracy (validation/STOPPED_ACCURACY_2026-10-10.md): a 70 s tunnel
# with a 15 s standstill once the honest budget is above 40 m (and below 150 m).
STOP_TUNNEL = (200.0, 270.0)
STOP = (232.0, 247.0)
STOP_END = 300.0


def stop_speed_kmh(t):
    if STOP[0] <= t < STOP[1]:
        return 0.0
    if STOP_TUNNEL[0] <= t < STOP_TUNNEL[1]:
        return 40.0
    return speed_kmh(t) if t < TUNNEL[0] else 40.0


@unittest.skipUnless(os.access(TOOL, os.X_OK), "build/replay_beta not built (make test-replay-beta)")
class ReplayBetaStoppedAccuracy(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-replay-stop-")
        cls.trip = os.path.join(cls.tmp.name, "logs")
        os.mkdir(cls.trip)
        write_fixture(cls.trip, speed=stop_speed_kmh, window=STOP_TUNNEL, end=STOP_END)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_tool(self, *args, cap=False):
        # The stopped-rule cases run with --acc-cap off (the owner marker
        # acc-cap-off, beta.12 numbers): the tunnel reporting ceiling (25 m)
        # would make the stop and the moving form report the same value.
        # cap=True runs the product default (validation/TUNNEL_REPORT_CAP_2026-10-12.md).
        report = os.path.join(self.tmp.name, "report.json")
        rows = os.path.join(self.tmp.name, "sends.csv")
        journal = os.path.join(self.tmp.name, "beta.jsonl")
        p = subprocess.run([TOOL, "--trip", self.trip, "--real-only", "--check", "--report", report, "--csv", rows,
                            "--journal", journal] + list(args) + ([] if cap else ["--acc-cap", "off"]),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=300)
        self.assertEqual(p.returncode, 0, p.stderr)
        with open(report) as f:
            data = json.load(f)
        with open(rows) as f:
            replaced = [r for r in csv.DictReader(f) if r["choice"] == "3"]
        with open(journal) as f:
            beta = [b for b in map(json.loads, f) if b.get("kind") in ("beta_state", "beta_summary")]
        return data, replaced, beta

    def phases(self, replaced):
        still = [r for r in replaced if float(r["speed_mps"]) == 0.0]
        before = [r for r in replaced if STOP[0] - 8 <= float(r["t_s"]) < STOP[0]]
        after = [r for r in replaced if STOP[1] + 2 <= float(r["t_s"]) < STOP_TUNNEL[1]]
        self.assertTrue(len(still) >= 12 and before and after, (len(still), len(before), len(after)))
        self.assertTrue(all(STOP[0] <= float(r["t_s"]) < STOP[1] + 1.5 for r in still))
        return still, before, after

    def test_production_profile_reports_25_m_while_stopped_and_40_m_after_the_restart(self):
        # beta_profile_tunnel(): A* 25 m up to an honest budget of 150 m, crawl off.
        r, replaced, beta = self.run_tool()
        self.assertEqual(r["check"], "pass")
        self.assertNotIn("stopped_accuracy", r["config"])
        still, before, after = self.phases(replaced)
        self.assertTrue(all(float(row["accuracy_m"]) == 25.0 for row in still), still)
        self.assertTrue(all(float(row["accuracy_m"]) == 40.0 for row in before + after))
        # acc_rule appears only while the stopped rule held (rule 1 rows are
        # under-reports; the honest budget stays in accuracy_honest_m).
        self.assertTrue(all(b.get("acc_rule", 0) in (0, 1) for b in beta))
        self.assertTrue(all("acc_rule" not in b or b["acc_rule"] != 0 or "acc_h0" in b for b in beta))
        stopped = [b for b in beta if b["kind"] == "beta_summary" and b.get("acc_rule") == 1]
        self.assertGreaterEqual(len(stopped), 10)
        self.assertTrue(all(b["accuracy_m"] == 25 and 40 < b["accuracy_honest_m"] <= 150 for b in stopped))
        self.assertTrue(any(b["kind"] == "beta_summary" and "acc_rule" not in b and b["state"] == "ENGAGED"
                            and b["accuracy_m"] == 40 for b in beta))

    def test_product_ceiling_reports_25_m_throughout_with_the_honest_budget_journaled(self):
        # Tunnel reporting ceiling (product default): 25 m before, during and
        # after the stop; the stopped rule keeps its acc_rule/acc_h0 rows, the
        # honest budget stays in accuracy_honest_m, positions are unchanged.
        r, replaced, beta = self.run_tool(cap=True)
        r0, replaced0, beta0 = self.run_tool()
        self.assertEqual(r["check"], "pass")
        still, before, after = self.phases(replaced)
        self.assertTrue(all(float(row["accuracy_m"]) == 25.0 for row in still + before + after))
        same = ("t_s", "error_m", "speed_mps", "bearing_deg", "result")
        self.assertEqual([tuple(row[k] for k in same) for row in replaced],
                         [tuple(row[k] for k in same) for row in replaced0])
        self.assertTrue(all(0 < float(row["accuracy_m"]) <= 25.0 for row in replaced))
        self.assertEqual([b.get("acc_rule") for b in beta], [b.get("acc_rule") for b in beta0])
        self.assertEqual([b.get("acc_h0") for b in beta], [b.get("acc_h0") for b in beta0])
        self.assertEqual([b.get("accuracy_honest_m") for b in beta], [b.get("accuracy_honest_m") for b in beta0])
        self.assertTrue(any(b["state"] == "ENGAGED" and b["accuracy_m"] == 25 and b["accuracy_honest_m"] > 40
                            and "acc_rule" not in b for b in beta if b["kind"] == "beta_summary"))

    def stop_rows(self, beta):
        return [b for b in beta if b["kind"] == "beta_summary" and "acc_h0" in b]

    def test_stop_decision_is_latched_for_the_whole_stop(self):
        # Review H1: the honest budget grows during the stop; the H_max
        # decision taken at the stop start (journaled as acc_h0) holds.
        _, _, beta = self.run_tool()
        rows = self.stop_rows(beta)
        self.assertGreaterEqual(len(rows), 10)
        h0 = rows[0]["acc_h0"]
        self.assertTrue(all(b["acc_h0"] == h0 and b["acc_rule"] == 1 for b in rows))
        h_end = max(b["accuracy_honest_m"] for b in rows)
        self.assertGreater(h_end, h0 + 2)
        # H_max between the start and the end budget: still 25 m for the whole stop.
        mid = "%.2f" % ((h0 + h_end) / 2)
        _, replaced, beta = self.run_tool("--stopped-honest-max-m", mid)
        still, before, after = self.phases(replaced)
        self.assertTrue(all(float(row["accuracy_m"]) == 25.0 for row in still), still)
        self.assertTrue(any(b["accuracy_honest_m"] > float(mid) and b["accuracy_m"] == 25 for b in self.stop_rows(beta)))
        # H_max just below the start budget: 40 m for the whole stop, acc_rule 0 with acc_h0.
        _, replaced, beta = self.run_tool("--stopped-honest-max-m", "%.2f" % (h0 - 0.05))
        still, before, after = self.phases(replaced)
        self.assertTrue(all(float(row["accuracy_m"]) == 40.0 for row in still))
        rows = self.stop_rows(beta)
        self.assertTrue(rows and all(b["acc_rule"] == 0 and b["accuracy_m"] == 40 for b in rows))

    def test_neutral_profile_keeps_40_m_and_journal_rows(self):
        r, replaced, beta = self.run_tool("--stopped-accuracy-m", "40", "--stopped-honest-max-m", "inf")
        self.assertEqual(r["check"], "pass")
        self.assertEqual(r["config"]["stopped_accuracy"],
                         dict(stopped_accuracy_m=40, stopped_honest_max_m=None, crawl_speed_mps=0))
        still, before, after = self.phases(replaced)
        for row in still + before + after:
            self.assertEqual(float(row["accuracy_m"]), 40.0, row)
        self.assertTrue(beta and all("acc_rule" not in b for b in beta))

    def test_other_stopped_accuracy_is_a_profile_value(self):
        r, replaced, beta = self.run_tool("--stopped-accuracy-m", "20", "--stopped-honest-max-m", "inf")
        still, before, after = self.phases(replaced)
        self.assertTrue(all(float(row["accuracy_m"]) == 20.0 for row in still), still)
        self.assertTrue(all(float(row["accuracy_m"]) == 40.0 for row in before + after))

    def test_honest_max_keeps_40_m_on_a_drifted_stop(self):
        r, replaced, beta = self.run_tool("--stopped-honest-max-m", "35")
        self.assertEqual(r["config"]["stopped_accuracy"]["stopped_honest_max_m"], 35)
        still, before, after = self.phases(replaced)
        self.assertTrue(all(float(row["accuracy_m"]) == 40.0 for row in still + before + after))
        self.assertTrue(all(b.get("acc_rule", 0) == 0 for b in beta))


@unittest.skipUnless(os.access(TOOL, os.X_OK), "build/replay_beta not built (make test-replay-beta)")
class ReplayBetaTunnelCeiling(unittest.TestCase):
    """The menu 9 diagnostic arms (CONTROL 40 m / CAP) are removed for v1.0.0
    (validation/V1_A_PRODUCT_HARDENING_2026-10-18.md): --diag is no longer an
    option. The production 25 m tunnel reporting ceiling and its owner off
    switch acc-cap-off (--acc-cap off, the beta.12 40 m numbers) stay."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-replay-cap-")
        cls.trip = os.path.join(cls.tmp.name, "logs")
        os.mkdir(cls.trip)
        write_fixture(cls.trip, speed=stop_speed_kmh, window=STOP_TUNNEL, end=STOP_END)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_tool(self, *args):
        report = os.path.join(self.tmp.name, "report.json")
        rows = os.path.join(self.tmp.name, "sends.csv")
        journal = os.path.join(self.tmp.name, "beta.jsonl")
        p = subprocess.run([TOOL, "--trip", self.trip, "--real-only", "--check", "--report", report, "--csv", rows,
                            "--journal", journal] + list(args),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=300)
        self.assertEqual(p.returncode, 0, p.stderr)
        with open(report) as f:
            self.assertEqual(json.load(f)["check"], "pass")
        with open(rows) as f:
            replaced = [r for r in csv.DictReader(f) if r["choice"] == "3"]
        with open(journal) as f:
            text = f.read()
        self.assertTrue(len(replaced) > 40, len(replaced))
        self.assertNotIn("diag_episode", text)
        self.assertNotIn("diag_boot", text)
        return replaced, [json.loads(line) for line in text.splitlines() if '"beta_summary"' in line]

    def test_product_ceiling_binds_and_acc_cap_off_restores_40_m(self):
        product, product_beta = self.run_tool()
        off, off_beta = self.run_tool("--acc-cap", "off")
        acc = lambda rows: [float(r["accuracy_m"]) for r in rows]
        self.assertTrue(all(0 < a <= 25.0 for a in acc(product)))
        self.assertEqual(max(acc(product)), 25.0)
        self.assertEqual(max(acc(off)), 40.0)
        moving = [r for r in off if float(r["speed_mps"]) > 0.0]
        self.assertTrue(len(moving) > 20 and sum(a > 25.0 for a in acc(moving)) > 20, acc(moving))
        # Same honest budget, positions, speeds and bearings with and without the ceiling.
        same = ("t_s", "error_m", "speed_mps", "bearing_deg", "result")
        key = lambda rows: [tuple(r[k] for k in same) for r in rows]
        self.assertEqual(key(off), key(product))
        honest = lambda beta: [b.get("accuracy_honest_m") for b in beta]
        self.assertEqual(honest(off_beta), honest(product_beta))
        self.assertTrue(any(h is not None and h > 40 for h in honest(product_beta)))

    def test_diag_option_is_gone(self):
        for args in (["--diag", "diag-0"], ["--diag-out", os.path.join(self.tmp.name, "d.jsonl")]):
            p = subprocess.run([TOOL, "--trip", self.trip] + args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               universal_newlines=True, timeout=60)
            self.assertNotEqual(p.returncode, 0, args)
            self.assertNotIn("--diag", p.stderr)


if __name__ == "__main__":
    unittest.main()
