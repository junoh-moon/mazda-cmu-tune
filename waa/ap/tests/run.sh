#!/bin/sh
set -eu
umask 077
ulimit -c 0
tests=$(CDPATH='' cd "$(dirname "$0")" && pwd)
"$tests/offline.sh"
python3 "$tests/lifecycle.py"
python3 "$tests/refusals.py"
python3 "$tests/teardown.py"
python3 "$tests/fallback.py"
python3 "$tests/startup.py"
python3 "$tests/startup.py" retry
python3 "$tests/rto.py"
common=$(git -C "$tests" rev-parse --path-format=absolute --git-common-dir)
main=$(dirname "$common")
stock=${WAA_STOCK:-$main/private/firmware/na-74.00.324A/rootfs}
qemu=${QEMU_ARM:-$main/private/tools/qemu/bin/qemu-arm}
proot=${WAA_PROOT:-$main/private/tools/qemu/root/usr/bin/proot}
cc=${ARM_CC:-$main/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-gcc}
for file in "$stock/bin/busybox" "$qemu" "$proot" "$cc"; do
    [ -x "$file" ] || { echo "SKIP missing private input $file" >&2; exit 77; }
done
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/ap/tests" "$tmp/dev"
cp "$tests/../lib.sh" "$tests/../ap.sh" "$tmp/ap/"
cp "$tests/offline.sh" "$tests/nopath.sh" "$tmp/ap/tests/"
arm() {
    "$proot" -r "$stock" -b "$tmp:/tmp" -b "$tmp/dev:/dev" -b /dev/null -b /dev/urandom \
        -w /tmp -q "$qemu" /bin/busybox sh "$@"
}
arm -n /tmp/ap/ap.sh
arm /tmp/ap/tests/offline.sh
# PRoot reports 0 once "busybox timeout" has forked: judge by the output.
nopath=$(env -i "$proot" -r "$stock" -b "$tmp:/tmp" -b "$tmp/dev:/dev" -b /dev/null -w /tmp -q "$qemu" \
    /bin/busybox sh /tmp/ap/tests/nopath.sh)
printf '%s\n' "$nopath"
case $nopath in *'PASS stock ash resolves'*) ;; *) exit 1;; esac
echo 'PASS stock ARM BusyBox shell'
python3 "$tests/stock.py" "$qemu" "$stock"
python3 "$tests/hostapd_parse.py" "$qemu" "$stock"
python3 "$tests/hostapd_csa.py" "$qemu" "$stock" "$cc"
