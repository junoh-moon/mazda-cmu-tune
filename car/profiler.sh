#!/bin/sh
# cmu-tune boot profiler. Started in the background by /jci/scripts/stage_1.sh (first SM stage).
# Writes a resource snapshot about 180 s after power-on (seconds from power-on, /proc/uptime).
# Service start times are in the SM events it includes (no process polling: a 1 s poll stalled
# under boot load and saw them seconds late). Only while a probation is armed (see boot.sh) does
# it watch the UI once per second to confirm it. One file per boot; earlier ones are gzipped
# and kept within BOOT_BUDGET (oldest first; see the end).
# Read-only towards the system: it only writes under $BASE/logs and /tmp.

ROOT=${CMUTUNE_ROOT:-}
BASE=$ROOT/data_persist/cmu-tune
LOGDIR=$BASE/logs
POLL_US=${CMUTUNE_POLL_US:-1000000}   # 1 s between UI polls keeps the profiler's own load low
CPU_AT=${CMUTUNE_CPU_AT:-60}          # per-core CPU read in between (also at start and snapshot)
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
    echo "milestones=smevents"
} > "$tmp"

# Light measurements, each a single read (never in a loop):
# cpu0/cpu1 lines of /proc/stat (USER_HZ ticks since power-on: user nice system idle iowait irq
# softirq ...), at start, at CPU_AT and at the snapshot, to see how busy each core was.
cpu_stat() {
    if [ -r "$ROOT/proc/stat" ]; then
        awk -v l="$1" -v u="$(up)" '/^cpu[0-9]/ && n < 4 {n++; print "cpu_stat", l, u, $0}
            END {if (!n) print "cpu_stat", l, u, "unavailable"}' "$ROOT/proc/stat" 2>/dev/null
    else
        echo "cpu_stat $1 $(up) unavailable"
    fi
}
cpu_mid=0
cpu_stat start >> "$tmp"
# The profiler's own CPU (its process is always in the real /proc): utime stime of the shell, and
# cutime cstime of everything it ran (and boot.sh before it, same process), USER_HZ ticks.
SELF_STAT=${CMUTUNE_SELF_STAT:-/proc/$$/stat}
self_cpu() {
    if [ -r "$SELF_STAT" ]; then
        awk -v l="$1" -v u="$(up)" '{sub(/.*\) /, ""); n++
            print "self_cpu", l, u, "utime=" $12, "stime=" $13, "cutime=" $14, "cstime=" $15}
            END {if (!n) print "self_cpu", l, u, "unavailable"}' "$SELF_STAT" 2>/dev/null
    else
        echo "self_cpu $1 $(up) unavailable"
    fi
}
# Android Auto start and ACC from the stock running log (process-log writes "log" and rotates
# it at 512 KB into log_NNNN.tar.gz; "log.txt" is only an exported copy's name; /var is tmpfs, so all of it is from this boot): first "ACC
# ON", first session CONNECTING / CONNECTED and how often each came, first "Starting link" and
# "Phone reported version", and how many gst-plugin-scanner lines there were. Its clock is the
# system clock, which on this unit runs from 0 at power-on like uptime; the difference is
# recorded. Only times and counts are written, never the rest of a line (it can name the phone).
# Bounded: the first 8 archives and the live log, 4 MB of text, lowest priority.
OEMLOG=$ROOT/var/log/running_log
OEM_MAX=${CMUTUNE_OEM_MAX:-4194304}
oem_first() {
    set --
    for f in "$OEMLOG"/log_[0-9][0-9][0-9][0-9].tar.gz; do
        [ -f "$f" ] && [ "$#" -lt 8 ] && set -- "$@" "$f"
    done
    lt=; [ -f "$OEMLOG/log" ] && lt=' log'
    echo "oem_scan=$# archives$lt clock_minus_uptime=$(($(date +%s) - $(upi)))"
    { for f; do nice -n 19 tar -xzOf "$f"; done; cat "$OEMLOG/log"; } 2>/dev/null | head -c "$OEM_MAX" |
        nice -n 19 grep -F -e '<I> ACC ON' -e 'eCurStatus=AAP_SESSION_STATE_CONNECT' -e 'Starting link' \
            -e 'Phone reported version' -e 'gst-plugin-scanner:' 2>/dev/null |
        awk 'function hit(k) {n[k]++; if (!(k in at)) at[k] = s}
            function say(k, l) {print l "=" ((k in at) ? at[k] : "not_found")}
            $1 ~ /^[0-9][0-9]:[0-9][0-9]:[0-9][0-9]\.[0-9]+$/ {
                split($1, t, ":"); s = sprintf("%.3f", t[1] * 3600 + t[2] * 60 + t[3])
                if (index($0, "<I> ACC ON")) hit("acc")
                else if (index($0, "eCurStatus=AAP_SESSION_STATE_CONNECTED,")) hit("con")
                else if (index($0, "eCurStatus=AAP_SESSION_STATE_CONNECTING,")) hit("cing")
                else if (index($0, "Starting link")) hit("link")
                else if (index($0, "Phone reported version")) hit("ver")
                else if (index($0, "gst-plugin-scanner:")) n["gst"]++
            }
            END {say("acc", "oem_acc_on"); say("cing", "oem_aa_connecting")
                print "oem_aa_connecting_count=" (n["cing"] + 0); say("con", "oem_aa_connected")
                print "oem_aa_connected_count=" (n["con"] + 0); say("link", "oem_starting_link")
                say("ver", "oem_phone_version"); print "oem_gst_scanner_lines=" (n["gst"] + 0)}'
}
# Front USB from the kernel log (ring buffer, still holding the whole boot at 180 s): when the hub
# on port 1-1 came up (first enumeration after 5 s) and the first 12 enumerations / disconnects
# of the device on 1-1.1 (phone or dongle), vendor:product only, and how many there were.
usb_kernel() {
    dmesg 2>/dev/null | head -c 1048576 | awk '
        function ev(w) {n++; if (n <= 12) printf "usb_dev %.3f %s\n", t, w}
        {sub(/^<[0-9]+>/, ""); any = 1}
        match($0, /^\[ *[0-9]+\.[0-9]+\] usb 1-1(\.1)?: /) {
            rest = substr($0, RLENGTH + 1); t = substr($0, 2, index($0, "]") - 2) + 0
            if ($0 !~ /^\[[^]]*\] usb 1-1\.1: /) {
                if (hub == "" && t > 5 && index(rest, "New USB device found") == 1) hub = sprintf("%.3f", t)
            } else if (index(rest, "New USB device found, idVendor=") == 1) {
                v = rest; sub(/.*idVendor=/, "", v); sub(/[^0-9a-fA-F].*/, "", v)
                p = rest; sub(/.*idProduct=/, "", p); sub(/[^0-9a-fA-F].*/, "", p)
                ev("found " v ":" p)
            } else if (index(rest, "USB disconnect") == 1) ev("disconnect")
        }
        END {if (!any) print "kernel_log=not_found"
            else {print "usb_hub_up=" (hub == "" ? "not_found" : hub); print "usb_dev_events=" (n + 0)}}'
}
# GStreamer registry: root's home as passwd gives it (glib uses pw_dir), size and mtime (the clock
# counts from 1970 at power-on, so about an uptime) of its registry file, and the children CPU of
# carplayd and aap_service (their plugin scanners), USER_HZ ticks. Shell reads only per process.
gst_lines() {
    h=$(awk -F: '$1 == "root" {print $6; exit}' "$ROOT/etc/passwd" 2>/dev/null)
    echo "root_home=${h:-not_found}"
    r=$ROOT${h%/}/.gstreamer-0.10/registry.arm.bin
    if [ -n "$h" ] && [ -f "$r" ] && sm=$(stat -c 'size=%s mtime=%Y' "$r" 2>/dev/null); then
        echo "gst_registry=$sm"
    else
        echo "gst_registry=not_found"
    fi
    gc=' '
    for d in "$ROOT"/proc/[0-9]*; do
        { read -r line < "$d/stat"; } 2>/dev/null || continue
        case "$line" in *" (carplayd) "*|*" (aap_service) "*) ;; *) continue;; esac
        set -- $line
        c=${2#(}; c=${c%)}; gc="$gc$c "
        echo "gst_child_cpu $c cutime=${16} cstime=${17}"
    done
    for c in carplayd aap_service; do
        case "$gc" in *" $c "*) ;; *) echo "gst_child_cpu $c not_found";; esac
    done
}

# Resource snapshot at SNAP_AT, independent of the confirmation watch (comparable between
# boots). The boot file is published right after it; later lines are appended to it.
snapped=0
snapshot() {
    {
        echo "snapshot_uptime=$(up)"
        echo "loadavg=$(cat "$ROOT/proc/loadavg")"
        self_cpu before_snapshot
        cpu_stat snapshot
        oem_first
        usb_kernel
        gst_lines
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
    self_cpu after_snapshot >> "$tmp"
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
# The UI is polled only while confirmation is pending, up to CONFIRM_END; otherwise no polling.
ui_pids=''; ui_since=0; polls=0
while armed_booted && [ "$polls" -le "$CONFIRM_END" ]; do   # count bounds it if uptime stalled
    polls=$((polls + 1))
    u=$(upi)
    [ "$u" -lt "$CONFIRM_END" ] || break
    listing=$(ps 2>/dev/null)
    [ "$cpu_mid" = 1 ] || [ "$u" -lt "$CPU_AT" ] || { cpu_stat mid >> "$tmp"; cpu_mid=1; }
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

sleep_until() { w=$(($1 - $(upi))); [ "$w" -le 0 ] || sleep "$w"; }
[ "$cpu_mid" = 1 ] || [ "$snapped" = 1 ] || { sleep_until "$CPU_AT"; cpu_stat mid >> "$tmp"; cpu_mid=1; }
[ "$snapped" = 1 ] || { sleep_until "$SNAP_AT"; while [ "$(upi)" -lt "$SNAP_AT" ]; do sleep 5; done; snapshot; }

# Which vehicle signals this car sends that nothing of ours reads yet: turn indicators, lights,
# door lock, key, tyre status, the PAD indicator and the battery state-of-charge monitor. These
# VBS signals only come on a change, so the stock dbus-monitor listens for them on the service
# bus, started after the snapshot (never in the busy boot window) and only for these 13 names
# (match rules: nothing else on the bus reaches it). The first SIG_EACH messages of each name go
# into this boot record as "sig <uptime> <name> <type> <value>" (at most 39 lines, about 2.5 KB);
# after SIG_SECS it is stopped and "sig_end" follows. Lowest priority; without the tool or the
# bus nothing starts. SAVE LOGS saves it with the record (and notes its memory and CPU, car/menu).
SIG_SECS=${CMUTUNE_SIG_SECS:-14400}   # 4 h: a whole drive, also the door and key at its end
SIG_EACH=3
SIG_PID=$ROOT/tmp/cmutune-signals.pid
signals_listen() {
    mon=$ROOT/usr/bin/dbus-monitor; sock=$ROOT/tmp/dbus_service_socket
    [ -x "$mon" ] || { echo 'signals_listen=no_dbus_monitor'; return 0; }
    [ -S "$sock" ] || { echo 'signals_listen=no_bus'; return 0; }
    set --
    for m in Turn_Ind_Cmd_Left Turn_Ind_Cmd_Right HeadLght_D_Actl TNS_LampStatus HiBeamIpcDsply_B_Rq \
             DrLockStat_D_Actl KeyState FLTirePressure_D_Stat RLTirePressure_D_Stat RRTirePressure_D_Stat \
             TPMSCtlLamp_D_Rq PAD_Ind_Req; do
        set -- "$@" "type='signal',interface='com.jci.vbs.vwm',member='$m'"
    done
    set -- "$@" "type='signal',interface='com.jci.vbs.eem',member='DR_SOC_MON'"
    rm -f "$SIG_PID"
    { nice -n 19 "$mon" --address "unix:path=$sock" "$@" 2>/dev/null & echo $! > "$SIG_PID"; wait; } |
        nice -n 19 awk -v up="$ROOT/proc/uptime" -v each="$SIG_EACH" '
            function now(  l, a) {l = ""; getline l < up; close(up); split(l, a, " "); return a[1]}
            /^signal / {m = ""; if (index($0, " interface=com.jci.vbs.")) {m = $0; sub(/.* member=/, "", m)}
                want = m != "" && ++seen[m] <= each; if (want) t = now(); next}
            want && /^   / {v = $0; sub(/^ +/, "", v); print "sig " t " " m " " v; fflush(); want = 0; n++}
            END {print "sig_end " now() " lines=" (n + 0)}' >> "$out" 2>/dev/null &
    # the time limit: only a process that is still this dbus-monitor is stopped
    ( sleep "$SIG_SECS"; p=$(cat "$SIG_PID" 2>/dev/null)
      case "$(tr '\0' ' ' < "/proc/$p/cmdline" 2>/dev/null)" in *dbus-monitor*) kill "$p";; esac ) > /dev/null &
    echo "signals_listen=$(up) secs=$SIG_SECS"
} < /dev/null 2>/dev/null
signals_listen >> "$out"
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
self_cpu end >> "$out"
sync
exit 0
