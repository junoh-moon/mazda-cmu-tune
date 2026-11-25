"""Runs arm_fixture.c (the U-APSD arm's selection, guard and decision, waa/daemon/arm.c) in a private temporary
directory, then reads every row it wrote: each radio_arm, radio_arm_retired, radio_arm_invalid and radio_trial row
has exactly the documented fields (daemon/README.md "Radio arm"), fits the writer's 383-byte line, and names no
address, network or credential. Usage: test_arm.py <arm_fixture executable>"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROWS = {
    "radio_arm": re.compile(r"radio_arm arm=[ab] seq=\d+ reason=(passive|sequence|decided|insufficient|no-record"
                            r"|retired why=[a-z-]+)$"),
    "radio_arm_retired": re.compile(r"radio_arm_retired why=(unfinished|b-exited|b-not-enabled|ap-lost|no-media|end"
                                    r"|stall|gaps) seq=\d+( end=[a-z-]+| ms=\d+| rate=\d+ median=(\d+|-))?"
                                    r"( write=failed)?$"),
    "radio_arm_invalid": re.compile(r"radio_arm_invalid saved=fresh$"),
    "radio_trial": re.compile(r"radio_trial arm=[ab] seq=\d+ boots_a=\d+ boots_b=\d+ play_ms_a=\d+ play_ms_b=\d+ "
                              r"gaps200_a=\d+ gaps200_b=\d+ gaps1000_a=\d+ gaps1000_b=\d+ stall_max_a=\d+ "
                              r"stall_max_b=\d+ median_a=(\d+|-)/\d+ retired=([a-z-]+|-) decided=(a|b|insufficient|-)$"),
}
PRIVATE = re.compile(r"[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}|\d+\.\d+\.\d+\.\d+|ssid|passphrase|wpa_|lat=|lon=", re.I)

with tempfile.TemporaryDirectory(prefix="waa-arm-") as name:
    state = Path(name) / "state"
    state.mkdir(mode=0o700)
    r = subprocess.run([sys.argv[1]], env=dict(os.environ, WAA_STATE=str(state)), capture_output=True, text=True,
                       timeout=300)
    print(r.stdout + r.stderr, end="")
    ok = r.returncode == 0 and "ARM PASS" in r.stdout
    seen = {k: 0 for k in ROWS}
    for line in (state / "daemon.log").read_text().splitlines():
        assert len(line) + 1 <= 383, line
        body = line.split(" ", 1)[1] if " " in line else line
        kind = body.split(" ", 1)[0]
        if kind in ROWS:
            assert ROWS[kind].match(body), body
            seen[kind] += 1
        assert not PRIVATE.search(body), body
    assert all(seen.values()), seen
    for f in ("ap-arm", "radio-arm-retired"):
        if (state / f).exists():
            assert not PRIVATE.search((state / f).read_text()), f
            assert oct((state / f).stat().st_mode & 0o777) == "0o600", f
    print("ok rows: " + ", ".join(f"{k} {v}" for k, v in seen.items()) + "; every field as documented, none private")
sys.exit(0 if ok else 1)
