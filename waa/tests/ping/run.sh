#!/bin/sh
# ping gate (gate.py): the ping timeout patch in the stock aap_service under qemu-user, fixture phone over TLS.
# Exit 0 pass, 77 a private input or tool is missing, else failure.
set -eu
umask 077
ulimit -c 0
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
main=$(dirname "$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)")
stock=${MX5DR_STOCK_ROOT:-"$main/private/firmware/na-74.00.324A/rootfs"}
qemu=${QEMU_ARM:-"$main/private/tools/qemu/bin/qemu-arm"}
proot=${MX5DR_PROOT:-"$main/private/tools/qemu/root/usr/bin/proot"}
cross=${CROSS_COMPILE:-"$main/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-"}
skip() { echo "SKIP $*" >&2; exit 77; }
for tool in "${cross}gcc" "$qemu" "$proot" make; do command -v "$tool" >/dev/null || skip "missing $tool"; done
fp=$here/../receiver/stock.sha256
while read -r _ file; do [ -r "$stock/$file" ] || skip "missing $file"; done < "$fp"
(cd "$stock" && sha256sum --check --status "$fp") || { echo "FAIL stock fingerprint" >&2; exit 1; }
export PYTHONDONTWRITEBYTECODE=1
python3 -c 'import cryptography' || skip 'Python cryptography is required for fixture identities'
trap 'exec sh "$here/../proot_leftovers.sh" "$stock" "$?"' EXIT
python3 "$here/gate.py" --stock "$stock" --qemu "$qemu" --proot "$proot" --cross "$cross" "$@"
