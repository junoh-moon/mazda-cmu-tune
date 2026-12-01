"""Teardown order with the phone still joined (car, 2026-11-22).

hostapd 2.6 exits with its stations attached; the driver stops the AP role,
and the later type change removes the peer of a stopped role: the firmware
hangs (kernel WARNING, "failed to initiate cmd remove peer", recovery). The
fake iw writes those kernel lines when the type changes with a station left.
"""

import operator
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from physical_timing import STALL_SECONDS, physical_attempts
from radio_fixture import probe_clock, radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
PHONE = "7a:11:22:33:44:55"
FAULTS = ("failed to initiate cmd remove peer", "Hardware recovery")


PHONE_IP = "192.168.53.100"


def session(d, env, setup=(), phone=True, before_down=None, worker_rc=0, down_timeout=STALL_SECONDS):
    """One AP session with the phone joined, ended by "down"; returns the worker's rows."""
    for marker, value in setup:
        (d / marker).write_text(value)
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as p:
        p.stdin.write("AA teardown\n1234567890\n")
        p.stdin.close()
        p.stdin = None  # communicate() below must not touch the closed stdin
        wait_worker(p, (d / "ap/ready").exists, "AP ready")
        (d / "station-list").write_text(PHONE + "\n" if phone else "")
        if before_down:
            before_down(p)
        began = time.monotonic()
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=down_timeout)
        # A hung worker must not block the run here: bound the collection,
        # kill and reap, and end with the named failure below.
        try:
            rows = p.communicate(timeout=STALL_SECONDS)[1] or ""
        except subprocess.TimeoutExpired:
            p.kill()
            p.communicate()
            raise AssertionError(f"AP worker did not exit within {STALL_SECONDS} s of down (hung worker; killed and reaped)")
        assert p.wait(STALL_SECONDS) == worker_rc, rows
        took = time.monotonic() - began
    assert r.returncode == 0, (r.stderr, rows)
    for marker, _ in setup:
        (d / marker).unlink()
    # Nothing that names the phone or the network in any row.
    for secret in (PHONE, PHONE.upper(), PHONE_IP, "FIXTURE-NETWORK-NAME", "AA teardown", "1234567890"):
        assert secret not in rows and secret not in r.stderr, (secret, rows)
    assert "session resources released" in rows, rows
    assert not list((d / "ap").glob("*.child")), list((d / "ap").iterdir())
    assert (d / "kind").read_text() == "managed"
    return rows, took


def wait_worker_exit(p, timeout=STALL_SECONDS):
    deadline = time.monotonic() + timeout
    while p.poll() is None:
        assert time.monotonic() < deadline, "worker did not exit"
        time.sleep(0.05)


def row(rows, name):
    found = [line for line in rows.splitlines() if line.startswith(f"waa-ap: {name} ")]
    assert len(found) == 1, (name, rows)
    return dict(field.split("=", 1) for field in found[0].split()[2:])


def attached_station_teardown(d, env, attempt):
    # The phone stays after the deauthentication: its station is deleted by
    # address, still while the AP role runs, within the bounded wait.
    with attempt.watch() as watch:
        rows, took = session(d, env, [("phone-stays", "")])
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "ok", "0", "1"), t
    assert row(rows, "teardown_kernel") == {"remove_peer_failed": "0", "hw_recovery": "0"}, rows
    attempt.score("attached station teardown seconds", took, 20, operator.lt, watch=watch)


def failed_deauthentication_teardown(d, env, attempt):
    # Nothing works: no deauthentication, no deletion. Teardown still ends,
    # releases what it owns and counts the kernel lines that followed.
    with attempt.watch() as watch:
        rows, took = session(d, env, [("deauth-fails", ""), ("station-del-fails", "")])
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "failed", "1", "0"), t
    assert row(rows, "teardown_kernel") == {"remove_peer_failed": "1", "hw_recovery": "1"}, rows
    attempt.score("failed deauthentication teardown seconds", took, 20, operator.lt, watch=watch)


def unreadable_station_table_teardown(d, env, attempt):
    # The station table cannot be read: deauthenticate anyway, bounded.
    with attempt.watch() as watch:
        rows, took = session(d, env, [("station-dump-fails", "")])
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"]) == ("unknown", "ok", "unknown"), t
    attempt.score("unreadable station table teardown seconds", took, 20, operator.lt, watch=watch)


def slow_teardown(d, env, attempt):
    # ---- The time "down" waits for the supervisor (adv14 B-2) ----------------
    # The slowest teardown the fixture can make of a stop: a phone that stays after the
    # deauthentication (the 4 s drain, then deleted by address), a DHCP daemon and a hostapd that
    # need almost their whole stop waits (3 s, 8 s). It ends inside "down"'s wait.
    with attempt.watch() as watch:
        rows, took = session(d, env, [("phone-stays", ""), ("dhcp-exit-delay", "2.8"), ("hostapd-exit-delay", "7.8")])
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "ok", "0", "1"), t
    assert int(t["hostapd_stop_ms"]) >= 7000, rows
    down_wait = int(re.search(r"^down_wait=(\d+)$", ap.read_text(), re.M)[1])
    attempt.score("slow teardown minimum seconds", took, 12, operator.gt, watch=watch)
    attempt.score("slow teardown maximum seconds", took, down_wait, operator.lt, watch=watch)


for scenario in (attached_station_teardown, failed_deauthentication_teardown,
                 unreadable_station_table_teardown, slow_teardown):
    def measure(attempt):
        with tempfile.TemporaryDirectory(prefix="waa-ap-teardown-") as tmp:
            directory = Path(tmp)
            scenario(directory, radio_fixture(directory), attempt)
    physical_attempts(measure)

if sys.argv[1:] == ["--physical-only"]:
    sys.exit(0)


with tempfile.TemporaryDirectory(prefix="waa-ap-teardown-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)

    # The normal case: hostapd releases the phone while the AP still runs.
    rows, took = session(d, env)
    kernel = (d / "dmesg").read_text() if (d / "dmesg").exists() else ""
    assert not any(f in kernel for f in FAULTS), kernel
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "ok", "0", "0"), t
    assert int(t["drain_ms"]) >= 0 and int(t["hostapd_stop_ms"]) >= 0, t
    assert row(rows, "teardown_kernel") == {"remove_peer_failed": "0", "hw_recovery": "0"}, rows
    calls = (d / "calls").read_text()
    assert calls.index("deauthenticate ff:ff:ff:ff:ff:ff") < calls.index("iw dev wlan0 set type managed"), calls

    # A hostapd that needs 5 s after TERM (the old wait was 3 s and kept the
    # ownership record, as on the car) is waited for.
    rows, took = session(d, env, [("hostapd-exit-delay", "5")])
    assert "did not stop" not in rows, rows
    assert 4500 <= int(row(rows, "teardown")["hostapd_stop_ms"]) < 8000, rows

    # ---- No bare channel switch (README "Channel switch probe") -------------
    # v1.6.4 sent TI's AP switch (nl80211 command 103) here, at an owner's stop (stop_waa.sh's
    # daemon.stop) with the phone joined, without the switch announcement in the beacon: the
    # firmware stays armed and never moves, and mac80211 keeps the host's transmit queues stopped
    # for the rest of the boot (deep-20261124/ch). The stop now sends no switch request and writes
    # no probe row; the teardown is the same.
    (d / "bin/waa-daemon").symlink_to(Path(__file__).with_name("fake-daemon.py"))
    (d / "state").mkdir(mode=0o700)
    owner = dict(env, WAA_GUARD=str(d / "bin/waa-daemon"), WAA_STATE=str(d / "state"))
    arp = ("net/arp", "IP address       HW type     Flags       HW address            Mask     Device\n"
           f"{PHONE_IP}   0x1         0x2         {PHONE}     *        wlan0\n")
    for phone in (True, False):
        since = len((d / "calls").read_text())
        rows, _ = session(d, owner, [("state/daemon.stop", ""), arp], phone=phone)
        assert "chsw_probe" not in rows, rows
        assert "--ch-switch-probe" not in (d / "calls").read_text()[since:]
        assert not (d / "ap/chsw.done").exists()
        if phone:
            t = row(rows, "teardown")
            assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "ok", "0", "0"), t
            assert row(rows, "teardown_kernel") == {"remove_peer_failed": "0", "hw_recovery": "0"}, rows

    # ---- The channel-switch probe: "ap.sh chsw" (README "Channel switch probe") ----
    # The daemon runs it at an owner's stop before it ends the projection: beside the supervisor,
    # hostapd and the guard, before "down". Once per CMU start; two rows, numbers only.
    stop = ("state/daemon.stop", "")
    mark, told = d / "ap/chsw.done", d / "ap/chsw.freq"
    got = {}

    probe = probe_clock(d, ap)

    def chsw(e=owner, preflight_cs=150):
        def hook(p):
            since = len((d / "calls").read_text())
            (d / "probe-uptime").write_text("100.00 0.00\n")
            r = subprocess.run([probe, "chsw"], env=dict(e, PROBE_PREFLIGHT_CS=str(preflight_cs)),
                               capture_output=True, text=True, timeout=30)
            got.update(rc=r.returncode, rows=r.stderr,
                       calls=(d / "calls").read_text()[since:])
        return hook

    def probe_rows():
        found = [line for line in got["rows"].splitlines() if line.startswith("waa-ap: chsw_")]
        for line in found:
            assert len(line) <= 255 - 1, line  # daemon/ap.c read_logs keeps 255 bytes a line
        return {line.split()[1]: dict(w.partition("=")[::2] for w in line.split()[2:]) for line in found}

    def reset():
        for f in (mark, told, d / "freq", d / "chsw"):
            f.unlink(missing_ok=True)

    # The switch completes and the phone answers on the new channel.
    reset()
    since = len((d / "calls").read_text())
    rows, _ = session(d, owner, [stop, arp], before_down=chsw())
    assert got["rc"] == 0, got
    c = probe_rows()
    assert "--ch-switch-probe" in got["calls"], got["rows"]
    ms = c["chsw_probe"].pop("ms")
    assert c["chsw_probe"] == {"set": "1", "update": "1", "req": "0", "req_ms": "40", "event": "1", "event_ms": "620",
                               "from": "2437", "to": "2412", "count": "5", "event_freq": "2412", "clear": "1",
                               "ht": "1", "hostapd_freq": "2412", "sta_before": "1", "sta_after": "1",
                               "inactive_ms": "304", "signal": "-45", "sta_events": "0/0"}, c
    assert int(ms) == 1500, ms
    assert c["chsw_link"] == {"ping_gap_ms": "180", "ping_lost": "0/131", "tcp0": "1/0/0/12/0",
                              "tcp1": "1/0/0/40/0"}, c
    assert (f"waa-daemon --ch-switch-probe wlan0 2412 5 {d}/ap/control/wlan0 {PHONE_IP} 192.168.53.1:5288"
            in got["calls"]), got["calls"]
    assert mark.exists() and told.read_text() == "2412\n"
    for secret in (PHONE, PHONE_IP, "FIXTURE-NETWORK-NAME"):
        assert secret not in got["rows"], got["rows"]
    # the teardown after it is unchanged and sends nothing more
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "ok", "0", "0"), t
    assert len([line for line in (d / "calls").read_text()[since:].splitlines()
                if line.startswith("waa-daemon --ch-switch-probe")]) == 1, got["calls"]

    # A second owner's stop in the same CMU start: no probe, no row.
    (d / "freq").unlink()
    rows, _ = session(d, owner, [stop, arp], before_down=chsw())
    assert got["rc"] == 0 and "chsw_" not in got["rows"] and "--ch-switch-probe" not in got["calls"], got

    # The preceding sender ran at 1,500 ms. At the next kernel uptime tick,
    # the six-second sender and its watcher no longer fit the shell budget.
    reset()
    rows, _ = session(d, owner, [stop, arp], before_down=chsw(preflight_cs=151))
    assert got["rc"] == 0 and probe_rows() == {"chsw_probe": {"n/a": "", "why": "slow", "ms": "1510"}}, got["rows"]
    assert "--ch-switch-probe" not in got["calls"] and not mark.exists() and not told.exists(), got["rows"]
    print("PASS SAVE LOGS sender at 1500 ms, slow at 1510 ms, attempt preserved")

    # iw returns after the guard has withdrawn ready, still at an admissible
    # preflight tick. The sender must leave the attempt for a later stop.
    reset()
    rows, _ = session(d, owner, [stop, arp, ("guard-release-at-phy", "")], before_down=chsw(), worker_rc=1)
    (d / "guard-release").unlink()
    assert "guard releasing AP" in rows, rows
    sender_ran = "--ch-switch-probe" in got["calls"]
    assert got["rc"] == 0 and not got["rows"] and not sender_ran and not mark.exists() and not told.exists(), (
        f"SAVE LOGS during guard release: sender_ran={sender_ran} attempt_spent={mark.exists()} "
        f"probe={got['rows'].strip()}"
    )
    print(f"PASS SAVE LOGS during guard release: sender_ran={sender_ran} attempt_spent={mark.exists()}")

    # No station: one n/a row, the try kept for a later stop; two stations: the same.
    for phones, why in ((False, "why=no-station"), (True, "why=stations sta=2")):
        reset()

        def two(p, hook=chsw()):
            (d / "station-list").write_text(PHONE + "\n" + "7a:11:22:33:44:66\n")
            hook(p)
        rows, _ = session(d, owner, [stop, arp], phone=phones, before_down=two if phones else chsw())
        assert f"waa-ap: chsw_probe n/a {why} ms=" in got["rows"], got
        assert "--ch-switch-probe" not in got["calls"] and not mark.exists(), got

    # Not an owner's stop (no daemon.stop: a shutdown, the daemon's own release): nothing at all.
    reset()
    rows, _ = session(d, owner, [arp], before_down=chsw())
    assert got["rc"] == 0 and not got["rows"] and "--ch-switch-probe" not in got["calls"], got

    # A stop already under way (the stop request written): nothing.
    def stopping(p):
        (d / "ap/stop").write_text("0\n")
        chsw()(p)
    reset()
    rows, _ = session(d, owner, [stop, arp], before_down=stopping)
    assert not got["rows"] and "--ch-switch-probe" not in got["calls"], got

    # Outside a ready session ("down" done, or never up): nothing.
    reset()
    (d / "state/daemon.stop").touch()
    r = subprocess.run([ap, "chsw"], env=owner, capture_output=True, text=True, timeout=30)
    (d / "state/daemon.stop").unlink()
    assert r.returncode == 0 and not r.stderr, r

    # The other outcomes, each one row with the same fields, the teardown as before.
    for step, want in (("drops", {"event": "1", "sta_events": "1/0"}),
                       ("no-event", {"event": "0", "clear": "-2", "hostapd_freq": "0"}),
                       ("refused", {"req": "16", "event": "0", "clear": "1"}),
                       ("set-fails", {"set": "0", "update": "-2", "req": "-1", "clear": "1"}),
                       ("no-session", {"event": "1"})):
        reset()
        (d / "chsw").write_text(step)
        rows, _ = session(d, owner, [stop, arp], before_down=chsw())
        c = probe_rows()
        assert {k: c["chsw_probe"][k] for k in want} == want, (step, c)
        assert set(c["chsw_probe"]) == {"set", "update", "req", "req_ms", "event", "event_ms", "from", "to", "count",
                                        "event_freq", "clear", "ht", "hostapd_freq", "sta_before", "sta_after",
                                        "inactive_ms", "signal", "sta_events", "ms"}, (step, c)
        assert set(c["chsw_link"]) == {"ping_gap_ms", "ping_lost", "tcp0", "tcp1"}, (step, c)
        if step == "no-session":
            assert c["chsw_link"] == {"ping_gap_ms": "-", "ping_lost": "-", "tcp0": "-", "tcp1": "-"}, c
        t = row(rows, "teardown")
        assert (t["stations_before"], t["deauth"], t["stations_after"]) == ("1", "ok", "0"), (step, t)

    # Whatever fails leaves one n/a row and the stop as it was: no sender (standalone), a build
    # without the mode, unreadable or short output, or nothing sent. stock.py covers a hung sender.
    for step, e, why in (("no-sender", dict(env, WAA_STATE=str(d / "state")), "no-sender"),
                         ("unknown", owner, "sender"), ("garbage", owner, "output"), ("short", owner, "output"),
                         ("not-sent", owner, "not-sent")):
        reset()
        if step == "unknown":
            (d / "chsw-unknown").touch()
        elif step != "no-sender":
            (d / "chsw").write_text(step)
        rows, _ = session(d, e, [stop, arp], before_down=chsw(e))
        (d / "chsw-unknown").unlink(missing_ok=True)
        c = probe_rows()
        assert set(c) == {"chsw_probe"} and c["chsw_probe"].get("n/a") == "" and c["chsw_probe"]["why"] == why, (step, c)
        assert 0 <= int(c["chsw_probe"]["ms"]) < 8000, (step, c)
        if step == "not-sent":
            assert c["chsw_probe"]["req"] == "2", c
        t = row(rows, "teardown")
        assert (t["stations_before"], t["deauth"], t["stations_after"]) == ("1", "ok", "0"), (step, t)

# The three layers that wait for a stop stay ordered, inner < middle < outer: "down"'s wait for
# the supervisor (plus about 3 s for its own start and cleanup) < the daemon's bound on "down"
# (waa/daemon/ap.c; it may run "down" twice, and between the two it waits AP_CLEANUP_WAIT_MS for a
# cleanup that still holds the session lock before retiring its own worker) < stop_waa.sh's
# bounds (45 s on a lone "down", 100 s on the daemon's stop entry, 120 s for the daemon's exit,
# which also waits up to 14 s for the offer's retirement).
root = ap.parents[2]
down_wait = int(re.search(r"^down_wait=(\d+)$", ap.read_text(), re.M)[1])
ap_c = (root / "waa/daemon/ap.c").read_text()
daemon_ms = int(re.search(r'command\("down", (\d+),', ap_c)[1])
cleanup_wait_ms = int(re.search(r"AP_CLEANUP_WAIT_MS = (\d+)", ap_c)[1])
stop_waa = (root / "aa-dr/packaging/stop_waa.sh").read_text()
lone = int(re.search(r'busybox timeout -t (\d+) -s KILL "\$ap" down', stop_waa)[1])
entry = int(re.search(r'busybox timeout -t (\d+) -s KILL "\$BASE/waa/waa-daemon" --reconcile-stop', stop_waa)[1])
limit = int(re.search(r"^limit=(\d+)$", stop_waa, re.M)[1])
assert down_wait * 1000 + 3000 <= daemon_ms, (down_wait, daemon_ms)
assert down_wait + 3 <= lone, (down_wait, lone)
assert 2 * daemon_ms + cleanup_wait_ms + 1000 <= entry * 1000, (daemon_ms, cleanup_wait_ms, entry)
# The channel-switch probe runs before the daemon's "down" at an owner's stop, bounded by the daemon:
# it fits in front of the rest of the daemon's stop inside stop_waa.sh's wait for the daemon, with at
# least 5 s to spare (the margin the stop had before the probe; the daemon's process exit and the
# shim's retirement come after it).
chsw_ms = int(re.search(r"AP_CHSW_MS = (\d+)", ap_c)[1])
budget = int(re.search(r"^chsw_budget=(\d+)$", ap.read_text(), re.M)[1])
assert budget + 500 <= chsw_ms, (budget, chsw_ms)
assert chsw_ms + 2 * daemon_ms + cleanup_wait_ms + 1000 + 14000 + 5000 <= limit * 1000, (chsw_ms, daemon_ms, limit)
print("PASS teardown releases the phone while the AP runs, waits for hostapd, logs and counts kernel faults;"
      " an owner's stop sends no bare channel switch; the probe (ap.sh chsw) runs once at an owner's stop of a"
      " ready AP with one phone, bounded, never otherwise; down waits for the slowest teardown; stop bounds ordered")
