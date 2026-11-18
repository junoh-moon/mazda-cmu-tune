"""Stock-owner refusals, stale-stop admission and crash recovery with the real AP worker."""

import subprocess
import tempfile
import time
from pathlib import Path
from radio_fixture import radio_fixture

ap = Path(__file__).resolve().parents[1] / "ap.sh"
with tempfile.TemporaryDirectory(prefix="waa-ap-safety-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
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

    for marker, value, why in [
        ("other-daemon", "1", "already owns"),
        ("kind", "AP", "managed mode"),
        ("address", "1", "IPv4 address"),
        ("policy", "ACCEPT", "INPUT policy"),
    ]:
        (d / marker).write_text(value)
        r = call("up", "6", "5288")
        assert r.returncode and why in r.stderr, (marker, r.stderr)
        assert not (d / "rules").read_text() and not (d / "ap/hostapd.child").exists()
        (d / marker).unlink()
    (d / "fail-hostapd").touch()
    r = call("up", "6", "5288")
    assert r.returncode and "hostapd exited status=42" in r.stderr, r.stderr
    (d / "fail-hostapd").unlink()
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
            for _ in range(150):
                if (d / "ap/ready").exists() or p.poll() is not None:
                    break
                time.sleep(0.05)
            assert (
                p.poll() is None and (d / "ap/ready").exists()
            ), "stale stop blocked admission"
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
