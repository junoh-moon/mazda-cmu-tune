#!/bin/sh
# Usage: proot_leftovers.sh STOCK_ROOT
# PRoot makes empty mode-0 placeholders in the guest root for its own binds
# (/host-rootfs and /etc/ld.so.preload under -q) and removes them when it exits.
# The BLM and joined gates kill PRoot together with its guest, so it cannot.
# The stock root is shared by every later test: a copy of the tree, or qemu -L,
# then fails on the unreadable entries. Remove exactly those two, only while
# they are still empty and mode 0.
root=${1:?stock root}
mode0() { [ "$(stat -c %a "$1" 2>/dev/null)" = 0 ]; }
d=$root/host-rootfs
[ -d "$d" ] && [ ! -L "$d" ] && mode0 "$d" && rmdir "$d" 2>/dev/null
f=$root/etc/ld.so.preload
[ -f "$f" ] && [ ! -L "$f" ] && [ ! -s "$f" ] && mode0 "$f" && rm -f "$f"
exit 0
