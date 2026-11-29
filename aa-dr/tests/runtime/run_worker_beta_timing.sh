#!/bin/sh
# Retry exit 77 for a measured timing problem in test_worker_beta: journal
# lag or a long summary interval (g3_cancel, g3_garage), or a sender gap
# that caused an early ignition-off write before the drive-off (g3_move).
# Allow at most two more attempts and log the load on each retry. Fail if
# no attempt passes or if an attempt fails with any other code.
attempts=3
n=1
while :; do
    load=$(cut -d' ' -f1-3 /proc/loadavg 2>/dev/null || echo -)
    "$@"
    result=$?
    [ "$result" -eq 77 ] || exit "$result"
    if [ "$n" -ge "$attempts" ]; then
        echo "WORKER_BETA_TIMING_FAILED attempts=$attempts load=$load: $*" >&2
        exit 1
    fi
    echo "WORKER_BETA_TIMING_RETRY $n/$((attempts - 1)) load_at_start=$load load_now=$(cut -d' ' -f1-3 /proc/loadavg 2>/dev/null || echo -): $*" >&2
    n=$((n + 1))
    sleep 5
done
