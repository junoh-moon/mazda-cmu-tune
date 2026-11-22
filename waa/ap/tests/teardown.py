"""Teardown order with the phone still joined (car, 2026-11-22).

hostapd 2.6 exits with its stations attached; the driver stops the AP role,
and the later type change removes the peer of a stopped role: the firmware
hangs (kernel WARNING, "failed to initiate cmd remove peer", recovery). The
fake iw writes those kernel lines when the type changes with a station left.
"""

import subprocess
import tempfile
import time
from pathlib import Path
from radio_fixture import radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
PHONE = "7a:11:22:33:44:55"
FAULTS = ("failed to initiate cmd remove peer", "Hardware recovery")


def session(d, env, setup=()):
    """One AP session with the phone joined, ended by "down"; returns the worker's rows."""
    for marker, value in setup:
        (d / marker).write_text(value)
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as p:
        p.stdin.write("AA teardown\n1234567890\n")
        p.stdin.close()
        wait_worker(p, (d / "ap/ready").exists, "AP ready")
        (d / "station-list").write_text(PHONE + "\n")
        began = time.monotonic()
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=30)
        rows = p.stderr.read()
        assert p.wait(30) == 0, rows
        took = time.monotonic() - began
    assert r.returncode == 0, (r.stderr, rows)
    for marker, _ in setup:
        (d / marker).unlink()
    assert PHONE not in rows and PHONE.upper() not in rows, rows
    assert "session resources released" in rows, rows
    assert not list((d / "ap").glob("*.child")), list((d / "ap").iterdir())
    assert (d / "kind").read_text() == "managed"
    return rows, took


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
print("PASS teardown releases the phone while the AP runs, waits for hostapd, logs and counts kernel faults")
