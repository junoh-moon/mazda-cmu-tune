"""Exercise the normal entry point without privileges, radio, system bus or packet filter."""

from radio_fixture import radio_fixture
from pathlib import Path
import subprocess
import tempfile
import time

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
        for _ in range(30):
            if (d / "ap/request").exists() or pending.poll() is not None:
                break
            time.sleep(0.05)
        assert (
            pending.poll() is None and (d / "ap/request").exists()
        ), "boot job did not wait for stock readiness"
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
    p = subprocess.Popen(
        [AP, "up", "6", "5288"], env=env, text=True, stdin=subprocess.PIPE
    )
    try:
        p.stdin.write(creds)
        p.stdin.close()
        # Firmware reload can exceed the old eight-second window.
        time.sleep(12)
        assert p.poll() is None, "worker abandoned a slow radio"
        (d / "no-beacon").unlink()
        for _ in range(60):
            r = subprocess.run([AP, "status"], env=env, capture_output=True, text=True)
            if r.returncode == 0:
                break
            assert p.poll() is None
            time.sleep(0.1)
        assert (
            r.returncode == 0
            and "bssid=02:10:20:30:40:50" in r.stdout
            and "dhcp=up" in r.stdout
        ), r.stdout
        call("up", "6", "5288", data=creds)
        call("up", "11", "5288", ok=False, data=creds)
        (d / "nms-timeout").touch()
        for _ in range(80):
            if not (d / "nms-timeout").exists():
                break
            time.sleep(0.1)
        time.sleep(0.4)
        assert (
            not (d / "nms-timeout").exists() and p.poll() is None
        ), "one unknown NMS reply tore down AP"
        # An OEM restart can come back reporting the same mode under a new owner.
        (d / "block-delete").touch()
        (d / "owner").write_text("1.41")
        for _ in range(70):
            if p.poll() is not None:
                break
            time.sleep(0.1)
        assert p.poll() is not None, "worker did not yield on BLM restart"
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
