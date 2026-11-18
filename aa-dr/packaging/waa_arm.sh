#!/bin/sh
# Optional wireless Android Auto (waa): the explicit, separate authorization
# of exactly ONE later CMU boot with the wireless candidate that menu 1
# prepared (guard/normal.waa.trial). Parked, supervised trial only. No menu
# or touch entry yet (the next work unit adds it); only tests call this.
#
#   sh waa_arm.sh     rc 0 armed | 1 refused or failed (the last line says why)
#
# The guard itself checks and writes guard/waa-arm (bound to this boot and to
# the digests of the candidate, the waa XML and the payload manifest) and
# refuses unless the persistent BETA product would be selected, the optional
# inputs verify, the phone IMU Bluetooth option is off without a failure
# record, /data_persist/waa has no bt-fail or disable-next-start entry and no
# authorization is pending. The first persistent selection in a later boot
# consumes it whatever it decides; menu 1, rebaseline and menu 4 revoke it.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
[ "$#" = 0 ] || fail 'Usage: sh waa_arm.sh (while parked)'
ALLOW_REMOUNT=1
[ -z "$ROOT" ] || ALLOW_REMOUNT=0 # Fixtures never remount the host.
validate_persist
mount_rw "$persist"
lock
regular "$BASE/installed.txt"
[ ! -e "$BASE/pending" ] || fail 'Incomplete installation transaction: use menu 4, then 1'
guard_exec=$BASE/guard/mx5dr-guard
if [ -n "$ROOT" ]; then guard_exec=${MX5DR_FIXTURE_GUARD:-$ROOT/missing-guard}; fi
[ -f "$guard_exec" ] && [ -x "$guard_exec" ] || fail 'Guard unavailable'
if armed=$(MX5DR_GUARD_ROOT=$ROOT "$guard_exec" waa-arm); then rc=0; else rc=$?; fi
armed=$(printf '%s\n' "$armed" | awk -F= '$1=="waa_arm" && $2 ~ /^[a-z0-9_:-]+$/ {v=$2} END {print v}')
case "$rc:$armed" in
    0:ok) echo 'Wireless AA authorized for exactly one later CMU boot (normal board, parked trial). Any menu 1, 4 or rebaseline revokes it.';;
    3:*) fail 'Wireless AA authorization could not be revoked durably; inspect guard status before reboot';;
    *) fail "Wireless AA not authorized: ${armed:-guard_error}";;
esac
