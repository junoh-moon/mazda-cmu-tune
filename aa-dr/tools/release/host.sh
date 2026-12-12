#!/bin/sh
# Release stage 4 (G2): host `make -k test` with the stock root and the
# release bundle. Records exit, unittest totals and WORKER_BETA_TIMING_RETRY.
# The AA DR suite gets the merge gate's private inputs (host-lib.sh); any
# skip fails the stage (AGENTS.md rule 5) and is named in the evidence.
#   sh tools/release/host.sh [WORK]
. "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/common.sh"
. "$REL_TOOLS/host-lib.sh"
rel_work "${1:-}"
stage_begin host
need MX5DR_STOCK_ROOT
cd "$SRC" || exit 1
flags=${HOST_DBUS_FLAGS:-$(pkg-config --cflags dbus-1 2>/dev/null)}
libs=${HOST_DBUS_LIBS:-$(pkg-config --libs dbus-1 2>/dev/null)}
out=$WORK/evidence/host-tests.txt
# The packaging tests run the candidate ARM daemon and checksum helper of the build stage
# (as pack.sh passes them); without the folder they would skip.
if [ -d "$WORK/arm/waa" ]; then MX5DR_ARM_BUILD=$WORK/arm; export MX5DR_ARM_BUILD; fi
aadr_test_inputs "$WORK/inputs"
wait_load
MX5DR_STOCK_ROOT=$MX5DR_STOCK_ROOT MX5DR_RELEASE_BUNDLE=$WORK/unpacked \
    nice -n "$REL_NICE" make -k HOST_DBUS_FLAGS="$flags" HOST_DBUS_LIBS="$libs" test > "$out" 2>&1
e=$?; echo "EXIT=$e" >> "$out"
skipped=$(aadr_skips "$out"); printf '%s\n' "$skipped" | tee -a "$out"
[ "$skipped" = 'AA DR skips: 0' ] || e=1
echo "unittest totals: $(grep -E '^Ran [0-9]+ tests' "$out" | awk '{s+=$2} END {print s+0}') tests," \
     "$(grep -Eo 'skipped=[0-9]+' "$out" | cut -d= -f2 | awk '{s+=$1} END {print s+0}') skipped," \
     "FAILED blocks $(grep -c '^FAILED' "$out")"
echo "WORKER_BETA_TIMING_RETRY lines: $(grep -c WORKER_BETA_TIMING_RETRY "$out")"
evidence host-tests.txt
# The wireless parts' own host suites: `make -k -C waa test` (daemon, evidence, guard, storage,
# stream, video, video window, TCP tune, e2e) and the AP script's suite
# (host fixtures, the stock ash, stock BusyBox and stock hostapd). Until 1.0.15 only the
# per-change gates ran them; a link error in one of their fixtures went unnoticed that way.
# About 20 minutes on the release server (2026-11-23: 05:50-06:10 for both).
# The release's source is a clone without the private inputs, so the suites get them by name
# (their own defaults look beside the checkout and would skip here; a skip fails the stage).
# WORK/source is a link to mono/aa-dr, so the path to waa/ is taken physically.
outw=$WORK/evidence/host-waa-tests.txt
need QEMU_ARM; need MX5DR_PROOT; need MX5DR_VEHICLE_EXPORT
waa=$(cd -P -- "$SRC/.." && pwd -P)/waa || die 'cannot resolve waa beside the source'
# The storage suite's filter test reads the owner's exported logs: the folder that holds the
# export's car folder (…/vehicle-logs/<car folder>/logs → …/vehicle-logs).
logs=$(dirname "$(dirname "$MX5DR_VEHICLE_EXPORT")")
WAA_VEHICLE_LOGS=$logs nice -n "$REL_NICE" make -k -C "$waa" DBUS_CFLAGS="$flags" DBUS_LIBS="$libs" test > "$outw" 2>&1
ew=$?; echo "WAA_MAKE_EXIT=$ew" >> "$outw"
WAA_STOCK=$MX5DR_STOCK_ROOT WAA_PROOT=$MX5DR_PROOT QEMU_ARM=$QEMU_ARM \
    nice -n "$REL_NICE" sh "$waa/ap/tests/run.sh" >> "$outw" 2>&1
ea=$?; echo "WAA_AP_EXIT=$ea" >> "$outw"
# A skip is not a pass here: a script's SKIP line, a unittest total with skipped=N, and the
# Makefile's note that the sanitizer run was left out all fail the stage.
skips=$(grep -c -e '^SKIP' -e 'skipped=[1-9]' -e 'sanitizer run skipped' "$outw")
echo "waa host suites: make test exit $ew, ap suite exit $ea," \
     "FAILED blocks $(grep -c '^FAILED' "$outw"), skips $skips"
evidence host-waa-tests.txt
[ "$ew" = 0 ] && [ "$ea" = 0 ] && [ "$skips" = 0 ] || e=1
exit $e
