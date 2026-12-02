#!/bin/sh
set -eu
umask 077
ulimit -c 0
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
main=$(dirname "$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)")
stock=${WAA_STOCK:-"$main/private/firmware/na-74.00.324A/rootfs"}
qemu=${QEMU_ARM:-"$main/private/tools/qemu/bin/qemu-arm"}
proot=${WAA_PROOT:-"$main/private/tools/qemu/root/usr/bin/proot"}
cross=${CROSS_COMPILE:-"$main/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-"}
patch=${WAA_LIBPATCH:-"$main/private/research/oem-aa-mod/pkg-0.10.0/libpatch-blmjciaapa.so"}
skip() { echo "SKIP $*" >&2; exit 77; }
for tool in "${cross}gcc" "${cross}readelf" "$qemu" "$proot" dbus-daemon dbus-send python3 make readelf; do
    command -v "$tool" >/dev/null || skip "missing $tool"
done
while read -r hash file; do [ -r "$stock/$file" ] || skip "missing $file"; done < "$here/../blm/stock.sha256"
for file in etc/aap_system_attributes_UCP.xml usr/lib/libdevmgr_interface.so \
            jci/lib/libjcicdrp_client.so lib/libc.so.6 usr/lib/libdbus-1.so.3; do
    [ -r "$stock/$file" ] || skip "missing $file"
done
sysroot=$("${cross}gcc" -print-sysroot)
[ -r "$sysroot/usr/include/dbus-1.0/dbus/dbus.h" ] || skip "missing ARM libdbus headers"
if [ -z "${DBUS_CFLAGS:-}" ] && ! pkg-config --exists dbus-1 2>/dev/null; then
    [ -r "$main/private/research/aa-dr-107/dbus/root/usr/include/dbus-1.0/dbus/dbus.h" ] || skip "missing host libdbus headers"
fi
(cd "$stock" && sha256sum --check --status "$here/../blm/stock.sha256") || { echo "FAIL stock fingerprint" >&2; exit 1; }
[ -r "$patch" ] || skip "missing libpatch"
[ -n "${MX5DR_ARM_BUILD:-}" ] && [ -r "$MX5DR_ARM_BUILD/libmx5dr.so" ] || skip "set MX5DR_ARM_BUILD to the aa-dr ARM build"
python3 -c 'import cryptography' && /usr/bin/python3 -c 'import dbus, gi' || skip "Python fixture dependencies"
export PYTHONDONTWRITEBYTECODE=1
# adv1 A9: WAA_PROFILE=car runs the owner's car configuration (waa/tests/blm/gateprofile.py); its private
# inputs come from WAA_CAR_PROFILE. joined.py's pairing step needs the change listed in the A8/A9 report
# before the car profile can pass (it waits for the daemon's B11 fallback).
export WAA_CAR_PROFILE=${WAA_CAR_PROFILE:-"$main/private/car-profile"}
# Both profiles by default (stock, then car); WAA_PROFILE=<stock|car> runs one.
trap 'exec sh "$here/../proot_leftovers.sh" "$stock" "$?"' EXIT
rc=0
for profile in ${WAA_PROFILE:-stock car}; do
    echo "== profile $profile"
    WAA_PROFILE=$profile python3 "$here/joined.py" --stock "$stock" --qemu "$qemu" --proot "$proot" --cross "$cross" \
        --libpatch "$patch" --mx5dr "$MX5DR_ARM_BUILD/libmx5dr.so" "$@" || rc=$?
done
exit $rc
