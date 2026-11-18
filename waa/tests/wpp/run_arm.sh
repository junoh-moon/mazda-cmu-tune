#!/bin/sh
# WPP tests on ARM: the m3 toolchain build run under qemu-arm against the stock firmware rootfs
# (glibc 2.11). Exit 0 = pass, 1 = fail, 77 = SKIP (an input is missing; SKIP is not PASS).
# Inputs (override with the environment):
#   ARM_TOOLCHAIN  dir with bin/arm-cortexa9_neon-linux-gnueabi-gcc  (default <repo>/aa-dr/tools/m3-toolchain)
#   QEMU_ARM       qemu-arm binary                                   (default <repo>/private/tools/qemu/bin/qemu-arm)
#   QEMU_ROOTFS    stock rootfs for -L                               (default <repo>/private/firmware/na-74.00.324A/rootfs)
# <repo> is the checkout holding waa/, or the main checkout of this git worktree (ignored inputs
# such as the toolchain and private/ live only there).
set -eu
waa=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
top=$(dirname -- "$waa")
main=$top
common=$(git -C "$waa" rev-parse --path-format=absolute --git-common-dir 2>/dev/null || true)
[ -n "$common" ] && main=$(dirname -- "$common")

pick() { # first of <top>/$1, <main>/$1 that exists
    if [ -e "$top/$1" ]; then echo "$top/$1"; else echo "$main/$1"; fi
}
ARM_TOOLCHAIN=${ARM_TOOLCHAIN:-$(pick aa-dr/tools/m3-toolchain)}
QEMU_ARM=${QEMU_ARM:-$(pick private/tools/qemu/bin/qemu-arm)}
QEMU_ROOTFS=${QEMU_ROOTFS:-$(pick private/firmware/na-74.00.324A/rootfs)}
ARM_CC=$ARM_TOOLCHAIN/bin/arm-cortexa9_neon-linux-gnueabi-gcc
ARM_READELF=$ARM_TOOLCHAIN/bin/arm-cortexa9_neon-linux-gnueabi-readelf

skip() { echo "SKIP test-arm: $*"; exit 77; }
[ -x "$ARM_CC" ] || skip "no ARM compiler at $ARM_CC (set ARM_TOOLCHAIN)"
[ -x "$QEMU_ARM" ] || skip "no qemu-arm at $QEMU_ARM (set QEMU_ARM)"
[ -e "$QEMU_ROOTFS/lib/libc.so.6" ] || skip "no stock rootfs at $QEMU_ROOTFS (set QEMU_ROOTFS)"
command -v python3 >/dev/null || skip "python3 missing"

cd "$waa"
unset MAKEFLAGS MFLAGS MAKELEVEL
make --no-print-directory arm ARM_CC="$ARM_CC"
b=build/arm
for exe in test_wpp test_fuzz test_smallcap test_pty vectors wpp_demo; do
    "$ARM_READELF" -h "$b/$exe" | grep -q 'Machine:.*ARM' || { echo "FAIL: $b/$exe is not ARM"; exit 1; }
    newest=$("$ARM_READELF" -sW --dyn-syms "$b/$exe" | grep -o 'GLIBC_[0-9.]*' | sed 's/GLIBC_//' | sort -t. -k1,1n -k2,2n -k3,3n | tail -n 1)
    case "$newest" in
    2.[0-9] | 2.[0-9].* | 2.10 | 2.10.* | 2.11 | 2.11.*) ;;
    *) echo "FAIL: $b/$exe needs GLIBC_$newest; the CMU has 2.11"; exit 1 ;;
    esac
done
echo "ARM binaries: every one needs glibc <= 2.11 (the CMU has 2.11)"
run="$QEMU_ARM -L $QEMU_ROOTFS"
$run "$b/test_wpp"
$run "$b/test_fuzz"
$run "$b/test_smallcap"
$run "$b/test_pty"
$run "$b/vectors" > "$b/vectors.arm.txt"
python3 tests/wpp/fake_phone.py vectors > "$b/vectors.py.txt"
diff -u "$b/vectors.py.txt" "$b/vectors.arm.txt"
echo "vectors: $(wc -l < "$b/vectors.arm.txt") frames identical (ARM C vs Python)"
python3 tests/wpp/fake_phone.py e2e --scenario all "$run $waa/$b/wpp_demo"
