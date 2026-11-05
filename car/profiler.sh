#!/bin/sh
# cmu-tune boot profiler. Started in the background by /jci/scripts/stage_1.sh (first SM stage).
# Records when key processes and ready flags first appear (seconds from power-on, /proc/uptime),
# then a resource snapshot about 180 s after power-on. One file per boot; earlier ones are gzipped
# and kept within BOOT_BUDGET (oldest first; see the end).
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
# SAVE LOGS (car/menu) cannot run before this first stage: its mark is left from a cut-off run,
# and so are temp and busy files of the boot-record gzip and pruning (see the end)
rm -f "$LOGDIR/.saving" "$LOGDIR"/boot-*.gz.tmp.* "$LOGDIR"/boot-*.gz.busy.* "$LOGDIR"/boot.prune.busy.*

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
# Earlier boot files are gzipped (this boot's stays plain: lines may still be added) with the
# meters daemon's steps: a temp file, tested, read back and compared, synced, renamed, synced;
# only then the plain file goes, so a power cut never loses one. Then the oldest go while all
# of them exceed BOOT_BUDGET. Nothing while SAVE LOGS copies them (logs/.saving, car/menu): each
# step first makes a busy file, then looks for the mark, and removes the busy file when done
# (SAVE LOGS makes its mark, then waits for busy files of running processes).
saving() { [ -e "$LOGDIR/.saving" ]; }
gz_one() {
    t=$1.gz.tmp.$$; b=$1.gz.busy.$$
    : > "$b" || return 1
    if saving; then rm -f "$b"; return 1; fi
    rc=1
    if nice -n 19 gzip -c "$1" > "$t" && gzip -t "$t" && gzip -dc "$t" | cmp -s - "$1" &&
        { fsync "$t" 2>/dev/null || sync; } && mv -f "$t" "$1.gz" && sync; then
        rm -f "$1" && rc=0
    fi
    rm -f "$t" "$b"; return $rc
}
BOOT_BUDGET=${CMUTUNE_BOOT_BUDGET:-1572864}   # 1.5 MB: about 130 boots at 11-12 KB gzipped
for f in "$LOGDIR"/boot-*.txt; do
    [ -f "$f" ] && [ "$f" != "$out" ] || continue
    gz_one "$f" || break
done
pb=$LOGDIR/boot.prune.busy.$$
: > "$pb"
if ! saving; then
    lst=$ROOT/tmp/cmutune-boots.$$
    # boot-NNNN-id.txt[.gz], oldest (lowest boot number) first
    (cd "$LOGDIR" && ls -1 boot-*.txt boot-*.txt.gz 2>/dev/null) | sort -t- -k2,2n > "$lst"
    total=0
    while read -r f; do total=$((total + $(wc -c < "$LOGDIR/$f"))); done < "$lst"
    while read -r f; do   # this boot's file stays
        [ "$total" -gt "$BOOT_BUDGET" ] || break
        [ "$LOGDIR/$f" != "$out" ] || continue
        s=$(wc -c < "$LOGDIR/$f") && rm -f "$LOGDIR/$f" && total=$((total - s))
    done < "$lst"
    rm -f "$lst"
fi
rm -f "$pb"
sync
exit 0
