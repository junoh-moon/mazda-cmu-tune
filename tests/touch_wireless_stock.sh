#!/bin/sh
# The wireless section (40) of tests/touch_fixture_test.sh, with car/touch.sh and every applet it and
# the fixture stubs call (ash, grep, sed, awk, stat, readlink, head, tail, cmp, flock, md5sum ...)
# taken from the CMU's own BusyBox 1.19.2: PRoot + qemu-arm over the stock root filesystem. The test
# driver stays on the host. Host BusyBox or GNU tools accept options the CMU lacks (grep -x, ...).
# Usage: sh tests/touch_wireless_stock.sh <car sm dir> <stock rootfs>   (after tools/build_package.py)
#   QEMU_ARM and MX5DR_PROOT name qemu-arm and proot (release.conf has both).
#   TOUCH_SHELL=sh runs the same section with the host shell and tools (for comparison).
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
CAR_SM=$1; ROOTFS=$2
: "${QEMU_ARM:?set QEMU_ARM}" "${MX5DR_PROOT:?set MX5DR_PROOT}"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
# The stock shell: host /tmp (the fixture), /dev and /proc bound into the stock root; PATH stock only.
cat > "$T/stocksh" <<SH
#!/bin/sh
PROOT_NO_SECCOMP=1 exec "$MX5DR_PROOT" -q "$QEMU_ARM" -r "$ROOTFS" -b /tmp -b /dev -b /proc -w / \\
    /usr/bin/env PATH=/bin:/usr/bin:/sbin:/usr/sbin /bin/sh "\$@"
SH
chmod +x "$T/stocksh"
# proof that the stock applets are the ones in use: BusyBox 1.19.2 grep has no -x
"$T/stocksh" -c 'grep -x a /dev/null' 2>&1 | grep -q 'invalid option' || { echo 'FAIL the shell does not use the stock grep'; exit 1; }
# setup (everything before section 1), one install, section 40 and the screen-wide checks
S=$REPO/tests/touch_fixture_test.sh
a=$(grep -n '^# 1. first screen A' "$S" | cut -d: -f1)
b=$(grep -n '^# 40. wireless AA test entry' "$S" | cut -d: -f1)
c=$(grep -n "^# 14. CMUTUNE-RESTORE" "$S" | cut -d: -f1)
{ sed -n "1,$((a - 1))p" "$S"; echo 'touch_run 1; reset; repin'; sed -n "$b,$((c - 1))p" "$S"
  echo 'echo "$pass passed, $failn failed"'; echo '[ "$failn" = 0 ]'; } > "$T/wireless_section.sh"
TOUCH_REPO=$REPO TEST_SHELL=${TOUCH_SHELL:-$T/stocksh} sh "$T/wireless_section.sh" "$CAR_SM" "$ROOTFS"
