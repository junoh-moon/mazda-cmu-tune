#!/bin/sh
# G11 replay byte identity: replay every private boot with the experimental
# features OFF through the candidate's replay_beta and through the previous
# release's replay_beta (built from that commit in scratch), with one G3 store
# chained across the boots, and compare every output file.
#
#   MX5DR_REPLAY_CHAIN=/private/chain.txt sh tests/gates/g11_replay.sh [WORK]
#
# MX5DR_REPLAY_CHAIN   private list, one boot per line: "<logs dir> <boot id>",
#                      in drive order (the logs dir holds trace.N.jsonl and the
#                      collector journal of the exported vehicle tree). It is
#                      never copied into the repository; outputs stay in WORK.
# G11_BASE_COMMIT      previous release commit (default: the v1.0.0-beta.17
#                      tag, standalone hash 2a154eeb6ce629760c17ea6ec31cdc00929e131a;
#                      see docs/MONOREPO_COMMIT_MAP.txt inside the monorepo)
# G11_COMMON_ARGS      replay flags for both (default: --real-only --g3 on --g3-send on)
# G11_BASE_ARGS        experimental-off flags for the baseline (default: --g3-garage off)
# G11_CAND_ARGS        experimental-off flags for the candidate (default: --g3-garage off)
# G11_CAND_SRC         candidate source tree (default: this checkout)
# G11_MAX_LOAD         wait while the 1-min load is above this (default 4)
# G11_COMPARE_ONLY     1: build and replay nothing, compare the outputs already
#                      in WORK/base and WORK/cand (the failing control of
#                      tests/release_daily.sh changes one byte in between)
# Per boot: report .json, .csv, BETA .jsonl, .g3.jsonl, .sends.jsonl, .payload
# (--payload-out: the 48 bytes of every LOCATION as it was sent; the other
# files do not hold every sent byte; the baseline must know the option:
# every release from v1.5.0, 2026-11-15), .stdout,
# .stderr (a boot without position rows writes only stdout/stderr). The G3
# store thread timing fields (lat_ms, start_ns, end_ns) are normalised in every
# file (as in the beta.17 110/110 comparison); nothing else. In a report .json
# a key that only the candidate has is listed and left out of the comparison
# (reports gain diagnostic fields); every other file is compared whole.
# Each boot must exit 0 with both binaries, or 2 with the "no position rows"
# message: two runs that fail alike do not pass.
# Output: "G11: X/N files identical", the differing names and the report keys
# left out. Exit 0 when nothing differs, 1 otherwise, 77 when the private
# chain is not available.
set -u
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repo=$(CDPATH= cd -- "$here/../.." && pwd)
chain=${MX5DR_REPLAY_CHAIN:-}
if [ -z "$chain" ] || [ ! -s "$chain" ]; then echo 'SKIP: MX5DR_REPLAY_CHAIN unset or empty (private boot list)'; exit 77; fi
work=${1:-$(mktemp -d "${TMPDIR:-/tmp}/mx5dr-g11.XXXXXX")}
mkdir -p "$work" || exit 1
work=$(CDPATH= cd -- "$work" && pwd)
# The tag is aa-dr/v1.0.0-beta.17 in the monorepo and v1.0.0-beta.17 standalone.
prefix=$(git -C "$repo" rev-parse --show-prefix 2>/dev/null)
base_tag=v1.0.0-beta.17; [ -n "$prefix" ] && base_tag=aa-dr/$base_tag
base_commit=${G11_BASE_COMMIT:-$(git -C "$repo" rev-parse -q --verify "$base_tag^{commit}" 2>/dev/null || echo 2a154eeb6ce629760c17ea6ec31cdc00929e131a)}
# inside the monorepo a standalone hash (the documented default, or one quoted in a record) is
# translated through the history-rewrite map; one that is neither here nor in the map is named
if [ -n "$prefix" ] && ! git -C "$repo" cat-file -e "$base_commit^{commit}" 2>/dev/null &&
   ! { git -C "$repo" fetch -q origin "$base_commit" 2>/dev/null && git -C "$repo" cat-file -e "$base_commit^{commit}" 2>/dev/null; }; then
    mapped=$(awk -v h="$base_commit" 'index($1, h) == 1 {print $2; exit}' "$repo/docs/MONOREPO_COMMIT_MAP.txt" 2>/dev/null)
    if [ -n "$mapped" ]; then base_commit=$mapped
    else echo "FAIL: baseline $base_commit is a standalone mazda-aa-dr hash not in docs/MONOREPO_COMMIT_MAP.txt"; exit 1; fi
fi
common=${G11_COMMON_ARGS:---real-only --g3 on --g3-send on}
base_args=${G11_BASE_ARGS:---g3-garage off}
cand_args=${G11_CAND_ARGS:---g3-garage off}
cand_src=${G11_CAND_SRC:-$repo}
max_load=${G11_MAX_LOAD:-4}
log=$work/g11.log
: > "$log"
say() { echo "$*" | tee -a "$log"; }
wait_load() {
    while [ "$(cut -d. -f1 /proc/loadavg)" -ge "$max_load" ]; do sleep 10; done
}

say "G11 replay identity: baseline $base_commit vs candidate $(git -C "$cand_src" rev-parse HEAD 2>/dev/null || echo "$cand_src")"
say "boots: $(wc -l < "$chain"); common: $common; base: $base_args; candidate: $cand_args"
if [ "${G11_COMPARE_ONLY:-}" != 1 ]; then
# Build the baseline replay_beta from the release commit (git archive, scratch only).
# A cached build is reused only when it was built from this same commit.
if [ ! -x "$work/base-build/replay_beta" ] || [ "$(cat "$work/base-build/.commit" 2>/dev/null)" != "$base_commit" ]; then
    rm -rf "$work/base-src" "$work/base-build" && mkdir -p "$work/base-src" || exit 1
    git -C "$repo" cat-file -e "$base_commit^{commit}" 2>/dev/null || git -C "$repo" fetch -q origin "$base_commit" || {
        say "FAIL: baseline commit $base_commit not available"; exit 1; }
    git -C "$(git -C "$repo" rev-parse --show-toplevel)" archive "$base_commit:${prefix%/}" | tar -x -C "$work/base-src" || exit 1
    wait_load
    nice -n 10 make -s -C "$work/base-src" BUILD="$work/base-build" "$work/base-build/replay_beta" >> "$log" 2>&1 || {
        say 'FAIL: baseline replay_beta build'; exit 1; }
    echo "$base_commit" > "$work/base-build/.commit" || exit 1
fi
wait_load
nice -n 10 make -s -C "$cand_src" BUILD="$work/cand-build" "$work/cand-build/replay_beta" >> "$log" 2>&1 || {
    say 'FAIL: candidate replay_beta build'; exit 1; }

run_chain() {  # BIN OUTDIR EXTRA_ARGS
    bin=$1; out=$2; extra=$3
    rm -rf "$out" && mkdir -p "$out/store" || exit 1
    i=0
    while read -r dir boot || [ -n "$dir" ]; do   # a last line without a newline counts
        [ -n "$dir" ] || continue
        i=$((i + 1)); n=$(printf '%02d' "$i")_$(printf '%.8s' "$boot")
        wait_load
        # shellcheck disable=SC2086
        (cd "$out" && nice -n 19 "$bin" --trip "$dir" --boot-id "$boot" $common --g3-store store \
            --report "$n.json" --csv "$n.csv" --journal "$n.jsonl" --g3-out "$n.g3.jsonl" \
            --g3-send-out "$n.sends.jsonl" --payload-out "$n.payload" $extra > "$n.stdout" 2> "$n.stderr")
        echo "$n exit $?" >> "$out/exits.txt"
    done < "$chain"
}
say "replaying with the baseline ($(date +%H:%M:%S))"
run_chain "$work/base-build/replay_beta" "$work/base" "$base_args"
say "replaying with the candidate ($(date +%H:%M:%S))"
run_chain "$work/cand-build/replay_beta" "$work/cand" "$cand_args"
else say 'comparing the outputs already there (G11_COMPARE_ONLY=1)'
fi
python3 - "$work/base" "$work/cand" > "$work/compare.txt" <<'EOF'
import json, os, re, sys
a, b = sys.argv[1], sys.argv[2]
TIMING = ('lat_ms', 'start_ns', 'end_ns')
norm = lambda s: re.sub(r'"(%s)":[0-9.]+' % '|'.join(TIMING), r'"\1":X', s)
NO_ROWS = 'replay_beta: no position rows for this boot\n'
bad, new_keys = [], set()

# Every boot must have been replayed by both binaries: exit 0, or exit 2 with
# exactly the "no position rows" message. Two runs that fail alike are no pass.
def boots(side):
    out = {}
    for line in open(os.path.join(side, 'exits.txt')):
        name, _, code = line.split()
        if code == '2' and open(os.path.join(side, name + '.stderr'), errors='replace').read() == NO_ROWS:
            code = 'no position rows'
        out[name] = code
    return out
ea, eb = boots(a), boots(b)
for name in sorted(set(ea) | set(eb)):
    for side, e in (('baseline', ea), ('candidate', eb)):
        if e.get(name) not in ('0', 'no position rows'):
            bad.append(f'FAIL {name}: {side} exit {e.get(name, "missing")}')
replayed = sum(1 for n in ea if ea[n] == '0' and eb.get(n) == '0')
if not replayed:
    bad.append('FAIL no boot was replayed by both')

# A report gains diagnostic fields between releases: a key only the candidate
# has is listed and left out; a missing key or another value is a difference.
def same_report(x, y, path=''):
    if isinstance(x, dict) and isinstance(y, dict):
        new_keys.update(f'{path}.{k}'.lstrip('.') for k in y.keys() - x.keys())
        return all(k in y and (k in TIMING or same_report(v, y[k], f'{path}.{k}')) for k, v in x.items())
    if isinstance(x, list) and isinstance(y, list):
        return len(x) == len(y) and all(same_report(v, w, path + '[]') for v, w in zip(x, y))
    return type(x) is type(y) and x == y

def constant(name):
    raise ValueError(name)
strict = lambda text: json.loads(text, parse_constant=constant)   # no NaN or Infinity

# A replayed boot wrote all six outputs and its report is whole JSON.
for name in sorted(n for n in ea if ea[n] == '0' and eb.get(n) == '0'):
    for side in (a, b):
        missing = [x for x in ('.json', '.csv', '.jsonl', '.g3.jsonl', '.sends.jsonl', '.payload')
                   if not os.path.isfile(os.path.join(side, name + x))]
        try:
            strict(open(os.path.join(side, name + '.json'), errors='replace').read())
        except (OSError, ValueError):
            missing.append('(report is not JSON)')
        if missing:
            bad.append(f'FAIL {name}: {os.path.basename(side)} output incomplete: ' + ' '.join(missing))

names = sorted(set(os.listdir(a)) | set(os.listdir(b)))
names = [n for n in names if n not in ('store', 'exits.txt')]
same, grown, diff = 0, 0, []
for n in names:
    pa, pb = os.path.join(a, n), os.path.join(b, n)
    if not (os.path.isfile(pa) and os.path.isfile(pb)):
        diff.append(n + ' (missing on one side)')
        continue
    x, y = open(pa, errors='replace').read(), open(pb, errors='replace').read()
    if norm(x) == norm(y):
        same += 1
    elif n.endswith('.json'):
        try:
            ok = same_report(strict(x), strict(y))
        except ValueError:
            ok = False
        if ok:
            grown += 1
        else:
            diff.append(n)
    else:
        diff.append(n)
for line in bad:
    print(line)
for n in diff:
    print('DIFF', n)
print(f'G11: {replayed} boots replayed by both, {sum(1 for n in ea if ea[n] == "no position rows")} without position rows')
print(f'G11: {same}/{len(names)} files identical')
if grown:
    print(f'G11: {grown} report files identical apart from keys only the candidate has: ' + ' '.join(sorted(new_keys)))
sys.exit(0 if not diff and not bad and names else 1)
EOF
rc=$?   # the comparator's status (no pipe in between)
tee -a "$log" < "$work/compare.txt"
cmp -s "$work/base/exits.txt" "$work/cand/exits.txt" || { say 'exit codes differ:'; diff "$work/base/exits.txt" "$work/cand/exits.txt" | tee -a "$log"; rc=1; }
say "G11 exit $rc (work: $work)"
exit $rc
