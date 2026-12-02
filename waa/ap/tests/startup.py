"""Routine AP startup on the real controller with the shared radio fixture."""

import operator
import os
import re
import signal
import subprocess
import tempfile
from pathlib import Path

from sys import argv

from physical_timing import STALL_SECONDS, physical_attempts
from radio_fixture import probe_clock, radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA startup fixture\nstartup-fixture-secret\n"
DIAGNOSTICS = ("iw reg get", "iw phy", "iw dev wlan0 scan")
FLASH_WAIT_MS = 800
STALL_WATCHDOG = 120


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
if [ -f "$FIXTURE/other-daemon-at-mark" ]; then cat "$FIXTURE/other-daemon-at-mark" > "$FIXTURE/other-daemon"; fi
"$FIXTURE/bin/clock-sleep" charge {FLASH_WAIT_MS / 1000}
exec /bin/dd "$@"
""")
    dd.chmod(0o755)
    # Leave headroom for CPU and real I/O on top of the driven flash wait.
    # STATUS after fork and route setup before ready cost 400 ms each.
    (d / "hostapd-status-delay").write_text("0.40")
    (d / "route-change-delay").write_text("0.40")
    # Boot startup records show the managed scan took roughly 2 s. Inject a
    # slow scan inside the old 3 s cap so its absence is measurable.
    (d / "scan-sleep").write_text("2.5")
    # The driven controller routes every wait through the sleep() function
    # probe_clock injects, so nothing execs bin/sleep. Give that function the
    # wait wrapper's edges: while the stock marker is missing every wait is
    # the marker wait, and after the hostapd fork the first integer wait with
    # carrier 0 is the carrier wait. Master's interval asserts (1 s, never
    # subsecond) read the stamps.
    plain_sleep = 'sleep() { "$FIXTURE/bin/clock-sleep" "$@"; }'
    edge_sleep = r"""sleep() {
    if [ ! -f "$WAA_BLM_BOOT" ]; then
        printf '%s\n' "$1" > "$FIXTURE/marker-wait"
    elif [ "$1" = 1 ] && [ -s "$WAA_AP_RUN/hostapd.child" ] &&
         [ ! -e "$FIXTURE/carrier-wait" ] && [ "$(/bin/cat "$WAA_WLAN_SYS/carrier")" = 0 ]; then
        printf '%s\n' "$1" > "$FIXTURE/carrier-wait"
        while [ "$(/bin/cat "$WAA_WLAN_SYS/carrier")" = 0 ]; do /bin/sleep 0.02; done
    fi
    "$FIXTURE/bin/clock-sleep" "$@"
}"""
    wait_source = startup.read_text()
    assert wait_source.count(plain_sleep) == 1, "the probe copy's sleep dispatch changed"
    startup.write_text(wait_source.replace(plain_sleep, edge_sleep))
    marker_wait = d / "marker-wait"
    carrier_wait = d / "carrier-wait"
    marker = Path(env["WAA_BLM_BOOT"])
    marker.unlink()
    (d / "sys/carrier").write_text("0\n")
    (d / "carrier-gated").touch()
    bind_hold = d / "hold-dhcp-bind"
    bind_hold.touch()
    # q20f B5/B6 observed link ready before userspace had proved readiness.
    # Drive separate carrier and ENABLED edges instead of running a wall-time race.
    (d / "enable-on-second-status").touch()
    if "retry" in argv:
        (d / "miss-first-facts").touch()
    with subprocess.Popen([startup, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, start_new_session=True) as worker:
        try:
            with attempt.watch() as watch:
                worker.stdin.write(CREDS)
                worker.stdin.close()
                worker.stdin = None  # communicate() below must not touch the closed stdin
                wait_worker(worker, lambda: (marker_wait.exists() and marker_wait.stat().st_size)
                            or (d / "address").exists(), "marker wait or radio mutation", STALL_WATCHDOG)
                assert all((d / "ap" / name).exists() for name in ("hostapd.conf", "dhcp.conf", "leases")), (
                    "private AP files were not prepared before the stock marker"
                )
                assert all((d / "ap" / (c + ".start")).is_fifo() and not (d / "ap" / (c + ".child")).exists()
                           for c in ("hostapd", "dhcp")), "expected private start pipes without radio children"
                before = (d / "calls").read_text() if (d / "calls").exists() else ""
                assert not before and not tried.exists(), f"networking before stock marker: {before}"
                interval = marker_wait.read_text().strip()
                marker.touch()
                wait_worker(worker, lambda: carrier_wait.exists() and carrier_wait.stat().st_size,
                            "carrier wait", STALL_WATCHDOG)
                before = (d / "calls").read_text()
                assert "hostapd_cli " not in before, "worker queried STATUS before carrier"
                assert (d / "net/udp").stat().st_size == 0, "DHCP bound before the fixture released it"
                bind_hold.unlink()
                wait_worker(worker, lambda: (d / "net/udp").stat().st_size, "DHCP bind", STALL_WATCHDOG)
                (d / "sys/carrier").write_text("1\n")
                wait_worker(worker, (d / "ap/ready").exists, "AP ready", STALL_WATCHDOG)
                proof = (d / "ap/ready").read_text().splitlines()
                assert (d / "initial-disabled").exists(), "fixture did not drive a disabled STATUS"
                if "retry" in argv:
                    assert (d / "first-facts-missed").exists(), "fixture did not deny the first facts pass"
                else:
                    assert carrier_wait.read_text().strip() == "1", "carrier wait used subsecond sleep"
                    assert len(proof) == 2 and re.fullmatch(
                        r"v2 [0-9]+\.[0-9]{2} 192\.168\.53\.1 02:10:20:30:40:50 2437 up(?: [0-9]+){4}", proof[1]
                    ), "worker did not publish its proven facts"
                conf = (d / "ap/hostapd.conf").read_text().splitlines()
                assert "channel=6" in conf and "wmm_ac_be_txop_limit=94" in conf, conf
                assert not tried.exists()
        finally:
            bind_hold.unlink(missing_ok=True)
            marker.touch(exist_ok=True)
            (d / "sys/carrier").write_text("1\n")
            down = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=STALL_SECONDS)
        # A hung worker must not block the run here: bound the collection,
        # kill and reap, and end with the named failure below.
        try:
            rows = worker.communicate(timeout=STALL_SECONDS)[1] or ""
        except subprocess.TimeoutExpired:
            # The stuck foreground child holds the pipe: a bare kill of the
            # shell leaves it, and an unbounded communicate waits forever.
            # Kill the whole process group, close and reap bounded, then end
            # with the named failure below.
            os.killpg(os.getpgid(worker.pid), signal.SIGKILL)
            try:
                worker.communicate(timeout=STALL_SECONDS)
            except subprocess.TimeoutExpired:
                pass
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
    assert not ran and not diagnostics, (ran, diagnostics)

    restore = re.search(r" marker_up=([0-9.]+) restore_up=([0-9.]+) owner_up=([0-9.]+) marker_polls=\d+ owner_rounds=1 ", rows)
    ready = re.search(r"ready at uptime ([0-9.]+), .* hostapd_up=([0-9.]+) carrier_up=([0-9.]+)"
                      r" enabled_up=([0-9.]+) facts_up=([0-9.]+) (?:.* )?facts_rounds=(\d+)\n", rows)
    assert restore and ready, "AP startup timestamps are missing"
    published, spawned, carrier, enabled, proven = map(float, ready.groups()[:5])
    seen, restored, owned = map(float, restore.groups())
    assert seen <= restored <= owned <= float(start[1]) <= spawned <= carrier <= enabled <= proven <= published
    want = 2 if "retry" in argv else 1
    assert proof[1].split()[1] == ready[5], "ready journal timestamp differs from the completed proof"
    assert int(ready[6]) == want, f"expected {want} full facts rounds, got {ready[6]}"
    gaps = {"restore-to-start": round(1000 * (float(start[1]) - restored)),
            "fork-to-ENABLED": round(1000 * (enabled - spawned)),
            "ENABLED-to-ready": round(1000 * (published - enabled))}
    short = {gap: ms for gap, ms in gaps.items() if ms < 390}  # /proc/uptime has 10 ms resolution.
    assert pre_ms >= gaps["restore-to-start"], (pre_ms, gaps)
    assert not short, f"startup timing lost a 400 ms delay: {short}"
    assert all(len(line.removeprefix("waa-ap: ")) < 248 for line in rows.splitlines()), rows
    print(f"PASS ordered stock marker, ownership, radio, carrier, ENABLED and proof with {want} facts rounds;"
          f" pre_ms={pre_ms}, gaps_ms={gaps}")

    # WIFI_GetMode 0,1 is the stock station-mode reply (ap.sh mode_query).
    # Also cover a stock daemon taking over in the mark flush while BLM still
    # reports idle (the late pidof case from the former scan.py).
    (d / "stop-on-status").touch()  # Cleanly end a start that missed the refusal.
    for marker, value, why in (
        ("blm-script", "0 0\n0 1\n", "NMS is using wlan0"),
        ("other-daemon-at-mark", "", "an AP, station or DHCP daemon already owns networking"),
        ("other-daemon", "waa-dhcp", "an AP, station or DHCP daemon already owns networking"),
        ("other-daemon-at-mark", "waa-dhcp", "an AP, station or DHCP daemon already owns networking"),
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
        assert not tried.exists(), busy.stderr
        if marker != "other-daemon":
            assert "try=cleared reason=exit rc=1" in busy.stderr, busy.stderr
        (d / marker).unlink()
        (d / "other-daemon").unlink(missing_ok=True)
        print(f"PASS ownership check {marker} {value.strip()!r} refused before changing networking")

    assert interval == "1", f"stock marker wait used sleep {interval}"
    address_fields = sorted(set(re.findall(r"\b(bssid|ip)=", ready[0])))
    assert not address_fields, f"ready log row contains address fields: {address_fields}"
    print("PASS ready log row has no address fields")


def measure(attempt):
    with tempfile.TemporaryDirectory(prefix="waa-ap-startup-") as tmp:
        check_startup(Path(tmp), attempt)


physical_attempts(measure)
