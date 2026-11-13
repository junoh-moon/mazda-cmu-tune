#!/bin/sh
# Parked authorized root shell, or verified root startup. Not a recovery guard.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
validate_persist
[ -n "$ROOT" ] || [ "$(id -u)" = 0 ] || fail 'Run this helper from an authorized root shell'
[ "$#" -le 1 ] || fail 'Usage: sh start_collector.sh [session-seconds]'

# Trace archive (validation/LOG_RETENTION_10H_2026-11-13.md). The AA runtime
# keeps a ring of three plain trace files and its rotation overwrites the
# oldest. This loop (root, one per boot, started below) takes the oldest
# closed file out of the ring with one rename (trace.2.jsonl -> trace.3.jsonl:
# a name the runtime never uses, so its rotation cannot collide), gzips it
# with the collector's --gzip helper at the lowest priority and keeps the
# archives trace.4.jsonl.gz (newest), trace.5.jsonl.gz, ... within a byte
# budget. It never touches trace.0/trace.1 or any process. The gzip output is
# written under /tmp, so nothing in logs/ changes during the long step, and
# the loop ends at the collector's stop marker (SAVE LOGS, removal): an
# export then finds trace.3.jsonl plain or already archived, never half done.
TRACE_ARCHIVE_BYTES=41943040   # 40 MiB: 10 h at the highest trace rate (7.5 KB/s) down to a 6.4x gzip ratio
TRACE_ARCHIVE_PERIOD=60
TRACE_ARCHIVE_LAST=99
if [ -n "$ROOT" ]; then   # fixtures only: fast loops and a small budget
    TRACE_ARCHIVE_PERIOD=${MX5DR_FIXTURE_ARCHIVE_PERIOD:-60}
    TRACE_ARCHIVE_BYTES=${MX5DR_FIXTURE_ARCHIVE_BYTES:-41943040}
fi
archive_trace_once() {
    taken=$logs/trace.3.jsonl
    oldest=$logs/trace.2.jsonl
    out=$ROOT/tmp/mx5dr-trace-archive.$$
    if [ ! -e "$taken" ] && [ ! -L "$taken" ]; then
        [ -f "$oldest" ] && [ ! -L "$oldest" ] || return 0
        # Nothing leaves the ring unless it can be archived now: the helper
        # is there and, worst case (an archive as large as its source), the
        # runtime's own reserve (8 MiB + 64 KiB) stays free.
        [ -x "$BASE/mx5dr-collector" ] || return 1
        size=$(wc -c < "$oldest") || return 1
        free=$(storage_free_kib "$logs") || return 1
        [ "$free" -gt $((size / 1024 + 8192 + 64)) ] || return 1
        mv "$oldest" "$taken" || return 1
    fi
    [ -f "$taken" ] && [ ! -L "$taken" ] || return 1
    rm -f "$out" "$logs/trace.archive.tmp"
    if ! $archive_nice "$BASE/mx5dr-collector" --gzip < "$taken" > "$out" || [ ! -s "$out" ] ||
       ! free=$(storage_free_kib "$logs") || [ "$free" -le $(($(wc -c < "$out") / 1024 + 8192 + 64)) ] ||
       ! cp "$out" "$logs/trace.archive.tmp" || ! sync; then
        rm -f "$out" "$logs/trace.archive.tmp"
        # Not archived (no zlib, no space). The ring never grows beyond one
        # extra file: once the runtime has rotated again, the taken file goes,
        # as the rotation would have dropped it before this loop existed.
        if [ -e "$oldest" ]; then rm -f "$taken"; fi
        return 1
    fi
    rm -f "$out"
    # The names in logs/ change only inside this marker (renames, a few
    # milliseconds); finish_capture.sh waits for it to go before an export
    # reads the directory. Stopped, or exported and deleted meanwhile: logs/
    # stays as it is.
    mkdir "$logs/trace.archiving" 2>/dev/null || :
    if [ -e "$logs/collector.stop" ] || [ ! -f "$taken" ]; then
        rm -f "$logs/trace.archive.tmp"; rmdir "$logs/trace.archiving" 2>/dev/null || :
        return 0
    fi
    index=$((TRACE_ARCHIVE_LAST - 1))
    while [ "$index" -ge 4 ]; do
        if [ -f "$logs/trace.$index.jsonl.gz" ]; then
            mv "$logs/trace.$index.jsonl.gz" "$logs/trace.$((index + 1)).jsonl.gz" ||
                { rm -f "$logs/trace.archive.tmp"; rmdir "$logs/trace.archiving" 2>/dev/null || :; return 1; }
        fi
        index=$((index - 1))
    done
    mv "$logs/trace.archive.tmp" "$logs/trace.4.jsonl.gz" ||
        { rm -f "$logs/trace.archive.tmp"; rmdir "$logs/trace.archiving" 2>/dev/null || :; return 1; }
    rm -f "$taken"
    # Newest first; the newest is always kept. From the first archive over the
    # budget on, every older one goes, so the kept history has no gap.
    total=0; over=0; index=4
    while [ "$index" -le "$TRACE_ARCHIVE_LAST" ]; do
        archive=$logs/trace.$index.jsonl.gz
        if [ -f "$archive" ]; then
            bytes=$(wc -c < "$archive") || bytes=0
            if [ "$index" -gt 4 ] && { [ "$over" = 1 ] || [ $((total + bytes)) -gt "$TRACE_ARCHIVE_BYTES" ]; }; then
                over=1; rm -f "$archive"
            else
                total=$((total + bytes))
            fi
        fi
        index=$((index + 1))
    done
    rmdir "$logs/trace.archiving" 2>/dev/null || :
    return 0
}
if [ "${1:-}" = --archive-traces ]; then
    umask 077
    logs=$BASE/logs
    mkdir -p "$ROOT/tmp" 2>/dev/null || :
    # One loop per boot: /tmp does not survive a reboot. kill -0 sends nothing.
    holder=$(cat "$ROOT/tmp/mx5dr-trace-archiver.pid" 2>/dev/null) || holder=''
    case "$holder" in ''|*[!0-9]*) ;; *) ! kill -0 "$holder" 2>/dev/null || exit 0;; esac
    echo $$ > "$ROOT/tmp/mx5dr-trace-archiver.pid" || exit 0
    archive_nice=''
    ! command -v nice >/dev/null 2>&1 || archive_nice='nice -n 19'
    rm -f "$logs/trace.archive.tmp" "$ROOT"/tmp/mx5dr-trace-archive.*
    rmdir "$logs/trace.archiving" 2>/dev/null || :
    # The first wait also lets the collector clear a stop marker of the last boot.
    while sleep "$TRACE_ARCHIVE_PERIOD" && [ -d "$logs" ] && [ ! -L "$logs" ] && [ ! -e "$logs/collector.stop" ]; do
        archive_trace_once || :
    done
    exit 0
fi

# Every installation up to 1.0.8 wrote "start_collector.sh 28800" (8 h) into
# the autostart file; one collector session must outlast a 10 h boot.
seconds=${1:-86400}
[ "$seconds" != 28800 ] || seconds=86400
case "$seconds" in ''|*[!0-9]*) fail 'Session seconds must be 1..86400';; esac
[ "$seconds" -ge 1 ] && [ "$seconds" -le 86400 ] || fail 'Session seconds must be 1..86400'
regular "$BASE/mx5dr-collector"
regular "$BASE/mx5dr.conf"
[ -x "$BASE/mx5dr-collector" ] || fail 'Collector not executable'
[ -d "$BASE/logs" ] && [ ! -L "$BASE/logs" ] && [ -w "$BASE/logs" ] || fail 'Writable owned logs directory required'
# The executable drops UID 0 to service (or a non-root cmu) before DBus/config/log access.
# No OEM preload in the collector or its SMDB children. Preserve the authorized
# shell's other environment; the necessary DBus/library setup is site-specific.
# A kernel flock in the executable rejects duplicate starts, without stale-PID kills.
(
    unset LD_PRELOAD LD_AUDIT
    trap '' HUP
    exec "$BASE/mx5dr-collector" --session-seconds "$seconds"
) </dev/null >/dev/null 2>&1 &
echo "Collector launch requested (PID $!); verify collector_boot while parked. No AA process was changed."
(
    unset LD_PRELOAD LD_AUDIT
    trap '' HUP
    exec sh "$HERE/start_collector.sh" --archive-traces
) </dev/null >/dev/null 2>&1 &
echo 'The collector does not restart after reboot; use the verified external startup path when available.'
