#!/bin/sh
# Usage: proot_leftovers.sh STOCK_ROOT [SUITE_STATUS]
# PRoot normally removes its own bind placeholders. A hard timeout can prevent
# that cleanup. Report each leftover and remove it before the next stock-root user.
root=${1:?stock root}
rc=${2:-0}
leftover() {
    echo "FAIL PRoot left $1 in the shared stock root" >&2
    [ "$rc" -ne 0 ] || rc=1
}
mode0() { [ "$(stat -c %a "$1" 2>/dev/null)" = 0 ]; }
d=$root/host-rootfs
if [ -d "$d" ] && [ ! -L "$d" ] && mode0 "$d" && rmdir "$d" 2>/dev/null; then
    leftover host-rootfs
fi
f=$root/etc/ld.so.preload
if [ -f "$f" ] && [ ! -L "$f" ] && [ ! -s "$f" ] && mode0 "$f"; then
    leftover etc/ld.so.preload
    rm -f "$f"
fi
exit "$rc"
