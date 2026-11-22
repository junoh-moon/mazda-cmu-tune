"""Exercise the normal entry point without privileges, radio, system bus or packet filter."""

from radio_fixture import radio_fixture, wait_worker
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parents[1]
AP = HERE / "ap.sh"
with tempfile.TemporaryDirectory(prefix="waa-ap-") as t:
    d = Path(t)
    env = radio_fixture(d)
    creds = "AA test\n12345678\n"

    def call(*args, ok=True, data=None):
        r = subprocess.run(
            [AP, *args], input=data, text=True, env=env, capture_output=True, timeout=25
        )
        assert (r.returncode == 0) == ok, (args, r.stdout, r.stderr)
        return r.stdout

    call("down")
    # An early background job must accept cancellation before the BLM appears.
    bootmark = d / "var/blmnms_bootjdg"
    bootmark.unlink()
    pending = subprocess.Popen(
        [AP, "up", "6", "5288"], env=env, stdin=subprocess.PIPE, text=True
    )
    try:
        pending.stdin.write(creds)
        pending.stdin.close()
        wait_worker(pending, (d / "ap/request").exists, "pending boot request")
        call("down")
        assert pending.wait(5) == 0
    finally:
        if pending.poll() is None:
            pending.terminate()
            pending.wait(5)
    bootmark.touch()
    (d / "mode").write_text("1")
    call("up", "6", "5288", ok=False, data=creds)
    assert not (d / "address").exists() and not (d / "rules").read_text()
    (d / "mode").write_text("0")
    (d / "fail-dhcp").touch()
    call("up", "6", "5288", ok=False, data=creds)
    assert not (d / "address").exists() and not (d / "rules").read_text()
    assert (
        d / "sys/address"
    ).read_text().strip() == "02:10:20:30:40:50", "original station MAC not restored"
    (d / "fail-dhcp").unlink()
    (d / "no-beacon").touch()
    call_offset = (d / "calls").stat().st_size
    p = subprocess.Popen(
        [AP, "up", "6", "5288"], env=env, text=True, stdin=subprocess.PIPE
    )
    try:
        p.stdin.write(creds)
        p.stdin.close()
        # Firmware reload can exceed the old eight-second window.
        wait_worker(p, lambda: (d / "calls").read_text()[call_offset:].count("\nhostapd_cli ") >= 10,
                    "ten unsuccessful beacon polls", timeout=55)
        (d / "no-beacon").unlink()
        wait_worker(p, (d / "ap/ready").exists, "AP ready journal")
        r = subprocess.run([AP, "status"], env=env, capture_output=True, text=True, timeout=25)
        assert (
            r.returncode == 0
            and "bssid=02:10:20:30:40:50" in r.stdout
            and "dhcp=up" in r.stdout
        ), r.stdout
        call("up", "6", "5288", data=creds)
        call("up", "11", "5288", ok=False, data=creds)
        (d / "nms-timeout").touch()
        wait_worker(p, lambda: not (d / "nms-timeout").exists(), "first NMS query failure")
        after_failure = (d / "calls").stat().st_size
        wait_worker(p, lambda: "WIFI_GetMode" in (d / "calls").read_text()[after_failure:],
                    "next NMS sample")
        # An OEM restart can come back reporting the same mode under a new owner.
        (d / "block-delete").touch()
        (d / "owner").write_text("1.41")
        p.wait(30)  # Includes the next NMS poll, child shutdown and failed rule cleanup.
        assert not (d / "address").exists(), "address retained on rule deletion failure"
        assert not (
            d / "ap/dhcp.child"
        ).exists(), "DHCP retained on rule deletion failure"
        (d / "block-delete").unlink()
        (d / "no-beacon").touch()
        call("status", ok=False)
        # A restart can select a different gateway. Legacy two-field journals
        # still own the original Mazda subnet's firewall rule.
        (d / "ap/request").write_text("6 5288\n")
        env["WAA_AP_IP"] = "127.0.0.1"
        call("down")
        p.wait(5)
        call("down")
        assert not (d / "rules").read_text() and not (d / "address").exists()
        assert not (d / "ap/hostapd.conf").exists()
    finally:
        if p.poll() is None:
            p.terminate()
            p.wait(10)
print("PASS busy NMS, DHCP failure rollback, live status, repeated up/down and cleanup")

# The happy path from the radio start to ready (car, v1.6.3: 12.1 s; each readiness read of the
# facts costs 1-2 s of spawns there): a child's journal is polled for in tenths of a second, not
# whole seconds, and the facts that ended the wait are not read again at once. A read that finds
# everything ready is the one that checks the two firewall rules (the && chain stops earlier
# otherwise), so the rule checks count those reads; add_rules makes the first two.
with tempfile.TemporaryDirectory(prefix="waa-ap-fast-") as t:
    d = Path(t)
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    (d / "bin/sleep").write_text('#!/bin/sh\necho "sleep $PPID $*" >> "$FIXTURE/calls"\nexec /bin/sleep "$@"\n')
    (d / "bin/sleep").chmod(0o755)
    # The daemon's guard in place of the shell's own checks, so the status cases below do not end the
    # session: it only waits for the stop request.
    (d / "bin/guard").write_text('#!/bin/sh\nwhile [ ! -f "$WAA_AP_RUN/stop" ]; do /bin/sleep 0.05; done\n')
    (d / "bin/guard").chmod(0o755)
    env["WAA_GUARD"] = str(d / "bin/guard")
    p = subprocess.Popen([AP, "up", "6", "5288"], env=env, text=True, stdin=subprocess.PIPE)
    try:
        p.stdin.write("AA test\n12345678\n")
        p.stdin.close()
        wait_worker(p, (d / "ap/ready").exists, "AP ready")
        calls = (d / "calls").read_text().splitlines()
        first_read = next(i for i, c in enumerate(calls) if c.startswith("hostapd_cli ") and c.endswith(" status"))
        waits = [c.split()[2] for c in calls[:first_read] if c.startswith(f"sleep {p.pid} ")]
        assert "1" not in waits, calls[:first_read]
        assert sum(c.startswith("iptables -C ") for c in calls) == 4, calls
        # What a live status accepts: hostapd's BSSID (a unicast address, any case, never all
        # zero), the AP's own /24 on wlan0, and DHCP's identity holding the UDP port 67 socket.
        def ready():
            r = subprocess.run([AP, "status"], env=env, capture_output=True, text=True, timeout=25)
            return r.returncode == 0 and "ready=yes\n" in r.stdout
        assert ready()
        for bssid, ok in (("02:AB:cd:30:40:50", True), ("03:10:20:30:40:50", False), ("00:00:00:00:00:00", False),
                          ("02:10:20:30:40", False), ("02:10:20:30:40:5g", False), ("02:10:20:30:40:50:60", False),
                          ("2:10:20:30:40:50", False)):
            (d / "bssid").write_text(bssid)
            assert ready() is ok, bssid
        (d / "bssid").unlink()
        for cidr in ("192.168.53.1/16", "192.168.53.10/24", "192.168.53.1/24"):
            (d / "address").write_text(cidr)
            assert ready() is (cidr == "192.168.53.1/24"), cidr
        udp = (d / "net/udp").read_text()
        port, inode = udp.split()[1], udp.split()[9]
        for table, ok in ((udp.replace(port, port[:-4] + "0044"), False),
                          (udp.replace(" " + inode, " 1" + inode), False),
                          ("0: 00000000:0044 0 07 0 0 0 0 0 1\n" + udp, True)):
            (d / "net/udp").write_text(table)
            assert ready() is ok, table
        subprocess.run([AP, "down"], env=env, capture_output=True, timeout=30)
        assert p.wait(30) == 0
    finally:
        if p.poll() is None:
            p.terminate()
            p.wait(10)
print("PASS the start polls for its children and reads the ready facts once")
