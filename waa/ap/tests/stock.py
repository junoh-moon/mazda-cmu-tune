"""Stock ash executes the controller and the child-journaling shell under QEMU."""
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import time

from radio_fixture import radio_fixture

qemu, stock = sys.argv[1:]
shell = [qemu, "-L", stock, stock + "/bin/busybox", "sh"]
ap = shell + [str(Path(__file__).resolve().parents[1] / "ap.sh")]
creds = "AA #1\n key $with spaces\n"

with tempfile.TemporaryDirectory(prefix="waa-ash-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env.pop("DBUS_SYSTEM_BUS_ADDRESS", None)
    wrapper = d / "bin/sh"
    wrapper.write_text('#!/bin/sh\nexec ' + shlex.join(shell) + ' "$@"\n')
    wrapper.chmod(0o755)
    env["WAA_AP_CHECK_SECONDS"] = "1"

    def call(*args):
        return subprocess.run(ap + list(args), env=env, input=creds, text=True,
                              capture_output=True, timeout=25)

    def up():
        return call("up", "6", "5288")

    with subprocess.Popen(ap + ["up", "6", "5288"], stdin=subprocess.PIPE,
                          env=env, text=True, stderr=subprocess.PIPE) as worker:
        try:
            worker.stdin.write(creds)
            worker.stdin.close()
            deadline = time.monotonic() + 25
            while not (d / "ap/ready").exists():
                assert worker.poll() is None, worker.stderr.read()
                assert time.monotonic() < deadline, "AP readiness deadline"
                time.sleep(0.05)
            r = call("status")
            assert r.returncode == 0 and "ready=yes" in r.stdout and "dhcp=up" in r.stdout, r
            assert (d / "rules").read_text().splitlines() == [
                "INPUT -p udp -i wlan0 --sport 68 --dport 67 -j ACCEPT",
                "INPUT -i wlan0 -s 192.168.53.0/24 -d 192.168.53.1 -p tcp --dport 5288 -m state --state NEW -j ACCEPT",
            ]
            assert "wpa_passphrase= key $with spaces\n" in (d / "ap/hostapd.conf").read_text()
        finally:
            r = call("down")
            assert r.returncode == 0, r
            worker.wait(10)
        assert worker.returncode == 0, worker.stderr.read()
    assert call("status").returncode == 1
    assert not (d / "address").exists() and not (d / "rules").read_text()
    assert (d / "kind").read_text() == "managed"
    assert not list((d / "ap").glob("*.child"))

    guard = d / "bin/guard"
    guard.write_text(
        '#!/bin/sh\n'
        'read -r dhcp born < "$WAA_AP_RUN/dhcp.child" || exit 1\n'
        '[ "$#" = 6 ] && [ "$1" = --ap-guard ] && [ "$2" = "$WAA_AP_RUN" ] && '
        '[ "$3" = :1.22 ] && [ "$4" = 02:10:20:30:40:50 ] && [ "$5" = 2437 ] && '
        '[ "$6" = "$dhcp" ] && kill -0 "$dhcp" && exit 17\nexit 1\n'
    )
    guard.chmod(0o755)
    env["WAA_GUARD"] = str(guard)
    r = up()
    assert r.returncode == 17 and "session resources released" in r.stderr, r
    assert not (d / "address").exists() and not (d / "rules").read_text()
    del env["WAA_GUARD"]
    (d / "result").write_text("-9997")
    r = up()
    assert r.returncode == 1 and r.stderr.count("adapter unavailable") == 1, r
    (d / "var/start_wifi_ready").unlink()
    (d / "var/start_network_ready").unlink()
    # Advance only the shell's one-second sleeps through its bounded boot grace.
    (d / "bin/sleep").symlink_to("/bin/true")
    before = (d / "calls").read_text()
    r = up()
    assert r.returncode == 1 and r.stderr.count("restore still incomplete") == 1, r
    assert before == (d / "calls").read_text()

    (d / "result").write_text("0")
    for marker in ("start_wifi_ready", "start_network_ready"):
        (d / "var" / marker).touch()
    (d / "bin/sleep").unlink()
    env["WAA_PROC"] = tmp
    (d / "meminfo").write_text("MemFree: 153597 kB\nCached: 1 kB\nBuffers: 1 kB\n")
    # A concurrent free-memory change during the stock boot grace is visible
    # at the radio decision. Force a quick exit if the guard is missing.
    (d / "fail-hostapd").touch()
    r = up()
    assert r.returncode and "memory" in r.stderr and "153599" in r.stderr, r
    assert "ip addr add" not in (d / "calls").read_text()[len(before):]
print("PASS stock ash up/status/down, private bus, owned rules, children and no-adapter refusals")
