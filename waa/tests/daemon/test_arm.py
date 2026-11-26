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
    "radio_verdict": re.compile(rf"radio_verdict arm=n[1-4] result=(pass|loss|insufficient) next=(n[1-4]|old|-) "
                                 rf"old={STAT} chal={STAT} ident=(chip|claim) claim={STAT},{STAT} final=[01]$"),
    "radio_arm": re.compile(r"radio_arm arm=(old|n[1-4]|none) pos=[0-4] side=(old|chal|none) "
                            r"reason=(trial|decided|old-for-good|no-record) fw=(stock|psi|tim|unknown) ch=(1|6) "
                            r"want=(stock|psi|tim|n/a) ident=(claim|chip|pending|refuted)$"),
    "radio_arm_retired": re.compile(r"radio_arm_retired arm=n[1-4] why=(lost|unavailable|unfinished|start-[a-z-]+|"
                                    r"ap-lost|no-media|no-play|end|stall|gaps) pos=[1-4]( end=[a-z-]+| ms=\d+| rate=\d+ "
                                    r"median=(\d+|-))? restart=(yes|no) want=(stock|psi|tim|n/a)( write=failed)? "
                                    r"ident=(claim|chip|pending|refuted)$"),
    "radio_arm_invalid": re.compile(r"radio_arm_invalid saved=fresh$"),
    "radio_trial": re.compile(rf"radio_trial (pos=[0-4] chal=(n[1-4]|-) side=(old|chal|none) fw=(stock|psi|tim|unknown) "
                              rf"want=(stock|psi|tim|n/a) dropped=(-|(n[1-4]:[a-z-]+,?)+) decided=(-|old|n[1-4])"
                              rf"|old={STAT} chal={STAT} median_old=(\d+|-)/\d+) ident=(claim|chip|pending|refuted)$"),
}
# The README's parked examples double as decoding fixtures. Keep its
# decision and identity evidence in sync with the rows an upload can carry.
README = (Path(__file__).resolve().parents[2] / "daemon/README.md").read_text()

assert "relative to the gap in seconds" in README, "video gap context lost its seconds reference"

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
    assert all(n or k == "radio_verdict"
               for k, n in seen.items()), seen
    for f in ("state/radio-arm", "state/radio-arm-retired", "radio/want"):
        if (root / f).exists():
            assert not PRIVATE.search((root / f).read_text()), f
            assert oct((root / f).stat().st_mode & 0o777) == "0o600", f
    if not sys.argv[1].endswith("_n3") and ok:
        assert "A missing word leaves the cached-image witness in use." not in README, (
            "obsolete unconditional missing-word rule contradicts the bounded identity decision")
        examples = re.findall(r"^radio_verdict .+$", README, re.M)
        assert {row.split()[2] for row in examples} == {"result=pass", "result=loss"}, examples
        for row in examples:
            assert ROWS["radio_verdict"].fullmatch(row) and row in r.stdout, row
        seeds = sys.argv[2] if len(sys.argv) > 2 else "256"
        first = sys.argv[3] if len(sys.argv) > 3 else "0"
        samples = root / "saves"
        samples.mkdir()
        env["WAA_MODEL_EXPORT"] = str(samples)
        model = subprocess.run([sys.argv[1], "--model", seeds, first], env=env,
                               capture_output=True, text=True, timeout=600)
        trips = snapshots = 0
        decisions = {}
        for line in model.stdout.splitlines():
            if line.startswith("DEC "):
                _, seed, decided, candidate = line.split()
                decisions[seed] = (int(decided), int(candidate))
                continue
            if not line.startswith("TRIP "):
                print(line)
                continue
            _, seed, claim, old, chal, row = line.split(" ", 5)
            assert ROWS["radio_verdict"].fullmatch(row), (seed, row)
            a, b = ([int(x) for x in side.split("/")] for side in (old, chal))
            loss = (any(10 * b[i] * a[0] > 12 * a[i] * b[0] + 20 * a[0] for i in (1, 2))
                    or b[3] >= 2000 and b[3] > a[3])
            verdict = "loss next=n2" if loss else "pass next=n1"
            if min(a[0], b[0]) < 600000:
                verdict = "insufficient next=-"
            assert f"arm=n1 result={verdict} old={int(bool(a[0]))}/{old} chal=1/{chal} " in row, (seed, row)
            subset = [f"1/{side}" if int(side.split("/")[0]) and int(claim) & (1 << i) else "0/0/0/0/0"
                      for i, side in enumerate((old, chal))]
            ident = "claim" if any(x != "0/0/0/0/0" for x in subset) else "chip"
            assert f" ident={ident} claim={','.join(subset)} " in row, (seed, row)
            if row.endswith(" final=1"):
                assert decisions.pop(seed) == ((-1, 1) if loss else (0, 0)), (seed, row)
                trips += 1
            snapshots += row.endswith(" final=0")
        print(model.stderr, end="")
        if model.returncode == 0:
            assert trips == int(seeds) and snapshots >= trips * 2, (trips, snapshots)
            exporter = Path(__file__).resolve().parents[3] / "aa-dr/packaging/waa_export.sh"
            assert len(list(samples.glob("*.arm"))) == trips
            subprocess.run(["sh", "-ec", """
                . "$1"
                for file in "$2"/*.arm; do
                    waa_radio_file radio-arm "$file" && waa_radio_file want "${file%.arm}.want" ||
                        { echo "export rejected seed ${file##*/}" >&2; exit 1; }
                done
            """, "export-check", str(exporter), str(samples)], check=True)
            print(f"Exporter accepted checkpoint and request for {trips} sampled saves")
            print(f"Exact verdict and input totals checked for {trips} final and {snapshots} provisional receipts")
        ok = model.returncode == 0 and "MODEL PASS" in model.stdout
    print("ok rows: " + ", ".join(f"{k} {v}" for k, v in seen.items()) + "; every field as documented, none private")
sys.exit(0 if ok else 1)
