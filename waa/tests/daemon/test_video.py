"""Runs video_fixture.c (the daemon's video rows, waa/daemon/video.c) in a private temporary directory.
Usage: test_video.py <video_fixture executable>

The state lines below are written in the layout of the aap_service preload (waa/aacfix/vidmon.c); the
aacfix gate (waa/tests/aacfix/gate.py case V) checks that the real preload, driving the stock video push
under qemu, writes every key video.c reads (video_keys), so this stand-in cannot drift from it unseen."""
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

FIXTURE = None
SECS = 64


def state(newest, fin, fout, kib, fmax, **extra):
    """A preload state line: per-second lists for the 64 seconds ending at `newest` (dicts second -> value,
    absent seconds 0) and the session counters."""
    first = newest - SECS + 1
    row = dict(vidmon=1, pid=4242, resolved=1, pub="thread", probe=1, vdrop="-", sid=1, ended=0, starts=1, frames=0, out=0, bytes=0,
               keys=0, fails=0, frame_max=0, gap100=0, gap250=0, gap500=0, gap_max=0, gap_at=0, out_gap100=0,
               out_gap250=0, out_gap500=0, out_max=0, out_at=0, first_ms=0, last_ms=0, sec=newest)
    row.update(extra)
    for name, values in (("fin", fin), ("fout", fout), ("kib", kib), ("fmax", fmax)):
        row[name] = ",".join(str(values.get(s, 0)) for s in range(first, newest + 1))
    row.setdefault("burst", "0/0/0/0/0/0,0/0/0/0/0/0")
    row.setdefault("worst", "-")
    row.setdefault("oworst", "-")
    return " ".join(f"{k}={v}" for k, v in row.items())


def play_only(pid=4242, sid=1, starts=1, fields=10, pub="thread", ended=0):
    """The exact line the preload publishes after a successful play on a fresh record with no frame yet
    (waa/aacfix/vidmon.c write_snap: sec=-1, every list zero, no gap; `burst=` with 6 fields per entry, or 5 once
    the receiver-clock field is gone: both layouts must count, adv14b2 codex V1). pub=edges: the publisher thread
    could not be created; ended=1: the deinit's publication of the same record."""
    zeros = ",".join(["0"] * SECS)
    burst = ",".join(["/".join(["0"] * (6 if fields == 10 else 5))] * 2)
    return (f"vidmon=1 pid={pid} resolved=1 pub={pub} probe=0 vdrop=- sid={sid} ended={ended} starts={starts} frames=0 "
            "out=0 bytes=0 "
            "keys=0 fails=0 frame_max=0 gap100=0 gap250=0 gap500=0 gap_max=0 gap_at=0 out_gap100=0 "
            "out_gap250=0 out_gap500=0 out_max=0 out_at=0 first_ms=0 last_ms=0 sec=-1 "
            f"fin={zeros} fout={zeros} kib={zeros} fmax={zeros} worst=- oworst=- burst={burst}")


def without_receiver_clock(line):
    """A state line as the preload writes it once the receiver-clock fields are gone: each worst= entry
    loses its 10th field (step), each burst= entry its 6th (the receiver's dequeue spread)."""
    def cut(m, fields):
        return m[1] + ",".join("/".join(e.split("/")[:fields - 1]) if e.count("/") == fields - 1 else e
                              for e in m[2].split(","))
    line = re.sub(r"(\bworst=)(\S+)", lambda m: cut(m, 10), line)
    return re.sub(r"(\bburst=)(\S+)", lambda m: cut(m, 6), line)


class VideoRows(unittest.TestCase):
    def run_script(self, lines, out=None, inputs=None, starts=None, restart_lines=None, secs=False, play=None):
        """secs: keep the video_secs rows (first three minutes, second by second), which only their own test reads."""
        with tempfile.TemporaryDirectory(prefix="waa-video-") as name:
            root = Path(name)
            (root / "aac").mkdir(mode=0o700)
            if play is not None:
                (root / "aac/video-play").write_text(play + "\n")
            if starts is not None:
                (root / "aac/video-starts").write_text(starts)
            if inputs is not None:
                (root / "aac/inputs").write_text(inputs)
                (root / "aac/vwin").write_text("window=8 pid=4242\n")
            env = dict(os.environ, WAA_AAC_DIR=str(root / "aac"))
            runs = [lines]
            if restart_lines:
                runs.append(restart_lines)
            for run in runs:
                r = subprocess.run([FIXTURE], input="\n".join(run) + "\n", cwd=root, env=env, capture_output=True,
                                   text=True, timeout=60)
                self.assertEqual(r.returncode, 0, r.stderr)
                if out is not None:
                    out.extend(r.stdout.splitlines())
            log = root / "daemon.log"
            rows = [x.split(" ", 1) for x in log.read_text().splitlines()] if log.exists() else []
            return rows if secs else [r for r in rows if not r[1].startswith("video_secs ")]

    def test_short_gap_histogram_waits_for_a_complete_snapshot_and_emits_once(self):
        # Exact grammar exercised against the real arrival hook in vidmon_latency.c.
        short = "2/0/1/0/1/0/0/0/1:120101/101,120206/105,179850/250;3/0/0/0/0/0/0/0/1:180050/200"
        before = state(179, {}, {}, {}, {}, first_ms=120000, last_ms=179850, frames=4, short=short.split(";")[0])
        after = state(180, {}, {}, {}, {}, first_ms=120000, last_ms=180050, frames=5, short=short)
        ended = state(180, {}, {}, {}, {}, first_ms=120000, last_ms=180050, frames=5, short=short, ended=1)
        # The writer's clock must be set before the first long jump: its first
        # row cannot claim the refill of a minute that passed before it started.
        script = ["t 1000", "s wireless active", "s wireless minute", "t 120000", "s wireless active", f"w {before}",
                  "t 180100", "s wireless minute", f"w {after}", "t 181000", "s wireless minute",
                  "t 181200", "s wireless minute", f"w {ended}", "t 181300", "s wireless end"]
        rows = [r for r in self.run_script(script) if r[1].startswith("video_short ")]
        # Compact journal grammar (S123b): base36 minute, eight base36 bin counts, base36 offsets
        # from the minute, no unavailable age counter. A reader adds min*60000 to each offset.
        self.assertEqual(rows, [
            ["181000", "video_short 2 01010001 2t,5q,1a6i"],
            ["181300", "video_short 3 00000001 1e"],
        ])

    def test_wide_short_gap_histogram_has_two_digits_in_every_bin(self):
        # A bin of 36 or more selects the wide form. Two base36 digits per bin are
        # required: the old shortest-form formatter wrote 37/0/.. and 1/36/.. as
        # the same undecodable A110000000, and 40/5/..36 as A1450000010.
        short = ("2/37/0/0/0/0/0/0/0:-;3/1/36/0/0/0/0/0/0:-;"
                 "4/40/5/0/0/0/0/0/36:-")
        before = state(179, {}, {}, {}, {}, first_ms=120000, last_ms=179850, frames=4,
                       short=short.split(";")[0])
        after = state(180, {}, {}, {}, {}, first_ms=120000, last_ms=180050, frames=5, short=short)
        ended = state(240, {}, {}, {}, {}, first_ms=120000, last_ms=240050, frames=7, short=short, ended=1)
        script = ["t 1000", "s wireless active", "s wireless minute", "t 120000", "s wireless active", f"w {before}",
                  "t 180100", "s wireless minute", f"w {after}", "t 181000", "s wireless minute",
                  "t 181200", "s wireless minute", f"w {ended}", "t 181300", "s wireless end"]
        rows = [r for _, r in self.run_script(script) if r.startswith("video_short ")]
        self.assertEqual([r.split()[1] for r in rows], ["2", "3", "4"], rows)
        def decode(hist):
            self.assertEqual(hist[0], "A", hist)  # uppercase marks the wide form
            self.assertEqual(len(hist), 17, hist)  # 'A' + eight fixed two-digit bins
            return tuple(int(hist[1 + 2 * i:3 + 2 * i], 36) for i in range(8))
        self.assertEqual([decode(r.split()[2]) for r in rows],
                         [(37, 0, 0, 0, 0, 0, 0, 0), (1, 36, 0, 0, 0, 0, 0, 0),
                          (40, 5, 0, 0, 0, 0, 0, 36)], rows)

    def test_short_gap_readme_lets_a_reader_decode_the_wide_form(self):
        # The README is the only decoder specification a reader has. It must say
        # the wide form uses exactly two base36 digits per bin and name the real
        # largest row (68 B at four-digit minute, 69 B at five), not 66 B.
        readme = (Path(__file__).resolve().parents[2] / "daemon/README.md").read_text()
        self.assertIn("two base36 digits per bin", readme)
        self.assertIn("68 B", readme)
        self.assertIn("69 B", readme)
        self.assertNotIn("is 66 B", readme)

    def test_short_gap_minute_is_not_repeated_after_a_daemon_restart(self):
        # short_from (video.c:329) keeps an old minute left in the preload's ring from being written
        # twice when a restarted daemon adopts a session already in progress.
        hist = "/0/0/0/1/0/0/0/0"
        short = f"2{hist}:120101/105;3{hist}:180101/105"
        later = short + f";4{hist}:240101/105"
        record = state(180, {}, {}, {}, {}, frames=3, first_ms=120000, last_ms=180000, short=short)
        after = state(240, {}, {}, {}, {}, frames=4, first_ms=120000, last_ms=240000, short=later)
        # A surplus row is checked before the flush's first ordinary spend, so
        # each run needs one ordinary minute row after its clock is established.
        rows = self.run_script(["t 1000", "s wireless active", "s wireless minute", "t 120000", "s wireless active",
                                "t 180100", "s wireless minute", f"w {record}", "t 181000", "s wireless minute"],
                               restart_lines=["t 182000", "s wireless active", "s wireless minute", "rm",
                                              "t 240100", "s wireless minute", f"w {after}",
                                              "t 241000", "s wireless minute"])
        minutes = [r.split()[1] for _, r in rows if r.startswith("video_short ")]
        self.assertEqual(minutes, ["2", "3"], rows)

    def test_short_gap_histogram_ignores_missing_invalid_and_old_records(self):
        # An older preload has no short key. A malformed sample must be rejected by the parser, not
        # merely skipped because the record was already ended at activation: use a fresh identity and
        # a later-minute snapshot that makes the malformed minute complete.
        ended = state(120, {}, {}, {}, {}, pid=9, sid=7, frames=1, first_ms=120000,
                      short="2/0/0/0/0/0/0/0/0:-", ended=1)
        old = state(120, {}, {}, {}, {}, frames=1, first_ms=120000)
        bad = "3/0/1/0/0/0/0/0/0:180101/private"
        invalid = state(180, {}, {}, {}, {}, pid=4243, sid=2, frames=1, first_ms=180000, short=bad)
        later = state(240, {}, {}, {}, {}, pid=4243, sid=2, frames=1, first_ms=180000, short=bad)
        script = ["t 120000", f"w {ended}", "s wired active", "t 181000", "s wired minute",
                  f"w {old}", "s wired minute", f"w {invalid}", "t 241000", "s wired minute",
                  f"w {later}", "s wired end"]
        self.assertFalse(any(r.startswith("video_short ") for _, r in self.run_script(script)))

    def test_short_gap_histogram_rejects_a_padded_numeric_field(self):
        # A damaged preload field must not turn a short row into a truncated one. Another bin is
        # non-zero and the writer has surplus, so ONLY the parser's leading-zero guard keeps the
        # row out: with an all-zero histogram and an unfunded writer this test passed with the
        # guard removed (review v123a5). The unpadded control proves the fixture writes the row.
        def rows(field):
            short = "2/" + field + "/0/0/0/0/0/0/1:-"
            record = state(180, {}, {}, {}, {}, frames=2, first_ms=120000, last_ms=180000, short=short)
            script = ["t 1000", "s wireless active", "s wireless minute", "t 120000", "s wireless active",
                      "t 180100", "s wireless minute", f"w {record}", "t 181000", "s wireless minute"]
            return [r for _, r in self.run_script(script) if r.startswith("video_short ")]
        self.assertEqual(rows("0"), ["video_short 2 00000001 -"])
        self.assertFalse(rows("0" * 384))

    def test_short_gap_row_omits_the_unavailable_age_counter(self):
        # No stock counter exists (daemon/README.md); omission, not a constant tail, means unavailable.
        short = "2/0/1/0/0/0/0/0/0:120101/101"
        record = state(180, {}, {}, {}, {}, frames=3, first_ms=120000, last_ms=180000, short=short)
        script = ["t 1000", "s wireless active", "s wireless minute", "t 120000", "s wireless active",
                  "t 180100", "s wireless minute", f"w {record}", "t 181000", "s wireless minute"]
        row, = [r for _, r in self.run_script(script) if r.startswith("video_short ")]
        self.assertEqual(row, "video_short 2 01000000 2t", row)
        self.assertNotIn("aged=", row)
        readme = (Path(__file__).resolve().parents[2] / "daemon/README.md").read_text()
        self.assertIn("so there is no in-kernel call", readme)

    def test_player_start_history_survives_a_refused_row_and_two_plays_between_reads(self):
        # Same serialization as the producer test in vidmon_latency.c. The first
        # Play can precede the daemon's report of activation. Stamp the act itself.
        slots = ",".join(["L000003c0"] * 8)
        data = f"99000 0 {slots} 9\n121000 2 S5 1\n"
        early = ["t 100000", "s wired active", "fill", "t 100001", "e wired"]
        self.assertFalse(any(row.startswith("video_start ") for _, row in self.run_script(early, starts=data)))
        rows = self.run_script(early + ["t 161000", "s wired minute", "s wired end"], starts=data,
                               restart_lines=["t 162000", "s wired active", "s wired end"])
        self.assertEqual([(t, r) for t, r in rows if r.startswith("video_start ")], [
            ("99000", f"video_start p=0 c=9 in={slots}"), ("121000", "video_start p=2 c=1 in=S5")])

    def test_player_start_at_early_sample_before_power_cut(self):
        self.assertEqual(self.run_script(["t 100000", "s wireless active", "t 120000", "e wireless"],
                                         starts="100100 0 S5\n100101 -1 u- 0\n100102 0 s1 -1\n100103 0 s1 6"), [
            ["100100", "video_start p=0 in=S5"],  # older producer had no callback count
            ["100101", "video_start p=-1 c=0 in=u-"]])

    def test_input_summary_and_worst_three_on_both_transports(self):
        # Times are synthetic. Each producer tuple is checked against the real
        # arrival and sink probes in the aacfix gate's vidmon_latency.c.
        data = ("input1 4242\n101000 81 85 2 3 519 535\n"
                "102100 -1 -1 0 0 1000 1000\n102650 550 555 1 1 550 555\n"
                "104000 20 29 4 4 450 450\n")
        for transport, net in (("wireless", "??"), ("wired", "--")):
            script = ["t 100000", f"s {transport} active", "t 160000",
                      f"s {transport} minute", f"s {transport} end"]
            rows = [r for _, r in self.run_script(script, inputs=data) if r.startswith("input ")]
            tag = " transport=wired" if transport == "wired" else ""
            self.assertEqual(rows, [f"input{tag} n=4 first=81/-1 frames=1/0 shown=1/0 shown_n=4 late=2 missed=0 win=8 "
                                    f"worst=102100/-1/-1/0/0/1000/1000/{net},"
                                    f"102650/550/555/1/1/550/555/{net},101000/81/85/2/3/519/535/{net}"])
            self.assertFalse(any(r.startswith("input ") for _, r in self.run_script(script)))

    def test_input_at_sample_boundary_and_unknown_sink(self):
        data = ("input1 4242\n99999 1 2 1 1 999 998\n"
                "159500 500 -1 1 -1 500 -1\n")
        rows = [r for _, r in self.run_script(["t 100000", "s wired active",
                "t 160000", "s wired minute", "t 162000", "s wired end"], inputs=data)
                if r.startswith("input ")]
        self.assertEqual(rows, ["input transport=wired n=1 first=500/500 frames=1/1 shown=-1/-1 shown_n=0 "
                                "late=0 missed=0 win=8 worst=159500/500/-1/1/-1/500/-1/--"])

    def test_input_sink_summary_uses_only_covered_episodes(self):
        data = ("input1 4242\n101000 200 204 1 -1 800 -1\n"
                "102100 201 205 2 2 799 795\n"
                "103250 202 206 3 3 798 794\n")
        rows = [r for _, r in self.run_script(["t 100000", "s wired active",
                "t 160000", "s wired minute"], inputs=data) if r.startswith("input ")]
        self.assertEqual(len(rows), 1, rows)
        self.assertIn("n=3 first=201/202 frames=2/1 shown=2/2 shown_n=2 ", rows[0])

    def test_input_misses_are_logged_once_without_an_episode(self):
        rows = [r for _, r in self.run_script(["t 100000", "s wired active",
                "t 160000", "s wired minute", "t 162000", "s wired end"],
                inputs="input1 4242 7\n") if r.startswith("input ")]
        self.assertEqual(rows, ["input transport=wired n=0 first=-1/-1 frames=0/0 shown=-1/-1 shown_n=0 "
                                "late=0 missed=7 win=8 worst=-"])

    def test_input_row_at_maximum_field_width(self):
        start = 9_000_000_000_000_000_000
        inputs = "input1 4242\n" + "".join(f"{start + i * 501} 999 999 65535 65535 1000 1000\n"
                                            for i in range(120))
        row, = [(at + " " + r + "\n").encode() for at, r in self.run_script(
            [f"t {start}", "s wireless active", f"t {start + 61000}", "s wireless minute"], inputs=inputs)
                if r.startswith("input ")]
        self.assertLessEqual(len(row), 383)
        self.assertIn(b"n=120", row)
        self.assertTrue(row.endswith(b"/1000/1000/??\n"), row)

    def test_worst_low_fps_second_and_pending_output_gap(self):
        """H8: a minute with a non-idle second below 10 fps writes one
        video_worst row with the per-second context, even when the ten-longest
        gap list has no entry for it."""
        fin = {s: 3 for s in range(100, 160)}
        fout = {s: 3 for s in range(100, 160)}
        kib = {s: 10 for s in range(100, 160)}
        fmax = {s: 5 for s in range(100, 160)}
        rows = self.run_script(["t 100000", "s wireless active",
                                f"w {state(160, fin, fout, kib, fmax)}",
                                "t 161500", "s wireless minute"])
        self.assertTrue(any(r[1].startswith("video_worst sid=1 at=") and " in=3 out=3 kib=10" in r[1]
                            for r in rows), rows)

    def test_first_three_minutes_second_by_second(self):
        """A first-start still screen (boots 94/95) needs the frames of each second of the session's first
        three minutes; later minutes write no such row, and wired sessions none at all."""
        fin = {s: (0 if 120 <= s < 150 else 30) for s in range(100, 160)}
        kib = {s: 10 for s in range(100, 160)}
        rows = self.run_script(["t 100000", "s wireless active", f"w {state(160, fin, fin, kib, kib)}",
                                "t 161500", "s wireless minute"], secs=True)
        secs = [r for _, r in rows if r.startswith("video_secs ")]
        self.assertEqual(len(secs), 1, rows)
        self.assertTrue(secs[0].startswith("video_secs sid=1 from=100000 in=30,"), secs)
        self.assertEqual(secs[0].split(" in=")[1].split(",")[20:50], ["0"] * 30, secs)
        self.assertTrue(all(len(t + " " + r + "\n") <= 383 for t, r in rows), rows)
        late = {s: 30 for s in range(400, 460)}
        rows = self.run_script(["t 100000", "s wireless active", f"w {state(460, late, late, late, late)}",
                                "t 461500", "s wireless minute"], secs=True)
        self.assertFalse([r for _, r in rows if r.startswith("video_secs ")], rows)
        rows = self.run_script(["t 100000", "s wired active", f"w {state(160, fin, fin, kib, kib)}",
                                "t 161500", "s wired minute"], secs=True)
        self.assertFalse([r for _, r in rows if r.startswith("video_secs ")], rows)

    def test_video_rates_exclude_time_before_play_and_after_stop(self):
        # qr05 daemon.log:18319-18320,18354-18355,18383,18392. The last
        # published frame was at 108.007 s. The player had not deinitialized.
        frames = {s: 30 for s in range(58, 109)}
        frames.update({58: 6, 95: 0, 108: 1})
        for play in (None, "4242 1 58856/108605", "4242 2 57000/0"):
            with self.subTest(play=play):
                record = state(108, frames, frames, {}, {}, first_ms=58945,
                               last_ms=108007, frames=sum(frames.values()))
                rows = self.run_script(["t 57123", "s wireless active", f"w {record}",
                                        "t 117127", "s wireless minute", "t 174147", "s wireless end"], secs=True, play=play)
                worst, = [r for _, r in rows if r.startswith("video_worst ")]
                self.assertIn(" at=95000 in=0 out=0 ", worst)
                summary = next(r for _, r in rows if r.startswith("video transport="))
                self.assertIn(" n=49 idle=0 ", summary)
                self.assertIn(" in_lt=1/1/1@95000 ", summary)
                secs = [r for _, r in rows if r.startswith("video_secs ")]
                self.assertEqual(secs, ["video_secs sid=1 from=58000 in=" +
                                        ",".join(str(frames[s]) for s in range(58, 109))])

    def test_video_rates_follow_stop_and_resume_within_one_record(self):
        frames = {59: 30, 60: 30, 63: 1, 64: 3, 65: 30}
        record = state(65, frames, frames, {}, {}, starts=2, first_ms=59001, last_ms=65900)
        rows = self.run_script(["t 58000", "s wireless active", f"w {record}",
                                "t 68000", "s wireless minute"], secs=True, play="4242 1 59000/61000,63900/0")
        worst, = [r for _, r in rows if r.startswith("video_worst ")]
        self.assertIn(" at=64000 in=3 out=3 ", worst)
        secs, = [r for _, r in rows if r.startswith("video_secs ")]
        self.assertEqual(secs, "video_secs sid=1 from=59000 in=30,30,-,-,1,3,30")

    def test_late_video_sample_counts_only_lost_playing_seconds(self):
        frames = {s: 30 for s in range(300, 305)}
        record = state(304, frames, frames, {}, {}, starts=2, first_ms=59001, last_ms=304900)
        rows = self.run_script(["t 58000", "s wireless active", f"w {record}",
                                "t 307000", "s wireless minute"], play="4242 1 59000/61000,300000/0")
        summary, = [r for _, r in rows if r.startswith("video transport=")]
        self.assertIn(" n=5 idle=0 lost=2 ", summary)

    def test_worst_second_includes_a_display_only_stall(self):
        """C6 (adv17 codex F8): a second whose frames arrived (in=30) but did not reach the display
        (out=2) is a stutter the driver sees; with the display probe installed the worst-second row names
        it. Without the probe (out unknown) only the arrival side counts."""
        fin = {s: 30 for s in range(100, 160)}
        fout = dict(fin)
        fout[130] = 2
        kib = {s: 10 for s in range(100, 160)}
        rows = self.run_script(["t 100000", "s wireless active", f"w {state(160, fin, fout, kib, kib)}",
                                "t 161500", "s wireless minute"])
        self.assertTrue(any(r[1].startswith("video_worst sid=1 at=130000 in=30 out=2 ") for r in rows), rows)
        rows = self.run_script(["t 100000", "s wireless active", f"w {state(160, fin, fout, kib, kib, probe=0)}",
                                "t 161500", "s wireless minute"])
        self.assertFalse([r for r in rows if r[1].startswith("video_worst ")], rows)

    def test_latency_minutes_gap_endpoint_and_worst_second(self):
        # Clock minutes and daemon sample times have different origins. The tail
        # of minute 2 is available at SAVE, including when SAVE repeats a read.
        frames = {s: 30 for s in range(100, 161)}
        frames[130] = 2
        first = ",".join("13" if s == 130 else "0" for s in range(97, 161))
        v = state(160, frames, frames, {}, {}, vdrop="off",
                  lat="1/4/8/12/0/2/0/1800/1799,2/33/181/204/1200/13/1/60/60", lnear=first,
                  worst="130070/1000/450/1/1/1/1/0/-1/4")
        rows = self.run_script(["t 100000", "s wireless active", f"w {v}", "t 161500",
                                "s wireless minute", "t 168000", "s wireless end"])
        minutes = [r for _, r in rows if r.startswith("video ")]
        self.assertEqual([re.search(r" lag=(\S+)", r)[1] if " lag=" in r else "-" for r in minutes],
                         ["1/4/8/12/0/2/0/1800/1799o", "2/33/181/204/1200/13/1/60/60o"], minutes)
        fields = minutes[0].split()
        self.assertIn("n=60", fields)
        self.assertTrue(any(f.startswith("in_lt=") for f in fields))
        for default in ("transport=", "idle=", "lost=", "zero=", "out_lt="):
            self.assertFalse(any(f.startswith(default) for f in fields), fields)
        self.assertTrue(any(r.startswith("video_gap ") and " lag=4o" in r for _, r in rows), rows)
        self.assertTrue(any(r.startswith("video_worst ") and " lag=12o" in r for _, r in rows), rows)
        self.assertTrue(all(len(t + " " + r + "\n") <= 383 for t, r in rows), rows)

    def test_older_fifo_record_is_also_marked_ordered(self):
        v = state(160, {}, {}, {}, {}, vdrop="off", lat="1/4/4/4/0/1/0")
        rows = self.run_script(["t 100000", "s wired active", f"w {v}", "t 161500", "s wired minute"])
        self.assertTrue(any(" lag=1/4/4/4/0/1/0o" in r for _, r in rows), rows)

    def test_latency_minute_revised_after_a_quiet_publication(self):
        # After a silence the first publication of the last second can be all
        # the reader has. Publish the corrected clock minute once it arrives.
        a = state(119, {}, {}, {}, {}, vdrop="off", lat="1/4/4/4/0/1/0/30/30")
        b = state(181, {}, {}, {}, {}, vdrop="off", lat="1/4/8/8/0/2/0/31/31,3/5/5/5/0/1/0/50/50")
        rows = self.run_script(["t 100000", "s wired active", f"w {a}", "t 161000", "s wired minute",
                                f"w {b}", "t 221000", "s wired minute", "t 225000", "s wired end"])
        lag = [r.split(" lag=")[1].split()[0] for _, r in rows if " lag=" in r]
        self.assertEqual(lag, ["1/4/4/4/0/1/0/30/30o", "1/4/8/8/0/2/0/31/31o", "3/5/5/5/0/1/0/50/50o"])

    def test_save_between_two_clock_minutes_writes_both_once(self):
        v = state(181, {}, {}, {}, {}, vdrop="off", lat="2/4/4/4/0/1/0/27/27,3/7/8/9/0/2/0/42/42")
        rows = self.run_script(["t 175000", "s wired active", f"w {v}", "t 182000", "s wired end"])
        self.assertEqual([r.split(" lag=")[1] for _, r in rows if " lag=" in r],
                         ["2/4/4/4/0/1/0/27/27o", "3/7/8/9/0/2/0/42/42o"])
        # the second minute's own row names a wired session too (an omitted transport means wireless)
        self.assertIn("video transport=wired lag=3/7/8/9/0/2/0/42/42o", [r for _, r in rows])
        w = self.run_script(["t 175000", "s wireless active", f"w {v}", "t 182000", "s wireless end"])
        self.assertIn("video lag=3/7/8/9/0/2/0/42/42o", [r for _, r in w])

    def test_unconfirmed_drop_cannot_label_even_a_gap(self):
        v = state(160, {130: 3}, {130: 3}, {}, {}, vdrop="miss", lat="1/4/8/12/0/2/0/1800/1799",
                  lnear=",".join(["13"] * 64), worst="130070/1000/450/1/1/1/1/0/-1/4")
        rows = self.run_script(["t 100000", "s wireless active", f"w {v}",
                                "t 161500", "s wireless minute"])
        self.assertFalse([r for _, r in rows if " lag=" in r], rows)

    def test_catchup_drops_follow_their_clock_minute_and_revision(self):
        clock1 = "1/4/4/4/0/8/0/30/30"
        clock2 = "2/5/5/5/0/1/0/50/50"
        a = state(119, {}, {}, {}, {}, vdrop="off", lat=clock1 + ":7/7/8/1")
        b = state(150, {}, {}, {}, {}, vdrop="off", fallback="u", lat=clock1 + ":7/7/8/1!u," + clock2)
        clock1_final = "1/4/4/5/0/8/0/31/31"
        c = state(160, {}, {}, {}, {}, vdrop="off", fallback="u", lat=clock1_final + ":7/7/8/1!u," + clock2)
        rows = self.run_script(["t 100000", "s wireless active", f"w {a}", "t 161000", "s wireless minute",
                                f"w {b}", "t 221000", "s wireless minute", f"w {c}", "s wireless end"])
        self.assertEqual([r.split(" lag=")[1] for _, r in rows if " lag=" in r],
                         [clock1 + "o d=7/7/8/1", clock1 + "o d=7/7/8/1!u", clock2 + "o",
                          clock1_final + "o d=7/7/8/1"])
        self.assertTrue(any(r.startswith("video_session ") and r.endswith(" d=!u") for _, r in rows), rows)

    def test_wide_video_minute_keeps_complete_latency_and_first_picture(self):
        sec = 12345678
        values = {s: 987 for s in range(sec - 63, sec + 1)}
        values[sec - 13] = 0
        for s in range(sec - 33, sec - 25):
            values[s] = 0
        shown = dict(values)
        shown[sec - 2] = 1
        at = sec * 1000
        # Exercise the writer's width boundary with maximum-width FIFO counters.
        lag = f"{sec // 60 - 1}/5432/9876/4294967295/4294967295/4294967295/4294967295/4294967295/4294967295"
        v = state(sec, values, shown, {s: 99999 for s in values}, {s: 9999 for s in values},
                  vdrop="off", first_ms=at - 60000, keys=999, gap100=999, gap250=999, gap500=999,
                  burst=f"{sec // 60}/{at - 10000}/999/99999/499,0/0/0/0/0", lat=lag + ":2468/126/128/2!t")
        rows = self.run_script([f"t {at - 60000}", "s wireless active", f"w {v}", f"t {at + 500}",
                                "s wireless minute"])
        fields = " ".join(r for _, r in rows).split()
        self.assertIn("video lag=" + lag + "o d=2468/126/128/2!t", [r for _, r in rows])
        self.assertIn(f"first={at - 60000}", fields)
        self.assertIn(f"b500=999/99999@{at - 10000}/499", fields)
        widths = [len(t + " " + r + "\n") for t, r in rows]
        print(f"wide measured video rows: {widths} B")
        self.assertLessEqual(max(widths), 383)

    def test_wide_session_end_keeps_fallback_on_flash(self):
        # The same car-day bounds as Storage.test_no_row_can_be_cut. Read the
        # real journal, including the timestamp, final suffix and newline.
        count, ms = 99_999_999, 99_999_999_999
        counters = dict.fromkeys(("sid", "starts", "frames", "out", "keys", "fails", "frame_max",
                                  "gap100", "gap250", "gap500", "out_gap100", "out_gap250", "out_gap500",
                                  "probe"), count)
        times = dict.fromkeys(("gap_max", "gap_at", "out_max", "out_at", "first_ms", "last_ms"), ms)
        v = state(ms // 1000, {}, {}, {}, {}, ended=1, bytes=999_999_999_999, vdrop="error",
                  fallback="p", **counters, **times)
        rows = self.run_script([f"t {ms - 1000}", "s wireless active", f"w {v}", f"t {ms}", "s wireless end"])
        [(stamp, row)] = [(s, r) for s, r in rows if r.startswith("video_session ")]
        self.assertTrue(row.endswith(" vdrop=error d=!p"), row)
        width = len(f"{stamp} {row}\n")
        print(f"wide fallback video_session on flash: {width} B")
        self.assertLessEqual(width, 383)

    def test_first_picture_on_the_first_minute_row(self):
        """C12 (adv17 fable F11): the time of the first picture (first_ms) was only on the end row, which a
        power cut never reaches. The session's first minute row with a picture carries it once (once per preload record)."""
        ones = {s: 30 for s in range(100, 160)}
        a = state(160, ones, ones, ones, ones, first_ms=100500)
        later = {s: 30 for s in range(160, 220)}
        b = state(220, later, later, later, later, first_ms=100500)
        rows = self.run_script(["t 100000", "s wireless active", f"w {a}", "t 161500", "s wireless minute",
                                f"w {b}", "t 221500", "s wireless minute"])
        minutes = [r[1] for r in rows if r[1].startswith("video transport=wireless n=")]
        self.assertEqual(len(minutes), 2, rows)
        self.assertTrue(minutes[0].endswith(" first=100500"), minutes[0])
        self.assertNotIn(" first=", minutes[1])

    def test_first_picture_at_the_early_sample(self):
        """G10 (adv17b codex D9): the first picture's stamp is written at the 20 s early sample when the
        record has it then (a 20-60 s session ended by a power cut keeps it); the minute row does not repeat
        it."""
        ones = {s: 30 for s in range(100, 160)}
        a = state(120, ones, ones, ones, ones, first_ms=100500)
        b = state(160, ones, ones, ones, ones, first_ms=100500)
        rows = self.run_script(["t 100000", "s wireless active", f"w {a}", "t 121000", "e wireless",
                                f"w {b}", "t 161500", "s wireless minute"])
        self.assertIn(["121000", "video_first transport=wireless sid=1 first_ms=100500 vdrop=-"], rows)
        minutes = [r[1] for r in rows if r[1].startswith("video transport=wireless n=")]
        self.assertEqual(len(minutes), 1, rows)
        self.assertNotIn(" first=", minutes[0])

    def test_first_picture_only_of_this_session_record(self):
        """H6 (adv17c codex C9): a restarted daemon finds the previous session's ended record on disk; the new
        session shows no picture. Neither the early sample nor a minute row may stamp that record's first
        picture on this session. A record this session starts (sid+1) is stamped."""
        ones = {s: 30 for s in range(40, 100)}
        old = state(99, ones, ones, ones, ones, first_ms=50500, ended=1)
        rows = self.run_script(["t 99000", f"w {old}", "t 100000", "s wireless active", "t 120000", "e wireless",
                                "t 160000", "s wireless minute"])
        self.assertFalse([r for r in rows if r[1].startswith("video_first ") or " first=" in r[1]], rows)
        new = {s: 30 for s in range(130, 190)}
        b = state(189, new, new, new, new, sid=2, first_ms=130500, vdrop="off")
        rows = self.run_script(["t 99000", f"w {old}", "t 100000", "s wireless active", f"w {b}", "t 190000",
                                "e wireless"])
        self.assertIn(["190000", "video_first transport=wireless sid=2 first_ms=130500 vdrop=off"], rows)

    def test_first_picture_kept_when_its_row_is_refused(self):
        """G10: the stamp is marked shown only when the writer admitted its row: a refused first minute row
        leaves it for the next admitted one."""
        ones = {s: 30 for s in range(100, 160)}
        a = state(160, ones, ones, ones, ones, first_ms=100500)
        later = {s: 30 for s in range(160, 220)}
        b = state(220, later, later, later, later, first_ms=100500)
        rows = self.run_script(["t 100000", "s wireless active", f"w {a}", "t 161500", "fill", "fill", "s wireless minute",
                                f"w {b}", "t 400000", "s wireless minute"])
        minutes = [r[1] for r in rows if r[1].startswith("video transport=wireless n=")]
        self.assertEqual(len(minutes), 1, rows)
        self.assertTrue(minutes[0].endswith(" first=100500"), minutes[0])

    def test_gap_deltas_restart_with_a_new_record(self):
        """H8 note (adv17): g= and keys= are deltas of the preload record's cumulative counts. A new record
        (the next session's sid, or a new aap_service's pid) counts from zero: its first minute must not be
        compared with the previous record's totals (which clamped it to g=0/0/0 keys=0)."""
        ones = {s: 30 for s in range(100, 160)}
        a = state(160, ones, ones, ones, ones, sid=1, keys=12, gap100=5, gap250=2, gap500=1)
        later = {s: 30 for s in range(500, 560)}
        b = state(560, later, later, later, later, sid=2, keys=3, gap100=2, gap250=1, gap500=0)
        c = state(960, {s: 30 for s in range(900, 960)}, {s: 30 for s in range(900, 960)},
                  {s: 30 for s in range(900, 960)}, {s: 30 for s in range(900, 960)},
                  pid=5151, sid=1, keys=4, gap100=1, gap250=0, gap500=0)
        rows = self.run_script(["t 100000", "s wireless active", f"w {a}", "t 161500", "s wireless minute",
                                "t 162000", "s wireless end",
                                "t 500000", "s wireless active", f"w {b}", "t 561500", "s wireless minute",
                                "t 562000", "s wireless end",
                                "t 900000", "s wireless active", f"w {c}", "t 961500", "s wireless minute"])
        minutes = [r[1] for r in rows if r[1].startswith("video transport=wireless n=60")]
        self.assertEqual(len(minutes), 3, rows)
        self.assertTrue(minutes[0].endswith(" g=5/2/1 keys=12"), minutes[0])
        self.assertTrue(minutes[1].endswith(" g=2/1/0 keys=3"), minutes[1])
        self.assertTrue(minutes[2].endswith(" g=1/0/0 keys=4"), minutes[2])

    def test_minutes_stall_quiet_lost_and_session_end(self):
        # A minute with a stall: 30 frames a second arrive, then 12, 0, 0, 5 (the display one fewer, then
        # 10, 0, 0, 3); a 412 KiB second and a 96 KiB frame in second 130.
        fin = {s: 30 for s in range(100, 160)}
        fin.update({120: 12, 121: 0, 122: 0, 123: 5, 160: 7})
        fout = {s: 29 for s in range(100, 160)}
        fout.update({120: 10, 121: 0, 122: 0, 123: 3, 160: 7})
        kib = {s: 100 for s in range(100, 160)}
        kib.update({130: 412, 160: 20})
        fmax = {s: 20 for s in range(100, 160)}
        fmax.update({130: 96, 160: 15})
        # The busiest 500 ms of clock minute 2: 25 frames, 600 KiB, arrived over 480 ms, made over 800 ms.
        a = state(160, fin, fout, kib, fmax, burst="2/130200/25/600/480/800,1/0/0/0/0/0")
        late = state(400, {s: 30 for s in range(337, 401)}, {s: 30 for s in range(337, 401)},
                     {s: 50 for s in range(337, 401)}, {s: 10 for s in range(337, 401)},
                     sid=3, vdrop="off", ended=1, starts=2, frames=2000, out=1990, bytes=20000000, keys=12, frame_max=98765,
                     gap100=5, gap250=2, gap500=1, gap_max=612, gap_at=350000, out_gap100=6, out_gap250=3,
                     out_gap500=1, out_max=700, out_at=350100, first_ms=100500, last_ms=400900,
                     # longest first; the 612 ms gap is a quiet screen (the phone's own step 600 ms), the
                     # others frames made on time (33 ms) that arrived late
                     worst="350000/612/48213/25/176/30/390/1/15000/600,360000/300/4000/30/90/29/88/0/-1/33,"
                           "370000/150/4100/31/95/30/90/0/-1/33,340000/130/3500/30/85/30/88/0/-1/33,"
                           "399500/120/3000/30/80/2/6/0/-1/33",
                     burst="6/361000/20/300/450/460,5/350000/30/700/400/990",
                     oworst="350100/700,360100/280")
        script = [
            "t 100000", "s wireless active", f"w {a}",
            "t 161500", "s wireless minute",   # seconds 100..159; 160 is still the preload's current second
            "t 221500", "s wireless minute",   # still playing: 160, then 58 seconds without a frame
            f"w {late}", "t 401500", "s wireless minute",  # three minutes late: only the ring's 64 s are left
            "t 402500", "s wireless end",
            "t 500000", "s wireless active", "t 501000", "s wireless end",  # the same record again
        ]
        rows = self.run_script(script, play="4242 1 100000/0")
        worst_rows = [r for r in rows if r[1].startswith("video_worst ")]
        rows = [r for r in rows if not r[1].startswith("video_worst ")]
        self.assertTrue(worst_rows and worst_rows[0][1].startswith("video_worst sid=1 at=121000 in=0 out=0 "),
                        worst_rows)
        self.assertEqual(len(worst_rows), 1, worst_rows)
        self.assertEqual(rows, [
            # all=: every second's floor, zero=: the zero-frame runs, the longest and where it began; span: the
            # burst's arrival spread only (the preload's second clock is the receiver's dequeue time: adv14 E01)
            ["161500", "video transport=wireless n=60 idle=0 lost=0 in=0/30/30/30 out=0/29/29/29 "
                       "in_lt=4/3/4@121000 out_lt=4/3/4@121000 all=0/30/30/30 zero=1/2@121000 frames=1697/1637 "
                       "burst_kib=412@130000 fmax_kib=96 b500=25/600@130200 span=480 g=0/0/0 keys=0"],
            # second 160 was published at its first frames and then nothing came: a lower bound, counted in
            # frames= but kept out of the floors (it would read as a 7-frame second for ever)
            ["221500", "video transport=wireless n=0 idle=58 lost=0 all=0/0/0/0 zero=1/58@161000 frames=7/7 "
                       "burst_kib=20@160000 fmax_kib=15 g=0/0/0 keys=0"],
            ["401500", "video transport=wireless n=63 idle=0 lost=118 in=30/30/30/30 out=30/30/30/30 "
                       "in_lt=0/0/0@337000 out_lt=0/0/0@337000 all=30/30/30/30 zero=0 frames=1890/1890 "
                       "burst_kib=50@337000 fmax_kib=10 b500=30/700@350000 span=400 g=5/2/1 keys=12 first=100500"],
            # gaps written once, when their following second is complete (3 s), at most three a minute,
            # longest first: the one at 340 s waits for the end with the one at 399.5 s
            ["401500", "video_gap sid=3 at=350000 ms=612 size=48213 before=25/176 after=30/390 key=1 "
                       "quiet=15000"],
            ["401500", "video_gap sid=3 at=360000 ms=300 size=4000 before=30/90 after=29/88 key=0 quiet=-1"],
            ["401500", "video_gap sid=3 at=370000 ms=150 size=4100 before=31/95 after=30/90 key=0 quiet=-1"],
            ["401500", "video_out_gaps sid=3 at=350100/700,360100/280"],
            # No matching Play history for sid=3. Its last frame at 400.900
            # witnesses only part of second 400, and still contributes 30 frames.
            ["402500", "video transport=wireless n=0 idle=0 lost=0 frames=30/30 burst_kib=50@400000 "
                       "fmax_kib=10 g=0/0/0 keys=0"],
            ["402500", "video_gap sid=3 at=340000 ms=130 size=3500 before=30/85 after=30/88 key=0 quiet=-1"],
            ["402500", "video_gap sid=3 at=399500 ms=120 size=3000 before=30/80 after=2/6 key=0 quiet=-1"],
            ["402500", "video_session transport=wireless sid=3 ended=1 starts=2 frames=2000/1990 bytes=20000000 "
                       "keys=12 fails=0 frame_max=98765 in_gaps=5/2/1 in_max=612@350000 out_gaps=6/3/1 "
                       "out_max=700@350100 first_ms=100500 last_ms=400900 probe=1 vdrop=off"],
            ["501000", "video transport=wireless n=0 idle=0 lost=0 g=0/0/0 keys=0"],
            ["501000", "video_session transport=wireless none"],
        ])
        for _, row in rows:
            self.assertLess(len(row) + 12, 384, row)  # storage.c's row limit, with the time prefix
        # the preload's layout without the receiver's clock (worst= entries of 9 fields, burst= of 5): the same
        # rows, so the daemon and the preload can be updated in either order (never state=none)
        again = self.run_script([without_receiver_clock(x) for x in script], play="4242 1 100000/0")
        self.assertEqual([r for r in again if not r[1].startswith("video_worst ")], rows)

    def test_no_state_other_transport_no_probe_and_foreign_layout(self):
        steady = state(760, {s: 25 for s in range(697, 761)}, {}, {s: 60 for s in range(697, 761)},
                       {s: 9 for s in range(697, 761)}, probe=0)
        rows = self.run_script([
            "rm", "t 600000", "s wired active",
            "t 660000", "s wireless minute",  # another transport's sample: not this session's
            "s wired minute", "t 661000", "s wired end",
            f"w {steady}", "t 700000", "s wireless active", "t 761500", "s wireless minute",
            f"w {steady.replace(' oworst=-', '')}", "t 821500", "s wireless minute",
        ])
        self.assertEqual(rows, [
            ["660000", "video transport=wired state=none"],
            ["661000", "video transport=wired state=none"],
            ["661000", "video_session transport=wired none"],
            ["761500", "video transport=wireless n=60 idle=0 lost=0 in=25/25/25/25 out=n/a in_lt=0/0/0@700000 "
                       "all=25/25/25/25 zero=0 frames=1500/0 burst_kib=60@700000 fmax_kib=9 g=0/0/0 keys=0"],
            ["821500", "video transport=wireless state=none"],
        ])

    def test_a_freeze_inside_motion_is_not_only_idle(self):
        """Seven seconds without a frame between seconds of 30 frames: the active-only floor leaves them out
        as idle (five or more), but the all-seconds floor and the zero-frame run keep the freeze, with the
        second it began (adv14 E02); the gap context then says whether bytes still arrived."""
        fin = {s: 30 for s in range(100, 160)}
        fin.update({s: 0 for s in range(120, 127)})
        a = state(160, fin, fin, {s: 100 for s in fin}, {s: 20 for s in fin})
        rows = self.run_script(["t 100000", "s wireless active", f"w {a}", "t 161500", "s wireless minute"])
        self.assertEqual(rows, [
            ["161500", "video transport=wireless n=53 idle=7 lost=0 in=30/30/30/30 out=30/30/30/30 "
                       "in_lt=0/0/0@100000 out_lt=0/0/0@100000 all=0/0/30/30 zero=1/7@120000 frames=1590/1590 "
                       "burst_kib=100@100000 fmax_kib=20 g=0/0/0 keys=0"],
        ])

    def test_session_count_for_the_video_window(self):
        """video_session_count (vwin.c's frame count, main.c finish): the frames and plays of the video
        record(s) since video_session_begin (CONNECTED), never a count left over from an earlier session of
        the same aap_service. Plays (starts) are the stock player's gst_media_video_player_play: on the car
        (cmu-20261123-f7c4) the HMI's video focus, 11.3 s after AA_CONNECTED, made and played the player."""
        def st(**kw):
            return state(500, {}, {}, {}, {}, **kw)
        old = st(pid=4242, sid=1, ended=1, starts=2, frames=900)  # an earlier session's record, deinit done
        cases = [
            # (state at begin or None for absent, state at end or None, expected "count ..." line)
            # a record that never changed from CONNECTED to the end (the preload's publisher not running, no
            # state file at all) says nothing about this session: unknown, never "no frames" (adv14b2 O5)
            ("absent both: unknown", None, None, "count -1"),
            # (an open record's play-only count needs 5 s since its last publication: test_open_records)
            ("absent at begin, a first record played without a frame", None, st(sid=1, starts=1, frames=0),
             "count 0 4242 0 1", 5000),
            ("an earlier session's record left unchanged: unknown", old, old, "count -1"),
            ("the next record of the same process", old, st(pid=4242, sid=2, starts=1, frames=1500),
             "count 0 4242 1500 1"),
            ("the same record continued: only the frames since the begin", st(sid=2, starts=1, frames=100),
             st(sid=2, starts=1, frames=150), "count 0 4242 50 0"),
            ("a new aap_service's first record", old, st(pid=5000, sid=1, starts=1, frames=30), "count 0 5000 30 1"),
            ("records skipped (sid 1 -> 3): unknown", old, st(sid=3, starts=1, frames=0), "count -1"),
            ("present at begin, gone at the end: unknown", old, None, "count -1"),
            ("a foreign layout at the end: unknown", old, "vidmon=2 pid=4242", "count -1"),
            ("a foreign layout at the begin: unknown", "vidmon=2 pid=4242", st(sid=1, starts=1, frames=3),
             "count -1"),
            # a play and no frame (the black screen the video window exists for): the preload's record has no
            # sampled second yet, but its counters are valid (adv14b2 codex V1); both layouts of burst=
            ("a play-only record (burst 6 fields)", old, play_only(sid=2), "count 0 4242 0 1", 5000),
            ("a play-only record (burst 5 fields)", old, play_only(sid=2, fields=9), "count 0 4242 0 1", 5000),
            ("a play-only record at the begin is a valid baseline", play_only(sid=2),
             st(sid=2, starts=1, frames=40), "count 0 4242 40 0"),
        ]
        for what, begin, end, want, *age in cases:
            with self.subTest(what):
                out = []
                lines = ["rm"] if begin is None else [f"w {begin}"]
                lines += ["t 100000", "b"]
                lines += ["rm"] if end is None else [f"w {end}"]
                lines += [f"age {a}" for a in age]
                lines += ["t 160000", "c"]
                self.run_script(lines, out)
                self.assertEqual(len(out), 1, out)
                got = out[0] if not want.startswith("count -1") else " ".join(out[0].split()[:2])
                self.assertEqual(got, want)
        # without a begin (a session that never reached CONNECTED), and a second count of one begin: unknown
        out = []
        self.run_script([f"w {old}", "c", "b", f"w {st(pid=4242, sid=2, starts=1, frames=0)}", "age 5000", "c", "c"],
                        out)
        self.assertEqual([" ".join(x.split()[:2]) for x in out], ["count -1", "count 0", "count -1"])
        self.assertEqual(out[1], "count 0 4242 0 1")
        # at a session's end the count uses video_sample's own final read (no second read of the file):
        # the state removed after the end sample does not change it
        out = []
        rows = self.run_script(["rm", "t 100000", "b", "s wireless active", f"w {st(sid=1, starts=1, frames=60)}",
                                "t 102000", "s wireless end", "rm", "c"], out)
        self.assertEqual(out, ["count 0 4242 60 1"])
        self.assertIn("video_session transport=wireless sid=1", rows[-1][1])

    def test_open_records_need_an_opportunity_for_frames(self):
        """adv14c codex C2, Fable F1, F6: a record still open at the session's end says "played, no frame" only when
        frames had time to come. The car's first frame followed a play by 0.11-0.27 s (cmu-20261123-f7c4); the
        stock side gave the video focus 11.3 s after connect once, 0.35 s another time, so a play can come moments
        before an end. A play-only open record counts when its last publication (the play: frames would publish
        a newer one) is 5 s old or more at the end read; an ended record counts at once. Without the publisher
        thread (pub=edges) only play and deinit publish: an open record's frames are unknown."""
        old = state(500, {}, {}, {}, {}, pid=4242, sid=1, ended=1, starts=2, frames=900)
        cases = [
            # (what, record at the end, its last publication's age in ms, expected count)
            ("a play just before the end: unknown", play_only(sid=2), 0, "count -1"),
            ("a play 4.9 s before the end: unknown", play_only(sid=2), 4900, "count -1"),
            ("a play 5 s before the end: played, no frame", play_only(sid=2), 5000, "count 0 4242 0 1"),
            ("an ended play-only record: played, no frame", play_only(sid=2, ended=1), 0, "count 0 4242 0 1"),
            ("an open record with frames: counted", state(500, {}, {}, {}, {}, sid=2, starts=1, frames=40), 0,
             "count 0 4242 40 1"),
            ("a publication in the wall clock's future: unknown", play_only(sid=2), -60000, "count -1"),
            ("pub=edges, open, no frame published: unknown", play_only(sid=2, pub="edges"), 60000, "count -1"),
            ("pub=edges, open, frames published at a later play: unknown",
             state(500, {}, {}, {}, {}, pub="edges", sid=2, starts=2, frames=40), 60000, "count -1"),
            ("pub=edges, ended (the deinit published every frame): played, no frame",
             play_only(sid=2, pub="edges", ended=1), 0, "count 0 4242 0 1"),
            ("pub=edges, ended with frames: counted",
             state(500, {}, {}, {}, {}, pub="edges", sid=2, ended=1, starts=1, frames=40), 0, "count 0 4242 40 1"),
        ]
        for what, end, age, want in cases:
            with self.subTest(what):
                out = []
                self.run_script([f"w {old}", "t 100000", "b", f"w {end}", f"age {age}", "t 120000", "c"], out)
                self.assertEqual(len(out), 1, out)
                self.assertEqual(out[0] if want != "count -1" else " ".join(out[0].split()[:2]), want)
        # the same through the end sample's own read (main.c: the end sample, then the count)
        out = []
        self.run_script([f"w {old}", "t 100000", "b", "s wireless active", f"w {play_only(sid=2)}", "age 6000",
                         "t 120000", "s wireless end", "c"], out)
        self.assertEqual(out, ["count 0 4242 0 1"])

    def test_minute_row_of_an_edges_record(self):
        """adv14c Fable F1: with pub=edges an open record's frames reach the file only at the deinit, so its
        seconds are not rated (they would read as seconds without a frame): state=edges. The ended record's
        seconds are rated as usual."""
        fin = {s: 30 for s in range(100, 160)}
        live = state(160, fin, fin, {s: 100 for s in fin}, {s: 20 for s in fin}, pub="edges", sid=2, starts=1,
                     frames=0)
        ended = state(160, fin, fin, {s: 100 for s in fin}, {s: 20 for s in fin}, pub="edges", sid=2, ended=1,
                      starts=1, frames=1800, out=1800)
        rows = self.run_script(["t 100000", "s wireless active", f"w {live}", "t 161500", "s wireless minute",
                                f"w {ended}", "t 162500", "s wireless end"])
        self.assertEqual(rows[0], ["161500", "video transport=wireless state=edges"])
        # the seconds skipped at the minute are rated from the ended record (100..160: 160 had no frame)
        self.assertTrue(rows[1][1].startswith("video transport=wireless n=61 idle=0 lost=0 in=0/30/30/30 "), rows)

    def test_minute_row_of_a_play_only_record(self):
        """adv14c Fable F5: a record played without a frame yet (sec=-1) is the black screen; the minute row says
        so at once (state=play-only with its plays), not state=none until the session's end."""
        rows = self.run_script(["t 100000", "s wireless active", f"w {play_only(sid=2, starts=2)}", "t 161500",
                                "s wireless minute", f"w {play_only(sid=2, starts=0)}", "t 221500",
                                "s wireless minute"])
        self.assertEqual(rows, [["161500", "video transport=wireless state=play-only starts=2"],
                                ["221500", "video transport=wireless state=none"]])


if __name__ == "__main__":
    FIXTURE = sys.argv.pop(1)
    unittest.main()
