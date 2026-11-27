"""Runs arm_fixture.c (the radio challenger's controller, waa/daemon/arm.c) in a private temporary directory, then
reads every row it wrote: each radio_arm, radio_arm_retired, radio_arm_invalid and radio_trial row has exactly the
documented fields (daemon/README.md "Radio challenger"), fits the writer's 383-byte line, and names no address,
network or credential. Usage: test_arm.py <arm_fixture executable>"""
import os
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile

STAT = r"\d+/\d+/\d+/\d+/\d+"
ROWS = {
    "radio_verdict": re.compile(rf"radio_verdict arm=n[1-4] result=(pass|loss|inconclusive) next=(n[1-4]|old|-) "
                                 rf"old={STAT} chal={STAT} ident=(chip|claim|ap) claim={STAT},{STAT}( why=(minutes|tail|identity))? legs=[oOcCxX-]{{1,8}} final=[01]$"),
    "radio_arm": re.compile(r"radio_arm arm=(old|n[1-4]|none) pos=[0-4] side=(old|chal|none) "
                            r"reason=(trial|decided|old-for-good|no-record) fw=(stock|psi|tim|unknown) ch=(1|6) "
                            r"want=(stock|psi|tim|n/a) ident=(claim|chip|pending|refuted)( decided=n[1-4] score=closed)?$"),
    "radio_arm_retired": re.compile(r"radio_arm_retired arm=n[1-4] why=(limit|lost|unavailable|unfinished|start-[a-z-]+|"
                                    r"ap-lost|no-media|no-play|end|stall|gaps) pos=[1-4]( end=[a-z-]+| ms=\d+| rate=\d+ "
                                    r"median=(\d+|-))? restart=(yes|no) want=(stock|psi|tim|n/a)( write=(failed|pending))? "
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

def loses(a, b):
    return (any(10 * b[k] * a[0] > 12 * a[k] * b[0] + 20 * a[0] for k in (1, 2))
            or b[3] >= 2000 and b[3] > a[3])


def hidden_gaps(duration, cap, mode, rng):
    """Place closed gaps on two media players. A compressed run represents
    equally spaced arrivals, so even the every-millisecond sweep stays cheap."""
    if cap is None:  # two unrestricted players, independent of the minute samples
        cap = [duration, 2 * (duration // 200), 2 * (duration // 1000)]
    counts = [0, 0]
    for lane in range(2):
        pattern = (mode + lane) % 4
        if pattern == 0:  # an entirely quiet lane
            continue
        long = min(duration // 1000, cap[2] - counts[1], cap[1] - counts[0])
        if pattern != 1:
            long = rng.randint(0, long)
        short = min((duration - long * 1000) // 200, cap[1] - counts[0] - long)
        if pattern == 3:
            short = rng.randint(0, short)
        width = 1000 * long + 200 * short
        # After the cut, before ignition-off, or straddling ignition-off.
        at = (0, duration - width, duration - width + 100)[pattern - 1]
        runs = [(1000, long), (200, short)]
        if mode % 2:
            runs.reverse()
        for step, n in runs:
            closed = min(n, max(0, (duration - at) // step))
            counts[0] += closed
            counts[1] += closed if step == 1000 else 0
            at += n * step
    return counts


def check_series(line, legs, rng):
    header, row = line.split(" radio_verdict ", 1)
    _, seed, protocol, number, side, claim, cut, peak, *minutes = header.split()
    protocol, number, side, claim, cut, peak = map(int, (protocol, number, side, claim, cut, peak))
    assert number == len(legs) and side == 1 - number % 2, (seed, number, side, row)
    gaps = [[int(x) for x in item.split("/")] for item in minutes]
    observed = [60000 * len(gaps), sum(x[0] for x in gaps), sum(x[1] for x in gaps), peak]
    extra = [65000 * cut, *((65 * max(x[k] for x in gaps) + 59) // 60 * cut for k in (0, 1))]
    duration = rng.randint(0, extra[0])
    short, long = hidden_gaps(duration, extra, rng.randrange(4), rng)
    completed = [observed[0]+duration, observed[1]+short, observed[2]+long, peak]
    legs.append((side, claim, cut, observed, extra, completed))
    verified = all(any(s == i and not c for s, c, *_ in legs) for i in (0, 1))
    def summed(group):
        return [sum(x[k] for x in group) for k in range(3)] + [max((x[3] for x in group), default=0)]
    pair, evidence, claims, complete = [], [], [], []
    for i in (0, 1):
        samples = [x for x in legs if x[0] == i and (not verified or not x[1])]
        claimed = [x[3] for x in legs if x[0] == i and x[1]]
        a = summed([x[3] for x in samples])
        claim_tuple = [len(claimed), *summed(claimed)]
        claims.append("/".join(map(str, claim_tuple)))
        evidence.append("/".join(map(str, [len(samples), *a])))
        dp, dg, dh = [sum(x[4][k] for x in samples) for k in range(3)]
        # A hidden stall cannot supply a witness. A cut OLD could, however,
        # match the challenger's witnessed stall during any one of its tails.
        ceiling = a[3] + (65000 if i == 0 and dp else 0)
        pair.append(([a[0]+dp, *a[1:]], [a[0], a[1]+dg, a[2]+dh, ceiling]))
        complete.append(summed([x[5] for x in samples]))
    why = None
    if not verified and any(x[1] for x in legs):
        why = "identity"
    elif not number:
        why = "minutes"
    elif loses(pair[0][0], pair[1][1]) != loses(pair[0][1], pair[1][0]):
        why = "tail"
    loss = loses(pair[0][1], pair[1][0])
    result = "inconclusive" if why else "loss" if loss else "pass"
    dest = ("n2" if number == 7 else "-") if why else "n2" if loss else "n1"
    ident = "claim" if not verified and any(x[1] for x in legs) else "chip"
    history = "".join(("oOcC"[s*2+cut]) for s, _, cut, *_ in legs)
    expected = (f"arm=n1 result={result} next={dest} old={evidence[0]} chal={evidence[1]} "
                f"ident={ident} claim={','.join(claims)}" + (f" why={why}" if why else "") +
                f" legs={history} final=0")
    assert row == expected, (seed, number, expected, row)
    if result != "inconclusive":
        assert loses(*complete) == loss, (seed, number, complete, row)
    if protocol:
        # These independent requirements catch a pair of oracles which
        # agree on an unusable decision (e.g. every cut means "tail").
        assert cut and not claim and observed[0] >= 600000
        expected_legs = 8 if protocol == 3 else 2
        assert (dest != "-") == (len(legs) == expected_legs), (seed, protocol, row)
        if len(legs) >= 2:
            expected_result = {1: "pass", 2: "loss", 3: "inconclusive"}[protocol]
            assert result == expected_result, (seed, protocol, row)
            if protocol in (1, 2):
                chal, old = legs[0][3], legs[1][3]
                a, b = (chal, old) if protocol == 1 else (old, chal)
                assert all(5*a[k]*b[0] <= 2*b[k]*a[0] for k in (1, 2)), (a, b)
    return dest != "-"


with tempfile.TemporaryDirectory(prefix="waa-arm-") as name:
    root = Path(name)
    for d in ("state", "radio"):
        (root / d).mkdir(mode=0o700)
    (root / "blm").touch()
    (root / "wifi-ready").touch()
    env = dict(os.environ, WAA_WIFI_READY=str(root / "wifi-ready"), WAA_BLM_BOOT=str(root / "blm"), WAA_STATE=str(root / "state"), WAA_RADIO_DIR=str(root / "radio"),
               WAA_RADIO_PICK=str(root / "cmutune-radio"))
    env["WAA_WIDE_EXPORT"] = str(root / "wide.arm")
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
    if not sys.argv[1].endswith("_n3"):
        assert "A missing word leaves the cached-image witness in use." not in README, (
            "obsolete unconditional missing-word rule contradicts the bounded identity decision")
        examples = re.findall(r"^radio_verdict .+$", README, re.M)
        assert {row.split()[2] for row in examples} == {"result=pass", "result=loss", "result=inconclusive"}, examples
        assert all(any(f"why={reason} " in row for row in examples) for reason in ("tail", "identity")), examples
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
        rates = {}
        oracle = random.Random(1657)
        lengths = set()
        exhaustive = set()
        counts = {}
        series = {}
        series_checked = [0] * 4
        series_legs = outside = reversed_outside = hidden_vetoes = 0
        for line in model.stdout.splitlines():
            if line.startswith("LEG "):
                _, seed, protocol = line.split(maxsplit=3)[:3]
                series_legs += 1
                if check_series(line, series.setdefault(seed, []), oracle):
                    series_checked[int(protocol)] += 1
                    del series[seed]
                continue
            if line.startswith("INPUT "):
                _, seed, side, play, short, long = line.split()
                rate = rates.setdefault((seed, int(side)), [0, 0])
                for k, count in enumerate((short, long)):
                    rate[k] = max(rate[k], (60000 * int(count) + int(play) - 1) // int(play))
                continue
            if line.startswith("DEC "):
                _, seed, decided, candidate = line.split()
                decisions[seed] = (int(decided), int(candidate))
                continue
            if not line.startswith("TRIP "):
                print(line)
                continue
            _, seed, claim, cuts, old, chal, row = line.split(" ", 6)
            assert ROWS["radio_verdict"].fullmatch(row), (seed, row)
            stats = [[int(x) for x in side.split("/")] for side in (old, chal)]
            observed = [s.copy() for s in stats]
            subset = [f"1/{side}" if stats[i][0] and int(claim) & (1 << i) else "0/0/0/0/0"
                      for i, side in enumerate((old, chal))]
            upper = []
            for i, s in enumerate(stats):
                cut = (int(cuts) >> i) & 1
                rate = rates.get((seed, i), [0, 0])
                upper.append([65000 * cut, *((r * 65 + 59) // 60 * cut for r in (min(rate[0], 600), min(rate[1], 120)))])
            def extreme(i, favour_challenger):
                p, g, h, m = stats[i]
                dp, dg, dh = upper[i]
                if i == int(favour_challenger):
                    return [p + dp, g, h, m]
                return [p, g + dg, h + dh, m + (dp if i == 0 else 0)]
            low, high = [loses(extreme(0, favour), extreme(1, favour)) for favour in (True, False)]
            why = None
            if any(x != "0/0/0/0/0" for x in subset):
                why = "identity"
            elif min(s[0] for s in stats) < 600000:
                why = "minutes"
            elif low != high:
                why = "tail"
            result = "inconclusive next=-" if why else "loss next=n2" if low else "pass next=n1"
            ident = "claim" if int(claim) and any(x != "0/0/0/0/0" for x in subset) else "chip"
            assert f"result={result} old={int(bool(stats[0][0]))}/{old} chal=1/{chal} ident={ident}" in row, (seed, row)
            assert f" claim={','.join(subset)}" + (f" why={why}" if why else "") + " legs=" in row, (seed, row)
            if seed in decisions:
                assert decisions.pop(seed) == ((-1, 0) if why else (-1, 1) if low else (0, 0)), (seed, row)
                assert row.endswith(f" final={int(not why)}"), (seed, row)
                trips += 1
                counts[why or result.split()[0]] = counts.get(why or result.split()[0], 0) + 1
                # Exercise every millisecond, with silence, bursts at either end,
                # and a previously unseen TCP stall. The two legs vary independently.
                pattern = (result.split()[0], int(cuts))
                sweep = bool(int(cuts) and not why and pattern not in exhaustive)
                trials = range(65001) if sweep else range(48)
                if sweep:
                    exhaustive.add(pattern)
                for j in trials:
                    complete = []
                    peaks = []
                    inside = True
                    for i, base in enumerate(observed):
                        duration = (j if i == 0 else 65000-j) if sweep else oracle.randrange(65001)
                        if not upper[i][0]:
                            duration = 0
                        else:
                            lengths.add(duration)
                        # Both silent time and a burst packed at the beginning
                        # or end are legal. Count using two media-player lanes.
                        cap = upper[i] if j % 2 else None
                        g, h = hidden_gaps(duration, cap, j+i, oracle)
                        inside &= g <= upper[i][1] and h <= upper[i][2]
                        # A new stall in the tail or a stall spanning the cut.
                        unseen = (0, duration, oracle.randint(0, duration))[(j+i) % 3]
                        peaks.append(max(base[3], unseen) if j % 2 else base[3] + unseen)
                        complete.append([base[0]+duration, base[1]+g, base[2]+h, base[3]])
                    if not why:
                        # OLD may match a witnessed challenger stall. Only a
                        # measured challenger stall may veto a pass.
                        complete[0][3] = peaks[0]
                        reversal = loses(*complete) != low
                        if inside:
                            assert not reversal, (seed, complete, row)
                            complete[1][3] = peaks[1]
                            if low:
                                assert loses(*complete), (seed, complete, row)
                            else:
                                hidden_vetoes += loses(*complete)
                        else:
                            outside += 1
                            reversed_outside += reversal
            else:
                snapshots += 1
        if model.returncode == 0 and int(seeds) >= 256:
            assert len(lengths) == 65001 and exhaustive, (len(lengths), exhaustive)
            assert reversed_outside and hidden_vetoes, (outside, reversed_outside, hidden_vetoes)
        print(f"Faster-than-measured tails on decisive trips: {outside}, reversed gap/stall comparisons: {reversed_outside}")
        print(f"Within-envelope passes where only an unwitnessed stall would veto: {hidden_vetoes}")
        print(f"Decision outcomes {counts}, sampled cut lengths {len(lengths)}")
        print(model.stderr, end="")
        if model.returncode == 0:
            assert series_checked == [int(seeds)] * 4 and not series, (series_checked, series)
            print(f"Checked {series_legs} accumulated legs; trials mixed/win@2/loss@2/limit@8: {series_checked}")
            assert trips == int(seeds) and snapshots >= trips * 2, (trips, snapshots)
            exporter = Path(__file__).resolve().parents[3] / "aa-dr/packaging/waa_export.sh"
            assert len(list(samples.glob("*.arm"))) == trips
            subprocess.run(["sh", "-ec", """
                . "$1"
                waa_radio_file radio-arm "$3" || exit 1
                for file in "$2"/*.arm; do
                    waa_radio_file radio-arm "$file" && waa_radio_file want "${file%.arm}.want" ||
                        { echo "export rejected seed ${file##*/}" >&2; exit 1; }
                done
            """, "export-check", str(exporter), str(samples), str(root / "wide.arm")], check=True)
            print(f"Exporter accepted checkpoint and request for {trips} sampled saves")
            print(f"Exact verdict and input totals checked for {trips} next-boot and {snapshots} provisional receipts")
        ok = ok and model.returncode == 0 and "MODEL PASS" in model.stdout
    print("ok rows: " + ", ".join(f"{k} {v}" for k, v in seen.items()) + "; every field as documented, none private")
sys.exit(0 if ok else 1)
