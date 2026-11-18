#!/bin/sh
# Build the private VM initramfs. Runs as root INSIDE the disposable cmutune-qemu container.
# Usage: build_initrd.sh <stock rootfs dir (read-only)> <overlay dir> <out .cpio.gz>
# - copies the stock rootfs owned by root (the extracted copy lost owners; cmu is uid 0 anyway),
#   minus directories no selected service reads (HTML GUI, browser, navigation maps, SiriusXM,
#   Gracenote) to keep guest RAM for the services;
# - /etc/passwd -> /config-mfg/passwd rebuilt from the OEM backup (names and ids only), as
#   aa-dr/tests/packaging/oem_system_emulation.py does;
# - copies <overlay>/. over the tree (/init, /waa/..., and any test-only file overrides, which the
#   caller lists in its report).
set -eu
src=$1; overlay=$2; out=$3
w=$(mktemp -d /tmp/waa-initrd.XXXXXX)
r=$w/root
mkdir -p "$r"
(cd "$src" && tar --exclude=./jci/gui --exclude=./jci/opera --exclude=./jci/nng --exclude=./jci/sxms \
    --exclude=./jci/gracenote -cf - .) | (cd "$r" && tar --no-same-owner -xf -)
mkdir -p "$r/config-mfg"
awk -F: '{printf "%s:x:%s:%s::/tmp:/bin/sh\n", $1, $3, $4}' "$r/jci/integration/config-mfg-bak/passwd" \
    > "$r/config-mfg/passwd"
rm -f "$r/dev/console" "$r/dev/null"
mkdir -p "$r/dev"
mknod -m 600 "$r/dev/console" c 5 1
mknod -m 666 "$r/dev/null" c 1 3
cp -a "$overlay/." "$r/"
chmod 0755 "$r/init"
(cd "$r" && find . | cpio -o -H newc --quiet) | gzip -1 > "$out"
rm -rf "$w"
ls -la "$out"
