"""Teardown order with the phone still joined (car, 2026-11-22).

hostapd 2.6 exits with its stations attached; the driver stops the AP role,
and the later type change removes the peer of a stopped role: the firmware
hangs (kernel WARNING, "failed to initiate cmd remove peer", recovery). The
fake iw writes those kernel lines when the type changes with a station left.
"""

import os
import re
import subprocess
import tempfile
import time
from pathlib import Path
from radio_fixture import radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
PHONE = "7a:11:22:33:44:55"
FAULTS = ("failed to initiate cmd remove peer", "Hardware recovery")


PHONE_IP = "192.168.53.100"


def session(d, env, setup=(), phone=True, before_down=None, worker_rc=0, down_timeout=30):
    """One AP session with the phone joined, ended by "down"; returns the worker's rows."""
    for marker, value in setup:
        (d / marker).write_text(value)
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as p:
        p.stdin.write("AA teardown\n1234567890\n")
        p.stdin.close()
        wait_worker(p, (d / "ap/ready").exists, "AP ready")
        (d / "station-list").write_text(PHONE + "\n" if phone else "")
        if before_down:
            before_down(p)
        began = time.monotonic()
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=down_timeout)
        rows = p.stderr.read()
        assert p.wait(30) == worker_rc, rows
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


def wait_worker_exit(p, timeout=30):
    deadline = time.monotonic() + timeout
    while p.poll() is None:
        assert time.monotonic() < deadline, "worker did not exit"
        time.sleep(0.05)


def row(rows, name):
    found = [line for line in rows.splitlines() if line.startswith(f"waa-ap: {name} ")]
    assert len(found) == 1, (name, rows)
    return dict(field.split("=", 1) for field in found[0].split()[2:])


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

    # The phone stays after the deauthentication: its station is deleted by
    # address, still while the AP role runs, within the bounded wait.
    rows, took = session(d, env, [("phone-stays", "")])
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "ok", "0", "1"), t
    assert row(rows, "teardown_kernel") == {"remove_peer_failed": "0", "hw_recovery": "0"}, rows
    assert took < 20, took

    # A hostapd that needs 5 s after TERM (the old wait was 3 s and kept the
    # ownership record, as on the car) is waited for.
    rows, took = session(d, env, [("hostapd-exit-delay", "5")])
    assert "did not stop" not in rows, rows
    assert 4500 <= int(row(rows, "teardown")["hostapd_stop_ms"]) < 8000, rows

    # Nothing works: no deauthentication, no deletion. Teardown still ends,
    # releases what it owns and counts the kernel lines that followed.
    rows, took = session(d, env, [("deauth-fails", ""), ("station-del-fails", "")])
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "failed", "1", "0"), t
    assert row(rows, "teardown_kernel") == {"remove_peer_failed": "1", "hw_recovery": "1"}, rows
    assert took < 20, took

    # The station table cannot be read: deauthenticate anyway, bounded.
    rows, took = session(d, env, [("station-dump-fails", "")])
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"]) == ("unknown", "ok", "unknown"), t
    assert took < 20, took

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

    # ---- The time "down" waits for the supervisor (adv14 B-2) ----------------
    # The slowest teardown the fixture can make of a stop: a phone that stays after the
    # deauthentication (the 4 s drain, then deleted by address), a DHCP daemon and a hostapd that
    # need almost their whole stop waits (3 s, 8 s). It ends inside "down"'s wait.
    rows, took = session(d, env, [("phone-stays", ""), ("dhcp-exit-delay", "2.8"), ("hostapd-exit-delay", "7.8")],
                         down_timeout=60)
    t = row(rows, "teardown")
    assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "ok", "0", "1"), t
    assert int(t["hostapd_stop_ms"]) >= 7000, rows
    down_wait = int(re.search(r"^down_wait=(\d+)$", ap.read_text(), re.M)[1])
    assert 12 < took < down_wait, (took, down_wait)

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
assert 2 * daemon_ms + cleanup_wait_ms + 1000 + 14000 <= limit * 1000, (daemon_ms, cleanup_wait_ms, limit)
print("PASS teardown releases the phone while the AP runs, waits for hostapd, logs and counts kernel faults;"
      " an owner's stop sends no bare channel switch; down waits for the slowest teardown; stop bounds ordered")
