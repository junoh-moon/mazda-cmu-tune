#!/bin/sh
set -eu
umask 077
ulimit -c 0
tests=$(CDPATH='' cd "$(dirname "$0")" && pwd)
"$tests/offline.sh"
python3 "$tests/lifecycle.py"
python3 "$tests/refusals.py"
common=$(git -C "$tests" rev-parse --path-format=absolute --git-common-dir)
main=$(dirname "$common")
stock=${WAA_STOCK:-$main/private/firmware/na-74.00.324A/rootfs}
qemu=${QEMU_ARM:-$main/private/tools/qemu/bin/qemu-arm}
proot=${WAA_PROOT:-$main/private/tools/qemu/root/usr/bin/proot}
for file in "$stock/bin/busybox" "$qemu" "$proot"; do
    [ -x "$file" ] || { echo "SKIP missing private input $file" >&2; exit 77; }
done
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/ap/tests" "$tmp/dev"
cp "$tests/../lib.sh" "$tests/../ap.sh" "$tmp/ap/"
cp "$tests/offline.sh" "$tmp/ap/tests/"
arm() {
    "$proot" -r "$stock" -b "$tmp:/tmp" -b "$tmp/dev:/dev" -b /dev/null -b /dev/urandom \
        -w /tmp -q "$qemu" /bin/busybox sh "$@"
}
arm -n /tmp/ap/ap.sh
arm /tmp/ap/tests/offline.sh
echo 'PASS stock ARM BusyBox shell'
python3 "$tests/stock.py" "$qemu" "$stock"
