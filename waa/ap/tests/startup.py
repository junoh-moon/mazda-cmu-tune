"""Routine AP startup on the real controller with the shared radio fixture."""

import re
import subprocess
import tempfile
from pathlib import Path

from radio_fixture import probe_clock, radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA startup fixture\nstartup-fixture-secret\n"
DIAGNOSTICS = ("iw reg get", "iw phy", "iw dev wlan0 scan")


with tempfile.TemporaryDirectory(prefix="waa-ap-startup-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    tried = d / "state/ap-tuned-try"
    (d / "probe-uptime").write_text("100.00 0.00\n")
    startup = probe_clock(d, ap, drive_sleeps=True)
    dd = d / "bin/dd"
    dd.write_text("""#!/bin/sh
echo "dd $*" >> "$FIXTURE/calls"
if [ -f "$FIXTURE/other-daemon-at-mark" ]; then touch "$FIXTURE/other-daemon"; fi
"$FIXTURE/bin/clock-sleep" charge 2.49
exec /bin/dd "$@"
""")
    dd.chmod(0o755)
    # The flash flush consumes the last admissible preflight tick. STATUS
    # after fork and route setup before ready cost 400 ms each on this clock.
    (d / "hostapd-status-delay").write_text("0.40")
    (d / "route-change-delay").write_text("0.40")
    with subprocess.Popen([startup, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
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
    assert 2490 <= pre_ms < 2500, f"AP preflight {pre_ms} ms (limit 2500)"
    assert not ran and not diagnostics, (
        f"routine AP startup ran {ran}, emitted {diagnostics}, pre_ms={pre_ms}"
    )

    restore = re.search(r" restore_up=([0-9.]+) ", rows)
    ready = re.search(r"ready at uptime ([0-9.]+), .* hostapd_up=([0-9.]+) enabled_up=([0-9.]+)\n", rows)
    assert restore and ready, "AP startup timestamps are missing"
    published, spawned, enabled = map(float, ready.groups())
    restored, starting = float(restore[1]), float(start[1])
    assert restored <= starting <= spawned <= enabled <= published, (start[0], ready[0])
    gaps = {"restore-to-start": round(1000 * (starting - restored)),
            "fork-to-ENABLED": round(1000 * (enabled - spawned)),
            "ENABLED-to-ready": round(1000 * (published - enabled))}
    short = {gap: ms for gap, ms in gaps.items() if ms < 390}  # /proc/uptime has 10 ms resolution.
    assert pre_ms >= gaps["restore-to-start"], (pre_ms, gaps)
    assert not short, f"startup timing lost a 400 ms delay: {short}"
    assert all(len(line.removeprefix("waa-ap: ")) < 248 for line in rows.splitlines()), rows
    print(f"PASS routine AP startup pre_ms={pre_ms}, no radio diagnostics, clean down, gaps_ms={gaps}")

    # WIFI_GetMode 0,1 is the stock station-mode reply (ap.sh mode_query).
    # Also cover a stock daemon taking over in the mark flush while BLM still
    # reports idle (the late pidof case from the former scan.py).
    (d / "stop-on-status").touch()  # Cleanly end a start that missed the refusal.
    for marker, value, why in (
        ("blm-script", "0 0\n0 1\n", "NMS is using wlan0"),
        ("other-daemon-at-mark", "", "an AP, station or DHCP daemon already owns networking"),
    ):
        (d / marker).write_text(value)
        (d / "calls").write_text("")
        busy = subprocess.run([ap, "up", "6", "5288"], env=env, input=CREDS,
                              capture_output=True, text=True, timeout=30)
        calls = (d / "calls").read_text().splitlines()
        changed = [line.split()[0] for line in calls
                   if line.startswith(("ip addr add", "iptables -A", "hostapd ", "udhcpd "))]
        assert not changed, f"ownership recheck {marker} changed networking: {changed}"
        assert busy.returncode == 1 and f"waa-ap: {why}\n" in busy.stderr, busy.stderr
        assert not tried.exists() and "try=cleared reason=exit rc=1" in busy.stderr, busy.stderr
        (d / marker).unlink()
        print(f"PASS ownership recheck {marker} refused before changing networking and cleared the try mark")

    address_fields = sorted(set(re.findall(r"\b(bssid|ip)=", ready[0])))
    assert not address_fields, f"ready log row contains address fields: {address_fields}"
    print("PASS ready log row has no address fields")
