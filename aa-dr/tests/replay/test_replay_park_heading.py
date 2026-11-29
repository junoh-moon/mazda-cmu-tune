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
                loc = [r for r in garage.rows(out / "2" / "g3.jsonl") if r["kind"] == "g3_loc"]
                self.assertTrue(loc, "departure must keep the selected and stock bearings")
                for row, packet in zip(loc, sends):
                    self.assertEqual(row["d"][0], packet["t_ns"] // 1000000)
                return sum(bool(r.get("g3_bearing") or r["choice"] == 6) for r in sends if not r["utc"])
            def gear(sec, gen, src, value):
                with (first / "trace.0.jsonl").open("a") as trace:
                    print(json.dumps(dict(kind="g3_gear", mono_ns=sec*10**9, gen=gen,
                                          src=src, gear=value), separators=(",", ":")), file=trace)
            gear(10, 1, 1, 4)  # cached forward only
            self.assertEqual(chain("cached"), 0)
            gear(25, 1, 2, 4)
            carriers = chain("confirmed")
            self.assertGreater(carriers, 0)
            print(f"confirmed reverse park: {carriers} pre-FIX heading sends")
            # A turn in the unobserved interval cannot be recovered. Remove
            # the yaw samples from the moving spiral after the last GPS fix.
            trace = first / "trace.0.jsonl"
            complete = trace.read_text()
            edited = []
            for line in complete.splitlines():
                row = json.loads(line)
                if row["kind"] == "motion_batch":
                    row["events"] = [e for e in row["events"] if not
                                     (e[0] == 2 and 123e9 < e[2] < 127e9)]
                edited.append(json.dumps(row, separators=(",", ":")))
            trace.write_text("\n".join(edited) + "\n")
            self.assertEqual(chain("yaw-gap"), 0)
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
