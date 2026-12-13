"""Drive data rows in tools/analyze_logs.py
(validation/RELEASE_V100_BETA14_CANDIDATE_2026-10-13.md).

Synthetic rows check validation, the drive_data report (fix1 coverage,
exit_jump with the Naver predicates, yaw_learn at GPS loss, rec_drop totals),
the text section, and that logs without these rows (every earlier build) are
read as before. The product rows themselves are checked against this
analyzer in tests/journal/test_log_profile.py (DriveRows). PC-only; not
vehicle, phone or DHU evidence.
"""
import contextlib
import gzip
import importlib.util
import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("analyze_logs_drive", ROOT / "tools" / "analyze_logs.py")
audit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(audit)
S = 1000000000
BOOT = "dddddddd-1111-2222-3333-444444444444"


def boot():
    return dict(kind="boot", schema=1, pid=1, mono_ns=1, boot_id=BOOT, mode=5, install="ok",
                assist_ready=False, assist_block="synthetic", wire_timestamp_modified=False,
                log_profile="persistent")


def fix1(t_ms, sat=-1, acc=4000, bearing=90000000):
    return dict(kind="fix1", d=[t_ms, 1, 375000000, 1270000000, 11111, bearing, acc, sat, 1000, -12, 50, 400, 10])


def exit_jump(ep, fix_ms, r1=False, r2=False, jump=41.2, along=40.0, send=True):
    return dict(kind="exit_jump", schema=1, mono_ns=fix_ms * 1000000 + 5, ep=ep, fix_ms=fix_ms,
                fix_send_ms=fix_ms + 2 if send else None, mode=1, lost_ms=60000, reps=59, rep_ms=58000, stock=0,
                stock_after=0, sent_choice=3, sent_ms=fix_ms - 996, dt_ms=996, jump_m=jump, along_m=along,
                cross_m=-10.0, sent_brg=90.0, fix_brg=95.0, dbrg=5.0, sent_kmh=36.0, fix_kmh=40.0, sent_acc=25.0,
                fix_acc=3.2, honest=475.97, r1=r1, r1_acc=True, r1_dt=True, r1_dist=jump >= 50, r1_speed=True,
                r2=r2, r2_kmh=148.6)


def learn(ev, at_ms, z=133, age=8000):
    return dict(kind="yaw_learn", schema=1, mono_ns=at_ms * 1000000, at_ms=at_ms, ev=ev, z=z, used=0,
                mean=None if z is None else 67, span_ms=None if z is None else 40138, dc=None if z is None else 1.0,
                dev=None if z is None else 10.0, cover=None if z is None else 1000, fixes=41 if z is not None else 0,
                age_ms=None if z is None else age, n=3)


def drop(**counts):
    row = dict(kind="rec_drop", schema=1, mono_ns=9 * S, fix1=0, exit_jump=0, yaw_learn=0, rec_drop=0, fix1_rate=0,
               exit_rate=0, lost_rate=0, why=dict(journal=0, no_writer=0, lag=0, queue=0))
    row.update(counts)
    return row


def shadow_boot(**extra):
    row = dict(kind="shadow_boot", active=True, capture_active=True, domain="model", source="test",
               assist_ready=False, mono_ns=2)
    row.update(extra)
    return row


def map_check(out, at_ms, why, cand=0, kmh=71.3, age_ms=1004, **chain):
    row = dict(kind="tunnel_map", schema=1, mono_ns=at_ms * 1000000 + 7, ev="lock" if why == "match" else "skip",
               out=out, at_ms=at_ms, cand=cand, why=why, len=None, side_m=None, s_m=None, dh=None, kmh=kmh,
               age_ms=age_ms)
    row.update(chain)
    return row


def map_release(out, at_ms, why, rel_ms):
    return dict(kind="tunnel_map", schema=1, mono_ns=(at_ms + rel_ms) * 1000000 + 9, ev="release", out=out,
                at_ms=at_ms, why=why, rel_ms=rel_ms)


def save_summary(**parts):
    row = dict(kind="save_summary", schema=1, mono_ns=900 * S, boot_id=BOOT,
               trace=dict(first=0, last=4321, queued=3, dropped=0),
               raw=dict(first=1, last=12, written=12, dropped=0, left=0, rows=9000, dropped_rows=0, pool_dropped=0,
                        io=0))
    row.update(parts)
    return row


def gzip_blocks(seqs, boot_id=BOOT):
    """A RAW stream file: one gzip member per block, header row first."""
    data = b""
    for seq in seqs:
        header = dict(kind="raw_block", schema=1, boot_id=boot_id, seq=seq, mono_ns=seq * S, dropped_blocks_total=0,
                      dropped_rows_total=0, pool_dropped_rows_total=0)
        data += gzip.compress((json.dumps(header) + "\n").encode())
    return data


def capture_end(boot_id=BOOT, mono_ns=900 * S):
    return dict(kind="capture_end", schema=1, mono_ns=mono_ns, boot_id=boot_id, domain="model", assist_ready=False,
                reason="requested", cutoff_ns=mono_ns - 1, bounded_final_drain=True)


def write_save(directory, boot_id, raw_seqs=None, last=3, extra=()):
    """One save as SAVE LOGS leaves it: logs/trace.0.jsonl with the summary
    of RAW blocks 1..last and, with raw_seqs, logs/raw.0.jsonl.gz."""
    logs = Path(directory) / "logs"
    logs.mkdir(parents=True)
    rows = [dict(boot(), boot_id=boot_id)] + list(extra) + [
        save_summary(boot_id=boot_id, raw=dict(first=1, last=last, written=last, dropped=0, left=0, rows=100,
                                               dropped_rows=0, pool_dropped=0, io=0)),
        capture_end(boot_id)]
    (logs / "trace.0.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
    if raw_seqs is not None:
        (logs / "raw.0.jsonl.gz").write_bytes(gzip_blocks(raw_seqs, boot_id))
    return logs


def save_text(report):
    text = io.StringIO()
    with contextlib.redirect_stdout(text):
        audit.print_save_summary(report.get("save"))
    return text.getvalue()


def consume(rows):
    a = audit.Auditor()
    for i, row in enumerate(rows):
        a.consume(row, "synthetic:%d" % i)
    return a.report()


def codes(report):
    return [i["code"] for i in report["issues"]]


class DriveRows(unittest.TestCase):
    def test_report(self):
        rows = [boot(), fix1(100000), fix1(101000, sat=7), fix1(104000, acc=-1),
                learn("periodic", 101000), learn("lost", 105000), exit_jump(1, 165000, r1=True, jump=50.3),
                learn("lost", 200000, z=None), exit_jump(2, 210000, send=False),
                drop(fix1=3, rec_drop=1, why=dict(journal=0, no_writer=0, lag=4, queue=0)), drop(fix1=1, exit_rate=2)]
        report = consume(rows)
        self.assertNotIn("malformed_drive_row", codes(report))
        self.assertNotIn("unknown_record_kind", codes(report))
        d = report["drive_data"]
        self.assertEqual(d["summary"], dict(fix1_rows=3, exits=2, r1_exits=1, r2_exits=0, learn_rows=3, lost_rows=2,
                                            lost_with_estimate=1, dropped=dict(fix1=4, exit_jump=0, yaw_learn=0,
                                                                               rec_drop=1, fix1_rate=0, exit_rate=2,
                                                                               lost_rate=0, why_journal=0,
                                                                               why_no_writer=0, why_lag=4,
                                                                               why_queue=0),
                                            counts="lower_bound", lower_bound=d["summary"]["lower_bound"]))
        self.assertEqual(d["fix1_sessions"]["1"], dict(rows=3, first_s=100.0, last_s=104.0, max_gap_s=3.0,
                                                      accuracy_known=2, satellites_known=1, yaw_samples=150))
        first = d["exits"][0]
        self.assertEqual((first["fix_s"], first["dt_ms"], first["dt_send_ms"], first["r1_dt_send"], first["jump_m"],
                          first["r1"], first["r1_parts"], first["reported_acc"]),
                         (165.0, 996, 998, True, 50.3, True, [True, True, True, True], 25.0))
        self.assertEqual((d["exits"][1]["dt_send_ms"], d["exits"][1]["r1_dt_send"]), (None, None))
        lost = [e for e in d["learn"] if e["ev"] == "lost"]
        self.assertEqual((lost[0]["zero"], lost[0]["used"], lost[0]["age_s"]), (2049.33, 2048.0, 8.0))
        self.assertIsNone(lost[1]["zero"])
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            audit.print_drive_data(d)
        out = text.getvalue()
        self.assertIn("Drive data (record only): 3 fix1 rows, 2 exit_jump (R1 1, R2 0)", out)
        self.assertIn("jump    50.3 m", out)
        self.assertIn("zero 2049.33 (BETA uses 2048.00)", out)
        self.assertIn("reported acc: the accuracy in the last LOCATION sent, authoritative", out)

    def test_v107_rows(self):
        # v1.0.7 (validation/WHEEL_HEADING_V107_2026-11-08.md): fix1 with the
        # front/rear difference sums, exit_jump schema 2 with both headings.
        f = dict(fix1(100000), d=fix1(100000)["d"] + [60, -40])
        e = dict(exit_jump(1, 165000), schema=2, wheel_brg=92.0, gyro_brg=80.0, wheel_dbrg=3.0, gyro_dbrg=15.0,
                 wheel_steps=55, gyro_steps=5)
        n = dict(exit_jump(2, 210000), schema=2, wheel_brg=None, gyro_brg=None, wheel_dbrg=None, gyro_dbrg=None,
                 wheel_steps=0, gyro_steps=0)
        report = consume([boot(), f, e, n])
        self.assertNotIn("malformed_drive_row", codes(report))
        exits = report["drive_data"]["exits"]
        self.assertEqual((exits[0]["wheel_dbrg"], exits[0]["gyro_dbrg"], exits[0]["wheel_steps"]), (3.0, 15.0, 55))
        self.assertIsNone(exits[1]["gyro_dbrg"])
        for row in (dict(f, d=f["d"][:14]), dict(e, wheel_steps=None), dict(e, gyro_dbrg="x")):
            self.assertIn("malformed_drive_row", codes(consume([boot(), row])), row)

    def test_stale_speed_fix1(self):
        # Stale speed check (validation/STALE_SPEED_2026-11-25.md): fix1 adds
        # band low/high and the wheel speed of the check (km/h x 10, -1 none).
        f = dict(fix1(100000), d=fix1(100000)["d"] + [60, -40, 350, 370, 360])
        g = dict(fix1(101000), d=fix1(101000)["d"] + [60, -40, -1, -1, -1])
        report = consume([boot(), f, g])
        self.assertNotIn("malformed_drive_row", codes(report))
        for row in (dict(f, d=f["d"][:16]), dict(f, d=f["d"][:15] + [-2, 0, 0]), dict(f, d=f["d"][:15] + [0, 0, 10000])):
            self.assertIn("malformed_drive_row", codes(consume([boot(), row])), row)

    def test_position_shift_values(self):
        # GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md): fix1 adds
        # the send's "ps" (source, age ms, why) and the move of the sent
        # coordinates (1e-7 deg); exit_jump measures to the fix as it was sent
        # and adds the distance to its stock coordinates when they differ.
        stale = fix1(100000)["d"] + [60, -40, 350, 370, 360]
        f = dict(fix1(100000), d=stale + [1, 1250, 0, -12, 1415])
        g = dict(fix1(101000), d=stale + [0, 99999, 7, 0, 0])
        h = dict(fix1(102000), d=stale + [3, 3600, 10, 999999, -999999])
        e = dict(exit_jump(1, 165000), stock_jump_m=15.0)
        report = consume([boot(), f, g, h, e])
        self.assertNotIn("malformed_drive_row", codes(report))
        self.assertEqual(report["drive_data"]["exits"][0]["stock_jump_m"], 15.0)
        self.assertNotIn("stock_jump_m", consume([boot(), exit_jump(1, 165000)])["drive_data"]["exits"][0])
        for row in (dict(f, d=stale + [1, 1250, 0, -12]), dict(f, d=stale + [5, 1250, 0, 0, 0]),
                    dict(f, d=stale + [4, 1250, 0, 0, 0]),             # 4 is a replacement's source, never a fix's
                    dict(f, d=stale + [1, 100000, 0, 0, 0]), dict(f, d=stale + [1, -1, 0, 0, 0]),
                    dict(f, d=stale + [1, 1250, 11, 0, 0]), dict(f, d=stale + [1, 1250, 0, 1000000, 0]),
                    dict(f, d=stale + [1, 1250, 0, 0, -1000000]), dict(f, d=stale + [0, 1250, 7, 0, 5]),
                    dict(e, stock_jump_m=-1), dict(e, stock_jump_m=None), dict(e, stock_jump_m="x")):
            self.assertIn("malformed_drive_row", codes(consume([boot(), row])), row)

    def test_exit_withdrawal_groups(self):
        dr = [5998, 260, 225, 130]
        wd = [3000, "cadence_gap"]
        for groups in ({}, {"dr": dr}, {"wd": wd}, {"dr": dr, "wd": wd},
                       {"dr": [5998, 260, None, None]}):  # a replacement without a bearing
            with self.subTest(groups=groups):
                row = dict(exit_jump(1, 165000), **groups)
                report = consume([boot(), row])
                self.assertNotIn("malformed_drive_row", codes(report))
                entry, = report["drive_data"]["exits"]
                self.assertEqual({k: entry[k] for k in ("dr", "wd") if k in entry}, groups)

    def test_malformed_exit_withdrawal_groups(self):
        for groups in ({"dr": None}, {"dr": [1, 2, 3]}, {"dr": [1, 2, True, 4]},
                       {"dr": [None, 2, 3, 4]}, {"dr": [1, None, 3, 4]},
                       {"wd": None}, {"wd": [1]}, {"wd": [1.5, "cadence_gap"]},
                       {"wd": [1, "unknown"]}):
            with self.subTest(groups=groups):
                self.assertFalse(audit.drive_row_valid(dict(exit_jump(1, 165000), **groups)))

    def test_tunnel_map_keys(self):
        # Tunnel centreline steering (validation/TUNNEL_MAP_STEER_2026-11-14.md):
        # optional keys on schema 2 exit_jump rows of a locked outage.
        base = dict(exit_jump(1, 165000), schema=2, wheel_brg=92.0, gyro_brg=80.0, wheel_dbrg=3.0, gyro_dbrg=15.0,
                    wheel_steps=55, gyro_steps=5)
        m1 = dict(base, map=1, map_len=812, map_s=640.3, map_rel="yaw", map_rel_ms=12300, map_dev=23.4,
                  sens_jump_m=75.0, sens_cross_m=-70.1, jump_m=12.0)
        m2 = dict(base, ep=2, fix_ms=265000, map=1, map_len=1500, map_s=1510.2, map_rel="end", map_rel_ms=90000,
                  map_dev=3.1, sens_jump_m=None, sens_cross_m=None, jump_m=20.0)
        m3 = dict(base, ep=3, fix_ms=365000, map=1, map_len=900, map_s=400.0, map_rel="none", map_rel_ms=0,
                  map_dev=1.0, sens_jump_m=105.0, sens_cross_m=100.0, jump_m=16.0)
        plain = dict(base, ep=4, fix_ms=465000)
        report = consume([boot(), m1, m2, m3, plain])
        self.assertNotIn("malformed_drive_row", codes(report))
        d = report["drive_data"]
        self.assertEqual(d["summary"]["map"], dict(exits=3, releases=dict(yaw=1, end=1, none=1),
                                                   jump_m=dict(n=3, median=16.0, max=20.0),
                                                   sens_jump_m=dict(n=2, median=90.0, max=105.0)))
        self.assertEqual((d["exits"][0]["map_rel"], d["exits"][0]["sens_jump_m"]), ("yaw", 75.0))
        self.assertNotIn("map", d["exits"][3])
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            audit.print_drive_data(d)
        self.assertIn("tunnel map: 3 of 4 exits steered by the map; releases end 1, none 1, yaw 1; "
                      "jump median 16.0 max 20.0 m (n 3); sensor-only jump median 90.0 max 105.0 m (n 2)",
                      text.getvalue())
        for row in (dict(m1, map=2), dict(m1, map=True), dict(m1, map_rel="other"), dict(m1, map_rel_ms=-1),
                    dict(m1, sens_jump_m="x"), dict(m1, map_rel_ms=None)):
            self.assertIn("malformed_drive_row", codes(consume([boot(), row])), row)
        # No mapped exit: no map summary at all.
        self.assertNotIn("map", consume([boot(), plain])["drive_data"]["summary"])

    def test_tunnel_map_check_rows(self):
        # One ordinary drive answers "map loaded?" (shadow_boot) and "why not
        # engaged?" (tunnel_map rows: the entry check of each GPS loss and the
        # first release of an engaged one).
        report = consume([boot(), shadow_boot(tunnel_map="loaded", tunnel_chains=1234, tunnel_min_m=300),
                          map_check(1, 100000, "side", cand=2, len=412, side_m=18.4, s_m=-12.3, dh=-3.3),
                          map_check(2, 200000, "match", cand=1, len=800, side_m=6.0, s_m=50.0, dh=-10.0),
                          map_release(2, 200000, "end", 41200),
                          map_check(3, 300000, "no_fix", kmh=None, age_ms=None),
                          map_check(4, 400000, "match", cand=1, len=499, side_m=1.0, s_m=0.0, dh=0.5),
                          map_check(5, 500000, "speed", kmh=3.2),
                          drop(tunnel_map=2, map_rate=1)])
        self.assertNotIn("malformed_drive_row", codes(report))
        self.assertNotIn("unknown_record_kind", codes(report))
        t = report["tunnel_map"]
        self.assertEqual(t["boots"], [dict(session=1, state="loaded", tunnels=1234, shortest_m=300)])
        self.assertEqual(t["summary"], dict(checked=5, engaged=2, engaged_300_499_m=1,
                                            not_engaged=dict(side=1, no_fix=1, speed=1), releases=dict(end=1),
                                            rows_refused=3))
        first, second = t["outages"][0], t["outages"][1]
        self.assertEqual((first["outage"], first["at_s"], first["engaged"], first["why"], first["candidates"],
                          first["length_m"], first["short"], first["side_m"], first["portal_m"],
                          first["heading_deg"], first["kmh"], first["fix_age_s"], first["release"]),
                         (1, 100.0, False, "side", 2, 412, True, 18.4, -12.3, -3.3, 71.3, 1.004, None))
        self.assertEqual((second["engaged"], second["short"], second["release"]),
                         (True, False, dict(why="end", after_s=41.2)))
        self.assertEqual(report["drive_data"]["summary"]["dropped"]["tunnel_map"], 2)
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            audit.print_tunnel_map(t)
        out = text.getvalue()
        self.assertIn("Tunnel map loaded? boot 1: yes, 1234 tunnels, shortest 300 m", out)
        self.assertIn("Tunnel map at GPS loss: 5 checked, 2 engaged (1 in a 300-499 m tunnel), 3 not engaged "
                      "(no_fix 1, side 1, speed 1); releases end 1; rows refused or limited 3", out)
        self.assertIn("outage 1 at 100.0 s: NOT engaged: side distance above 15 m; nearest of 2 candidates: "
                      "412 m tunnel (300-499 m), side 18.4 m, portal -12.3 m, heading -3.3 deg; speed 71.3 km/h, "
                      "fix age 1.0 s", out)
        self.assertIn("outage 2 at 200.0 s: engaged: 800 m tunnel, side 6.0 m, portal 50.0 m, heading -10.0 deg; "
                      "speed 71.3 km/h, fix age 1.0 s; released after 41.2 s: tunnel end", out)
        self.assertIn("outage 3 at 300.0 s: NOT engaged: no seeded position or fix time at the loss", out)
        # No release row: the steering also ends without one when the GPS
        # returns (or the row was limited), so nothing is claimed about it.
        self.assertIn("boot 1 outage 4 at 400.0 s: engaged: 499 m tunnel (300-499 m), side 1.0 m, portal 0.0 m, "
                      "heading 0.5 deg; speed 71.3 km/h, fix age 1.0 s; no separate release row (the steering also "
                      "ends without one when the GPS returns)", out)
        self.assertNotIn("still engaged", out)
        self.assertIn("   boot 1 outage 1 at 100.0 s: NOT engaged", out)

    def test_tunnel_map_several_boots(self):
        # The outage number restarts at every boot: the boot is named beside it.
        report = consume([boot(), shadow_boot(tunnel_map="loaded", tunnel_chains=9, tunnel_min_m=300),
                          map_check(1, 100000, "match", cand=1, len=800, side_m=6.0, s_m=50.0, dh=-10.0),
                          dict(boot(), boot_id="eeeeeeee-1111-2222-3333-444444444444"),
                          shadow_boot(tunnel_map="loaded", tunnel_chains=9, tunnel_min_m=300),
                          map_check(1, 50000, "speed", kmh=3.2)])
        t = report["tunnel_map"]
        self.assertEqual([(o["session"], o["outage"], o["engaged"]) for o in t["outages"]],
                         [(1, 1, True), (2, 1, False)])
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            audit.print_tunnel_map(t)
        self.assertIn("   boot 1 outage 1 at 100.0 s: engaged: 800 m tunnel", text.getvalue())
        self.assertIn("   boot 2 outage 1 at 50.0 s: NOT engaged: speed below 5 km/h", text.getvalue())

    def test_tunnel_length_class(self):
        # 300-499 m: the product writes whole metres with the fraction cut
        # (499.9 m is 499, tests/runtime/test_drive_rows.cpp), 500 is outside.
        for length, short in ((299, False), (300, True), (499, True), (500, False)):
            report = consume([boot(), map_check(1, 100000, "match", cand=1, len=length, side_m=1.0, s_m=0.0, dh=0.5)])
            self.assertEqual(report["tunnel_map"]["outages"][0]["short"], short, length)
            self.assertEqual(report["tunnel_map"]["summary"]["engaged_300_499_m"], int(short), length)

    def test_tunnel_map_file_states(self):
        # The boot row alone answers "map loaded?"; without tunnel_map rows
        # the text says why there is no check.
        for state, want in (("off", "no: switched off by the tunnelmap-off marker"),
                            ("missing", "no: the map file could not be opened"),
                            ("invalid", "no: the map file is unusable"),
                            ("no_beta", "no: BETA positions are not running")):
            report = consume([boot(), shadow_boot(tunnel_map=state)])
            self.assertEqual(report["tunnel_map"]["boots"], [dict(session=1, state=state, tunnels=None, shortest_m=None)])
            text = io.StringIO()
            with contextlib.redirect_stdout(text):
                audit.print_tunnel_map(report["tunnel_map"])
            self.assertIn("Tunnel map loaded? boot 1: " + want, text.getvalue())
            self.assertIn("Tunnel map at GPS loss: no check (the map is not loaded)", text.getvalue())
        report = consume([boot(), shadow_boot(tunnel_map="loaded", tunnel_chains=7, tunnel_min_m=301)])
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            audit.print_tunnel_map(report["tunnel_map"])
        # No check row is not "no GPS loss".
        self.assertIn("Tunnel map at GPS loss: no check row in these rows (this does not show that the GPS was never "
                      "lost: only a loss that BETA took over is checked)", text.getvalue())
        self.assertNotIn("no GPS loss", text.getvalue())
        # A release row whose check row was refused still shows.
        report = consume([boot(), map_release(9, 900000, "yaw", 1500)])
        only = report["tunnel_map"]["outages"][0]
        self.assertEqual((only["outage"], only["engaged"], only["why"], only["release"]),
                         (9, True, None, dict(why="yaw", after_s=1.5)))
        # A boot row of an earlier build (no tunnel_map field) and no rows: no section.
        report = consume([boot(), shadow_boot()])
        self.assertNotIn("tunnel_map", report)
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            audit.print_tunnel_map(report.get("tunnel_map"))
        self.assertEqual(text.getvalue(), "")

    def test_malformed_tunnel_map_rows(self):
        good = map_check(1, 100000, "side", cand=2, len=412, side_m=18.4, s_m=-12.3, dh=-3.3)
        bad = [dict(good, why="other"), dict(good, ev="lock"), dict(good, cand=-1), dict(good, out=0),
               dict(good, side_m="x"), dict(good, age_ms=-1), dict(good, schema=2), dict(good, ev="other"),
               dict(map_release(1, 100000, "end", 5), why="none"), dict(map_release(1, 100000, "end", 5), rel_ms=-1),
               dict(drop(), tunnel_map=1), dict(drop(), tunnel_map=1, map_rate=-1)]
        # A check row without one of its value keys is malformed too (the
        # report reads every key): an issue, never a crash.
        bad += [{k: v for k, v in good.items() if k != gone} for gone in ("len", "side_m", "s_m", "dh", "kmh", "age_ms")]
        for row in bad:
            report = consume([boot(), row])
            self.assertIn("malformed_drive_row", codes(report), row)
            self.assertNotIn("tunnel_map", report, row)
        for row in (dict(shadow_boot(), tunnel_map="other"), dict(shadow_boot(), tunnel_map="loaded"),
                    dict(shadow_boot(), tunnel_map="loaded", tunnel_chains=0, tunnel_min_m=300),
                    dict(shadow_boot(), tunnel_map="off", tunnel_chains=3, tunnel_min_m=300)):
            self.assertIn("malformed_tunnel_map_boot", codes(consume([boot(), row])), row)

    def test_save_summary_rows(self):
        # "Anything missing in this save?": the worker's own counts at the
        # capture stop, checked against the RAW blocks in the input.
        def run(summary, raw_seqs=None, end=True, extra=()):
            a = audit.Auditor()
            if raw_seqs is not None:
                a.raw_load(gzip_blocks(raw_seqs), "raw.0.jsonl.gz")
            rows = [boot()] + list(extra) + [summary]
            if end:
                rows.append(dict(kind="capture_end", schema=1, mono_ns=summary["mono_ns"], boot_id=BOOT, domain="model",
                                 assist_ready=False, reason="requested", cutoff_ns=summary["mono_ns"] - 1,
                                 bounded_final_drain=True))
            for i, row in enumerate(rows):
                a.consume(row, "synthetic:%d" % i)
            report = a.report()
            text = io.StringIO()
            with contextlib.redirect_stdout(text):
                audit.print_save_summary(report.get("save"))
            return report, text.getvalue()
        report, out = run(save_summary(), raw_seqs=range(1, 13))
        self.assertNotIn("malformed_save_summary", codes(report))
        self.assertNotIn("unknown_record_kind", codes(report))
        self.assertEqual(report["save"]["saves"], [dict(
            session=1, boot_id="dddddddd", save="-", trace=dict(first=0, last=4321, queued=3, dropped=0),
            raw=dict(first=1, last=12, written=12, dropped=0, left=0, rows=9000, dropped_rows=0, pool_dropped=0, io=0),
            capture_end=True, raw_blocks_in_input=12, raw_blocks_missing=0, record_rows_limited=0,
            record_rows_refused=0, missing=[])])
        self.assertIn("Anything missing in this save? boot dddddddd: nothing missing by the worker's counts: trace "
                      "rows 0..4321 queued, 0 dropped, capture_end written; RAW blocks 1..12, 12 written, 0 dropped, "
                      "0 left in memory, 12 of 12 in this save", out)
        # Every way a part can be missing is named.
        report, out = run(save_summary(trace=dict(first=0, last=99, queued=0, dropped=7),
                                       raw=dict(first=1, last=12, written=9, dropped=2, left=1, rows=9000,
                                                dropped_rows=350, pool_dropped=4, io=28)),
                          raw_seqs=[1, 2, 3, 6, 7, 8, 9, 10, 11], end=False,
                          extra=[drop(fix1=3, exit_rate=1)])
        only = report["save"]["saves"][0]
        self.assertEqual((only["capture_end"], only["raw_blocks_in_input"], only["raw_blocks_missing"],
                          only["record_rows_limited"], only["record_rows_refused"]), (False, 9, 3, 1, 3))
        self.assertEqual(only["missing"], [
            "trace: 7 rows dropped by a full writer queue",
            "trace: no capture_end after the summary (the queued rows may not have reached the file)",
            "RAW: 2 blocks (350 rows) dropped in memory",
            "RAW: 4 rows refused (no free block)",
            "RAW: 1 blocks still in memory at the stop",
            "RAW: file writing stopped (io 28)",
            "RAW: 3 of blocks 1..12 are not in this save (dropped in memory, rotated out or lost)"])
        self.assertIn("Anything missing in this save? boot dddddddd: YES: trace: 7 rows dropped", out)
        self.assertIn("; drive record rows not written by design, not a save loss: 1 held back by the row limit, "
                      "3 refused by the write gate (rec_drop)", out)
        # No writer thread, no RAW stream, RAW files not given: said, not counted as missing.
        report, out = run(save_summary(trace=None, raw=None))
        only = report["save"]["saves"][0]
        self.assertEqual((only["missing"], only["raw_blocks_in_input"], only["raw_blocks_missing"]), ([], None, None))
        self.assertIn("no writer queue (rows written inline)", out)
        self.assertIn("no RAW stream", out)
        report, out = run(save_summary())
        self.assertIn("no RAW file in this save (blocks could not be checked)", out)
        self.assertEqual(report["save"]["saves"][0]["missing"], [])
        # Rows held back by the row limit are not a save loss: with the queue
        # and the RAW blocks whole, a map_rate-only log is "nothing missing".
        report, out = run(save_summary(), raw_seqs=range(1, 13), extra=[drop(tunnel_map=0, map_rate=1)])
        only = report["save"]["saves"][0]
        self.assertEqual((only["missing"], only["record_rows_limited"], only["record_rows_refused"]), ([], 1, 0))
        self.assertIn("Anything missing in this save? boot dddddddd: nothing missing by the worker's counts: ", out)
        self.assertNotIn("YES", out)
        self.assertIn("12 of 12 in this save; drive record rows not written by design, not a save loss: 1 held back "
                      "by the row limit, 0 refused by the write gate (rec_drop)", out)
        # No block yet.
        report, out = run(save_summary(raw=dict(first=None, last=None, written=0, dropped=0, left=0, rows=0,
                                                dropped_rows=0, pool_dropped=0, io=0)), raw_seqs=[])
        self.assertEqual(report["save"]["saves"][0]["missing"], [])
        for row in (dict(save_summary(), schema=2), dict(save_summary(), trace=dict(first=0, last=1)),
                    dict(save_summary(), raw=dict(first=1)), dict(save_summary(), boot_id=None),
                    dict(save_summary(), trace="x"),
                    save_summary(raw=dict(first=1, last=None, written=0, dropped=0, left=0, rows=0, dropped_rows=0,
                                          pool_dropped=0, io=0))):
            report, out = run(row)
            self.assertIn("malformed_save_summary", codes(report), row)
            self.assertNotIn("save", report)
        # A log without the row (every earlier build): no section.
        report = consume([boot(), dict(kind="capture_end", schema=1, mono_ns=5 * S)])
        self.assertNotIn("save", report)
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            audit.print_save_summary(report.get("save"))
        self.assertEqual(text.getvalue(), "")

    def test_save_check_is_per_save(self):
        # Read through the real input path. A save with only its trace cannot
        # be checked against RAW blocks, and the RAW files of another save
        # (another boot) must not turn that into "every block missing".
        other = "eeeeeeee-1111-2222-3333-444444444444"
        with tempfile.TemporaryDirectory() as tmp:
            first = write_save(Path(tmp) / "a", BOOT)
            second = write_save(Path(tmp) / "b", other, raw_seqs=[1, 2, 3])
            report = audit.analyze([str(first), str(second)])
            saves = report["save"]["saves"]
            self.assertEqual([(x["boot_id"], x["raw_blocks_in_input"], x["raw_blocks_missing"], x["missing"])
                              for x in saves], [("dddddddd", None, None, []), ("eeeeeeee", 3, 0, [])])
            out = save_text(report)
            self.assertIn("Anything missing in this save? boot dddddddd in %s: nothing missing by the worker's counts"
                          % first.resolve(), out)
            self.assertIn("RAW blocks 1..3, 3 written, 0 dropped, 0 left in memory, no RAW file in this save (blocks "
                          "could not be checked)", out)
            self.assertIn("boot eeeeeeee in %s: nothing missing by the worker's counts" % second.resolve(), out)
            self.assertIn("3 of 3 in this save", out)
            self.assertNotIn("YES", out)
            # The first save alone reads the same.
            alone = audit.analyze([str(first)])["save"]["saves"]
            self.assertEqual((alone[0]["raw_blocks_in_input"], alone[0]["missing"]), (None, []))

    def test_save_check_two_copies_of_one_boot(self):
        # Two copies of one boot, a log directory and an exported archive; the
        # archive lacks block 2. The whole copy must not cover for it.
        with tempfile.TemporaryDirectory() as tmp:
            whole = write_save(Path(tmp) / "whole", BOOT, raw_seqs=[1, 2, 3])
            cut = write_save(Path(tmp) / "cut", BOOT, raw_seqs=[1, 3])
            archive = Path(tmp) / "export.tar.gz"
            with tarfile.open(archive, "w:gz") as tar:
                tar.add(cut, arcname="logs")
            for inputs in ([str(whole), str(archive)], [str(archive), str(whole)]):
                report = audit.analyze(inputs)
                by_save = dict((x["save"], x) for x in report["save"]["saves"])
                self.assertEqual(sorted(by_save), sorted(["export.tar.gz", str(whole.resolve())]))
                good, bad = by_save[str(whole.resolve())], by_save["export.tar.gz"]
                self.assertEqual((good["raw_blocks_in_input"], good["raw_blocks_missing"], good["missing"]),
                                 (3, 0, []))
                self.assertEqual((bad["raw_blocks_in_input"], bad["raw_blocks_missing"], bad["missing"]),
                                 (2, 1, ["RAW: 1 of blocks 1..3 are not in this save (dropped in memory, rotated out "
                                         "or lost)"]))
                out = save_text(report)
                self.assertIn("boot dddddddd in export.tar.gz: YES: RAW: 1 of blocks 1..3 are not in this save", out)
                self.assertIn("boot dddddddd in %s: nothing missing by the worker's counts" % whole.resolve(), out)

    def test_malformed_rows(self):
        bad = [dict(fix1(1000), d=[1, 1, 2]), dict(fix1(1000), d=[1000, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]),
               dict(fix1(1000), d=[1000, 1, 0, 0, 0, 360000000, 0, 0, 0, 0, 0, 0, 0]),
               dict(fix1(1000), d=[1000, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1.5]),
               dict(exit_jump(1, 5000), r1="true"), dict(exit_jump(1, 5000), jump_m=-1),
               dict(exit_jump(1, 5000), schema=2), dict(learn("lost", 5000), ev="other"),
               dict(learn("lost", 5000), mean=None), dict(drop(), fix1=-1), dict(drop(), schema=None),
               dict(exit_jump(1, 5000), sent_choice=None), dict(drop(), why=dict(lag=1)),
               dict(exit_jump(1, 5000), fix_send_ms=-1)]
        for row in bad:
            report = consume([boot(), row])
            self.assertIn("malformed_drive_row", codes(report), row)
            self.assertNotIn("drive_data", report, row)

    def test_logs_without_drive_rows(self):
        # No section at all: reports of earlier logs stay byte-identical.
        report = consume([boot(), dict(kind="capture_end", schema=1, mono_ns=5 * S)])
        self.assertNotIn("drive_data", report)
        self.assertNotIn("drive_data", report["lower_bounds"])
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            audit.print_drive_data(report.get("drive_data"))
        self.assertEqual(text.getvalue(), "")


if __name__ == "__main__":
    unittest.main()
