"""G3 garage carry in the BETA replay harness (validation/G3_GARAGE_EXIT_FIX_2026-10-17.md).

A SYNTHETIC two-boot garage chain in the vehicle journal format:
  boot A drives outdoors with GPS, loses GPS at a garage entry, spirals down
  (about 516 deg of rotation), parks for 18 s and the recording ends (sensors
  stop); boot B starts parked without any wall clock (replay has none), spirals
  up for 30 s (about -600 deg) without GPS (NO_FIX, the stale stored fix) and
  reaches its first GPS fix at the exit.
build/replay_beta runs the real Pipeline, BetaController, G3 tracker, G3 send
window and adapter, with one store directory across both boots.
  --g3-garage on : boot A stores its final garage park (BETA replacing, no
                   fsync), boot B restores it as CARRIED/chain_depart and the
                   NO_FIX speed overlays carry the integrated heading up to the first FIX.
  --g3-garage off: beta.16 rules (no store while BETA replaces; nothing carried,
                   no overlay). The --g3-send-out record holds only the send's
                   bytes 40 and 44..47 (stock and sent) and the decoded fields,
                   so this test shows that the off run sends the stock bearing
                   and that the on run changes the bearing only in overlaid
                   sends; that the OTHER payload bytes are unchanged is shown by
                   the adapter test (test_adapter beta_bearing) and the worker
                   payload comparison (tests/runtime/g3_send_identity.py).
Synthetic receipt-time data only: not vehicle, phone or DHU evidence.
"""
import json
import math
import os
from pathlib import Path
import sys
import subprocess
import tempfile
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import analyze_logs
import test_replay_beta as base

BOOT_A = "00000000-0000-4000-8000-00000000a001"
BOOT_B = "00000000-0000-4000-8000-00000000b002"
BOOT_X = "00000000-0000-4000-8000-00000000c003"   # a product boot between A and B ("gap" run)
A_LOST = 104.0          # garage entry (GPS mode 0 from here)
A_END = 150.0
B_EXIT = 130.0          # first GPS fix of boot B
B_COURSE_UPDATE = 107   # one current NO_FIX bearing near ours between two distant ones
B_END = 230.0


def speed_a(t):
    if t < 15:
        return 0.0
    if t < 25:
        return 4.0 * (t - 15)
    if t < 100:
        return 40.0
    if t < 106:
        return 40.0 - 5.0 * (t - 100)
    if t < 130:
        return 10.0
    if t < 132:
        return 10.0 - 5.0 * (t - 130)
    return 0.0


def yaw_a(t):
    if 60 <= t < 70:
        return math.pi / 2 / 10          # 90 deg right curve outdoors
    if 108 <= t < 128:
        return 0.45                      # garage spiral down, clockwise
    return 0.0


def speed_b(t):
    if t < 40:
        return 0.0
    if t < 41:
        return 10.0 * (t - 40)
    if t < 120:
        return 10.0
    if t < 125:
        return 10.0 + 2.0 * (t - 120)
    return 20.0


def yaw_b(t):
    if 50 <= t < 80:
        return -0.35                     # garage spiral up, counter-clockwise
    if 90 <= t < 96:
        return math.pi / 4 / 6           # a 45 deg right turn before the exit
    return 0.0


def integrate(speed, yaw, heading0, end, lat0=base.LAT0, lon0=base.LON0):
    """Truth at 10 ms: list of (t, lat, lon, heading_deg, kmh)."""
    out, north, east, heading, dt = [], 0.0, 0.0, math.radians(heading0), 0.01
    for i in range(int(end / dt) + 1):
        t = i * dt
        m, p = base.meters_per_degree(base.LAT0)
        out.append((t, lat0 + north / m, lon0 + east / p, math.degrees(heading) % 360, speed(t)))
        v = speed(t) / 3.6
        mid = heading + yaw(t) * dt / 2
        north += v * math.cos(mid) * dt
        east += v * math.sin(mid) * dt
        heading += yaw(t) * dt
    return out


def write_trip(directory, boot, speed, yaw, heading0, end, fix_from, lost_from, reverse_at=(),
               lat0=base.LAT0, lon0=base.LON0, utc0=1700000000, yaw_end=None, motion_offset=0.0):
    """yaw_end: no yaw event after this time (ignition off; the wheel stream runs on)."""
    states = integrate(speed, yaw, heading0, end, lat0, lon0)
    ns = lambda t: int(round(t * 1e9))
    with open(os.path.join(directory, "trace.0.jsonl"), "w") as f:
        f.write(json.dumps({"kind": "boot", "schema": 1, "pid": 1, "mono_ns": ns(0.5), "boot_id": boot,
                            "mode": 5, "assist_ready": False}, separators=(",", ":")) + "\n")
        events, seq = [], 0
        for k in range(100, int(end * 10) + 1):
            t = k / 10.0 + 0.003 + motion_offset
            for at, value in reverse_at:
                if k == int(round(at * 10)):
                    seq += 1
                    events.append([3, seq, ns(t - 0.05), 0, 0, 0, 0, 0, 0, value])
            seq += 1
            events.append([1, seq, ns(t), 0] + base.wheel_raws(speed(t), yaw(t)) + [0, 0])
            if yaw_end is not None and t > yaw_end:
                continue
            seq += 1
            mean = 2048 + yaw(t - 0.05) / base.YAW_RAD_PER_COUNT
            events.append([2, seq, ns(t + 0.001), 0, int(round(5 * mean)), 0, 0, 0, 5, 0])
        for i in range(0, len(events), 20):
            f.write(json.dumps({"kind": "motion_batch", "schema": 1, "epoch": 77,
                                "producer_time_status": "unknown", "events": events[i:i + 20]},
                               separators=(",", ":")) + "\n")
    with open(os.path.join(directory, "collector.0.jsonl"), "w") as f:
        f.write(json.dumps({"stream": "collector", "kind": "collector_boot", "schema": 1, "boot_id": boot},
                           separators=(",", ":")) + "\n")
        frozen = None
        for k in range(2, int(end)):
            t = k + 0.37
            s = states[int(round(t / 0.01))]
            row = {"stream": "collector", "kind": "position_poll", "receipt_ns": ns(t), "mode": 1,
                   "utc_s": utc0 + k, "lat": s[1], "lon": s[2], "heading": round(s[3], 1),
                   "kmh": round(s[4]), "request_provenance": False}
            if t < fix_from:
                heading = round(s[3], 1) if k == B_COURSE_UPDATE else 335
                row.update(utc_s=0, lat=lat0 + 0.0027, lon=lon0, heading=heading, kmh=4)
            elif lost_from is not None and t >= lost_from:
                row = dict(frozen, receipt_ns=ns(t), mode=0)
            else:
                frozen = row
            f.write(json.dumps(row, separators=(",", ":")) + "\n")
    return states


def rows(path):
    with open(path) as f:
        return [json.loads(line) for line in f if line.strip()]


def wrap180(d):
    return (d + 180.0) % 360.0 - 180.0


@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built")
class G3GarageChainReplay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-g3-garage-")
        root = cls.tmp.name
        cls.trip_a = os.path.join(root, "a")
        cls.trip_b = os.path.join(root, "b")
        os.mkdir(cls.trip_a)
        os.mkdir(cls.trip_b)
        states_a = write_trip(cls.trip_a, BOOT_A, speed_a, yaw_a, 90.0, A_END, 0.0, A_LOST,
                              reverse_at=((12.0, 1), (12.1, 0)))
        cls.park_heading = states_a[-1][3]
        # Boot B starts where boot A parked, one hour later (GPS time).
        cls.states_b = write_trip(cls.trip_b, BOOT_B, speed_b, yaw_b, cls.park_heading, B_END, B_EXIT, None,
                                  lat0=states_a[-1][1], lon0=states_a[-1][2], utc0=1700003600)
        cls.runs = {}
        # gap: garage on, but another product boot (BOOT_X) started between A
        # and B and wrote no record (review P1: its token replaces A's).
        # broken: garage on, with a valid previous boot and a mismatched stored chain.
        # lag: garage on with a journal writer lag of 150 ms at every turn
        # (--writer-lag-ms; third review C3): the departure mark while BETA
        # replaces waits (> 100 ms), the parked S is not held (idle rule 300 ms).
        for mode in ("on", "off", "gap", "broken", "lag", "nofix-off", "packet"):
            store = os.path.join(root, "store-" + mode)
            os.mkdir(store)
            out = {}
            for name, trip in (("a", cls.trip_a), ("b", cls.trip_b)):
                if mode == "gap" and name == "b":
                    with open(os.path.join(store, "g3-last-start"), "w") as f:
                        f.write("mx5g3start 1 %s\n" % BOOT_X)
                if mode == "broken" and name == "b":
                    # The replay passes "none" as the current chain. Change
                    # only the stored chain and recompute the record's CRC.
                    prefix, chain, _ = out["a"]["store"].rsplit(" ", 2)
                    assert chain == "none", chain
                    record = prefix + " 12345678"
                    with open(os.path.join(store, "g3-heading.v1"), "w") as f:
                        f.write(f"{record} {zlib.crc32(record.encode('ascii')):08x}\n")
                prefix = os.path.join(root, mode + "-" + name)
                p = subprocess.run(
                    [base.TOOL, "--trip", trip, "--real-only", "--report", prefix + ".json", "--csv", prefix + ".csv",
                     "--journal", prefix + ".jsonl", "--g3", "on", "--g3-store", store,
                     "--g3-garage", "off" if mode == "off" else "on",
                     "--g3-send", "on", "--g3-out", prefix + ".g3.jsonl", "--g3-send-out", prefix + ".sends.jsonl"] +
                    (["--nofix-bearing", "off" if mode == "nofix-off" else "on"]
                     if mode in ("on", "nofix-off") else []) +
                    (["--garage-exit-hold", "off"] if mode == "packet" else []) +
                    (["--check"] if mode == "on" and name == "b" else []) +
                    (["--writer-lag-ms", "150"] if mode == "lag" else []),
                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=600)
                assert p.returncode == 0, p.stderr
                with open(prefix + ".jsonl", "rb") as f:
                    journal = f.read()
                out[name] = dict(g3=rows(prefix + ".g3.jsonl"), sends=rows(prefix + ".sends.jsonl"), journal=journal)
                with open(os.path.join(store, "g3-heading.v1")) if os.path.exists(
                        os.path.join(store, "g3-heading.v1")) else open(os.devnull) as f:
                    out[name]["store"] = f.read()
                with open(os.path.join(store, "g3-last-start")) as f:
                    out[name]["token"] = f.read()
                worker = os.path.join(store, "g3-worker-boot")
                with open(worker) if os.path.exists(worker) else open(os.devnull) as f:
                    out[name]["worker"] = f.read()
            cls.runs[mode] = out

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def truth_b(self, t_ns):
        return self.states_b[int(round(t_ns / 1e9 / 0.01))][3]

    def test_on_stores_the_final_garage_park_without_fsync(self):
        a = self.runs["on"]["a"]
        written = [r for r in a["g3"] if r["kind"] == "g3_store" and r["event"] == "written"]
        self.assertTrue(written, a["g3"])
        last = written[-1]
        self.assertEqual((last["st"], last["hv"], last["sync"]), ("S", 1, 0))
        self.assertGreaterEqual(last["mono_ns"], int(137e9))          # 5 s after the stop at 132 s
        fields = a["store"].split()
        self.assertEqual((fields[4], fields[5]), ("S", "7"))          # heading | position | departure
        stored = int(fields[6]) / 100.0
        self.assertLess(abs(wrap180(stored - self.park_heading)), 3.0, (stored, self.park_heading))
        self.assertLessEqual(int(fields[7]), 6000)
        # Lazy token (fourth fix): boot A drove, so its token write (store
        # path, no fsync) landed before its first record; the worker-boot
        # file names A.
        tokens = [r for r in a["g3"] if r["kind"] == "g3_store" and r["event"] == "token"]
        self.assertEqual([(r["result"], r["reason"], r["prev"]) for r in tokens], [("written", "moved", "none")])
        self.assertLess(tokens[0]["mono_ns"], written[0]["mono_ns"])
        self.assertEqual(a["worker"], "mx5g3worker 1 %s\n" % BOOT_A)
        loaded = [r for r in a["g3"] if r["kind"] == "g3_store" and r["event"] == "missing"]
        self.assertEqual([(r["prev"], r["swap"]) for r in loaded], [("none", "lazy")])

    def test_on_restores_chain_depart_until_the_first_exit_fix(self):
        b = self.runs["on"]["b"]
        loaded = [r for r in b["g3"] if r["kind"] == "g3_store" and r["event"] == "loaded"]
        self.assertEqual([(r["g3"], r["reason"], r["prev"]) for r in loaded], [("CARRIED", "chain_depart", BOOT_A[:8])])
        self.assertEqual((self.runs["on"]["a"]["token"], b["token"]),
                         ("mx5g3start 1 %s\n" % BOOT_A, "mx5g3start 1 %s\n" % BOOT_B))
        start = [r for r in b["g3"] if r["kind"] == "g3_send" and r["event"] == "start"]
        self.assertEqual(len(start), 1)
        self.assertEqual((start[0]["garage"], start[0]["rev"]), (1, -1))
        self.assertFalse(any(s["choice"] == 6 for s in b["sends"]))
        nofix = [s for s in b["sends"] if s["choice"] == 4 and s["sent"] != s["orig"]]
        self.assertGreater(len(nofix), 20, "NO_FIX speed sends must carry the propagated G3 bearing")
        for s in nofix:
            self.assertTrue(s["g3_bearing"])
            self.assertLess(s["t_ns"], int(B_EXIT * 1e9))
            self.assertEqual((s["utc"], s["sent"][0]), (0, 1))
            self.assertLess(abs(wrap180(s["sent"][1] / 1e6 - self.truth_b(s["t_ns"]))), 5.0, s)
        end = [r for r in b["g3"] if r["kind"] == "g3_send" and r["event"] == "end"]
        self.assertEqual([(r["by"], r["why"], r["sent"]) for r in end],
                         [("fix", "first_fix", len(nofix))])
        # Departure mark: the restored S record was replaced by M when boot B left.
        marks = [r for r in b["g3"] if r["kind"] == "g3_store" and r["event"] == "written" and r["st"] == "M"]
        self.assertEqual(len(marks), 1)
        self.assertGreaterEqual(marks[0]["mono_ns"], int(40e9))
        self.assertEqual(b["store"].split()[4], "M")

    def test_departure_row_budget_while_waiting_for_movement(self):
        with tempfile.TemporaryDirectory() as root:
            write_trip(root, BOOT_B, lambda t: 0, lambda t: 0, self.park_heading,
                       1050, 1100, None)
            for filename, key in (("g3-heading.v1", "store"), ("g3-last-start", "token")):
                Path(root, filename).write_text(self.runs["on"]["a"][key])
            subprocess.run([base.TOOL, "--trip", root, "--real-only", "--g3", "on",
                            "--g3-send", "on", "--g3-garage", "on", "--g3-store", root,
                            "--g3-out", str(Path(root, "rows"))], check=True, capture_output=True)
            journal = rows(Path(root, "rows"))
            self.assertTrue(any(r.get("event") == "wait" for r in journal))
            self.assertEqual(sum(r["kind"] == "g3_loc" for r in journal), 1024)

    def test_parked_packets_match_the_previous_policy(self):
        # With an observed forward latch, NO_FIX can carry before moving.
        # Even a FIX acquired at standstill must follow the original policy.
        with tempfile.TemporaryDirectory() as root:
            write_trip(root, BOOT_B, lambda t: 0, lambda t: 0, self.park_heading,
                       60, 40, None, reverse_at=((12, 1), (13, 0)),
                       lat0=self.states_b[0][1], lon0=self.states_b[0][2], utc0=1700003600)
            sends = {}
            for mode in ("off", "on"):
                store = Path(root, mode)
                store.mkdir()
                for filename, key in (("g3-heading.v1", "store"), ("g3-last-start", "token")):
                    (store / filename).write_text(self.runs["on"]["a"][key])
                output = str(store / "sends")
                subprocess.run([base.TOOL, "--trip", root, "--real-only", "--g3", "on",
                                "--g3-send", "on", "--g3-garage", "on", "--garage-exit-hold", mode,
                                "--g3-store", str(store), "--g3-send-out", output], check=True, capture_output=True)
                sends[mode] = rows(output)
            self.assertTrue(any(r.get("g3_bearing") for r in sends["off"]))
            self.assertTrue(any(r["choice"] == 6 for r in sends["off"]))
            self.assertEqual(sends["on"], sends["off"])

    def test_first_fix_and_movement_in_one_worker_tick(self):
        # FIX at 40.370, then five low-speed fixes and another NO_FIX span.
        # Both wheel receipts fall in the same tick as the first FIX.
        for offset, moved_first in ((0.055, True), (0.075, False)):
            with self.subTest(moved_first=moved_first), tempfile.TemporaryDirectory() as root:
                write_trip(root, BOOT_B, lambda t: 9 if t >= 40.30 else 0, lambda t: 0,
                           self.park_heading, 58, 40, None, reverse_at=((12, 1), (13, 0)),
                           lat0=self.states_b[0][1], lon0=self.states_b[0][2], utc0=1700003600,
                           motion_offset=offset)
                polls = Path(root, "collector.0.jsonl")
                data = rows(polls)
                for r in data:
                    if r.get("receipt_ns", 0) >= 46e9:
                        r.update(utc_s=0, kmh=4)
                    elif r.get("receipt_ns", 0) >= 40e9:
                        r["kmh"] = 2
                polls.write_text("".join(json.dumps(r, separators=(",", ":")) + "\n" for r in data))
                result = {}
                for mode in ("off", "on"):
                    store = Path(root, mode)
                    store.mkdir()
                    for filename, key in (("g3-heading.v1", "store"), ("g3-last-start", "token")):
                        (store / filename).write_text(self.runs["on"]["a"][key])
                    subprocess.run([base.TOOL, "--trip", root, "--real-only", "--g3", "on",
                                    "--g3-garage", "on", "--g3-send", "on", "--garage-exit-hold", mode,
                                    "--g3-store", store, "--g3-send-out", store / "sends",
                                    "--g3-out", store / "journal"], check=True, capture_output=True)
                    result[mode] = rows(store / "sends")
                def later_carries(packets):
                    return [r for r in packets if r["t_ns"] > 40.37e9 and
                            (r["choice"] == 6 or r.get("g3_bearing"))]
                control = later_carries(result["off"])
                self.assertEqual({bool(r["utc"]) for r in control}, {False, True})
                if moved_first:
                    self.assertEqual(len(later_carries(result["on"])), 0, "bearing resumed after first FIX")
                    ends = [r["why"] for r in rows(store / "journal")
                            if r["kind"] == "g3_send" and r["event"] == "end"]
                    self.assertEqual(ends, ["first_fix"])
                else:
                    self.assertEqual(result["on"], result["off"])

    def test_mark_diagnostics_follow_replay_policy(self):
        for mode in ("on", "packet"):
            row, = [r for r in self.runs[mode]["b"]["g3"] if r.get("mark") and r["event"] == "written"]
            if mode == "on":
                self.assertEqual(row["trigger"], "distance")
                self.assertEqual(row["turn_deg"], 0.0)
            else:
                self.assertNotIn("trigger", row)
                self.assertNotIn("turn_deg", row)
            # The next S write can replace last_write. Keep the mark in the boot report.
            park = next(r for r in reversed(self.runs["on"]["a"]["g3"])
                        if r["event"] == "written" and r["st"] == "S")
            auditor = analyze_logs.Auditor()
            auditor.consume(row, "replay")
            auditor.consume(dict(park, seq=row["seq"] + 1, mono_ns=row["mono_ns"] + int(10e9)), "replay")
            boot, = auditor.report()["g3"]["boots"]
            self.assertEqual(boot["last_write"]["st"], "S")
            mark, = boot.get("departure_marks", [])
            self.assertEqual((mark["seq"], mark["m_b"], mark["mono_ns"]), (row["seq"], row["m_b"], row["mono_ns"]))
            self.assertEqual((mark.get("trigger"), mark.get("turn_deg")), (row.get("trigger"), row.get("turn_deg")))

    def test_analyzer_reads_generated_garage_ends(self):
        # A straight 10 m/s departure reaches the cap 100 s after moving.
        with tempfile.TemporaryDirectory() as root:
            write_trip(root, BOOT_B, lambda t: 36 if t >= 40 else 0, lambda t: 0,
                       self.park_heading, 150, 200, None)
            for filename, key in (("g3-heading.v1", "store"), ("g3-last-start", "token")):
                Path(root, filename).write_text(self.runs["on"]["a"][key])
            output = os.path.join(root, "g3.jsonl")
            subprocess.run([base.TOOL, "--trip", root, "--real-only", "--g3", "on", "--g3-send", "on",
                            "--g3-garage", "on", "--g3-store", root, "--g3-out", output],
                           check=True, capture_output=True)
            cap_rows = rows(output)
        for reason, why, generated in (("fix", "first_fix", self.runs["on"]["b"]["g3"]),
                                       ("cap", "garage_1km", cap_rows)):
            with self.subTest(reason=reason):
                auditor = analyze_logs.Auditor()
                for row in generated:
                    auditor.consume(row, "replay")
                send = auditor.report()["g3"]["send"]
                self.assertEqual(send["end_reasons"], {reason: 1})
                self.assertEqual(send["boots"][0]["end"]["why"], why)

    def test_near_limit_park_keeps_one_bearing_source(self):
        # Use the same synthetic descent and exit, with a previous drive that
        # spent nearly the whole admission budget. Keep its position and CRC valid.
        for policy in ("stable", "packet", "cumulative"):
            with self.subTest(policy=policy), tempfile.TemporaryDirectory() as store:
                fields = self.runs["on"]["a"]["store"].split()[:-1]
                fields[7] = "5990"
                record = " ".join(fields)
                with open(os.path.join(store, "g3-heading.v1"), "w") as f:
                    f.write(f"{record} {zlib.crc32(record.encode()):08x}\n")
                with open(os.path.join(store, "g3-last-start"), "w") as f:
                    f.write(self.runs["on"]["a"]["token"])
                output = os.path.join(store, "sends.jsonl")
                args = [base.TOOL, "--trip", self.trip_b, "--real-only", "--g3", "on", "--g3-send", "on",
                        "--g3-garage", "on", "--g3-store", store, "--g3-send-out", output]
                if policy != "stable":
                    args += ["--garage-exit-hold", "off"]
                if policy == "cumulative":
                    args += ["--garage-exit-budget", "off"]
                result = subprocess.run(args, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr[:200])
                sends = rows(output)
                ramp = [r for r in sends if 51e9 < r["t_ns"] < B_EXIT * 1e9 and r["choice"] == 4]
                self.assertTrue(ramp)
                flags = [bool(r.get("g3_bearing")) for r in ramp]
                if policy == "packet":
                    update = [bool(r.get("g3_bearing")) for r in ramp
                              if abs(r["t_ns"] // 10**9 - B_COURSE_UPDATE) <= 1]
                    self.assertEqual(update, [True, False, True])
                else:
                    self.assertEqual(set(flags), {policy == "stable"}, "one bearing source on the ramp")
                self.assertFalse(any(r["choice"] == 6 for r in sends if r["utc"]))

    def test_nofix_bearing_off_keeps_1016_garage_sends_and_counts(self):
        on, off = self.runs["packet"]["b"], self.runs["nofix-off"]["b"]
        self.assertTrue(any(s.get("g3_bearing") for s in on["sends"]))
        self.assertFalse(any("g3_bearing" in s for s in off["sends"]))
        self.assertEqual([s["choice"] for s in on["sends"]], [s["choice"] for s in off["sends"]])
        for a, b in zip(on["sends"], off["sends"]):
            if a.get("g3_bearing"):
                self.assertEqual((b["choice"], b["sent"]), (4, b["orig"]))
            else:
                self.assertEqual(a, b)
        end = [r for r in off["g3"] if r["kind"] == "g3_send" and r["event"] == "end"]
        # The 1.0.16 window counts FIX only, including the carried FIX at the exit.
        self.assertEqual([(r["sent"], r["stock"]) for r in end], [(1, 2)])

    def test_off_is_beta16(self):
        a, b = self.runs["off"]["a"], self.runs["off"]["b"]
        # The marker keeps the start-time swap (no token row, no worker-boot file).
        self.assertEqual((a["token"], b["token"], a["worker"], b["worker"]),
                         ("mx5g3start 1 %s\n" % BOOT_A, "mx5g3start 1 %s\n" % BOOT_B, "", ""))
        self.assertFalse([r for r in a["g3"] + b["g3"] if r.get("event") == "token"])
        self.assertFalse([r for r in a["g3"] if r["kind"] == "g3_store" and r["event"] == "written"])
        self.assertEqual([(r["event"], r["reason"]) for r in b["g3"] if r["kind"] == "g3_store"][:1],
                         [("missing", "missing")])
        self.assertFalse([s for s in b["sends"] if s["sent"] != s["orig"]])
        self.assertFalse([r for r in b["g3"] if r["kind"] == "g3_send" and r["event"] == "start"])

    def test_gap_boot_refuses_the_carry(self):
        # Review P1: the record of boot A is not carried when another product
        # boot started in between (it might have moved the car unmarked).
        b = self.runs["gap"]["b"]
        loaded = [r for r in b["g3"] if r["kind"] == "g3_store" and r["event"] == "loaded"]
        self.assertEqual([(r["g3"], r["reason"], r["prev"]) for r in loaded],
                         [("CARRIED_UNVERIFIED", "not_prev_boot", BOOT_X[:8])])
        self.assertFalse([s for s in b["sends"] if s["sent"] != s["orig"]])
        self.assertFalse([r for r in b["g3"] if r["kind"] == "g3_send" and r["event"] == "start"])
        self.assertEqual(self.runs["gap"]["a"]["store"], self.runs["on"]["a"]["store"])

    def test_mismatched_stored_chain_keeps_stock_nofix_bearing(self):
        b = self.runs["broken"]["b"]
        restore = next(r for r in b["g3"] if r["kind"] == "g3_store")
        with self.subTest(check="restore"):
            self.assertEqual((restore["event"], restore["reason"], restore["prev"]),
                             ("rejected", "chain_broken", BOOT_A[:8]))
        eligible = [s for s in b["sends"] if s["choice"] == 4]
        self.assertTrue(eligible, "expected eligible choice-4 sends")
        changed = sum(s["sent"] != s["orig"] for s in eligible)
        self.assertEqual(changed, 0, f"{len(eligible)} eligible choice-4 sends")

    def test_writer_lag_holds_the_mark_while_replacing(self):
        # --writer-lag-ms 150: boot A still stores its final garage park (the
        # idle rule allows up to 300 ms); boot B's departure mark waits while
        # BETA replaces (NO_FIX/SPEED_ENGAGED in the garage) and lands only
        # once BETA stops replacing at the exit; the sends are those of "on".
        on, lag = self.runs["on"], self.runs["lag"]
        self.assertEqual(lag["a"]["store"], on["a"]["store"])
        marks = [r for r in lag["b"]["g3"] if r["kind"] == "g3_store" and r["event"] == "written" and r["st"] == "M"]
        on_marks = [r for r in on["b"]["g3"] if r["kind"] == "g3_store" and r["event"] == "written" and r["st"] == "M"]
        self.assertEqual((len(marks), len(on_marks)), (1, 1))
        self.assertLess(on_marks[0]["mono_ns"], int(45e9))
        self.assertGreaterEqual(marks[0]["mono_ns"], int(B_EXIT * 1e9))
        self.assertEqual(lag["b"]["store"].split()[4], "M")
        self.assertEqual(lag["b"]["sends"], on["b"]["sends"])

    def test_sends_differ_only_in_the_bearing_of_overlaid_locations(self):
        # Bytes 40 and 44..47 only (the record holds no other payload byte).
        for name in ("a", "b"):
            on, off = self.runs["on"][name], self.runs["off"][name]
            self.assertEqual(on["journal"], off["journal"])           # BETA rows unchanged
            self.assertEqual(len(on["sends"]), len(off["sends"]))
            for x, y in zip(on["sends"], off["sends"]):
                self.assertEqual(x["orig"], y["orig"])
                if x["choice"] == 6 or (x["choice"] == 4 and x["sent"] != x["orig"]):
                    self.assertEqual(y["sent"], y["orig"])
                else:
                    self.assertEqual(x["sent"], y["sent"])


A_OFF = 134.0           # ignition off 2 s after the stop at 132 s (below the 5 s garage park)


@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built")
class G3GarageIgnitionOffChain(unittest.TestCase):
    """The default the installer now leaves (validation/G3_GARAGE_DEFAULT_ON_2026-11-10.md):
    garage carry on, and the final garage park ends by ignition-off before the
    5 s park rule. Boot A's record is the ignition-off write
    (validation/G3_IGNITION_OFF_2026-11-10.md); boot B carries it."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mx5dr-g3-garage-off-")
        root = cls.tmp.name
        trips = {}
        for name in ("a", "b"):
            trips[name] = os.path.join(root, name)
            os.mkdir(trips[name])
        states_a = write_trip(trips["a"], BOOT_A, speed_a, yaw_a, 90.0, A_END, 0.0, A_LOST,
                              reverse_at=((12.0, 1), (12.1, 0)), yaw_end=A_OFF)
        cls.park_heading = states_a[-1][3]
        cls.states_b = write_trip(trips["b"], BOOT_B, speed_b, yaw_b, cls.park_heading, B_END, B_EXIT, None,
                                  lat0=states_a[-1][1], lon0=states_a[-1][2], utc0=1700003600)
        store = os.path.join(root, "store")
        os.mkdir(store)
        cls.out = {}
        for name in ("a", "b"):
            prefix = os.path.join(root, name + "-run")
            p = subprocess.run(
                [base.TOOL, "--trip", trips[name], "--real-only", "--report", prefix + ".json", "--csv", prefix + ".csv",
                 "--journal", prefix + ".jsonl", "--g3", "on", "--g3-store", store, "--g3-garage", "on",
                 "--g3-send", "on", "--g3-out", prefix + ".g3.jsonl", "--g3-send-out", prefix + ".sends.jsonl"],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=600)
            assert p.returncode == 0, p.stderr
            with open(os.path.join(store, "g3-heading.v1")) as f:
                record = f.read()
            cls.out[name] = dict(g3=rows(prefix + ".g3.jsonl"), sends=rows(prefix + ".sends.jsonl"), store=record)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_boot_a_stores_the_park_at_ignition_off(self):
        a = self.out["a"]
        written = [r for r in a["g3"] if r["kind"] == "g3_store" and r["event"] == "written"]
        self.assertTrue(written, a["g3"])
        last = written[-1]
        # With fsync: the pipeline fault at the break ended BETA's replacement
        # (the park rule's "no fsync while BETA replaces" no longer applies).
        self.assertEqual((last["st"], last["hv"], last["sync"], last.get("off")), ("S", 1, 1, 1), last)
        # At the break (the yaw stream ended at 134 s), not at the 5 s park (137 s).
        self.assertGreaterEqual(last["mono_ns"], int(A_OFF * 1e9))
        self.assertLess(last["mono_ns"], int((A_OFF + 2.0) * 1e9))
        fields = a["store"].split()
        self.assertEqual((fields[4], fields[5]), ("S", "7"))
        stored = int(fields[6]) / 100.0
        self.assertLess(abs(wrap180(stored - self.park_heading)), 3.0, (stored, self.park_heading))
        self.assertLessEqual(int(fields[7]), 6000)

    def test_boot_b_carries_the_ignition_off_heading_on_departure(self):
        b = self.out["b"]
        loaded = [r for r in b["g3"] if r["kind"] == "g3_store" and r["event"] == "loaded"]
        self.assertEqual([(r["g3"], r["reason"], r["prev"]) for r in loaded], [("CARRIED", "chain_depart", BOOT_A[:8])])
        carried = [s for s in b["sends"] if s.get("g3_bearing")]
        self.assertTrue(carried)
        for s in carried:
            err = wrap180(s["sent"][1] / 1e6 - self.states_b[int(round(s["t_ns"] / 1e9 / 0.01))][3])
            self.assertLess(abs(err), 5.0, s)
        self.assertEqual(b["store"].split()[4], "M")          # departure mark when boot B left


if __name__ == "__main__":
    unittest.main()
