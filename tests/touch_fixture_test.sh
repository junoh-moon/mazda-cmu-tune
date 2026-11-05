#!/bin/sh
# Host fixture test for the touch front end (car/touch.sh) and the USB entry name.
# A stub jci-dialog answers from a script; stub mazda-aa-dr parts (USB trial and touch.sh, the
# car's tools/rebaseline.sh) record calls.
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
mkdir -p "$F/jci/sm" "$F/jci/gui/framework/js" "$F/jci/gui/apps/system/js" "$F/jci/opera/opera_home" "$F/jci/scripts" "$F/jci/tools" "$F/data/log" \
         "$F/data_persist/mx5-aa-dr" "$F/proc/sys/kernel/random" "$U"
cp "$CAR_SM/../version.ini" "$F/jci/version.ini"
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
cp -r "$PKG" "$U/cmutune"
echo cmutune-touch-v1 > "$U/CMUTUNE.ID"
ORIG_SM=$(md5sum "$F/jci/sm/sm.conf" | cut -d' ' -f1)
ORIG_WS=$ROOTFS/jci/gui/framework/js/Websockets.js

# stub dialog: --info returns 0; --confirm / --3-button-dialog return the next scripted answer
ANS=$F/answers; DLOG=$F/dialogs
cat > "$F/jci/tools/jci-dialog" <<EOF
#!/bin/sh
kind=\$1; text=''
for a in "\$@"; do case "\$a" in --text=*) text=\${a#--text=};; esac; done
echo "\$kind|\$text" >> "$DLOG"; echo "\$kind|\$text" >> "$F/alldialogs"
[ "\$kind" = --info ] && exit 0
if [ -f "$F/dialog.slow" ]; then u=\$(cut -d' ' -f1 "$F/proc/uptime" | cut -d. -f1); echo "\$((u + 3)).00 1.00" > "$F/proc/uptime"; fi
a=\$(head -n 1 "$ANS" 2>/dev/null); sed -i 1d "$ANS" 2>/dev/null
[ -n "\$a" ] || { echo NO_ANSWER >> "$DLOG"; exit 9; }
exit "\$a"
EOF
# stub mazda-aa-dr: trial at the USB root (menu 1 installs the rebaseline stub and pins the
# current files); the car's tools/rebaseline.sh compares a pin file with the current sm files.
# reb.mode: tripped | runtime | policy | "<rc> <result>" (register only); reb.fail1: one partial.
cat > "$F/reb.stub" <<EOF
#!/bin/sh
sum() { cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1; }
mode=\$(cat "$F/reb.mode" 2>/dev/null)
if [ "\${1:-}" = --check ]; then
  echo C >> "$F/reb.calls"
  case "\$mode" in
    tripped) echo result=tripped:reset_reports; exit 2;;
    runtime) echo result=unknown:runtime_disabled; exit 1;;
    policy) echo result=unknown:unsupported_policy; exit 1;;
  esac
  [ "\$(sum)" = "\$(cat "$F/pin")" ] && { echo result=match; exit 0; }
  echo result=mismatch:baseline_edited:sm.conf; exit 4
fi
echo R >> "$F/reb.calls"
if [ -f "$F/reb.fail1" ]; then rm -f "$F/reb.fail1"
  # reb.movepin: the partial run had already published pins for the current files
  if [ -f "$F/reb.movepin" ]; then rm -f "$F/reb.movepin"; sum > "$F/pin"; chmod 555 "$F/jci/gui/framework/js"; fi
  echo 'mx5dr: enable failed' >&2; echo result=partial:enable; exit 3; fi
case "\$mode" in
  tripped) echo result=tripped:reset_reports; exit 2;;
  runtime) echo result=precheck_failed:runtime_disabled; exit 1;;
  policy) echo result=precheck_failed:unsupported_policy; exit 1;;
  [0-9]*) echo "result=\${mode#* }"; exit "\${mode%% *}";;
esac
sum > "$F/pin"; echo 'Re-registered'; echo result=done
EOF
MX=$F/data_persist/mx5-aa-dr
install_mx5dr() {   # what trial menu 1 leaves behind: rebaseline.sh, version=, pins on the current files
    mkdir -p "$MX/tools"; cp "$F/reb.stub" "$MX/tools/rebaseline.sh"
    printf 'mode=BETA\npolicy=persistent\nversion=%s\n' "${1:-1.0.4}" > "$MX/installed.txt"
    cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1 > "$F/pin"
}
legacy_mx5dr() { rm -rf "$MX/tools"; printf 'mode=BETA\npolicy=persistent\n' > "$MX/installed.txt"; }
cat > "$U/trial" <<EOF
#!/bin/sh
args=\$(cat | tr '\n' ' ')
echo "\$args" >> "$F/trial.calls"
case "\$args" in
  '1 0 '|'1 ') if [ -f "$F/trial.fail" ]; then echo 'FAIL: install'; exit 1; fi
               mkdir -p "$MX/tools"; cp "$F/reb.stub" "$MX/tools/rebaseline.sh"
               printf 'mode=BETA\npolicy=persistent\nversion=%s\n' "\$(cat "$U/bundle-version")" > "$MX/installed.txt"
               # trial.failenable: files published, then the guard enable fails (pins not bound)
               if [ -f "$F/trial.failenable" ]; then echo 'FAIL: Enable command failed'; exit 1; fi
               cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1 > "$F/pin"
               echo 'Installation finished';;
  *) echo "unexpected trial input"; exit 1;;
esac
EOF
echo "echo mx5dr-touch >> '$F/trial.calls'" > "$U/touch.sh"
echo 1.0.4 > "$U/bundle-version"
chmod +x "$F/jci/tools/jci-dialog"
install_mx5dr

export CMUTUNE_ROOT=$F CMUTUNE_WAIT_MAX=0
LOG_U=$U/cmutune-touch-log.txt
touch_run() { : > "$DLOG"; : > "$LOG_U"; printf '%s\n' "$@" > "$ANS"; "$SHELL_BIN" "$U/cmutune/touch.sh" >/dev/null 2>&1; }
m5() { md5sum "$1" | cut -d' ' -f1; }
ORACLE=$REPO/out/cmutune-oracle   # host patcher results for this car (tools/build_package.py)
want() { awk -v t="$1" '$1==t {print $3}' "$ORACLE/expected.txt"; }
calls() { cat "$F/trial.calls" 2>/dev/null | tr '\n' '|'; }
regs() { n=$(grep -c "^R" "$F/reb.calls" 2>/dev/null); echo "${n:-0}"; }
pin_ok() { [ "$(cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1)" = "$(cat "$F/pin")" ]; }
repin() { cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1 > "$F/pin"; }
reset() { rm -f "$F/trial.calls" "$F/reb.calls" "$F/reb.mode" "$F/reb.fail1"; }
sm_is() { [ "$(m5 "$F/jci/sm/sm.conf")" = "$1" ]; }
P1_SM=$(want /jci/sm/sm.conf)
left() { [ ! -s "$ANS" ]; }

PROF_ON=$(want /jci/scripts/stage_1.sh)
prof_on() { [ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$PROF_ON" ]; }
restarted() { grep -q "^restart: requested" "$LOG_U"; }
PRB=$F/data_persist/cmu-tune/probation
RB=$F/data_persist/cmu-tune/logs; BK=$F/data_persist/cmu-tune/backup

# 1. not installed: INSTALL -> CANCEL, and a closed dialog, change nothing
touch_run 1 0
check 'install cancel: nothing changed' 'grep -q "CMU TUNE is not installed" "$DLOG" && sm_is "$ORIG_SM" && ! prof_on && [ "$(regs)" = 0 ] && ! restarted'
touch_run
check 'dialog closed: nothing changed' 'sm_is "$ORIG_SM" && grep -q NO_ANSWER "$DLOG"'
reset

# 2. INSTALL: profiler + payload, the car's rebaseline.sh registers, restart without asking
# (the restart goes through SafeReboot: a fake dbus-send accepts it, the watcher forces it later)
mkdir -p "$F/usr/bin"; printf '#!/bin/sh\necho "   int32 100"\n' > "$F/usr/bin/dbus-send"; chmod +x "$F/usr/bin/dbus-send"
CMUTUNE_REBOOT_WAIT=1 touch_run 1 1
check 'install: restart via SafeReboot, no screen about it' 'grep -q "^reboot: SafeReboot accepted" "$LOG_U" && ! grep -q "did not restart" "$DLOG"'
n=0; while ! grep -q "fixture: reboot skipped" "$LOG_U" && [ "$n" -lt 10 ]; do sleep 1; n=$((n + 1)); done
check 'install: watcher logs to the touch log' 'grep -q "^reboot: still up 1 s after SafeReboot" "$LOG_U"'
rm -rf "$F/usr"
check 'install: files in place' 'sm_is "$P1_SM" && prof_on && [ "$(m5 "$F/jci/gui/apps/system/js/systemApp.js")" = "$(want /jci/gui/apps/system/js/systemApp.js)" ] && [ "$(m5 "$F/jci/opera/opera_home/opera.ini")" = "$(want /jci/opera/opera_home/opera.ini)" ]'
check 'install: registered once via rebaseline, no trial call' '[ "$(regs)" = 1 ] && pin_ok && [ ! -f "$F/trial.calls" ]'
check 'install: progress, then restart without a question' 'grep -q "Installing CMU TUNE" "$DLOG" && grep -q "Installed. Restarting" "$DLOG" && restarted && left'
check 'installed: probation armed for the next boot' '[ "$(cat "$PRB")" = 0 ]'
# a touch log that cannot be written never blocks the restart (REINSTALL; 109 starts no watcher)
mkdir -p "$F/usr/bin"; printf '#!/bin/sh\necho call >> "%s"\necho "   int32 109"\n' "$F/dbus.calls" > "$F/usr/bin/dbus-send"; chmod +x "$F/usr/bin/dbus-send"
: > "$DLOG"; printf '2\n1\n' > "$ANS"; chmod 444 "$LOG_U"
"$SHELL_BIN" "$U/cmutune/touch.sh" >/dev/null 2>&1; chmod 644 "$LOG_U"
check 'reinstall: restart requested although the touch log is read-only' '[ "$(cat "$F/dbus.calls" 2>/dev/null)" = call ] && sm_is "$P1_SM"'
rm -rf "$F/usr" "$F/dbus.calls"
reset

# 3. first boot after INSTALL: a press confirms it (right/middle, or a left press held 2 s)
touch_run 0 2 1
check 'press before restart: probation kept at 0' '[ "$(cat "$PRB")" = 0 ]'
check 'MORE, TOOLS, SAVE LOGS: logs copied' '[ -d "$U/cmutune-logs" ] && grep -q "Logs saved to the USB" "$DLOG"'
rm -rf "$U/cmutune-logs"
echo 1 > "$PRB"; touch_run 0 0
check 'quick left press (error-like): not a confirmation' '[ -f "$PRB" ]'
: > "$F/dialog.slow"; touch_run 0 0; rm -f "$F/dialog.slow"; echo "123.45 100.00" > "$F/proc/uptime"
check 'left press held 2 s: screen confirmed' '[ ! -f "$PRB" ] && grep -q "^touch_confirmed" "$F/data_persist/cmu-tune/logs/ui-confirm.txt"'
echo 1 > "$PRB"; touch_run 0 1; rm -rf "$U/cmutune-logs"
check 'middle press (CLOSE in More): screen confirmed' '[ ! -f "$PRB" ]'
reset

# 4. REMOVE with registration stopping half way: originals back, profiler off, told, restarted
echo '3 partial:enable' > "$F/reb.mode"
touch_run 1 1
check 'remove + partial: originals back, profiler off' 'sm_is "$ORIG_SM" && ! prof_on && cmp -s "$F/jci/gui/apps/system/js/systemApp.js" "$ROOTFS/jci/gui/apps/system/js/systemApp.js" && cmp -s "$F/jci/opera/opera_home/opera.ini" "$ROOTFS/jci/opera/opera_home/opera.ini"'
check 'remove + partial: told once, still restarted' 'grep -q "stopped half way" "$DLOG" && [ "$(regs)" = 1 ] && restarted'
reset; repin

# 5. install refused by rebaseline before it changed anything: all back, one screen
echo '1 precheck_failed:locked' > "$F/reb.mode"
touch_run 1 1
check 'install + refused: all back to original' 'sm_is "$ORIG_SM" && ! prof_on && pin_ok'
check 'install + refused: "nothing was changed", one try, no restart' 'grep -q "Install did not finish" "$DLOG" && grep -q "Nothing was changed" "$DLOG" && [ "$(regs)" = 1 ] && ! restarted'
reset

# 5r. the root filesystem cannot go read-only again (a fake mount; / read-only in proc/mounts)
printf '#!/bin/sh\n[ "$2" != remount,ro ]\n' > "$F/fakemount"; chmod +x "$F/fakemount"
printf 'rootfs / rootfs ro 0 0\n' > "$F/proc/mounts"
echo '1 precheck_failed:locked' > "$F/reb.mode"
CMUTUNE_MOUNT=$F/fakemount touch_run 1 1
check 'read-only not restored, no restart follows: told at the end' 'sm_is "$ORIG_SM" && ! restarted && grep -q "Install did not finish" "$DLOG" && grep -q "One last step did not finish" "$DLOG" && grep -q "^readonly: root stays writable" "$LOG_U"'
reset
CMUTUNE_MOUNT=$F/fakemount touch_run 1 1
check 'read-only not restored, a restart follows: installed, only logged' 'sm_is "$P1_SM" && prof_on && restarted && grep -q "^restart: root stayed writable" "$LOG_U" && ! grep -q "One last step" "$DLOG"'
reset
touch_run 1 1
check 'read-only: removed again for the next tests' 'sm_is "$ORIG_SM" && ! prof_on'
rm -f "$F/fakemount" "$F/proc/mounts"; reset; repin

# 5b-5c. MX5 AA DR stopped itself / asked to stay off: refused before the question
echo tripped > "$F/reb.mode"; touch_run 1
check 'tripped: refused before asking' 'grep -q "stopped itself earlier" "$DLOG" && ! grep -q "Install CMU TUNE?" "$DLOG" && sm_is "$ORIG_SM" && [ "$(regs)" = 0 ]'
touch_run 1 1
check 'tripped: MX5 AA DR one press away' '[ "$(calls)" = "mx5dr-touch|" ]'
rm -f "$F/trial.calls"
echo runtime > "$F/reb.mode"; touch_run 1
check 'runtime stop request: refused' 'grep -q "set to stay off" "$DLOG" && sm_is "$ORIG_SM"'
reset

# 5d. not a persistent install: installed with a notice; removed quietly
echo policy > "$F/reb.mode"; touch_run 1 1
check 'not persistent: installed with notice, restarted' 'sm_is "$P1_SM" && grep -q "not a permanent install" "$DLOG" && restarted'
touch_run 1 1
check 'not persistent: removed quietly' 'sm_is "$ORIG_SM" && ! prof_on && ! grep -q "could not" "$DLOG" && restarted'
reset; repin

# 6. car copy predates rebaseline.sh: INSTALL updates it from this USB in the same press
legacy_mx5dr; touch_run 1 1
check 'old MX5 AA DR: the question says it is updated too' 'grep -q "updated to 1.0.4 too" "$DLOG"'
check 'old MX5 AA DR: updated (menu 1), version recorded' '[ "$(calls)" = "1 0 |" ] && grep -q "^version=1.0.4" "$MX/installed.txt"'
check 'old MX5 AA DR: installed and registered' 'sm_is "$P1_SM" && [ "$(regs)" = 1 ] && pin_ok && restarted'
reset; touch_run 1 1
check 'after update: REMOVE registers again' 'sm_is "$ORIG_SM" && [ "$(regs)" = 1 ] && pin_ok'
reset

# 6b. the installer publishes its files but fails at enable: not accepted, nothing installed
legacy_mx5dr; echo stale > "$F/pin"; : > "$F/trial.failenable"; touch_run 1 1
rm -f "$F/trial.failenable"
check 'MX5 AA DR update failing late: install stops, CMU TUNE changed nothing' 'grep -q "could not be updated" "$DLOG" && sm_is "$ORIG_SM" && ! prof_on && [ "$(regs)" = 0 ] && ! restarted'
install_mx5dr; reset

# 6c. old MX5 AA DR and no newer bundle on this USB: refused, nothing runs
legacy_mx5dr; mv "$U/bundle-version" "$F/bv"; touch_run 1
check 'old MX5 AA DR, no newer USB: refused' 'grep -q "too old" "$DLOG" && [ ! -f "$F/trial.calls" ] && sm_is "$ORIG_SM"'
mv "$F/bv" "$U/bundle-version"; install_mx5dr; reset

# 6d. installed with an old MX5 AA DR (a v0.1 install): REMOVE updates it in the same press
touch_run 1 1; reset; legacy_mx5dr
touch_run 1 1
check 'v0.1 install, old MX5 AA DR: REMOVE updates it and restarts' 'grep -q "updated to 1.0.4 too" "$DLOG" && [ "$(calls)" = "1 0 |" ] && sm_is "$ORIG_SM" && pin_ok && restarted'
reset

# 7. MX5 AA DR not installed: no registration calls
mv "$MX/installed.txt" "$F/inst"
touch_run 1 1
check 'no MX5 AA DR: installed without it' 'sm_is "$P1_SM" && [ ! -f "$F/trial.calls" ] && [ ! -f "$F/reb.calls" ]'
mv "$F/inst" "$MX/installed.txt"; echo stale > "$F/pin"

# 8. rollback record while still installed (rollback not finished): FIX, logs out, record moved
echo result=incomplete > "$RB/rollback-7.txt"
touch_run 1
check 'unfinished rollback: FIX puts originals back, registers, restarts' 'grep -q "did not" "$DLOG" && sm_is "$ORIG_SM" && ! prof_on && [ "$(regs)" = 1 ] && pin_ok && grep -q "Fixed. Restarting" "$DLOG"'
check 'unfinished rollback: record exported and moved' '[ -f "$U/cmutune-logs/save-001/rollback-7.txt" ] && [ ! -f "$RB/rollback-7.txt" ] && [ -f "$RB/seen/rollback-7.txt" ]'
rm -rf "$U/cmutune-logs"; reset

# 8a. finished automatic rollback: tidied up before the one notice (logs, MX5 AA DR, profiler)
touch_run 1 1; reset
printf '4\n0\n' | "$SHELL_BIN" "$U/cmutune/menu" >/dev/null 2>&1; echo reason=test > "$RB/rollback-6.txt"
touch_run
check 'rollback notice: shown once, all tidied' 'grep -q "removed automatically" "$DLOG" && [ -f "$U/cmutune-logs/save-001/rollback-6.txt" ] && [ ! -f "$RB/rollback-6.txt" ] && ! prof_on && [ "$(regs)" = 1 ] && pin_ok'
check 'rollback notice: no question, no restart' '! restarted && ! grep -q "^--3-button" "$DLOG"'
rm -rf "$U/cmutune-logs"; reset

# 8b. same, but MX5 AA DR tripped meanwhile: notice says so, its screen one press away
touch_run 1 1; reset
printf '4\n0\n' | "$SHELL_BIN" "$U/cmutune/menu" >/dev/null 2>&1; echo reason=test > "$RB/rollback-5.txt"
echo tripped > "$F/reb.mode"; touch_run 1
check 'rollback + tripped: told, record archived, MX5 AA DR opened' 'grep -q "had stopped itself" "$DLOG" && [ ! -f "$RB/rollback-5.txt" ] && [ "$(calls)" = "mx5dr-touch|" ]'
rm -rf "$U/cmutune-logs"; reset; repin

# 8b2. finished rollback but the profiler cannot be turned off: not called removed, FIX offered
touch_run 1 1; reset
printf '4\n0\n' | "$SHELL_BIN" "$U/cmutune/menu" >/dev/null 2>&1; echo reason=test > "$RB/rollback-4.txt"
mv "$BK/jci__scripts__stage_1.sh.orig" "$F.pbk"
touch_run 0
check 'rollback, profiler stuck on: FIX offered, not "removed"' '! grep -q "removed automatically" "$DLOG" && grep -q "did not" "$DLOG" && prof_on'
mv "$F.pbk" "$BK/jci__scripts__stage_1.sh.orig"; touch_run 1
check 'rollback, profiler stuck on: FIX finishes' '! prof_on && [ ! -f "$RB/rollback-4.txt" ]'
rm -rf "$U/cmutune-logs"; reset; repin

# 8b3. rollback record with the services back but an optional file still ours: FIX, never the
#      "removed automatically" notice (that would drop the hook that retries it)
touch_run 1 1; reset
chmod 555 "$F/jci/gui/apps/system/js"   # the rollback restores the services but not systemApp.js
printf '4\n0\n' | "$SHELL_BIN" "$U/cmutune/menu" >/dev/null 2>&1
chmod 755 "$F/jci/gui/apps/system/js"
echo 'result=incomplete optional_left=menus' > "$RB/rollback-3.txt"; echo 4 > "$PRB"
touch_run 0
check 'rollback, optional left: FIX offered, no notice' 'grep -q "did not" "$DLOG" && ! grep -q "removed automatically" "$DLOG" && prof_on'
touch_run 1
check 'rollback, optional left: FIX restores it' 'cmp -s "$F/jci/gui/apps/system/js/systemApp.js" "$ROOTFS/jci/gui/apps/system/js/systemApp.js" && ! prof_on && [ ! -f "$RB/rollback-3.txt" ]'
rm -rf "$U/cmutune-logs"; reset; repin

# 8c. install fails late inside the menu (console step): everything checked and put back
chmod 555 "$F/data/log"; touch_run 1 1; chmod 755 "$F/data/log"
check 'late failure: nothing changed, profiler back off, no registration' 'grep -q "Nothing was changed" "$DLOG" && sm_is "$ORIG_SM" && ! prof_on && [ "$(regs)" = 0 ] && ! restarted'
reset

# 8d. half-finished state: LATER changes nothing; FIX restores and restarts
BK=$F/data_persist/cmu-tune/backup; mkdir -p "$BK"; cp -p "$F/jci/sm/sm.conf" "$BK/jci__sm__sm.conf.orig"
cp -p "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"; echo stale > "$F/pin"
touch_run 0
check 'half-finished, LATER: nothing changed' 'grep -q "did not\\\\nfinish\|did not" "$DLOG" && sm_is "$P1_SM" && [ "$(regs)" = 0 ]'
touch_run 1
check 'half-finished, FIX: originals, registered, restarted' 'sm_is "$ORIG_SM" && [ "$(regs)" = 1 ] && pin_ok && grep -q "Fixed. Restarting" "$DLOG" && restarted'
reset

# 8e. menu reports failure although the files read "on": not installed, all put back
mv "$U/cmutune/menu" "$U/cmutune/menu.real"
printf '%s\n' '#!/bin/sh' 'in=$(cat); printf "%s\n" "$in" | sh "$(dirname "$0")/menu.real"; rc=$?' 'case "$in" in 3*) exit 1;; esac; exit $rc' > "$U/cmutune/menu"
touch_run 1 1
mv -f "$U/cmutune/menu.real" "$U/cmutune/menu"
check 'menu failed, files on: install not accepted, all back' 'grep -q "Install did not finish" "$DLOG" && ! grep -q "Installed. Restarting" "$DLOG" && sm_is "$ORIG_SM" && ! prof_on && pin_ok && [ "$(regs)" = 0 ]'
reset

# 8f. registration stops half way at install: put back, told plainly
: > "$F/reb.fail1"; touch_run 1 1
check 'install + partial: put back, "nothing was changed"' 'sm_is "$ORIG_SM" && grep -q "Nothing was changed" "$DLOG" && ! restarted'
reset

# 8g. partial registration moved the pins and the put-back ends half way (Websockets.js stuck);
#     LATER on FIX: the exit safety net still re-registers the files now in place
: > "$F/reb.movepin"; : > "$F/reb.fail1"; touch_run 1 1 0
chmod 755 "$F/jci/gui/framework/js"
check 'partial + half-way put-back: safety net re-registers at exit' 'grep -q "did not" "$DLOG" && grep -q "safety net: registering" "$LOG_U" && pin_ok && [ "$(regs)" = 2 ]'
reset; touch_run 1
check 'partial + half-way put-back: FIX recovers' 'sm_is "$ORIG_SM" && [ "$(m5 "$F/jci/gui/framework/js/Websockets.js")" != "$(want /jci/gui/framework/js/Websockets.js)" ] && pin_ok'
reset

# 8h. unfinished automatic rollback (probation 3, half-finished) and FIX fails again: the press
#     must not end probation, so the next boot retries the rollback
touch_run 1 1; reset
cp -p "$ORIG_WS" "$F/jci/gui/framework/js/Websockets.js"   # half-finished: one file back
chmod 555 "$F/jci/sm"
echo 3 > "$PRB"; echo result=incomplete > "$RB/rollback-9.txt"
touch_run 1
chmod 755 "$F/jci/sm"
check 'rollback pending + FIX fails: probation kept' '[ "$(cat "$PRB")" = 3 ] && grep -q "Fix did not finish" "$DLOG"'
touch_run 1
check 'rollback pending + FIX works: probation ended' '[ ! -f "$PRB" ] && sm_is "$ORIG_SM"'
rm -rf "$U/cmutune-logs"; reset; repin

# 8i. SAVE LOGS while this boot's profiler is still writing: waits for its record first
touch_run 1 1; reset
: > "$F/tmp/cmutune-profile.77"; mkdir -p "$F/stub"
printf '%s\n' '#!/bin/sh' ": > '$RB/boot-0042-01234567.txt'; rm -f '$F/tmp/cmutune-profile.77'" > "$F/stub/sleep"; chmod +x "$F/stub/sleep"
if [ "$(PATH=$F/stub:$PATH "$SHELL_BIN" -c 'command -v sleep')" = "$F/stub/sleep" ]; then
    PATH=$F/stub:$PATH touch_run 0 2 1
    check 'save logs: waits for this boot, then copies it' 'grep -q "About" "$DLOG" && [ -f "$U/cmutune-logs/save-001/boot-0042-01234567.txt" ] && grep -q "Logs saved" "$DLOG"'
    rm -rf "$U/cmutune-logs" "$RB/boot-0042-01234567.txt"
else
    echo 'skip save-logs wait (this shell has a built-in sleep)'; rm -f "$F/tmp/cmutune-profile.77"
fi
touch_run 0 2 1
check 'save logs: no running profiler, no wait' '! grep -q "About" "$DLOG" && grep -q "Logs saved" "$DLOG"'
# SAVE LOGS keeps every save (save-001, save-002, ...); closed logs leave the CMU only once their
# copies match; the live logs and this boot's record stay; a failed copy deletes nothing
rm -rf "$U/cmutune-logs"
printf 'old boot\n' | gzip > "$RB/boot-0040-aaaa0040.txt.gz"; printf 'this boot\n' > "$RB/boot-0041-01234567.txt"
printf 'live\n' > "$RB/meters.txt"; printf 'seg 1\n' | gzip > "$RB/meters.txt.000001.gz"; printf 'ds 2\n' > "$RB/meters.txt.ds.000002"
touch_run 0 2 1
S1=$U/cmutune-logs/save-001
check 'save logs: closed logs copied, then deleted from the CMU' 'grep -q "Logs saved to the USB" "$DLOG" && [ "$(gzip -dc "$S1/meters.txt.000001.gz")" = "seg 1" ] && [ "$(cat "$S1/meters.txt.ds.000002")" = "ds 2" ] && [ -f "$S1/boot-0040-aaaa0040.txt.gz" ] && [ ! -e "$RB/meters.txt.000001.gz" ] && [ ! -e "$RB/meters.txt.ds.000002" ] && [ ! -e "$RB/boot-0040-aaaa0040.txt.gz" ]'
check 'save logs: the live log and this boot record stay on the CMU' '[ "$(cat "$RB/meters.txt")" = live ] && [ -f "$RB/boot-0041-01234567.txt" ] && [ -f "$S1/meters.txt" ] && [ -f "$S1/boot-0041-01234567.txt" ] && [ ! -e "$RB/.saving" ]'
printf 'seg 3\n' | gzip > "$RB/meters.txt.000003.gz"
touch_run 0 2 1
check 'save logs again: a new folder, the first one untouched' 'grep -q "Logs saved to the USB" "$DLOG" && [ -f "$U/cmutune-logs/save-002/meters.txt.000003.gz" ] && [ ! -e "$S1/meters.txt.000003.gz" ] && [ -f "$S1/meters.txt.000001.gz" ]'
printf 'seg 4\n' | gzip > "$RB/meters.txt.000004.gz"; printf 'seg 5\n' > "$RB/meters.txt.000005"; chmod 000 "$RB/meters.txt.000005"
if [ -r "$RB/meters.txt.000005" ]; then echo 'skip failed-copy save check (running as root)'
else
    touch_run 0 2 1
    check 'save logs: a failed copy deletes nothing and says it did not finish' 'grep -q "Saving logs did not finish" "$DLOG" && ! grep -q "Logs saved to the USB" "$DLOG" && [ -f "$RB/meters.txt.000004.gz" ] && [ -f "$RB/meters.txt.000005" ] && [ -f "$U/cmutune-logs/save-003/INCOMPLETE.txt" ] && [ ! -e "$RB/.saving" ]'
fi
chmod 644 "$RB/meters.txt.000005"; rm -f "$RB"/meters.txt* "$RB"/boot-0040-* "$RB"/boot-0041-*
rm -rf "$U/cmutune-logs"; touch_run 1 1; reset; repin

# 8j. installed, same version: REINSTALL re-applies and restarts; first screen shows the version
IV=$F/data_persist/cmu-tune/installed-version; UV=$(cat "$U/cmutune/version.txt")
touch_run 1 1; reset
check 'install records the version' '[ "$(cat "$IV")" = "$UV" ]'
touch_run 2 1
check 'same version: REINSTALL offered and done' 'grep -q "CMU TUNE $UV is installed" "$DLOG" && grep -q "Reinstall CMU TUNE $UV?" "$DLOG" && grep -q "Reinstalled. Restarting" "$DLOG" && restarted && sm_is "$P1_SM" && [ "$(cat "$PRB")" = 0 ]'
reset

# 8k. installed by an earlier version (v0.1.x has no record; 0.1.2 is older): UPDATE
rm -f "$IV"; rm -f "$F/jci/opera/opera_home/opera.ini.x"; cp -p "$ROOTFS/jci/opera/opera_home/opera.ini" "$F/jci/opera/opera_home/opera.ini"
touch_run 2 0
check 'no record: shown as an earlier version, UPDATE offered, CANCEL changes nothing' 'grep -q "an earlier version" "$DLOG" && grep -q "Update CMU TUNE to $UV?" "$DLOG" && ! restarted && [ ! -f "$IV" ]'
touch_run 2 1
check 'UPDATE: optional items applied, version recorded, restarted' '[ "$(m5 "$F/jci/opera/opera_home/opera.ini")" = "$(want /jci/opera/opera_home/opera.ini)" ] && [ "$(cat "$IV")" = "$UV" ] && grep -q "Updated. Restarting" "$DLOG" && restarted'
reset; echo 0.1.2 > "$IV"; touch_run 0 0
check 'older record (0.1.2): UPDATE offered' 'grep -q "CMU TUNE 0.1.2 is installed" "$DLOG" && grep -q "This USB has $UV" "$DLOG"'

# 8l. the USB is older than what is installed: no update, REMOVE still possible
echo 9.9.9 > "$IV"; touch_run 0 0
check 'older USB: told, only MORE and REMOVE' 'grep -q "older version ($UV)" "$DLOG" && grep -q "^--confirm|CMU TUNE 9.9.9 is installed" "$DLOG"'
touch_run 1 1
check 'older USB: REMOVE works and clears the record' 'sm_is "$ORIG_SM" && [ ! -f "$IV" ] && restarted'
reset; repin

# 9. MORE, BACK returns to the first screen
touch_run 0 0 1 0
check 'MORE, BACK: first screen again' '[ "$(grep -c "CMU TUNE is not installed" "$DLOG")" = 2 ] && grep -q "Install CMU TUNE?" "$DLOG" && sm_is "$ORIG_SM"'

# 9b. MORE, CLOSE: leaves at once, nothing changed, no other screen
touch_run 0 1
check 'MORE, CLOSE: closed, nothing changed' '[ "$(grep -c "CMU TUNE is not installed" "$DLOG")" = 1 ] && [ "$(grep -c "^--" "$DLOG")" = 2 ] && left && sm_is "$ORIG_SM" && [ ! -f "$F/trial.calls" ]'
# 9c. TOOLS, BACK returns to More; More, BACK to the first screen
touch_run 0 2 0 0 1 0
check 'TOOLS, BACK: More again, then the first screen' '[ "$(grep -c "|Tools" "$DLOG")" = 1 ] && [ "$(grep -c "|More" "$DLOG")" = 2 ] && [ "$(grep -c "CMU TUNE is not installed" "$DLOG")" = 2 ] && grep -q "Install CMU TUNE?" "$DLOG" && sm_is "$ORIG_SM"'
# 10. MX5 AA DR (under MORE, TOOLS) opens its own screen; an older bundle than the car's warns first
touch_run 0 2 2
check 'mx5dr button: same version opens at once' '[ "$(calls)" = "mx5dr-touch|" ] && ! grep -q "older MX5 AA DR" "$DLOG"'
reset; echo 1.0.4-rc.1 > "$U/bundle-version"; touch_run 0 2 2 0
check 'mx5dr button: older USB (rc) warns, CANCEL keeps it closed' 'grep -q "older MX5 AA DR" "$DLOG" && [ ! -f "$F/trial.calls" ]'
reset; touch_run 0 2 2 1
check 'mx5dr button: OPEN after the warning' '[ "$(calls)" = "mx5dr-touch|" ]'
reset; install_mx5dr 1.0.10; echo 1.0.9 > "$U/bundle-version"; touch_run 0 2 2 0
check 'mx5dr button: 1.0.9 is older than 1.0.10' 'grep -q "older MX5 AA DR" "$DLOG" && [ ! -f "$F/trial.calls" ]'
reset; install_mx5dr 1.0.4; echo 1.0.10 > "$U/bundle-version"; touch_run 0 2 2
check 'mx5dr button: newer USB opens at once' '[ "$(calls)" = "mx5dr-touch|" ] && ! grep -q "older MX5 AA DR" "$DLOG"'
reset; rm -f "$U/bundle-version"; touch_run 0 2 2 0
check 'mx5dr button: unversioned USB is older than a versioned car' 'grep -q "before 1.0.4" "$DLOG" && [ ! -f "$F/trial.calls" ]'
echo 1.0.4 > "$U/bundle-version"; reset

# 10b. a second start while one runs leaves quietly; a left-over lock file does not block
( flock 8; sleep 30 ) 8> "$F/tmp/cmutune-touch.lock" & SPID=$!; sleep 1
touch_run 1 1
check 'second start: ignored while the first runs' '[ ! -s "$DLOG" ] && grep -q "second start ignored" "$LOG_U" && sm_is "$ORIG_SM"'
kill $SPID 2>/dev/null; wait $SPID 2>/dev/null; pkill -P $$ sleep 2>/dev/null
touch_run 1 0
check 'left-over lock file: runs normally' 'grep -q "Install CMU TUNE?" "$DLOG"'

# 10c. measurement left on without the files (a v0.1 measure-only state): FIX screen, FIX turns it off
printf '1\n0\n' | "$SHELL_BIN" "$U/cmutune/menu" >/dev/null 2>&1
touch_run 0
check 'profiler on, files original: shown as unfinished' 'grep -q "did not" "$DLOG" && prof_on'
touch_run 1
check 'profiler on, files original: FIX turns it off' '! prof_on && sm_is "$ORIG_SM" && restarted'
reset

# 10d. REMOVE cannot turn the profiler off: not reported as removed, FIX offered
touch_run 1 1; reset
mv "$BK/jci__scripts__stage_1.sh.orig" "$F.pbk"
touch_run 1 1 0
check 'remove, profiler stuck on: not "Removed", FIX offered' '! grep -q "Removed. Restarting" "$DLOG" && grep -q "did not" "$DLOG" && ! restarted'
mv "$F.pbk" "$BK/jci__scripts__stage_1.sh.orig"; touch_run 1
check 'remove, profiler stuck on: FIX finishes it' '! prof_on && sm_is "$ORIG_SM"'
reset; repin

# 11. sm.conf changed by another tool after install / firmware mismatch: nothing changes
touch_run 1 1; reset
echo '<!-- other tool -->' >> "$F/jci/sm/sm.conf"; S=$(m5 "$F/jci/sm/sm.conf")
touch_run 1 1
check 'foreign: refused, untouched' 'grep -q "Another tool changed" "$DLOG" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$S" ] && [ ! -f "$F/trial.calls" ]'
cp "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"; touch_run 1 1; reset; repin
sed -i 's/74.00.324/74.00.331/' "$F/jci/version.ini"
touch_run 1
check 'firmware mismatch: told, MX5 AA DR one press away' 'grep -q "version is not supported" "$DLOG" && [ "$(calls)" = "mx5dr-touch|" ]'
cp "$CAR_SM/../version.ini" "$F/jci/version.ini"
rm -f "$F/trial.calls"

check 'no internal terms on any screen' '! grep -qiE "phase|measur|probation|rebaseline|boot log|uptime" "$F/alldialogs"'

# 13. CMUTUNE-RESTORE at the USB root: back to the original files with no dialog at all
RT=$U/CMUTUNE-RESTORE
orig_all() { sm_is "$ORIG_SM" && ! prof_on && cmp -s "$F/jci/gui/framework/js/Websockets.js" "$ORIG_WS" && cmp -s "$F/jci/gui/apps/system/js/systemApp.js" "$ROOTFS/jci/gui/apps/system/js/systemApp.js"; }
reset; repin; : > "$RT"; touch_run
check 'restore, not installed: no dialog, nothing changed, no restart' '[ ! -s "$DLOG" ] && orig_all && ! restarted && grep -q "^restore: nothing changed" "$LOG_U"'
check 'restore: trigger renamed first' '[ ! -e "$RT" ] && [ -f "$RT.done" ]'
touch_run
check 'restore: .done only -> the normal first screen' 'grep -q "CMU TUNE is not installed" "$DLOG"'
touch_run 1 1; reset
check 'restore: installed for the next checks' 'sm_is "$P1_SM" && prof_on'
: > "$RT"; touch_run
check 'restore, installed: originals back, no dialog, restarted' 'orig_all && [ ! -s "$DLOG" ] && restarted && grep -q "^restore: CMUTUNE-RESTORE found" "$LOG_U" && pin_ok'
check 'restore, installed: trigger renamed' '[ ! -e "$RT" ] && [ -f "$RT.done" ]'
: > "$RT"; touch_run
check 'restore again: nothing changed, no restart (idempotent)' 'orig_all && [ ! -s "$DLOG" ] && ! restarted && grep -q "^restore: nothing changed" "$LOG_U"'
# cut off half way (Websockets.js already back, the rest still ours): finished by the next run
touch_run 1 1; reset
cp "$ORIG_WS" "$F/jci/gui/framework/js/Websockets.js"
: > "$RT"; touch_run
check 'restore after a half-finished removal: all original, restarted' 'orig_all && [ ! -s "$DLOG" ] && restarted'
# a dialog program that is missing or broken does not matter
touch_run 1 1; reset; mv "$F/jci/tools/jci-dialog" "$F/jci-dialog.away"
: > "$RT"; touch_run
mv "$F/jci-dialog.away" "$F/jci/tools/jci-dialog"
check 'restore without jci-dialog: originals back, restarted' 'orig_all && restarted'
rm -f "$RT" "$RT.done"; reset; repin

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
