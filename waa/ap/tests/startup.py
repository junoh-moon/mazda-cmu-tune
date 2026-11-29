"""Routine AP startup on the real controller with the shared radio fixture."""

import re
import subprocess
import tempfile
from pathlib import Path

from radio_fixture import radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA startup fixture\nstartup-fixture-secret\n"
DIAGNOSTICS = ("iw reg get", "iw phy", "iw dev wlan0 scan")


with tempfile.TemporaryDirectory(prefix="waa-ap-startup-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    tried = d / "state/ap-tuned-try"
    dd = d / "bin/dd"
    dd.write_text('#!/bin/sh\necho "dd $*" >> "$FIXTURE/calls"\nexec /bin/dd "$@"\n')
    dd.chmod(0o755)
    # Boot startup records show the managed scan took roughly 2 s. Inject a
    # slow scan inside the old 3 s cap so its absence is measurable.
    (d / "scan-sleep").write_text("2.5")
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as worker:
        try:
            worker.stdin.write(CREDS)
            worker.stdin.close()
            wait_worker(worker, (d / "ap/ready").exists, "AP ready")
            conf = (d / "ap/hostapd.conf").read_text().splitlines()
            assert "channel=6" in conf and "wmm_ac_be_txop_limit=94" in conf, conf
            assert not tried.exists()
        finally:
            down = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=30)
        rows = worker.stderr.read()
        assert worker.wait(30) == down.returncode == 0, (rows, down.stderr)
    assert "session resources released" in rows, rows
    assert (d / "kind").read_text() == "managed" and not (d / "address").exists()
    assert not (d / "rules").read_text() and not list((d / "ap").glob("*.child"))

    calls = (d / "calls").read_text().splitlines()
    durable = [i for i, line in enumerate(calls) if line.startswith("dd ")]
    modes = [i for i, line in enumerate(calls) if line.startswith("dbus-send ") and "WIFI_GetMode" in line]
    assert [calls[i] for i in durable] == [f"dd of={tried} conv=fsync"], calls
    assert modes[0] < durable[0] < modes[1] < calls.index("ip addr add 192.168.53.1/24 dev wlan0"), calls
    ran = [line for line in calls if line in DIAGNOSTICS]
    diagnostics = re.findall(r"^waa-ap: (radio_reg|radio_scan) ", rows, re.M)
    start = re.search(r"starting radio at uptime ([0-9.]+) pre_ms=(\d+)", rows)
    assert start, rows
    pre_ms = int(start[2])
    assert not ran and not diagnostics and pre_ms < 2500, (
        f"routine AP startup ran {ran}, emitted {diagnostics}, pre_ms={pre_ms} (limit <2500)"
    )

    restore = re.search(r" restore_up=([0-9.]+) ", rows)
    ready = re.search(r"ready at uptime ([0-9.]+), .* hostapd_up=([0-9.]+) enabled_up=([0-9.]+)\n", rows)
    assert restore and ready, "AP startup timestamps are missing"
    published, spawned, enabled = map(float, ready.groups())
    assert float(restore[1]) <= float(start[1]) <= spawned <= enabled <= published, (start[0], ready[0])
    assert all(len(line.removeprefix("waa-ap: ")) < 248 for line in rows.splitlines()), rows
    print(f"PASS routine AP startup pre_ms={pre_ms} (<2500), no radio diagnostics, ordered timestamps, clean down")

    # BLM was idle during preflight and takes wlan0 before the final ownership
    # check. WIFI_GetMode 0,1 is the stock station-mode reply (ap.sh mode_query).
    (d / "blm-script").write_text("0 0\n0 1\n")
    (d / "calls").write_text("")
    busy = subprocess.run([ap, "up", "6", "5288"], env=env, input=CREDS,
                          capture_output=True, text=True, timeout=30)
    calls = (d / "calls").read_text().splitlines()
    assert busy.returncode == 1 and "waa-ap: NMS is using wlan0\n" in busy.stderr, busy.stderr
    assert not any(line.startswith(("ip addr add", "iptables -A", "hostapd ", "udhcpd ")) for line in calls), calls
    assert not tried.exists() and "try=cleared reason=exit rc=1" in busy.stderr, busy.stderr
    print("PASS ownership recheck refused stock station before changing networking and cleared the try mark")
