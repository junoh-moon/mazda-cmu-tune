#!/bin/sh
# VM observer started from the stage_1.sh hook under the ORIGINAL init. Prints SM states and memory
# to the serial console every 10 s for OBS_END seconds after it starts (relative clock).
OBS_END=${OBS_END:-300}
out=/dev/console
t0=$(cut -d' ' -f1 /proc/uptime | cut -d. -f1)
echo "CMUTUNE_OBS_BEGIN uptime=$(cut -d' ' -f1 /proc/uptime) conf_md5=$(md5sum /jci/sm/sm.conf | cut -d' ' -f1)" > $out
i=0
while [ "$i" -le "$OBS_END" ]; do
    now=$(cut -d' ' -f1 /proc/uptime | cut -d. -f1)
    [ $((now - t0)) -ge "$i" ] || { sleep 1; continue; }
    {
        echo "CMUTUNE_SNAP rel=$i uptime=$(cut -d' ' -f1 /proc/uptime) load=$(cut -d' ' -f1-3 /proc/loadavg)"
        awk '/^(MemFree|Cached|Buffers):/ {printf "CMUTUNE_MEM %s %s\n", $1, $2}' /proc/meminfo
        timeout -t 8 /jci/sm/smctl -g 2>&1 | grep -E 'State: RUNNING|Services (RUNNING|STOPPED)' | sed 's/^/CMUTUNE_SMCTL /'
    } > $out 2>&1
    i=$((i + 10))
done
{
    echo 'CMUTUNE_RSS_BEGIN'
    for d in /proc/[0-9]*; do
        awk -v p="${d#/proc/}" '/^Name:/ {n=$2} /^VmRSS:/ {r=$2} END {if (r != "") print "CMUTUNE_RSS", r, p, n}' "$d/status" 2>/dev/null
    done
    for d in /proc/[0-9]*; do
        a=$(tr '\000' ' ' < "$d/cmdline" 2>/dev/null | cut -c1-100)
        [ -n "$a" ] && echo "CMUTUNE_CMD ${d#/proc/} $a"
    done
    timeout -t 8 /jci/sm/smctl -g 2>&1 | sed 's/^/CMUTUNE_SMCTL_FINAL /'
    echo "CMUTUNE_OBS_END uptime=$(cut -d' ' -f1 /proc/uptime)"
} > $out 2>&1
