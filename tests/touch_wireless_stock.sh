#!/bin/sh
# Stock-utility gate for the wireless touch entry, within the server budget (measured: see the
# validation record). With the CMU's own BusyBox 1.19.2 (PRoot + qemu-arm over the stock root,
# guest-only PATH):
#   1. a sentinel: the stock grep (it has no -x) is the one in use;
#   2. tests/touch_wireless_units.sh: each production parser and probe of the wireless entry and
#      the guard classifier, called directly (result bytes, SAVE verdict, archive + sidecar, the
#      daemon's resolved executable, lock held/free/absent, snapshot, receipt, purge report, EIO);
#   3. three full car/touch.sh runs: off; TURN ON (at once), read back, LATER; TURN OFF (at once).
# The full branching fixture (tests/touch_fixture_test.sh, section 40) runs on the host shells.
# Usage: sh tests/touch_wireless_stock.sh <car sm dir> <stock rootfs>   (after tools/build_package.py)
#   QEMU_ARM and MX5DR_PROOT name qemu-arm and proot (release.conf has both).
#   TOUCH_SHELL=sh runs parts 2 and 3 with the host shell and tools instead (for comparison).
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
CAR_SM=$1; ROOTFS=$2
: "${QEMU_ARM:?set QEMU_ARM}" "${MX5DR_PROOT:?set MX5DR_PROOT}"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
# The stock shell: host /tmp (the fixtures), /dev and /proc bound into the stock root; PATH stock only.
cat > "$T/stocksh" <<SH
#!/bin/sh
PROOT_NO_SECCOMP=1 exec "$MX5DR_PROOT" -q "$QEMU_ARM" -r "$ROOTFS" -b /tmp -b /dev -b /proc -w / \\
    /usr/bin/env PATH=/bin:/usr/bin:/sbin:/usr/sbin /bin/sh "\$@"
SH
chmod +x "$T/stocksh"
STOCK=${TOUCH_SHELL:-$T/stocksh}
start=$(date +%s)
if [ -z "${TOUCH_SHELL:-}" ]; then
    "$T/stocksh" -c 'grep -x a /dev/null' 2>&1 | grep -q 'invalid option' || { echo 'FAIL the shell does not use the stock grep'; exit 1; }
    echo 'ok   stock BusyBox 1.19.2 applets in use (grep has no -x)'
fi
# 2. the production functions, directly (the repository is not visible inside the stock root)
mkdir "$T/src"
cp "$REPO/car/touch.sh" "$REPO/car/lib.sh" "$REPO/aa-dr/packaging/common.sh" "$REPO/tests/touch_wireless_units.sh" "$T/src/"
"$STOCK" "$T/src/touch_wireless_units.sh" "$T/src"; units=$?
echo "units exit=$units after $(($(date +%s) - start)) s"
# 3. the fixture's setup and section-40 helpers on the host, three touch.sh runs on the stock shell
S=$REPO/tests/touch_fixture_test.sh
a=$(grep -n '^# 1. first screen A' "$S" | cut -d: -f1)
b=$(grep -n '^# 40\. ' "$S" | cut -d: -f1)
c=$(grep -n '^# 40a\. ' "$S" | cut -d: -f1)
{ sed -n "1,$((a - 1))p" "$S"; echo 'SHELL_BIN=sh; touch_run 1; reset; repin'; sed -n "$b,$((c - 1))p" "$S"
  cat <<'CASES'
SHELL_BIN=$STOCK_SHELL
wreset; waa_stick; prepared; touch_run 1 0
check 'stock: first screen with WIRELESS AA, the off screen with TURN ON' 'screen 2 | grep -q "Wireless Android Auto is off." && grep -q "^--3-button-dialog|BACK|REFRESH|TURN ON|0$" "$F/dpress"'
wreset; waa_stick; prepared; touch_run 1 2 0 0
check 'stock: TURN ON at once, read back, LATER: one run, on (every start until TURN OFF)' '[ "$(wcalls)" = "arm|" ] && ! seen "Turn wireless Android Auto on?" && seen "Restart now to use it?" && flat | grep -q "Wireless Android Auto is on. It starts with the next start." && grep -q "^--3-button-dialog|BACK|REFRESH|TURN OFF|" "$F/dpress"'
touch_run 1 2 0
check 'stock: TURN OFF turns it off at once, the status screen reads off' '[ "$(wcalls)" = "arm|--cancel|" ] && ! seen "Turn wireless Android Auto off?" && flat | grep -q "Wireless Android Auto is off. Turn it on to use it from the next start on."'
check 'stock: LEFT always safe, wireless buttons always in the same places' '[ ! -s "$F/hitbad" ]'
echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
CASES
} > "$T/entry.sh"
TOUCH_REPO=$REPO STOCK_SHELL=$STOCK sh "$T/entry.sh" "$CAR_SM" "$ROOTFS"; entry=$?
echo "entry exit=$entry; total $(($(date +%s) - start)) s"
[ "$units" = 0 ] && [ "$entry" = 0 ]
