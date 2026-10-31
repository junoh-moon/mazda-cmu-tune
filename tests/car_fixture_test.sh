#!/bin/sh
# Host fixture test for the cmu-tune USB menu (out/cmutune, built by tools/build_package.py).
# Usage: sh tests/car_fixture_test.sh <car sm dir> <stock rootfs>
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
PKG=$REPO/out/cmutune
CAR_SM=$1; ROOTFS=$2
VERSION_INI=$CAR_SM/../version.ini
SHELL_BIN=${TEST_SHELL:-sh}
pass=0; failn=0
ok() { pass=$((pass+1)); echo "ok   $*"; }
bad() { failn=$((failn+1)); echo "FAIL $*"; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

F=$(mktemp -d)
trap 'rm -rf "$F"' EXIT
mkdir -p "$F/jci/sm" "$F/jci/gui/framework/js" "$F/jci/scripts" "$F/data/log" "$F/data_persist" "$F/tmp" \
         "$F/proc/sys/kernel/random"
cp "$VERSION_INI" "$F/jci/version.ini"
cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"
cp "$ROOTFS/jci/gui/framework/js/Websockets.js" "$F/jci/gui/framework/js/"
cp "$ROOTFS/jci/scripts/stage_1.sh" "$F/jci/scripts/"
cp "$ROOTFS/etc/syslog-ng.conf" "$F/data/log/syslog-ng.conf"
echo "123.45 100.00" > "$F/proc/uptime"
echo "0123456789abcdef" > "$F/proc/sys/kernel/random/boot_id"
echo "0.1 0.2 0.3 1/100 1" > "$F/proc/loadavg"
head -8 /proc/meminfo > "$F/proc/meminfo"
ORIG=$F.orig; mkdir -p "$ORIG"; trap 'rm -rf "$F" "$ORIG"' EXIT
for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js jci/scripts/stage_1.sh data/log/syslog-ng.conf; do
    mkdir -p "$ORIG/$(dirname "$p")"; cp -p "$F/$p" "$ORIG/$p"
done
export CMUTUNE_ROOT=$F
menu() { printf '%s\n' "$@" 0 | "$SHELL_BIN" "$PKG/menu" 2>&1; }
same() { cmp -s "$F/$1" "$ORIG/$1"; }
m5() { md5sum "$1" | cut -d' ' -f1; }
want() { awk -v t="$1" '$2==t {print $4}' "$PKG/manifest.txt"; }

o=$(menu)
check 'initial: profiler off' 'echo "$o" | grep -q "^profiler  : off"'
check 'initial: phase1 off' 'echo "$o" | grep -q "^phase1    : off"'
check 'initial: console stock' 'echo "$o" | grep -q "^console   : off"'
check 'initial: firmware ok' 'echo "$o" | grep -q "^firmware  : ok"'

o=$(menu 1)
check 'profiler on: stage_1 swapped' '[ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'
check 'profiler on: profiler installed' '[ -x "$F/data_persist/cmu-tune/profiler.sh" ]'
check 'profiler on: backup kept' '[ -f "$F/data_persist/cmu-tune/backup/jci__scripts__stage_1.sh.orig" ]'
check 'profiler on: mode kept' '[ "$(stat -c %a "$F/jci/scripts/stage_1.sh")" = "$(stat -c %a "$ORIG/jci/scripts/stage_1.sh")" ]'

o=$(menu 3)
check 'phase1 on: sm.conf' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
check 'phase1 on: sm_WCP.conf' '[ "$(m5 "$F/jci/sm/sm_WCP.conf")" = "$(want /jci/sm/sm_WCP.conf)" ]'
check 'phase1 on: Websockets.js' '[ "$(m5 "$F/jci/gui/framework/js/Websockets.js")" = "$(want /jci/gui/framework/js/Websockets.js)" ]'
check 'phase1 on: console line replaced' '! grep -q "destination(d_console);" "$F/data/log/syslog-ng.conf" && grep -q "^[[:space:]]*destination(d_dummy);" "$F/data/log/syslog-ng.conf"'
check 'phase1 on: label' '[ "$(cat "$F/data_persist/cmu-tune/state")" = phase1 ]'
check 'phase1 on: mx5dr reminder' 'echo "$o" | grep -q "mx5dr: run its menu 1"'
check 'phase1 on: only one syslog line differs' '[ "$(awk "NR==FNR {a[FNR]=\$0; next} a[FNR]!=\$0 {c++} END {print c+0}" "$ORIG/data/log/syslog-ng.conf" "$F/data/log/syslog-ng.conf")" = 1 ]'

o=$(menu 3)
check 'phase1 on twice: idempotent' 'echo "$o" | grep -q "phase1: already on"'

o=$(menu 2)
check 'profiler off refused while phase1 on' 'echo "$o" | grep -q "turn phase1 off first" && [ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'

o=$(menu 4)
for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf; do
    check "phase1 off: $p byte-identical" "same $p"
done
check 'phase1 off: label' '[ "$(cat "$F/data_persist/cmu-tune/state")" = stock ]'

# foreign edit: nothing may change
printf ' ' >> "$F/jci/sm/sm.conf"
o=$(menu 3)
check 'foreign: refused' 'echo "$o" | grep -q "changed by another tool"'
check 'foreign: Websockets.js untouched' 'same jci/gui/framework/js/Websockets.js'
check 'foreign: syslog untouched' 'same data/log/syslog-ng.conf'
cp -p "$ORIG/jci/sm/sm.conf" "$F/jci/sm/sm.conf"

# firmware mismatch
sed -i 's/74.00.324/74.00.331/' "$F/jci/version.ini"
o=$(menu 3)
check 'firmware mismatch: refused' 'echo "$o" | grep -q "firmware is not NA 74.00.324A"'
check 'firmware mismatch: sm.conf untouched' 'same jci/sm/sm.conf'
cp "$VERSION_INI" "$F/jci/version.ini"

# profiler run (no waiting in the fixture)
CMUTUNE_POLL_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/profiler.sh"
log=$(ls "$F"/data_persist/cmu-tune/logs/boot-*.txt 2>/dev/null | head -1)
check 'profiler: wrote a boot log' '[ -n "$log" ] && grep -q "^schema=1" "$log" && grep -q "^state=stock" "$log" && grep -q "^snapshot_uptime=123.45" "$log"'

o=$(menu 5)
check 'export: logs on USB' '[ -f "$(dirname "$PKG")/cmutune-logs/status.txt" ]'
rm -rf "$(dirname "$PKG")/cmutune-logs"

o=$(menu 2)
check 'profiler off: stage_1 byte-identical' 'same jci/scripts/stage_1.sh'
check 'profiler off: logs kept' '[ -n "$(ls "$F"/data_persist/cmu-tune/logs/boot-*.txt 2>/dev/null)" ]'

# ---- probation and automatic rollback (boot.sh) ----
o=$(menu 3)
check 'phase1 needs profiler: refused while profiler off' 'echo "$o" | grep -q "turn the profiler on first"'
o=$(menu 1 3)
check 'probation: armed at 0' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 0 ]'
check 'probation: runtime copied' '[ -x "$F/data_persist/cmu-tune/boot.sh" ] && [ -f "$F/data_persist/cmu-tune/manifest.txt" ]'
boot() { CMUTUNE_POLL_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/boot.sh" >/dev/null 2>&1; }
boot
check 'probation: 1 after an unconfirmed boot' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 1 ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
boot
check 'probation: 2, still phase 1' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 2 ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
boot
for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf; do
    check "rollback: $p byte-identical" "same $p"
done
check 'rollback: label stock, probation cleared' '[ "$(cat "$F/data_persist/cmu-tune/state")" = stock ] && [ ! -f "$F/data_persist/cmu-tune/probation" ]'
check 'rollback: record written' '[ -n "$(ls "$F"/data_persist/cmu-tune/logs/rollback-*.txt 2>/dev/null)" ]'
check 'rollback: profiler hook kept' '[ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'
o=$(menu)
check 'rollback: menu shows it' 'echo "$o" | grep -q "ROLLBACK happened"'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

# confirmation: fake ps lists the main UI; fake usleep advances the fixture clock by 1 s
STUB=$F.stub; mkdir -p "$STUB"; trap 'rm -rf "$F" "$ORIG" "$STUB"' EXIT
cat > "$STUB/ps" <<'PS'
#!/bin/sh
echo '  266 cmu  0:01 {[SM]MainThread} /jci/sm/sm -f /jci/sm/sm.conf -e /tmp/smevents.txt'
echo ' 1200 cmu  0:03 {L_jciMMUI} /jci/sm/sm_svclauncher -l jciMMUI /jci/mmui/svcjcimmui.so 0 -a'
echo ' 1300 cmu  0:09 /jci/opera/opera -u /jci/gui/index.html'
PS
cat > "$STUB/usleep" <<'US'
#!/bin/sh
u=$(cut -d' ' -f1 "$CMUTUNE_ROOT/proc/uptime" | cut -d. -f1); echo "$((u + 1)).00 1.00" > "$CMUTUNE_ROOT/proc/uptime"
US
chmod +x "$STUB/ps" "$STUB/usleep"
o=$(menu 3)
echo "120.00 1.00" > "$F/proc/uptime"
PATH=$STUB:$PATH CMUTUNE_POLL_END=125 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/boot.sh" >/dev/null 2>&1
log=$(ls -t "$F"/data_persist/cmu-tune/logs/boot-*.txt | head -1)
check 'confirm: probation cleared after UI seen' '[ ! -f "$F/data_persist/cmu-tune/probation" ]'
check 'confirm: phase 1 still on' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
check 'confirm: milestones recorded' 'grep -q "^milestone mmui 120" "$log" && grep -q "^milestone opera 120" "$log" && grep -q "^confirmed 120" "$log"'
check 'confirm: label phase1 in log' 'grep -q "^state=phase1" "$log"'
o=$(menu 4 2)
for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf jci/scripts/stage_1.sh; do
    check "final off: $p byte-identical" "same $p"
done

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
