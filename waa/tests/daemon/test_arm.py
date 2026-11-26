"""Runs arm_fixture.c (the radio challenger's controller, waa/daemon/arm.c) in a private temporary directory, then
reads every row it wrote: each radio_arm, radio_arm_retired, radio_arm_invalid and radio_trial row has exactly the
documented fields (daemon/README.md "Radio challenger"), fits the writer's 383-byte line, and names no address,
network or credential. Usage: test_arm.py <arm_fixture executable>"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

STAT = r"\d+/\d+/\d+/\d+/\d+"
ROWS = {
    "radio_arm": re.compile(r"radio_arm arm=(old|n[1-4]|none) pos=[0-4] side=(old|chal|none) "
                            r"reason=(trial|decided|old-for-good|no-record) fw=(stock|psi|tim|unknown) ch=(1|6) "
                            r"want=(stock|psi|tim|n/a)$"),
    "radio_arm_retired": re.compile(r"radio_arm_retired arm=n[1-4] why=(lost|unavailable|unfinished|start-[a-z-]+|"
                                    r"ap-lost|no-media|no-play|end|stall|gaps) pos=[1-4]( end=[a-z-]+| ms=\d+| rate=\d+ "
                                    r"median=(\d+|-))? restart=(yes|no) want=(stock|psi|tim|n/a)( write=failed)?$"),
    "radio_arm_invalid": re.compile(r"radio_arm_invalid saved=fresh$"),
    "radio_trial": re.compile(rf"radio_trial (pos=[0-4] chal=(n[1-4]|-) side=(old|chal|none) fw=(stock|psi|tim|unknown) "
                              rf"want=(stock|psi|tim|n/a) dropped=(-|(n[1-4]:[a-z-]+,?)+) decided=(-|old|n[1-4])"
                              rf"|old={STAT} chal={STAT} median_old=(\d+|-)/\d+)$"),
}
PRIVATE = re.compile(r"[0-9a-fA-F]{2}(:[0-9a-fA-F]{2}){5}|\d+\.\d+\.\d+\.\d+|ssid|passphrase|wpa_|lat=|lon=", re.I)

with tempfile.TemporaryDirectory(prefix="waa-arm-") as name:
    root = Path(name)
    for d in ("state", "radio"):
        (root / d).mkdir(mode=0o700)
    (root / "blm").touch()
    (root / "wifi-ready").touch()
    env = dict(os.environ, WAA_WIFI_READY=str(root / "wifi-ready"), WAA_BLM_BOOT=str(root / "blm"), WAA_STATE=str(root / "state"), WAA_RADIO_DIR=str(root / "radio"),
               WAA_RADIO_PICK=str(root / "cmutune-radio"))
    r = subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True, timeout=600)
    print(r.stdout + r.stderr, end="")
    ok = r.returncode == 0 and "ARM PASS" in r.stdout
    seen = {k: 0 for k in ROWS}
    for line in (root / "state/daemon.log").read_text().splitlines():
        assert len(line) + 1 <= 383, line
        body = line.split(" ", 1)[1] if " " in line else line
        kind = body.split(" ", 1)[0]
        if kind in ROWS:
            assert ROWS[kind].match(body), body
            seen[kind] += 1
        assert not PRIVATE.search(body), body
    assert all(seen.values()), seen
    for f in ("state/radio-arm", "state/radio-arm-retired", "radio/want"):
        if (root / f).exists():
            assert not PRIVATE.search((root / f).read_text()), f
            assert oct((root / f).stat().st_mode & 0o777) == "0o600", f
    if not sys.argv[1].endswith("_n3") and ok:
        seeds = sys.argv[2] if len(sys.argv) > 2 else "256"
        first = sys.argv[3] if len(sys.argv) > 3 else "0"
        model = subprocess.run([sys.argv[1], "--model", seeds, first], env=env,
                               capture_output=True, text=True, timeout=600)
        print(model.stdout + model.stderr, end="")
        ok = model.returncode == 0 and "MODEL PASS" in model.stdout
    print("ok rows: " + ", ".join(f"{k} {v}" for k, v in seen.items()) + "; every field as documented, none private")
sys.exit(0 if ok else 1)
