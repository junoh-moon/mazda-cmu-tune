#!/bin/sh
# Run "up" in a background job, with SSID and passphrase on two lines of stdin.
set -u
case $0 in */*) script_dir=${0%/*};; *) script_dir=.;; esac
here=$(CDPATH='' cd "${script_dir:-/}" && pwd) || exit 1
. "$here/lib.sh" || exit 1
var=${WAA_VAR_RUN:-/var/run}
s=${WAA_AP_RUN:-$var/waa-ap}
sys=${WAA_WLAN_SYS:-/sys/class/net/wlan0}
net=${WAA_PROC_NET:-/proc/net}

# A failure path can name an evidence function to run before exiting.
diag=
die() { error "$*"; [ -z "$diag" ] || "$diag"; exit 1; }
log() { printf 'waa-ap: %s\n' "$*" >&2; }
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
    # Both callers capture stdout in a subshell. Export there so stock ash
    # passes the address through the bounded() function to dbus-send.
    export DBUS_SYSTEM_BUS_ADDRESS=unix:path=/tmp/dbus_service_socket
    bounded dbus-send --system --print-reply --reply-timeout=1000 "$@"
}

blm_owner() {
    reply=$(service_call --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.GetNameOwner string:com.jci.blm_nms) || return 1
    while read -r type value rest; do
        [ "$type" = string ] || continue
        case $value in '":'[0-9]*.[0-9]*'"') ;; *) continue;; esac
        value=${value#\"}; value=${value%\"}
        case ${value#:} in *[!0-9.]*|*.*.*) continue;; esac
        printf '%s\n' "$value"
        return 0
    done <<REPLY
$reply
REPLY
    return 1
}

# Silent query: 0 idle, 1 NMS uses wlan0, 2 indeterminate ($why, raw $mode_reply).
mode_query() {
    mode_diag=unavailable
    mode_reply=$(service_call --dest=com.jci.blm_nms /com/jci/blm_nms \
        com.jci.blm_nms.WIFI_GetMode int32:100) || { mode_diag="unavailable rc=$?"; why='BLM mode query failed'; return 2; }
    modes=; sep=; mode_diag='method return'
    while read -r type value rest; do
        [ "$type" = int32 ] || continue
        case $value in -9997|0|1|2) ;; *) value=unknown;; esac
        modes=$modes$sep$value
        mode_diag="$mode_diag int32 $value"
        sep='
'
    done <<REPLY
$mode_reply
REPLY
    case $modes in
        "-9997
0") why='wireless adapter unavailable (WIFI_GetMode -9997, 0)'; return 2;;
        "0
0") return 0;;
        "0
1"|"0
2") why='NMS is using wlan0'; return 1;;
        *) why='indeterminate BLM mode'; return 2;;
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

# The stat comm field can contain spaces. Start ticks are field 22 after its
# closing parenthesis, and an exited supervisor cannot vouch for readiness.
proc_start() {
    { IFS= read -r proc_line < "/proc/$1/stat"; } 2>/dev/null || return 1
    set -- ${proc_line##*) }
    [ "$#" -ge 20 ] && [ "$1" != Z ] || return 1
    proc_parent=$2
    proc_born=${20}
}

# Each child has a private config argument. Verify its proc start time as well
# before treating a saved PID as ours after an interruption.
identity() {
    [ -r "$s/$1.child" ] && read -r pid born < "$s/$1.child" || return 1
    case $pid in ''|*[!0-9]*|0|1) return 1;; esac
    proc_start "$pid" && [ "$proc_born" = "$born" ] || return 1
    # A just-forked child may still have this shell's argv. Only its parent
    # may stop it in that gap, with both its forked PID and journal verified.
    if [ "${2:-}" = stop ] && [ "$proc_parent" = "$$" ]; then
        case $1/$pid in hostapd/"${host_pid:-}"|dhcp/"${dhcp_pid:-}") return 0;; esac
    fi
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
read_beacon() {
    bssid=unknown; actual_chan=unknown; freq=unknown; enabled=no; raw_state=none
    info=$(bounded hostapd_cli -p "$s/control" -i wlan0 status); status_rc=$?
    [ "$status_rc" = 0 ] || return 1
    # Fields belong to the single BSS actually installed by hostapd.
    while IFS= read -r field; do
        case $field in
            state=ENABLED) raw_state=ENABLED; enabled=yes;;
            state=UNINITIALIZED|state=DISABLED|state=COUNTRY_UPDATE|state=ACS|state=HT_SCAN|state=DFS)
                raw_state=${field#*=};;
            state=*) raw_state=unknown;;
            bssid\[0\]=*) bssid=${field#*=};;
            channel=*) actual_chan=${field#*=};;
            freq=*) freq=${field#*=};;
        esac
    done <<STATUS
$info
STATUS
    [ "$enabled" = yes ]
}

facts() {
    ip=unknown; dhcp=down
    bssid=unknown; actual_chan=unknown; freq=unknown; enabled=no; raw_state=none
    identity hostapd && read_beacon
    if [ "${1:-}" = start ]; then
        [ "$enabled" = yes ] || return 1
        if [ -z "$enabled_up" ]; then now; enabled_up=$now_up; fi
        facts_rounds=$((facts_rounds+1))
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
            case $supervisor in ''|*[!0-9]*|0|1) false;; *) true;; esac &&
            proc_start "$supervisor" && [ "$proc_born" = "$born" ] &&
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
    if identity "$child" stop; then
        kill -TERM "$pid" || { identity "$child" stop && return 1; }
        stop_end=$(($(uptime_ms) + ${2:-3} * 1000))
        while identity "$child" stop && [ "$(uptime_ms)" -lt "$stop_end" ]; do sleep 0.2; done
        if identity "$child" stop; then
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

# "down" waits this long for the supervisor's lock after its stop request (whose time it
# writes into the stop file): the teardown at its documented worst (with the phone, both rules
# and the address about 23 bounded calls and 22 s) and 10 s of margin.
# The daemon bounds "down" at 37 s (waa/daemon/ap.c: this wait, ap.sh's start and its own
# cleanup); stop_waa.sh gives a lone "down" 45 s, the daemon's stop entry 100 s and the
# daemon's exit 120 s (tests/teardown.py checks the order and at least 5 s of margin).
down_wait=32

# $1: the supervisor's exit status, from its EXIT trap only ("down" and the
# start of "up" give none).
cleanup() {
    [ -f "$s/request" ] || return 0
    read -r channel port saved_ip < "$s/request" && set_network "${saved_ip:-192.168.53.1}" || return 1
    rm -f "$s/ready" "$s/marker.wait" "$s/carrier.wait" || return 1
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
    rm -f "$s/station.mac" "$s/address.owned" "$s/hostapd.conf" "$s/hostapd.plain" "$s/dhcp.conf" "$s/dhcp.life" "$s/dhcp.control" "$s/leases" "$s/leases.tmp" \
        "$s/hostapd.start" "$s/dhcp.start" "$s/hostapd.child.tmp" "$s/dhcp.child.tmp" \
        "$s/udhcpd.pid" "$s/stop" "$s/session" "$s/request" "$s/guard.child" || return 1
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
    log "preflight blm owner=${owner:-none} reply=${mode_diag:-none}"
    radio_evidence
}
radio_evidence() {
    info=$(iw dev wlan0 info 2>&1); rc=$?
    iface_type=unknown
    while read -r field value rest; do
        [ "$field" = type ] || continue
        case $value in managed|AP|monitor|P2P-device) iface_type=$value;; esac
    done <<IW_INFO
$info
IW_INFO
    log "iw dev wlan0 info rc=$rc: Interface wlan0 type $iface_type"
    log "uptime $(uptime_s)"
}

stock_marker_ready() { [ -f "$marker" ]; }

# Publish the waiter's PID only after arming USR1. Check the condition on
# both sides of the sleep launch, in case the edge races its PID assignment.
# A trapped signal interrupts ash's wait even if the child is still alive.
wake_radio_tick() {
    if [ -n "$radio_sleep" ] && "$1"; then
        # Before exec, stock ash's timer can still catch the supervisor's
        # TERM and sleep the full second. This PID is our own fallback sleep.
        kill -KILL "$radio_sleep" 2>/dev/null || :
    fi
}

wait_radio_tick() {
    "$1" && return 0
    sleep 1 8>&- 9>&- &
    radio_sleep=$!
    wake_radio_tick "$1"
    wait "$radio_sleep" || wait "$radio_sleep" || :
    radio_sleep=
}

# The worker starts at ~25 s of uptime and the BLM reaches STARTED at 37-42 s
# (adv1 fable-b F2): an indeterminate answer is retried inside the 60 s boot
# grace; only "NMS is using wlan0" is a definite refusal.
preflight() {
    elapsed=0; owner=; mode_reply=; why=
    marker_up=; marker_polls=0; owner_rounds=0
    diag=preflight_evidence
    radio_sleep=; marker_waiting=no
    while :; do
        [ ! -f "$s/stop" ] || exit 0
        if markers; then
            if [ "$marker_waiting" = yes ]; then
                trap '' USR1
                : > "$s/marker.wait"
                marker_waiting=no
            fi
            if [ -z "$marker_up" ]; then now; marker_up=$now_up; fi
            owner_rounds=$((owner_rounds+1))
            if owner=$(blm_owner); then
                mode_query; mode_rc=$?
                if [ "$mode_rc" = 0 ]; then now; restore_up=$now_up; break; fi
                [ "$mode_rc" != 1 ] || die "$why"
            else
                owner=; why='cannot identify BLM owner'
            fi
        else
            marker_polls=$((marker_polls+1))
            why="stock network or BLM restore incomplete, missing:$missing"
        fi
        [ "$elapsed" -lt 60 ] || die "$why after 60 s"
        if [ -n "$missing" ]; then
            if [ "$marker_waiting" = no ]; then
                trap 'wake_radio_tick stock_marker_ready' USR1
                printf '%s\n' "$$" > "$s/marker.wait"
                marker_waiting=yes
            fi
            wait_radio_tick stock_marker_ready
        else
            sleep 1
        fi
        elapsed=$((elapsed+1))
    done
    if pidof hostapd wpa_supplicant udhcpd waa-dhcp >/dev/null; then die 'an AP, station or DHCP daemon already owns networking'
    elif [ "$?" != 1 ]; then die 'cannot determine radio ownership'; fi
    read -r flags < "$sys/flags" || die 'cannot read wlan0 flags'
    [ "$((flags & 1))" = 1 ] || die 'wlan0 is down'
    kind=$(iw dev wlan0 info) || die 'cannot read wlan0 type'
    is_managed "$kind" || die 'wlan0 is not idle in managed mode'
    ips=$(ip -o -4 addr show dev wlan0) || die 'cannot read wlan0 IPv4'
    [ -z "$ips" ] || die 'wlan0 already has an IPv4 address'
    for selector in root match; do
        routes=$(ip -4 route show table all "$selector" "$subnet") || die 'cannot check subnet routes'
        while IFS= read -r route; do
            case $route in ''|default[[:space:]]*) ;; *) die "$subnet overlaps a route";; esac
        done <<ROUTES
$routes
ROUTES
    done
    rules=$(iptables -S) || die 'cannot inspect stock firewall'
    dropping=no; carplay=no
    while IFS= read -r rule_line; do
        case $rule_line in '-P INPUT DROP') dropping=yes;; *wcp_packets*) carplay=yes;; esac
    done <<RULES
$rules
RULES
    [ "$dropping" = yes ] || die 'expected stock INPUT policy'
    [ "$carplay" = no ] || die 'wireless CarPlay firewall active'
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
    now; owner_up=$now_up
}

# Preflight's ownership facts can age while it checks the network or flushes the
# try mark. Re-read the NMS mode, other networking daemons and interface type
# before recording ownership or changing wlan0. An indeterminate bus answer
# goes on: the readiness check asks the BLM again before ready.
recheck_owner() {
    diag=preflight_evidence
    mode_query; [ "$?" != 1 ] || die "$why"
    if pidof hostapd wpa_supplicant udhcpd waa-dhcp >/dev/null; then die 'an AP, station or DHCP daemon already owns networking'
    elif [ "$?" != 1 ]; then die 'cannot determine radio ownership'; fi
    kind=$(iw dev wlan0 info) || die 'cannot read wlan0 type'
    is_managed "$kind" || die 'wlan0 is not idle in managed mode'
    diag=
}

# Failure path only (opus-b F6): why hostapd did not reach ENABLED.
start_evidence() {
    log "hostapd raw_state=${raw_state:-none} status_rc=${status_rc:-none} link_polls=${link_polls:-0} facts_rounds=${facts_rounds:-0}"
    radio_evidence
    # Kernel errors can include the rejected network name. Emit known labels
    # and a numeric kernel timestamp; unknown driver errors keep only their source.
    dmesg 2>/dev/null | awk '
        /wl1271|wl12xx|wlcore|cfg80211|mac80211|wlan0:|phy0:/ {
            event=""
            if (index($0, "wlcore: ERROR firmware boot failed")) event="wlcore: ERROR firmware boot failed"
            else if (index($0, "cfg80211: Calling CRDA")) event="cfg80211: Calling CRDA"
            else if (index($0, "wl12xx: ERROR No SSID in beacon!")) event="wl12xx: ERROR No SSID in beacon!"
            else if (index($0, "wl12xx: ERROR missing hidden SSID")) event="wl12xx: ERROR missing hidden SSID"
            else if (index($0, "wl12xx: ERROR got a null SSID")) event="wl12xx: ERROR got a null SSID"
            else if (index($0, "wlan0: new bssid")) event="wlan0: new bssid xx:xx:xx:xx:xx:xx"
            else if (/wl(core|12xx): (ERROR|WARNING) / || /wl(core|12xx): firmware booted/) {
                if (match($0, /wl(core|12xx): ERROR (ELP wakeup timeout|Tx stuck|command complete timeout|command timed out|failed to initiate cmd remove peer|SCAN failed)/))
                    event=substr($0, RSTART, RLENGTH)
                else if (match($0, /wl(core|12xx): (WARNING|firmware booted)/))
                    event=substr($0, RSTART, RLENGTH)
                else event="radio driver error"
            }
            else if (/ ERROR /) event="radio driver error"
            if (event != "") {
                ts=""
                if (match($0, /^\[ *[0-9]+\.[0-9]+\]/)) ts=substr($0, RSTART, RLENGTH) " "
                print ts event
            }
        }' | tail -n 5 | while IFS= read -r line; do log "kernel $line"; done
}

start_child() {
    child=$1; shift
    # Appending lets the guard cap the file on the RAM disk in place (adv1 C5).
    child_output=$s/$child.log
    : > "$child_output" || die "cannot create $child.log"
    # Stock udhcpd prints the leased address even without verbose output.
    if [ "$child" = dhcp ] && [ "$stock_dhcp_only" = yes ]; then child_output=/dev/null; fi
    # Open both ends first. The child takes a read-only descriptor before
    # dropping its copy of the writer. Loss of the parent then delivers EOF.
    exec 7<>"$s/$child.start" || die "cannot open $child start gate"
    sh -c 'IFS= read -r go <&6 && [ "$go" = go ] || exit 1
        exec 6<&- 9>&-; exec "$@"' sh "$@" 6<"$s/$child.start" 7>&- 8>&- </dev/null >>"$child_output" 2>&1 &
    started_pid=$!
    case $child in
        hostapd) host_pid=$started_pid; now; hostapd_up=$now_up;;
        dhcp) dhcp_pid=$started_pid;;
    esac
    # The launcher retains the session lock until it receives the grant.
    # The rename takes no writer with it, even if the supervisor dies in mv.
    { proc_start "$started_pid" &&
        printf '%s %s\n' "$started_pid" "$proc_born" > "$s/$child.child.tmp" &&
        mv "$s/$child.child.tmp" "$s/$child.child" 7>&- &&
        { [ -f "$s/stop" ] || printf 'go\n' >&7; }
    } || {
        exec 7>&-
        die "could not journal $child"
    }
    exec 7>&-
}

start_stop_check() {
    [ -f "$s/stop" ] || return 0
    log "stopped while waiting for the AP: enabled=${enabled:-none} bssid=${bssid:-none} ip=${ip:-none} channel=${actual_chan:-none} freq=${freq:-none} dhcp=${dhcp:-none}"
    start_evidence
    exit 0
}

fast_dhcp=no
stock_dhcp_only=no
start_dhcp() {
    if [ -n "${WAA_DHCP:-}" ] && [ -n "${WAA_GUARD:-}" ] && [ "$stock_dhcp_only" = no ]; then
        fast_dhcp=yes
        if { [ -p "$s/dhcp.life" ] && [ -p "$s/dhcp.control" ] ||
            mkfifo "$s/dhcp.life" "$s/dhcp.control"; } &&
            start_child dhcp "$WAA_DHCP" --ap-dhcp "$s/dhcp.conf" "$ap_ip"; then
            return 0
        fi
        dhcp_fallback startup
    else
        start_child dhcp udhcpd -f "$s/dhcp.conf"
    fi
}

dhcp_fallback() {
    [ "$fast_dhcp" = yes ] || return 1
    fast_dhcp=no
    stock_dhcp_only=yes
    start_stop_check
    stop_child dhcp || return 1
    # stop_child has confirmed the child is gone, or could not identify it at
    # all (the journal unreadable or damaged, a failed /proc read) and killed
    # nothing. Wait for the status only once the child is dead or a zombie,
    # bounded to about 1 s (20 x 0.05 s, fractional sleep works in the stock
    # 1.19.2 BusyBox): a death still finishing in the kernel (the guard's
    # POLLHUP wakes this fallback within milliseconds of the exit) hides from
    # the quick zombie check, and the row naming the child's exit code would
    # be lost. When the bound runs out on a child that is alive, say so and go
    # on to the stock replacement anyway: waiting would block the worker for
    # good, where master ended this case by itself. After the row the child
    # is killed when it is still this shell's own child (the /proc parent
    # check makes killing a process whose journal identity was lost safe:
    # only a pid this shell does not own is spared) and reaped, so no
    # unstopped native child keeps UDP 67 against the stock replacement's
    # bind.
    if [ -n "${dhcp_pid:-}" ]; then
        n=0
        while kill -0 "$dhcp_pid" 2>/dev/null && [ "$(awk '{print $3}' "/proc/$dhcp_pid/stat" 2>/dev/null)" != Z ] && [ "$n" -lt 20 ]; do sleep 0.05; n=$((n+1)); done
        if [ "$n" -lt 20 ]; then wait "$dhcp_pid"; log "dhcp exited status=$?"; else log 'dhcp exit unconfirmed'; [ "$(awk '{print $4}' "/proc/$dhcp_pid/stat" 2>/dev/null)" != "$$" ] || { kill -KILL "$dhcp_pid" 2>/dev/null; wait "$dhcp_pid"; }; fi
    fi
    # The guard's request names its cause in one word (hup: the lifetime FIFO
    # hung up, socket: the socket is definitely gone, unknown: three
    # unreadable samples in a row); a request without a word (an old guard)
    # and a startup fallback (the child exited before ready) stay readable on
    # the same row. No address or name goes into it.
    case $1 in
        startup) why=exit;;
        *)
            case ${2:-} in hup|socket|unknown) why=$2;; *) why=unknown;; esac;;
    esac
    log "dhcp_fallback phase=$1 why=$why"
    start_child dhcp udhcpd -f "$s/dhcp.conf"
}

carrier_ready() {
    carrier=
    { read -r carrier < "$sys/carrier"; } 2>/dev/null || :
    [ "$carrier" = 1 ]
}

# Start the ordinary readiness rounds at the carrier edge or after a single
# fallback tick. Those rounds alone query hostapd.
wait_link() {
    [ -e "$sys/carrier" ] || return 0
    for attempt in first second; do
        start_stop_check
        kill -0 "$host_pid" 2>/dev/null || return 0
        link_polls=$((link_polls+1))
        if carrier_ready; then
            now; carrier_up=$now_up
            return 0
        fi
        if [ "$attempt" = first ]; then
            trap 'wake_radio_tick carrier_ready' USR1
            printf '%s\n' "$$" > "$s/carrier.wait"
            wait_radio_tick carrier_ready
            trap '' USR1
            : > "$s/carrier.wait"
        fi
    done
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
    ready_facts=no; enabled_up=; carrier_up=; link_polls=0; facts_rounds=0
    enabled=no; raw_state=none
    # A stop request since the last check (one during the ownership recheck, the address
    # and rules, or while a refused tuned hostapd was stopped) launches nothing (adv13b 1).
    [ ! -f "$s/stop" ] || { log "stopped before the radio start profile=$profile"; exit 0; }
    start_child hostapd hostapd "$s/hostapd.conf" || {
        failed="could not start hostapd, inspect $s/hostapd.log"; fell=tuned-exited; return 1; }
    # The same for a stop during the hostapd journal handoff: no DHCP.
    [ ! -f "$s/stop" ] || { log "stopped before the DHCP start profile=$profile"; exit 0; }
    start_dhcp || die "could not start dhcp, inspect $s/dhcp.log"
    wait_link
    rounds=0
    while [ "$rounds" -lt "${WAA_AP_READY_ROUNDS:-30}" ]; do
        start_stop_check
        rounds=$((rounds+1))
        if facts start; then ready_facts=yes; return 0; fi
        if [ "$fast_dhcp" = yes ] && ! kill -0 "$dhcp_pid" 2>/dev/null; then
            dhcp_fallback startup || die 'could not start fallback DHCP'
        fi
        sleep 1
        identity hostapd || { failed='hostapd exited during readiness'; fell=tuned-exited; return 1; }
        identity dhcp || dhcp_fallback startup || die 'DHCP exited during readiness'
    done
    # The readiness check below names everything else (and a plain file that
    # never enabled): only a tuned hostapd that never enabled falls back.
    [ "$enabled" != yes ] && [ "$profile" = tuned ] || return 0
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
    down|status) [ "$#" = 1 ] || die 'unexpected arguments';;
    *) die 'usage: ap.sh up CHANNEL PORT | down | status';;
esac
if [ ! -d "$s" ]; then mkdir -m 700 "$s" 2>/dev/null || [ -d "$s" ] || die 'cannot create private run directory'; fi
[ ! -L "$s" ] && [ "$(stat -c '%u:%a' "$s")" = "$(id -u):700" ] || die 'unsafe run directory owner or permissions'
if [ "$action" = status ]; then
    status; exit $?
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
# If the CMU dies during a tuned start, the next boot must still be able to
# start wireless or reach the touch menu. One durable mark before the radio
# changes lets the next start recover with the plain configuration.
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
write_configs "$profile" || die 'cannot write private AP configuration'
unset key
proc_start "$$" || die 'cannot identify supervisor'
supervisor_born=$proc_born
: > "$s/leases" || die 'cannot create lease file'
set -- "$s/hostapd.start" "$s/dhcp.start"
if [ -n "${WAA_DHCP:-}" ] && [ -n "${WAA_GUARD:-}" ]; then
    set -- "$@" "$s/dhcp.life" "$s/dhcp.control"
fi
# start_dhcp handles a failure of the optional native DHCP FIFOs as usual.
mkfifo "$@" || { [ -p "$s/hostapd.start" ] && [ -p "$s/dhcp.start" ]; } || die 'cannot create child start gates'
flock -u 8 || die 'cannot release control lock'
preflight
[ ! -f "$s/stop" ] || exit 0
diag=
# One flash commit covers the final ownership recheck, address, rules and
# tuned hostapd through readiness. Keep the recheck after the flash write.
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
    fi
fi
# A stop during the flash write must end the start before wlan0 changes.
[ ! -f "$s/stop" ] || exit 0
radio_memory
recheck_owner
read -r station_mac < "$sys/address" &&
    printf '%s\n' "$station_mac" > "$s/station.mac" || die 'cannot record the station MAC'
: > "$s/address.owned" && ip addr add "$ap_ip/24" dev wlan0 || die 'cannot assign AP IPv4'
add_rules || exit 1
now; radio_from=$now_ms
# pre_ms runs from worker entry through admission, the try mark, address and
# rules. start_ms on the ready row counts from here.
pre_ms=-; [ -z "$worker_from" ] || [ -z "$radio_from" ] || pre_ms=$((radio_from - worker_from))
log "starting radio at uptime $now_up pre_ms=$pre_ms marker_up=${marker_up:--} restore_up=${restore_up:--} owner_up=${owner_up:--} marker_polls=$marker_polls owner_rounds=$owner_rounds tuned_mark=$had_mark refused=$had_refused"
diag=start_evidence
# The last hostapd_config row before "ready" names the file in force.
log "hostapd_config profile=$profile reason=$reason"
fallen=no
start_ap || fallen=yes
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
[ "$(blm_owner)" = "$owner" ] &&
    { [ "$ready_facts" = yes ] || facts start; } && idle_mode ||
    die "readiness failed: enabled=$enabled bssid=$bssid ip=$ip channel=$actual_chan freq=$freq dhcp=$dhcp (check firewall/NMS if all ready)"
now; facts_up=$now_up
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
# 2, plain until INSTALL (adv14c A1). If that write fails, the row says a cut can.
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
[ ! -f "$s/stop" ] || exit 0
write_ready() {
    {
        printf '%s %s %s\n' "$owner" "$$" "$supervisor_born" &&
        if read -r host_id < "$s/hostapd.child" && read -r dhcp_id < "$s/dhcp.child"; then
            printf 'v2 %s %s %s %s %s %s %s\n' "${facts_up:--}" "$ip" "$bssid" "$freq" "$dhcp" "$host_id" "$dhcp_id"
        fi
    } > "$s/ready.tmp" && mv "$s/ready.tmp" "$s/ready"
}
write_ready || die 'cannot mark AP ready'
now; ready_to=$now_ms
start_ms=-; [ -z "$radio_from" ] || [ -z "$ready_to" ] || start_ms=$((ready_to - radio_from))
be=0; [ "$profile" != tuned ] || be=$txop_be   # the phone's best-effort TXOP this AP advertises
# Both generated configurations pin disassoc_low_ack=0, the stock default.
# dhcp= names the serving child, so a SAVE LOGS can tell a native start from
# one that already fell back to the stock applet.
dhcp_path=stock
[ "$fast_dhcp" != yes ] || dhcp_path=native
log "ready at uptime $now_up, channel=$actual_chan dhcp=$dhcp_path start_ms=$start_ms mark_ms=$mark_ms txop_be=$be low_ack=0 uapsd=0 hostapd_up=${hostapd_up:--} carrier_up=${carrier_up:--} enabled_up=${enabled_up:--} facts_up=${facts_up:--} link_polls=$link_polls facts_rounds=$facts_rounds"
if [ -n "${WAA_GUARD:-}" ]; then
    # In daemon mode this single long-lived native guard performs no periodic forks.
    read -r dhcp_pid unused < "$s/dhcp.child" || die 'missing DHCP identity'
    guard_output=/dev/null
    [ "$fast_dhcp" != yes ] || guard_output=$s/dhcp.control
    WAA_DHCP_FAST="$fast_dhcp" "$WAA_GUARD" --ap-guard "$s" "$owner" "$bssid" "$freq" "$dhcp_pid" > "$guard_output" &
    guard_pid=$!
    if [ "$fast_dhcp" = yes ]; then
        # The guard's existing poll loop emits only a failure and its recovery.
        # A guard exit also closes the pipe and wakes this read.
        while IFS= read -r event; do
            [ ! -f "$s/stop" ] || break
            case $event in
                fallback*) dhcp_fallback running "${event#fallback }" || die 'could not start fallback DHCP';;
                ready)
                    if [ "$stock_dhcp_only" = yes ] && dhcp_live; then
                        # Preserve the original facts and their age.
                        write_ready || die 'cannot update DHCP identity'
                    fi;;
            esac
        done < "$s/dhcp.control"
    fi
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
