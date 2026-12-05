#!/bin/sh
# Direct checks of the wireless entry's production functions (car/touch.sh) and the guard
# classifier (aa-dr/packaging/common.sh) with whatever shell and applets run this script.
# tests/touch_wireless_stock.sh runs it with the CMU's own BusyBox 1.19.2 (PRoot + qemu-arm).
# Usage: sh tests/touch_wireless_units.sh <dir holding touch.sh, lib.sh and common.sh copies>
set -u
SRC=$1
pass=0; failn=0
ok() { pass=$((pass+1)); echo "ok   $*"; }
bad() { failn=$((failn+1)); echo "FAIL $*"; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
# The functions under test, taken from the shipping file: the wireless block and the few helpers
# it calls. Logging and screens are stubs.
fn() {   # print the definition of function $1 from $2 (one line, or up to a closing "}" line)
    awk -v n="$1() {" 'index($0, n) == 1 { p = 1; print; if ($0 !~ /\{$/) exit; next } p { print; if ($0 == "}") exit }' "$2"
}
{
    echo 'log_line() { :; }; log_block() { :; }; note_ro() { :; }; show_progress() { :; }'
    for f in uptime_s boot_id purge_finished not_in; do fn "$f" "$SRC/touch.sh"; done
    fn md5 "$SRC/lib.sh"
    awk '/^# -+ wireless AA trial \(unit 3b\)/ { p = 1 } /^main_menu\(\) \{/ { p = 0 } p' "$SRC/touch.sh"
} > "$W/fns.sh"
ROOT=$W/root; USB=$W/usb; OUT=$W/out; MX5=$ROOT/data_persist/mx5-aa-dr
mkdir -p "$ROOT/tmp/mnt/data_persist/mx5-aa-dr/guard" "$ROOT/tmp/mnt/data_persist/waa" "$ROOT/proc/sys/kernel/random" "$USB/waa"
ln -s tmp/mnt "$ROOT/mnt"; ln -s mnt/data_persist "$ROOT/data_persist"
BOOT=a1234567-0123-4321-aaaa-bbbbbbbbbbbb; echo "$BOOT" > "$ROOT/proc/sys/kernel/random/boot_id"
echo '100.00 1.00' > "$ROOT/proc/uptime"
. "$W/fns.sh"

# 1. the result parser: one final result line ending in LF, no NUL, agreeing exit code
reply() { printf '%s\n' '#!/bin/sh' "$1" > "$USB/waa_arm.sh"; }
res() { waa_call "$1"; echo "$W_RES"; }
reply 'printf "waa_arm_result=armed\n"; exit 0'; check 'parser: armed' '[ "$(res "")" = armed ]'
reply 'printf "waa_arm_result=armed"; exit 0'; check 'parser: no final newline is garbled' '[ "$(res "")" = unknown ]'
reply 'printf "waa_arm_result=ar\000med\n"; exit 0'; check 'parser: a NUL byte is garbled' '[ "$(res "")" = unknown ]'
reply 'printf "waa_arm_result=armed\nwaa_arm_result=armed\n"'; check 'parser: two result lines' '[ "$(res "")" = unknown ]'
reply 'printf "waa_arm_result=armed\n"; exit 1'; check 'parser: exit code disagrees' '[ "$(res "")" = unknown ]'
reply 'printf "x\nwaa_arm_result=off reason=imu_on\n"; exit 1'; check 'parser: off with a reason' '[ "$(res "")" = off ]'
reply 'printf "waa_arm_result=canceled\n"; exit 0'; check 'parser: canceled for --cancel only' '[ "$(res --cancel)" = canceled ] && [ "$(res "")" = unknown ]'

log_line() { echo "$1" >> "$W/touch.log"; }
log_block() { log_line "$1"; cat "$2" >> "$W/touch.log"; }
reply 'echo "Wireless AA is off (guard_check)."; echo private-stderr >&2; echo "waa_arm_result=off reason=guard_check"; exit 1'
waa_call ''
check 'touch log records the refusal reason and helper stdout only' \
    'grep -q "exit=1 result=off reason=guard_check" "$W/touch.log" && grep -q "^Wireless AA is off (guard_check)\\.$" "$W/touch.log" && ! grep -q private-stderr "$W/touch.log"'

# 2. the SAVE LOGS verdict (exactly one of each field) and the stopped export's archive + sidecar
printf 'Saved\nfinish_exit=0\nexport_exit=0\nwireless_export=verified\nprune_exit=1\n' > "$W/v"
check 'save verdict: all three once' 'waa_save_verdict "$W/v"'
printf 'finish_exit=0\nfinish_exit=1\nexport_exit=0\nwireless_export=verified\n' > "$W/v"
check 'save verdict: a contradictory second finish_exit' '! waa_save_verdict "$W/v"'
printf 'finish_exit=0\nexport_exit=0\n' > "$W/v"; check 'save verdict: verification missing' '! waa_save_verdict "$W/v"'
printf '%s\n' '#!/bin/sh' ': > "$1/mx5dr-logs-a.tar"; [ -n "${NOSIDE:-}" ] || echo x > "$1/mx5dr-logs-a.tar.sha256"' \
    'echo wireless_export=verified' > "$USB/export_logs.sh"
mkdir -p "$W/logs1" "$W/logs2"
check 'stopped export: verified archive and sidecar moved' 'waa_sibling_export "$W/logs1" && [ -f "$W/logs1/aa-dr/mx5dr-logs-a.tar.sha256" ]'
rm -f "$USB"/mx5dr-logs-*; export NOSIDE=1
check 'stopped export: no sidecar, not taken' '! waa_sibling_export "$W/logs2"'
unset NOSIDE; rm -f "$USB"/mx5dr-logs-*

# 3. the installed daemon by its resolved executable; the lifetime lock held / free / absent
mkdir -p "$MX5/waa" "$ROOT/proc/41"; : > "$MX5/waa/waa-daemon"
ln -s /tmp/mnt/data_persist/mx5-aa-dr/waa/waa-daemon "$ROOT/proc/41/exe"
check 'daemon: the kernel spelling /tmp/mnt/data_persist/... matches' 'waa_daemon_alive'
rm "$ROOT/proc/41/exe"; ln -s '/tmp/mnt/data_persist/mx5-aa-dr/waa/waa-daemon (deleted)' "$ROOT/proc/41/exe"
check 'daemon: a replaced executable does not' '! waa_daemon_alive'
rm "$ROOT/proc/41/exe"; ln -s /data_persist/mx5-aa-dr/waa/waa-daemon "$ROOT/proc/41/exe"
check 'daemon: an unresolved spelling does not' '! waa_daemon_alive'
check 'lock: absent, never created' '! waa_lock_held && [ ! -e "$WAA_DIR/lock" ]'
: > "$WAA_DIR/lock"; check 'lock: free' '! waa_lock_held'
check 'lock: held by a separate file descriptor' '( flock -n 9 && waa_lock_held ) 9< "$WAA_DIR/lock"'

# 4. this boot's exit snapshot and receipt
W_B1=$BOOT
printf 'waa-snapshot-v1 boot=%s\nevent=exit\n[end]\n' "$BOOT" > "$WAA_DIR/volatile.snap"
check 'snapshot: exit of this boot' 'waa_exit_snapshot'
printf 'waa-snapshot-v1 boot=%s\nevent=exit\n' "$BOOT" > "$WAA_DIR/volatile.snap"
check 'snapshot: without its end marker' '! waa_exit_snapshot'
printf 'waa-snapshot-v1 boot=other\nevent=exit\n[end]\n' > "$WAA_DIR/volatile.snap"
check 'snapshot: of another boot' '! waa_exit_snapshot'
check 'receipt: none, boot id not needed' '! waa_this_receipt'
printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\n' "$BOOT" > "$WG/waa-last"
check 'receipt: of this boot' 'waa_this_receipt'

# 5. the purge report must be new and finished in this boot
before=$(md5 "$USB/purge-result.txt")
printf 'purge_schema=1\nstatus=finished\nboot_id=%s\nresult=finished\n' "$BOOT" > "$USB/purge-result.txt"
check 'purge report: new, finished, this boot' 'purge_finished "$before"'
check 'purge report: unchanged since before' '! purge_finished "$(md5 "$USB/purge-result.txt")"'
printf 'purge_schema=1\nstatus=started\nboot_id=%s\nresult=interrupted\n' "$BOOT" > "$USB/purge-result.txt"
check 'purge report: only started' '! purge_finished "$before"'

# 6. the guard classifier: a file that opens and then fails to read stays unknown (grant kept)
G=$W/g; mkdir -p "$G/data_persist/mx5-aa-dr/guard"; : > "$G/.mx5dr-fixture"; : > "$G/data_persist/mx5-aa-dr/guard/waa-arm"
kind=$(MX5DR_FIXTURE_ROOT=$G MX5DR_FIXTURE_GUARD=/proc/self/mem sh -c '. "$1/common.sh"; trap - 0; sync() { :; }
    waa_guard_kind; rc=0; waa_disarm > /dev/null 2>&1 || rc=$?; echo "$waa_kind $rc"' sh "$SRC" 2>/dev/null)
check 'guard: read error after open is unknown, the request kept' '[ "$kind" = "unknown 1" ] && [ -e "$G/data_persist/mx5-aa-dr/guard/waa-arm" ]'

# 7. a latch of an earlier start is judged after the product-level reasons (round 6, opus-a F1): the
# screen names the real blocker instead of promising "then it can be turned on"
: > "$MX5/installed.txt"; : > "$MX5/bt-off"; : > "$USB/waa_arm.sh"; rm -f "$WG/waa-last" "$WAA_DIR/volatile.snap"
printf 'mx5dr-waa-prepare-v1\nprepared=yes\nreason=ok\n' > "$WG/waa-prepare"
echo 'reason=reset-in-wireless-boot boot=x' > "$WAA_DIR/disable-next-start"
latched() {   # $1 = verify; the guard's view (a current guard: waa_on=) of an off start with the stop marker
    printf '#!/bin/sh\nprintf "status_schema=1\\nverify=%s\\npersist=enabled\\nprobation=no\\nconfirmed_this_boot=yes\\nselected_this_boot=yes\\nwaa_arm=consumed\\nwaa_inputs=ok\\nwaa_state=waa_disabled\\nwaa_this_boot=none\\nwaa_on=no\\n"\n' "$1" > "$WG/mx5dr-guard"
    chmod +x "$WG/mx5dr-guard"; waa_read ok; waa_status_text; }
latched ok
check 'older guard still blocks wireless: reinstall the current version' 'case "$W_TEXT" in *"paused it."*"REINSTALL."*) true;; *) false;; esac'
latched bad
check 'latch, AA DR not running: that blocker, no promise' 'case "$W_TEXT" in *"AA DR is not running."*) true;; *) false;; esac'
rm -f "$USB/waa_arm.sh"; latched ok
check 'latch, a stick without the wireless parts: that blocker, no promise' 'case "$W_TEXT" in *"this USB stick has no"*) true;; *) false;; esac'

# 8. T2 (codex-a 4): FIX entered directly (no first screen) reads the car at the press: an unclear
# reading holds it (note, then the wireless screen), a clear one asks FIX as before
fn do_fix "$SRC/touch.sh" > "$W/fix.sh"; . "$W/fix.sh"
note() { printf 'note %s\n' "$1" >> "$W/fix.log"; }; waa_screens() { echo screens >> "$W/fix.log"; return 0; }
ask_two() { printf 'ask %s\n' "$1" >> "$W/fix.log"; answer=0; }
RESTARTED=0; fw=ok; WAA_LATCH=no; : > "$WG/waa-on"; rm -f "$WAA_DIR/disable-next-start"
fixguard() {   # $1 = the guard's waa_state
    printf '#!/bin/sh\nprintf "status_schema=1\\nverify=ok\\npersist=enabled\\nprobation=no\\nconfirmed_this_boot=yes\\nselected_this_boot=yes\\nwaa_arm=pending\\nwaa_inputs=ok\\nwaa_state=%s\\nwaa_this_boot=none\\nwaa_on=yes\\n"\n' "$1" > "$WG/mx5dr-guard"
    chmod +x "$WG/mx5dr-guard"; rm -f "$W/fix.log"; do_fix; }
fixguard daemon_lock_held
check 'FIX directly, unclear reading: held (note, wireless screen), FIX not asked' 'grep -q "^note .*Turn it off first" "$W/fix.log" && grep -q "^screens" "$W/fix.log" && ! grep -q "^ask .*FIX puts" "$W/fix.log"'
fixguard ok
check 'FIX directly, clear reading with wireless on: FIX asked, no hold' '! grep -q "^note" "$W/fix.log" && grep -q "^ask .*FIX puts" "$W/fix.log"'
rm -f "$WG/waa-on"

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
