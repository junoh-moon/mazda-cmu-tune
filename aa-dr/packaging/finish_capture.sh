#!/bin/sh
# Parked cooperative freeze. No signal, process restart, mode change or export.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
[ "$#" = 0 ] || fail 'Usage: sh finish_capture.sh (while parked)'
validate_persist
for directory in "$BASE" "$BASE/logs"; do
    [ -d "$directory" ] && [ ! -L "$directory" ] || fail "Missing or symlink directory: $directory"
done
regular "$ROOT/proc/sys/kernel/random/boot_id"
[ "$(wc -c < "$ROOT/proc/sys/kernel/random/boot_id")" -eq 37 ] || fail 'Invalid current boot ID'
boot_id=$(cat "$ROOT/proc/sys/kernel/random/boot_id")
valid_boot_id "$boot_id" || fail 'Invalid current boot ID'
for name in capture.stop collector.stop; do
    path=$BASE/logs/$name
    if [ -e "$path" ] || [ -L "$path" ]; then
        [ -d "$path" ] && [ ! -L "$path" ] || fail "Non-directory or symlink stop marker: $name"
    fi
done
if [ -e "$BASE/logs/capture.done" ] || [ -L "$BASE/logs/capture.done" ]; then
    regular "$BASE/logs/capture.done"
fi
[ -d "$BASE/logs/capture.stop" ] || mkdir "$BASE/logs/capture.stop" || fail 'Cannot request capture freeze'
sh "$HERE/stop_collector.sh" || fail 'Cannot request collector stop'
if [ -e "$persist/waa" ] || [ -L "$persist/waa" ] || [ -d "$BASE/waa" ]; then
    # MX5DR_FIXTURE_MOUNT_LOCK=1: a fixture takes the car's kernel lock too.
    [ -n "$ROOT" ] && [ "${MX5DR_FIXTURE_MOUNT_LOCK:-}" != 1 ] || lock_mounts
    waa_stop_capture --menu-locked || fail 'Incomplete capture: wireless stop unconfirmed; retain all logs'
fi
# A start the guard did not select (guard/last-boot names another, earlier boot) never
# started the collector (the autostart block starts it only with a selected
# trial): with its lifetime lock free nothing writes these logs, so they are
# complete as they are (round 8 S2: the stock start after an interrupted update
# has no collector to acknowledge a freeze). The collector takes that flock
# before it writes its PID file, so the free lock decides; a regular PID file
# left by a power cut does not veto it (round 9 B). A PID marker that is not a
# regular file, a held or unusable lock, or a selected start: the normal wait.
# No process is ever signalled.
last=$(cat "$BASE/guard/last-boot" 2>/dev/null) || last=
pid=$BASE/logs/collector.pid; lockf=$BASE/logs/collector.lock
if [ -f "$BASE/guard/last-boot" ] && [ ! -L "$BASE/guard/last-boot" ] && valid_boot_id "$last" && [ "$last" != "$boot_id" ] &&
   { [ ! -e "$pid" ] && [ ! -L "$pid" ] || { [ -f "$pid" ] && [ ! -L "$pid" ]; }; } &&
   { [ ! -e "$lockf" ] && [ ! -L "$lockf" ] || { [ -f "$lockf" ] && [ ! -L "$lockf" ] && ( exec 9< "$lockf" && flock -n 9 ); }; }; then
    echo 'This boot started no AA DR collector (stock start, its lock free): nothing to freeze. Export logs now, before another boot.'
    exit 0
fi
# Fixture-only shortened deadlines make rejection tests fast; target always 15s.
limit=15
if [ -n "$ROOT" ]; then
    limit=${MX5DR_FIXTURE_FINISH_WAIT:-15}
    case "$limit" in 0|1|2|3|4|5|6|7|8|9|10|11|12|13|14|15) ;; *) fail 'Invalid fixture wait';; esac
fi
elapsed=0
while :; do
    ack=0
    if [ -e "$BASE/logs/capture.done" ] || [ -L "$BASE/logs/capture.done" ]; then
        regular "$BASE/logs/capture.done"
        [ "$(wc -c < "$BASE/logs/capture.done")" -eq 37 ] &&
            [ "$(cat "$BASE/logs/capture.done")" = "$boot_id" ] || fail 'Capture acknowledgement is not from this boot; retain/export available logs without claiming completion'
        ack=1
    fi
    if [ "$ack" = 1 ] && [ ! -e "$BASE/logs/collector.pid" ] && [ ! -L "$BASE/logs/collector.pid" ]; then
        # The trace archive loop (start_collector.sh) renames files in logs/
        # only while its marker exists (milliseconds). Wait for it, at most
        # 5 s: a marker left by a killed loop must not block the export.
        archiving=0
        while [ -e "$BASE/logs/trace.archiving" ] && [ "$archiving" -lt 5 ]; do
            sleep 1
            archiving=$((archiving + 1))
        done
        echo 'Current-boot capture freeze acknowledged and collector PID marker absent. Export logs now, before another boot.'
        exit 0
    fi
    [ "$elapsed" -lt "$limit" ] || fail 'Freeze not confirmed within deadline; do not assume complete logs. No process killed. Preserve/export available logs and report this result.'
    sleep 1
    elapsed=$((elapsed + 1))
done
