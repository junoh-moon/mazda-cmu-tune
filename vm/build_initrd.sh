#!/bin/sh
# Build the private VM initramfs (run inside the disposable container as root).
# Usage: build_initrd.sh <rootfs.tar> <guest_init.sh> <conf dir with sm-*.conf> <out .cpio.gz>
set -eu
rootfs=$1; init=$2; confdir=$3; out=$4
w=$(mktemp -d)
tar -xpf "$rootfs" -C "$w"
cp "$init" "$w/init"; chmod 0755 "$w/init"
mkdir -p "$w/cmutune"
cp "$confdir"/sm-*.conf* "$w/cmutune/"
cp "$(dirname "$0")/stub.sh" "$w/cmutune/stub.sh"; chmod 0755 "$w/cmutune/stub.sh"
(cd "$w" && find . | cpio -o -H newc 2>/dev/null) | gzip -1 > "$out"
rm -rf "$w"
ls -la "$out"
