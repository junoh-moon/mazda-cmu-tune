#!/bin/sh
# Serialize with the launcher's last admission check, then join the daemon's
# lifetime flock. Its recovery children inherit that lock until they exit.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
validate_persist
umask 077
state=$persist/waa
run=$ROOT/var/run/waa-ap
shim=$ROOT/tmp/waa
timeout_result() { echo "waa_stop=timeout alive=$1"; exit 1; }
if [ ! -e "$state" ] && [ ! -L "$state" ]; then
    [ ! -e "$run" ] && [ ! -e "$BASE/waa" ] && [ ! -e "$shim/ctl" ] &&
        [ ! -L "$shim/ctl" ] || timeout_result state_missing
    echo waa_stop=not_running
    exit 0
fi
[ ! -L "$state" ] && [ -d "$state" ] || timeout_result unsafe_state
owner=$(id -u)
case "$(stat -c '%u:%a' "$state")" in "$owner":700|"$owner":[1-7]700) ;; *) timeout_result unsafe_state;; esac
for name in lock launch.lock; do
    [ ! -L "$state/$name" ] && { [ ! -e "$state/$name" ] || [ -f "$state/$name" ]; } || timeout_result "unsafe_$name"
done
case "$#:${1:-}" in
    0:) [ -n "$ROOT" ] || lock_mounts;;
    1:--menu-locked) ;; # export_logs already holds the mount/menu flock
    *) timeout_result arguments;;
esac
limit=120
[ -z "$ROOT" ] || limit=${MX5DR_FIXTURE_STOP_WAIT:-120}
elapsed=0
publish_stop() {
    if [ ! -e "$state/daemon.stop" ] && [ ! -L "$state/daemon.stop" ]; then
        (set -C; : > "$state/daemon.stop") || timeout_result fence
    fi
    sync || timeout_result fence_sync
}
wait_lock() {
    while ! flock -n "$1"; do
        result=stopped
        if [ "$elapsed" -ge "$limit" ]; then
            # A stalled launcher must still see the fence when it resumes.
            [ "$2" != launcher ] || publish_stop
            timeout_result "$2"
        fi
        sleep 1; elapsed=$((elapsed+1))
    done
}
result=not_running
exec 8>>"$state/launch.lock"
wait_lock 8 launcher
exec 7>>"$state/lock"
daemon_seen=no
if ! flock -n 7; then result=stopped; daemon_seen=yes; fi
publish_stop
cancel_ok=yes
waa_guard_exec
if [ -n "$waa_guard" ]; then
    answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-cancel) || cancel_ok=no
    case "$answer" in waa_cancel=absent|waa_cancel=revoked) ;; *) cancel_ok=no;; esac
elif [ -e "$BASE/guard/waa-arm" ] || [ -L "$BASE/guard/waa-arm" ]; then
    cancel_ok=no
fi
[ ! -e "$BASE/guard/waa-arm" ] && [ ! -L "$BASE/guard/waa-arm" ] || cancel_ok=no
wait_lock 7 daemon
# A dead daemon releases its flock, but its receiver can still own a session
# (or an arm waiting in the FIFO). The stop-only entry reconciles that writer.
ap=$BASE/waa/ap/ap.sh
verify_payload() {
    [ ! -L "$BASE" ] && [ ! -L "$BASE/waa" ] && [ ! -L "$BASE/waa/ap" ] &&
        [ -x "$ap" ] || timeout_result ap_helper
    manifest=$BASE/waa/payload.sha256
    [ -f "$manifest" ] && [ ! -L "$manifest" ] || timeout_result ap_manifest
    for member do
        file=$BASE/waa/$member
        [ -f "$file" ] && [ ! -L "$file" ] || timeout_result ap_helper
        want=$(awk -v n="$member" 'substr($0,65)=="  " n{print substr($0,1,64)}' "$manifest")
        have=$(hash "$file") && [ "$have" = "$want" ] || timeout_result ap_manifest
    done
}
if [ -e "$run" ] || [ -L "$run" ]; then
    [ -d "$run" ] && [ ! -L "$run" ] || timeout_result unsafe_ap_state
fi
# The daemon's exit snapshot of boot $1.
exit_snapshot() {
    awk -v head="waa-snapshot-v1 boot=$1" 'NR==1 && $0==head{ok++} NR==2 && $0=="event=exit"{ok++}
        END{exit !(ok==2 && $0=="[end]")}' "$state/volatile.snap"
}
# Nothing left to reconcile: no daemon ran at this call, no AP request, the
# receiver reports an idle, confirmed, untorn session and this boot's
# snapshot is the daemon's exit. Running --reconcile-stop again would only
# append rows after a verified export (SAVE LOGS, then REMOVE in one boot).
settled() {
    [ "$daemon_seen" = no ] && [ ! -e "$run/request" ] && [ ! -L "$run/request" ] || return 1
    [ -f "$shim/state" ] && [ ! -L "$shim/state" ] && [ -f "$state/volatile.snap" ] || return 1
    awk 'NR == 1 {for (i = 1; i <= NF; i++) {eq = index($i, "="); v[substr($i, 1, eq - 1)] = substr($i, eq + 1)}}
        END {exit !(NR == 1 && v["state"] == "idle" && v["cleanup"] == "confirmed" &&
            v["teardown"] == "0" && v["retired"] == "0")}' "$shim/state" || return 1
    now=$(cat "$ROOT/proc/sys/kernel/random/boot_id") || return 1
    exit_snapshot "$now"
}
# The car's "busybox timeout" leaves a watcher that inherits every open
# descriptor and outlives its command by up to a second. Holding the menu
# lock (9) it made the export that follows refuse with "Another installer or
# USB export is active" (car, v1.6.0); holding the lifetime lock (7) it reads
# as a running daemon. Neither command needs the three locks of this script.
if { [ -e "$shim/ctl" ] || [ -L "$shim/ctl" ]; } && ! settled; then
    verify_payload waa-daemon ap/ap.sh ap/lib.sh
    # Keep launch.lock and the durable stop fence across the lifetime-lock handoff.
    flock -u 7 || timeout_result daemon_lock
    WAA_DIR="$shim" WAA_STATE="$state" WAA_AP_RUN="$run" WAA_AP="$ap" \
        busybox timeout -t 100 -s KILL "$BASE/waa/waa-daemon" --reconcile-stop 7>&- 8>&- 9>&- ||
        timeout_result receiver_cleanup
    wait_lock 7 daemon
    daemon_seen=yes
    result=stopped
elif [ -e "$run" ]; then
    verify_payload ap/ap.sh ap/lib.sh
    busybox timeout -t 45 -s KILL "$ap" down 7>&- 8>&- 9>&- || timeout_result ap_cleanup
fi
if [ -e "$run" ]; then
    for name in request ready session hostapd.child dhcp.child address.owned tcp.owned dhcp.owned; do
        [ ! -e "$run/$name" ] && [ ! -L "$run/$name" ] || timeout_result "ap_$name"
    done
fi
# A damaged AP journal can lose a child PID. Its exact private config
# argument still distinguishes the child from a factory networking process.
for proc in "$ROOT"/proc/[0-9]*; do
    [ -r "$proc/comm" ] && IFS= read -r comm < "$proc/comm" || continue
    case "$comm" in hostapd) conf=hostapd;; udhcpd) conf=dhcp;; *) continue;; esac
    if ! args=$(tr '\000' '\n' < "$proc/cmdline"); then
        [ ! -d "$proc" ] || timeout_result "${comm}_identity"
    elif printf '%s\n' "$args" | awk -v arg="/var/run/waa-ap/$conf.conf" '$0==arg{seen=1} END{exit !seen}'; then
        timeout_result "$comm"
    fi
done
boot=$(cat "$ROOT/proc/sys/kernel/random/boot_id") && valid_boot_id "$boot" || timeout_result boot_id
if [ -f "$state/state" ] && [ ! -L "$state/state" ]; then
    read -r session_boot rest < "$state/state" || session_boot=
    [ "$session_boot" != "$boot" ] || daemon_seen=yes
fi
if [ "$daemon_seen" = yes ]; then
    snap=$state/volatile.snap
    [ -f "$snap" ] && [ ! -L "$snap" ] && exit_snapshot "$boot" || timeout_result exit_evidence_unconfirmed
fi
[ "$cancel_ok" = yes ] || timeout_result guard_authorization_unconfirmed
echo "waa_stop=$result"
