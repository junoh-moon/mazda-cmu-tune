#!/bin/sh
# cmu-tune boot profiler. Started in the background by /jci/scripts/stage_1.sh (first SM stage).
# Records when key processes and ready flags first appear (seconds from power-on, /proc/uptime),
# then a resource snapshot about 180 s after power-on. One file per boot; keeps the last 40.
# Read-only towards the system: it only writes under $BASE/logs and /tmp.

ROOT=${CMUTUNE_ROOT:-}
BASE=$ROOT/data_persist/cmu-tune
LOGDIR=$BASE/logs
POLL_US=${CMUTUNE_POLL_US:-1000000}   # 1 s between polls keeps the profiler's own load low
POLL_END=${CMUTUNE_POLL_END:-150}     # stop polling milestones at this uptime
SNAP_AT=${CMUTUNE_SNAP_AT:-180}       # snapshot at this uptime
HOLD=${CMUTUNE_CONFIRM_HOLD:-60}      # UI must stay up this long (same PIDs) to confirm phase 1
CONFIRM_END=${CMUTUNE_CONFIRM_END:-300}   # keep watching for confirmation until this uptime
[ -d "$LOGDIR" ] || exit 0

up() { cut -d' ' -f1 "$ROOT/proc/uptime"; }
upi() { up | cut -d. -f1; }

bootid=$(cut -c1-8 "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null)
n=$(cat "$BASE/bootcount" 2>/dev/null); case "$n" in ''|*[!0-9]*) n=0;; esac
n=$((n + 1)); echo "$n" > "$BASE/bootcount"
state=$(cat "$BASE/state" 2>/dev/null || echo unknown)
tmp=$ROOT/tmp/cmutune-profile.$$
out=$LOGDIR/boot-$(printf '%04d' "$n")-$bootid.txt

{
    echo "schema=1"
    echo "boot=$n"
    echo "boot_id=$bootid"
    echo "state=$state"
    echo "profiler_start=$(up)"
} > "$tmp"

seen=' '
mark() {
    case "$seen" in *" $1 "*) return 0;; esac
    seen="$seen$1 "
    echo "milestone $1 $(up)" >> "$tmp"
}

# name:pattern pairs matched against one `ps` listing per poll
PROCS='sm:/jci/sm/sm%-f mmui:L_jciMMUI opera:/jci/opera/opera radio:L_jciRadio bds:/jci/bds/bds
bthf:L_jciBTHF aap_service:/usr/bin/aap_service aapa:L_jciAAPA carplay:L_jciCARPLAY navi:L_jcinavi
lds:L_jciLDS vbs:L_jciVBS eem:L_jciEem natp:/jci/natp/bin/natp'
FLAGS='emmc_mount:/var/run/emmc_mount.ready bds_ready:/tmp/bds_ready_flag stage_vr:/var/run/stage_vr_ready
usb_drivers:/var/run/usb_driver_ready network:/var/run/start_network_ready audio_start:/var/run/audio_start'

# Resource snapshot at SNAP_AT, independent of the confirmation watch (comparable between
# boots). The boot file is published right after it; later lines are appended to it.
snapped=0
snapshot() {
    {
        echo "snapshot_uptime=$(up)"
        echo "loadavg=$(cat "$ROOT/proc/loadavg")"
        echo "--- meminfo"; head -8 "$ROOT/proc/meminfo"
        echo "--- free"; free 2>/dev/null
        echo "--- rss_kb pid name"
        for d in "$ROOT"/proc/[0-9]*; do
            awk '/^Name:/ {n=$2} /^VmRSS:/ {r=$2} END {if (r != "") print r, n}' "$d/status" 2>/dev/null |
                sed "s#^#$(basename "$d") #"
        done | awk '{print $2, $1, $3}' | sort -rn
        echo "--- cpu_ticks pid comm utime stime"
        for d in "$ROOT"/proc/[0-9]*; do
            awk '{print $1, $2, $14, $15}' "$d/stat" 2>/dev/null
        done
        echo "--- ps"; ps 2>/dev/null
        echo "--- top"; top -b -n 1 2>/dev/null | head -40
        echo "--- smctl"; timeout -t 10 /jci/sm/smctl -g 2>&1 | head -200
        echo "--- smevents"; head -c 65536 "$ROOT/tmp/smevents.txt" 2>/dev/null
    } >> "$tmp" 2>/dev/null
    mv -f "$tmp" "$out" 2>/dev/null || cp "$tmp" "$out"
    rm -f "$tmp"; tmp=$out; snapped=1
    sync
}

# Probation counts boots since phase 1 was armed (boot.sh adds 1 at every boot start). At 0 the
# running system still uses the old files (armed during this boot): nothing to confirm yet.
# At 3 or more an automatic rollback was already started; only its completion (or phase 1 off)
# ends probation, so an unfinished rollback is retried on every boot.
armed_booted() {
    c=$(cat "$BASE/probation" 2>/dev/null); case "$c" in ''|*[!0-9]*) return 1;; esac
    [ "$c" -ge 1 ] && [ "$c" -le 2 ]
}

pid_of() { echo "$listing" | awk -v p="$1" 'index($0, p) {print $1; exit}'; }

# UI confirmation for the phase 1 probation (see boot.sh): MMUI and Opera must both be running
# with the same PIDs for HOLD seconds in a row. A process that disappears or restarts (new PID)
# starts the count again, so a UI that comes up and then crashes or loops is not confirmed.
# While confirmation is pending, polling continues past POLL_END up to CONFIRM_END.
ui_pids=''; ui_since=0; polls=0
while [ "$polls" -le "$CONFIRM_END" ]; do   # poll count also bounds the loop if uptime stalled
    polls=$((polls + 1))
    u=$(upi)
    if [ "$u" -ge "$POLL_END" ]; then
        armed_booted && [ "$u" -lt "$CONFIRM_END" ] || break
    fi
    listing=$(ps 2>/dev/null)
    if [ "$u" -lt "$POLL_END" ]; then
        for pair in $PROCS; do
            name=${pair%%:*}; pat=$(echo "${pair#*:}" | tr '%' ' ')
            case "$listing" in *"$pat"*) mark "$name";; esac
        done
        for pair in $FLAGS; do
            [ -e "$ROOT${pair#*:}" ] && mark "${pair%%:*}"
        done
    fi
    [ "$snapped" = 1 ] || [ "$u" -lt "$SNAP_AT" ] || snapshot
    if armed_booted; then
        pm=$(pid_of L_jciMMUI); po=$(pid_of /jci/opera/opera)
        if [ -z "$pm" ] || [ -z "$po" ]; then
            [ -z "$ui_pids" ] || echo "ui_lost $(up) was=$ui_pids" >> "$tmp"
            ui_pids=''
        elif [ "$ui_pids" != "$pm $po" ]; then
            [ -z "$ui_pids" ] || echo "ui_restart $(up) was=$ui_pids now=$pm $po" >> "$tmp"
            ui_pids="$pm $po"; ui_since=$u
        elif [ $((u - ui_since)) -ge "$HOLD" ]; then
            rm -f "$BASE/probation"; sync
            echo "confirmed $(up) hold=$HOLD pids=$ui_pids" >> "$tmp"
        fi
    fi
    usleep "$POLL_US"
done
! armed_booted || echo "unconfirmed $(up)" >> "$tmp"

[ "$snapped" = 1 ] || { while [ "$(upi)" -lt "$SNAP_AT" ]; do sleep 5; done; snapshot; }
# keep the newest 40 boot files
total=$(ls -1 "$LOGDIR"/boot-*.txt 2>/dev/null | wc -l)
if [ "$total" -gt 40 ]; then
    ls -1 "$LOGDIR"/boot-*.txt | sort | head -n $((total - 40)) | while read -r f; do rm -f "$f"; done
fi
sync
exit 0
