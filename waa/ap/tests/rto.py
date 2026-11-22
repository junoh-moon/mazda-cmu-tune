"""The retransmission-timeout floor on the AP subnet's route (fps-20261123, fable REPORT A2).

Once the AP is up and before "ready", ap.sh changes the kernel's connected
route of the AP subnet to carry rto_min 100ms: a lost CMU->phone segment
(a video acknowledgement) then waits about 100 ms for its timer instead of
200 ms and more. A failure is logged and ignored: the AP start's order and
result stay what they were. The teardown has nothing to undo: the route goes
with the address. That the car's own ip accepts the line is checked in
stock.py with the stock iproute2 under qemu.
"""

import re
import subprocess
import tempfile
from pathlib import Path
from radio_fixture import radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA rto\nrto-secret-12\n"
ROUTE = ("ip route change 192.168.53.0/24 dev wlan0 proto kernel scope link "
         "src 192.168.53.1 rto_min 100ms")


def rows_of(text):
    return [line[len("waa-ap: "):] for line in text.splitlines() if line.startswith("waa-ap: ")]


def session(d, env):
    """One "up" to ready, then "down"; returns the worker's rows and the calls of up and of down."""
    calls = d / "calls"
    start = calls.stat().st_size if calls.exists() else 0
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as p:
        p.stdin.write(CREDS)
        p.stdin.close()
        wait_worker(p, (d / "ap/ready").exists, "AP ready", timeout=60)
        status = subprocess.run([ap, "status"], env=env, capture_output=True, text=True, timeout=25)
        assert status.returncode == 0 and "ready=yes" in status.stdout, status
        up = calls.read_text()[start:]
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=30)
        rows = p.stderr.read()
        assert p.wait(30) == 0, rows
    assert r.returncode == 0, (r.stderr, rows)
    assert "session resources released" in rows, rows
    down = calls.read_text()[start + len(up):]
    return rows_of(rows), up.splitlines(), down.splitlines()


def shape(rows):
    """The rows without numbers (uptimes) and without the rto_min row."""
    return [re.sub(r"[0-9.]+", "#", row) for row in rows if not row.startswith("tcp_tune ")]


with tempfile.TemporaryDirectory(prefix="waa-ap-rto-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)

    rows, up, down = session(d, env)
    assert up.count(ROUTE) == 1, up
    assert [c for c in up if c.startswith("ip route")] == [ROUTE], up
    # After the address and the radio, before the ready marker's row.
    assert up.index("ip addr add 192.168.53.1/24 dev wlan0") < up.index(ROUTE), up
    assert max(i for i, c in enumerate(up) if c.startswith("hostapd ")) < up.index(ROUTE), up
    assert "tcp_tune rto_min=ok" in rows, rows
    ready = next(i for i, row in enumerate(rows) if row.startswith("ready at uptime "))
    assert rows.index("tcp_tune rto_min=ok") == ready - 1, rows
    assert rows.count("tcp_tune rto_min=ok") == 1, rows
    # Nothing to undo at "down": the route leaves with the address.
    assert not [c for c in down if c.startswith("ip route")], down
    assert "ip addr del 192.168.53.1/24 dev wlan0" in down, down
    plain = shape(rows)

    # The kernel refuses the change: logged, ignored, the same start otherwise.
    (d / "route-change-fails").touch()
    rows, up, down = session(d, env)
    assert up.count(ROUTE) == 1, up
    assert "tcp_tune rto_min=failed rc=2" in rows, rows
    assert shape(rows) == plain, (rows, plain)
    (d / "route-change-fails").unlink()
print("PASS rto_min on the AP route: after the radio, before ready; a failure is logged and ignored")
