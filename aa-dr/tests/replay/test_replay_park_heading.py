"""Synthetic reverse parking. Stock manual gear codes are documented in
meters/daemon/cmumetersd.c (GearPosNotification, November 2026).
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import shutil
import zlib
import tempfile
import unittest

import test_replay_g3_garage as garage


def trace_with_gap(trace, sensor):
    """A 300 ms wheel or yaw hole after explicit reverse at 125 s."""
    seq = 0
    rows = [json.loads(line) for line in trace.splitlines()]
    for row in rows:
        if row["kind"] != "motion_batch":
            continue
        kept = []
        for event in row["events"]:
            if event[0] == sensor and 126e9 < event[2] < 126.2e9:
                if sensor == 1 or event[2] > 126.1e9:
                    continue
                # An empty gyro window identifies the hole early. A silent
                # timeout would also drop queued wheels and mask the yaw guard.
                event[2], event[4], event[8] = 126060000000, 0, 0
            seq += 1
            event[1] = seq  # preserve transport continuity
            kept.append(event)
        row["events"] = kept
    return "".join(json.dumps(row, separators=(",", ":")) + "\n" for row in rows)


class ReversePark(unittest.TestCase):
    def test_chain_uses_previous_output_and_rejects_lost_evidence(self):
        tool = Path(garage.__file__).resolve().parents[2] / "tools/replay_garage_chain.py"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            first, second = root / "a", root / "b"
            first.mkdir()
            second.mkdir()
            states = garage.write_trip(first, garage.BOOT_A, garage.speed_a, garage.yaw_a,
                                       90, garage.A_END, 0, garage.A_LOST, reverse_at=[(125, 1)])
            last = states[-1]
            garage.write_trip(second, garage.BOOT_B, garage.speed_b, garage.yaw_b,
                              last[3], garage.B_END, garage.B_EXIT, None,
                              lat0=last[1], lon0=last[2], utc0=1700003600)
            manifest = root / "boots.json"
            boots = [dict(number=1, boot=garage.BOOT_A, trip=str(first)),
                     dict(number=2, boot=garage.BOOT_B, trip=str(second))]
            manifest.write_text(json.dumps(boots))
            def chain(name, seed=None):
                out = root / name
                args = [sys.executable, "-I", str(tool), str(manifest), str(out),
                        "--binary", os.path.abspath(garage.base.TOOL)]
                if seed:
                    args.extend(["--seed", str(seed)])
                result = subprocess.run(args, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                sends = garage.rows(out / "2" / "sends.jsonl")
                rows = garage.rows(out / "2" / "g3.jsonl")
                loc = [r for r in rows if r["kind"] == "g3_loc"]
                if name == "confirmed":
                    self.assertTrue(loc, "departure must keep the selected and stock bearings")
                for row, packet in zip(loc, sends):
                    self.assertEqual(row["d"][0], packet["t_ns"] // 1000000)
                return sum(bool(r.get("g3_bearing") or r["choice"] == 6) for r in sends if not r["utc"])
            def gear(sec, gen, src, value, **delivery):
                with (first / "trace.0.jsonl").open("a") as trace:
                    print(json.dumps(dict(kind="g3_gear", mono_ns=sec*10**9, gen=gen,
                                          src=src, gear=value, **delivery), separators=(",", ":")), file=trace)
            gear(10, 1, 1, 4)  # cached forward only
            self.assertEqual(chain("cached"), 0)
            trace = first / "trace.0.jsonl"
            cached = trace.read_bytes()
            # Same original timestamp as the positive control. A worker
            # attaching after the last FIX cannot certify it retroactively.
            gear(25, 1, 2, 4, at_ns=120*10**9)
            self.assertEqual(chain("late-attach"), 0)
            trace.write_bytes(cached)
            for value in (0, 14):
                with self.subTest(gear=value):
                    gear(25, 1, 2, value)
                    self.assertEqual(chain("gear-" + str(value)), 0)
                trace.write_bytes(cached)
            gear(25, 1, 2, 4)
            carriers = chain("confirmed")
            self.assertGreater(carriers, 0)
            print(f"confirmed reverse park: {carriers} pre-FIX heading sends")
            complete = trace.read_text()
            for sensor in (1, 2):
                with self.subTest(missing_sensor=sensor):
                    trace.write_text(trace_with_gap(complete, sensor))
                    self.assertEqual(chain("gap-" + str(sensor)), 0)
            trace.write_text(complete)
            gear(145, 2, 0, 0)  # SAVE LOGS, collector exits at the same park
            self.assertEqual(chain("parked-close"), carriers)
            trace.write_text(complete)
            gear(128, 2, 0, 0)  # service owner lost while the car turns
            self.assertEqual(chain("lost"), 0)
            manifest.write_text(json.dumps(boots[1:]))
            for mode in ("M", "wrong-token", "oversize", "observation-ended"):
                with self.subTest(mode=mode):
                    seed = root / ("seed-" + mode)
                    shutil.copytree(root / "confirmed/1/store", seed)
                    path = seed / "g3-heading.v1"
                    fields = path.read_text().split()[:-1]
                    if mode == "M":
                        fields[4:8] = ["M", "4", "0", "0"]
                    if mode == "oversize":
                        fields[7] = "6001"
                    prefix = " ".join(fields)
                    path.write_text(f"{prefix} {zlib.crc32(prefix.encode()):08x}\n")
                    token = seed / "g3-last-start"
                    if mode == "wrong-token":
                        token.write_text(f"mx5g3start 1 {garage.BOOT_X}\n")
                    if mode == "observation-ended":
                        token.write_text(f"mx5g3end 1 {garage.BOOT_A} observation_ended\n")
                    self.assertEqual(chain(mode, seed), 0)

    def test_departure_rows_end_with_the_send_decision(self):
        with tempfile.TemporaryDirectory() as tmp:
            trip = Path(tmp)
            store = trip / "store"
            store.mkdir()
            garage.write_trip(trip, garage.BOOT_A, lambda t: 0, lambda t: 0,
                              90, 40, 50, None)
            subprocess.run([os.path.abspath(garage.base.TOOL), "--trip", str(trip),
                            "--real-only", "--g3", "on", "--g3-garage", "on",
                            "--g3-send", "on", "--g3-store", str(store), "--g3-out", "rows"],
                           cwd=tmp, stdout=subprocess.DEVNULL, check=True)
            rows = garage.rows(trip / "rows")
            end = next(i for i, r in enumerate(rows)
                       if r["kind"] == "g3_send" and r["event"] == "none")
            self.assertFalse(any(r["kind"] == "g3_loc" for r in rows[end:]),
                             "departure rows continued after garage carry was refused")

    def test_confirmed_course_survives_reverse_parking(self):
        with tempfile.TemporaryDirectory() as tmp:
            trip = Path(tmp)
            store = trip / "store"
            store.mkdir()
            states = garage.write_trip(trip, garage.BOOT_A, garage.speed_a, garage.yaw_a,
                                       90, garage.A_END, 0, garage.A_LOST,
                                       reverse_at=[(125, 1), (132, 0)])
            with (trip / "trace.0.jsonl").open("a") as trace:
                for sec, source, value in [(10, 1, 0), (25, 2, 4), (125, 2, 14), (132, 2, 0)]:
                    print(json.dumps(dict(kind="g3_gear", mono_ns=sec * 10**9, gen=1,
                                          src=source, gear=value), separators=(",", ":")), file=trace)
            subprocess.run([os.path.abspath(garage.base.TOOL), "--trip", str(trip),
                            "--real-only", "--g3", "on", "--g3-garage", "on",
                            "--g3-store", str(store), "--g3-out", "rows"], cwd=tmp,
                           stdout=subprocess.DEVNULL, check=True)
            park = (store / "g3-heading.v1").read_text().split()
            self.assertEqual(park[4], "S")
            self.assertEqual(int(park[5]), 5, "reverse park needs a heading-only S record")
            self.assertLess(abs(garage.wrap180(int(park[6]) / 100 - states[-1][3])), 8)
            self.assertGreater(int(park[7]), 500)
            writes = [r for r in garage.rows(trip / "rows") if r.get("event") == "written"]
            self.assertIn("ref", writes[-1], "park write must identify the gear-confirmed reference")
            self.assertEqual(writes[-1]["ref"][2:5], [2, 4, 1])
            self.assertGreater(writes[-1]["ref"][7], 0)
            self.assertEqual(writes[-1]["ref"][11], 0)
            raw = [r for r in garage.rows(trip / "rows") if r.get("kind") == "g3_raw"]
            self.assertEqual({r["sensor"] for r in raw}, {"wheel", "yaw"})
            resume = [r for r in garage.rows(trip / "rows") if "pre" in r]
            self.assertTrue(resume, "start or first admitted wheel must report pre-session rotation")
