#!/bin/sh
# cmu-tune boot entry, started in the background by /jci/scripts/stage_1.sh (first SM stage).
# 1) Probation: after "phase1 on", every boot counts up until the profiler confirms that the
#    main UI came up. Two unconfirmed boots in a row -> at the start of the third boot, phase 1
#    is rolled back to the original files (takes effect on the following boot). No reboot is
#    triggered here; a false alarm therefore never restarts the unit while driving.
# 2) Then the profiler runs (milestones, confirmation, snapshot).
ROOT=${CMUTUNE_ROOT:-}
BASE=$ROOT/data_persist/cmu-tune
HERE=$BASE
. "$BASE/lib.sh"

rollback() {
    msg=$1
    (
        item_off phase1 && console_off && echo stock > "$BASE/state" && rm -f "$BASE/probation"
        finish_mounts
    ) > "$BASE/logs/rollback-$(cat "$BASE/bootcount" 2>/dev/null).txt" 2>&1
    echo "reason=$msg" >> "$BASE/logs/rollback-$(cat "$BASE/bootcount" 2>/dev/null).txt"
    sync
}

if [ -f "$BASE/probation" ]; then
    c=$(cat "$BASE/probation"); case "$c" in ''|*[!0-9]*) c=0;; esac
    c=$((c + 1)); echo "$c" > "$BASE/probation"; sync
    if [ "$c" -ge 3 ]; then
        rollback "two boots without UI confirmation"
    fi
fi

exec "$BASE/profiler.sh"
