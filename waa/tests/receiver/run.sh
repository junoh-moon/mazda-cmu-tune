#!/usr/bin/env bash
set -eu
umask 077
ulimit -c 0
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
common=$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)
main=$(dirname "$common")
# MX5DR_STOCK_ROOT / MX5DR_PROOT as the aacfix and vwin gates take them (aa-dr/tools/release/stock.sh); WAA_STOCK /
# WAA_PROOT still work
stock=${MX5DR_STOCK_ROOT:-${WAA_STOCK:-"$main/private/firmware/na-74.00.324A/rootfs"}}
qemu=${QEMU_ARM:-"$main/private/tools/qemu/bin/qemu-arm"}
proot=${MX5DR_PROOT:-${WAA_PROOT:-"$main/private/tools/qemu/root/usr/bin/proot"}}
cc=${CROSS_COMPILE:-"$main/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-"}gcc
skip() { echo "SKIP $*" >&2; exit 77; }
for tool in "$cc" "$proot" "$qemu"; do command -v "$tool" >/dev/null || skip "missing $tool"; done
while read -r _ file; do
    [ -r "$stock/$file" ] || skip "missing private input $file"
done < "$here/stock.sha256"
for file in lib/ld-linux.so.3 lib/libpthread.so.0 etc/androidauto/wcp/Mazda-2020-06-05-CMU_DR_7_8_9_2020.pem etc/androidauto/wcp/Mazda-2020-06-05-CMU_DR_7_8_9_2020.key; do
    [ -r "$stock/$file" ] || skip "missing private input $file"
done
(cd "$stock" && sha256sum --check --status "$here/stock.sha256") || { echo "FAIL firmware fingerprint" >&2; exit 1; }
export PYTHONDONTWRITEBYTECODE=1
python3 -c 'import cryptography' || skip 'Python cryptography is required for fixture identities'
# Stream-mode cases: oem-aa-mod 0.10.0's attribute file, which the owner's car runs (stream.py).
oem_xml=${WAA_OEM_XML:-"$main/private/research/oem-aa-mod/pkg-0.10.0/resources/aap_system_attributes_UCP.xml"}
[ -r "$oem_xml" ] || skip "missing oem-aa-mod attribute XML $oem_xml"
# Media case media-first-oem: the same package's aap_service library (and libpatch.conf), preloaded after the AAC
# adapter as on the owner's car
oem_pkg=$(dirname "$(dirname "$oem_xml")")
[ -r "$oem_pkg/libpatch-aap_service.so" ] && [ -r "$oem_pkg/resources/libpatch.conf" ] || skip "missing $oem_pkg/libpatch-aap_service.so"
# the same fingerprint as the aacfix gate's (one file)
(cd "$oem_pkg" && sha256sum --check --status "$here/../aacfix/oem.sha256") || { echo "FAIL oem-aa-mod fingerprint" >&2; exit 1; }
trap 'exec sh "$here/../proot_leftovers.sh" "$stock" "$?"' EXIT
python3 "$here/gate.py" "$stock" "$qemu" "$proot" "$cc" --oem-xml "$oem_xml" --oem-pkg "$oem_pkg" "$@"
