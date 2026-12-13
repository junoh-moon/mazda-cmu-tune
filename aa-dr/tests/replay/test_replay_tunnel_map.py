"""Tunnel centreline steering in the BETA replay harness
(validation/TUNNEL_MAP_STEER_2026-11-14.md).

1. Byte identity: without --map, with a map whose only chain does not match
   the loss, with an invalid map file and with a matching map next to the
   owner marker tunnelmap-off, the report, CSV, BETA journal, record rows and
   stdout of build/replay_beta are byte-identical.
2. A matching chain locks at the synthetic tunnel of test_replay_beta: the
   report's real_outage_list and the exit_jump row carry the lock.
3. A boot that continues into the next rotation (trace.1 holds its boot row,
   trace.0 its later rows without one) replays like the unrotated journal,
   also when trace.1 holds another boot before it (the vehicle journals the
   real-data check replays).
4. A matching chain in the retired float format (MX5TUN01 v1) is not loaded.
Synthetic receipt-time data only: not vehicle, phone or DHU evidence.
"""
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import unittest

import test_replay_beta as base

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import osm_tunnels  # noqa: E402


def run(trip, out, *extra):
    args = [base.TOOL, "--trip", trip, "--real-only", "--report", out + ".json", "--csv", out + ".csv",
            "--journal", out + ".jsonl", "--record-out", out + ".rec.jsonl"] + list(extra)
    return subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=600)


def read(path):
    with open(path, "rb") as f:
        return f.read()


def chain_bin(path, east_shift_m, v1=False):
    """One 600 m chain along the fixture's road through the last fix before
    the tunnel (50 m behind it), shifted east by east_shift_m."""
    states = base.truth()
    s = states[int(round((base.TUNNEL[0] - 1 + 0.37) / 0.01))]
    lat, lon, course = s[1], s[2], math.radians(s[3])
    m, p = base.meters_per_degree(lat)
    pts = []
    for along in (-50.0, 550.0):
        north, east = along * math.cos(course), along * math.sin(course) + east_shift_m
        pts.append([int(round((lat + north / m) * 1e7)), int(round((lon + east / p) * 1e7))])
    db = dict(chains=[dict(id=0, pts=pts, len_m=600.0, oneway=True, end="portal")])
    with open(path, "wb") as f:
        if not v1:
            f.write(osm_tunnels.bin_image(db, osm_tunnels.BIN_MIN_LENGTH_M))
            return
        # The retired MX5TUN01 v1 layout: f32 degrees.
        lats, lons = [q[0] / 1e7 for q in pts], [q[1] / 1e7 for q in pts]
        f.write(b"MX5TUN01" + struct.pack("<IIII", 1, 1, 2, 0) +
                struct.pack("<IHHfffffI", 0, 2, 1, 600.0, min(lats), max(lats), min(lons), max(lons), 0) +
                b"".join(struct.pack("<ff", a, b) for a, b in zip(lats, lons)))


@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built (make test-replay-beta)")
class TunnelMapReplay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.trip = os.path.join(cls.tmp.name, "trip")
        os.mkdir(cls.trip)
        base.write_fixture(cls.trip)
        for name in ("match", "nomatch", "invalid", "off", "v1"):
            os.mkdir(os.path.join(cls.tmp.name, name))
        chain_bin(os.path.join(cls.tmp.name, "match", "tunnels-v1.bin"), 0.0)
        chain_bin(os.path.join(cls.tmp.name, "nomatch", "tunnels-v1.bin"), 100.0)
        chain_bin(os.path.join(cls.tmp.name, "off", "tunnels-v1.bin"), 0.0)
        chain_bin(os.path.join(cls.tmp.name, "v1", "tunnels-v1.bin"), 0.0, v1=True)
        with open(os.path.join(cls.tmp.name, "off", "tunnelmap-off"), "w"):
            pass
        with open(os.path.join(cls.tmp.name, "invalid", "tunnels-v1.bin"), "wb") as f:
            f.write(b"MX5TUN02" + b"\x02\x00\x00\x00" + b"\xff" * 40)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def outputs(self, out, result):
        self.assertEqual(result.returncode, 0, result.stderr)
        return (result.stdout,) + tuple(read(out + ext) for ext in (".json", ".csv", ".jsonl", ".rec.jsonl"))

    def test_no_lock_is_byte_identical(self):
        out = os.path.join(self.tmp.name, "base")
        baseline = self.outputs(out, run(self.trip, out))
        report = json.loads(baseline[1])
        outages = report["real_outage_list"]
        self.assertEqual(len(outages), 1)
        self.assertEqual(outages[0]["map"], 0)
        self.assertGreater(outages[0]["duration_s"], 20)
        for name in ("nomatch", "invalid", "off", "missing", "v1"):
            out = os.path.join(self.tmp.name, "with-" + name)
            result = run(self.trip, out, "--map", os.path.join(self.tmp.name, name, "tunnels-v1.bin"))
            self.assertIn(b"replay_beta: map none" if name != "nomatch" else b"replay_beta: map loaded", result.stderr)
            got = self.outputs(out, result)
            # Positions, report, CSV and journal are the baseline's bytes. The
            # record rows are too, but a loaded map adds its one check row for
            # the outage (record only: why it did not engage).
            self.assertEqual(got[:4], baseline[:4], name)
            checks = [line for line in got[4].splitlines(True) if b'"kind":"tunnel_map"' in line]
            self.assertEqual(b"".join(line for line in got[4].splitlines(True) if line not in checks), baseline[4], name)
            self.assertNotIn(b'"kind":"tunnel_map"', baseline[4])
            if name != "nomatch":
                self.assertEqual(checks, [], name)
                continue
            self.assertEqual(len(checks), 1)
            check = json.loads(checks[0])
            self.assertEqual((check["ev"], check["out"]), ("skip", 1))
            self.assertIn(check["why"], ("side", "no_chain"))

    def test_matching_chain_locks(self):
        out = os.path.join(self.tmp.name, "matched")
        result = run(self.trip, out, "--map", os.path.join(self.tmp.name, "match", "tunnels-v1.bin"))
        self.assertEqual(result.returncode, 0, result.stderr)
        with open(out + ".json") as f:
            outage = json.load(f)["real_outage_list"][0]
        self.assertEqual((outage["map"], outage["release"], outage["release_s"]), (1, "none", None))
        self.assertEqual(round(outage["map_len_m"]), 600)
        self.assertIsNotNone(outage["sens_jump_m"])
        # The fixture's road is straight in the tunnel: both stay close.
        self.assertLess(outage["jump_m"], 25.0)
        with open(out + ".rec.jsonl") as f:
            exits = [json.loads(line) for line in f if '"exit_jump"' in line]
        self.assertEqual(len(exits), 1)
        self.assertEqual((exits[0]["map"], exits[0]["map_len"], exits[0]["map_rel"]), (1, 600, "none"))
        self.assertAlmostEqual(exits[0]["sens_jump_m"], outage["sens_jump_m"], delta=0.11)
        # The check row of the same outage says why it engaged, with the
        # values of that one check (the chain is 600 m, the fix on its line).
        with open(out + ".rec.jsonl") as f:
            checks = [json.loads(line) for line in f if '"kind":"tunnel_map"' in line]
        self.assertEqual([(c["ev"], c["why"], c["out"], c["cand"], c["len"]) for c in checks],
                         [("lock", "match", 1, 1, 600)])
        self.assertLess(abs(checks[0]["side_m"]), 15.0)
        self.assertTrue(-60.0 <= checks[0]["s_m"] <= 150.0)
        self.assertLess(abs(checks[0]["dh"]), 20.0)

    def test_chain_distance_starts_at_the_moved_fix(self):
        # GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md): the outage
        # starts at the last fix moved to where the car is now, while the chain
        # is matched with the fix where the receiver measured it. The distance
        # along the chain must start at the moved place too: every later
        # along-chain distance is ahead of the unmoved run by the move of the
        # anchor (1.25 s at 40 km/h; the collector rows of the fixture carry no
        # LDS write time, so the default age applies).
        def exit_s(name, *extra):
            out = os.path.join(self.tmp.name, name)
            result = run(self.trip, out, "--map", os.path.join(self.tmp.name, "match", "tunnels-v1.bin"), *extra)
            self.assertEqual(result.returncode, 0, result.stderr)
            with open(out + ".rec.jsonl") as f:
                exits = [json.loads(line) for line in f if '"exit_jump"' in line]
            self.assertEqual((len(exits), exits[0]["map"], exits[0]["map_rel"]), (1, 1, "none"))
            return exits[0]["map_s"]
        unmoved, moved = exit_s("s-off", "--position-shift", "off"), exit_s("s-on", "--position-shift", "on")
        self.assertAlmostEqual(moved - unmoved, 1.25 * 40.0 / 3.6, delta=0.5)



@unittest.skipUnless(os.access(base.TOOL, os.X_OK), "build/replay_beta not built (make test-replay-beta)")
class RotatedBootReplay(unittest.TestCase):
    def test_rotated_boot_is_read_whole(self):
        with tempfile.TemporaryDirectory() as tmp:
            whole, rotated = os.path.join(tmp, "whole"), os.path.join(tmp, "rotated")
            os.mkdir(whole)
            os.mkdir(rotated)
            base.write_fixture(whole)
            base.write_fixture(rotated)
            with open(os.path.join(rotated, "trace.0.jsonl")) as f:
                lines = f.readlines()
            other = json.dumps({"kind": "boot", "schema": 1, "pid": 1, "mono_ns": 1,
                                "boot_id": "00000000-0000-4000-8000-0000000000aa", "mode": 5,
                                "assist_ready": False}, separators=(",", ":")) + "\n"
            cut = len(lines) // 2
            with open(os.path.join(rotated, "trace.1.jsonl"), "w") as f:
                f.writelines([other] + lines[:cut])
            with open(os.path.join(rotated, "trace.0.jsonl"), "w") as f:
                f.writelines(lines[cut:])
            reports = []
            for d in (whole, rotated):
                out = os.path.join(tmp, os.path.basename(d) + ".json")
                p = subprocess.run([base.TOOL, "--trip", d, "--real-only", "--boot-id", base.BOOT, "--report", out],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=600)
                self.assertEqual(p.returncode, 0, p.stderr)
                with open(out) as f:
                    r = json.load(f)
                r["input"].pop("files")
                reports.append(r)
            self.assertEqual(reports[0], reports[1])
            self.assertEqual(len(reports[1]["real_outage_list"]), 1)


if __name__ == "__main__":
    unittest.main()
