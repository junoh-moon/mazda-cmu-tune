"""Runs arm_fixture.c (the radio challenger's controller, waa/daemon/arm.c) in a private temporary directory, then
reads every row it wrote: each radio_arm, radio_arm_retired, radio_arm_invalid and radio_trial row has exactly the
documented fields (daemon/README.md "Radio challenger"), fits the writer's 383-byte line, and names no address,
network or credential. Usage: test_arm.py <arm_fixture executable>"""
from collections import Counter
import os
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile

PSI = sys.argv[1].endswith("_psi")
FIRST, SECOND = ("n1", "n2") if PSI else ("n3", "n4")
STAT = r"\d+/\d+/\d+/\d+/\d+"
ROWS = {
    "radio_verdict": re.compile(rf"radio_verdict arm=n[1-4] result=(pass|loss|inconclusive) next=(n[1-4]|old|-) "
                                 rf"old={STAT} chal={STAT} ident=(chip|claim|ap) claim={STAT},{STAT}( why=(minutes|tail|identity|hfp))? legs=[oOcCxX-]{{1,8}} final=[01]$"),
    "radio_arm": re.compile(r"radio_arm arm=(old|n[1-4]|none) pos=[0-4] side=(old|chal|none) "
                            r"reason=(trial|decided|old-for-good|no-record) fw=(stock|psi|tim|unknown) ch=(1|6) "
                            r"want=(stock|psi|tim|n/a) ident=(claim|chip|pending|refuted)( decided=n[1-4] score=closed)?$"),
    "radio_arm_retired": re.compile(r"radio_arm_retired arm=n[1-4] why=(limit|lost|unavailable|unfinished|start-[a-z-]+|"
                                    r"ap-lost|no-media|no-play|end|stall|gaps) pos=[1-4]( end=[a-z-]+| ms=\d+| rate=\d+ "
                                    r"median=(\d+|-))? restart=(yes|no) want=(stock|psi|tim|n/a)( write=(failed|pending))? "
                                    r"ident=(claim|chip|pending|refuted)$"),
    "radio_arm_invalid": re.compile(r"radio_arm_invalid saved=fresh$"),
    "radio_arm_migration": re.compile(r"radio_arm_migration saved=fresh$"),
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


def cut_budget(records, window=5000):
    # Records carry raw milliseconds of play, plus short and long counts.
    def allowance(k, threshold):
        busiest = max(((window * row[k] + row[0] - 1) // row[0] for row in records if row[0]), default=0)
        return min(1 + busiest, 2 * (1 + window // threshold))
    return [65000, allowance(1, 200), allowance(2, 1000)]


def check_owner_trips(output):
    trips = {}
    for line in output.splitlines():
        if not line.startswith("OWNER "):
            continue
        header, row = line.split(" radio_verdict ", 1)
        _, minutes, capture, mirror, leg, *records = header.split()
        key = tuple(map(int, (minutes, capture, mirror)))
        samples = [tuple(map(int, record.split("/"))) for record in records]
        assert len(samples) == int(minutes)
        total = [sum(x) for x in zip(*samples)] + [0]
        trips.setdefault(key, []).append((total, cut_budget(samples)))
        if leg == "0":
            assert "why=minutes" in row and "legs=O " in row, row
            continue
        (old, bo), (chal, bc) = trips[key]
        def extremes(t, b):
            return [t[0]+b[0], *t[1:]], [t[0], t[1]+b[1], t[2]+b[2], 0]
        qc, nc = extremes(chal, bc)
        qo, no = extremes(old, bo)
        expected = bool(int(mirror))
        assert loses(qo, nc) == loses(no, qc) == expected, (key, old, chal, bo, bc)
        assert (f"result=loss next={SECOND} " if expected else f"result=pass next={FIRST} ") in row, (key, row)
        assert "legs=OC final=0" in row
        noisy, quiet = (chal, old) if expected else (old, chal)
        counts = {(12, 0): (144, 2, 36), (30, 0): (360, 5, 60),
                  (45, 0): (540, 8, 90), (30, 1): (314, 6, 68)}
        assert (*noisy[1:3], quiet[1]) == counts[key[:2]] and quiet[2] == 0
        print(f"Owner-rate ignition 2: {key[0]} minutes, capture={key[1]}, {row.split()[1]}")
    assert len(trips) == 8 and all(len(t) == 2 for t in trips.values())


def hidden_gaps(duration, mode, rng):
    """Place closed gaps on two media players. A compressed run represents
    equally spaced arrivals, so even the every-millisecond sweep stays cheap."""
    counts = [0, 0]
    for lane in range(2):
        pattern = (mode + lane) % 4
        if pattern == 0:  # an entirely quiet lane
            continue
        span = duration
        if span and mode % 2:
            # Both players may close a gap already open at the cut.
            counts[0] += 1
            counts[1] += int(pattern != 3)
            span -= 1
        long = span // 1000
        if pattern != 1:
            long = rng.randint(0, long)
        short = (span - long * 1000) // 200
        if pattern == 3:
            short = rng.randint(0, short)
        width = 1000 * long + 200 * short
        # After the cut, before ignition-off, or straddling ignition-off.
        at = (0, span - width, span - width + 100)[pattern - 1]
        runs = [(1000, long), (200, short)]
        if mode % 2:
            runs.reverse()
        for step, n in runs:
            closed = min(n, max(0, (span - at) // step))
            counts[0] += closed
            counts[1] += closed if step == 1000 else 0
            at += n * step
    return counts


def check_series(line, legs, rng):
    header, row = line.split(" radio_verdict ", 1)
    _, seed, protocol, number, side, claim, cut, peak, live, *minutes = header.split()
    protocol, number, side, claim, cut, peak = map(int, (protocol, number, side, claim, cut, peak))
    assert number == len(legs) and side == number % 2, (seed, number, side, row)
    gaps = [[int(x) for x in item.split("/")] for item in minutes]
    observed = [60000 * len(gaps), sum(x[0] for x in gaps), sum(x[1] for x in gaps), peak]
    window = 5000 if int(live) else 65000
    duration = rng.randint(0, 65000 * cut)
    short, long = hidden_gaps(min(window, duration), rng.randrange(4), rng)
    completed = [observed[0]+duration, observed[1]+short, observed[2]+long, peak]
    records = [(60000, *g) for g in gaps]
    legs.append((side, claim, cut, observed, records, completed, window))
    verified = all(any(s == i and not c for s, c, *_ in legs) for i in (0, 1))
    def summed(group):
        return [sum(x[k] for x in group) for k in range(3)] + [max((x[3] for x in group), default=0)]
    pair, evidence, claims, complete = [], [], [], []
    inside = True
    for i in (0, 1):
        samples = [x for x in legs if x[0] == i and (not verified or not x[1])]
        claimed = [x[3] for x in legs if x[0] == i and x[1]]
        a = summed([x[3] for x in samples])
        claim_tuple = [len(claimed), *summed(claimed)]
        claims.append("/".join(map(str, claim_tuple)))
        evidence.append("/".join(map(str, [len(samples), *a])))
        cuts = [x for x in samples if x[2]]
        budgets = [cut_budget(x[4], x[6]) for x in cuts]
        dp, dg, dh = [sum(b[k] for b in budgets) for k in range(3)]
        inside &= all(all(x[5][k]-x[3][k] <= b[k] for k in (1, 2)) for x, b in zip(cuts, budgets))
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
    stalled = pair[1][0][3] >= 2000 and pair[1][0][3] > pair[0][1][3]
    loss = stalled or protocol == 2
    if not why and not loss and loses(pair[0][0], pair[1][1]):
        why = "tail"
    result = "inconclusive" if why else "loss" if loss else "pass"
    dest = (SECOND if number == 7 else "-") if why else SECOND if loss else FIRST
    ident = "claim" if not verified and any(x[1] for x in legs) else "chip"
    history = "".join(("oOcC"[s*2+cut]) for s, _, cut, *_ in legs)
    expected = (f"arm={FIRST} result={result} next={dest} old={evidence[0]} chal={evidence[1]} "
                f"ident={ident} claim={','.join(claims)}" + (f" why={why}" if why else "") +
                f" legs={history} final=0")
    assert row == expected, (seed, number, expected, row)
    if result == "pass" and inside:
        assert not loses(*complete), (seed, number, complete, row)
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
                old, chal = legs[0][3], legs[1][3]
                a, b = (chal, old) if protocol == 1 else (old, chal)
                assert all(5*a[k]*b[0] <= 2*b[k]*a[0] for k in (1, 2)), (a, b)
    return dest != "-"


def check_paired_tail(cut_row, complete_row, peak, seed):
    """Check every decisive pair inside the estimate and report bursts outside it."""
    def stats(row, side):
        return list(map(int, re.search(rf" {side}=({STAT})", row).group(1).split("/")))[1:]
    full = [stats(complete_row, side) for side in ("old", "chal")]
    link_loss = int(seed) % 4 == 2
    stall_loss = full[1][3] >= 2000 and full[1][3] > full[0][3]
    expected = "loss" if link_loss or stall_loss else "inconclusive" if loses(*full) else "pass"
    assert f"result={expected} " in complete_row, complete_row
    assert stats(cut_row, "chal")[3] == peak, (cut_row, peak)
    # Infer the unseen closures from the two actual receipts. The seed
    # selects the fixture's minute rates. A packed burst can exceed these
    # even when the last write was at most five seconds old.
    profile = int(seed) % 4
    rates = {1: (25, 10), 2: (10, 25)}.get(profile, (12, 8))
    inside = True
    for i, side in enumerate(("old", "chal")):
        rate = rates[i]
        minutes = 12 if profile in (1, 2) else 45
        saved = stats(cut_row, side)
        h = rate//5 if minutes == 12 else 1
        open_counts = (saved[1] - rate*minutes, saved[2] - (h*minutes if minutes == 12 else 1))
        budget = cut_budget([(60000, rate, h), (60000, *open_counts)])
        inside &= all(full[i][k] - saved[k] <= budget[k] for k in (1, 2))
    reversal = "result=inconclusive " not in cut_row and f"result={expected} " not in cut_row
    if inside:
        assert not reversal, (cut_row, complete_row)
    return inside, reversal


EXPORTER = Path(__file__).resolve().parents[3] / "aa-dr/packaging/waa_export.sh"


def check_cut_exports(path):
    record = path.read_bytes()
    header, receipts = record.split(b"\n", 1)

    def accepted(data):
        path.write_bytes(data)
        return subprocess.run(["sh", "-c", '. "$1"; waa_radio_file radio-arm "$2"',
                               "export-check", EXPORTER, path]).returncode == 0

    assert accepted(record), "exporter refused intact winner"
    assert not accepted(header + b"\n"), "exporter accepted winner cut after first newline"
    assert not accepted(record.replace(b"final=1", b"final=0", 1)), "exporter accepted provisional receipt"
    wrong_arm = receipts.replace(b"arm=" + FIRST.encode(), b"arm=n4", 1)
    assert not accepted(header + b"\n" + wrong_arm), "exporter accepted another arm's receipt"
    for cut in range(len(record)):
        assert not accepted(record[:cut]), f"exporter accepted winner cut at byte {cut}/{len(record)}"
    print(f"Exporter refused all {len(record)} byte cuts of the {path.stem} winner")


with tempfile.TemporaryDirectory(prefix="waa-arm-") as name:
    root = Path(name)
    for d in ("state", "radio", "aac"):
        (root / d).mkdir(mode=0o700)
    (root / "blm").touch()
    (root / "wifi-ready").touch()
    env = dict(os.environ, WAA_WIFI_READY=str(root / "wifi-ready"), WAA_BLM_BOOT=str(root / "blm"), WAA_STATE=str(root / "state"), WAA_RADIO_DIR=str(root / "radio"),
               WAA_RADIO_PICK=str(root / "cmutune-radio"))
    env["WAA_AAC_DIR"] = str(root / "aac")
    env["WAA_GUARD_EXPORT"] = str(root / "winner.arm")
    env["WAA_WIDE_EXPORT"] = str(root / "wide.arm")
    cuts = root / "cuts"
    cuts.mkdir()
    env["WAA_CUT_EXPORT"] = str(cuts)
    r = subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True, timeout=600)
    print("\n".join(line for line in r.stdout.splitlines() if not line.startswith("OWNER ")))
    print(r.stderr, end="")
    for winner in (("n1", "n3") if PSI else ("n3",)):
        check_cut_exports(cuts / f"{winner}.arm")
    ok = r.returncode == 0 and "ARM PASS" in r.stdout
    seen = {k: 0 for k in ROWS}
    longest = 0
    for line in (root / "state/daemon.log").read_bytes().splitlines():
        longest = max(longest, len(line) + 1)
        assert len(line) + 1 <= 383, line
        line = line.decode()
        body = line.split(" ", 1)[1] if " " in line else line
        kind = body.split(" ", 1)[0]
        if kind in ROWS:
            assert ROWS[kind].match(body), body
            seen[kind] += 1
        assert not PRIVATE.search(body), body
    assert all(n or k in ("radio_verdict", "radio_arm_migration")
               for k, n in seen.items()), seen
    for f in ("state/radio-arm", "state/radio-arm-retired", "radio/want"):
        if (root / f).exists():
            assert not PRIVATE.search((root / f).read_text()), f
            assert oct((root / f).stat().st_mode & 0o777) == "0o600", f
    check_owner_trips(r.stdout)
    if PSI:
        assert "A missing word leaves the cached-image witness in use." not in README, (
            "obsolete unconditional missing-word rule contradicts the bounded identity decision")
        examples = re.findall(r"^radio_verdict .+$", README, re.M)
        assert {row.split()[2] for row in examples} == {"result=pass", "result=loss", "result=inconclusive"}, examples
        assert all(any(f"why={reason} " in row for row in examples) for reason in ("tail", "identity")), examples
        for row in examples:
            assert ROWS["radio_verdict"].fullmatch(row) and row in r.stdout, row
    if ok:
        for side in ("old", "chal"):
            subprocess.run([sys.argv[1], "--stop-score", side], env=env, check=True)
        subprocess.run([sys.argv[1], "--call-score"], env=env, check=True)
        seeds = sys.argv[2] if len(sys.argv) > 2 else "256"
        first = sys.argv[3] if len(sys.argv) > 3 else "0"
        samples = root / "saves"
        samples.mkdir()
        env["WAA_MODEL_EXPORT"] = str(samples)
        model = subprocess.run([sys.argv[1], "--model", seeds, first], env=env,
                               capture_output=True, text=True, timeout=600)
        if model.returncode:
            sys.exit(model.stderr or f"controller model exited {model.returncode}")
        trips = snapshots = 0
        decisions = {}
        paired = {}
        pairs = delayed_decisions = 0
        delayed_reversals = Counter()
        timely = Counter()
        records = {}
        oracle = random.Random(1657)
        lengths = set()
        exhaustive = set()
        counts = {}
        series = {}
        series_checked = [0] * 4
        series_legs = outside = reversed_outside = hidden_vetoes = 0
        for line in model.stdout.splitlines():
            if line.startswith("PAIR "):
                _, seed, completed, peak, row = line.split(" ", 4)
                if completed == "0":
                    paired[seed] = row
                elif completed == "1":
                    assert check_paired_tail(paired[seed], row, int(peak), seed) == (True, False), (seed, row)
                    paired[seed] = row
                    pairs += 1
                elif completed == "2":
                    full = paired[seed]
                    if "result=inconclusive" not in row:
                        delayed_decisions += 1
                        if full.split()[2] != row.split()[2]:
                            delayed_reversals[row.split()[2]] += 1
                else:
                    assert completed == "3"
                    timely[check_paired_tail(row, paired.pop(seed), int(peak), seed)] += 1
                continue
            if line.startswith("LEG "):
                _, seed, protocol = line.split(maxsplit=3)[:3]
                series_legs += 1
                if check_series(line, series.setdefault(seed, []), oracle):
                    if int(protocol) == 1:
                        # A later measured stall alone could veto this clear gap win.
                        old, chal = series[seed][0][3], series[seed][1][3]
                        hidden_vetoes += loses(old, [*chal[:3], max(2700, old[3]+1)])
                    series_checked[int(protocol)] += 1
                    del series[seed]
                continue
            if line.startswith("MIN "):
                _, seed, side, ms, n, h = line.split()
                records.setdefault(seed, [[], []])[int(side)].append(tuple(map(int, (ms, n, h))))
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
                upper.append(cut_budget(records[seed][i]) if cut else [0, 0, 0])
            def extreme(i, favour_challenger):
                p, g, h, m = stats[i]
                dp, dg, dh = upper[i]
                if i == int(favour_challenger):
                    return [p + dp, g, h, m]
                return [p, g + dg, h + dh, m + (dp if i == 0 else 0)]
            high = loses(extreme(0, False), extreme(1, False))
            low = stats[1][3] >= 2000 and stats[1][3] > extreme(0, True)[3]
            why = None
            if any(x != "0/0/0/0/0" for x in subset):
                why = "identity"
            elif min(s[0] for s in stats) < 600000:
                why = "minutes"
            elif high and not low:
                why = "tail"
            result = "inconclusive next=-" if why else f"loss next={SECOND}" if low else f"pass next={FIRST}"
            ident = "claim" if int(claim) and any(x != "0/0/0/0/0" for x in subset) else "chip"
            assert f"result={result} old={int(bool(stats[0][0]))}/{old} chal={int(bool(stats[1][0]))}/{chal} ident={ident}" in row, (seed, row)
            assert f" claim={','.join(subset)}" + (f" why={why}" if why else "") + " legs=" in row, (seed, row)
            if seed in decisions:
                assert decisions.pop(seed) == ((-1, 0) if why else (-1, 1) if low else (0, 0)), (seed, row)
                assert row.endswith(f" final={int(not why)}"), (seed, row)
                del records[seed]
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
                        gap_time = duration if j % 2 else min(5000, duration)
                        g, h = hidden_gaps(gap_time, j+i, oracle)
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
            assert outside and hidden_vetoes, (outside, hidden_vetoes)
        print(f"Tails beyond the empirical gap allowance on decisive trips: {outside}, reversed gap/stall comparisons: {reversed_outside}")
        print(f"Within-envelope passes where only an unwitnessed stall would veto: {hidden_vetoes}")
        print(f"Decision outcomes {counts}, sampled cut lengths {len(lengths)}")
        print(model.stderr, end="")
        if model.returncode == 0:
            print(f"Healthy writes within five seconds: 0/{pairs} within-allowance pairs reversed; "
                  f"with unrestricted bursts {timely[True, False]} inside, "
                  f"{timely[False, True]}/{timely[False, True]+timely[False, False]} beyond allowance reversed")
            print(f"40 s without a durable worker write: {sum(delayed_reversals.values())}/{pairs} reversals, "
                  f"false pass={delayed_reversals['result=pass']} false loss={delayed_reversals['result=loss']}, "
                  f"{delayed_decisions} decisive cuts")
            assert pairs == int(seeds) and not paired, (pairs, paired)
            print(f"Checked {pairs} paired 40-second cut and complete trips")
            assert series_checked == [int(seeds)] * 4 and not series, (series_checked, series)
            print(f"Checked {series_legs} accumulated legs; trials mixed/win@2/loss@2/limit@8: {series_checked}")
            assert trips == int(seeds) and snapshots >= trips * 2, (trips, snapshots)
            assert len(list(samples.glob("*.arm"))) == trips
            subprocess.run(["sh", "-ec", """
                . "$1"
                if [ "$5" = yes ]; then waa_radio_file radio-arm "$3" && waa_radio_file radio-arm "$4" || exit 1; fi
                for file in "$2"/*.arm; do
                    waa_radio_file radio-arm "$file" && waa_radio_file want "${file%.arm}.want" ||
                        { echo "export rejected seed ${file##*/}" >&2; exit 1; }
                done
            """, "export-check", str(EXPORTER), str(samples), str(root / "wide.arm"), str(root / "winner.arm"), "yes" if PSI else "no"], check=True)
            if PSI:
                # Twelve 25-minute drives leave twenty minutes after four 70-minute samples.
                tail = re.search(r" tail=([^ ]+)", (root / "winner.arm").read_text())[1].split(",")
                assert tail[0].split("/")[-3:] == ["1", "1200000", "3"], tail
                assert tail[1:] == ["1/2/2", "0/0/0", "1/2/1", "0/0/0"], tail
            print(f"Exporter accepted checkpoint and request for {trips} sampled saves")
            print(f"Exact verdict and input totals checked for {trips} next-boot and {snapshots} provisional receipts")
        ok = ok and model.returncode == 0 and "MODEL PASS" in model.stdout
    print("ok rows: " + ", ".join(f"{k} {v}" for k, v in seen.items()) + f"; longest row {longest}/383 B, every field as documented, none private")
sys.exit(0 if ok else 1)
