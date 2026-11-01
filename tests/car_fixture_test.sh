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
mkdir -p "$F/jci/sm" "$F/jci/gui/framework/js" "$F/jci/gui/apps/system/js" "$F/jci/opera/opera_home" "$F/jci/scripts" "$F/data/log" "$F/data_persist" "$F/tmp" \
         "$F/proc/sys/kernel/random"
cp "$VERSION_INI" "$F/jci/version.ini"
cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"
cp "$ROOTFS/jci/gui/framework/js/Websockets.js" "$F/jci/gui/framework/js/"
cp "$ROOTFS/jci/gui/apps/system/js/systemApp.js" "$F/jci/gui/apps/system/js/"
cp "$ROOTFS/jci/opera/opera_home/opera.ini" "$F/jci/opera/opera_home/"
cp "$ROOTFS/jci/scripts/stage_1.sh" "$F/jci/scripts/"
cp "$ROOTFS/etc/syslog-ng.conf" "$F/data/log/syslog-ng.conf"
echo "123.45 100.00" > "$F/proc/uptime"
echo "0123456789abcdef" > "$F/proc/sys/kernel/random/boot_id"
echo "0.1 0.2 0.3 1/100 1" > "$F/proc/loadavg"
head -8 /proc/meminfo > "$F/proc/meminfo"
ORIG=$F.orig; mkdir -p "$ORIG"; trap 'rm -rf "$F" "$ORIG"' EXIT
# private copy of the package: failure tests corrupt payloads, never the shared out/cmutune
mkdir -p "$F/usb"; cp -r "$PKG" "$F/usb/cmutune"; PKG=$F/usb/cmutune
for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js jci/scripts/stage_1.sh data/log/syslog-ng.conf jci/gui/apps/system/js/systemApp.js jci/opera/opera_home/opera.ini; do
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
check 'phase1 on: version recorded' '[ "$(cat "$F/data_persist/cmu-tune/installed-version")" = "$(cat "$PKG/version.txt")" ]'
check 'phase1 on: cache raised too' '[ "$(m5 "$F/jci/opera/opera_home/opera.ini")" = "$(want /jci/opera/opera_home/opera.ini)" ] && menu | grep -q "^cache     : on"'
check 'phase1 on: menus hidden too' '[ "$(m5 "$F/jci/gui/apps/system/js/systemApp.js")" = "$(want /jci/gui/apps/system/js/systemApp.js)" ] && menu | grep -q "^menus     : on"'
check 'phase1 on: mx5dr reminder' 'echo "$o" | grep -q "mx5dr: run its menu 1"'
check 'phase1 on: only one syslog line differs' '[ "$(awk "NR==FNR {a[FNR]=\$0; next} a[FNR]!=\$0 {c++} END {print c+0}" "$ORIG/data/log/syslog-ng.conf" "$F/data/log/syslog-ng.conf")" = 1 ]'

o=$(menu 3)
check 'phase1 on twice: idempotent' 'echo "$o" | grep -q "phase1: already on"'

o=$(menu 2)
check 'profiler off refused while phase1 on' 'echo "$o" | grep -q "turn phase1 off first" && [ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'

o=$(menu 4)
for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf jci/gui/apps/system/js/systemApp.js jci/opera/opera_home/opera.ini; do
    check "phase1 off: $p byte-identical" "same $p"
done

# systemApp.js changed by another tool: phase 1 still goes on, that file is left alone
printf ' ' >> "$F/jci/gui/apps/system/js/systemApp.js"; cp -p "$F/jci/gui/apps/system/js/systemApp.js" "$F.sa"
o=$(menu 3)
check 'menus foreign: phase 1 on anyway, file untouched, warned' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: menus skipped (foreign)" && cmp -s "$F.sa" "$F/jci/gui/apps/system/js/systemApp.js"'
check 'menus foreign: the other optional item still applied' '[ "$(m5 "$F/jci/opera/opera_home/opera.ini")" = "$(want /jci/opera/opera_home/opera.ini)" ]'
o=$(menu 4)
check 'menus foreign: phase 1 off, file still untouched' 'echo "$o" | grep -q "^Phase 1 off" && cmp -s "$F.sa" "$F/jci/gui/apps/system/js/systemApp.js" && same jci/sm/sm.conf'
cp -p "$ORIG/jci/gui/apps/system/js/systemApp.js" "$F/jci/gui/apps/system/js/systemApp.js"; rm -f "$F.sa"

# systemApp.js cannot be replaced (directory read-only): phase 1 on, menus put back, warned
chmod 555 "$F/jci/gui/apps/system/js"
o=$(menu 3)
chmod 755 "$F/jci/gui/apps/system/js"
check 'menus swap fails: phase 1 on anyway, file original, warned' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: menus left as it was (off)" && same jci/gui/apps/system/js/systemApp.js'
o=$(menu 4)
check 'phase1 off: label' '[ "$(cat "$F/data_persist/cmu-tune/state")" = stock ]'
check 'phase1 off: version record removed' '[ ! -f "$F/data_persist/cmu-tune/installed-version" ]'

# ---- failure paths: phase 1 is all or nothing, and the output says what happened ----
P1FILES='jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf'
all_orig() { for p in $P1FILES; do same "$p" || return 1; done; }
PROB=$F/data_persist/cmu-tune/probation

# corrupt last payload: refused by the precheck before any file changes
cp -p "$PKG/payload/Websockets.js" "$F.ws"; printf 'x' >> "$PKG/payload/Websockets.js"
o=$(menu 3)
check 'bad last payload: refused, all original' 'echo "$o" | grep -q "bad payload for /jci/gui/framework/js/Websockets.js; nothing done" && all_orig && [ ! -f "$PROB" ]'
cp -p "$F.ws" "$PKG/payload/Websockets.js"; rm -f "$F.ws"

# last file cannot be replaced (directory read-only): the first two are put back
chmod 555 "$F/jci/gui/framework/js"
o=$(menu 3)
chmod 755 "$F/jci/gui/framework/js"
check 'swap fails on file 3: earlier files put back' 'echo "$o" | grep -q "every file is original again" && all_orig && [ ! -f "$PROB" ]'
check 'swap fails on file 3: state off' '[ "$(menu | grep "^phase1")" = "phase1    : off" ]'

# another tool edits sm_WCP.conf while it is staged (stub sync, first call only): not overwritten
mkdir -p "$F.cs"; cat > "$F.cs/sync" <<CS
#!/bin/sh
[ -f "$F.cs/done" ] && exit 0
case "\$(ls "$F/jci/sm/" 2>/dev/null)" in *sm_WCP.conf.cmutune-new*) echo '# other tool' >> "$F/jci/sm/sm_WCP.conf"; : > "$F.cs/done";; esac
exit 0
CS
chmod +x "$F.cs/sync"; cp -p "$F/jci/sm/sm_WCP.conf" "$F.wcp"
if [ "$(PATH=$F.cs:$PATH "$SHELL_BIN" -c 'command -v sync')" != "$F.cs/sync" ]; then
    echo "skip concurrent edit: $SHELL_BIN runs sync internally"
else
o=$(PATH=$F.cs:$PATH menu 3)
check 'concurrent edit: kept, ours put back, not called original' 'echo "$o" | grep -q "concurrent edit: /jci/sm/sm_WCP.conf" && echo "$o" | grep -q "could not put every file back (state foreign)" && grep -q "^# other tool" "$F/jci/sm/sm_WCP.conf" && same jci/sm/sm.conf && same jci/gui/framework/js/Websockets.js && [ -f "$PROB" ]'
rm -f "$PROB"
fi
cp -p "$F.wcp" "$F/jci/sm/sm_WCP.conf"; rm -rf "$F.cs" "$F.wcp"

# retry from mixed (sm.conf already ours) and file 3 fails: the whole item ends original
BK=$F/data_persist/cmu-tune/backup; mkdir -p "$BK"
cp -p "$ORIG/jci/sm/sm.conf" "$BK/jci__sm__sm.conf.orig"; cp -p "$PKG/payload/sm.conf" "$F/jci/sm/sm.conf"
chmod 555 "$F/jci/gui/framework/js"; o=$(menu 3); chmod 755 "$F/jci/gui/framework/js"
check 'mixed retry fails: all original, probation cleared' 'echo "$o" | grep -q "every file is original again" && all_orig && [ ! -f "$PROB" ]'
# same, but the earlier file's backup is gone: cannot be put back, so probation stays armed
cp -p "$PKG/payload/sm.conf" "$F/jci/sm/sm.conf"; mv "$BK/jci__sm__sm.conf.orig" "$F.bk"
chmod 555 "$F/jci/gui/framework/js"; o=$(menu 3); chmod 755 "$F/jci/gui/framework/js"
check 'mixed retry, no backup: told, probation kept' 'echo "$o" | grep -q "could not put every file back (state mixed)" && [ -f "$PROB" ] && ! echo "$o" | grep -q "original again"'
mv "$F.bk" "$BK/jci__sm__sm.conf.orig"; o=$(menu 4)
check 'mixed retry, no backup: phase1 off recovers' 'all_orig && [ ! -f "$PROB" ]'

# installed sm.conf edited by another tool, then file 3 fails: not "original", probation kept
cp -p "$PKG/payload/sm.conf" "$F/jci/sm/sm.conf"; echo '# other' >> "$F/jci/sm/sm.conf"
o=$(menu 3)
check 'foreign before retry: refused by precheck' 'echo "$o" | grep -q "changed by another tool"'
cp -p "$ORIG/jci/sm/sm.conf" "$F/jci/sm/sm.conf"

# phase 1 on, console line restored by hand, retry fails at the console: label back to stock
o=$(menu 3); cp -p "$ORIG/data/log/syslog-ng.conf" "$F/data/log/syslog-ng.conf"
chmod 555 "$F/data/log"; o=$(menu 3); chmod 755 "$F/data/log"
check 'retry fails at console: services original, label stock' 'all_orig && [ ! -f "$PROB" ] && [ "$(cat "$F/data_persist/cmu-tune/state")" = stock ]'

# mixed retry, payload of an already-installed file breaks between the menu's precheck and the
# swap: modelled by a missing backup of a mixed file plus a corrupt later payload -> refused;
# whatever the path, probation is disarmed only when every file reads back original
cp -p "$PKG/payload/sm.conf" "$F/jci/sm/sm.conf"
cp -p "$PKG/payload/Websockets.js" "$F.ws"; printf 'x' >> "$PKG/payload/Websockets.js"
echo 0 > "$PROB"; o=$(menu 3)
cp -p "$F.ws" "$PKG/payload/Websockets.js"; rm -f "$F.ws"
check 'mixed + refused early: probation kept, label not reset' '[ -f "$PROB" ] && [ "$(menu | grep "^phase1")" = "phase1    : mixed" ]'
o=$(menu 4); rm -f "$PROB"
check 'mixed + refused early: phase1 off recovers' 'all_orig'

# syslog-ng.conf in an unexpected shape: refused before the service files change
cp -p "$F/data/log/syslog-ng.conf" "$F.sl"; echo '  destination(d_dummy);' >> "$F/data/log/syslog-ng.conf"
o=$(menu 3)
check 'syslog shape: refused, services untouched' 'echo "$o" | grep -q "unexpected shape; nothing done" && same jci/sm/sm.conf && same jci/sm/sm_WCP.conf && same jci/gui/framework/js/Websockets.js && [ ! -f "$PROB" ]'
cp -p "$F.sl" "$F/data/log/syslog-ng.conf"; rm -f "$F.sl"

# console edit fails after the services changed: services put back, told nothing changed
chmod 555 "$F/data/log"
o=$(menu 3)
chmod 755 "$F/data/log"
check 'console fails late: services put back' 'echo "$o" | grep -q "phase1 not turned on; every file is original again" && all_orig && [ ! -f "$PROB" ]'
check 'console fails late: no success line' '! echo "$o" | grep -q "^Phase 1 on"'

# mixed (left by an interrupted run): shown as mixed, phase1 off restores everything
cp -p "$PKG/payload/sm.conf" "$F/jci/sm/sm.conf"; mkdir -p "$F/data_persist/cmu-tune/backup"
cp -p "$ORIG/jci/sm/sm.conf" "$F/data_persist/cmu-tune/backup/jci__sm__sm.conf.orig"
check 'mixed: reported' '[ "$(menu | grep "^phase1")" = "phase1    : mixed" ]'
o=$(menu 4)
check 'mixed: phase1 off restores all' 'echo "$o" | grep -q "^Phase 1 off" && all_orig'

# phase1 off with the console line edited by someone else: services restored, warning only
o=$(menu 3)
echo '  destination(d_dummy);' >> "$F/data/log/syslog-ng.conf"
cp -p "$F/data/log/syslog-ng.conf" "$F.sl"
o=$(menu 4)
check 'off with foreign console: services original' 'same jci/sm/sm.conf && same jci/sm/sm_WCP.conf && same jci/gui/framework/js/Websockets.js && [ ! -f "$PROB" ]'
check 'off with foreign console: warned, line kept' 'echo "$o" | grep -q "WARN: syslog console line left quiet" && echo "$o" | grep -q "^Phase 1 off" && cmp -s "$F.sl" "$F/data/log/syslog-ng.conf"'
cp -p "$ORIG/data/log/syslog-ng.conf" "$F/data/log/syslog-ng.conf"; rm -f "$F.sl" "$F/data_persist/cmu-tune/backup/syslog-ng.conf.orig"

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
boot() { CMUTUNE_POLL_END=0 CMUTUNE_CONFIRM_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/boot.sh" >/dev/null 2>&1; }
boot
check 'probation: 1 after an unconfirmed boot' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 1 ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
boot
check 'probation: 2, still phase 1' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 2 ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
check 'probation: menus hidden before the rollback' '[ "$(m5 "$F/jci/gui/apps/system/js/systemApp.js")" = "$(want /jci/gui/apps/system/js/systemApp.js)" ]'
boot
for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf jci/gui/apps/system/js/systemApp.js jci/opera/opera_home/opera.ini; do
    check "rollback: $p byte-identical" "same $p"
done
check 'rollback: label stock, probation cleared' '[ "$(cat "$F/data_persist/cmu-tune/state")" = stock ] && [ ! -f "$F/data_persist/cmu-tune/probation" ]'
check 'rollback: record written' '[ -n "$(ls "$F"/data_persist/cmu-tune/logs/rollback-*.txt 2>/dev/null)" ]'
check 'rollback: profiler hook kept' '[ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'
o=$(menu)
check 'rollback: menu shows it' 'echo "$o" | grep -q "ROLLBACK happened"'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

# rollback where an optional file cannot be restored (directory read-only): services back,
# probation kept so the next boot retries the optional file
o=$(menu 3); boot; boot
chmod 555 "$F/jci/gui/apps/system/js"; boot; chmod 755 "$F/jci/gui/apps/system/js"
check 'rollback, optional stuck: services original, probation kept' 'same jci/sm/sm.conf && [ -f "$PROB" ] && grep -q "optional_left=menus" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt; boot
check 'rollback, optional stuck: next boot finishes it' 'same jci/gui/apps/system/js/systemApp.js && [ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

# phase1 off with an optional file stuck: refused as incomplete, rollback pending (3) so the
# next boot retries, and the profiler hook cannot be removed meanwhile
o=$(menu 3); chmod 555 "$F/jci/gui/apps/system/js"; o=$(menu 4)
check 'off, optional stuck: not reported off, rollback pending' 'echo "$o" | grep -q "optional files not all original (menus" && [ "$(cat "$PROB")" = 3 ] && same jci/sm/sm.conf'
o=$(menu 2)
check 'off, optional stuck: profiler kept' 'echo "$o" | grep -q "optional files not original yet" && [ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'
chmod 755 "$F/jci/gui/apps/system/js"; boot
check 'off, optional stuck: next boot restores it' 'same jci/gui/apps/system/js/systemApp.js && [ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

# rollback that cannot finish (backup gone): probation kept, record says so, retried next boot
o=$(menu 3)
echo 2 > "$PROB"; mv "$F/data_persist/cmu-tune/backup/jci__sm__sm.conf.orig" "$F.bk"
boot
check 'rollback incomplete: probation kept' '[ -f "$PROB" ] && grep -q "^result=incomplete" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
mv "$F.bk" "$F/data_persist/cmu-tune/backup/jci__sm__sm.conf.orig"
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt
boot
check 'rollback retried next boot: restored' 'all_orig && [ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

# confirmation: fake ps lists the main UI (per poll, from a script file); fake usleep advances
# the fixture clock by 1 s per poll. Opera's PID comes from $STUB/opera.pids, one line per
# second from uptime 120 (last line repeats); an empty line means the UI is not running then.
STUB=$F.stub; mkdir -p "$STUB"; trap 'rm -rf "$F" "$ORIG" "$STUB"' EXIT
cat > "$STUB/ps" <<PS
#!/bin/sh
n=\$((\$(cut -d' ' -f1 "$F/proc/uptime" | cut -d. -f1) - 119))
pid=\$(sed -n "\${n}p" "$STUB/opera.pids"); [ \$n -le \$(wc -l < "$STUB/opera.pids") ] || pid=\$(tail -n 1 "$STUB/opera.pids")
echo '  266 cmu  0:01 {[SM]MainThread} /jci/sm/sm -f /jci/sm/sm.conf -e /tmp/smevents.txt'
[ -n "\$pid" ] || exit 0
echo ' 1200 cmu  0:03 {L_jciMMUI} /jci/sm/sm_svclauncher -l jciMMUI /jci/mmui/svcjcimmui.so 0 -a'
echo " \$pid cmu  0:09 /jci/opera/opera -u /jci/gui/index.html"
PS
cat > "$STUB/usleep" <<'US'
#!/bin/sh
u=$(cut -d' ' -f1 "$CMUTUNE_ROOT/proc/uptime" | cut -d. -f1); echo "$((u + 1)).00 1.00" > "$CMUTUNE_ROOT/proc/uptime"
US
chmod +x "$STUB/ps" "$STUB/usleep"
uiboot() {  # $1: opera PID script (one per line)
    printf '%s\n' "$@" > "$STUB/opera.pids"
    echo "120.00 1.00" > "$F/proc/uptime"
    PATH=$STUB:$PATH CMUTUNE_POLL_END=125 CMUTUNE_CONFIRM_HOLD=5 CMUTUNE_CONFIRM_END=140 CMUTUNE_SNAP_AT=${SNAP:-0} \
        "$SHELL_BIN" "$F/data_persist/cmu-tune/boot.sh" >/dev/null 2>&1
    log=$(ls "$F"/data_persist/cmu-tune/logs/boot-*.txt | sort | tail -n 1)
}
o=$(menu 3)

# armed during this boot (probation 0): the running UI uses the old files, nothing confirmed
uiboot_nocount() { mv "$F/data_persist/cmu-tune/boot.sh" "$F.boot"; printf '#!/bin/sh\nexec "%s"\n' "$F/data_persist/cmu-tune/profiler.sh" > "$F/data_persist/cmu-tune/boot.sh"; chmod +x "$F/data_persist/cmu-tune/boot.sh"; uiboot "$@"; mv -f "$F.boot" "$F/data_persist/cmu-tune/boot.sh"; }
uiboot_nocount 1300
check 'armed this boot: not confirmed' '[ "$(cat "$PROB")" = 0 ] && ! grep -q "^confirmed" "$log" && ! grep -q "^unconfirmed" "$log"'

# UI comes up and then disappears: never confirmed, probation stays, the loss is logged;
# the snapshot still comes at SNAP_AT while the watch goes on
SNAP=130 uiboot 1300 1300 ''
check 'flapping UI: not confirmed' '[ -f "$PROB" ] && grep -q "^ui_lost 122" "$log" && grep -q "^unconfirmed" "$log" && ! grep -q "^confirmed" "$log"'
check 'flapping UI: snapshot on time' 'grep -q "^snapshot_uptime=130" "$log"'

# Opera restarts (new PID) once: the count starts again from the new PID
echo 0 > "$PROB"
uiboot 1300 1300 1300 1301
check 'restarted UI: count restarts, then confirmed' 'grep -q "^ui_restart 123.00 was=1200 1300 now=1200 1301" "$log" && grep -q "^confirmed 128.00 hold=5 pids=1200 1301" "$log" && [ ! -f "$PROB" ]'
check 'confirm: phase 1 still on' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
check 'confirm: milestones recorded' 'grep -q "^milestone mmui 120" "$log" && grep -q "^milestone opera 120" "$log"'
check 'confirm: label phase1 in log' 'grep -q "^state=phase1" "$log"'

# stable UI: confirmed after HOLD seconds, past POLL_END if needed
echo 0 > "$PROB"
uiboot 1300
check 'stable UI: confirmed after the hold' 'grep -q "^confirmed 125.00 hold=5 pids=1200 1300" "$log" && [ ! -f "$PROB" ]'

# screen confirmed by a button press (menu 7, used by the touch screen)
echo 1 > "$PROB"; o=$(menu 7)
check 'touch confirm: probation cleared, recorded' '[ ! -f "$PROB" ] && grep -q "^touch_confirmed" "$F/data_persist/cmu-tune/logs/ui-confirm.txt"'
o=$(menu 7)
check 'touch confirm: nothing pending is harmless' 'echo "$o" | grep -q "No screen confirmation pending"'
echo 0 > "$PROB"; o=$(menu 7)
check 'touch confirm: armed this boot is not confirmed' '[ "$(cat "$PROB")" = 0 ] && echo "$o" | grep -q "Restart first"'
echo 3 > "$PROB"; o=$(menu 7)
check 'touch confirm: rollback pending is not confirmed' '[ "$(cat "$PROB")" = 3 ] && echo "$o" | grep -q "Rollback pending"'
echo 3 > "$PROB"; uiboot_nocount 1300
check 'profiler: rollback pending is not confirmed' '[ "$(cat "$PROB")" = 3 ] && ! grep -q "^confirmed" "$log"'
rm -f "$PROB"

o=$(menu 4 2)
for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf jci/scripts/stage_1.sh; do
    check "final off: $p byte-identical" "same $p"
done

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
