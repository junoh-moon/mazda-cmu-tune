"""Teardown order with the phone still joined (car, 2026-11-22).

hostapd 2.6 exits with its stations attached; the driver stops the AP role,
and the later type change removes the peer of a stopped role: the firmware
hangs (kernel WARNING, "failed to initiate cmd remove peer", recovery). The
fake iw writes those kernel lines when the type changes with a station left.
"""

import operator
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from physical_timing import STALL_SECONDS, physical_attempts
from radio_fixture import radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
PHONE = "7a:11:22:33:44:55"
FAULTS = ("failed to initiate cmd remove peer", "Hardware recovery")


PHONE_IP = "192.168.53.100"


def session(d, env, setup=(), down_timeout=STALL_SECONDS):
    """One AP session with the phone joined, ended by "down"; returns the worker's rows."""
    for marker, value in setup:
        (d / marker).write_text(value)
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, start_new_session=True) as p:
        p.stdin.write("AA teardown\n1234567890\n")
        p.stdin.close()
        p.stdin = None  # communicate() below must not touch the closed stdin
        wait_worker(p, (d / "ap/ready").exists, "AP ready")
        (d / "station-list").write_text(PHONE + "\n")
        began = time.monotonic()
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=down_timeout)
        # A hung worker must not block the run here: bound the collection,
        # kill and reap, and end with the named failure below.
        try:
            rows = p.communicate(timeout=STALL_SECONDS)[1] or ""
        except subprocess.TimeoutExpired:
            # The stuck foreground child holds the pipe: a bare kill of the
            # shell leaves it, and an unbounded communicate waits forever.
            # Kill the whole process group, close and reap bounded, then end
            # with the named failure below.
            os.killpg(os.getpgid(p.pid), signal.SIGKILL)
            try:
                p.communicate(timeout=STALL_SECONDS)
            except subprocess.TimeoutExpired:
                pass
            raise AssertionError(f"AP worker did not exit within {STALL_SECONDS} s of down (hung worker; killed and reaped)")
        assert p.wait(STALL_SECONDS) == 0, rows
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

    r = subprocess.run([ap, "chsw"], env=env, capture_output=True, text=True, timeout=10)
    usage = "waa-ap: usage: ap.sh up CHANNEL PORT | down | status"
    assert (r.returncode, r.stderr.strip()) == (1, usage), (r.returncode, r.stderr)
    print("PASS ap.sh refuses the retired chsw sub-command")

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
# Two command retirements, one worker retirement and two worker waits at 500 ms each (daemon/ap.c).
stop_ms = 2 * daemon_ms + cleanup_wait_ms + 2500
assert stop_ms <= entry * 1000, (stop_ms, entry)
assert stop_ms + 14000 + 5000 <= limit * 1000, (stop_ms, limit)
print(f"PASS teardown waits for the slowest teardown; AP bound {stop_ms} ms within {entry} s;"
      f" with 14000 ms offer retirement within {limit} s")
