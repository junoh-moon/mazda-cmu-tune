#!/bin/sh
# Initramfs for an ORIGINAL-init boot: rootfs + chosen sm.conf + stage_1.sh hook starting the observer.
# Usage: build_initrd_orig.sh <rootfs.tar> <sm.conf> <observe.sh> <out .cpio.gz>
set -eu
rootfs=$1; conf=$2; obs=$3; out=$4
w=$(mktemp -d)
tar -xpf "$rootfs" -C "$w"
cat "$conf" > "$w/jci/sm/sm.conf"
mkdir -p "$w/cmutune"; cp "$obs" "$w/cmutune/observe.sh"; chmod 0755 "$w/cmutune/observe.sh"
printf '#!/bin/sh\nsetsid /cmutune/observe.sh </dev/null >/dev/null 2>&1 &\nexit 0\n' > "$w/jci/scripts/stage_1.sh"
(cd "$w" && find . | cpio -o -H newc 2>/dev/null) | gzip -1 > "$out"
rm -rf "$w"
ls -la "$out"
