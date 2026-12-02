"""Stock-owner refusals, stale-stop admission and crash recovery with the real AP worker."""

import os
import subprocess
import tempfile
import time
from pathlib import Path
from radio_fixture import kernel_one, radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
with tempfile.TemporaryDirectory(prefix="waa-ap-safety-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    creds = "AA fixture\n1234567890\n"

    def call(*args):
        return subprocess.run(
            [ap, *args],
            env=env,
            input=creds,
            text=True,
            capture_output=True,
            timeout=25,
        )

    dd = d / "bin/dd"
    dd.write_text('#!/bin/sh\necho "dd $*" >> "$FIXTURE/calls"\nexec /bin/dd "$@"\n')
    dd.chmod(0o755)
    for marker, value, why in [
        ("other-daemon", "udhcpd", "already owns"),
        ("kind", "AP", "managed mode"),
        ("address", "1", "IPv4 address"),
        ("policy", "ACCEPT", "INPUT policy"),
    ]:
        (d / marker).write_text(value)
        (d / "calls").write_text("")
        r = call("up", "6", "5288")
        assert r.returncode and why in r.stderr, (marker, r.stderr)
        assert not (d / "rules").read_text() and not (d / "ap/hostapd.child").exists()
        assert "dd " not in (d / "calls").read_text(), f"{marker}: attempted a durable write"
        (d / marker).unlink()
    dd.unlink()
    # adv1 C6 (opus-a F5): IPv6 on wlan0 would expose the stock anonymous D-Bus.
    v6 = d / "procsys/net/ipv6/conf/wlan0/disable_ipv6"
    v6.unlink()                      # the fixture's link to a kernel file reading 1
    v6.write_text("0\n")
    r = call("up", "6", "5288")
    assert r.returncode and "IPv6 enabled on wlan0" in r.stderr, r.stderr
    assert not (d / "rules").read_text() and not (d / "ap/hostapd.child").exists()
    v6.unlink()
    v6.symlink_to(kernel_one())      # back to the car's state: a kernel file reading 1
    (d / "fail-hostapd").touch()
    (d / "dmesg").write_text("[ 30.1] usb 2-1: new device\n[ 31.2] wlcore: ERROR firmware boot failed\n"
                             "[ 31.3] cfg80211: Calling CRDA to update world regulatory domain\n"
                             "[ 31.4] wl12xx: ERROR SSID = FIXTURE-NETWORK-NAME\n"
                             "[ 31.5] wl12xx: ERROR No SSID in beacon!\n"
                             "[ 31.6] wlan0: new bssid 02:10:20:30:40:50 station 02-00-00-00-00-37\n")
    (d / "hostapd-configs").unlink(missing_ok=True)
    r = call("up", "6", "5288")
    # A hostapd that fails with every configuration: the tuned start falls back
    # once to the plain one, which fails the same way; nothing is remembered.
    assert r.returncode and r.stderr.count("hostapd exited status=42") == 2, r.stderr
    assert (d / "hostapd-configs").read_text() == "tuned\nplain\n", r.stderr
    assert r.stderr.count("waa-ap: hostapd_config ") == 2, r.stderr
    assert "waa-ap: hostapd_config profile=tuned reason=first-choice\n" in r.stderr, r.stderr
    assert "waa-ap: hostapd_config profile=plain reason=tuned-exited\n" in r.stderr, r.stderr
    assert "hostapd exited during readiness" in r.stderr, r.stderr
    assert not (d / "state/ap-tuned-refused").exists()
    # adv1 C4 (opus-b F6): the start failure says why, on the failure path only.
    for row in ("hostapd raw_state=none", "iw dev wlan0 info rc=0: Interface wlan0 type",
                "kernel [ 31.2] wlcore: ERROR firmware boot failed", "kernel [ 31.3] cfg80211: Calling CRDA"):
        assert row in r.stderr, (row, r.stderr)
    assert "usb 2-1" not in r.stderr
    # round 11: a row that names the network never; the driver's fixed error rows about it and
    # the rows with the AP's address stay
    assert "FIXTURE-NETWORK-NAME" not in r.stderr and "02-00-00-00-00-37" not in r.stderr, "private driver arguments reached AP stderr"
    for row in ("kernel [ 31.5] wl12xx: ERROR No SSID in beacon!", "kernel [ 31.6] wlan0: new bssid"):
        assert row in r.stderr, (row, r.stderr)
    # H14: a kernel line that carries a station MAC must not put it on flash.
    assert "02:10:20:30:40:50" not in r.stderr, r.stderr
    assert "kernel [ 31.6] wlan0: new bssid xx:xx:xx:xx:xx:xx" in r.stderr, r.stderr
    assert (d / "hostapd-stdin").read_text() == "/dev/null", (d / "hostapd-stdin").read_text()
    (d / "fail-hostapd").unlink()
    (d / "hostapd-state").write_text("COUNTRY_UPDATE")
    r = call("up", "6", "5288")
    assert r.returncode and "hostapd exited during readiness" in r.stderr, r.stderr
    assert (d / "country-status-read").exists()
    assert "hostapd raw_state=COUNTRY_UPDATE status_rc=0" in r.stderr, r.stderr
    # adv9 (fable-a M1, fable-b 1): hostapd runs but never enables, and the
    # wait is ended from outside ("down": the daemon's 180 s limit, SAVE LOGS,
    # TURN OFF). The worker must leave the same evidence as a failure; it used
    # to leave "starting radio" and "session resources released" only.
    (d / "country-status-read").unlink()
    (d / "hostapd-state").write_text("UNINITIALIZED")
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as p:
        p.stdin.write(creds)
        p.stdin.close()
        wait_worker(p, (d / "ap/dhcp.child").exists, "children of the never-enabled AP")
        time.sleep(3)  # at least one readiness round has looked at hostapd
        assert p.poll() is None and not (d / "ap/ready").exists()
        assert call("down").returncode == 0
        cut = p.stderr.read()
        assert p.wait(25) == 0, cut
    for row in ("stopped while waiting for the AP: enabled=no", "hostapd raw_state=UNINITIALIZED status_rc=0",
                "iw dev wlan0 info rc=0: Interface wlan0 type"):
        assert row in cut, (row, cut)
    assert "1234567890" not in cut and "AA fixture" not in cut, cut
    (d / "country-status-read").touch()
    (d / "hostapd-state").unlink()
    (d / "ap/stop").touch()
    with subprocess.Popen(
        [ap, "up", "6", "5288"],
        env=env,
        stdin=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    ) as p:
        try:
            p.stdin.write(creds)
            p.stdin.close()
            wait_worker(p, (d / "ap/ready").exists, "AP ready after stale stop")
            assert (d / "kind").read_text() == "AP"
            p.kill()
            p.wait(4)
            assert call("status").returncode, "dead supervisor reported ready"
        finally:
            if p.poll() is None:
                p.kill()
                p.wait(4)
            assert call("down").returncode == 0
    assert (d / "kind").read_text() == "managed"
    assert int((d / "sys/flags").read_text(), 0) & 1
    assert (d / "sys/address").read_text().strip() == "02:10:20:30:40:50"
    assert not (d / "address").exists() and not (d / "rules").read_text()
print(
    "PASS four stock refusals, child exit status, stale stop, crash and link restoration"
)

# Lose the supervisor while its child's journal rename is in flight. Once the
# rename returns, the waiting program must have no authority to start on its own.
for child, command in (("hostapd", "hostapd "), ("dhcp", "udhcpd ")):
    with tempfile.TemporaryDirectory(prefix="waa-ap-journal-") as tmp:
        d = Path(tmp)
        env = radio_fixture(d)
        (d / "kind").write_text("managed")
        env["WAA_STATE"] = str(d / "state")
        (d / "state").mkdir(mode=0o700)
        env["HOLD_JOURNAL"] = str(d / "ap" / (child + ".child"))
        mv = d / "bin/mv"
        mv.write_text('#!/bin/sh\nif [ "$2" = "$HOLD_JOURNAL" ]; then\n'
                      '    : > "$FIXTURE/at-rename"\n'
                      '    read -r release < "$FIXTURE/release" || exit 1\nfi\n'
                      'exec /bin/mv "$@"\n')
        mv.chmod(0o755)
        os.mkfifo(d / "release")
        # Keep the fixture writer open so a failed start cannot hang teardown.
        with open(d / "release", "r+b", buffering=0) as release, subprocess.Popen(
            [ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE, text=True
        ) as worker:
            try:
                worker.stdin.write(creds)
                worker.stdin.close()
                wait_worker(worker, (d / "at-rename").exists, child + " journal publication")
                worker.kill()
                worker.wait(5)
            finally:
                release.write(b"go\n")
                down = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=25)
            assert down.returncode == 0, down.stderr
        assert not any(line.startswith(command) for line in (d / "calls").read_text().splitlines()), (
            child + " started after its supervisor died during journaling")
        assert (d / "kind").read_text() == "managed" and not (d / "address").exists()
        assert not (d / "rules").read_text() and not list((d / "ap").glob("*.child"))
print("PASS a supervisor lost during journal publication cannot launch either child")
