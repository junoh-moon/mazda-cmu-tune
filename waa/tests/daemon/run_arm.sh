#!/bin/sh
# Host BCA/PTY/FIFO/AP fixtures drive the cross-built product executable.
set -eu
cd "$(dirname "$0")/../.."
main=$(dirname "$(git rev-parse --path-format=absolute --git-common-dir)")
tc=${ARM_TOOLCHAIN:-$main/aa-dr/tools/m3-toolchain}
cc=$tc/bin/arm-cortexa9_neon-linux-gnueabi-gcc
qemu=${QEMU_ARM:-$main/private/tools/qemu/bin/qemu-arm}
root=${QEMU_ROOTFS:-$main/private/firmware/na-74.00.324A/rootfs}
skip() { echo "SKIP daemon ARM: $*"; exit 77; }
[ -x "$cc" ] && [ -x "$qemu" ] && [ -e "$root/usr/lib/libdbus-1.so.3" ] && [ -e "$root/lib/libc.so.6" ] || skip 'missing toolchain, qemu or stock rootfs'
sysroot=$("$cc" -print-sysroot)
[ -f "$sysroot/usr/include/dbus-1.0/dbus/dbus.h" ] || skip 'missing target libdbus headers'
make build/arm/waa-daemon build/arm/radio-fixture.so build/fake_bca build/test_guard ARM_CC="$cc" ARM_SYSROOT="$sysroot"
exe=$PWD/build/arm/waa-daemon
newest=$("$tc/bin/arm-cortexa9_neon-linux-gnueabi-readelf" -sW "$exe" | sed -n 's/.*@GLIBC_\([0-9.]*\).*/\1/p' | sort -V | tail -1)
case $newest in 2.[0-9]|2.[0-9].*|2.10|2.11) ;; *) echo "FAIL glibc $newest"; exit 1;; esac
echo "ARM daemon maximum required GLIBC_$newest"
# the reader of the diagnostic wl12xx.ko (fwread.c) against its fake nl80211 peer, cross-built, the car's libc
make build/arm/test_fwread ARM_CC="$cc" ARM_SYSROOT="$sysroot"
python3 tests/daemon/fwread_timing.py "$qemu" -L "$root" build/arm/test_fwread
# the session-start window's cost per 100 ms sample (daemon/swin.c), the car's code and libc under QEMU
make build/arm/test_storage ARM_CC="$cc" ARM_SYSROOT="$sysroot"
python3 tests/daemon/swin_cost.py "$qemu" -L "$root" build/arm/test_storage
# the reader of the hands-free voice link (calllink.c) beside the stock Bluetooth stack: the stock libbluego.so
# loaded by the fixture, synthetic HCI events through the stock handlers, the library accepted by its pinned hash
make build/arm/calllink_stack ARM_CC="$cc" ARM_SYSROOT="$sysroot"
work=$(mktemp -d)
"$qemu" -L "$root" -E LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib build/arm/calllink_stack "$work" || { rm -rf "$work"; exit 1; }
rm -rf "$work"
python3 tests/daemon/test_daemon.py "$qemu" -L "$root" "$exe"
python3 tests/daemon/test_evidence.py "$qemu" -L "$root" "$exe"
exec python3 tests/daemon/test_tune.py "$qemu" -L "$root" "$exe"
