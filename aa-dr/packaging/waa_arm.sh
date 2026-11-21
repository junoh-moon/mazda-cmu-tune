#!/bin/sh
# Optional wireless Android Auto (waa): the owner's TURN ON and TURN OFF of
# the wireless candidate that menu 1 prepared (guard/normal.waa.trial). Once
# on, every later CMU boot is wireless until TURN OFF or menu 4 (owner
# decision 2026-11-21); the guard's latches and checks decide each boot.
#
#   sh waa_arm.sh            turn on (from the next boot)
#   sh waa_arm.sh --new      the same (kept for older callers)
#   sh waa_arm.sh --cancel   turn off (works on a partial install)
#
# The last stdout line of every run is exactly one result:
#   waa_arm_result=armed              rc 0  turned on now
#   waa_arm_result=already_pending    rc 0  it was on already (nothing new)
#   waa_arm_result=canceled           rc 0  turned off, checked
#   waa_arm_result=off reason=<why>   rc 1  refused, nothing to turn off, or no clear answer to
#                                           a TURN ON (arm_unconfirmed: the wrapper turned it
#                                           off again), each only after the guard's locked,
#                                           checked waa-cancel established it is off
#   waa_arm_result=uncertain          rc 3  anything else (that turn-off failed, a busy guard,
#                                           a failed precheck): it may be on; stay parked and
#                                           run --cancel until it reports canceled or off
# The guard checks, writes and removes guard/waa-on itself; SAVE LOGS stops
# wireless only for the rest of its boot; menu 4 turns it off.
# common.sh can exit while loading. Once loaded, report while the menu
# locks are still held, including when ash exits on an I/O error.
trap 'printf "waa_arm_result=uncertain\n"; exit 3' 0
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd) || exit 3
# A damaged common.sh can install its own cleanup trap before ash reaches
# the damaged line. Probe the read-only setup without replacing our trap.
( . "$HERE/common.sh" ) >/dev/null 2>&1 || { echo 'mx5dr: cannot load common.sh' >&2; exit 3; }
. "$HERE/common.sh"
reply=uncertain
result() { reply=$1; }
finish_arm() {
    arm_rc=$?
    trap - 0
    trap '' HUP INT TERM PIPE
    [ "$reply" != uncertain ] || arm_rc=3
    if ! printf 'waa_arm_result=%s\n' "$reply"; then
        # The wrapper itself saw delivery fail. Only withdraw a grant made
        # by this call. A reader can still lose an otherwise successful write.
        if [ "$reply" = armed ]; then
            if cancel_reply=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-cancel); then
                case "$cancel_reply" in
                    waa_cancel=absent|waa_cancel=revoked) :;;
                    *) echo 'Wireless cancellation unconfirmed' >&2;;
                esac
            else echo 'Wireless cancellation unconfirmed' >&2; fi
        fi
        arm_rc=3
    fi
    cleanup "$arm_rc"
}
trap '' PIPE
trap finish_arm 0
ACTION=arm
case "$#:${1:-}" in
    0:) ;;
    1:--new) ACTION=new;;
    1:--cancel) ACTION=cancel;;
    *) fail 'Usage: sh waa_arm.sh [--new|--cancel] (while parked)';;
esac
ALLOW_REMOUNT=1
[ -z "$ROOT" ] || ALLOW_REMOUNT=0 # Fixtures never remount the host.
validate_persist
mount_rw "$persist"
lock
waa_guard_kind
# Off only after the guard's locked, checked cancel established absence.
checked_off() {
    if answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-cancel 2>/dev/null); then
        case "$answer" in
            waa_cancel=absent|waa_cancel=revoked) echo "Wireless AA is off ($1)."; result "off reason=$1"; exit 1;;
        esac
    fi
    fail 'Wireless AA: it may be on; run waa_arm.sh --cancel'
}
if [ "$ACTION" = cancel ]; then
    [ "$waa_kind" = current ] || fail 'Cannot confirm cancellation without the installed wireless guard'
    if answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-cancel 2>/dev/null); then rc=0; else rc=$?; fi
    case "$rc:$answer" in
        0:waa_cancel=revoked) echo 'Wireless AA turned off.'; result canceled; exit 0;;
        0:waa_cancel=absent) echo 'Wireless AA was off already.'; result 'off reason=nothing_pending'; exit 1;;
    esac
    fail 'Wireless AA cancellation not confirmed; run waa_arm.sh --cancel again'
fi
regular "$BASE/installed.txt"
[ ! -e "$BASE/pending" ] || fail 'Incomplete installation transaction: use menu 4, then 1'
[ "$waa_kind" = current ] || fail 'Guard unavailable or older than wireless AA'
if [ "$ACTION" = new ]; then set -- new; else set --; fi
if answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-arm "$@" 2>/dev/null); then rc=0; else rc=$?; fi
armed=$(printf '%s\n' "$answer" | awk -F= 'NR==1 && NF==2 && $1=="waa_arm" && $2 ~ /^[a-z0-9_:-]+$/ {v=$2} END {if(NR==1) print v}')
case "$rc:$armed" in
    0:ok) result armed
          echo 'Wireless AA is on from the next CMU boot until it is turned off (menu 4 too).' || :
          exit 0;;
    2:pending) echo 'Wireless AA was on already; nothing new.'; result already_pending; exit 0;;
    2:?*) echo "Wireless AA not authorized: $armed"; checked_off "$armed";;
esac
# No definite answer (lost or garbled acknowledgement, a killed or failed
# guard): the grant may exist although nobody saw it. Withdraw it at once
# through the same locked, checked cancel, while this run still holds the
# menu serialisation; never arm again automatically. Only a cancel that
# cannot be confirmed leaves the result uncertain.
echo 'Wireless AA: no clear answer from the guard; withdrawing any authorization it may have made.'
checked_off arm_unconfirmed
