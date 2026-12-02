"""Routine AP startup on the real controller with the shared radio fixture."""

import re
import subprocess
import tempfile
from pathlib import Path

from sys import argv

from radio_fixture import radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA startup fixture\nstartup-fixture-secret\n"
DIAGNOSTICS = ("iw reg get", "iw phy", "iw dev wlan0 scan")
STALL_WATCHDOG = 120


with tempfile.TemporaryDirectory(prefix="waa-ap-startup-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    tried = d / "state/ap-tuned-try"
    dd = d / "bin/dd"
    dd.write_text("""#!/bin/sh
echo "dd $*" >> "$FIXTURE/calls"
if [ -f "$FIXTURE/other-daemon-at-mark" ]; then cat "$FIXTURE/other-daemon-at-mark" > "$FIXTURE/other-daemon"; fi
sleep 0.40
exec /bin/dd "$@"
""")
    dd.chmod(0o755)
    # Put 400 ms waits between the reported events: flush the try after
    # restore, wait for STATUS after forking, and set the route before ready.
    (d / "hostapd-status-delay").write_text("0.40")
    (d / "route-change-delay").write_text("0.40")
    # Boot startup records show the managed scan took roughly 2 s. Inject a
    # slow scan inside the old 3 s cap so its absence is measurable.
    (d / "scan-sleep").write_text("2.5")
    carrier_wait = d / "carrier-wait"
    marker_wait = d / "marker-wait"
    marker = Path(env["WAA_BLM_BOOT"])
    marker.unlink()
    sleep = d / "bin/sleep"
    sleep.write_text("""#!/bin/sh
if [ ! -f "$WAA_BLM_BOOT" ]; then
    printf '%s\n' "$1" > "$FIXTURE/marker-wait"
elif [ "$1" = 1 ] && [ -s "$WAA_AP_RUN/hostapd.child" ] &&
     [ ! -e "$FIXTURE/carrier-wait" ] && [ "$(/bin/cat "$WAA_WLAN_SYS/carrier")" = 0 ]; then
    printf '%s\n' "$1" > "$FIXTURE/carrier-wait"
    while [ "$(/bin/cat "$WAA_WLAN_SYS/carrier")" = 0 ]; do /bin/sleep 0.02; done
fi
exec /bin/sleep "$@"
""")
    sleep.chmod(0o755)
    (d / "sys/carrier").write_text("0\n")
    (d / "carrier-gated").touch()
    bind_hold = d / "hold-dhcp-bind"
    bind_hold.touch()
    # q20f B5/B6 observed link ready before userspace had proved readiness.
    # Drive separate carrier and ENABLED edges instead of running a wall-time race.
    (d / "enable-on-second-status").touch()
    if "retry" in argv:
        (d / "miss-first-facts").touch()
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as worker:
        try:
            worker.stdin.write(CREDS)
            worker.stdin.close()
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
    assert all(len(line.removeprefix("waa-ap: ")) < 248 for line in rows.splitlines()), rows
    print(f"PASS ordered stock marker, ownership, radio, carrier, ENABLED and proof with {want} facts rounds")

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
                              capture_output=True, text=True, timeout=30)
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
