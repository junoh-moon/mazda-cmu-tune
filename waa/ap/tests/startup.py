"""Routine AP startup on the real controller with the shared radio fixture."""

import operator
import re
import subprocess
import tempfile
from pathlib import Path

from physical_timing import STALL_SECONDS, physical_attempts
from radio_fixture import probe_clock, radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA startup fixture\nstartup-fixture-secret\n"
DIAGNOSTICS = ("iw reg get", "iw phy", "iw dev wlan0 scan")
FLASH_WAIT_MS = 800


def instrument_preflight(startup):
    source = startup.read_text()
    # Read the native uptime at the product's preflight boundaries.
    head, body = source.split("\n", 1)
    sample = r"""fixture_preflight_sample() {
    fixture_marker=$1
    IFS=' ' read -r fixture_uptime fixture_idle < /proc/uptime || exit 94
    printf 'fixture_preflight %s %s\n' "$fixture_marker" "$fixture_uptime" >&2
}
"""
    for line, label in (("now; worker_from=$now_ms", "begin"), ("now; radio_from=$now_ms", "end")):
        assert body.count(line) == 1, line
        body = body.replace(line, f"{line}; fixture_preflight_sample {label}")
    startup.write_text(head + "\n" + sample + body)


def preflight_wall_ms(rows):
    stamps = re.findall(r"^fixture_preflight (begin|end) (\d+\.\d+)$", rows, re.M)
    assert [label for label, _ in stamps] == ["begin", "end"], rows
    return (float(stamps[1][1]) - float(stamps[0][1])) * 1000


def check_startup(d, attempt):
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    tried = d / "state/ap-tuned-try"
    (d / "probe-uptime").write_text("100.00 0.00\n")
    startup = probe_clock(d, ap, drive_sleeps=True)
    instrument_preflight(startup)
    dd = d / "bin/dd"
    dd.write_text(f"""#!/bin/sh
echo "dd $*" >> "$FIXTURE/calls"
if [ -f "$FIXTURE/other-daemon-at-mark" ]; then touch "$FIXTURE/other-daemon"; fi
"$FIXTURE/bin/clock-sleep" charge {FLASH_WAIT_MS / 1000}
exec /bin/dd "$@"
""")
    dd.chmod(0o755)
    # Leave headroom for CPU and real I/O on top of the driven flash wait.
    # STATUS after fork and route setup before ready cost 400 ms each.
    (d / "hostapd-status-delay").write_text("0.40")
    (d / "route-change-delay").write_text("0.40")
    with subprocess.Popen([startup, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as worker:
        try:
            with attempt.watch() as watch:
                worker.stdin.write(CREDS)
                worker.stdin.close()
                worker.stdin = None  # communicate() below must not touch the closed stdin
                wait_worker(worker, (d / "ap/ready").exists, "AP ready")
            conf = (d / "ap/hostapd.conf").read_text().splitlines()
            assert "channel=6" in conf and "wmm_ac_be_txop_limit=94" in conf, conf
            assert not tried.exists()
        finally:
            down = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=STALL_SECONDS)
        # A hung worker must not block the run here: bound the collection,
        # kill and reap, and end with the named failure below.
        try:
            rows = worker.communicate(timeout=STALL_SECONDS)[1] or ""
        except subprocess.TimeoutExpired:
            worker.kill()
            worker.communicate()
            raise AssertionError(f"AP worker did not exit within {STALL_SECONDS} s of down (hung worker; killed and reaped)")
        assert worker.wait(STALL_SECONDS) == down.returncode == 0, (rows, down.stderr)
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
    wall_ms = preflight_wall_ms(rows)
    # The flash fixture advances uptime without sleeping, so pre_ms (the
    # product's own row) is 800 on every healthy run: keep the master bound on
    # it in both modes; the wall part is the physical score below.
    assert FLASH_WAIT_MS <= pre_ms < 2500 and wall_ms >= 0, (pre_ms, wall_ms)
    attempt.score("AP preflight ms", FLASH_WAIT_MS + wall_ms, 2500, operator.lt, watch=watch)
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
                              capture_output=True, text=True, timeout=STALL_SECONDS)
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


def measure(attempt):
    with tempfile.TemporaryDirectory(prefix="waa-ap-startup-") as tmp:
        check_startup(Path(tmp), attempt)


physical_attempts(measure)
