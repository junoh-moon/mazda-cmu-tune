"""The arrival-gap records end to end on the host: gaps.c (gap_test writes the preload's file for each scenario) ->
the daemon's agap rows (stream.c, through stream_fixture "agap") -> agap.py, the reader.
Usage: test_agap.py <gap_test> <stream_fixture>"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import agap  # noqa: E402
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import daemon_rows  # noqa: E402

FIXTURE = Path(sys.argv.pop()).resolve()
GAP_TEST = Path(sys.argv.pop()).resolve()


class Agap(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="waa-agap-")
        cls.root = Path(cls.tmp.name)
        r = subprocess.run([GAP_TEST, str(cls.root)], capture_output=True, text=True, timeout=120)
        print(r.stdout, end="")
        assert r.returncode == 0 and "GAP PASS" in r.stdout, r.stdout

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def rows(self, name, extra=()):
        work = Path(tempfile.mkdtemp(dir=self.root))
        for d in ("state", "aac"):
            (work / d).mkdir(mode=0o700)
        if extra[:1] == ("music",):
            (work / "ieee80211/phy0/wl12xx").mkdir(parents=True)
            (work / "phy0").mkdir()
            (work / "phy0/index").write_text("0\n")
        env = dict(os.environ, WAA_STATE=str(work / "state"), WAA_AAC_DIR=str(work / "aac"), WAA_DIR=str(work),
                   WAA_STREAM_MODE=str(work / "mode"), WAA_AAC_STRIKE=str(work / "strike"), WAA_BOOT_ID="b")
        r = subprocess.run([FIXTURE, "agap", str(self.root / f"{name}.gaps"), *extra], env=env, capture_output=True,
                           text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return (work / "state/daemon.log").read_text().splitlines()

    def check(self, name):
        lines = self.rows(name)
        rows = [x for x in lines if " agap " in x]
        self.assertTrue(rows)
        self.assertTrue(all(len(x) + 1 <= 383 for x in rows), max(len(x) for x in rows))
        recs = agap.records(rows)
        want = [tuple(int(v) for v in line.split()) for line in (self.root / f"{name}.want").read_text().splitlines()]
        for rec in recs:
            self.assertTrue(rec["complete"], rec)
            mine = [w for w in want if rec["start"] < w[1] <= rec["end"] or (rec is recs[0] and w[1] <= rec["end"])]
            closed = [w for w in mine if not w[3]]  # a lower bound is in the list, not in the counts
            if not rec["ov"]:
                self.assertEqual(rec["n"][0], len(closed), rec)
                self.assertEqual(rec["n"][1], sum(w[1] - w[0] >= 200 for w in closed))
                self.assertEqual(rec["n"][2], sum(w[1] - w[0] >= 1000 for w in closed))
            short = [w[1] - w[0] for w in closed if 100 <= w[1] - w[0] < 200]
            bins = tuple(sum(lo <= v < lo + 20 for v in short) for lo in range(100, 200, 20))
            self.assertEqual(rec.get("h"), (*bins, sum(short)), rec)
            self.assertGreaterEqual(rec["l"], 200)
            self.assertEqual(sorted(rec["gaps"]), sorted(w for w in mine if w[1] - w[0] >= rec["l"]), rec)
        return recs, rows

    def test_music_history_after_startup(self):
        # Ages at agap publication, from the 11 and 14 Dec daemon logs: the
        # longest zero run ended this many ms before the minute was logged.
        cases = [(544, 62081), (160, 67550), (1280, 73800), (704, 39750), (224, 18428),
                 (384, 57051), (672, 37238), (320, 56287), (736, 85139), (320, 73176),
                 (128, 104165), (544, 57309), (1184, 97675)]
        for duration, age in cases:
            at = 300000 - age
            start = at // 60000 * 60000
            # Reuse the publisher's real sparse list and CRC, varying just
            # its minute and zero observation. No matching socket required.
            header, row = (self.root / "sparse.gaps").read_text().splitlines()
            fields = row.split()
            fields[1:3] = [str(start), str(start + 60000)]
            fields[fields.index("z=0")] = f"z=1,{at-start}/{duration}"
            (self.root / "music.gaps").write_text(header + "\n" + " ".join(fields) + "\n")
            lines = self.rows("music", ("music",))
            air = [l for l in lines if " music_air " in l]
            self.assertTrue(air, f"no radio history at age {age} ms")
            self.assertTrue(all(len(l) + 1 <= 383 for l in air))
            music, = daemon_rows.windows(lines)[0, 1]["music"]
            self.assertEqual((music["at"], music["ms"], music["end"]), (at, duration, "zero"))
            self.assertTrue(music["complete"])
            bins = music["bins"]
            self.assertLessEqual(bins[0]["offset"], -4000)
            self.assertGreater(bins[-1]["offset"] + bins[-1]["seen"], 500)
            self.assertTrue(all(b["good"] == 1 for b in bins))
            self.assertGreater(len(air), 1)
            self.assertFalse(daemon_rows.windows(air[:-1])[0, 1]["music"][0]["complete"])
            self.assertFalse(daemon_rows.windows(air[1:])[0, 1]["music"][0]["complete"])

    def test_music_missing_and_boundary(self):
        header, row = (self.root / "sparse.gaps").read_text().splitlines()
        rows = [header]
        for i, (start, z) in enumerate([(0, "1,59000/544"), (60000, "1,50000/320"), (180000, "1,100/320"),
                                        (180000, "1,60000/512"), (240000, "1,59990/224"),
                                        (240000, "1,60001/320")], 1):
            fields = row.split()
            fields[:3] = map(str, [i, start, start + 60000])
            fields[fields.index("z=0")] = "z=" + z
            rows.append(" ".join(fields))
        (self.root / "music.gaps").write_text("\n".join(rows) + "\n")
        lines = self.rows("music", ("music",))
        events = daemon_rows.windows(lines)[0, 1]["music"]
        self.assertEqual([(e["at"], e["complete"]) for e in events],
                         [(110000, False), (180100, True), (240000, True), (299990, False)])
        self.assertTrue(all(b["state"] == "?" for b in events[0]["bins"]))
        self.assertTrue(any(b["state"] == "bin" for b in events[-1]["bins"]))
        missed = daemon_rows.windows(self.rows("music", ("music", "miss")))[0, 1]["music"]
        self.assertEqual([e["complete"] for e in missed], [False, True, False, False])
        self.assertTrue(any(b["state"] == "?" for b in missed[2]["bins"]))

    def test_sparse(self):
        recs, _ = self.check("sparse")
        self.assertEqual(len(recs), 1)
        self.assertEqual([g[1] - g[0] for g in recs[0]["gaps"]], [271, 1321])
        self.assertEqual(recs[0]["gaps"][1][2], 2)  # the Play after the 5 s pause: its generation
        self.assertTrue(54000 < recs[0]["ms"] < 55500, recs[0]["ms"])

    def test_player_lead_and_device_silence(self):
        recs, rows = self.check("sparse")
        self.assertIn(" q=1/0/0 z=0 ", rows[0], "missing direct playback observation")
        self.assertEqual(recs[0].get("ad"), "4321/4800", "stock delay offset (ms) and frames")
        self.assertEqual(recs[0].get("leads"), [(200, 0), (300, None)])

    def test_dense(self):
        recs, rows = self.check("dense")
        self.assertEqual((recs[0]["n"][0], recs[0]["l"], len(recs[0]["gaps"])), (150, 200, 75))
        self.assertIsNone(recs[0].get("ad"), "device delay without a sample")
        self.assertGreaterEqual(recs[0]["k"], 2)
        self.assertEqual(recs[0]["leads"], [(180, 20)] * 75)
        # A minute of 100 ms gaps uses the histogram without a continuation row.
        self.assertEqual((recs[1]["n"][0], recs[1]["l"], recs[1]["gaps"]), (599, 200, []))
        # a part lost on the way (a row the writer refused) is detected, not decoded wrongly
        cut = [x for x in rows if f" agap r={recs[0]['r']}.2 " not in x]
        self.assertFalse(agap.records(cut)[0]["complete"])
        boot = ["0 startup boot=first"]
        expected = [dict(r, boot="first") for r in recs]
        for first in (cut, [x.replace(" d=", " d=0", 1) for x in rows]):
            repaired = agap.records(boot + first + boot + rows)
            self.assertEqual(repaired, expected)
            self.assertEqual(agap.records(boot + rows + boot + first), expected)

    def test_leads_across_boots_in_one_log(self):
        _, rows = self.check("dense")
        other = [x.replace("A2", "B3") if " p=" in x else x for x in rows]
        recs = agap.records(["0 startup boot=first", *rows, "0 startup boot=second", *other])
        self.assertEqual([r["leads"][0] for r in recs if r["gaps"]], [(180, 20), (200, 40)])

    def test_cli_decodes_record_split_across_rotated_logs(self):
        recs, rows = self.check("dense")
        record = recs[0]
        older, newer = self.root / "daemon.log.1", self.root / "daemon.log"
        # v1.6.4–v1.6.9 AP rows can sit between parts of an audio record.
        older.write_text("0 startup boot=first\n" + rows[0] + "\n"
                         "101 ap chsw_probe n/a why=no-station ms=50\n"
                         "102 ap chsw_link ping_gap_ms=800 ping_lost=6/148 tcp0=- tcp1=-\n")
        newer.write_text("\n".join(rows[1:record["k"]]) + "\n")
        output = subprocess.check_output([sys.executable, agap.__file__, older, newer], text=True, timeout=30)
        print(output.splitlines()[0], flush=True)
        self.assertIn("gaps=75", output)
        self.assertEqual(output.count("lead_ms=(180, 20)"), 75)

    def test_boundary_and_terminal(self):
        recs, _ = self.check("boundary")
        self.assertEqual(len(recs), 3)
        self.assertEqual((recs[0]["n"][0], recs[0]["end"]), (0, 18000000))  # playing, no gap: published
        g = recs[1]["gaps"]
        self.assertLess(g[0][0], recs[1]["start"])  # the gap that crossed the minute: in the minute it ended in
        self.assertEqual((g[-1][3], g[-1][1]), (1, 18020900))  # the terminal gap: a lower bound, at the deinit
        self.assertEqual(recs[2]["start"], 18020900)  # the same minute in the next session: from the cut

    def test_overrun(self):
        recs, _ = self.check("overrun")
        self.assertEqual(sum(r["ov"] for r in recs), 76)

    def test_empty_minute(self):
        recs, _ = self.check("empty")
        self.assertEqual((len(recs), recs[0]["n"], recs[0]["gaps"]), (1, (0, 0, 0), []))
        self.assertTrue(59900 < recs[0]["ms"] <= 60000)

    def test_lost_records_and_new_process(self):
        """the fixture reads a file holding only the first record, then one holding only the third (the second was
        missed: the file keeps 8), then the first again from another pid: lost= counts the missed one; a new
        process starts again at 1"""
        lines = self.rows("boundary", ["lost"])
        heads = [x for x in lines if " agap r=" in x and " t=" in x]
        self.assertIn(" r=3 ", heads[1])
        self.assertIn(" lost=1 ", heads[1])
        self.assertIn(" r=1 ", heads[2])


if __name__ == "__main__":
    unittest.main(verbosity=2)
