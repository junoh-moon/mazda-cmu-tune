#!/bin/sh
# Optional wireless Android Auto (waa): the explicit, separate authorization
# of exactly ONE later CMU boot with the wireless candidate that menu 1
# prepared (guard/normal.waa.trial), and its explicit cancellation. Parked,
# supervised trial only. No menu or touch entry yet (unit 3 adds it); only
# tests call this.
#
#   sh waa_arm.sh            authorize (refused after an earlier grant: previous_grant)
#   sh waa_arm.sh --new      authorize again: the operator's explicit new decision
#   sh waa_arm.sh --cancel   withdraw a pending authorization (works on a partial install)
#
# The last stdout line of every run is exactly one result:
#   waa_arm_result=armed              rc 0  newly authorized
#   waa_arm_result=already_pending    rc 0  an authorization was already pending (nothing new)
#   waa_arm_result=canceled           rc 0  a pending authorization was withdrawn, checked
#   waa_arm_result=active_this_boot   rc 1  this boot runs the wireless candidate already
#   waa_arm_result=off reason=<why>   rc 1  refused, nothing to cancel, or no clear answer to
#                                           an arm (arm_unconfirmed: the wrapper withdrew it),
#                                           each only after the guard's locked, checked cancel
#                                           established absence; press again for a new trial
#   waa_arm_result=uncertain          rc 3  anything else (that cancel failed, a busy guard, a
#                                           failed precheck): an authorization may be pending;
#                                           stay parked and run --cancel until it reports
#                                           canceled or off
# A retried press never authorizes twice: an already pending request is
# reported, and once a request was claimed by a boot (guard/waa-consumed) only
# --new authorizes again. The guard checks, writes and removes guard/waa-arm
# itself; the first selection in a later boot claims it whatever it decides;
# menu 1, rebaseline and menu 4 withdraw it.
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
            waa_cancel=absent|waa_cancel=revoked) echo "Wireless AA: nothing pending ($1)."; result "off reason=$1"; exit 1;;
        esac
    fi
    fail 'Wireless AA: an authorization may be pending; run waa_arm.sh --cancel'
}
if [ "$ACTION" = cancel ]; then
    [ "$waa_kind" = current ] || fail 'Cannot confirm cancellation without the installed wireless guard'
    if answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-cancel 2>/dev/null); then rc=0; else rc=$?; fi
    case "$rc:$answer" in
        0:waa_cancel=revoked) echo 'Wireless AA authorization withdrawn.'; result canceled; exit 0;;
        0:waa_cancel=absent) echo 'Wireless AA: nothing was pending.'; result 'off reason=nothing_pending'; exit 1;;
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
          echo 'Wireless AA authorized for exactly one later CMU boot (normal board, parked trial). Menu 1, menu 4 and rebaseline withdraw it.' || :
          exit 0;;
    2:pending) echo 'Wireless AA was already authorized for the next boot; nothing new.'; result already_pending; exit 0;;
    2:active_this_boot) echo 'Wireless AA runs in this boot already; restart the CMU before another trial.'
          result active_this_boot; exit 1;;
    2:previous_grant) echo 'An earlier wireless AA authorization was already used: confirm a new trial with --new.'
          checked_off previous_grant;;
    2:?*) echo "Wireless AA not authorized: $armed"; checked_off "$armed";;
esac
# No definite answer (lost or garbled acknowledgement, a killed or failed
# guard): the grant may exist although nobody saw it. Withdraw it at once
# through the same locked, checked cancel, while this run still holds the
# menu serialisation; never arm again automatically. Only a cancel that
# cannot be confirmed leaves the result uncertain.
echo 'Wireless AA: no clear answer from the guard; withdrawing any authorization it may have made.'
checked_off arm_unconfirmed
