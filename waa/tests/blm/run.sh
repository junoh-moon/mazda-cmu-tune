#!/usr/bin/env bash
# jciAAPA wireless shim integration gate. Exit 0 pass, 77 skip (private inputs/tools missing).
# Usage: run.sh [--levels L1,L2,L3,L4] [--output DIR]
set -eu
umask 077
ulimit -c 0
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
common=$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)
main=$(dirname "$common")
stock=${WAA_STOCK:-"$main/private/firmware/na-74.00.324A/rootfs"}
qemu=${QEMU_ARM:-"$main/private/tools/qemu/bin/qemu-arm"}
proot=${WAA_PROOT:-"$main/private/tools/qemu/root/usr/bin/proot"}
cross=${CROSS_COMPILE:-"$main/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-"}
libpatch=${WAA_LIBPATCH:-"$main/private/research/oem-aa-mod/pkg-0.10.0/libpatch-blmjciaapa.so"}
mx5dr=${MX5DR_ARM_BUILD:-}
export WAA_CAR_PROFILE=${WAA_CAR_PROFILE:-"$main/private/car-profile"}  # adv1 A9 private inputs (gateprofile.py)
skip() { echo "SKIP $*" >&2; exit 77; }
for tool in "${cross}gcc" "$proot" "$qemu" dbus-daemon dbus-send; do command -v "$tool" >/dev/null || skip "missing $tool"; done
while read -r _ file; do
    [ -r "$stock/$file" ] || skip "missing private input $file"
done < "$here/stock.sha256"
(cd "$stock" && sha256sum --check --status "$here/stock.sha256") || { echo "FAIL firmware fingerprint" >&2; exit 1; }
[ -r "$libpatch" ] || skip "missing oem-aa-mod libpatch 0.10.0 ($libpatch)"
# the car's oem-aa-mod configuration (block_headunit_media_play = true) for the L4 chain recover-product
export WAA_LIBPATCH_CONF=${WAA_LIBPATCH_CONF:-"$main/aa-dr/private-data/vehicle-logs/cmu-20261124-EQA7/extract/b0073/tmp/mnt/sda1/mx5dr-diagnostics-na6CCx/oem-aa-mod/libpatch.conf.txt"}
[ -r "$WAA_LIBPATCH_CONF" ] || skip "missing the car's oem-aa-mod libpatch.conf ($WAA_LIBPATCH_CONF)"
[ -n "$mx5dr" ] && [ -r "$mx5dr/libmx5dr.so" ] || skip "set MX5DR_ARM_BUILD to an aa-dr ARM build (aa-dr/tools/build_arm.py)"
python3 -c 'import cryptography' || skip 'Python cryptography is required for fixture identities'
export PYTHONDONTWRITEBYTECODE=1
trap 'exec sh "$here/../proot_leftovers.sh" "$stock" "$?"' EXIT
python3 "$here/gate.py" --stock "$stock" --qemu "$qemu" --proot "$proot" --cross "$cross" \
    --libpatch "$libpatch" --mx5dr "$mx5dr/libmx5dr.so" "$@"
