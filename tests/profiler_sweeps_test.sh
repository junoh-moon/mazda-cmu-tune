#!/bin/sh
# Run the real profiler against a large synthetic procfs. The stat layout follows
# the kernel 3.0 fixture in car_fixture_test.sh; status uses the kernel's Name and VmRSS fields.
# Usage: sh tests/profiler_sweeps_test.sh <profiler.sh>
# Pair a custom TEST_SHELL with its TEST_AWK launcher, e.g. stock BusyBox under qemu-arm.
set -eu
export LC_ALL=C
profiler=$1
shell=${TEST_SHELL:-sh}
if [ "$shell" != sh ] && [ -z "${TEST_AWK:-}" ]; then
    echo 'FAIL profiler: TEST_AWK is required with a custom TEST_SHELL' >&2
    exit 1
fi
TEST_AWK=${TEST_AWK:-$(command -v awk)}
export TEST_AWK
F=$(mktemp -d)
trap 'rm -rf "$F"' EXIT
export CMUTUNE_ROOT=$F
L=$F/data_persist/cmu-tune/logs
mkdir -p "$L" "$F/bin" "$F/tmp" "$F/proc/sys/kernel/random"
echo '123.45 100.00' > "$F/proc/uptime"
echo '0123456789abcdef' > "$F/proc/sys/kernel/random/boot_id"
echo '0.1 0.2 0.3 1/100 1' > "$F/proc/loadavg"
: > "$F/proc/meminfo"

for pid in 10000 $(seq 100000 100398); do
    mkdir "$F/proc/$pid"
    case "$pid" in
        100000) comm='a (b) c) ';;
        100003) comm='worker) test';;
        *) comm=worker;;
    esac
    printf '%s (%s) S 1 1 1 0 -1 0 0 0 0 0 %s 37 0 0 20 0 1 0 900\n' "$pid" "$comm" "$pid" > "$F/proc/$pid/stat"
    printf 'Name:\t%s\nState:\tS (sleeping)\n' "$comm" > "$F/proc/$pid/status"
    # A kernel thread has no VmRSS. RSS ties exercise the original sort.
    if [ "$pid" != 100002 ]; then
        printf 'VmRSS:\t%s kB\n' "$((pid % 3))" >> "$F/proc/$pid/status"
    fi
    [ "$pid" != 100001 ] || continue   # removed at the first sweep
    # The fixture supplied these values. Do not parse them back out of stat/status.
    normalized=$(printf '%s' "$comm" | tr ' ' '_')
    echo "ticks_mid $pid $normalized $pid 37" >> "$F/expected.mid"
    echo "$pid ($normalized) $pid 37" >> "$F/expected.cpu"
    if [ "$pid" != 100002 ]; then
        echo "$((pid % 3)) $pid $normalized" >> "$F/rss.unsorted"
    fi
done
sort -rn "$F/rss.unsorted" > "$F/expected.rss"

# Count real awk starts. Remove a stat/status file at the first invocation of
# its sweep, when an argument from the batch can still refer to the vanished file.
cat > "$F/bin/awk" <<'WRAPPER'
#!/bin/sh
set -eu
F=$CMUTUNE_ROOT
paths=0
bytes=0
for arg do
    case "$arg" in "$F"/proc/[0-9]*) ;; *) continue;; esac
    paths=$((paths + 1))
    bytes=$((bytes + ${#arg} + 1))
done
if [ "$paths" -gt 0 ]; then
    if grep -q '^--- cpu_ticks ' "$F"/tmp/cmutune-profile.*; then
        kind=cpu
    elif grep -q '^--- rss_kb ' "$F"/tmp/cmutune-profile.*; then
        kind=rss
        if [ ! -e "$F/calls.rss" ]; then rm "$F/proc/100001/status"; fi
    else
        kind=mid
        if [ ! -e "$F/calls.mid" ]; then
            rm "$F/proc/100001/stat"
            echo '123.46 100.00' > "$F/proc/uptime"
        fi
    fi
    printf '%s %s\n' "$paths" "$bytes" >> "$F/calls.$kind"
    if [ "${INTERRUPT_SWEEPS:-0}" = 1 ]; then
        # Two fixture entries do not yield an RSS row, and one does not yield a
        # CPU row. Block on the next file after 173 rows in each sweep.
        case "$kind" in
            rss) gate=$F/proc/100174/status;;
            *) gate=$F/proc/100173/stat;;
        esac
        exec python3 -I "$F/interrupt-awk.py" "$gate" "$TEST_AWK" "$@"
    fi
fi
exec "$TEST_AWK" "$@"
WRAPPER
chmod +x "$F/bin/awk"
cat > "$F/interrupt-awk.py" <<'PY'
import errno
import os
import signal
import subprocess
import sys
import time

gate, *awk = sys.argv[1:]
saved = gate + ".saved"
os.rename(gate, saved)
os.mkfifo(gate)
try:
    with subprocess.Popen(awk) as proc:
        try:
            deadline = time.monotonic() + 10
            while True:
                try:
                    writer = os.open(gate, os.O_WRONLY | os.O_NONBLOCK)
                    break
                except OSError as error:
                    if error.errno != errno.ENXIO or proc.poll() is not None or time.monotonic() >= deadline:
                        raise
                    time.sleep(0.01)
            try:
                proc.kill()
                status = proc.wait()
            finally:
                os.close(writer)
        finally:
            if proc.poll() is None:
                proc.kill()
finally:
    os.replace(saved, gate)
assert status == -signal.SIGKILL
sys.exit(128 + signal.SIGKILL)
PY
# Native BusyBox ash can run its own awk applet ahead of PATH. The function
# routes every invocation through the counter, then into the selected real awk.
cat > "$F/run" <<'RUN'
# BusyBox ps and top can append the helper command line to its process name.
ps() { echo '  999 root ping -c1 192.0.2.91'; }
top() { echo '  999 root ping -c1 192.0.2.91'; }
awk() { "$CMUTUNE_ROOT/bin/awk" "$@"; }
. "$1"
RUN
run_profiler() {
    CMUTUNE_CPU_AT=0 CMUTUNE_SNAP_AT=0 "$shell" "$F/run" "$profiler" 2>"$F/stderr"
}
run_profiler
log=$L/boot-0001-01234567.txt
sed -n '/^ticks_mid /p' "$log" > "$F/actual.mid"
sed -n '/^--- rss_kb /,/^--- cpu_ticks /{ /^[0-9]/p; }' "$log" > "$F/actual.rss"
sed -n '/^--- cpu_ticks /,/^--- interrupts/{ /^[0-9]/p; }' "$log" > "$F/actual.cpu"

failed=0
if grep -qF '192.0.2.91' "$log"; then
    echo 'FAIL profiler: helper argument reached persistent boot record'
    failed=1
fi
for kind in mid rss cpu; do
    rows=$(wc -l < "$F/actual.$kind")
    if cmp -s "$F/expected.$kind" "$F/actual.$kind"; then
        echo "ok   profiler $kind: $rows byte-identical rows"
    else
        echo "FAIL profiler $kind: rows differ from fixture values ($rows rows)"
        diff -u "$F/expected.$kind" "$F/actual.$kind" | head -20
        failed=1
    fi
    calls=0; paths=0; bytes=0
    if [ -f "$F/calls.$kind" ]; then
        calls=$(wc -l < "$F/calls.$kind")
        read -r paths bytes < "$F/calls.$kind"
    fi
    expected_paths=400
    if [ "$calls" -eq 1 ] && [ "$paths" -eq "$expected_paths" ]; then
        echo "ok   profiler $kind: one awk, $paths paths, $bytes path argument bytes"
    else
        echo "FAIL profiler $kind: expected one awk with $expected_paths paths, got $calls awk starts (first had $paths paths)"
        failed=1
    fi
done
{ echo 'ticks_mid_at=123.45'; cat "$F/expected.mid"; echo 'ticks_mid_end=123.46'; } > "$F/expected.timing"
sed -n '/^ticks_mid/p' "$log" > "$F/actual.timing"
if cmp -s "$F/expected.timing" "$F/actual.timing" && [ ! -s "$F/stderr" ]; then
    echo 'ok   profiler: uptime brackets the sweep, stderr is empty'
else
    echo "FAIL profiler: expected ticks_mid_at=123.45 then rows then ticks_mid_end=123.46, with empty stderr"
    sed -n '/^ticks_mid_[a-z]*=/p' "$log"
    cat "$F/stderr"
    failed=1
fi
if grep -E '^(rss_kb|cpu_ticks)_failed=' "$log"; then
    echo 'FAIL profiler: unexpected failure markers after completed snapshot sweeps'
    failed=1
fi

# A complete log is still published after the interrupted reads, with the
# end uptime and one failure marker per sweep.
[ "$failed" = 0 ] || exit "$failed"
INTERRUPT_SWEEPS=1 run_profiler
log=$L/boot-0002-01234567.txt
for key in ticks_mid rss_kb cpu_ticks; do
    if grep -qx "${key}_failed=137" "$log"; then
        echo "ok   profiler interrupted $key: ${key}_failed=137"
    else
        echo "FAIL profiler interrupted $key: missing ${key}_failed=137"
        failed=1
    fi
done
if grep -qx 'ticks_mid_end=123.46' "$log" && grep -q '^self_cpu end ' "$log"; then
    echo 'ok   profiler interrupted: end uptime and completed boot record retained'
else
    echo 'FAIL profiler interrupted: missing end uptime or completed boot record'
    failed=1
fi
exit "$failed"
