#!/bin/sh
# cmu-tune: start the boot entry (probation check + profiler) in the background (remove with the cmu-tune menu).
[ -x /data_persist/cmu-tune/boot.sh ] && nice -n 19 setsid /data_persist/cmu-tune/boot.sh </dev/null >/dev/null 2>&1 &
exit 0
