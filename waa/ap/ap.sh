#!/bin/sh
# Run "up" in a background job, with SSID and passphrase on two lines of stdin.
set -u
here=$(CDPATH='' cd "$(dirname "$0")" && pwd) || exit 1
. "$here/lib.sh" || exit 1
var=${WAA_VAR_RUN:-/var/run}
s=${WAA_AP_RUN:-$var/waa-ap}
sys=${WAA_WLAN_SYS:-/sys/class/net/wlan0}
net=${WAA_PROC_NET:-/proc/net}

# A failure path can name an evidence function to run before exiting.
diag=
die() { error "$*"; [ -z "$diag" ] || "$diag"; exit 1; }
log() { printf 'waa-ap: %s\n' "$*" >&2; }
# One row per command; the AP's SSID never reaches the log (iw shows it in AP mode).
# H14: the peer's MAC and the phone's leased IP are identifying data. The
# stock awk has no {n,m} intervals, so the MAC octets use '?'. Every command
# echo and kernel line on a failure path passes through one of these screens
# before log() forwards it to daemon.log (ap.c read_logs).
MASK_AWK='
function mask_id() {
    gsub(/[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]/, "xx:xx:xx:xx:xx:xx")
    gsub(/[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+/, "x.x.x.x")
}'
oneline() { awk "$MASK_AWK"'!/ssid/ {gsub(/[[:space:]]+/, " "); sub(/^ /, ""); sub(/ $/, "")
    mask_id()
    if ($0 != "") { printf "%s%s", sep, $0; sep = " " } }'; }
uptime_s() { awk '{print $1}' /proc/uptime; }
# durable FILE TEXT: FILE holds the line TEXT on flash when this returns 0. Flushed alone: dd
# conv=fsync (the car's BusyBox 1.19.2 dd fsyncs once it has written, so the text needs one byte),
# never a whole-system sync, which at ~50 s of uptime waits for the stock boot's writes (car,
# v1.6.3: the AP start took 12.1 s against 6.5 s). On the car's relfs (Reliance) a file's fsync
# commits the whole volume's transaction, its directory entry included: each call is a flash commit.
durable() { printf '%s\n' "$2" | dd of="$1" conv=fsync 2>/dev/null; }

# Bound utilities that talk to a stock daemon, driver or packet filter. Other
# setup/cleanup utilities operate on local files inside the caller's deadline.
# The car's timeout leaves a watcher for up to a second after the command;
# without the two locks, or a "down" would keep the control lock held past
# its exit and refuse an "up" that follows at once.
bounded() { busybox timeout -t 2 -s KILL "$@" 8>&- 9>&-; }
ip() { bounded ip "$@"; }
iw() { bounded iw "$@"; }
iptables() { bounded iptables "$@"; }
pidof() { bounded pidof "$@"; }

# 74.00.324A assigns NMS ID 100 to wlan0. The BLM getter reads plugin state.
service_call() {
    bounded env DBUS_SYSTEM_BUS_ADDRESS=unix:path=/tmp/dbus_service_socket dbus-send --system --print-reply --reply-timeout=1000 "$@"
}

blm_owner() {
    reply=$(service_call --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.GetNameOwner string:com.jci.blm_nms) || return 1
    printf '%s\n' "$reply" | awk '$1=="string" && $2 ~ /^":[0-9]+[.][0-9]+"$/ {gsub(/"/,"",$2); print $2; found=1} END {exit !found}'
}

# Silent query: 0 idle, 1 NMS uses wlan0, 2 indeterminate ($why, raw $mode_reply).
mode_query() {
    mode_reply=$(service_call --dest=com.jci.blm_nms /com/jci/blm_nms \
        com.jci.blm_nms.WIFI_GetMode int32:100) || { mode_reply="rc=$? ${mode_reply:-}"; why='BLM mode query failed'; return 2; }
    modes=$(printf '%s\n' "$mode_reply" | awk '$1=="int32" {print $2}')
    case $modes in
        "-9997
0") why='wireless adapter unavailable (WIFI_GetMode -9997, 0)'; return 2;;
        "0
0") return 0;;
        "0
1"|"0
2") why='NMS is using wlan0'; return 1;;
        *) why="indeterminate BLM mode (reply $modes)"; return 2;;
    esac
}

idle_mode() {
    mode_query && return 0
    set -- "$?"
    error "$why"
    return "$1"
}

# The readiness reads below run at each status (twice per dial) and each
# readiness round, at ~60 ms a spawn on the car at boot: matched in the shell
# (an expanding here-document costs ash one forked writer, no exec), not by a
# pipe to awk/grep (two forks and an exec).
have_addr() {
    ips=$(ip -o -4 addr show dev wlan0) || return 2
    while read -r f1 f2 family cidr rest; do
        [ "$family $cidr" != "inet $ap_ip/24" ] || return 0
    done <<IPS
$ips
IPS
    return 1
}

# Each child has a private config argument. Verify its proc start time as well
# before treating a saved PID as ours after an interruption.
identity() {
    [ -r "$s/$1.child" ] && read -r pid born < "$s/$1.child" || return 1
    case $pid in ''|*[!0-9]*|0|1) return 1;; esac
    [ "$(awk '{print $22}' "/proc/$pid/stat" 2>/dev/null)" = "$born" ] || return 1
    tr '\000' '\n' 2>/dev/null < "/proc/$pid/cmdline" | has_line "$s/$1.conf"
}

# One listing of DHCP's descriptors (BusyBox ls -l: "N -> socket:[inode]"),
# not one readlink per descriptor.
dhcp_live() {
    identity dhcp || return 1
    inodes=$(awk '$2 ~ /:0043$/ {print $10}' "$net/udp") || return 1
    [ -n "$inodes" ] && fds=$(ls -l "/proc/$pid/fd" 2>/dev/null) || return 1
    for inode in $inodes; do
        case $fds in *" -> socket:[$inode]"*) return 0;; esac
    done
    return 1
}

hex2=':[0-9a-fA-F][0-9a-fA-F]'   # one ":xx" of a MAC address, as a case pattern
facts() {
    bssid=unknown; actual_chan=unknown; freq=unknown; ip=unknown; dhcp=down
    enabled=no; raw_state=none
    if identity hostapd; then
        info=$(bounded hostapd_cli -p "$s/control" -i wlan0 status); status_rc=$?
        [ "$status_rc" = 0 ] || info=
        # Fields belong to the single BSS actually installed by hostapd.
        while IFS= read -r field; do
            case $field in
                state=*) raw_state=${field#*=}; [ "$raw_state" != ENABLED ] || enabled=yes;;
                bssid\[0\]=*) bssid=${field#*=};;
                channel=*) actual_chan=${field#*=};;
                freq=*) freq=${field#*=};;
            esac
        done <<STATUS
$info
STATUS
    fi
    have_addr && ip=$ap_ip
    dhcp_live && dhcp=up
    [ "$enabled" = yes ] && [ "$dhcp" = up ] && [ "$ip" = "$ap_ip" ] &&
        [ "$actual_chan" = "$channel" ] && [ "$freq" = "$((2407+5*channel))" ] &&
        case $bssid in [0-9a-fA-F][02468aceACE]$hex2$hex2$hex2$hex2$hex2) ;; *) false;; esac &&
        [ "$bssid" != 00:00:00:00:00:00 ] &&
        dhcp_rule -C && tcp_rule -C
}

status() {
    bssid=unknown; actual_chan=unknown; freq=unknown; ip=unknown; dhcp=down
    if [ -f "$s/request" ] && read -r channel port saved_ip < "$s/request" &&
        set_network "${saved_ip:-192.168.53.1}"; then
        if [ -f "$s/ready" ] && read -r expected supervisor born < "$s/ready" &&
            [ -n "$supervisor" ] && [ -n "$born" ] && [ ! -f "$s/stop" ] &&
            [ "$(awk '$3!="Z" {print $22}' "/proc/$supervisor/stat" 2>/dev/null)" = "$born" ] &&
            facts &&
            [ "$(blm_owner)" = "$expected" ] && idle_mode; then ready=yes; else ready=no; fi
    else
        ready=no
    fi
    printf 'ready=%s\nbssid=%s\nip=%s\nchannel=%s\nfrequency_mhz=%s\ndhcp=%s\n' \
        "$ready" "$bssid" "$ip" "$actual_chan" "$freq" "$dhcp"
    [ "$ready" = yes ]
}

# /proc/uptime is "%lu.%02lu ...". now sets $now_up (the seconds as the kernel prints them) and
# $now_ms from one read, in this shell: no fork, no awk (x=$(...) forks a subshell each time). A
# read that fails at the end of the file still has the value; "1$frac" keeps a leading 0 from
# octal. Both empty, status 1, when the file says something else.
now() {
    now_up=; now_ms=; read -r now_up _ < /proc/uptime || :
    case $now_up in *[0-9].[0-9][0-9]) ;; *) now_up=; return 1;; esac
    now_ms=$((${now_up%.*} * 1000 + 1${now_up#*.} * 10 - 1000))
}
uptime_ms() { now && echo "$now_ms"; }
# wlan0's type is managed: a line "type managed" (leading white space only) in $1, the text of
# "iw dev wlan0 info" (the grep -E '^[[:space:]]*type managed$' it replaces).
is_managed() {
    while IFS= read -r kind_line; do
        [ "${kind_line#"${kind_line%%[![:space:]]*}"}" != "type managed" ] || return 0
    done <<KIND
$1
KIND
    return 1
}

# $2: seconds to wait after TERM. hostapd gets 8: on the car (2026-11-22) it
# was still in its driver teardown after the old 3 s.
stop_child() {
    child=$1
    if identity "$child"; then
        kill -TERM "$pid" || { identity "$child" && return 1; }
        stop_end=$(($(uptime_ms) + ${2:-3} * 1000))
        while identity "$child" && [ "$(uptime_ms)" -lt "$stop_end" ]; do sleep 0.2; done
        if identity "$child"; then
            error "$child did not stop, keeping ownership record"; return 1
        fi
    fi
    rm -f "$s/$child.child"
}

restore_link() {
    kind=$(iw dev wlan0 info) && read -r flags < "$sys/flags" &&
        read -r mac < "$sys/address" && read -r original < "$s/station.mac" || return 1
    managed=no
    if is_managed "$kind"; then managed=yes; fi
    if [ "$managed" = yes ] && [ "$mac" = "$original" ] && [ "$((flags & 1))" = 1 ]; then return 0; fi
    if pidof hostapd wpa_supplicant >/dev/null; then
        log 'deferring link state to the new radio owner'; return 0
    elif [ "$?" != 1 ]; then error 'cannot check for a new radio owner'; return 1
    fi
    if ! idle_mode; then
        # A failed bus query provides no authority to change the link.
        error 'cannot restore the idle station now, retry down'; return 1
    fi
    if [ "$managed" != yes ] || [ "$mac" != "$original" ]; then
        ip link set wlan0 down || return 1
        [ "$managed" = yes ] || iw dev wlan0 set type managed || return 1
        [ "$mac" = "$original" ] || ip link set dev wlan0 address "$original" || return 1
    fi
    ip link set wlan0 up
}

# The station addresses iw lists, one a line; they stay in this shell (no row
# names the phone).
stations() {
    dump=$(iw dev wlan0 station dump) || return 1
    printf '%s\n' "$dump" | awk '$1=="Station" && $2 ~ /^[0-9a-fA-F][0-9a-fA-F](:[0-9a-fA-F][0-9a-fA-F])+$/ {print $2}'
}
# (addresses hold no IFS or glob characters; an empty list counts 0)
count_stations() { peers=$(stations) && { set -- $peers; echo $#; } || echo unknown; }
# Kernel lines of the firmware fault seen at teardown on the car (2026-11-22).
fw_faults() {
    dmesg 2>/dev/null | awk '/failed to initiate cmd remove peer/ {p++} /Hardware recovery/ {r++}
        END {printf "%d %d\n", p, r}'
}

# While hostapd still runs the AP, release every station: hostapd 2.6 exits
# with its stations attached, the driver then stops the AP role, and the type
# change's REMOVE_PEER for that stopped role hung the firmware on the car
# (2026-11-22: kernel WARNING, watchdog, recovery). Bounded (about 5 s); a
# failure leaves only the old order, never a longer or incomplete teardown.
drain_stations() {
    now; drain_start=$now_ms
    faults_before=$(fw_faults)
    sta_before=$(count_stations); sta_after=$sta_before; deauth=skipped; deleted=0
    [ "$sta_before" != 0 ] || return 0
    # The broadcast address frees every station in hostapd 2.6 (hostapd_free_stas).
    if reply=$(bounded hostapd_cli -p "$s/control" -i wlan0 deauthenticate ff:ff:ff:ff:ff:ff) &&
        [ "$reply" = OK ]; then deauth=ok; else deauth=failed; fi
    drain_end=$((drain_start + 4000))
    while :; do
        sta_after=$(count_stations)
        [ "$sta_after" != 0 ] && [ "$(uptime_ms)" -lt "$drain_end" ] || break
        sleep 0.3
    done
    [ "$sta_after" != 0 ] || return 0
    # Still listed: remove each by address while the role runs.
    if peers=$(stations); then
        for peer in $peers; do iw dev wlan0 station del "$peer" && deleted=$((deleted+1)); done
        sta_after=$(count_stations)
    fi
}

# Channel-switch probe (README "Channel switch probe"): "ap.sh chsw", run by the daemon at an
# owner's stop (stop_waa.sh's daemon.stop: SAVE LOGS, TURN OFF, INSTALL, REMOVE) before it ends the
# projection, while the supervisor, hostapd and the guard still run. Once per CMU start (the mark is
# on the RAM disk). The sender (waa-daemon --ch-switch-probe, daemon/chsw.c) puts the switch
# announcement into the beacon through hostapd's control socket, sends TI's command 103, and takes
# the announcement out after the completion; it pings the phone and reads the projection's
# connection around it. Two rows, numbers only; nothing that names the phone or the network.
# Anything missing: one "n/a" row (or none, as before, when it is not an owner's stop of a ready AP
# of ours), and the stop goes on exactly as without it.
# At most 8 s, and 1 s more for the car's timeout watcher after its last bounded call: the
# daemon bounds the call at 9 s (daemon/ap.c AP_CHSW_MS; tests/teardown.py: it still fits
# stop_waa.sh's wait for the daemon). Each step runs only while its own bound still fits: the
# sender's 6 s (0.5 s before the request, the request itself, which the kernel holds while it
# flushes and sends the firmware command, the completion deadline, 2.2 s at count 5, and 2 s of
# pings after the completion) and its watcher's second; the station table's 2 s and that second.
chsw_budget=8000
chsw_sender_s=6
chsw_left() { now; [ "$((chsw_start + chsw_budget - now_ms))" -ge "$1" ]; }
chsw_na() { now; log "chsw_probe n/a why=$1${2:+ $2} ms=$((now_ms - chsw_start))"; }
chsw_probe() {
    now && chsw_start=$now_ms || return 0
    [ -f "$s/request" ] && read -r channel port saved_ip < "$s/request" &&
        set_network "${saved_ip:-192.168.53.1}" || return 0
    # A ready AP whose stop has not begun, stopped by an owner, hostapd ours, not yet tried this
    # CMU start: else no row (as at a fault, a shutdown or the daemon's own releases).
    [ -f "$s/ready" ] && [ ! -f "$s/stop" ] && [ ! -e "$s/chsw.done" ] &&
        [ -e "${WAA_STATE:-/data_persist/waa}/daemon.stop" ] && identity hostapd || return 0
    chsw_sta=$(count_stations)
    case $chsw_sta in
        0) chsw_na no-station; return 0;;
        1) ;;
        ''|*[!0-9]*) chsw_na stations; return 0;;
        *) chsw_na stations "sta=$chsw_sta"; return 0;;
    esac
    chsw_sender=${WAA_GUARD:-}
    [ -n "$chsw_sender" ] || { chsw_na no-sender; return 0; }
    # hostapd ENABLED and its frequency
    chsw_from=$(bounded hostapd_cli -p "$s/control" -i wlan0 status | awk -F= '$1 == "state" {st = $2}
        $1 == "freq" && $2 ~ /^[0-9]+$/ {f = $2} END {if (st != "ENABLED" || f == "") exit 1; print f}') ||
        { chsw_na status; return 0; }
    # Channel 1 from 6 or 11, 6 from 1: 1 is open in every regulatory table and away from 12/13,
    # whose flags hostapd and the kernel treat apart. Not a disabled channel (the kernel would refuse
    # the request only after the announcement is on air).
    case $chsw_from in 2412) chsw_to=2437;; *) chsw_to=2412;; esac
    iw phy | awk -v f="$chsw_to" '$1 == "*" && $2 == f && $3 == "MHz" {n = 1; if (index($0, "(disabled)")) n = 2}
        END {exit n != 1}' || { chsw_na target "to=$chsw_to"; return 0; }
    # The count in beacon intervals: at least 5, and a dozing phone (it wakes for each DTIM beacon:
    # DTIM 1 tuned, hostapd's 2 plain) sees at least one beacon with the announcement.
    chsw_dtim=2
    if grep -qx 'dtim_period=1' "$s/hostapd.conf" 2>/dev/null; then chsw_dtim=1; fi
    chsw_count=$((2 * chsw_dtim + 1)); [ "$chsw_count" -ge 5 ] || chsw_count=5
    # The phone's address for the pings, the receiver's for its connection (kept in this shell).
    chsw_peer=$(awk -v p="$prefix." -v me="$ap_ip" 'NR > 1 && $6 == "wlan0" && $3 == "0x2" &&
        index($1, p) == 1 && $1 != me {print $1; exit}' "$net/arp" 2>/dev/null)
    chsw_left "$((chsw_sender_s * 1000 + 1000))" || { chsw_na slow; return 0; }
    # The one try is spent before anything changes: a CMU that dies inside it never repeats it.
    { printf '' > "$s/chsw.done"; } 2>/dev/null || { chsw_na mark; return 0; }
    # The guard compares hostapd's frequency: it takes this one too from now on.
    { printf '%s\n' "$chsw_to" > "$s/chsw.freq"; } 2>/dev/null || { chsw_na guard; return 0; }
    chsw_out=$(busybox timeout -t "$chsw_sender_s" -s KILL "$chsw_sender" --ch-switch-probe wlan0 "$chsw_to" \
        "$chsw_count" "$s/control/wlan0" "${chsw_peer:--}" "$ap_ip:$port" 2>/dev/null 8>&- 9>&-)
    chsw_rc=$?
    [ "$chsw_rc" != 137 ] || { chsw_na timeout; return 0; }
    [ "$chsw_rc" = 0 ] || { chsw_na sender; return 0; }
    # Words of letters, digits, "_", "=", "/" and "-" only (no glob in "set --").
    case $chsw_out in *[!a-z0-9_=/\ -]*) chsw_na output; return 0;; esac
    set -- $chsw_out
    [ "${1:-}" = chsw ] || { chsw_na output; return 0; }
    shift
    for chsw_key in setup set update req req_ms event event_ms event_freq clear ht hostapd_freq sta_events \
        ping_gap_ms ping_lost tcp0 tcp1; do eval "chsw_$chsw_key="; done
    for chsw_field do
        chsw_key=${chsw_field%%=*}
        case $chsw_key in
            setup|set|update|req|req_ms|event|event_ms|event_freq|clear|ht|hostapd_freq|sta_events|ping_gap_ms|ping_lost|tcp0|tcp1)
                eval "chsw_$chsw_key=\${chsw_field#*=}";;
        esac
    done
    for chsw_key in setup set update req req_ms event event_ms event_freq clear ht hostapd_freq sta_events \
        ping_gap_ms ping_lost tcp0 tcp1; do
        eval "[ -n \"\$chsw_$chsw_key\" ]" || { chsw_na output; return 0; }
    done
    [ "$chsw_setup" = 0 ] || { chsw_na not-sent "req=$chsw_setup"; return 0; }
    chsw_after=n/a; chsw_inactive=n/a; chsw_signal=n/a
    # Is the station still listed, how long since it was heard, at what signal (numbers only).
    if chsw_left 3000 && chsw_dump=$(iw dev wlan0 station dump); then
        set -- $(printf '%s\n' "$chsw_dump" | awk '$1=="Station" {n++}
            n==1 && $1=="inactive" && $3 ~ /^[0-9]+$/ {ina=$3} n==1 && $1=="signal:" && $2 ~ /^-?[0-9]+$/ {sig=$2}
            END {printf "%d %s %s\n", n, ina == "" ? "n/a" : ina, sig == "" ? "n/a" : sig}')
        [ "$#" != 3 ] || { chsw_after=$1; chsw_inactive=$2; chsw_signal=$3; }
    fi
    now
    log "chsw_probe set=$chsw_set update=$chsw_update req=$chsw_req req_ms=$chsw_req_ms event=$chsw_event event_ms=$chsw_event_ms from=$chsw_from to=$chsw_to count=$chsw_count event_freq=$chsw_event_freq clear=$chsw_clear ht=$chsw_ht hostapd_freq=$chsw_hostapd_freq sta_before=$chsw_sta sta_after=$chsw_after inactive_ms=$chsw_inactive signal=$chsw_signal sta_events=$chsw_sta_events ms=$((now_ms - chsw_start))"
    log "chsw_link ping_gap_ms=$chsw_ping_gap_ms ping_lost=$chsw_ping_lost tcp0=$chsw_tcp0 tcp1=$chsw_tcp1"
}

# "down" waits this long for the supervisor's lock after its stop request (whose time it
# writes into the stop file): the teardown at its documented worst (with the phone, both rules
# and the address about 23 bounded calls and 22 s) and 10 s of margin. The channel-switch probe
# no longer runs inside it (the daemon calls "chsw" before "down"); it was 35 s while it did.
# The daemon bounds "down" at 37 s (waa/daemon/ap.c: this wait, ap.sh's start and its own
# cleanup); stop_waa.sh gives a lone "down" 45 s, the daemon's stop entry 100 s and the
# daemon's exit 120 s (tests/teardown.py checks the order and the 5 s left of the 120 s).
down_wait=32

# $1: the supervisor's exit status, from its EXIT trap only ("down" and the
# start of "up" give none). Nothing here asks for a channel switch (README
# "Channel switch probe": v1.6.4's bare request left the transmit queues stopped).
cleanup() {
    [ -f "$s/request" ] || return 0
    read -r channel port saved_ip < "$s/request" && set_network "${saved_ip:-192.168.53.1}" || return 1
    rm -f "$s/ready" || return 1
    clean_rc=0
    drained=no
    if identity hostapd; then
        drain_stations; drained=yes; now; drain_ms=$((now_ms - drain_start))
    fi
    remove_rules || clean_rc=1
    stop_child dhcp || clean_rc=1
    now; stop_start=$now_ms
    stop_child hostapd 8 || clean_rc=1
    now
    [ "$drained" = no ] || log "teardown stations_before=$sta_before deauth=$deauth stations_after=$sta_after deleted=$deleted drain_ms=$drain_ms hostapd_stop_ms=$((now_ms - stop_start))"
    if [ -f "$s/address.owned" ]; then
        if have_addr; then
            ip addr del "$ap_ip/24" dev wlan0 || { error 'removing session IPv4'; return 1; }
        elif [ "$?" != 1 ]; then
            error 'could not inspect session IPv4'; return 1
        fi
        if have_addr; then error 'session IPv4 still present'; return 1
        elif [ "$?" != 1 ]; then error 'cannot verify removal of session IPv4'; return 1
        fi
        restore_link || { error 'could not restore wlan0 station state'; clean_rc=1; }
    fi
    if [ "$drained" = yes ]; then
        # What the kernel said from the drain to here: the next upload shows
        # whether the order above prevents the car's firmware fault.
        set -- $faults_before $(fw_faults)
        [ "$#" != 4 ] || log "teardown_kernel remove_peer_failed=$(($3 - $1)) hw_recovery=$(($4 - $2))"
    fi
    [ "$clean_rc" = 0 ] || return 1
    rm -f "$s/station.mac" "$s/address.owned" "$s/hostapd.conf" "$s/hostapd.plain" "$s/dhcp.conf" "$s/leases" \
        "$s/udhcpd.pid" "$s/stop" "$s/session" "$s/request" || return 1
    log 'session resources released'
}

# Recheck after the stock boot grace, immediately before changing wlan0.
# VM R1/R3: 429 MiB observed wired minimum, 150 MiB admission floor.
radio_memory() {
    admit_kib=153600
    free_kib=; buffers=; cached=; shmem=0
    while read -r field amount unit rest; do
        case $amount in ''|*[!0-9]*) continue;; esac
        [ "$unit" = kB ] || continue
        case $field in MemFree:) free_kib=$amount;; Buffers:) buffers=$amount;; Cached:) cached=$amount;;
            Shmem:) shmem=$amount;; esac
    done < "${WAA_PROC:-/proc}/meminfo"
    [ -n "$free_kib" ] && [ -n "$buffers" ] && [ -n "$cached" ] && [ "$shmem" -le "$cached" ] ||
        die 'memory reading unavailable'
    # Shmem (tmpfs, our own logs included) sits inside Cached but cannot be reclaimed.
    available=$((free_kib + buffers + cached - shmem))
    [ "$available" -ge "$admit_kib" ] || die "memory below AP floor free_buf_cache_kib=$available"
}

# Only the BLM's boot file. The ready flags of start_network.sh and
# start_wifi.sh are no evidence: the stock service manager deletes each one as
# soon as its script has exited (car: gone at 32 s and 38 s). v1.6.0 waited for
# them, so the AP never started on the car. The BLM starts after both scripts
# (sm.conf dependencies) and creates its file on a normal boot; what the
# scripts leave behind (wlan0 up, IPv6 off, the firewall) is checked below.
markers() {
    missing=
    marker=${WAA_BLM_BOOT:-/tmp/blmnms_bootjdg}
    [ -f "$marker" ] || missing=" ${marker##*/}"
    [ -z "$missing" ]
}

# Failure path only (adv1 C10): which marker, the raw BLM reply, the radio, uptime.
preflight_evidence() {
    markers || log "preflight missing:$missing"
    log "preflight blm owner=${owner:-none} reply=$(printf '%s\n' "${mode_reply:-none}" | oneline)"
    radio_evidence
}
radio_evidence() {
    info=$(iw dev wlan0 info 2>&1); rc=$?
    log "iw dev wlan0 info rc=$rc: $(printf '%s\n' "$info" | oneline)"
    log "uptime $(uptime_s)"
}

# The worker starts at ~25 s of uptime and the BLM reaches STARTED at 37-42 s
# (adv1 fable-b F2): an indeterminate answer is retried inside the 60 s boot
# grace; only "NMS is using wlan0" is a definite refusal.
preflight() {
    elapsed=0; owner=; mode_reply=; why=
    diag=preflight_evidence
    while :; do
        [ ! -f "$s/stop" ] || exit 0
        if markers; then
            if owner=$(blm_owner); then
                mode_query; mode_rc=$?
                [ "$mode_rc" != 0 ] || break
                [ "$mode_rc" != 1 ] || die "$why"
            else
                owner=; why='cannot identify BLM owner'
            fi
        else
            why="stock network or BLM restore incomplete, missing:$missing"
        fi
        [ "$elapsed" -lt 60 ] || die "$why after 60 s"
        sleep 1
        elapsed=$((elapsed+1))
    done
    if pidof hostapd wpa_supplicant udhcpd >/dev/null; then die 'an AP, station or DHCP daemon already owns networking'
    elif [ "$?" != 1 ]; then die 'cannot determine radio ownership'; fi
    flags=$(cat "$sys/flags") || die 'cannot read wlan0 flags'
    [ "$((flags & 1))" = 1 ] || die 'wlan0 is down'
    kind=$(iw dev wlan0 info) || die 'cannot read wlan0 type'
    is_managed "$kind" || die 'wlan0 is not idle in managed mode'
    ips=$(ip -o -4 addr show dev wlan0) || die 'cannot read wlan0 IPv4'
    [ -z "$ips" ] || die 'wlan0 already has an IPv4 address'
    for selector in root match; do
        routes=$(ip -4 route show table all "$selector" "$subnet") || die 'cannot check subnet routes'
        if printf '%s\n' "$routes" | grep -Ev '^($|default[[:space:]])' | grep -q .; then die "$subnet overlaps a route"; fi
    done
    rules=$(iptables -S) || die 'cannot inspect stock firewall'
    printf '%s\n' "$rules" | has_line '-P INPUT DROP' || die 'expected stock INPUT policy'
    if printf '%s\n' "$rules" | grep -q wcp_packets; then die 'wireless CarPlay firewall active'; fi
    # No ip6tables on this rootfs: stock start_wifi.sh disables IPv6 on wlan0
    # except in TDE test mode, which would expose the anonymous D-Bus ports (opus-a F5).
    v6=${WAA_PROC_SYS:-/proc/sys}/net/ipv6/conf/wlan0/disable_ipv6
    if [ -e "$v6" ]; then
        # cat, not the shell's read: read takes one byte at a time, and the
        # kernel ends a sysctl file at its second read, so read reports failure
        # although it has the value. v1.6.1 stopped here on the car ("cannot
        # read wlan0 IPv6 state") with IPv6 correctly off.
        v6_off=$(cat "$v6") || die 'cannot read wlan0 IPv6 state'
        [ "$v6_off" = 1 ] || die 'IPv6 enabled on wlan0'
    fi
}

# Rows for the channel question (channel-20261122/SYNTHESIS.md), once per radio
# start, before hostapd: they change nothing and never stop the start. Each
# summary is one awk over the car's iw 0.9.21 text; only counts, channel
# numbers and signals leave it (no SSID, BSSID or vendor data). The channel of
# an access point is its HT primary channel, else its DS channel, else the
# frequency it was heard on (a beacon can be heard on a neighbouring channel).
# "would" is a shadow value: what a choice among 1/6/11 would take, keeping 6
# unless another is at least 6 dB emptier (score: the neighbours within four
# channels, 10^(dBm/10) weighted 1-|distance|/5). The AP starts on the
# requested channel all the same.
scan_summary() {
    awk '
    function flush(   c, k, d) {
        if (!inbss) return
        c = ht != "" ? ht : (ds != "" ? ds : fc)
        if (c != "" && c >= 1 && c <= 13) {
            aps[c]++
            if (sig != "") {
                if (!(c in top) || sig > top[c]) top[c] = sig
                for (k = 1; k <= 11; k += 5) {
                    d = (c > k) ? c - k : k - c
                    if (d <= 4) score[k] += exp(sig / 10 * log(10)) * (1 - d / 5)
                }
            }
        }
        inbss = 0
    }
    function db(x) { return x > 0 ? sprintf("%.0f", 10 * log(x) / log(10)) : "-" }
    $1 == "BSS" { flush(); inbss = 1; n++; ht = ""; ds = ""; fc = ""; sig = ""; next }
    $1 == "freq:" && $2 ~ /^[0-9]+$/ {
        f = $2 + 0
        fc = ""
        if (f == 2484) fc = 14
        else if (f >= 2412 && f <= 2472 && (f - 2407) % 5 == 0) fc = (f - 2407) / 5
    }
    $1 == "signal:" && $3 == "dBm" { v = int($2); if (v >= -120 && v <= 0) sig = v }
    $1 == "DS" && $2 == "Parameter" && $3 == "set:" && $4 == "channel" && $5 ~ /^[0-9]+$/ { ds = $5 + 0 }
    $1 == "*" && $2 == "primary" && $3 == "channel:" && $4 ~ /^[0-9]+$/ { ht = $4 + 0 }
    $0 == "scan aborted!" { aborted = 1 }
    END {
        flush()
        if (!n) { print (aborted ? "aborted" : "empty"); exit }
        # (no "name (" in a concatenation: BusyBox 1.19 awk reads it as a call)
        for (c = 1; c <= 13; c++) {
            a = sprintf("%s%s%d", a, c > 1 ? "," : "", aps[c])
            t = sprintf("%s%s%s", t, c > 1 ? "," : "", (c in top) ? top[c] : "-")
        }
        w = 6
        for (k = 1; k <= 11; k += 10)
            if (score[6] > 0 && score[k] * exp(0.6 * log(10)) <= score[6] && (w == 6 || score[k] < score[w])) w = k
        printf "n=%d aps=%s top=%s score=%s/%s/%s would=%d\n", n, a, t, db(score[1]), db(score[6]), db(score[11]), w
    }'
}

# The regulatory country and how the kernel marks channels 12 and 13, from
# "iw reg get", a line "@phy", then "iw phy" (a failed command: "@reg n/a" or "@phy n/a"),
# each marker after an empty line (skipped).
reg_summary() {
    awk '
    NF == 0 { next }
    $0 == "@phy" { phy = 1; next }
    $1 == "@reg" { a2 = "n/a" }
    $1 == "@phy" { c[12] = c[13] = "n/a" }
    !phy && $1 == "country" && $2 ~ /^[0-9A-Z][0-9A-Z]:$/ { a2 = substr($2, 1, 2) }
    phy && $1 == "*" && $3 == "MHz" && ($4 == "[12]" || $4 == "[13]") {
        f = ""
        if (index($0, "(disabled)")) f = "disabled"
        else {
            if (index($0, "passive scanning")) f = "passive"
            if (index($0, "no IBSS")) f = f == "" ? "noibss" : f "+noibss"
            if (index($0, "radar detection")) f = f == "" ? "radar" : f "+radar"
            if (f == "") f = "on"
        }
        c[substr($4, 2, 2) + 0] = f
    }
    END {
        printf "alpha2=%s ch12=%s ch13=%s\n", (a2 == "" ? "-" : a2), ((12 in c) ? c[12] : "-"), ((13 in c) ? c[13] : "-")
    }'
}

# Read before the scan: a beacon heard on 12 or 13 can lift their passive flag (cfg80211 beacon hints).
radio_reg() {
    now; reg_from=$now_ms
    # (a failed command's lines, if any, come before its n/a line, which then wins in the summary;
    # each marker starts a line of its own: output cut without a final newline must not swallow it)
    reg_row=$({ iw reg get 2>/dev/null || printf '\n@reg n/a\n'; printf '\n@phy\n'
        iw phy 2>/dev/null || printf '\n@phy n/a\n'; } | reg_summary) || reg_row=
    now; reg_to=$now_ms
    reg_ms=-; [ -z "$reg_from" ] || [ -z "$reg_to" ] || reg_ms=$((reg_to - reg_from))
    log "radio_reg ${reg_row:-n/a} ms=$reg_ms"
}

# One scan, 3 s at most in all (the car's timeout applet kills iw; 137): the
# channel study expected 0.6-0.9 s; the row's ms= shows the car's time with
# Bluetooth active, and every start pays it before the radio starts. wlan0
# is up, managed and idle here and stays so: the scan changes no interface
# type, flag, address or route that preflight or the readiness checks read. A
# scan the kernel still runs after a timeout is cancelled by hostapd's own type
# change (stock mac80211: ieee80211_if_change_type -> ieee80211_do_stop ->
# ieee80211_scan_cancel -> the driver's wl1271_op_cancel_hw_scan).
# The scan is a measurement and must never be the reason a start fails twice. It has no
# record of its own: on a tuned start the try mark is on flash before it (one commit for the
# whole window), so a CMU that dies in the scan counts as an unfinished tuned start, and the
# plain recovery start after it does not scan. After a second one the unit stays plain and
# never scans again until INSTALL: the row says so. A tuned start whose mark could not be
# written (it falls back to plain) does not scan either. A start plain for a stable reason
# (the refusal record) scans without a mark, as before 7a5cdf1.
radio_scan() {
    scan_from=; scan_to=; scan_ms=-
    case $reason in
        tuned-unfinished) scan_why=skipped-after-unfinished; [ "$unfinished" -lt 2 ] || scan_why=skipped-unfinished-twice;;
        no-try-record) scan_why=no-mark;;
        *) scan_why=;;
    esac
    if [ -n "$scan_why" ]; then log "radio_scan n/a why=$scan_why ms=-"; return 0; fi
    now; scan_from=$now_ms
    scan_out=$(busybox timeout -t 3 -s KILL iw dev wlan0 scan 2>/dev/null 8>&- 9>&-); scan_rc=$?
    now; scan_to=$now_ms
    [ -z "$scan_from" ] || [ -z "$scan_to" ] || scan_ms=$((scan_to - scan_from))
    if [ "$scan_rc" = 137 ]; then scan_row='n/a why=timeout'
    elif [ "$scan_rc" != 0 ]; then scan_row='n/a why=exit'
    else
        scan_row=$(printf '%s\n' "$scan_out" | scan_summary) || scan_row=
        case $scan_row in n=*) ;; aborted) scan_row='n/a why=aborted';; *) scan_row='n/a why=empty';; esac
    fi
    scan_out=
    log "radio_scan $scan_row ms=$scan_ms"
}

# Preflight's ownership facts are seconds old after radio_reg and radio_scan (up to
# about 3.5 s): re-read the ones the stock side changes when it takes wlan0 (its NMS
# as a station, hotspot or CarPlay; a station, AP or DHCP daemon; the interface type)
# before anything records ownership or changes networking, refusing as preflight
# does. About 9 processes (bus call, pidof, iw under the timeout applet, awk, grep):
# about 0.5 s on the car at 60 ms a spawn. An indeterminate bus answer goes on: the
# readiness check asks the BLM again before ready.
recheck_owner() {
    diag=preflight_evidence
    mode_query; [ "$?" != 1 ] || die "$why"
    if pidof hostapd wpa_supplicant udhcpd >/dev/null; then die 'an AP, station or DHCP daemon already owns networking'
    elif [ "$?" != 1 ]; then die 'cannot determine radio ownership'; fi
    kind=$(iw dev wlan0 info) || die 'cannot read wlan0 type'
    is_managed "$kind" || die 'wlan0 is not idle in managed mode'
    diag=
}

# Failure path only (opus-b F6): why hostapd did not reach ENABLED.
start_evidence() {
    log "hostapd raw_state=${raw_state:-none} status_rc=${status_rc:-none}"
    radio_evidence
    # (never a line that names the network: of the rows with "ssid" only the driver's fixed
    # ERROR rows stay, which carry no value and can be the reason itself; "bssid" rows stay)
    dmesg 2>/dev/null | grep -E 'wl1271|wl12xx|wlcore|cfg80211|mac80211|wlan0:|phy0:' |
        awk "$MASK_AWK"'tolower($0) !~ /(^|[^b])ssid/ || / ERROR / {mask_id(); print}' | tail -n 5 |
        while IFS= read -r line; do log "kernel $line"; done
}

start_child() {
    child=$1; shift
    # The child holds the session lock through journaling. Even if the parent
    # dies here, recovery sees a complete identity before it can obtain the lock.
    # Appending lets the guard cap the file on the RAM disk in place (adv1 C5).
    : > "$s/$child.log" || die "cannot create $child.log"
    sh -c 'p=$$; born=$(awk "{print \$22}" "/proc/$p/stat") || exit 1
        printf "%s %s\n" "$p" "$born" > "$1.tmp" && mv "$1.tmp" "$1" || exit 1
        shift; exec 9>&-; exec "$@"' sh "$s/$child.child" "$@" 8>&- >>"$s/$child.log" 2>&1 &
    started_pid=$!
    case $child in hostapd) host_pid=$started_pid;; dhcp) dhcp_pid=$started_pid;; esac
    # The journal is the child's first command: polled in tenths of a second for
    # about 3 s (whole seconds cost the car's start about 2 s; fractional sleep
    # runs on its BusyBox 1.19.2, stop_child uses it too).
    polls=0
    while [ "$polls" -lt 30 ]; do
        [ ! -s "$s/$child.child" ] || return 0
        kill -0 "$started_pid" 2>/dev/null || return 1
        sleep 0.1
        polls=$((polls+1))
    done
    [ -s "$s/$child.child" ] || {
        kill "$started_pid" 2>/dev/null || :
        die "could not journal $child"
    }
}

# 30 rounds, not 60: a round costs about 2.3 s on the car (about 60 ms a
# command at 70 s of uptime, v1.6.1's rows) and up to 5 s when hostapd does not
# answer, and the daemon ends a try after 180 s by "down", so the reason below
# must come first. A stop inside the wait (that limit, SAVE LOGS, TURN OFF)
# leaves the same evidence as a failure: without it a hostapd that runs but
# never enables would leave no row at all.
# Returns 1 when hostapd exited ($failed: the reason to die with) or a tuned
# hostapd never reported ENABLED; $fell: the reason a tuned start falls back.
start_ap() {
    ready_facts=no
    # A stop request since the last check (one during the ownership recheck, the address
    # and rules, or while a refused tuned hostapd was stopped) launches nothing (adv13b 1).
    [ ! -f "$s/stop" ] || { log "stopped before the radio start profile=$profile"; exit 0; }
    start_child hostapd hostapd "$s/hostapd.conf" || {
        failed="could not start hostapd, inspect $s/hostapd.log"; fell=tuned-exited; return 1; }
    # The same for a stop that came while hostapd journalled itself: no DHCP.
    [ ! -f "$s/stop" ] || { log "stopped before the DHCP start profile=$profile"; exit 0; }
    start_child dhcp udhcpd -f "$s/dhcp.conf" || die "could not start dhcp, inspect $s/dhcp.log"
    attempt=0
    while [ "$attempt" -lt "${WAA_AP_READY_ROUNDS:-30}" ]; do
        attempt=$((attempt+1))
        if [ -f "$s/stop" ]; then
            log "stopped while waiting for the AP: enabled=${enabled:-none} bssid=${bssid:-none} ip=${ip:-none} channel=${actual_chan:-none} freq=${freq:-none} dhcp=${dhcp:-none}"
            start_evidence
            exit 0
        fi
        if facts; then ready_facts=yes; return 0; fi
        sleep 1
        identity hostapd || { failed='hostapd exited during readiness'; fell=tuned-exited; return 1; }
        identity dhcp || die 'DHCP exited during readiness'
    done
    # The readiness check below names everything else (and a plain file that
    # never enabled): only a tuned or U-APSD hostapd that never enabled falls back.
    [ "$enabled" != yes ] && { [ "$profile" = tuned ] || arm_any; } || return 0
    fell="tuned-not-enabled state=$raw_state"
    return 1
}

same_request() {
    [ -f "$s/request" ] && read -r prior_channel prior_port prior_ip < "$s/request" &&
        [ "$prior_channel $prior_port ${prior_ip:-192.168.53.1}" = "$channel $port $ap_ip" ] || return 1
    have_ssid=no; have_key=no
    while IFS= read -r line; do
        case $line in "ssid=$ssid") have_ssid=yes;; "wpa_passphrase=$key") have_key=yes;; esac
    done < "$s/hostapd.conf"
    [ "$have_ssid/$have_key" = yes/yes ]
}

action=${1:-}
case $action in
    up)
        # The worker's first step: pre_ms on the "starting radio" row counts from here.
        now; worker_from=$now_ms
        [ "$#" = 3 ] || die 'usage: ap.sh up CHANNEL PORT < two-line-credentials'
        channel=$2; port=$3
        IFS= read -r ssid && { IFS= read -r key || [ -n "$key" ]; } || die 'expected SSID and passphrase on stdin'
        # The credentials file is stdin: no child may inherit it (opus-a F7).
        exec 0</dev/null
        validate || exit 1;;
    down|status|chsw) [ "$#" = 1 ] || die 'unexpected arguments';;
    *) die 'usage: ap.sh up CHANNEL PORT | down | status | chsw';;
esac
if [ ! -d "$s" ]; then mkdir -m 700 "$s" 2>/dev/null || [ -d "$s" ] || die 'cannot create private run directory'; fi
[ ! -L "$s" ] && [ "$(stat -c '%u:%a' "$s")" = "$(id -u):700" ] || die 'unsafe run directory owner or permissions'
if [ "$action" = status ]; then
    status; exit $?
fi
# Lock-free like status: it runs beside the supervisor, before the daemon's "down".
if [ "$action" = chsw ]; then
    chsw_probe; exit 0
fi
# Serialize admitting a worker and requesting stop. The second lock lasts
# for the radio session, including cleanup. A crashed worker releases it.
exec 8>"$s/control.lock" 9>"$s/session.lock"
flock -n 8 || die 'another control request is in progress'
if [ "$action" = down ]; then
    if ! flock -n 9; then
        stop_at=$(uptime_ms) || stop_at=
        printf '%s\n' "$stop_at" > "$s/stop" || die 'cannot signal supervisor'
        waited=0
        while [ "$waited" -lt "$down_wait" ]; do sleep 1; waited=$((waited+1)); flock -n 9 && break; done
        flock -n 9 || die 'timed out waiting for supervisor'
    fi
    rm -f "$s/stop" || die 'could not clear stop marker'
    cleanup || die 'cleanup incomplete, retry down'
    rm -f "$s/session" || die 'could not clear session marker'
    exit 0
fi
if ! flock -n 9; then
    if same_request && [ ! -f "$s/stop" ]; then status || :; exit 0; fi
    die 'a different or stopping AP session holds wlan0'
fi
rm -f "$s/stop" || die 'could not clear stop marker'
requested_channel=$channel; requested_port=$port; requested_ip=$ap_ip
cleanup || die 'previous session needs cleanup'
channel=$requested_channel; port=$requested_port
set_network "$requested_ip" || exit 1
printf '%s %s %s\n' "$channel" "$port" "$ap_ip" > "$s/request" || die 'cannot journal AP request'
report_exit() {
    [ -n "$2" ] || return 0
    # wait is only for a child of this shell which has already exited.
    if ! kill -0 "$2" 2>/dev/null || [ "$(awk '{print $3}' "/proc/$2/stat" 2>/dev/null)" = Z ]; then
        wait "$2"; status_code=$?
        log "$1 exited status=$status_code"
    fi
}
# The try mark stands for "the CMU did not survive a tuned start". This trap
# running at all proves the opposite for the worker that made it: the mark goes
# whatever the exit status (a stop request, a DHCP or readiness fault, a failed
# release), as long as the tuned file is still in force. Kept: an inherited mark,
# and a tuned try that already failed and fell back to plain (profile=plain; the
# refusal record, or the mark as its stand-in when that record could not be
# written). A tuned file that keeps hostapd from ENABLED or makes it exit is
# that fallback (start_ap's $fell), never this clear; a readiness failure with
# hostapd ENABLED is the address, DHCP, channel, firewall or BLM, which the
# tuned lines (DTIM, rates, TXOP) do not touch. A SIGKILL or an ignition-off
# runs no trap: see the count at the choice below.
made_try=no
finish() { rc=$?; trap - EXIT
    stop_seen=no; [ ! -f "$s/stop" ] || stop_seen=yes
    report_exit hostapd "${host_pid:-}"
    report_exit dhcp "${dhcp_pid:-}"
    cleanup "$rc" || { error 'cleanup incomplete, retry down'; rc=1; }
    if [ "$made_try/${profile:-}" = yes/tuned ] && [ -e "$tried" ] && rm -f "$tried" 2>/dev/null; then
        if [ "$rc/$stop_seen" = 0/yes ]; then log 'hostapd_config try=cleared reason=stopped'
        else log "hostapd_config try=cleared reason=exit rc=$rc"; fi
    fi
    exit "$rc"; }
trap finish EXIT
trap 'touch "$s/stop"' HUP INT TERM
# A unit whose radio refused the tuned lines once (and then ran the plain
# file) keeps the plain file: the record sits in the daemon's state directory,
# which survives reboots, so a refusing unit does not pay the retry each start.
refused=${WAA_STATE:-/data_persist/waa}/ap-tuned-refused
# The tuned file and the neighbour scan are new at the radio start, and a CMU that died inside that
# start would die there at every start (nothing reports it, and the stick's screen may come too late to
# turn wireless off). So a mark goes to flash before a tuned start's scan and is removed once the AP is
# ready: a start that finds it left behind uses the plain file, the configuration the car has run, and
# no scan.
tried=${WAA_STATE:-/data_persist/waa}/ap-tuned-try
# Every ap-* file in the state directory is a start record of this script: INSTALL forgets them
# all (aa-dr/packaging/common.sh provision_waa_state).
# The mark holds the number of tuned starts in a row that did not finish ("1", "2";
# empty or unreadable counts 1). A plain start that reaches ready after the first
# writes "1 retry": the next start tries tuned once more (tuned-retry, writing
# "2"), so one SIGKILL or ignition-off does not turn tuned off until INSTALL. At 2
# it stays plain until INSTALL removes the mark: at most two such starts, no loop.
# What the choice saw, for the start row (a SAVE LOGS shows why a start is plain).
had_mark=0; had_refused=0; unfinished=0; mark_word=; retry=no
if [ -e "$tried" ] && [ ! -d "$tried" ]; then
    had_mark=1
    { read -r unfinished mark_word < "$tried"; } 2>/dev/null || :
    case $unfinished in
        0) had_mark=0; mark_word=;;   # cleared (a retry's retired 2 that a power cut brought back)
        ''|*[!0-9]*) unfinished=1;;
    esac
    [ "$mark_word" != retry ] || [ "$unfinished" -ge 2 ] || retry=yes
fi
[ ! -f "$refused" ] || had_refused=1
if [ -f "$refused" ]; then profile=plain; reason=remembered
elif [ "$retry" = yes ]; then profile=tuned; reason=tuned-retry
elif [ "$had_mark" = 1 ]; then profile=plain; reason=tuned-unfinished
else profile=tuned; reason=first-choice; fi
# The arms of this start (README "Challenger parts in the AP start"): the daemon passes them (daemon/arm.c) in WAA_AP_ARM:
# b adds the U-APSD line, c says the requested channel (1: challenger N1) is an arm that falls back to 6. Not on a recovery
# start (the last tuned start did not finish): that start runs what the car has run. The row tells the daemon,
# which counts the start as A.
arm=a; arm_ch=no
case ${WAA_AP_ARM:-a} in *b*) arm=b;; esac
case ${WAA_AP_ARM:-a} in *c*) [ "$channel" = 6 ] || arm_ch=yes;; esac
arm_any() { [ "$arm" = b ] || [ "$arm_ch" = yes ]; }
arm_letters=
[ "$arm" != b ] || arm_letters=b
[ "$arm_ch" != yes ] || arm_letters=${arm_letters}c
# Back to A within this start: the U-APSD line out, channel 6 (the request journal follows).
arms_off() {
    if [ "$arm" = b ]; then arm_off || return 1; arm=a; fi
    if [ "$arm_ch" = yes ]; then
        channel=6; arm_ch=no
        chan_config 6 && printf '%s %s %s\n' "$channel" "$port" "$ap_ip" > "$s/request" || return 1
    fi
}
write_configs "$profile" || die 'cannot write private AP configuration'
if [ "$reason" = tuned-unfinished ] && arm_any; then
    arms_off || die 'cannot write private AP configuration'
    log 'radio_arm applied=a why=recovery'
fi
unset key
: > "$s/leases" || die 'cannot create lease file'
flock -u 8 || die 'cannot release control lock'
preflight
[ ! -f "$s/stop" ] || exit 0
diag=
# The try mark of a tuned start, before radio_reg and the scan: one flash commit (durable) covers
# the scan, the ownership recheck, the address and rules and the tuned hostapd.
mark_ms=-
if [ "$profile" = tuned ]; then
    now; mark_from=$now_ms
    durable "$tried" "$((unfinished + 1))"; mark_rc=$?
    [ ! -f "$tried" ] || made_try=yes
    now; mark_to=$now_ms
    [ -z "$mark_from" ] || [ -z "$mark_to" ] || mark_ms=$((mark_to - mark_from))
    if [ "$mark_rc" != 0 ]; then
        # A failed write can leave the file (ENOSPC after the truncation, an fsync error after
        # the text): not a mark of this start; a leftover 2 would keep later starts plain (adv14c O1).
        made_try=no
        if [ -f "$tried" ]; then
            if rm -f "$tried" 2>/dev/null; then log 'hostapd_config try=cleared reason=write-failed'
            else log 'hostapd_config try=left reason=write-failed'; fi
        fi
        plain_config || die 'cannot write private AP configuration'   # no durable mark, no tuned try
        profile=plain; reason=no-try-record
        if arm_any; then   # nor an arm, which the mark covers too
            arms_off || die 'cannot write private AP configuration'
            log 'radio_arm applied=a why=no-try-record'
        fi
    fi
fi
radio_reg
# No radio action after a stop request; the scan ends before the address and the
# firewall, outside the window start_ap checks (its own check).
[ ! -f "$s/stop" ] || exit 0
radio_scan
[ ! -f "$s/stop" ] || exit 0
recheck_owner
radio_memory
cat "$sys/address" > "$s/station.mac" || die 'cannot record the station MAC'
touch "$s/address.owned" && ip addr add "$ap_ip/24" dev wlan0 || die 'cannot assign AP IPv4'
add_rules || exit 1
now; radio_from=$now_ms
# pre_ms: the worker's first step to here (preflight, the try mark's write, radio_reg, radio_scan,
# the recheck, the address and rules); start_ms on the ready row counts from here. Their sum is
# the worker's time to ready.
pre_ms=-; [ -z "$worker_from" ] || [ -z "$radio_from" ] || pre_ms=$((radio_from - worker_from))
log "starting radio at uptime $now_up pre_ms=$pre_ms tuned_mark=$had_mark refused=$had_refused"
diag=start_evidence
# The last hostapd_config row before "ready" names the file in force.
log "hostapd_config profile=$profile reason=$reason"
fallen=no
start_ap || fallen=yes
if [ "$fallen" = yes ] && arm_any; then
    # The arms' own same-start fallback first (README "Challenger parts in the AP start"): the same profile without the
    # U-APSD line, on channel 6. The row makes the daemon retire those factors for good; the tuned lines are not
    # blamed (no refusal record). Stopped like the tuned fallback below: no station can be joined to an AP that
    # exited or never enabled.
    report_exit hostapd "${host_pid:-}"
    start_evidence
    stop_child dhcp && stop_child hostapd 8 || die 'could not stop the AP of the arm'
    arms_off || die 'cannot write private AP configuration'
    log "radio_arm abandoned=$arm_letters why=${fell#tuned-}"
    fallen=no
    start_ap || fallen=yes
fi
if [ "$fallen" = yes ]; then
    [ "$profile" = tuned ] || die "$failed"
    # Same-start fallback, once. No station can be joined to an AP that exited
    # or never enabled, so the plain stop order (no drain) is safe here.
    report_exit hostapd "${host_pid:-}"
    start_evidence
    stop_child dhcp && stop_child hostapd 8 || die 'could not stop the tuned AP'
    plain_config || die 'cannot write private AP configuration'
    profile=plain
    log "hostapd_config profile=plain reason=$fell"
    start_ap || die "$failed"
fi
# (facts just ended start_ap's wait: not read again, 1-2 s of spawns on the car)
[ "$(blm_owner)" = "$owner" ] && { [ "$ready_facts" = yes ] || facts; } && idle_mode ||
    die "readiness failed: enabled=$enabled bssid=$bssid ip=$ip channel=$actual_chan freq=$freq dhcp=$dhcp (check firewall/NMS if all ready)"
# Remembered only once the plain file has proved itself on this start.
keep_try=no
case $profile/$reason in plain/first-choice|plain/tuned-retry)
    if durable "$refused" "$fell"; then
        log 'hostapd_config remembered=plain'
    else
        # The try mark is then the only record of the refusal (adv13b finding 2):
        # it stays, at 2 (no retry), so no later start tries the refused file again.
        keep_try=yes
        durable "$tried" 2 || :
        log 'hostapd_config remembered=no'
    fi;;
esac
# This start survived its tuned try (as tuned, or as its recorded plain fallback): the mark goes.
# First choice: no flush, a removal lost in a power cut brings back 1 and costs one plain start.
# A retry flushes "0" (cleared, read as no mark) over its 2 first: a lost unlink would bring back
# 2, plain and no scan until INSTALL (adv14c A1). If that write fails, the row says a cut can.
case $reason/$keep_try in tuned-retry/no)
    durable "$tried" 0 || log 'hostapd_config try=clear-unflushed unfinished=2';; esac
case $reason/$keep_try in first-choice/no|tuned-retry/no) rm -f "$tried" 2>/dev/null || :;; esac
# A plain start after an unfinished tuned one reached ready: after the first, the next start
# may try tuned once more; after the second, plain stays. No flush: a lost write costs one
# more plain start (an empty mark counts 1 and never lifts the count).
if [ "$reason" = tuned-unfinished ]; then
    if [ "$unfinished" -lt 2 ] && { printf '%s retry\n' "$unfinished" > "$tried"; } 2>/dev/null; then
        log "hostapd_config try=retry-next unfinished=$unfinished"
    else
        log "hostapd_config try=kept unfinished=$unfinished"
    fi
fi
diag=
# rto_min (fps-20261123 A2): a lost CMU->phone segment (a video acknowledgement) waits for the retransmission timer, at least
# 200 ms, and the phone's video waits with it. This subnet's route gets a 100 ms floor; not lower:
# the phone dozes up to one beacon interval (~102 ms). The connected route exists once hostapd has
# the interface up; the same proto/scope/src keep it the route the address removal deletes, so
# "down" has nothing to undo. Ignored on failure. The car's /bin/ip is iproute2-ss120105 (tests).
if ip route change "$subnet" dev wlan0 proto kernel scope link src "$ap_ip" rto_min 100ms; then
    log 'tcp_tune rto_min=ok'
else
    log "tcp_tune rto_min=failed rc=$?"
fi
born=$(awk '{print $22}' "/proc/$$/stat") || die 'cannot identify supervisor'
printf '%s %s %s\n' "$owner" "$$" "$born" > "$s/ready.tmp" && mv "$s/ready.tmp" "$s/ready" || die 'cannot mark AP ready'
now; ready_to=$now_ms
start_ms=-; [ -z "$radio_from" ] || [ -z "$ready_to" ] || start_ms=$((ready_to - radio_from))
be=0; [ "$profile" != tuned ] || be=$txop_be   # the phone's best-effort TXOP this AP advertises
# hostapd's low-ack rule: on the driver's report of a station after 100 failed frames hostapd may
# disassociate it ("disconnected due to excessive missing ACKs"), a liveness rule inside the receiver's
# tolerance. The stock hostapd 2.6 accepts disassoc_low_ack and its default is 0 (off): its BSS defaults
# leave the field of the zero-allocated configuration alone, and the low-ack handler tests that field
# before it disassociates. Both profiles pin the stock default; the row names the value in force.
low_ack=$(sed -n 's/^disassoc_low_ack=//p' "$s/hostapd.conf" 2>/dev/null); [ -n "$low_ack" ] || low_ack=0
ua=0; [ "$arm" != b ] || ua=1   # the U-APSD line in force (arm B)
log "ready at uptime $now_up, bssid=$bssid ip=$ip channel=$actual_chan start_ms=$start_ms mark_ms=$mark_ms txop_be=$be low_ack=$low_ack uapsd=$ua"
if [ -n "${WAA_GUARD:-}" ]; then
    # In daemon mode this single long-lived native guard performs no periodic forks.
    read -r dhcp_pid unused < "$s/dhcp.child" || die 'missing DHCP identity'
    "$WAA_GUARD" --ap-guard "$s" "$owner" "$bssid" "$freq" "$dhcp_pid" &
    guard_pid=$!
    wait "$guard_pid"
    guard_rc=$?
    # A signal interrupts wait, runs the stop trap, and the guard observes stop.
    if [ -f "$s/stop" ]; then wait "$guard_pid" 2>/dev/null || :; exit 0; fi
    exit "$guard_rc"
fi
unknown=0
while [ ! -f "$s/stop" ]; do
    sleep "${WAA_AP_CHECK_SECONDS:-12}"
    [ ! -f "$s/stop" ] || break
    if current=$(blm_owner); then
        [ "$current" = "$owner" ] || die 'BLM owner changed, releasing AP'
        idle_mode; mode_rc=$?
        [ "$mode_rc" != 1 ] || die 'NMS took wlan0, releasing AP'
    else
        mode_rc=2
    fi
    if [ "$mode_rc" = 0 ]; then unknown=0; else unknown=$((unknown+1)); fi
    [ "$unknown" -lt 3 ] || die 'three consecutive unknown NMS samples'
    facts || die 'lost AP, DHCP, address or firewall'
done
