"""G3 record-only tracker in the BETA replay harness (validation/G3_RECORD_ONLY_2026-10-11.md).

1. The published LOCATION sequence is byte-identical with the tracker off, on
   and with a slow (3 s) store: build/replay_beta runs the same synthetic
   drive (with a 30 s park, so a parked record is written) three times and its
   report, CSV and BETA journal must not differ.
2. Optional private replay: MX5DR_G3_TRIPS="dir:dir:dir" (chronological trace
   directories, e.g. trip2:trip3:trip4) are replayed in order with one store
   directory, so each boot restores the previous boot's parked record; the
   carried and first-course errors are printed. Skipped cleanly when unset.
Synthetic or private receipt-time data only: not vehicle, phone or DHU evidence.
"""
import json
import os
import subprocess
import tempfile
import unittest
import zlib

import test_replay_beta as base

PARK = (120.0, 150.0)


def speed_with_park(t):
    if PARK[0] <= t < PARK[1]:
        return 0.0
    return base.speed_kmh(t)


def replay(trip, out, g3, store=None, extra=()):
    args = [base.TOOL, "--trip", trip, "--report", out + ".json", "--csv", out + ".csv",
            "--journal", out + ".jsonl", "--g3", g3, "--g3-out", out + ".g3.jsonl"]
    if store:
        args += ["--g3-store", store]
    args += list(extra)
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True,
                            timeout=600)
    return result


def read(path):
    with open(path, "rb") as f:
        return f.read()


def g3_rows(path):
    with open(path) as f:
        return [json.loads(line) for line in f if line.strip()]


@unittest.skipUnless(os.path.exists(base.TOOL), "build/replay_beta missing")
class G3ReplayIdentical(unittest.TestCase):
    def test_contradicted_course_at_the_first_stop(self):
        with tempfile.TemporaryDirectory() as trip, tempfile.TemporaryDirectory() as store:
            base.write_fixture(trip, tunnel=False, end=75, speed=lambda t: 2 if t < 60 else 0)
            path = os.path.join(trip, "collector.0.jsonl")
            with open(path) as f:
                rows = [json.loads(line) for line in f]
            for row in rows:
                if row.get("utc_s") and row["receipt_ns"] < 60e9:
                    row["kmh"] = 14
            with open(path, "w") as f:
                for row in rows:
                    f.write(json.dumps(row, separators=(",", ":")) + "\n")
            out = os.path.join(store, "garage.jsonl")
            subprocess.run([base.TOOL, "--trip", trip, "--real-only", "--g3", "on",
                            "--g3-garage", "on", "--g3-store", store, "--g3-out", out],
                           check=True, stdout=subprocess.DEVNULL)
            parked = [r for r in g3_rows(out) if r.get("event") == "written" and r["st"] == "S"]
            self.assertTrue(parked)
            self.assertEqual([r["hv"] for r in parked], [0])

    def test_sends_identical_with_tracker_off_on_and_slow_store(self):
        with tempfile.TemporaryDirectory() as trip, tempfile.TemporaryDirectory() as out, \
                tempfile.TemporaryDirectory() as store:
            base.write_fixture(trip, speed=speed_with_park)
            runs = {}
            for mode in ("off", "on", "slow"):
                result = replay(trip, os.path.join(out, mode), mode, store if mode == "on" else None)
                self.assertEqual(result.returncode, 0, result.stderr)
                runs[mode] = tuple(read(os.path.join(out, mode + ext)) for ext in (".json", ".csv", ".jsonl"))
            self.assertEqual(runs["off"], runs["on"])
            self.assertEqual(runs["off"], runs["slow"])
            self.assertEqual(read(os.path.join(out, "off.g3.jsonl")), b"")
            for mode in ("on", "slow"):
                rows = g3_rows(os.path.join(out, mode + ".g3.jsonl"))
                kinds = [(r["kind"], r["event"]) for r in rows]
                self.assertIn(("g3_store", "missing"), kinds)
                self.assertIn(("g3_first", "start"), kinds)
                self.assertIn(("g3_first", "course"), kinds)
                written = [r for r in rows if r["kind"] == "g3_store" and r["event"] == "written"]
                self.assertEqual(len(written), 1, rows)
                self.assertEqual((written[0]["st"], written[0]["hv"]), ("S", 1))
                self.assertGreaterEqual(written[0]["mono_ns"], int(PARK[0] * 1e9) + 15 * 10**9)
                if mode == "slow":
                    self.assertGreaterEqual(written[0]["lat_ms"], 3000.0)
            # The parked record exists and decodes as the next boot would see it.
            with open(os.path.join(store, "g3-heading.v1")) as f:
                text = f.read()
            self.assertTrue(text.startswith("mx5g3 1 1 " + base.BOOT + " S 3 "), text)


def carried_record(heading_cdeg, rt):
    """A parked record of an earlier boot at the fixture's start (the
    g3_heading.h text format, CRC32 IEEE = zlib.crc32)."""
    body = ("mx5g3 1 3 aaaaaaaa-1111-2222-3333-444444444444 S 3 %d 450 %d %d 50 0 %d 1000 none" %
            (heading_cdeg, round(base.LAT0 * 1e7), round(base.LON0 * 1e7), rt))
    return body + " %08x\n" % zlib.crc32(body.encode())


def parked_start(t):
    """Parked until 20 s (the motion stream starts at 10 s with zero wheels),
    then away east to 40 km/h; the first fix (utc > 0) comes at 30 s."""
    if t < 20:
        return 0.0
    return min(40.0, 4.0 * (t - 20))


@unittest.skipUnless(os.path.exists(base.TOOL), "build/replay_beta missing")
class G3BearingSendReplay(unittest.TestCase):
    """--g3-send on (validation/G3_SEND_2026-10-13.md) on the synthetic drive
    with a restored CARRIED record: only the bearing of FIX sends inside the
    window changes; everything else equals --g3-send off."""

    def run_pair(self, heading_cdeg):
        out_rows = {}
        with tempfile.TemporaryDirectory() as trip, tempfile.TemporaryDirectory() as out:
            base.write_fixture(trip, speed=parked_start)
            rt = 1760000000
            for mode in ("off", "on"):
                with tempfile.TemporaryDirectory() as store:
                    with open(os.path.join(store, "g3-heading.v1"), "w") as f:
                        f.write(carried_record(heading_cdeg, rt - 600))
                    prefix = os.path.join(out, mode)
                    result = subprocess.run(
                        [base.TOOL, "--trip", trip, "--report", prefix + ".json", "--csv", prefix + ".csv",
                         "--journal", prefix + ".jsonl", "--g3", "on", "--g3-store", store, "--g3-rt", str(rt),
                         "--g3-out", prefix + ".g3.jsonl", "--g3-send", mode, "--g3-send-out", prefix + ".sends.jsonl",
                         # Without the GPS lag shift: inside a bearing window the
                         # worker publishes no motion table, so on and off would
                         # also differ in what moved the coordinates.
                         "--position-shift", "off", "--real-only", "--check"],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, timeout=600)
                    self.assertEqual(result.returncode, 0, result.stderr)
                out_rows[mode] = dict(journal=read(prefix + ".jsonl"), g3=g3_rows(prefix + ".g3.jsonl"),
                                      sends=g3_rows(prefix + ".sends.jsonl"), csv=read(prefix + ".csv"))
        return out_rows

    def test_on_differs_only_in_bearing(self):
        runs = self.run_pair(9000)
        on, off = runs["on"], runs["off"]
        self.assertEqual(on["journal"], off["journal"])                      # BETA rows unchanged
        self.assertEqual([r for r in on["g3"] if not r["kind"].startswith("g3_send")], off["g3"])
        self.assertFalse([r for r in off["g3"] if r["kind"].startswith("g3_send")])
        self.assertEqual(len(on["sends"]), len(off["sends"]))
        overlaid = 0
        for a, b in zip(on["sends"], off["sends"]):
            self.assertEqual(a["orig"], b["orig"])
            if a["choice"] == 6:
                overlaid += 1
                self.assertEqual((a["sent"][0], a["sent"][1]), (1, 90000000))
                self.assertEqual(a["mode"], 1)
                self.assertGreater(a["utc"], 0)
            else:
                self.assertEqual(a["sent"], b["sent"])
            self.assertEqual(b["choice"] if b["choice"] != 6 else None, b["choice"])
        g3send = [r for r in on["g3"] if r["kind"] == "g3_send"]
        events = [r["event"] for r in g3send]
        self.assertEqual(events[0], "start")
        end = [r for r in g3send if r["event"] == "end"]
        self.assertEqual(len(end), 1)
        self.assertEqual(end[0]["reason"], "trusted")
        self.assertGreaterEqual(overlaid, 1)
        # Never after the window: no overlaid send later than the end row.
        self.assertTrue(all(a["t_ns"] <= end[0]["mono_ns"] for a in on["sends"] if a["choice"] == 6))

    def test_wrong_carried_heading_conflict_or_rejected(self):
        runs = self.run_pair(27000)        # carried 270 deg, the car drives east (90)
        g3send = [r for r in runs["on"]["g3"] if r["kind"] in ("g3_send", "g3_send_conflict")]
        end = [r for r in g3send if r.get("event") == "end"]
        self.assertEqual(len(end), 1)
        self.assertIn(end[0]["reason"], ("conflict", "rejected"))


STOP_AT, YAW_END, OFF_END = 190.0, 191.5, 215.0


def stop_and_switch_off(t):
    """40 km/h, brakes from 180 s, stands from 190 s; the ignition goes off
    1.5 s later (the yaw stream ends, the wheel stream runs on)."""
    if t >= STOP_AT:
        return 0.0
    if t >= 180:
        return 4.0 * (STOP_AT - t)
    return 40.0 if t >= 15 else base.speed_kmh(t)


@unittest.skipUnless(os.path.exists(base.TOOL), "build/replay_beta missing")
class G3IgnitionOffReplay(unittest.TestCase):
    """Ignition-off write (validation/G3_IGNITION_OFF_2026-11-10.md) through the
    real pipeline: the car stands 1.5 s, the yaw stream ends, the pipeline
    resets and discards the wheel stream. One S record with the heading of the
    last standing tick is written at once; no send changes."""

    def test_record_at_the_break_and_sends_identical(self):
        with tempfile.TemporaryDirectory() as trip, tempfile.TemporaryDirectory() as out, \
                tempfile.TemporaryDirectory() as store:
            base.write_fixture(trip, tunnel=False, speed=stop_and_switch_off, end=OFF_END, yaw_end=YAW_END)
            runs = {}
            for mode in ("off", "on"):
                result = replay(trip, os.path.join(out, mode), mode, store if mode == "on" else None)
                self.assertEqual(result.returncode, 0, result.stderr)
                runs[mode] = tuple(read(os.path.join(out, mode + ext)) for ext in (".json", ".csv", ".jsonl"))
            self.assertEqual(runs["off"], runs["on"])
            rows = g3_rows(os.path.join(out, "on.g3.jsonl"))
            written = [r for r in rows if r["kind"] == "g3_store" and r["event"] == "written"]
            self.assertEqual(len(written), 1, rows)
            w = written[0]
            self.assertEqual((w["st"], w["hv"], w["sync"], w.get("off")), ("S", 1, 1, 1), w)
            # At the first pipeline reset after the yaw stream ended (sample
            # age 250 ms plus the tick), long before any parked wait.
            self.assertGreater(w["mono_ns"], int(YAW_END * 1e9))
            self.assertLess(w["mono_ns"], int((YAW_END + 1.0) * 1e9))
            # East, then the 90 degree right curve: the car stands heading south.
            self.assertLess(abs(w["h"] / 10.0 - 180.0), 3.0, w)
            self.assertLessEqual(w["unc"] / 10.0, 30.0, w)
            with open(os.path.join(store, "g3-heading.v1")) as f:
                text = f.read()
            self.assertTrue(text.startswith("mx5g3 1 1 " + base.BOOT + " S 3 "), text)

    def test_no_record_when_the_yaw_stream_ends_while_moving(self):
        with tempfile.TemporaryDirectory() as trip, tempfile.TemporaryDirectory() as out, \
                tempfile.TemporaryDirectory() as store:
            base.write_fixture(trip, tunnel=False, speed=stop_and_switch_off, end=OFF_END, yaw_end=185.0)
            result = replay(trip, os.path.join(out, "on"), "on", store)
            self.assertEqual(result.returncode, 0, result.stderr)
            rows = g3_rows(os.path.join(out, "on.g3.jsonl"))
            self.assertEqual([r for r in rows if r["kind"] == "g3_store" and r["event"] == "written"], [])


def reject_wheel(trip, at_s, kmh):
    """The wheel datagram received at at_s (on the fixture's 10 Hz grid)
    becomes a recorded sequence rejection carrying kmh, in the rows the worker
    journals (runtime.cpp format_motion_rejected, shadow_input_reset)."""
    path = os.path.join(trip, "trace.0.jsonl")
    with open(path) as f:
        rows = [json.loads(line) for line in f]
    t_ns, hit = int(round(at_s * 1e9)), None
    for row in rows:
        if row.get("kind") == "motion_batch":
            for e in row["events"]:
                if e[0] == 1 and e[2] == t_ns:
                    hit = e
            row["events"] = [e for e in row["events"] if e is not hit]
    assert hit, at_s
    rejected = {"kind": "motion_rejected", "schema": 1, "domain": "model", "assist_ready": False,
                "producer_time_status": "unknown", "authenticated_decoded": True,
                "reason": "sequence_discontinuity", "checked_ns": t_ns, "sender_pid": 2, "sender_uid": 0,
                "sensor": 1, "epoch": 77, "receive_seq": hit[1], "received_ns": t_ns, "source_mono_ms": 0,
                "raw": base.wheel_raws(kmh, 0.0), "count": 0, "reverse": 0}
    reset = {"kind": "shadow_input_reset", "mono_ns": t_ns, "reason": "sequence_discontinuity"}
    with open(path, "w") as f:
        for row in rows + [rejected, reset]:
            f.write(json.dumps(row, separators=(",", ":")) + "\n")


@unittest.skipUnless(os.path.exists(base.TOOL), "build/replay_beta missing")
class G3CaptureStopReplay(unittest.TestCase):
    """Heading continuation after a capture stop
    (validation/G3_AFTER_SAVE_LOGS_2026-12-11.md) next to the real pipeline:
    --g3-stop-at hands the tracker's heading to the post-stop watch, and the
    replay's pipeline and tracker run on as the reference."""

    def stop_rows(self, at_s, yaw_end=None, yaw_offset=0.0, gear=True, busy_ms=None, reject=None):
        with tempfile.TemporaryDirectory() as trip, tempfile.TemporaryDirectory() as out, \
                tempfile.TemporaryDirectory() as store:
            base.write_fixture(trip, tunnel=False, speed=stop_and_switch_off, end=OFF_END, yaw_end=yaw_end,
                               yaw_offset=yaw_offset, gear=gear)
            if reject:
                reject_wheel(trip, *reject)
            extra = ["--g3-garage", "on", "--g3-stop-at", str(int(at_s * 1e9))]
            if busy_ms is not None:
                extra += ["--g3-stop-busy", str(busy_ms)]
            result = replay(trip, os.path.join(out, "on"), "on", store, extra)
            self.assertEqual(result.returncode, 0, result.stderr)
            return [r for r in g3_rows(os.path.join(out, "on.g3.jsonl")) if r["kind"] == "g3_stop_replay"]

    def test_follows_the_curve_and_stores_at_the_standstill(self):
        # The stop at 95 s, 40 km/h heading east; the 90 degree right curve
        # at 100-110 s; the car stands from 190 s.
        handover, parked, end = self.stop_rows(95.0)
        self.assertEqual((end["event"], end["after"]), ("data_end", parked["after"]), end)
        self.assertEqual((handover["event"], handover["after"][0], handover["forced"]), ("handover", 1, 0), handover)
        self.assertLess(abs(handover["after"][1] - 90.0), 3.0, handover)
        self.assertEqual((parked["event"], parked["after"][0], parked["tracker"][0]), ("parked", 1, 1), parked)
        # 5 s of standstill, not earlier and at once.
        self.assertGreaterEqual(parked["mono_ns"], int((STOP_AT + 5.0) * 1e9))
        self.assertLess(parked["mono_ns"], int((STOP_AT + 5.5) * 1e9))
        self.assertLess(abs(parked["after"][1] - 180.0), 3.0, parked)
        # The watch turned as the pipeline's own yaw integral did (no chain
        # break), and the unchanged tracker holds the same heading there.
        self.assertEqual((abs(parked["pipe"][0]) < 0.01, parked["pipe"][1]), (True, 0), parked)
        self.assertLess(abs(parked["diff_deg"]), 1.0, parked)
        self.assertLess(abs(parked["zero"][0]) + abs(parked["zero"][1]), 0.05, parked)
        self.assertGreater(parked["after"][2], handover["after"][2])
        self.assertLess(parked["after"][2], 60.0, parked)
        print("G3 capture stop replay: handover %s -> parked %s" % (handover["after"], parked))

    def test_a_yaw_zero_offset_is_taken_out_at_the_standstill(self):
        # The yaw stream reads 4 counts (0.15 deg/s) above the fixed zero all
        # the time; the stop at 95 s leaves 95 s of movement on the yaw
        # integral alone: 14 degrees. The tracker beside it keeps its GPS
        # heading. The standstill shows the offset and the stored heading is
        # corrected for those 95 s (section 8 of the validation doc).
        handover, parked, end = self.stop_rows(95.0, yaw_offset=4.0)
        self.assertEqual((handover["event"], parked["event"], end["event"]), ("handover", "parked", "data_end"))
        self.assertLess(abs(parked["zero"][0] - 4.0), 0.05, parked)
        self.assertLess(abs(abs(parked["zero"][1]) - 14.3), 0.5, parked)
        self.assertEqual((abs(parked["pipe"][0]) < 0.01, parked["pipe"][1]), (True, 0), parked)
        self.assertLess(abs(parked["diff_deg"]), 2.0, parked)
        # Review P1: the correction is in the stored uncertainty, on top of
        # what the same drive stores without the offset.
        plain = self.stop_rows(95.0)[1]
        self.assertLess(abs(parked["after"][2] - plain["after"][2] - 14.3), 1.0, (parked, plain))
        self.assertLess(parked["after"][2], 60.0, parked)
        print("G3 capture stop replay, yaw zero offset: parked %s" % parked)

    def test_nothing_is_stored_when_the_yaw_stream_ends_while_moving(self):
        # The car stands from 190 s. Review P2: the watch does not wait for a
        # yaw event that never comes; 250 ms of wheel movement without one end it.
        rows = self.stop_rows(95.0, yaw_end=185.0)
        self.assertEqual([(r["event"], r["why"]) for r in rows], [("handover", ""), ("broke", "stop_yaw_break")], rows)
        self.assertLess(rows[1]["mono_ns"], int(185.6e9), rows)

    def test_no_handover_from_the_assumed_forward_state(self):
        # Review P2: the same drive without any REVERSE message. BETA's
        # heading rests on the assumed forward state, and the product does
        # not hand that over (runtime.cpp). Before: the replay did.
        rows = self.stop_rows(95.0, gear=False)
        self.assertEqual([(r["event"], r["after"][0]) for r in rows], [("refused", 0)], rows)

    def test_a_stop_on_the_parked_record_marks_the_standstill_row_as_forced(self):
        # The stop at 200 s: the car has stood for 10 s and its S record is
        # stored. The product writes nothing there until the car leaves; the
        # replay's "parked" row is marked as the computation experiment it is.
        rows = self.stop_rows(200.0)
        self.assertEqual([(r["event"], r["forced"]) for r in rows[:2]], [("handover", 1), ("parked", 1)], rows)

    def test_datagrams_lost_while_the_capture_closes_on_a_parked_car(self):
        # Boot 21 of the 2026-12-19 upload: SAVE LOGS on a parked car, the
        # worker read nothing for at least 574 ms while it closed the
        # capture, the motion socket queue (11 datagrams) overflowed and the
        # first datagram after the close was rejected as a sequence gap.
        # Here the stop at 200 s (standing since 190 s, 10 Hz wheel and yaw
        # pairs as on the car) and 700 ms without reading: 11 datagrams wait,
        # 3 are dropped, the next is rejected. Before: "broke" with
        # stop_yaw_break, and the next start refused the parked record. Now
        # the rows are those of the same stop without the gap.
        plain = self.stop_rows(200.0)
        rows = self.stop_rows(200.0, busy_ms=700)
        self.assertEqual([(r["event"], r["why"]) for r in rows], [("handover", ""), ("parked", ""), ("data_end", "")],
                         rows)
        self.assertEqual([r["after"][:2] for r in rows], [r["after"][:2] for r in plain], (rows, plain))
        # The yaw window across the gap (0.3 s at 0.0023 rad/s: 0.040
        # degrees; the rows print two decimals) is in the uncertainty.
        grown = rows[2]["after"][2] - plain[2]["after"][2]
        self.assertLess(abs(grown - 0.04), 0.005, (rows, plain))
        # A car that is moving when the datagrams are lost still ends it.
        moving = self.stop_rows(185.0, busy_ms=700)
        self.assertEqual([(r["event"], r["why"]) for r in moving], [("handover", ""), ("broke", "stop_yaw_break")],
                         moving)

    def test_a_recorded_rejection_is_read_with_its_values(self):
        # Codex re-review P2: the worker hands the rejected datagram's own
        # values to the watch (runtime.cpp g3_after_stop), and so does the
        # replay. On the parked car a rejected wheel datagram reading zero is
        # the first event of the gap and nothing ends; one reading 0.54 km/h
        # is movement and ends the observation. Before: the replay dropped
        # the values and both ended alike.
        plain = self.stop_rows(200.0)
        zero = self.stop_rows(200.0, reject=(200.503, 0.0))
        self.assertEqual([(r["event"], r["why"], r["after"][:2]) for r in zero],
                         [(r["event"], r["why"], r["after"][:2]) for r in plain], (zero, plain))
        moving = self.stop_rows(200.0, reject=(200.503, 0.54))
        self.assertEqual([(r["event"], r["why"]) for r in moving], [("handover", ""), ("broke", "stop_yaw_break")],
                         moving)

    def test_no_handover_before_the_first_heading(self):
        rows = self.stop_rows(12.0)
        self.assertEqual([(r["event"], r["after"][0]) for r in rows], [("refused", 0)], rows)


TRIPS = [d for d in os.environ.get("MX5DR_G3_TRIPS", "").split(":") if d]


@unittest.skipUnless(TRIPS and os.path.exists(base.TOOL), "MX5DR_G3_TRIPS unset: private G3 replay skipped")
class G3PrivateChain(unittest.TestCase):
    def test_chained_private_boots(self):
        with tempfile.TemporaryDirectory() as out, tempfile.TemporaryDirectory() as store:
            for index, trip in enumerate(TRIPS):
                result = replay(trip, os.path.join(out, str(index)), "on", store)
                self.assertEqual(result.returncode, 0, result.stderr)
                rows = g3_rows(os.path.join(out, "%d.g3.jsonl" % index))
                restore = next(r for r in rows if r["kind"] == "g3_store")
                checks = [r for r in rows if r["kind"] == "g3_store" and r["event"] == "checked"]
                writes = [r for r in rows if r["kind"] == "g3_store" and r["event"] == "written"]
                course = next((r for r in rows if r["kind"] == "g3_first" and r["event"] == "course"), None)
                print("G3 private boot %d: restore %s/%s carried %s; checks %s; course %s err_c %s err_p %s err_s %s "
                      "-> %s; parked writes %d" %
                      (index + 1, restore["event"], restore["reason"],
                       (restore.get("h"), restore.get("unc")),
                       [(c["reason"], c.get("d_m")) for c in checks],
                       None if course is None else course["course"],
                       None if course is None else course["err_c"],
                       None if course is None else course["err_p"],
                       None if course is None else course["err_s"],
                       rows[-1].get("g3"), len(writes)))


if __name__ == "__main__":
    unittest.main()
