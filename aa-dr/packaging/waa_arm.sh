#!/bin/sh
# Optional wireless Android Auto (waa): the explicit, separate authorization
# of exactly ONE later CMU boot with the wireless candidate that menu 1
# prepared (guard/normal.waa.trial), and its explicit cancellation. Parked,
# supervised trial only. No menu or touch entry yet (unit 3 adds it); only
# tests call this.
#
#   sh waa_arm.sh            authorize
#   sh waa_arm.sh --cancel   withdraw a pending authorization
#
# The last line is always one machine-readable result:
#   waa_arm_result=armed              newly authorized (rc 0)
#   waa_arm_result=already_pending    an authorization was already pending (rc 0)
#   waa_arm_result=active_this_boot   this boot already runs the wireless candidate (rc 1)
#   waa_arm_result=canceled           a pending authorization was withdrawn (rc 0)
#   waa_arm_result=off reason=<why>   nothing is pending (refused, or nothing to cancel) (rc 1)
#   waa_arm_result=uncertain          an authorization may be pending: cancel and check again (rc 3)
# The guard checks, writes and removes guard/waa-arm itself (bound to this boot
# and to the digests of the candidate, the waa XML and the payload manifest);
# an acknowledgement it cannot deliver revokes the authorization again. The
# first selection in a later boot claims it whatever it then decides; menu 1,
# rebaseline and menu 4 withdraw it.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
ACTION=arm
case "$#:${1:-}" in
    0:) ;;
    1:--cancel) ACTION=cancel;;
    *) fail 'Usage: sh waa_arm.sh [--cancel] (while parked)';;
esac
ALLOW_REMOUNT=1
[ -z "$ROOT" ] || ALLOW_REMOUNT=0 # Fixtures never remount the host.
validate_persist
mount_rw "$persist"
lock
regular "$BASE/installed.txt"
[ ! -e "$BASE/pending" ] || fail 'Incomplete installation transaction: use menu 4, then 1'
waa_guard_exec
[ -n "$waa_guard" ] || fail 'Guard unavailable'
result() { printf 'waa_arm_result=%s\n' "$1"; }
# Reconcile from the guard's own status after an unclear answer.
reconcile() {
    waa_state=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" status 2>/dev/null | awk -F= '$1=="waa_arm" {v=$2} END {print v}')
    case "$waa_state" in
        absent|consumed) echo 'Wireless AA: nothing pending.'; result "off reason=$1"; exit 1;;
        *) echo 'Wireless AA: an authorization may be pending. Cancel it (waa_arm.sh --cancel) and check again.'
           result uncertain; exit 3;;
    esac
}
if [ "$ACTION" = cancel ]; then
    if answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-cancel 2>/dev/null); then rc=0; else rc=$?; fi
    case "$rc:$answer" in
        0:waa_cancel=revoked) echo 'Wireless AA authorization withdrawn.'; result canceled; exit 0;;
        0:waa_cancel=absent) echo 'Wireless AA: nothing was pending.'; result 'off reason=nothing_pending'; exit 1;;
        *) reconcile cancel_unconfirmed;;
    esac
fi
if answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-arm 2>/dev/null); then rc=0; else rc=$?; fi
armed=$(printf '%s\n' "$answer" | awk -F= '$1=="waa_arm" && $2 ~ /^[a-z0-9_:-]+$/ {v=$2} END {print v}')
case "$rc:$armed" in
    0:ok) echo 'Wireless AA authorized for exactly one later CMU boot (normal board, parked trial). Menu 1, menu 4 and rebaseline withdraw it.'
          result armed; exit 0;;
    2:pending) echo 'Wireless AA was already authorized for the next boot.'; result already_pending; exit 0;;
    2:active_this_boot) echo 'Wireless AA runs in this boot already; restart the CMU before another trial.'
          result active_this_boot; exit 1;;
    2:?*) echo "Wireless AA not authorized: $armed"; result "off reason=$armed"; exit 1;;
    *) reconcile arm_error;;
esac
