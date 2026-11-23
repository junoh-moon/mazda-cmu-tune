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

    # ---- The channel-switch probe (README "Channel switch probe") ----------
    # An owner's stop (stop_waa.sh's daemon.stop: SAVE LOGS, TURN OFF, INSTALL,
    # REMOVE) of a ready AP with the phone joined tries TI's AP channel switch
    # once per CMU start, before the drain, and writes one row.
    (d / "bin/waa-daemon").symlink_to(Path(__file__).with_name("fake-daemon.py"))
    (d / "state").mkdir(mode=0o700)
    owner = dict(env, WAA_GUARD=str(d / "bin/waa-daemon"), WAA_STATE=str(d / "state"))
    stop = ("state/daemon.stop", "")
    arp = ("net/arp", "IP address       HW type     Flags       HW address            Mask     Device\n"
           f"{PHONE_IP}   0x1         0x2         {PHONE}     *        wlan0\n")
    mark = d / "ap/chsw.done"

    def probe(rows):
        found = [line for line in rows.splitlines() if line.startswith("waa-ap: chsw_probe ")]
        assert len(found) == 1, rows
        return dict(word.partition("=")[::2] for word in found[0].split()[2:])

    def no_probe(rows, since):
        assert "chsw_probe" not in rows, rows
        assert "--ch-switch-probe" not in (d / "calls").read_text()[since:], since

    def calls_since():
        return len((d / "calls").read_text())

    def unchanged(rows, deleted="0"):
        """The teardown after the probe: the same release, rows and order as without it."""
        t = row(rows, "teardown")
        assert (t["stations_before"], t["deauth"], t["stations_after"], t["deleted"]) == ("1", "ok", "0", deleted), t
        assert row(rows, "teardown_kernel") == {"remove_peer_failed": "0", "hw_recovery": "0"}, rows

    def ordered(since):
        calls = (d / "calls").read_text()[since:]
        assert (calls.index("--ch-switch-probe") < calls.index("deauthenticate ff:ff:ff:ff:ff:ff")
                < calls.index("iw dev wlan0 set type managed")), calls

    def reset():
        mark.unlink(missing_ok=True)
        for name in ("freq", "chsw", "phone-silent", "chsw-unknown"):
            (d / name).unlink(missing_ok=True)

    # The switch completes and the phone answers on the new channel.
    reset()
    since = calls_since()
    rows, base = session(d, owner, [stop, arp])
    c = probe(rows)
    ms = c.pop("ms")
    assert c == {"req": "0", "event": "1", "event_ms": "530", "from": "2437", "to": "2412", "event_freq": "2412",
                 "hostapd_freq": "2412", "sta_before": "1", "sta_after": "1", "inactive_ms": "304",
                 "signal": "-45", "ping": "ok"}, c
    assert 0 <= int(ms) < 4500, ms
    assert "waa-daemon --ch-switch-probe wlan0 2412 5 1500" in (d / "calls").read_text()[since:]
    ordered(since)
    unchanged(rows)
    assert mark.exists()

    # A second teardown in the same CMU start: no probe.
    (d / "freq").unlink()
    since = calls_since()
    rows, _ = session(d, owner, [stop, arp])
    no_probe(rows, since)
    unchanged(rows)

    # No station at the stop: no probe, and the one try is kept for later,
    # but the skip is now a row on flash (H11) instead of a silent return.
    reset()
    since = calls_since()
    rows, _ = session(d, owner, [stop, arp], phone=False)
    assert "waa-ap: chsw_probe n/a why=no-station" in rows, rows
    assert "--ch-switch-probe" not in (d / "calls").read_text()[since:], since
    assert not mark.exists()

    # Not an owner's stop (no daemon.stop: the shutdown's SIGTERM, the
    # daemon's own release, its death): no probe.
    since = calls_since()
    rows, _ = session(d, owner, [arp])
    no_probe(rows, since)
    unchanged(rows)

    # A fault: the guard releases the AP (supervisor exit 1), with daemon.stop present.
    since = calls_since()

    def release(p):
        (d / "guard-release").touch()
        wait_worker_exit(p)

    rows, _ = session(d, owner, [stop, arp], before_down=release, worker_rc=1)
    (d / "guard-release").unlink()
    no_probe(rows, since)
    assert "guard releasing AP" in rows, rows

    # A fault: hostapd is gone before the stop: no probe (and no drain).
    since = calls_since()

    def kill_hostapd(p):
        pid = int((d / "ap/hostapd.child").read_text().split()[0])
        os.kill(pid, 9)
        while Path(f"/proc/{pid}").exists() and Path(f"/proc/{pid}/stat").read_text().split()[2] != "Z":
            time.sleep(0.02)

    rows, _ = session(d, owner, [stop, arp], before_down=kill_hostapd)
    no_probe(rows, since)

    # The phone does not answer on the new channel.
    reset()
    (d / "chsw").write_text("drops")
    rows, _ = session(d, owner, [stop, arp])
    c = probe(rows)
    assert (c["event"], c["sta_after"], c["ping"]) == ("1", "1", "no"), c
    unchanged(rows)

    # The firmware never reports completion: the row says so, no ping, the teardown goes on.
    reset()
    (d / "chsw").write_text("no-event")
    since = calls_since()
    rows, _ = session(d, owner, [stop, arp])
    c = probe(rows)
    assert (c["req"], c["event"], c["event_ms"], c["event_freq"], c["hostapd_freq"], c["ping"]) == \
        ("0", "0", "-1", "0", "2437", "n/a"), c
    ordered(since)
    unchanged(rows)

    # A completion for wlan0 that names another frequency is no completion of this switch:
    # event=2 in the row, and no ping (the queues may still be stopped).
    reset()
    (d / "chsw").write_text("other-freq")
    rows, _ = session(d, owner, [stop, arp])
    c = probe(rows)
    assert (c["event"], c["event_freq"], c["ping"]) == ("2", "2462", "n/a"), c
    unchanged(rows)

    # A kernel without the command answers EOPNOTSUPP (95).
    reset()
    (d / "chsw").write_text("refused")
    rows, _ = session(d, owner, [stop, arp])
    c = probe(rows)
    assert (c["req"], c["event"], c["hostapd_freq"], c["sta_after"], c["ping"]) == ("95", "0", "2437", "1", "n/a"), c
    unchanged(rows)

    # Whatever fails leaves one n/a row and the teardown as it was: no
    # sender (standalone), a build without the mode, unreadable output, a
    # request never sent, a sender that hangs past its bound.
    for step, e, why in (("no-sender", dict(env, WAA_STATE=str(d / "state")), "no-sender"),
                         ("unknown", owner, "sender"), ("garbage", owner, "output"),
                         ("not-sent", owner, "not-sent"), ("hang", owner, "timeout")):
        reset()
        if step == "unknown":
            (d / "chsw-unknown").touch()
        elif step != "no-sender":
            (d / "chsw").write_text(step)
        rows, took = session(d, e, [stop, arp])
        c = probe(rows)
        assert c.get("n/a") == "" and c.get("why") == why and set(c) <= {"n/a", "why", "req", "ms"}, (step, c)
        assert c.get("req", "2") == "2" and 0 <= int(c["ms"]) < 4500, (step, c)
        unchanged(rows)
        if step == "hang":  # killed at its 2 s bound
            assert took < base + 3, (took, base)

    # ---- The time "down" waits for the supervisor (adv14 B-2) ----------------
    # The worst the fixture can make of an owner's stop: the sender held in the kernel past its
    # bound (2 s + about 3 s while the driver flushes and sends the firmware command), a phone
    # that stays after the deauthentication (the 4 s drain, then deleted by address), a DHCP
    # daemon and a hostapd that need almost their whole stop waits (3 s, 8 s). Before, "down"
    # gave up after 20 s and the daemon killed the worker's group mid-stop: no teardown rows.
    reset()
    (d / "chsw").write_text("kernel-hang")
    rows, took = session(d, owner, [stop, arp, ("phone-stays", ""), ("dhcp-exit-delay", "2.8"),
                                    ("hostapd-exit-delay", "7.8")], down_timeout=60)
    c = probe(rows)
    assert c.get("why") == "timeout" and int(c["ms"]) >= 4500, c
    unchanged(rows, deleted="1")
    assert int(row(rows, "teardown")["hostapd_stop_ms"]) >= 7000, rows
    down_wait = int(re.search(r"^down_wait=(\d+)$", ap.read_text(), re.M)[1])
    assert 20 < took < down_wait, (took, down_wait)

    # The stop request came long ago (its time is in the stop file; here 0, as if the supervisor
    # saw it only now): what is left of "down"'s wait cannot hold the probe at its cap and the
    # teardown after it, so no probe, one row, and the one try is kept for a later stop.
    reset()

    def stale_stop(p):
        (d / "ap/stop").write_text("0\n")
        wait_worker_exit(p)

    since = calls_since()
    rows, _ = session(d, owner, [stop, arp], before_down=stale_stop)
    c = probe(rows)
    assert c.get("why") == "budget" and int(c["left_ms"]) < 27000, c
    assert "--ch-switch-probe" not in (d / "calls").read_text()[since:]
    assert not mark.exists()
    unchanged(rows)

    # adv14b2 opus O6, codex A1: the probe's cap is its 4 s budget, the timeout watcher's extra
    # second after its last bounded call and about 3 s the kernel can hold the request (8 s); the
    # teardown after it is its waits (the drain's 4 s, DHCP 3 s, hostapd 8 s) plus about 300 ms for
    # each bounded call still to come, counted from what this session owns (here one phone, both
    # rules, the address: 23 calls, about 22 s). The old sum (7 s + 20 s = 27 s) left out two calls
    # and the watcher: a stop the supervisor sees about 6 s late leaves 27-30 s, too little now.
    reset()

    def late_stop(p):
        up = float(Path("/proc/uptime").read_text().split()[0])
        (d / "ap/stop").write_text("%d\n" % (up * 1000 - 6000))
        wait_worker_exit(p)

    since = calls_since()
    rows, _ = session(d, owner, [stop, arp], before_down=late_stop)
    c = probe(rows)
    assert c.get("why") == "budget" and 27000 <= int(c["left_ms"]) < int(c["need_ms"]), c
    assert int(c["need_ms"]) == 8000 + 15000 + 23 * 300, c
    assert "--ch-switch-probe" not in (d / "calls").read_text()[since:]
    assert not mark.exists()
    unchanged(rows)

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
      " the channel-switch probe runs once at an owner's stop with the phone joined, bounded, never at a fault"
      " or when the stop's budget is spent; down waits for the slowest teardown; stop bounds ordered")
