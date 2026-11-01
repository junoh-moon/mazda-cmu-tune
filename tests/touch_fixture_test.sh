#!/bin/sh
# Host fixture test for the touch front end (car/touch.sh) and the USB entry name.
# A stub jci-dialog answers from a script; a stub mazda-aa-dr (trial, touch.sh) records calls.
# Usage: sh tests/touch_fixture_test.sh <car sm dir> <stock rootfs>   (after tools/build_package.py)
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
PKG=$REPO/out/cmutune
CAR_SM=$1; ROOTFS=$2
SHELL_BIN=${TEST_SHELL:-sh}
pass=0; failn=0
ok() { pass=$((pass+1)); echo "ok   $*"; }
bad() { failn=$((failn+1)); echo "FAIL $*"; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

F=$(mktemp -d); trap 'rm -rf "$F"' EXIT
U=$F/tmp/mnt/sda1
mkdir -p "$F/jci/sm" "$F/jci/gui/framework/js" "$F/jci/scripts" "$F/jci/tools" "$F/data/log" \
         "$F/data_persist/mx5-aa-dr" "$F/proc/sys/kernel/random" "$U"
cp "$CAR_SM/../version.ini" "$F/jci/version.ini"
cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"
cp "$ROOTFS/jci/gui/framework/js/Websockets.js" "$F/jci/gui/framework/js/"
cp "$ROOTFS/jci/scripts/stage_1.sh" "$F/jci/scripts/"
cp "$ROOTFS/etc/syslog-ng.conf" "$F/data/log/syslog-ng.conf"
echo "123.45 100.00" > "$F/proc/uptime"
echo "0123456789abcdef" > "$F/proc/sys/kernel/random/boot_id"
echo "0.1 0.2 0.3 1/100 1" > "$F/proc/loadavg"
head -8 /proc/meminfo > "$F/proc/meminfo"
cp -r "$PKG" "$U/cmutune"
echo cmutune-touch-v1 > "$U/CMUTUNE.ID"
: > "$F/data_persist/mx5-aa-dr/installed.txt"
ORIG_SM=$(md5sum "$F/jci/sm/sm.conf" | cut -d' ' -f1)

# stub dialog: --info returns 0; --confirm / --3-button-dialog return the next scripted answer
ANS=$F/answers; DLOG=$F/dialogs
cat > "$F/jci/tools/jci-dialog" <<EOF
#!/bin/sh
kind=\$1; text=''
for a in "\$@"; do case "\$a" in --text=*) text=\${a#--text=};; esac; done
echo "\$kind|\$text" >> "$DLOG"
[ "\$kind" = --info ] && exit 0
a=\$(head -n 1 "$ANS" 2>/dev/null); sed -i 1d "$ANS" 2>/dev/null
[ -n "\$a" ] || { echo NO_ANSWER >> "$DLOG"; exit 9; }
exit "\$a"
EOF
# stub mazda-aa-dr at the USB root
cat > "$U/trial" <<EOF
#!/bin/sh
args=\$(cat | tr '\n' ' ')
echo "\$args" >> "$F/trial.calls"
case "\$args" in
  '1 0 '|'1 ') if [ -f "$F/trial.fail1" ]; then   # fails once; Websockets.js dir then read-only
                 rm -f "$F/trial.fail1"; chmod 555 "$F/jci/gui/framework/js"; echo 'FAIL: late'; exit 1; fi
               if [ -f "$F/trial.fail" ]; then echo 'FAIL: Invalid bundle manifest path'; exit 1; fi
               echo 'Installation finished';;
  '5 ') echo 'reboot requested';;
esac
EOF
echo "echo mx5dr-touch >> '$F/trial.calls'" > "$U/touch.sh"
chmod +x "$F/jci/tools/jci-dialog"

export CMUTUNE_ROOT=$F CMUTUNE_WAIT_MAX=0
LOG_U=$U/cmutune-touch-log.txt
touch_run() { : > "$DLOG"; printf '%s\n' "$@" > "$ANS"; "$SHELL_BIN" "$U/cmutune/touch.sh" >/dev/null 2>&1; }
m5() { md5sum "$1" | cut -d' ' -f1; }
want() { awk -v t="$1" '$2==t {print $4}' "$PKG/manifest.txt"; }
calls() { cat "$F/trial.calls" 2>/dev/null | tr '\n' '|'; }
left() { [ ! -s "$ANS" ]; }

# 1. fresh: MEASURE -> START -> LATER
touch_run 2 1 0
check 'measure on: profiler on' '[ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'
check 'measure on: no mx5dr call' '[ ! -f "$F/trial.calls" ] && left'
check 'measure on: status shown' 'grep -q "Measuring: off" "$DLOG"'

# 2. cancel paths change nothing
touch_run 1 2 0
check 'phase1 cancel: sm.conf untouched' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ] && [ ! -f "$F/trial.calls" ]'
touch_run
check 'dialog closed: nothing changed' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ] && grep -q NO_ANSWER "$DLOG"'

# 3. phase 1 on -> mx5dr re-registered -> RESTART (no boot log yet, wait limit 0) -> trial 5
touch_run 1 2 1 1
check 'phase1 on: sm.conf payload' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
check 'phase1 on: mx5dr menu 1 then restart via trial 5' '[ "$(calls)" = "1 0 |5 |" ]'
rm -f "$F/trial.calls"

# 3b. a press right after turning phase 1 on (no boot yet) does not confirm it
check 'press before restart: probation kept at 0' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 0 ]'
echo 1 > "$F/data_persist/cmu-tune/probation"; touch_run 1 1
check 'press after a boot: screen confirmed' '[ ! -f "$F/data_persist/cmu-tune/probation" ] && grep -q "^touch_confirmed" "$F/data_persist/cmu-tune/logs/ui-confirm.txt"'

# 4. SAVE LOGS from the phase 1 MORE page
touch_run 1 0 1
check 'phase1 on: SAVE LOGS from MORE' '[ -d "$U/cmutune-logs" ]'
rm -rf "$U/cmutune-logs"

# 5. phase 1 off with mx5dr failing: stays off, restart offered with the warning
: > "$F/trial.fail"
touch_run 1 2 1 0
check 'phase1 off: original sm.conf' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ]'
check 'phase1 off: warning shown' 'grep -q "stays off until you" "$DLOG"'

# 6. phase 1 on with mx5dr failing: rolled back to off
rm -f "$F/trial.calls"
touch_run 1 2 1
check 'phase1 on + mx5dr fail: reverted to original' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ]'
check 'phase1 on + mx5dr fail: told' 'grep -q "turned back off" "$DLOG"'
check 'phase1 on + mx5dr fail: no restart' '! grep -q "^5 " "$F/trial.calls"'
check 'phase1 on + mx5dr fail: registered again after the revert' '[ "$(calls)" = "1 0 |1 0 |" ]'
rm -f "$F/trial.fail" "$F/trial.calls"

# 7. mx5dr not installed: no re-registration call
rm -f "$F/data_persist/mx5-aa-dr/installed.txt"
touch_run 1 2 1 0
check 'no mx5dr install: phase1 on without trial' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ] && [ ! -f "$F/trial.calls" ]'
: > "$F/data_persist/mx5-aa-dr/installed.txt"

# 8. automatic rollback record -> UPDATE: logs exported, mx5dr re-registered, record moved
echo reason=test > "$F/data_persist/cmu-tune/logs/rollback-7.txt"
touch_run 1 0
check 'rollback: logs exported' '[ -f "$U/cmutune-logs/rollback-7.txt" ]'
check 'rollback: mx5dr re-registered' '[ "$(calls)" = "1 0 |" ]'
check 'rollback: record moved' '[ ! -f "$F/data_persist/cmu-tune/logs/rollback-7.txt" ] && [ -f "$F/data_persist/cmu-tune/logs/seen/rollback-7.txt" ]'
rm -rf "$U/cmutune-logs" "$F/trial.calls"

# 8b. phase 1 fails late inside the menu (console step): files checked, truly unchanged
SM_SUMS() { cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum; }
chmod 555 "$F/data/log"; touch_run 1 2 1; chmod 755 "$F/data/log"
check 'late failure: told nothing changed, no mx5dr call' 'grep -q "Nothing changed" "$DLOG" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ] && [ ! -f "$F/trial.calls" ] && left'

# 8c. mixed (an earlier run stopped half way): RESTORE puts originals back and re-registers
BK=$F/data_persist/cmu-tune/backup; mkdir -p "$BK"; cp -p "$F/jci/sm/sm.conf" "$BK/jci__sm__sm.conf.orig"
cp -p "$U/cmutune/payload/sm.conf" "$F/jci/sm/sm.conf"
touch_run 0
check 'mixed, LATER: offered RESTORE, nothing changed' 'grep -q "did not finish" "$DLOG" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ] && [ ! -f "$F/trial.calls" ]'
touch_run 1 0
check 'mixed, RESTORE: original, mx5dr re-registered' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ] && [ "$(calls)" = "1 0 |" ] && grep -q "Original files are back" "$DLOG"'
rm -f "$F/trial.calls"

# 8d. automatic rollback could not finish (phase 1 still on): RESTORE first, then records archived
touch_run 1 2 1 0; rm -f "$F/trial.calls"
echo result=incomplete > "$F/data_persist/cmu-tune/logs/rollback-8.txt"
touch_run 1 0
check 'unfinished rollback: originals back, mx5dr updated' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ] && [ "$(calls)" = "1 0 |" ] && grep -q "rollback did not finish" "$DLOG"'
check 'unfinished rollback: record exported and moved' '[ -f "$U/cmutune-logs/rollback-8.txt" ] && [ ! -f "$F/data_persist/cmu-tune/logs/rollback-8.txt" ]'
rm -rf "$U/cmutune-logs" "$F/trial.calls"

# 8e. menu reports failure although the files read "on": not treated as success, RESTORE offered
mv "$U/cmutune/menu" "$U/cmutune/menu.real"
printf '%s\n' '#!/bin/sh' 'in=$(cat); printf "%s\n" "$in" | sh "$(dirname "$0")/menu.real"; rc=$?' 'case "$in" in 3*) exit 1;; esac; exit $rc' > "$U/cmutune/menu"
touch_run 1 2 1 1 0
mv -f "$U/cmutune/menu.real" "$U/cmutune/menu"
check 'menu failed, files on: RESTORE path, originals back' 'grep -q "did not finish" "$DLOG" && ! grep -q "Phase 1 is on" "$DLOG" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ] && [ "$(calls)" = "1 0 |" ]'
rm -f "$F/trial.calls"

# 8f. install fails once after phase 1 on, and the revert ends mixed; LATER on RESTORE:
#     the safety net still registers mazda-aa-dr against the files now in place
: > "$F/trial.fail1"
touch_run 1 2 1 0
chmod 755 "$F/jci/gui/framework/js"
check 'failed install + mixed revert: registered again at exit' '[ "$(calls)" = "1 0 |1 0 |" ] && grep -q "safety net: registering" "$LOG_U" && grep -q "could not be turned back off" "$DLOG" && grep -q "was updated for the" "$DLOG"'
rm -f "$F/trial.calls"; touch_run 1 0; rm -f "$F/trial.calls"
check 'failed install + mixed revert: RESTORE recovers' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ] && [ "$(m5 "$F/jci/gui/framework/js/Websockets.js")" != "$(want /jci/gui/framework/js/Websockets.js)" ]'

# 8g. unfinished automatic rollback (probation 3, mixed) and RESTORE fails again: the button
#     press must not end probation, so the next boot retries the rollback
BK=$F/data_persist/cmu-tune/backup
cp -p "$U/cmutune/payload/sm.conf" "$F/jci/sm/sm.conf"; mv "$BK/jci__sm__sm.conf.orig" "$F.bk"
echo 3 > "$F/data_persist/cmu-tune/probation"; echo result=incomplete > "$F/data_persist/cmu-tune/logs/rollback-9.txt"
touch_run 1 0
check 'rollback pending + RESTORE fails: probation kept' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 3 ]'
mv "$F.bk" "$BK/jci__sm__sm.conf.orig"; touch_run 1 0
check 'rollback pending + RESTORE works: probation ended' '[ ! -f "$F/data_persist/cmu-tune/probation" ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$ORIG_SM" ]'
rm -rf "$U/cmutune-logs" "$F/trial.calls"

# 9. RESTART waits for this boot's log only when missing; with the log present it restarts at once
touch_run 1 2 1 0       # phase1 off again (state: profiler on, phase1 off)
rm -f "$F/trial.calls"
: > "$F/data_persist/cmu-tune/logs/boot-0099-01234567.txt"
CMUTUNE_WAIT_MAX=100000 touch_run 2
check 'restart: logged boot restarts without waiting' '[ "$(calls)" = "5 |" ] && ! grep -q "Saving this boot" "$DLOG"'
rm -f "$F/trial.calls"

# 9b. without this boot's log, RESTART shows the wait first (one 10 s round, then the limit)
rm -f "$F/data_persist/cmu-tune/logs/boot-0099-01234567.txt"
mkdir -p "$F/stub"; printf '%s\n' '#!/bin/sh' "u=\$(cut -d' ' -f1 '$F/proc/uptime' | cut -d. -f1); echo \"\$((u + \$1)).00 1.00\" > '$F/proc/uptime'" > "$F/stub/sleep"; chmod +x "$F/stub/sleep"
PATH=$F/stub:$PATH CMUTUNE_WAIT_MAX=124 touch_run 2
echo "123.45 100.00" > "$F/proc/uptime"
check 'restart: waits for the boot log first' 'grep -q "Saving this boot" "$DLOG" && [ "$(calls)" = "5 |" ]'
rm -f "$F/trial.calls"

# 10. MX5 AA DR button opens its own screen
touch_run 0
check 'mx5dr button: its touch.sh ran' '[ "$(calls)" = "mx5dr-touch|" ]'
rm -f "$F/trial.calls"

# 11. foreign sm.conf / firmware mismatch: nothing changes
printf ' ' >> "$F/jci/sm/sm.conf"; S=$(m5 "$F/jci/sm/sm.conf")
touch_run 1 2 1 1
check 'foreign: refused, untouched' 'grep -q "changed by another tool" "$DLOG" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$S" ] && [ ! -f "$F/trial.calls" ]'
cp "$CAR_SM/sm.conf" "$F/jci/sm/sm.conf"
sed -i 's/74.00.324/74.00.331/' "$F/jci/version.ini"
touch_run 0
check 'firmware mismatch: told, mx5dr screen offered' 'grep -q "not NA 74.00.324A" "$DLOG" && [ "$(calls)" = "mx5dr-touch|" ]'
cp "$CAR_SM/../version.ini" "$F/jci/version.ini"
rm -f "$F/trial.calls"

# 12. USB entry: the .up name expression starts touch.sh only when exactly one CMUTUNE.ID exists
NAME=$(python3 -c "import sys; sys.path.insert(0,'$REPO/tools'); import make_entry; print(make_entry.ENTRY_NAME)")
cat > "$U/cmutune/touch.sh.real" < "$U/cmutune/touch.sh"
echo "echo entry-ran >> '$F/entry.calls'" > "$U/cmutune/touch.sh"
HOME=/root CT_ROOT=$F "$SHELL_BIN" -c ": $NAME" 2>/dev/null
check 'entry: one stick starts touch.sh' '[ "$(cat "$F/entry.calls" 2>/dev/null)" = entry-ran ]'
rm -f "$F/entry.calls"; mkdir -p "$F/tmp/mnt/sdb1"; cp "$U/CMUTUNE.ID" "$F/tmp/mnt/sdb1/"
HOME=/root CT_ROOT=$F "$SHELL_BIN" -c ": $NAME" 2>/dev/null
check 'entry: two sticks start nothing' '[ ! -f "$F/entry.calls" ]'
rm -f "$F/tmp/mnt/sdb1/CMUTUNE.ID" "$U/CMUTUNE.ID"
HOME=/root CT_ROOT=$F "$SHELL_BIN" -c ": $NAME" 2>/dev/null
check 'entry: no ID starts nothing' '[ ! -f "$F/entry.calls" ]'

check 'touch.sh never reads the terminal' '! grep -nE "(^|[^_])read |/dev/tty" "$PKG/touch.sh"'

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
