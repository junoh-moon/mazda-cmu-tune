#!/bin/sh
# aacfix gate (gate.py): the product adapter in front of the stock media player under qemu-user.
# Exit 0 pass, 77 a private input or tool is missing, else failure.
set -eu
umask 077
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
main=$(dirname "$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)")
stock=${MX5DR_STOCK_ROOT:-"$main/private/firmware/na-74.00.324A/rootfs"}
qemu=${QEMU_ARM:-"$main/private/tools/qemu/bin/qemu-arm"}
proot=${MX5DR_PROOT:-"$main/private/tools/qemu/root/usr/bin/proot"}
cross=${CROSS_COMPILE:-"$main/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-"}
skip() { echo "SKIP $*" >&2; exit 77; }
for tool in "${cross}gcc" "$qemu" "$proot" make cc; do command -v "$tool" >/dev/null || skip "missing $tool"; done
while read -r _ file; do [ -r "$stock/$file" ] || skip "missing $file"; done < "$here/stock.sha256"
(cd "$stock" && sha256sum --check --status "$here/stock.sha256") || { echo "FAIL stock fingerprint" >&2; exit 1; }
# oem-aa-mod 0.10.0's aap_service library and its default libpatch.conf, which the unified release installs and
# the owner's car preloads AFTER this adapter (cmu-20261123-f7c4 OEM SM row: LD_PRELOAD
# libwaa-aacfix.so:libpatch-aap_service.so; its libpatch.conf settings equal the package's)
oem=${WAA_OEM_DIR:-"$main/private/research/oem-aa-mod/0.10.0/unpacked/oem-aa-mod-0.10.0"}
[ -r "$oem/libpatch-aap_service.so" ] && [ -r "$oem/resources/libpatch.conf" ] || skip "missing oem-aa-mod 0.10.0 in $oem"
echo "b3a63c334d90be2810e2f22289e91eb71fab94de283edb4e504e00ceac656556  $oem/libpatch-aap_service.so" |
    sha256sum --check --status || { echo "FAIL oem-aa-mod fingerprint" >&2; exit 1; }
export PYTHONDONTWRITEBYTECODE=1
exec python3 "$here/gate.py" --stock "$stock" --qemu "$qemu" --proot "$proot" --cross "$cross" --oem "$oem" "$@"
