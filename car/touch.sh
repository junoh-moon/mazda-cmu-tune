#!/bin/sh
# cmu-tune touch front end: the only car-side interface (no keyboard, no shell typing).
# Started by the USB entry (.up file name evaluated by the CMU update scanner) when the stick is
# inserted. Every choice is a jci-dialog button; each action feeds the cmu-tune menu's own lines
# to its stdin, so there is one implementation of every change. Nothing changes before a press.
#
# The screen speaks only of CMU TUNE being installed or not (INSTALL / REMOVE); the parts behind
# it stay out of sight: install = profiler on (it confirms the first boot and drives the
# automatic rollback) + phase 1 on; remove = phase 1 off + profiler off. Both restart the CMU
# without asking; the restart never waits for a measurement. After REMOVE's restart (the stick
# still in) everything CMU TUNE and AA DR kept on the CMU is deleted (finish_remove).
#
# The release stick also carries the mazda-aa-dr bundle at its root (its own entry file left
# out, so this is the only entry). Phase 1 changes sm.conf, which mazda-aa-dr pins; this script
# therefore re-registers the mazda-aa-dr installed on the car right after (its
# tools/rebaseline.sh, mazda-aa-dr docs/INTEROP_KO.md contract 1), and undoes the change when
# that fails, so the two tools never disagree. A car copy older than rebaseline.sh is updated
# from this USB as part of INSTALL / REMOVE (its trial menu 1); nothing else of mazda-aa-dr is used.
#
# Button rule (same as mazda-aa-dr): in two-button dialogs the LEFT button is always the safe one.
HERE=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd -P) || exit 1
USB=$(dirname "$HERE")
. "$HERE/lib.sh"   # ROOT, BASE and safe_reboot (the menu's own functions)
# Every dialog body fits FIVE lines: the CMU shows five and does not scroll (v1.1.0 on the car).
# The version goes in the title bar.
TITLE="CMU TUNE v$(head -n 1 "$HERE/release.txt" 2>/dev/null || head -n 1 "$HERE/version.txt")"
DIALOG=${CMUTUNE_DIALOG:-$ROOT/jci/tools/jci-dialog}
LOG=$USB/cmutune-touch-log.txt
OUT=$ROOT/tmp/cmutune-touch.$$.out
answer=0

[ -n "$ROOT" ] || mount -o rw,remount "$USB" 2>/dev/null || :
# Both cores for this script and everything it starts (the menu, AA DR's export, the dialogs): the
# stock update scanner starts it on core 0 only, which the boot and a drive keep 84-100 % busy
# (core 1: 38-87 % idle; SAVE LOGS of 2026-11-24 ran 113 s on core 0). Both cores rather than core 1
# alone: the owner waits for these screens, and core 1 also draws the screen (the browser) and runs
# Android Auto; the kernel moves the work to whichever core is free. A failure changes nothing.
taskset -p 0x03 $$ >/dev/null 2>&1 || :
log_line() { printf '%s\n' "$1" >> "$LOG" 2>/dev/null || :; }
log_block() { { printf '== %s\n' "$1"; awk 1 "$2"; } >> "$LOG" 2>/dev/null || :; }   # awk 1: end with a newline

# One screen at a time: a second start (e.g. a copied "._" twin of the entry file) leaves quietly.
# flock is atomic and the kernel drops it when the holder exits, so a lock never goes stale.
exec 8> "$ROOT/tmp/cmutune-touch.lock" || exit 1
flock -n 8 || { log_line 'touch: already running; second start ignored'; exit 0; }

# CMUTUNE-RESTORE at the USB root: no dialog at all, straight back to the original files
# (no_dialog_restore below). Decided here, before anything could show a screen.
NO_DIALOG=0; [ ! -f "$USB/CMUTUNE-RESTORE" ] || NO_DIALOG=1
[ "$NO_DIALOG" = 1 ] || [ -x "$DIALOG" ] || { log_line 'touch: jci-dialog missing; nothing changed'; exit 1; }

# Without dialogs (NO_DIALOG=1) a screen is only logged and every question gets the safe answer.
no_screen() { [ "$NO_DIALOG" = 1 ] || return 1; log_line "screen not shown: $1"; answer=0; }
# The progress window is this script's own child: closed and reaped by its PID (a close by name
# could close another tool's dialog). One that had already ended by itself with an error did not
# show: logged. (kill also "succeeds" on a child that ended and is not reaped yet: its exit status
# tells, 143 = closed here by TERM.)
PROG_PID=; PROG_TEXT=
dismiss() {
    [ -n "$PROG_PID" ] || return 0
    kill "$PROG_PID" 2>/dev/null
    wait "$PROG_PID" 2>/dev/null; pg_rc=$?
    pg_b='\'   # its first line: up to the first backslash (BusyBox 1.19 ash needs it quoted in the pattern)
    case "$pg_rc" in 0|143) ;; *) log_line "progress: window ended by itself (exit $pg_rc): ${PROG_TEXT%%"$pg_b"*}";; esac
    PROG_PID=
}
show_progress() {
    ST_KEEP=no; ! no_screen "$1" || return 0
    dismiss
    "$DIALOG" --info --title="$TITLE" --text="$1" --no-cancel >/dev/null 2>&1 &
    PROG_PID=$!; PROG_TEXT=$1
}
# Preserve when the owner accepted the stop, before any USB work.
# The daemon keeps the first timestamp in this boot's private tmpfs.
radio_owner_stop() {
    sc_up=; { read -r sc_up sc_rest < "$ROOT/proc/uptime"; } 2>/dev/null
    answered=${sc_up%%.*}; answered=${answered:-0}
    [ -d "$ROOT/data_persist/waa" ] && [ ! -L "$ROOT/data_persist/waa" ] || return 0
    if ! (
        sec=${sc_up%.*}; centis=${sc_up#*.}
        case "$sec:$centis" in :*|*[!0-9:]*) exit 1;; esac
        [ "${#centis}" = 2 ] && [ "$sc_up" = "$sec.$centis" ] || exit 1
        dir=$ROOT/tmp/waa-aac; mark=$dir/radio-stop
        umask 077
        [ -d "$dir" ] || mkdir "$dir" || exit 1
        [ ! -L "$dir" ] && [ "$(stat -c '%u:%a' "$dir")" = "$(id -u):700" ] || exit 1
        [ ! -e "$mark" ] && [ ! -L "$mark" ] || exit 0
        tmp=$dir/.radio-stop.$$
        (set -C; printf '%s%s0\n' "$sec" "$centis" > "$tmp") || exit 1
        if ! mv "$tmp" "$mark"; then rm -f "$tmp"; exit 1; fi
    ) 2>/dev/null; then
        log_line 'wireless: could not publish the owner score cutoff'
    fi
}
ask_two() {   # left returns 0 (safe), right returns 1
    ST_KEEP=no; ! no_screen "$1" || return 0
    dismiss; sync; answer=0; shown=$(uptime_s)
    "$DIALOG" --confirm --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" >/dev/null 2>&1 || answer=$?
    case "$answer" in 0|1) ;; *) answer=9;; esac   # two buttons: any other code is no press (adv14c E4)
    answered=
    if [ "$answer" = 1 ]; then
        case "${4:-}:$3" in
            save:*) radio_owner_stop; freeze_waa_save;;
            stop:*|*:INSTALL|*:RESTART|*:FIX) radio_owner_stop;;
        esac
    fi
    [ -n "$answered" ] || answered=$(uptime_s)
    screen_row "$1" "$2" "$3"
    screen_ok
    return "$answer"
}
ask_three() { # 0 / 1 / 2 left to right; only navigates or leads to a two-button confirm
    ST_KEEP=no; ! no_screen "$1" || return 0
    dismiss; sync; answer=0; shown=$(uptime_s)
    "$DIALOG" --3-button-dialog --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" \
        --button3-label="$4" >/dev/null 2>&1 || answer=$?
    answered=
    [ "$answer:$4" != 2:INSTALL ] || radio_owner_stop
    [ -n "$answered" ] || answered=$(uptime_s)
    screen_row "$1" "$2" "$3" "$4"
    screen_ok
    return "$answer"
}
# One touch-log row per dialog (the presses were inferred from times before): its first text line,
# the uptime it was shown and answered, the button pressed (none(<code>) without a usable answer).
# Every screen starts and ends with a sync: the owner may switch the car off and pull the USB as soon
# as a screen is up or a button is pressed (kJUs 2026-12-09: LATER, key off, USB out at once).
# shown and answered are read right before the dialog and right after it returned, once: the row
# and screen_ok use the same two values (a slow append to the USB log in between is not time on
# screen: adv14 D01).
screen_row() {
    sr_l=${1%%\\n*}; sr_b="none($answer)"
    case "$answer" in 0) sr_b=$2;; 1) sr_b=${3:-$sr_b};; 2) sr_b=${4:-$sr_b};; esac
    log_line "screen: $sr_l | shown=$shown answered=$answered button=$sr_b"
    sync
}
note() { ask_two "$1" CLOSE OK || :; }   # either button just closes

# Any press confirms the first boot after INSTALL once: the right or middle button can only come
# from a person looking at a working screen; the left one counts only if the dialog stayed up for
# 2 s or more (a failing jci-dialog returns at once and could look like the left button's 0).
confirmed=no
screen_ok() {
    [ "$confirmed" = no ] || return 0
    case "$answer" in
        1|2) ;;
        0) [ $(( ${answered:-0} - ${shown:-0} )) -ge 2 ] || return 0;;
        *) return 0;;
    esac
    [ -f "$BASE/probation" ] || { confirmed=yes; return 0; }
    run_menu 7 || :
    # confirmed once menu 7 removed the mark; a mark it could have removed (1, 2) and did not is
    # tried again at the next press (0 and 3+ it never removes: adv14c E4)
    case "$(cat "$BASE/probation" 2>/dev/null)" in
        1|2) log_line 'confirm: the probation mark is still there; tried again at the next press';;
        *) confirmed=yes;;
    esac
}

run_menu() {  # no argument: the menu's status page; else those menu choices, without status pages
    menu_rc=0; t0=$(uptime_s)
    if [ "$#" = 0 ]; then   # the status page only
        printf '0\n' | sh "$HERE/menu" > "$OUT" 2>&1 || menu_rc=$?
    else   # the choices only, no status pages; a choice can change what the status page says
        ST_KEEP=no
        CMUTUNE_INSTALL_RO=${RO_INSTALL:-0} sh "$HERE/menu" "$@" < /dev/null > "$OUT" 2>&1 || menu_rc=$?
    fi
    log_block "menu $* exit=$menu_rc uptime=$t0-$(uptime_s)" "$OUT"
    # the root filesystem stayed writable: harmless when a restart follows (it comes back
    # read-only), reported at the end otherwise
    note_ro
    return "$menu_rc"
}
RO_FAILED=0; RO_PENDING=0; RESTARTED=0
# a helper's run ($OUT) reported that the root stayed writable (menu, AA TOUCH, AA DR wordings);
# ro_report also checks the real mount state, for helpers that only log it elsewhere
note_ro() {
    if grep -q -i -e '^RO-FAIL' -e 'READ-ONLY RESTORE FAILED' -e 'RESTORE READ-ONLY FAILED' "$OUT" "$OUT.err" 2>/dev/null; then RO_FAILED=1; fi
    if grep -q '^READ-ONLY RESTORE PENDING:' "$OUT" 2>/dev/null; then RO_PENDING=1; fi
}
# The menu finished this change ($1 = start of its last line); also when only the read-only
# restore failed (RO-FAIL: the files are in place; RO_FAILED is set).
menu_said() { grep -q "^$1" "$OUT" || grep -q "^RO-FAIL: $1" "$OUT"; }
MX5=$ROOT/data_persist/mx5-aa-dr
REBASE=$MX5/tools/rebaseline.sh
mx5dr_present() { [ -f "$USB/trial" ] && [ -f "$USB/touch.sh" ]; }
mx5dr_installed() { [ -f "$MX5/installed.txt" ]; }
# an install that was cut off before installed.txt was published (power loss): its pending marker
# or install lock remains, and its own installer refuses until trial menu 4 has recovered it
mx5dr_pending() { [ -e "$MX5/pending" ] || [ -d "$ROOT/data_persist/.mx5dr-install-lock" ]; }
car_version() { sed -n 's/^version=//p' "$MX5/installed.txt" 2>/dev/null | head -n 1; }
usb_version() { mx5dr_present && head -n 1 "$USB/bundle-version" 2>/dev/null; }
# ver_lt A B: A is older than B. X.Y.Z, a test build X.Y.Z.N after it and before the next release
# (README.md "시험판"), and X.Y.Z[.N]-tag.M older than X.Y.Z[.N]; exit 2 on a non-version.
ver_lt() {
    awk -v a="$1" -v b="$2" 'function k(v,  p, n, t) {
            if (v !~ /^[0-9]+\.[0-9]+\.[0-9]+(\.[0-9]+)?(-[A-Za-z]+\.[0-9]+)?$/) return ""
            t = (v ~ /-/); n = split(v, p, /[.-]/)
            return sprintf("%09d%09d%09d%09d", p[1], p[2], p[3], n - 2 * t > 3 ? p[4] : 0) (t ? sprintf("0%09d", p[n]) : "1000000000")
        }
        BEGIN { x = k(a); y = k(b); if (x == "" || y == "") exit 2; exit !(x "" < y "") }'
}
# this USB carries a newer mazda-aa-dr than the car (a car copy without version= is older)
usb_newer() {
    u=$(usb_version); [ -n "$u" ] || return 1
    c=$(car_version); ver_lt "${c:-0.0.0}" "$u"
}
# this USB carries an older mazda-aa-dr than the car (no bundle-version: older than any version=)
usb_older() {
    c=$(car_version); [ -n "$c" ] || return 1
    u=$(usb_version); [ -n "$u" ] || return 0
    ver_lt "$u" "$c"
}
run_trial() {
    trial_rc=0; t0=$(uptime_s)
    printf '%s\n' "$@" | sh "$USB/trial" > "$OUT" 2>&1 || trial_rc=$?
    note_ro
    log_block "mx5dr trial $* exit=$trial_rc uptime=$t0-$(uptime_s)" "$OUT"
    return "$trial_rc"
}
# sh rebaseline.sh [--check]: reg_rc and reg_res (its last stdout line without "result=")
reg_call() {
    reg_rc=0; t0=$(uptime_s)
    sh "$REBASE" "$@" < /dev/null > "$OUT" 2>/dev/null || reg_rc=$?
    reg_res=$(tail -n 1 "$OUT")
    case "$reg_res" in result=*) reg_res=${reg_res#result=};; *) reg_res="no-result:$reg_res";; esac
    log_block "mx5dr rebaseline $* exit=$reg_rc uptime=$t0-$(uptime_s)" "$OUT"
    note_ro
}

# Re-register the car's mazda-aa-dr against the current sm files. REG_WHY says why not:
# legacy (no rebaseline.sh) or rebaseline's result.
FAILED_SUM=; REG_TOUCHED=0   # REG_TOUCHED: a registration ran (a partial one may have moved pins)
mx5dr_rebaseline() {
    REG_WHY=
    mx5dr_installed || return 0
    if [ ! -f "$REBASE" ]; then REG_WHY=legacy; FAILED_SUM=$(sm_sum); return 1; fi
    REG_TOUCHED=1
    reg_call
    if [ "$reg_rc:$reg_res" = 0:done ]; then FAILED_SUM=; return 0; fi
    REG_WHY=$reg_res; FAILED_SUM=$(sm_sum)
    return 1
}
# After the files went back: register again only where mazda-aa-dr says it no longer matches.
mx5dr_align() {
    REG_WHY=
    mx5dr_installed || return 0
    if [ ! -f "$REBASE" ]; then REG_WHY=legacy; return 1; fi
    reg_call --check
    case "$reg_rc:$reg_res" in
        0:match) return 0;;
        4:*) mx5dr_rebaseline; return;;
    esac
    REG_WHY=$reg_res
    return 1
}
# a machine word on a screen line, cut to $2 columns (the touch log has it whole)
scr_word() { printf '%s' "$1" | cut -c1-"$2"; }
reg_msg() {
    case "$REG_WHY" in
        legacy) printf '%s' 'AA DR on this car is too old to\nfollow the change and stays off.\nUse MORE, TOOLS, REINSTALL.';;
        update_failed) printf '%s' 'AA DR could not be updated.';;
        tripped:*) printf '%s' 'AA DR had stopped itself. It\nstays off until MORE, TOOLS,\nREINSTALL.';;
        partial:*) printf '%s' 'AA DR update did not finish.\nCheck AA DR on the first screen.';;
        *:runtime_disabled) printf '%s' 'AA DR is set to stay off at the\nnext start. MORE, TOOLS, REINSTALL\nturns it on.';;
        precheck_failed:locked) printf '%s' 'Another installer was busy, so\nAA DR was not updated.';;
        *) printf '%s' 'AA DR could not be updated.';;   # the touch log has its result word
    esac
}

# Safety net before a restart and at exit: if this session changed the sm files or ran a
# registration, and the car's mazda-aa-dr says it does not match the files now, register again
# (a failure already shown for these same files is not retried).
ensure_registered() {
    mx5dr_installed && [ -f "$REBASE" ] || return 0
    cur=$(sm_sum)
    [ "$cur" != "$START_SUM" ] || [ "$REG_TOUCHED" = 1 ] || return 0
    [ "$cur" != "$FAILED_SUM" ] || return 0
    reg_call --check
    [ "$reg_rc" = 4 ] || return 0
    log_line 'safety net: registering MX5 AA DR against the current files'
    if mx5dr_rebaseline; then
        note 'AA DR was updated for the\nfiles now in place.'
    else
        log_line "safety net: MX5 AA DR registration failed ($REG_WHY)"
        note "$(reg_msg)\n\nSee cmutune-touch-log.txt."
    fi
}

# md5 of the two files mazda-aa-dr pins; compared before and after every phase 1 action.
sm_sum() { cat "$ROOT/jci/sm/sm.conf" "$ROOT/jci/sm/sm_WCP.conf" 2>/dev/null | md5sum | cut -d' ' -f1; }

# One line of the menu's status page. Each call reads the car again (a status run of the menu, 2-7 s
# each at boot on the car: touch log of upload cmu-20261122-slhx), except while ST_KEEP=yes: then
# the last reading ($OUT.st) is used. It is kept only from main_menu's one reading up to the first
# screen, and from the plan of an INSTALL press to its start snapshot; any screen (dialog or
# progress window) and any menu choice end it.
ST_KEEP=no
state() {
    if [ "$ST_KEEP" != yes ] || [ ! -f "$OUT.st" ]; then st_o=$OUT; OUT=$OUT.st; run_menu >/dev/null 2>&1; OUT=$st_o; fi
    awk -v k="$1" 'index($0, k)==1 {sub(/^[^:]*: */, ""); print; exit}' "$OUT.st"
}
field() { echo "$1" | awk '{print $1}'; }
# The two opt-in items (car/menu opted_in) in the last reading of state: "camwarn=off btfast=on "
opt_ins() { awk '/^(camwarn|btfast) *:/ {printf "%s=%s ", $1, $3}' "$OUT.st"; }

# whole seconds since power-on, without a process (read of a /proc file can fail with the value
# read on the CMU: the value counts, the status does not)
uptime_s() { u_s=; { read -r u_s u_x < "$ROOT/proc/uptime"; } 2>/dev/null; u_s=${u_s%%.*}; echo "${u_s:-0}"; }

ro_deferred() {
    [ "$RO_PENDING" = 1 ] || return 0
    log_line 'READ-ONLY RESTORE DEFERRED: / (restart accepted)'
    RO_PENDING=0
}

do_restart() {
    ensure_registered
    log_line "restart: requested uptime=$(uptime_s) boot=$(cut -c1-8 "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null)"
    [ "$RO_FAILED" = 0 ] || log_line 'restart: root stayed writable; the restart makes it read-only again'
    # an unwritable log never blocks the restart (tried in a subshell: a failed redirection
    # of a special built-in would end this shell)
    rs_out=$LOG; ( : >> "$LOG" ) 2>/dev/null || rs_out=/dev/null
    if safe_reboot "$LOG" >> "$rs_out" 2>&1; then RESTARTED=1; ro_deferred
    else note 'The CMU did not restart.\n\nLogs: cmutune-touch-log.txt'; fi
}
# The root filesystem stayed writable and no restart follows: say so once at the end.
# "/" mounted read-write right now (/proc/mounts, as lib.sh root_rw reads it). Covers every helper,
# including those whose read-only failure is only in their own log (TouchTune) or wording (AA DR).
root_is_rw() { awk '$2 == "/" {o = $4} END {exit !(("," o ",") ~ /,rw,/)}' "$ROOT/proc/mounts" 2>/dev/null; }
ro_report() {
    [ "$RESTARTED" = 0 ] || return 0
    if [ "$RO_PENDING" = 1 ]; then
        log_line 'READ-ONLY RESTORE FAILED: / (install stopped without a restart)'
        RO_PENDING=0; RO_FAILED=1
    fi
    [ "$ROOT_RW_AT_START" = yes ] || ! root_is_rw || RO_FAILED=1
    [ "$RO_FAILED" = 1 ] || return 0
    log_line 'readonly: root stays writable until the next restart'
    # only a restart of the CMU finishes it (an engine off and on does not restart the CMU: the
    # car's own records): RESTART is offered here (owner rule 2026-11-22)
    answer=0
    ask_two 'One last step did not finish.\nRestart the CMU now to finish it?\n\nLogs: cmutune-touch-log.txt' LATER RESTART || answer=$?
    [ "$answer" = 1 ] && do_restart
    return 0
}

# Back to the original files (phase 1 off, mazda-aa-dr following them, profiler off, rollback
# records exported and archived). $1=always: align mazda-aa-dr even when the files did not change;
# $1=noalign: never (REMOVE uninstalls mazda-aa-dr right after).
# INSTALL passes its temporary menu choice as $2 when it will put CMU TUNE back.
# 0 = done; 1 = not all back (files mixed or profiler still on); 2 = files back but mazda-aa-dr
# not following (REG_WHY).
to_original() {
    before=$(sm_sum)
    run_menu "${2:-4}" || :
    p1=$(state 'phase1    :')
    if [ "$p1" != off ]; then log_line "original: phase1 '$p1'"; return 1; fi
    if optional_left_screen; then
        # During failed INSTALL recovery only, keep the profiler for ct_apply
        # if the remaining items are already on as they were at the press.
        if [ -n "${3:-}" ] && ! optional_left_screen "$3"; then return 0; fi
        log_line 'original: optional files not original yet'; return 1
    fi
    reg=0
    if [ "${1:-}" = noalign ]; then :
    elif [ "$(sm_sum)" != "$before" ] || [ "${1:-}" = always ]; then mx5dr_align || reg=2; fi
    archive_rollbacks || :   # not saved: they stay, and the notice after the restart says so
    if ! run_menu 2 || [ "$(field "$(state 'profiler  :')")" != off ]; then
        log_line 'original: profiler not turned off'; return 1
    fi
    return "$reg"
}

# Rollback records are exported to the USB, then moved aside so the notice shows once: only when
# the save this made holds the same bytes of each (menu 5 checks every copy too). Otherwise they
# stay where they are: the notice comes again and tries again, and SAVE LOGS takes them. 1 = not
# saved (a full USB, Codex survey 2026-11-22 item 3).
archive_rollbacks() {
    ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1 || return 0
    ar_before=$(ls -d "$USB"/cmutune-logs/save-* 2>/dev/null)
    if run_menu 5 && grep -q 'Copied [0-9]* logs to USB' "$OUT" &&
       ar_new=$(ls -d "$USB"/cmutune-logs/save-* 2>/dev/null | not_in "$ar_before") &&
       [ -n "$ar_new" ] && [ "$(echo "$ar_new" | wc -l)" = 1 ]; then
        ar_ok=yes; for r in "$BASE"/logs/rollback-*.txt; do cmp -s "$r" "$ar_new/${r##*/}" || ar_ok=no; done
        if [ "$ar_ok" = yes ]; then
            # archived only when the move worked (adv14 D05); otherwise the notice comes again
            if mkdir -p "$BASE/logs/seen" 2>/dev/null && mv "$BASE"/logs/rollback-*.txt "$BASE/logs/seen/" 2>/dev/null; then return 0; fi
            log_line 'rollback: saved to the USB, but not moved aside on the car; they stay'
            return 1
        fi
    fi
    log_line 'rollback: records not saved to the USB; they stay on the car'
    return 1
}
# The automatic rollback finished: one of its records says so (car/boot.sh writes result=restored
# only when every file is original again; an unfinished one is retried at every boot and leaves
# result=incomplete). Such a record only waits to be saved, it never asks for FIX (adv14c E1).
rollback_done() { grep -q '^result=restored$' "$BASE"/logs/rollback-*.txt 2>/dev/null; }
# A working install superseded the finished rollback: its records go to logs/seen, where SAVE LOGS
# (menu 5) still copies them and deletes them once the USB copy is verified.
retire_rollbacks() {
    ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1 || return 0
    mkdir -p "$BASE/logs/seen" 2>/dev/null && mv "$BASE"/logs/rollback-*.txt "$BASE/logs/seen/" 2>/dev/null ||
        log_line 'rollback: records not moved aside after the install; they stay'
}

# ---------------------------------------------------------------- unified INSTALL (v1.1.0)
# One button brings every part to this stick (README.md "릴리즈 절차"):
#   AA TOUCH (oem-aa-mod, only when missing) -> CMU TUNE -> AA DR -> DRIVE TOUCH (TouchTune, only
#   when missing; its installer requests the one SafeReboot) -> otherwise our SafeReboot.
# Order rule: AA TOUCH edits sm.conf, so CMU TUNE phase 1 is turned off first and on again after
# (CMU TUNE refuses files another tool changed), and AA DR is registered after every sm change.
# AA DR must be able to follow before anything changes (contract 1: the two never disagree); if
# its step still fails, the sm changes of this run are taken back so it matches again.
aa_state() { sh "$HERE/aatouch.sh" status 2>/dev/null | sed -n 's/^aatouch: //p'; }
dt_state() { sh "$HERE/drivetouch.sh" status 2>/dev/null | sed -n 's/^drivetouch: //p'; }
aa_on_stick() { [ -f "$USB/third_party/oem-aa-mod/libpatch-blmjciaapa.so" ]; }
dt_on_stick() { [ -f "$USB/third_party/touchtune/install-patches.sh" ]; }
# 12 + 1 + 15 + 1 + a word of up to 7 letters = 36 (the screen's width): every text a row can carry
# is at most 15 characters with versions of up to 6 (1.0.14), and every action word at most 7
# (tests/touch_fixture_test.sh generates them all; adv14 D1: CHECK took a row to 37). A row that
# would still be longer, "<old> > <new>" with a test build such as 1.2.16.1 (README.md "시험판"),
# shows only the new number.
row() {
    rt=$2; [ $((14 + ${#rt} + ${#3})) -le 36 ] || rt=${rt##* > }
    printf '%-12s %-15s %s\n' "$1" "$rt" "$3"
}

# A mixed phase 1 that a newer stick can simply update (review 2026-12-09 F1, round 2 F2): the
# installed release's own manifest says every phase-1 file row it wrote is applied and recorded
# (lib.sh manifest_core_on), and every target it leaves off is stock it never touched (lib.sh
# recordless_off; the shipped stock md5 proves the wrap targets are stock), so "phase 1 on"
# installs them like any update. Anything else mixed -- an install or removal that did not
# finish, a file another tool changed -- needs FIX.
mixed_updatable() {
    uv=$(head -n 1 "$HERE/version.txt")
    iv=$(head -n 1 "$BASE/installed-version" 2>/dev/null)
    [ -n "$iv" ] && manifest_core_on 'phase1' && recordless_off 'phase1'
}

# Sets CT_DO, DR_DO (add | update | repair | register | none | block), AT_DO, DT_DO (add | none |
# check), ROWS (the first-screen table), TODO (how many parts change) and BLOCK (why INSTALL
# cannot run; empty when it can). $1=reinstall: CMU TUNE and AA DR again, never older than the car.
plan() {
    force=${1:-}; BLOCK=
    p1=$(state 'phase1    :'); uv=$(head -n 1 "$HERE/version.txt")
    iv=$(head -n 1 "$BASE/installed-version" 2>/dev/null)
    if [ "$p1" = off ]; then CT_DO=add; ct='not installed'
    elif [ -n "$iv" ] && ver_lt "$uv" "$iv"; then CT_DO=none; ct="$iv (newer)"
    elif [ -n "$force" ]; then CT_DO=update; ct="$iv again"
    elif [ -z "$iv" ] || ver_lt "$iv" "$uv"; then CT_DO=update; ct="${iv:-old} > $uv"
    else CT_DO=none; ct=$iv; fi
    u=$(usb_version); dr_health
    case "$DRH" in
        absent)
            if mx5dr_present; then DR_DO=add; dr='not installed'; else DR_DO=none; dr='not on this USB'; fi;;
        interrupted)   # a first install cut off: nothing installed has records to keep
            if mx5dr_present; then DR_DO=repair; dr="failed > $u"; else DR_DO=none; dr='failed, no copy'; fi;;
        unknown)   # a stop cannot be ruled out: only REINSTALL, which saves its logs before arming it
            DR_DO=block; dr="$(car_version) stopped"
            if mx5dr_present && ! usb_older; then
                BLOCK="AA DR is not running normally\n($(scr_word "$DRH_WHY" 33)).\nUse MORE, TOOLS, REINSTALL\n(it saves AA DR logs first)."
                [ -z "$force" ] || { DR_DO=repair; dr="$(car_version) again"; BLOCK=; }
            else BLOCK="AA DR is not running normally\n($(scr_word "$DRH_WHY" 33)).\nThis USB has no AA DR $(car_version)\nor newer to repair it."; fi;;
        *)   # match, mismatch: replaced by a newer copy, or registered again
            case "$DRH" in mismatch) DR_DO=register; dr="$(car_version) off";; *) DR_DO=none; dr=$(car_version);; esac
            # (a registration needs no copy on the stick: its row keeps "off" only)
            if ! mx5dr_present; then [ "$DR_DO" = register ] || dr="$dr, no copy"
            elif usb_newer; then DR_DO=update; dr="$(car_version) > $u"
            elif usb_older; then [ "$DR_DO" = register ] || dr="$dr (newer)"
            elif [ -n "$force" ]; then DR_DO=repair; dr="$(car_version) again"
            fi;;
    esac
    s=$(aa_state)
    case "$s" in
        on) AT_DO=none; at=installed;;
        old\ *)   # an earlier oem-aa-mod release: its libraries are replaced (UPDATE), nothing else
            if aa_on_stick; then AT_DO=update; av=$(sed -n '1s/^oem-aa-mod \([0-9][0-9.]*\).*/\1/p' "$USB/third_party/oem-aa-mod/SOURCE.txt" 2>/dev/null); at="${s#old } > $av"
            else AT_DO=none; at=installed; fi;;
        off) if ! aa_on_stick; then AT_DO=none; at='not on this USB'
             elif [ "$p1" != off ] && [ -n "$iv" ] && ver_lt "$uv" "$iv"; then
                 # adding it turns CMU TUNE off and on again from this stick (do_all: on and mixed
                 # alike): never an older one
                 AT_DO=check; at='needs newer USB'
             elif sh "$HERE/aatouch.sh" check > "$OUT" 2>&1 && grep -q '^AA touch can be added' "$OUT"; then
                 AT_DO=add; at='not installed'
             else AT_DO=check; at='cannot be added'; log_block 'aatouch check (plan)' "$OUT"; fi;;
        *) AT_DO=check; at='half installed';;
    esac
    case "$(dt_state)" in
        on) DT_DO=none; dt=set;;
        off) if dt_on_stick; then DT_DO=add; dt='not set'; else DT_DO=none; dt='not on this USB'; fi;;
        *) DT_DO=check; dt='changed by tool';;
    esac
    TODO=0; ROWS=
    for c in "CMU TUNE|$ct|$CT_DO" "AA DR|$dr|$DR_DO" "AA TOUCH|$at|$AT_DO" "DRIVE TOUCH|$dt|$DT_DO"; do
        n=${c%%|*}; r=${c#*|}; t=${r%|*}; d=${r##*|}
        case "$d" in add) w=ADD; TODO=$((TODO + 1));; update) w=UPDATE; TODO=$((TODO + 1));;
                     repair|register) w=REPAIR; TODO=$((TODO + 1));; check|block) w=CHECK;; *) w=OK;; esac
        ROWS="$ROWS$(row "$n" "$t" "$w")\n"
    done
    ROWS4=$ROWS; TODO4=$TODO; waa_rows
    log_line "plan: CT=$CT_DO DR=$DR_DO AT=$AT_DO DT=$DT_DO${WA_DO:+ WA=$WA_DO} todo=$TODO block=${BLOCK:+yes}"
}

# The WIRELESS AA row of the first screen (owner 2026-11-22), only with the wireless parts on this
# stick (otherwise the first screen stays as before). WA_DO: add (INSTALL turns it on: AA DR's
# menu 1 from this stick does it, or, with AA DR as it is, a TURN ON), on, off (the owner turned
# it off; INSTALL keeps it off), check (on but not running for a reason the status screen gives,
# or it cannot be turned on, or the reading is unclear); empty without the row. wt: the row's text.
waa_plan() {
    WA_DO=
    waa_on_stick || return 0
    # nothing of AA DR on the car and nothing wireless left over: INSTALL brings it, turned on
    if [ "$DR_DO" = add ] && ! waa_present && [ "$WAA_LATCH" != yes ]; then WA_DO=add; wt='off > on'; return 0
    fi
    waa_read "${fw:-ok}"
    if [ "$WS" = unknown ]; then WA_DO=check; wt="can't tell"
    elif [ "$WN" = on ]; then
        WA_DO=on; wt=on
        if [ "$WS" = this ]; then
            case "$WT" in
                running|waiting|starting) ;;
                no_dial|no_bt) WA_DO=check;;              # the phone: the status screen says what to do
                *) WA_DO=check; wt='on, paused';;         # Wi-Fi not ready, stopped, unclear start
            esac
        elif [ -n "$WR" ]; then WA_DO=check; wt='on, paused'   # this start not wireless for a reason of its own
        fi
    elif [ "$W_OWNER" = off ]; then WA_DO=off; wt=off
    else
        case "$DR_DO" in
            add|update|repair) WA_DO=add;;   # its menu 1 prepares and turns it on
            *) if [ "$WS" = ready ]; then WA_DO=add; else WA_DO=check; fi;;
        esac
        if [ "$WA_DO" = add ]; then wt='off > on'; else wt='not possible'; fi
    fi
}
# The first screen's rows: the four of plan (ROWS4, TODO4) and, with the wireless parts on this
# stick, the WIRELESS AA row as the car is now (also after BACK from a wireless screen). ROWS ends without
# a line break when the fifth row is there (the screen shows five lines).
waa_rows() {
    ROWS=$ROWS4; TODO=$TODO4
    waa_plan
    [ -n "$WA_DO" ] || return 0
    case "$WA_DO" in add) w=ADD; TODO=$((TODO + 1));; on) w=OK;; off) w=OFF;; *) w=CHECK;; esac
    ROWS="$ROWS$(row "WIRELESS AA" "$wt" "$w")"
}
# AA DR's state, classified in one place for the plan, the snapshot and the last look before it
# is armed. DRH:
#   absent       not installed, nothing left over
#   interrupted  not installed, a first install was cut off (pending marker or install lock)
#   match        installed, registered for these files and running
#   mismatch     installed and healthy, registered for other sm files
#   unknown      installed, and a stop cannot be ruled out (stopped, cut off, not ready, too old to
#                report, one-boot); DRH_WHY says which
# What AA DR's check (rebaseline.sh --check, its guard) reads, as inode, size and time of each file
# (any writer's change shows), with the two pinned sm files and the boot. Read before the check.
dr_fp() {
    { sm_sum; boot_id; stat -c '%i %s %Y %n' "$MX5" "$MX5"/* "$MX5"/guard/* "$MX5"/tools/* "$MX5/logs/bt-fail" \
        "$ROOT"/tmp/mx5dr* "$ROOT/data_persist/.mx5dr-install-lock" "$WAA_DIR" "$WAA_DIR"/* 2>/dev/null; } | md5sum | cut -d' ' -f1
}
# At the INSTALL press the plan and the start snapshot (and a REINSTALL's log save) read AA DR's
# state within seconds of each other (2-3 checks of 1-2 s each on the car, touch log of
# 2026-11-24). From the plan until the first step changes anything (DRH_REUSE=yes) a later reading
# uses the plan's when nothing it reads changed meanwhile.
DRH_REUSE=no; DRH_FP=
dr_health() {
    if [ "$DRH_REUSE" = yes ] && [ -n "$DRH_FP" ] && [ "$(dr_fp)" = "$DRH_FP" ]; then
        DRH=$DRH_KEPT; DRH_WHY=$DRH_WHY_KEPT; log_line "press: AA DR reading reused ($DRH)"; return 0
    fi
    DRH_FP=; [ "$DRH_REUSE" != yes ] || DRH_FP=$(dr_fp)
    dr_health_read
    DRH_KEPT=$DRH; DRH_WHY_KEPT=$DRH_WHY
}
dr_health_read() {
    DRH_WHY=
    if ! mx5dr_installed; then
        if mx5dr_pending; then DRH=interrupted; else DRH=absent; fi; return 0
    fi
    DRH=unknown
    if mx5dr_pending; then DRH_WHY=interrupted; return 0; fi
    if [ ! -f "$REBASE" ]; then DRH_WHY=too-old; return 0; fi
    reg_call --check
    case "$reg_rc:$reg_res" in
        0:match) DRH=match;;
        4:*) DRH=mismatch;;
        *:unknown:pending) DRH_WHY=interrupted;;   # its check says pending before it looks at a stop
        *) DRH_WHY=${reg_res#unknown:};;
    esac
}

STEPS=; STEP_N=0; STEP_M=0; DONE_LIST=
lbl() { echo "$1" | tr '_' ' '; }
step_begin() {   # $1 = step; the progress window lists done, current and coming steps
    STEP_N=$((STEP_N + 1)); cur=$1
    list=; for x in $STEPS; do
        case " $DONE_LIST " in *" $x "*) m=x;; *) if [ "$x" = "$cur" ]; then m='>'; else m=' '; fi;; esac
        n=$(lbl "$x"); [ "$x" != DRIVE_TOUCH ] || n="$n (restarts by itself)"
        list="$list\n[$m] $n"
    done
    show_progress "Installing $STEP_N of $STEP_M. Keep the USB in.$list"
}
step_done() { DONE_LIST="$DONE_LIST $1"; }

# ---- what the car is, taken from the car itself (never from which branch ran): one line per part
# CMU TUNE: off | on <installed-version> | mixed | foreign; AA DR: none | <version> <registration>;
# AA TOUCH / DRIVE TOUCH: their status scripts' word; wireless: next-start setting;
# sm: the md5 of the two pinned sm files.
snap() {
    s_p1=$(state 'phase1    :')
    case "$s_p1" in on) s_ct="on $(head -n 1 "$BASE/installed-version" 2>/dev/null)";; *) s_ct=$s_p1;; esac
    s_ct="$s_ct, profiler $(field "$(state 'profiler  :')")"
    for k in $(opt_ins); do [ "${k#*=}" = off ] || s_ct="$s_ct, ${k%%=*} ${k#*=}"; done
    dr_health
    case "$DRH" in
        absent) s_dr=none;; interrupted) s_dr=interrupted;;
        match) s_dr="$(car_version) follows";;
        mismatch) s_dr="$(car_version) not-registered";;
        *) s_dr="$(car_version) not-running";;
    esac
    s_keys=; for k in bus_bcm_speed_restriction lvds_speed_restriction; do   # a missing key is "enable"
        v=$(cat "$ROOT/sys/class/nvram/nv-config/keys/$k" 2>/dev/null | tr -d '\r\n'); s_keys="$s_keys ${k%%_*}=${v:-enable}"
    done
    s_waa=off; ! waa_setting || s_waa=on
    printf 'CMU_TUNE|%s\nAA_DR|%s\nAA_TOUCH|%s\nDRIVE_TOUCH|%s\nWIRELESS_AA|%s\nsm|%s\n' \
        "$s_ct" "$s_dr" "$(aa_state)" "$(dt_state | cut -d' ' -f1) Common.js=$(sh "$HERE/drivetouch.sh" common 2>/dev/null)$s_keys" "$s_waa" "$(sm_sum)"
}
# Compared with $SNAP0 (taken when INSTALL was pressed): one screen line per part that changed.
# Sets CHANGED (screen lines) and DR_NOTE (what AA DR's new state means, when it changed for the worse).
compare_to_start() {
    snap > "$OUT.snap1"
    CHANGED=$(awk -F'|' 'NR == FNR {was[$1] = $2; next}
        $1 != "sm" && was[$1] != $2 {k = $1; gsub(/_/, " ", k); printf "%s: %s > %s\\n", k, (was[$1] == "" ? "?" : was[$1]), $2}' \
        "$OUT.snap0" "$OUT.snap1")
    # AA DR's line when it changed and does not follow now: what that state means for the user
    DR_NOTE=$(awk -F'|' 'NR == FNR {was[$1] = $2; next}
        $1 == "AA_DR" && was[$1] != $2 && $2 != "none" && $2 !~ / follows$/ {
            print "AA DR is off: use TOOLS, REINSTALL." }' "$OUT.snap0" "$OUT.snap1")
    # (a second line when "Changed: " and the names would pass 36 columns)
    PARTS=$(awk -F'|' 'NR == FNR {was[$1] = $2; next}
        $1 != "sm" && was[$1] != $2 {k = $1; gsub(/_/, " ", k)
            if (s == "") l = k; else if (length(l) + 2 + length(k) > 27) { s = s ",\\n"; l = k } else { s = s ", "; l = l ", " k }
            s = s k} END {print s}' \
        "$OUT.snap0" "$OUT.snap1")
}

# A missing USB manifest must never turn a setting into a file operation.
# Read the key once and call only the settings client, which never remounts /.
restore_bt() {
    bt_key=com/jci/blm/bca/incomingConnTimeout
    [ "$(manifest_lines btfast)" = "btfast $bt_key setting 5000:2000" ] ||
        { err 'cannot verify the Bluetooth setting on the USB'; return 1; }
    case "$1" in
        on) setting_precheck_on "$bt_key" && setting_on btfast "$bt_key" 5000:2000;;
        off) setting_off "$bt_key" retry;;
    esac
}

# Any step that fails: back toward the start (CMU TUNE off, AA TOUCH out if this run added it,
# CMU TUNE on again if it was, AA DR registered for the files then in place), then one screen that
# says what differs from the start, taken from the car itself. $1 = step, $2 = why. No restart follows.
# $3 = keep: every step finished, only an opt-out did not work: the finished steps stay.
step_fail() {
    log_line "install: stopped at $1 ($2)"
    mixed=no
    if [ "$1" != DRIVE_TOUCH ] && [ -z "${3:-}" ] && { [ "$CT_RAN" = yes ] || [ "$AT_RAN" = yes ]; }; then
        # A setting alone never requires taking down phase 1. Run the same
        # locked item actions in a subshell; the final snapshot reports any
        # refusal, and the record stays available for a later restore.
        case "$CT_RAN:$CT_WROTE: $OPT_START" in
            yes:no:*" btfast=on "*)
                if [ "$BT_CHANGED" = yes ] || [ "$(setting_ask get)" = stock ]; then
                    (restore_bt on) > "$OUT" 2>&1
                    log_block 'restore btfast on' "$OUT"
                fi;;
            yes:no:*)
                if [ "$BT_CHANGED" = yes ] || { [ "$BT_CHANGED" = pending ] && [ "$(setting_ask get)" = ours ]; }; then
                    (restore_bt off) > "$OUT" 2>&1
                    log_block 'restore btfast off' "$OUT"
                fi;;
        esac
        # back toward the start only if phase 1 wrote something this run (CT_WROTE, review
        # 2026-12-09 round 2 F3); a step that failed without writing leaves the car as it was
        if { [ "$CT_RAN" = yes ] || [ "$ct_was" = on ]; } && [ "${CT_WROTE:-yes}" != no ]; then
            keep_opts=
            [ "$ct_was" != on ] || keep_opts=$OPT_START
            to_original noalign "$ct_off_choice" "$keep_opts" >/dev/null; [ $? = 1 ] && mixed=yes
        fi
        if [ "$AT_RAN" = yes ]; then
            sh "$HERE/aatouch.sh" remove > "$OUT" 2>&1; log_block 'aatouch remove' "$OUT"; note_ro
        fi
        # the opt-in items as they were at the press, not as this stick's markers ask
        # (an explicit export: BusyBox 1.19 ash, see ct_apply)
        CMUTUNE_OPT_BACK=$OPT_START; export CMUTUNE_OPT_BACK
        if [ "${CT_WROTE:-yes}" != no ] && [ "$ct_was" = on ] && [ "$mixed" = no ] && [ "$p1" != on ] && ! ct_apply; then   # p1: to_original's
            # it failed again: all the way off (profiler too), or FIX when even that leaves it mixed
            to_original noalign "$ct_off_choice" >/dev/null; [ $? = 1 ] && mixed=yes
        fi
        unset CMUTUNE_OPT_BACK
    fi
    # AA DR follows whatever files are in place now, if this run changed them (a failed AA DR
    # registration alone is not retried)
    # (a failed alignment is reported by the AA DR line of the screen, from the snapshots)
    if [ "$mixed" = no ] && { [ "$CT_RAN" = yes ] || [ "$AT_RAN" = yes ]; }; then mx5dr_align || :; fi
    compare_to_start
    log_block 'install: compared with the start' "$OUT.snap1"
    [ -z "$CHANGED" ] || log_line "install: changed from the start: $(printf '%b' "$CHANGED" | tr '\n' ';')"
    if [ -z "$PARTS" ]; then what='Nothing was changed.'; else what="Changed: $PARTS"; fi
    # five lines at most: the notes that fit below, the most urgent first
    fl=$(printf '%s' "$what" | awk '{n += gsub(/\\n/, "")} END {print n + 1}'); fl=$((fl + 2))   # lines so far
    for n in "$([ "$mixed" = no ] || echo 'CMU TUNE files mixed: use FIX.')" "$DR_NOTE" \
             "${3:+Try TOOLS, REINSTALL again.}" \
             "$([ "${DR_EXPORTED:-no}" != yes ] || ! mx5dr_installed || { if [ "${DR_FIN:-}" = 0 ]; then echo 'AA DR paused until a restart.'; else echo 'AA DR pause not confirmed.'; fi; })"; do
        [ -n "$n" ] && [ "$fl" -lt 5 ] || continue
        what="$what\n$n"; fl=$((fl + 1))
    done
    answer=0
    ask_two "Stopped: $(lbl "$1"). Not restarted.\nWhy: $(scr_word "$2" 31)\n$what" CLOSE 'SAVE LOGS' || answer=$?
    [ "$answer" = 1 ] && do_save_all
    [ "$mixed" = no ] || do_fix
}

# CMU TUNE phase 1 (and the profiler that guards its first boot) on, as INSTALL always did.
# Sets CT_WROTE=yes when any menu run said a file was written ("on : ", or "off: " for an opt-in item
# taken back), so a later failure
# restores only what changed (review 2026-12-09 round 2 F3). CT_OPTOUT: the opt-in item the menu
# should have turned off and could not (its WARN lines), as the failure screen says it.
ct_apply() {
    CT_OPTOUT=
    prof_was=$(field "$(state 'profiler  :')")
    if [ "$prof_was" != on ] && ! { run_menu 1 && menu_said 'Profiler on'; }; then
        [ "$(field "$(state 'profiler  :')")" = off ] || run_menu 2 || :
        grep -q '^on : ' "$OUT" && CT_WROTE=yes
        return 1
    fi
    # BusyBox 1.19 ash needs an explicit export across run_menu's child sh.
    CMUTUNE_RADIO_REARM=0; [ "${1:-}" != reinstall ] || CMUTUNE_RADIO_REARM=1
    export CMUTUNE_RADIO_REARM
    ok3=no; run_menu 3 && menu_said 'Phase 1 on' && ok3=yes
    # File and console writes require full rollback; setting keys are separate.
    grep -qE '^(on : |off: )(/|syslog )' "$OUT" && CT_WROTE=yes
    grep -q '^FAIL: btfast: not turned on and the stock value is not confirmed' "$OUT" && BT_CHANGED=pending
    grep -qE '^(on : |off: )com/jci/' "$OUT" && BT_CHANGED=yes
    ! grep -q '^WARN: btfast not all original (\(on\|mixed\))' "$OUT" || CT_OPTOUT='Bluetooth option not turned off'
    ! grep -q '^WARN: camwarn could not restore' "$OUT" || CT_OPTOUT='camera warning still hidden'
    unset CMUTUNE_RADIO_REARM
    CT_REARM_PINS=$(sed -n 's/^radio-rearm //p' "$OUT")
    [ "$(state 'phase1    :')" = on ] && [ "$ok3" = yes ]
}
install_done_screen() {
    if [ -n "$CT_REARM_PINS" ]; then
        if (lock_mounts && [ "$(item_state radio)" = on ] &&
            "$RADIO/pick" install $CT_REARM_PINS rearm) > "$OUT" 2>&1; then
            CT_RADIO_NOTE="$CT_RADIO_NOTE\nWi-Fi changes resume next start."
        else
            CT_RADIO_NOTE="$CT_RADIO_NOTE\nWi-Fi changes could not resume."
        fi
        log_block 'radio re-arm' "$OUT"
    fi
    if [ "$RO_FAILED" = 1 ]; then
        show_progress 'Read-only restore failed.\nRestarting...'
    else
        show_progress "Done. Restarting...${CT_RADIO_NOTE}"
    fi
}
# Contract 1: an AA DR that cannot rule out a stop has its logs saved before it is armed again.
# Once per session; sets DRH (dr_health) for the caller.
dr_save_first() {
    dr_health
    [ "$DRH" = unknown ] && [ "${DR_EXPORTED:-no}" != yes ] || return 0
    show_progress 'Saving AA DR logs first...'
    d=$(logs_dir) && mx5dr_checked_export "$d" || return 1
    DR_EXPORTED=yes
}
# AA DR follows the sm files now in place: installed or updated from the stick (trial 1, which
# registers the current files), or just registered again. Success is judged by the contract
# (installed.txt version= and rebaseline.sh --check), not by trial's wording.
dr_apply() {
    REG_WHY=
    case "$DR_DO" in
        add|update|repair) REG_TOUCHED=1
            # contract 1, again at the last moment before it is armed (it can stop itself at any
            # time, also during this INSTALL)
            dr_save_first || { REG_WHY=logs_not_saved; return 1; }
            dr_repair=no
            if mx5dr_pending || [ "$DRH_WHY" = interrupted ]; then   # a cut-off transaction: its menu 4 first
                # a repair, not a REMOVE: the wireless setting stays through menu 4 and the menu 1
                # after it (MX5DR_REPAIR: uninstall.sh, install.sh)
                dr_repair=yes; ( MX5DR_REPAIR=1; export MX5DR_REPAIR; run_trial 4 ) || :
                if mx5dr_pending; then REG_WHY=recovery_failed; return 1; fi
            fi
            inst_before=$(md5 "$MX5/installed.txt" 2>/dev/null)
            if [ "$dr_repair" = yes ]; then ( MX5DR_REPAIR=1; export MX5DR_REPAIR; run_trial 1 0 ) || :
            else run_trial 1 0; fi
            if [ -f "$REBASE" ] && [ "$(car_version)" = "$(usb_version)" ] &&
               [ "$(md5 "$MX5/installed.txt" 2>/dev/null)" != "$inst_before" ]; then reg_call --check
            else reg_rc=x; reg_res=not_installed; fi
            [ "$reg_rc:$reg_res" = 0:match ] || { REG_WHY=update_failed; FAILED_SUM=$(sm_sum); return 1; };;
        register) mx5dr_rebaseline || return 1;;
        block) REG_WHY=not_ready; return 1;;
        *) if [ "$(sm_sum)" != "$START_SUM" ]; then mx5dr_rebaseline || return 1; fi;;
    esac
    return 0
}
aa_ok() { note_ro; menu_said "$1"; }   # the AA TOUCH script's last run ($OUT) finished

# Before a plan that changes CMU TUNE: is the Bluetooth value known, so that a failure can go back to it?
# mixed is our record without a readable value (no tool, no answer), or with the stock value (an off
# whose flush was not confirmed: known, and off). Only the supported firmware and settings library get
# the stick's verified tool, where the car's is gone. Leaves a new status reading for snap.
bt_known() {
    [ "$(state 'btfast    :')" = mixed ] || return 0
    ( check_firmware && setting_stock "$SETTING_LIB" && { setting_pinned "$BASE" || setting_store; } &&
        setting_wait 5 ) > "$OUT" 2>&1 || { log_block 'btfast: value not read' "$OUT"; return 1; }
    ST_KEEP=no; bk_s=$(state 'btfast    :'); ST_KEEP=yes
    [ "$bk_s" != mixed ] || [ "$(setting_ask get)" = stock ]
}

do_all() {   # $1 = reinstall (TOOLS) or empty (INSTALL)
    CT_RADIO_NOTE=; CT_REARM_PINS=; CT_OPTOUT=
    # at once on the press: the checks below take 10-20 s at boot (nothing changes before the plan)
    show_progress 'Checking the car before\ninstalling...'
    ! waa_hold || return 0   # these steps can restart the CMU (TouchTune's own restart too)
    DRH_REUSE=yes; DRH_FP=
    # the car may have changed while the screen was open (AA DR can stop itself at any time):
    # plan again from the car as it is now, and refuse what the new plan refuses; the start
    # snapshot below uses the same reading of the menu's status page
    ST_KEEP=no; plan "${1:-}"; ST_KEEP=yes
    if [ -n "$BLOCK" ]; then DRH_REUSE=no; cannot "$BLOCK"; return 0; fi
    # what the screen offered was done meanwhile: no step and no restart (adv14 D1)
    if [ "$TODO" = 0 ]; then
        DRH_REUSE=no
        log_line 'install: nothing left to do at the press'
        note "Nothing to install.\nEverything is up to date.\nNothing was changed.$CT_RADIO_NOTE"; return 0
    fi
    DONE_LIST=; STEP_N=0; CT_RAN=no; AT_RAN=no; RO_INSTALL=1
    CT_WROTE=no; BT_CHANGED=no
    # to_original below sets p1; this keeps what the car had when INSTALL was pressed. Mixed is
    # files in place and running: treated as on (review 2026-12-09 round 2 F3), so an AA TOUCH
    # add still turns CMU TUNE off first and a failure puts it back.
    case "$p1" in off) ct_was=off;; *) ct_was=on;; esac
    ct_off_choice=4
    if [ "$ct_was" = on ] || [ -d "$RADIO_SAVED" ] || [ -d "$RADIO" ]; then
        ct_off_choice=touch-phase1-off
    fi
    case "$CT_DO:$AT_DO:$ct_was" in add:*|update:*|*:add:on)   # the plans with a CMU TUNE step
        if ! bt_known; then
            DRH_REUSE=no; log_line 'install: the Bluetooth value is unknown; nothing started'
            note 'The Bluetooth setting could not be\nread, so nothing was changed.\nTry again in a minute.'; return 0
        fi;;
    esac
    snap > "$OUT.snap0"; OPT_START=$(opt_ins); ST_KEEP=no; log_block 'install: start' "$OUT.snap0"   # what every failure is compared with
    # REINSTALL of an AA DR that is not running normally: its logs first, before anything changes
    case "$DR_DO" in update|repair) dr_save_first || { DRH_REUSE=no; step_fail AA_DR logs_not_saved; return 0; };; esac
    DRH_REUSE=no; DRH_FP=   # the steps below change the car: every later reading is a new one
    STEPS=
    [ "$AT_DO" = add ] && STEPS="$STEPS AA_TOUCH"
    case "$CT_DO" in add|update) STEPS="$STEPS CMU_TUNE";; *) [ "$AT_DO" = add ] && [ "$ct_was" = on ] && STEPS="$STEPS CMU_TUNE";; esac
    STEPS="$STEPS AA_DR"
    [ "$AT_DO" = update ] && STEPS="$STEPS AA_TOUCH"   # libraries only: after AA DR, nothing to undo when an earlier step fails
    [ "$DT_DO" = add ] && STEPS="$STEPS DRIVE_TOUCH"
    STEP_M=$(echo $STEPS | wc -w)
    if [ "$AT_DO" = add ]; then
        step_begin AA_TOUCH
        # (plan added it only after aatouch.sh check passed; its install checks again under the lock)
        if [ "$ct_was" = on ]; then   # CMU TUNE refuses sm files another tool changed: off first
            # Keep this removal in the transaction even if ct_apply fails before its first write.
            CT_RAN=yes; CT_WROTE=yes; to_original noalign "$ct_off_choice" >/dev/null
            [ "$p1" = off ] || { step_fail AA_TOUCH 'CMU TUNE not off'; return 0; }   # p1: to_original's
        fi
        sh "$HERE/aatouch.sh" install > "$OUT" 2>&1; log_block 'aatouch install' "$OUT"
        if ! aa_ok 'AA touch on'; then step_fail AA_TOUCH failed; return 0; fi
        AT_RAN=yes; step_done AA_TOUCH
    fi
    case " $STEPS " in *' CMU_TUNE '*)
        step_begin CMU_TUNE
        CT_RAN=yes
        if ! ct_apply "${1:-}"; then step_fail CMU_TUNE failed; return 0; fi
        ! rollback_done || retire_rollbacks
        step_done CMU_TUNE;;
    esac
    step_begin AA_DR
    if ! dr_apply; then step_fail AA_DR "${REG_WHY:-failed}"; return 0; fi
    # wireless comes with INSTALL: AA DR's menu 1 turned it on; otherwise one TURN ON here
    if [ "${WA_DO:-}" = add ]; then
        case "$DR_DO" in
            add|update|repair) ;;
            *) waa_call ''
               case "$W_RES" in
                   armed|already) ;;
                   *) log_line "install: wireless not turned on ($W_RES ${W_OFF:-})"
                      if [ "$TODO" = 1 ]; then note "Couldn't turn on wireless Android\nAuto. WIRELESS AA on the first\nscreen says why."; return 0; fi;;
               esac;;
        esac
    fi
    step_done AA_DR
    if [ "$AT_DO" = update ]; then   # puts its own originals back when it fails
        step_begin AA_TOUCH
        sh "$HERE/aatouch.sh" update > "$OUT" 2>&1; log_block 'aatouch update' "$OUT"
        if ! aa_ok 'AA touch updated'; then step_fail AA_TOUCH failed; return 0; fi
        step_done AA_TOUCH
    fi
    # An AA DR update joins the old daemon, which may have published a request
    # on exit after Phase 1 cleared it. Clear that request before any restart.
    if ! (lock_mounts && radio_clear_want) > "$OUT" 2>&1; then
        log_block 'radio: clearing the request' "$OUT"
        step_fail CMU_TUNE 'Wi-Fi cleanup failed'; return 0
    fi
    # before TouchTune, which restarts the unit itself: an opt-out that did not work is not "Done"
    if [ -n "$CT_OPTOUT" ]; then step_fail CMU_TUNE "$CT_OPTOUT" keep; return 0; fi
    if [ "$DT_DO" = add ]; then
        step_begin DRIVE_TOUCH
        log_line 'drivetouch: TouchTune starts; when done it restarts the unit itself'; sync
        dt_rc=0; sh "$HERE/drivetouch.sh" install > "$OUT" 2>&1 || dt_rc=$?
        log_block "drivetouch install exit=$dt_rc" "$OUT"; note_ro
        case "$dt_rc" in
            0)  # TouchTune's SafeReboot was accepted: no second request, but watch that it happens
                RESTARTED=1; ro_deferred; install_done_screen
                log_line 'touchtune: it requested the restart; watcher armed'
                reboot_watch "$LOG"; return 0;;
            3)  # its SafeReboot reply was lost or refused: a shutdown may already be under way, so
                # give it time before asking again (a second request could cut it short)
                step_done DRIVE_TOUCH; install_done_screen
                sleep "${CMUTUNE_TT_SETTLE:-45}"; do_restart; return 0;;
            *)  step_fail DRIVE_TOUCH failed;;   # the screen shows what TouchTune left, checked again
        esac
        return 0
    fi
    install_done_screen
    do_restart
}

# REMOVE (TOOLS): CMU TUNE and AA DR back to original, then nothing of theirs left on the CMU;
# AA TOUCH and DRIVE TOUCH stay. Two halves, because files in use cannot be deleted for sure:
#   now          the original files come back, AA DR is uninstalled, a mark is left on the USB,
#                the CMU restarts
#   after that   (the stick still in: this script starts again) finish_remove saves both tools'
#                logs to the USB (nothing writes them any more) and deletes what both kept on the
#                CMU: logs, settings, backups, program copies. A part whose logs cannot be saved
#                keeps its files.
REMOVE_MARK=$USB/cmutune-remove-pending.txt   # holds the boot id of the boot that removed
boot_id() { cat "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null; }
# something of an uninstalled CMU TUNE or AA DR is still on the CMU
ct_left() { [ -e "$BASE" ] || [ -L "$BASE" ]; }
dr_left() { [ -e "$MX5" ] || [ -L "$MX5" ] || [ -e "$ROOT/data_persist/waa" ] || [ -L "$ROOT/data_persist/waa" ]; }
# trial 6 wrote a new, finished purge report in this boot (needed before the removal mark goes)
purge_finished() {
    [ "$(md5 "$USB/purge-result.txt")" != "$1" ] &&
        awk -v b="boot_id=$(boot_id)" 'NR == 2 && $0 == "status=finished" {s = 1} NR == 3 && $0 == b {i = 1}
            $0 == "result=finished" {r = 1} END {exit !(s && i && r)}' "$USB/purge-result.txt" 2>/dev/null
}
do_remove() {
    answer=0
    ask_two 'Remove CMU TUNE and AA DR?\nLogs go to the USB, then every file\nof theirs is deleted from the car.\nAA TOUCH and DRIVE TOUCH stay.\nKeep the USB in until restart.' CANCEL REMOVE stop || answer=$?
    [ "$answer" = 1 ] || return 0
    dr_removable=no
    if { mx5dr_installed || mx5dr_pending; } && mx5dr_present && ! { mx5dr_installed && usb_older; }; then dr_removable=yes; fi
    if [ "$(state 'phase1    :')" = off ] && [ "$(field "$(state 'profiler  :')")" = off ] && [ "$dr_removable" = no ]; then
        # nothing installed that this USB can remove; files an earlier removal left are deleted
        if ct_left || { dr_left && ! mx5dr_installed && ! mx5dr_pending; }; then finish_remove; return 0; fi
        note 'Nothing here can be removed from\nthis USB. Nothing was changed.'; return 0
    fi
    if [ "$dr_removable" = yes ] && mx5dr_installed; then
        dr_health
        if [ "$DRH" = unknown ]; then   # its records reach the USB before it is removed
            show_progress 'Saving AA DR logs first...'
            d=$(logs_dir) && mx5dr_checked_export "$d" ||
                { note 'AA DR logs could not be saved,\nso nothing was removed. AA DR may\nbe paused until a restart.'; return 0; }
        fi
    fi
    show_progress 'Removing CMU TUNE and AA DR...'
    # AA DR is uninstalled next: no registration for the files in between
    if [ "$dr_removable" = yes ]; then to_original noalign; else to_original; fi; rc=$?
    if [ "$rc" = 1 ]; then do_fix; return 0; fi
    # from here CMU TUNE is original: what it kept is deleted after the restart
    { boot_id > "$REMOVE_MARK" && sync; } 2>/dev/null || log_line 'remove: could not leave the mark; TOOLS, REMOVE after the restart deletes the rest'
    if [ "$dr_removable" = no ] && mx5dr_installed; then
        if mx5dr_present; then why="AA DR stays (car has $(car_version))."; else why='AA DR stays (not on this USB).'; fi
        msg="CMU TUNE was removed.\n$why"
        [ "$rc" != 2 ] || msg="$msg\n$(reg_msg)"
        note "$msg"; show_progress 'Restarting...'; do_restart; return 0
    fi
    if [ "$dr_removable" = yes ]; then
        run_trial 4 || :   # its menu 4 ends with exit 0 whatever happened: judged by what it left
        if mx5dr_installed || mx5dr_pending; then
            note "CMU TUNE was removed.\nAA DR could not be removed.\n\nLogs: cmutune-touch-log.txt"
            show_progress 'Restarting...'; do_restart; return 0
        fi
    fi
    if waa_evidence; then   # removed: the restart is a separate question
        answer=0
        ask_two 'CMU TUNE and AA DR were removed.\nRestart the CMU now to finish?' LATER RESTART || answer=$?
        [ "$answer" = 1 ] && do_restart
        return 0
    fi
    show_progress 'Removed. Restarting...'
    do_restart
}

# The second half of REMOVE, in a boot after it (also TOOLS, REMOVE again with nothing installed):
# everything CMU TUNE and AA DR kept on the CMU is deleted, each part's logs first saved to the
# USB (one logs-* folder, as SAVE LOGS; a part whose save fails keeps its files) and then deleted
# by its own tool: CMU TUNE menu 8, AA DR trial 6 (its purge.sh, which asks for a second 6). Both
# refuse while anything of theirs is installed, in use or still running, and then delete nothing.
# A part that is installed (it stayed, or was installed again since) keeps its files. No restart.
finish_remove() {
    show_progress 'Saving logs to the USB, then\ndeleting what is left on the car...'
    fr_ct=none; fr_dr=none; fr_dir=
    fr_usb=no   # a save failed at the USB (no folder, or menu 5 could not write): said as such
    if ct_left; then
        if [ "$(state 'phase1    :')" != off ] || [ "$(field "$(state 'profiler  :')")" != off ]; then fr_ct=installed
        else
            fr_ct=kept
            before=$(ls -d "$USB"/cmutune-logs/save-* 2>/dev/null)
            # its writers must have ended before the save (a record published during it would be
            # deleted unsaved); menu 5 also copies the rollback records of logs/seen
            if ours_running; then log_line 'remove: CMU TUNE of this boot still runs; its files stay until a restart'
            elif fr_dir=$(logs_dir) && run_menu 5 && grep -q 'Copied [0-9]* logs to USB' "$OUT" &&
                new=$(ls -d "$USB"/cmutune-logs/save-* 2>/dev/null | not_in "$before") &&
                [ -n "$new" ] && [ "$(echo "$new" | wc -l)" = 1 ] && mv "$new" "$fr_dir/cmu-tune" && sync; then
                run_menu 8 || :
                ct_left || fr_ct=gone
            else
                fr_ct=unsaved; log_line 'remove: CMU TUNE logs not saved to the USB; its files stay'
                # (menu 5 copied but the folder could not be moved: the USB too)
                if [ -z "$fr_dir" ] || grep -q -e 'cannot write' -e 'copy failed' -e '^Copied ' "$OUT" 2>/dev/null; then fr_usb=yes; fi
            fi
        fi
    fi
    if dr_left; then
        if mx5dr_installed || mx5dr_pending; then fr_dr=installed
        elif ! mx5dr_present; then fr_dr=kept; log_line 'remove: AA DR is not on this USB; its files stay'
        else
            fr_dr=kept
            # only the wireless sibling left: menu 3 cannot finish without the package; its stopped
            # export (export_logs.sh) verifies the wireless files on its own
            if ! there "$MX5" && there "$ROOT/data_persist/waa"; then fr_save=waa_sibling_export; else fr_save=mx5dr_checked_export; fi
            [ -n "$fr_dir" ] || fr_dir=$(logs_dir) || fr_usb=yes
            if [ -n "$fr_dir" ] && "$fr_save" "$fr_dir"; then
                pr_before=$(md5 "$USB/purge-result.txt")
                WAA_PURGE=no; [ ! -e "$ROOT/data_persist/waa" ] && [ ! -L "$ROOT/data_persist/waa" ] || WAA_PURGE=yes
                run_trial 6 6 || :
                # with the wireless sibling, gone only on trial 6's own finished report of this boot;
                # gone without that report is unconfirmed (the mark stays, trial 6 checks again)
                if ! dr_left && { [ "$WAA_PURGE" = no ] || purge_finished "$pr_before"; }; then fr_dr=gone
                elif ! dr_left; then fr_dr=unconfirmed; fi
            else fr_dr=unsaved; log_line 'remove: AA DR logs not saved to the USB; its files stay'; fi
        fi
    fi
    sync
    log_line "remove: finished cmu-tune=$fr_ct aa-dr=$fr_dr"
    fr_msg=
    for fr_p in "CMU TUNE|$fr_ct" "AA DR|$fr_dr"; do
        case "${fr_p#*|}" in
            gone) fr_msg="$fr_msg${fr_p%|*}: nothing left on the car.\n";;
            kept) fr_msg="$fr_msg${fr_p%|*}: files NOT deleted.\n";;
            unsaved) fr_msg="$fr_msg${fr_p%|*}: kept, logs not saved.\n";;
            installed) fr_msg="$fr_msg${fr_p%|*} is installed: files stay.\n";;
            unconfirmed) fr_msg="$fr_msg${fr_p%|*}: deleted; the final report\nis missing. Checked next time.\n";;
        esac
    done
    case "$fr_ct:$fr_dr" in
        none:none) note 'Nothing was left to delete.';;
        *unconfirmed*) note "${fr_msg}Log: cmutune-touch-log.txt"
            { printf '%s\npurge=unconfirmed\n' "$(head -n 1 "$REMOVE_MARK" 2>/dev/null)" > "$REMOVE_MARK.new" &&
              mv -f "$REMOVE_MARK.new" "$REMOVE_MARK" && sync; } 2>/dev/null || :
            FR_KEEP_MARK=yes; return 0;;
        # the USB could not be written: no restart helps that part (also with a part kept)
        *unsaved*) [ "$fr_usb" = no ] || { fr_usb_note; return 0; }
            case "$fr_ct:$fr_dr" in
                *kept*) FR_KEEP_MARK=yes; note "${fr_msg}Try TOOLS, REMOVE again after a\nrestart. Log: cmutune-touch-log.txt";;
                # a failed save on the car's side (the export or its stop): tried again
                *) if [ -f "$REMOVE_MARK" ]; then FR_KEEP_MARK=yes; note "${fr_msg}Saving the logs failed; it tries\nagain when this USB is in again.\nLog: cmutune-touch-log.txt"
                   else note "${fr_msg}Saving the logs failed. TOOLS,\nREMOVE again tries again.\nLog: cmutune-touch-log.txt"; fi;;
            esac
            return 0;;
        *kept*) note "${fr_msg}Try TOOLS, REMOVE again after a\nrestart. Log: cmutune-touch-log.txt"; return 0;;
        *) note "Removal finished.\n$fr_msg";;
    esac
    rm -f "$REMOVE_MARK" 2>/dev/null   # nothing is left for a later boot to finish
}
# the USB could not be written (full): no restart is needed. With REMOVE's mark on this USB the next
# entry with it finishes by itself (the mark stays, Codex survey 2026-11-22 item 7)
fr_usb_note() {
    if [ -f "$REMOVE_MARK" ]; then FR_KEEP_MARK=yes; note "${fr_msg}It finishes when this USB is in\nagain and can be written.\nLog: cmutune-touch-log.txt"
    else note "${fr_msg}TOOLS, REMOVE again finishes it\nonce the USB can be written.\nLog: cmutune-touch-log.txt"; fi
}
# The mark REMOVE left is from an earlier boot: finish the removal. 1 = nothing to finish: no mark;
# still the boot that removed (its processes run until the restart); or both parts were installed
# again since (the mark is dropped, the usual screen follows).
finish_pending_remove() {
    [ -f "$REMOVE_MARK" ] || return 1
    if [ "$(head -n 1 "$REMOVE_MARK" 2>/dev/null)" = "$(boot_id)" ]; then
        log_line 'remove: not restarted yet; the rest is deleted after the restart'; return 1
    fi
    fp_rc=1; FR_KEEP_MARK=no
    if [ "$(sed -n 2p "$REMOVE_MARK" 2>/dev/null)" = purge=unconfirmed ] && ! dr_left; then
        # an earlier trial 6 deleted AA DR's files but lost its report: trial 6 confirms the absence
        show_progress 'Checking that nothing is left...'
        trial_rc=1; ! mx5dr_present || run_trial 6 6 || :
        if [ "$trial_rc" != 0 ] || ! grep -q 'Nothing to delete: the package' "$OUT"; then
            log_line 'remove: absence not confirmed; mark kept'
            note 'AA DR removal could not be\nconfirmed. It is checked again\nnext time.\nLog: cmutune-touch-log.txt'; return 0
        fi
        log_line 'remove: trial 6 confirms nothing of AA DR is left'
        head -n 1 "$REMOVE_MARK" > "$REMOVE_MARK.new" 2>/dev/null && mv -f "$REMOVE_MARK.new" "$REMOVE_MARK" 2>/dev/null
    fi
    if { ct_left && [ "$(state 'phase1    :')" = off ] && [ "$(field "$(state 'profiler  :')")" = off ]; } ||
       { dr_left && ! mx5dr_installed && ! mx5dr_pending; }; then
        finish_remove; fp_rc=0
    else log_line 'remove: nothing left to delete (installed again, or already gone); mark dropped'; fi
    # the wireless sibling still there, deleted without a final report, or logs that could not be
    # saved: the mark stays
    if there "$ROOT/data_persist/waa" || [ "$FR_KEEP_MARK" = yes ]; then log_line 'remove: not finished; mark kept'; return "$fp_rc"; fi
    rm -f "$REMOVE_MARK" 2>/dev/null; sync
    return "$fp_rc"
}

# An earlier install or removal stopped half way (or an automatic rollback could not finish).
do_fix() {
    [ "$RESTARTED" = 0 ] || return 0   # SAVE LOGS, RESTART on a failure screen already restarts
    if waa_hold; then   # no first screen here: the wireless screen next, then FIX only once clear
        waa_screens "$fw" || return 0
        ! waa_unclear || return 0
    fi
    answer=0
    ask_two 'The last install or removal did not\nfinish.\n\nFIX puts the original files back.' LATER FIX || answer=$?
    [ "$answer" = 1 ] || return 0
    show_progress 'Putting the original files back...'
    to_original always; rc=$?
    case "$rc" in
        1) note 'Fix did not finish.\n\nLogs: cmutune-touch-log.txt'; return 0;;
        2) note "Original files are back.\n\n$(reg_msg)";;
    esac
    show_progress 'Fixed. Restarting the CMU...'
    do_restart
}

# The automatic rollback finished (files original): tidy up behind the scenes, then say it once.
# 1 = the records stay on the car (not saved or not moved aside): the notice comes again at the next
# entry, and this one goes on to the usual screens (MORE, TOOLS) after it (adv14 D05).
after_rollback() {
    show_progress 'Saving logs to the USB...'
    reg=ok; mx5dr_align || reg=failed
    if ! run_menu 2 || [ "$(field "$(state 'profiler  :')")" != off ]; then
        log_line 'after rollback: profiler not turned off'
        do_fix
        return 0
    fi
    msg='CMU TUNE removed itself (screen did\nnot start twice); logs on the USB.'; ar_rc=0
    archive_rollbacks || { msg='CMU TUNE removed itself (screen did\nnot start twice); logs stay on car.'; ar_rc=1; }
    if [ "$reg" = ok ]; then note "$msg"; else note "$msg\n$(reg_msg)"; fi
    return "$ar_rc"
}

boot_logged() {   # this boot's profiler file is published
    b=$(cut -c1-8 "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null)
    ls "$BASE"/logs/boot-*-"$b".txt >/dev/null 2>&1
}
# The profiler has a record in RAM and has not yet published this boot's file.
boot_log_pending() { ls "$ROOT"/tmp/cmutune-profile.* >/dev/null 2>&1 && ! boot_logged; }
# $2 holds the start of $1 (the profiler may still add lines to its record) and is not empty
same_start() { ss_n=$(wc -c < "$2" 2>/dev/null) || return 1; ss_n=$((ss_n)); [ "$ss_n" -gt 0 ] && head -c "$ss_n" "$1" 2>/dev/null | cmp -s - "$2"; }
# This start's profiler record in the save folder $1 (adv14c E2): saved when its published file is
# there (menu 5's copy, or copied here when the profiler published it while menu 5 copied), partial
# when only a copy so far of the record still in RAM could be made (a restart now would lose the
# rest: adv14 D04), failed otherwise. Every copy is read back. A second look: the record can be
# published while it is copied.
this_record() {
    b=$(cut -c1-8 "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null)
    for tr_try in 1 2; do
        for tr_f in "$BASE"/logs/boot-*-"$b".txt; do
            [ -f "$tr_f" ] || continue
            tr_d=$1/${tr_f##*/}
            { [ -f "$tr_d" ] || cp "$tr_f" "$tr_d"; } 2>/dev/null && same_start "$tr_f" "$tr_d" && { echo saved; return 0; }
        done
        for tr_f in "$ROOT"/tmp/cmutune-profile.*; do
            [ -f "$tr_f" ] || continue
            tr_d=$1/partial-${tr_f##*/}.txt
            cp "$tr_f" "$tr_d" 2>/dev/null && same_start "$tr_f" "$tr_d" && { echo partial; return 0; }
        done
    done
    echo failed
}

# stdin lines that are not lines of $1 (what a save made: the names after minus those before)
not_in() { awk -v b="$1" 'BEGIN { n = split(b, a, "\n"); for (i = 1; i <= n; i++) seen[a[i]] = 1 } !($0 in seen)'; }

# AA DR's own export (trial 3) into $1/aa-dr; 0 only when this run left a finished archive with its
# .sha256 (its menu 3 ends with exit 0 whatever happened, so the archive is the proof).
# Its separate outcomes (each its line's value when the line is there exactly once, else empty):
# DR_FIN (finish_exit: 0 = the capture stopped, AA DR paused until a restart), DR_EXP (export_exit),
# DR_PRUNE (prune_exit: 0 = the exported journals left the CMU; otherwise they stay there).
dr_field() { awk -v k="$1=" 'index($0, k) == 1 {n++; v = substr($0, length(k) + 1)} END {if (n == 1) print v}' "$OUT"; }
mx5dr_export() {
    before=$(ls "$USB"/mx5dr-logs-* 2>/dev/null)
    # Stock ash does not export assignments prefixed to a function call.
    export MX5DR_WAA_SNAPSHOT="${2:-}"
    run_trial 3 || :
    unset MX5DR_WAA_SNAPSHOT
    DR_FIN=$(dr_field finish_exit); DR_EXP=$(dr_field export_exit); DR_PRUNE=$(dr_field prune_exit)
    log_line "save: aa-dr finish=${DR_FIN:-none} export=${DR_EXP:-none} prune=${DR_PRUNE:-none}"
    # a wireless save is complete only when trial 3 reports all three (stop joined, exported, verified)
    if [ "${WAA_EV:-no}" = yes ]; then
        WAA_SAVE=incomplete
        ! waa_save_verdict "$OUT" || WAA_SAVE=complete
    fi
    new=$(ls "$USB"/mx5dr-logs-*.tar* 2>/dev/null | grep -v -e '\.sha256$' -e '\.partial' | not_in "$before")
    [ -n "$new" ] && [ "$(echo "$new" | wc -l)" = 1 ] && [ -f "$new.sha256" ] &&
        mkdir -p "$1/aa-dr" && mv "$new" "$new.sha256" "$1/aa-dr/"
}
# Before rearming or deleting the source, require the exporter to confirm the saved archive.
mx5dr_checked_export() { mx5dr_export "$@" && [ "$DR_EXP" = 0 ]; }
# A new logs-b<boot number>-<boot id> folder on the USB; prints its path. The CMU clock starts at
# 1970 on every boot, so a date names minutes since the boot and repeats from day to day; the
# kernel's boot id is random per boot (the CMU TUNE boot records carry the same two values).
logs_dir() {
    n=$(cat "$BASE/bootcount" 2>/dev/null); case "$n" in ''|*[!0-9]*) n=0;; esac
    b=$(cut -c1-8 "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null)
    case "$b" in ''|*[!0-9a-f]*) b=$(od -An -N4 -tx1 /dev/urandom 2>/dev/null | tr -d ' \n');; esac
    stamp=$(printf 'b%04d-%s' "$n" "${b:-0}"); d=$USB/logs-$stamp
    i=0; while [ -e "$d" ]; do i=$((i + 1)); d=$USB/logs-$stamp-$i; done
    mkdir -p "$d" && echo "$d"
}

# How long AA DR's export takes, from what it keeps on the CMU now (its logs and the wireless
# folder): about 9 s per MB (SAVE LOGS of 2026-11-24: 113 s for 12.2 MB). Prints the screen words.
save_eta() {
    se_kb=$(du -sk "$MX5/logs" "$WAA_DIR" 2>/dev/null | awk '{s += $1} END {print s + 0}')
    se_s=$((se_kb * 9 / 1024))
    if [ "$se_s" -lt 60 ]; then echo 'Under a minute.'; else echo "About $(((se_s + 59) / 60)) min."; fi
}
# The trial freezes its monitors with its own storage and recovery checks.
# Older trials reject the optional argument and still accept menu 3.
freeze_waa_save() {
    [ -f "$ROOT/tmp/waa-aac/inputs" ] || [ -f "$ROOT/tmp/waa-aac/video" ] || return 0
    mx5dr_present || return 0
    w_snapshot=$(mktemp -d "$ROOT/tmp/mx5dr-waa-save.XXXXXX" 2>/dev/null) || return 0
    sh "$USB/trial" --freeze-waa "$w_snapshot" </dev/null >/dev/null 2>&1 || :
}
# SAVE LOGS: CMU TUNE (menu 5) and AA DR (trial 3) into one folder logs-<date>/ on the USB.
# AA DR's export stops it for this drive (its own rule), so a RESTART is offered after.
do_save_all() {
    WAA_EV=no; WAA_SAVE=; w_snapshot=
    if waa_evidence; then   # it also stops wireless AA: say so first
        WAA_EV=yes; answer=0
        ask_two 'SAVE LOGS stops wireless Android\nAuto until the next start. AA DR\npauses until a restart.' CANCEL 'SAVE LOGS' save || :
        [ "$answer" = 1 ] || return 0
    else
        freeze_waa_save
    fi
    # Request a snapshot and start copying. After menu 5, this_record picks up
    # the published file or saves the verified partial record still in RAM.
    if boot_log_pending; then
        printf '' > "$ROOT/tmp/cmutune-snap-now" 2>/dev/null   # (": >" failing would end this shell)
    fi
    # a record of this start is expected when its profiler runs or has published it
    rec_exp=no; { ls "$ROOT"/tmp/cmutune-profile.* || boot_logged; } >/dev/null 2>&1 && rec_exp=yes
    # an incomplete wireless save goes back to the first screen (WAA_HELD), where SAVE LOGS is one
    # press away again: the stick stays in
    if ! dir=$(logs_dir); then
        [ -z "$w_snapshot" ] || rm -rf "$w_snapshot" 2>/dev/null || :
        note 'Saving logs did not finish:\nthe USB is not writable.'
        [ "$WAA_EV" = no ] || WAA_HELD=yes
        return 0
    fi
    ct=failed; dr=skipped; dr_ran=0
    # the window names the step under way and an honest time, renewed as the steps finish
    dr_todo=no; ! { mx5dr_installed && mx5dr_present; } || dr_todo=yes
    if [ "$dr_todo" = yes ]; then eta=$(save_eta); dw=waiting; else eta='Under a minute.'; dw=skipped; fi
    show_progress "Saving logs. $eta\nKeep the USB in.\n\nCMU TUNE  saving\nAA DR     $dw"
    before=$(ls -d "$USB"/cmutune-logs/save-* 2>/dev/null)
    if run_menu 5 && grep -q 'Copied [0-9]* logs to USB' "$OUT"; then
        # the one folder this save made (menu 5 takes the first free number, not the highest)
        new=$(ls -d "$USB"/cmutune-logs/save-* 2>/dev/null | not_in "$before")
        if [ -n "$new" ] && [ "$(echo "$new" | wc -l)" = 1 ] && mv "$new" "$dir/cmu-tune"; then ct=saved; fi
    fi
    # saved only with this start's record on the USB (partial: a copy so far of it)
    if [ "$ct" = saved ] && [ "$rec_exp" = yes ]; then
        ct=$(this_record "$dir/cmu-tune")
        case "$ct" in
            partial) log_line "save: this boot's profiler record is not published yet; a partial copy saved";;
            failed) log_line "save: this boot's profiler record is not on the USB";;
        esac
    fi
    if mx5dr_installed && mx5dr_present; then
        eta=$(save_eta)
        show_progress "Saving logs. $eta\nKeep the USB in.\n\nCMU TUNE  $ct\nAA DR     saving"
        # saved: its archive is here and its export said it finished; unchecked: an archive came,
        # but the export did not say it finished
        dr_ran=1; dr=failed; DR_FIN=
        # "-" records a completed touch attempt with no snapshot. Menu 3
        # must not resample later in the same SAVE.
        if mx5dr_export "$dir" "${w_snapshot:--}"; then if [ "$DR_EXP" = 0 ]; then dr=saved; else dr=unchecked; fi; fi
    fi
    [ -z "$w_snapshot" ] || rm -rf "$w_snapshot" 2>/dev/null || :
    sync
    log_line "save: $dir cmu-tune=$ct aa-dr=$dr"
    case "$ct:$dr" in
        failed:*|*:failed|*:unchecked) msg="Incomplete: $(basename "$dir")";;
        *) msg="Saved to $(basename "$dir")";;
    esac
    msg="$msg\nCMU TUNE  $ct\nAA DR     $dr"
    if [ "$WAA_EV" = yes ]; then
        log_line "save: wireless=${WAA_SAVE:-incomplete}"
        # a skipped or failed AA DR save never verified the wireless stop: no restart offer
        if [ "$dr_ran" != 1 ] || [ "$dr" != saved ] || [ "$WAA_SAVE" != complete ]; then
            note "$msg\nWireless logs not complete: stay\nparked and press SAVE LOGS again."; WAA_HELD=yes; return 0
        fi
        answer=0
        ask_two "$msg\nWireless logs saved.\nAA DR paused until a restart." LATER RESTART || answer=$?
        [ "$answer" = 1 ] && do_restart
    elif [ "$dr_ran" = 1 ]; then
        # paused only when its capture stopped (finish_exit=0); otherwise not said as done
        answer=0
        if [ "$DR_FIN" = 0 ]; then w_text='AA DR paused until a restart (one\nthat had stopped needs REINSTALL).'
        else w_text='AA DR pause not confirmed. Restart\nnow to be sure.'; fi
        ask_two "$msg\n$w_text" LATER RESTART || answer=$?
        [ "$answer" = 1 ] && do_restart
    else note "$msg"; fi
}

# MORE: CLOSE (leave, nothing changed), SAVE LOGS (from any state), TOOLS (below).
do_more() {
    more_rounds=0
    while [ "$more_rounds" -lt 40 ]; do   # BACK from TOOLS returns here; bounded in case dialogs fail
        more_rounds=$((more_rounds + 1))
        ask_three 'More' CLOSE 'SAVE LOGS' TOOLS || :
        case "$answer" in
            1) do_save_all;;
            2) do_tools || continue;;
        esac
        return 0
    done
    return 0
}

do_tools() {   # return 1 = BACK to More
    ask_three 'Tools\n\nREINSTALL installs CMU TUNE and\nAA DR again (never older than the\ncar), and adds what is missing.' BACK REINSTALL REMOVE || :
    case "$answer" in
        0) return 1;;
        1) # the car as it is at this press (the first screen's reading can be older: adv14 D1).
           # A mixed phase 1 that the first screen updates (mixed_updatable) is reinstalled too: a
           # car with this stick's number under a wrap-less manifest (the test build v1.6.15 of
           # 2026-12-09) reads "up to date" and has no other way to this stick's files.
           p1=$(state 'phase1    :')
           [ "$p1" = on ] || [ "$p1" = off ] || { [ "$p1" = mixed ] && mixed_updatable; } || return 0
           answer=0
           ask_two 'Reinstall CMU TUNE and AA DR?\nAA DR options go back to defaults.\nThe unit restarts once.\nWireless AA may be unavailable\nfor up to two starts.' CANCEL REINSTALL stop || answer=$?
           [ "$answer" = 1 ] || return 0
           plan reinstall
           if [ -n "$BLOCK" ]; then cannot "$BLOCK"; return 0; fi
           if [ "$TODO" = 0 ]; then note 'Nothing on this USB can be\nreinstalled (the car has the same\nor newer versions). Nothing was\nchanged.'; return 0; fi
           do_all reinstall;;
        2) do_remove;;
    esac
    return 0
}

# An optional item is not original, in the last reading of state (both callers have just made one:
# a reading per item asked a silent settings service again each time)
optional_left_screen() {
    # opt_state counts the radio directory itself as mixed. At first install
    # a lone initialization marker with stock scripts needs no repair.
    init_only=no
    if [ "${2:-}" = first ] && [ ! -L "$RADIO" ] &&
        [ -f "$RADIO/initializing" ] && [ ! -L "$RADIO/initializing" ] &&
        [ "$(ls -A "$RADIO")" = initializing ] && [ "$(item_state radio)" = off ]; then
        init_only=yes
    fi
    awk -v keep=" ${1:-} " -v init="$init_only" '
        $1 == "radio" && $3 == "mixed" && init == "yes" {next}
        /^(menus|cache|meters|xmvoice|noradio|cpidle|camwarn|logquiet|usbquiet|uiprobe|aafade|radio|btfast) *:/ && $3 ~ /^(on|mixed)$/ {
            if ($3 != "on" || !index(keep, " " $1 "=on ")) f = 1
        }
        END {exit !f}' "$OUT.st"
}

# CMUTUNE-RESTORE (an empty file at the USB root): back to the original files with no dialog,
# for a screen that keeps restarting. The trigger is renamed first, so a stick left in does not
# repeat it. The work is FIX's (to_original always): every step is atomic and recognised again
# on the next run, so a power cut part way is finished by running it once more. Restarts only
# when something changed and everything is back (as FIX).
restore_snapshot() {   # what the menu reports for every item, and the two pinned sm files
    run_menu > /dev/null 2>&1
    awk '/^(profiler|phase1|console|menus|cache|meters|xmvoice|noradio|cpidle|camwarn|logquiet|usbquiet|uiprobe|aafade|radio|btfast) *:/ {sub(/ *\(.*$/, ""); printf "%s;", $0}' "$OUT"
    sm_sum
}
no_dialog_restore() {
    NO_DIALOG=1
    radio_owner_stop
    if mv -f "$USB/CMUTUNE-RESTORE" "$USB/CMUTUNE-RESTORE.done" 2>/dev/null; then sync
    else log_line 'restore: could not rename CMUTUNE-RESTORE (it will run again next time)'; fi
    log_line 'restore: CMUTUNE-RESTORE found; putting the original files back, no dialog'
    rs_before=$(restore_snapshot)
    to_original always; rs_rc=$?
    rs_after=$(restore_snapshot)
    log_line "restore: result=$rs_rc"
    if [ "$rs_before" = "$rs_after" ]; then
        log_line 'restore: nothing changed; no restart'
    elif [ "$rs_rc" = 1 ]; then
        log_line 'restore: not every file is original yet; no restart (run it again, or FIX)'
    else
        do_restart
    fi
}

# ---------------------------------------------------------------- wireless AA trial (unit 3b)
# Parked controls for the wireless AA setting. The screen
# exists only when this stick carries the wireless payload and the car has it prepared, or the car
# holds wireless residue (a request, this boot's trial, a held daemon lock). Otherwise nothing here
# shows or logs anything. Opening and REFRESH only read; each accepted press runs the AA DR
# wrapper waa_arm.sh once; nothing arms, restarts, removes or clears a fence by itself.
# Every tool used here is a BusyBox 1.19.2 applet of the CMU (tests/touch_wireless_stock.sh).
WAA_DIR=$ROOT/data_persist/waa
WG=$MX5/guard
WAA_XML=/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml
WAA_DAEMON=/data_persist/mx5-aa-dr/waa/waa-daemon
WAA_CTX=no      # this session showed a wireless screen: REMOVE and SAVE LOGS keep the car parked
WAA_LATCH=no    # a request whose outcome is still unresolved: unsure, with TURN OFF until it is off
W_ROW_LAST=     # the last daemon row logged: a reading logs only the rows after it
waa_on_stick() { [ -d "$USB/waa" ] && [ -f "$USB/waa_arm.sh" ]; }
there() { [ -e "$1" ] || [ -L "$1" ]; }
# wireless is on (the owner's setting, guard/waa-on; waa-arm of an older guard) or this
# session's result is unresolved
waa_setting() { there "$WG/waa-on" || there "$WG/waa-arm"; }
waa_on_next() { waa_setting || [ "$WAA_LATCH" = yes ]; }
# the daemon's lifetime lock is held (probed on a read-only fd; the file is never created)
waa_lock_held() { [ -f "$WAA_DIR/lock" ] && ! ( exec 7< "$WAA_DIR/lock" && flock -n 7 ) 2>/dev/null; }
# a guard receipt of this boot (the boot id is looked up only when a receipt exists)
waa_this_receipt() { there "$WG/waa-last" && b=$(boot_id) && [ -n "$b" ] && [ "$(sed -n 2p "$WG/waa-last" 2>/dev/null)" = "boot_id=$b" ]; }
waa_present() {
    if waa_on_stick && there "$WG/waa-prepare"; then return 0; fi
    waa_setting || [ -d "$ROOT/tmp/mx5dr-waa-once" ] || waa_lock_held || waa_this_receipt
}
# SAVE LOGS also stops wireless (for the rest of this start): a private state directory, the
# setting, this boot's attempt or receipt
waa_evidence() { [ "$WAA_CTX" = yes ] || there "$WAA_DIR" || waa_setting || [ -d "$ROOT/tmp/mx5dr-waa-once" ] || waa_this_receipt; }
waa_field() { printf '%s\n' "$W_STATUS" | awk -F= -v k="$1" '$1 == k {v = substr($0, length(k) + 2); n++} END {if (n == 1) print v}'; }
# a live process whose executable is the installed daemon (never by comm). The kernel's link
# names the resolved file: on the CMU /data_persist -> /mnt/data_persist and /mnt -> /tmp/mnt, so
# it reads /tmp/mnt/data_persist/...; a replaced file reads "... (deleted)" and never matches.
# $1 = the pid of the daemon's record, looked at first (each other process costs one readlink).
waa_daemon_alive() {
    w_exe=$(readlink -f "$ROOT$WAA_DAEMON" 2>/dev/null) || w_exe=$ROOT$WAA_DAEMON
    w_exe=${w_exe#"$ROOT"}
    case "${1:-}" in ''|*[!0-9]*) ;; *) [ "$(readlink "$ROOT/proc/$1/exe" 2>/dev/null)" != "$w_exe" ] || return 0;; esac
    for p in "$ROOT"/proc/[0-9]*; do [ "$(readlink "$p/exe" 2>/dev/null)" != "$w_exe" ] || return 0; done
    return 1
}
# while the answer to a TURN ON / TURN OFF of this session is unclear, or the car's reading is
# (looked at again here, at the press), steps that can restart the CMU (INSTALL, REINSTALL, FIX) wait
# until it is clear. An unusable guard alone (AA DR broken, nothing wireless running in this
# start) does not hold: REINSTALL is its repair. With wireless simply on they go ahead: the
# update stops wireless for the rest of the start, its own start is normal and wireless comes
# back after it (owner decision 2026-11-21). 0 = held back (shown).
waa_unclear() {
    [ "$WAA_LATCH" != yes ] || return 0
    waa_present || return 1
    waa_read "${fw:-ok}"
    [ "$WS" = unknown ] && { [ "$WR" != guard_status ] || [ "$W_LIVE" = yes ]; }
}
waa_hold() {
    waa_unclear || return 1
    log_line 'wireless: unsure whether it is on; a step that can restart was refused'
    note 'Can'"'"'t tell if wireless Android\nAuto is on. Turn it off first:\nWIRELESS AA, then TURN OFF.'
    WAA_HELD=yes
    return 0
}
# the save verdict of trial 3 ($1): exactly one line of each, with exactly this value (stock grep has no -x)
waa_save_verdict() {
    awk '$0 ~ /^finish_exit=/ {f++; fv = $0} $0 ~ /^export_exit=/ {e++; ev = $0} $0 ~ /^wireless_export=/ {w++; wv = $0}
        END {exit !(f == 1 && fv == "finish_exit=0" && e == 1 && ev == "export_exit=0" && w == 1 && wv == "wireless_export=verified")}' "$1"
}
# only the wireless sibling left after REMOVE: AA DR's stopped export (it stops the daemon,
# withdraws a request and verifies the wireless files) into $1/aa-dr; 0 = verified archive + sidecar
waa_sibling_export() {
    before=$(ls "$USB"/mx5dr-logs-* 2>/dev/null); x_rc=0
    sh "$USB/export_logs.sh" "$USB" > "$OUT" 2>&1 || x_rc=$?
    log_block "mx5dr export_logs.sh (wireless files only) exit=$x_rc" "$OUT"; note_ro
    [ "$x_rc" = 0 ] && grep -q '^wireless_export=verified$' "$OUT" || return 1
    new=$(ls "$USB"/mx5dr-logs-*.tar* 2>/dev/null | grep -v -e '\.sha256$' -e '\.partial' | not_in "$before")
    [ -n "$new" ] && [ "$(echo "$new" | wc -l)" = 1 ] && [ -f "$new.sha256" ] &&
        mkdir -p "$1/aa-dr" && mv "$new" "$new.sha256" "$1/aa-dr/"
}
# the daemon's exit snapshot of this boot (written when it ends)
waa_exit_snapshot() {
    awk -v b="waa-snapshot-v1 boot=$W_B1" 'NR == 1 && $0 == b {h = 1} $0 == "event=exit" {e = 1} {l = $0}
        END {exit !(h && e && l == "[end]")}' "$WAA_DIR/volatile.snap" 2>/dev/null
}

# One refusal record line: $1 = the log word (launch.log or refusal), $2 = the message. The
# launcher appends the bare message with no boot id (start_waa.sh log_refusal: launch.log
# rotated at 4 KiB and never cleared, the guard's waa-launch-refusal only when that write
# fails), so the message alone cannot say which boot refused. This boot's startup record
# decides, and each file's reason is matched against it on its own: a refusal whose reason is
# the record's own failed=launch_<reason> is this boot's; any other refusal beside a plain
# `launching` of this boot is an earlier boot's (car boots 110 and 111 showed boot 109's
# sm_argv refusal as their own, cmu-20261208-qr05) — with one case: a startup_record refusal
# is this boot's while the daemon left no state record of this boot (start_waa.sh leaves
# `boot=<this> launching` standing when the record's fsync fails and refuses before it execs
# the daemon; the state record the daemon's storage_open saves is the evidence: present, the
# daemon ran and no startup_record line can be this boot's. The committed receipt is not that
# evidence — the guard writes it at selection, before the launcher runs — and a daemon.log
# startup row can be rotated or lost while the daemon ran); a reason the record contradicts (a
# daemon-side failed=storage_open or failed=snapshot_start, or another launch reason) is an
# earlier boot's. With no record of this boot, this boot's declined receipt (start_waa.sh
# current_receipt exits before it writes anything) proves the line an earlier boot's; without
# that, which boot wrote it cannot be told. An earlier boot's line is not logged at all once this
# boot launched its daemon (the record says `launching`, with or without a daemon-side failed=):
# the status line then describes this start, and the same line came back at every reading for
# two weeks (boot 109's sm_argv, cmu-20261208-qr05 to cmu-20261219-_OXH). The file stays as it is
# for SAVE LOGS (aa-dr/packaging/waa_export.sh); there decision-startup.txt names only the latest
# attempt's boot, so a `launching` record there says the line is not that boot's, not whose it is.
waa_refusal_line() {
    case "$2" in
        "wireless configuration selected but the daemon was not started: "*)
            w_why=${2##*: }
            if [ "${W_START:-none}" = "failed=launch_$w_why" ] ||
               { [ "${W_START:-none}" = launching ] && [ "$w_why" = startup_record ] &&
                 [ -z "${W_DREC:-}" ]; }; then
                :   # this boot's own refusal: shown as before
            elif [ "${W_START:-none}" = none ]; then
                if [ "$(sed -n 2p "$WG/waa-last" 2>/dev/null)" = "boot_id=$W_B1" ] &&
                   [ "$(sed -n 4p "$WG/waa-last" 2>/dev/null)" = "committed=no" ]; then
                    log_line "wireless: $1 (an earlier boot) $2"; return
                fi
                log_line "wireless: $1 (boot unknown) $2"; return
            else
                case "$W_START" in failed=launch_*) log_line "wireless: $1 (an earlier boot) $2";; esac
                return
            fi;;
    esac
    log_line "wireless: $1 $2"
}

# One reading of the car. Sets WS (unknown ready on this blocked unavailable), WT (this
# start), WN (the setting: on or normal), WR (the reason word); logs every field on one line. $1 = the
# firmware check's word (only ok allows a new request; withdrawal never depends on it).
waa_read() {
    W_FW=${1:-ok}
    W_B1=$(boot_id)
    W_PREP=absent
    if there "$WG/waa-prepare"; then
        W_PREP=$(awk 'NR == 1 && $0 != "mx5dr-waa-prepare-v1" {bad = 1} NR == 2 && /^prepared=/ {p = substr($0, 10)}
            NR == 3 && /^reason=/ {r = substr($0, 8)} END {if (bad || NR != 3 || p == "" || r == "") print "invalid"; else print p ":" r}' \
            "$WG/waa-prepare" 2>/dev/null) || W_PREP=invalid
    fi
    W_STATUS=; W_G=unusable; g=$WG/mx5dr-guard
    if [ -f "$g" ] && [ ! -L "$g" ] && [ -x "$g" ] && W_STATUS=$(MX5DR_GUARD_ROOT=$ROOT "$g" status 2>/dev/null) &&
       [ "$(waa_field status_schema)" = 1 ]; then W_G=ok; fi
    W_VERIFY=$(waa_field verify); W_PERSIST=$(waa_field persist); W_ARM=$(waa_field waa_arm)
    # the owner turned it off (TURN OFF; kept over updates, aa-dr common.sh waa_owner_off_write)
    W_OWNER=no; ! there "$WG/waa-owner-off" || W_OWNER=off
    W_INPUTS=$(waa_field waa_inputs); W_STATE=$(waa_field waa_state); W_THIS=$(waa_field waa_this_boot)
    # a board that never starts wireless (it runs sm_WCP.conf, a wireless CarPlay unit: guard
    # waa_select "wcp"): this start's refusal, or the guard's last record of an earlier start (it
    # stays after TURN OFF; the board does not change), adv14c E3
    W_WCP=no
    if [ "$W_THIS" = no:wcp ] || [ "$(sed -n 5p "$WG/waa-last" 2>/dev/null)" = reason=wcp ]; then W_WCP=yes; fi
    # Only an older installed guard can report a cross-boot refusal.
    W_LATCH=
    if [ "$W_STATE" = waa_disabled ]; then
        W_LATCH=$(awk 'NR == 1 {print $1; exit}' "$WAA_DIR/disable-next-start" 2>/dev/null)
    fi
    W_PRODUCT=ok
    if [ ! -f "$MX5/installed.txt" ]; then W_PRODUCT=not_installed
    elif there "$MX5/pending"; then W_PRODUCT=transaction
    elif [ -d "$ROOT/data_persist/.mx5dr-install-lock" ]; then W_PRODUCT=transaction
    else
        # v1.6.13 reports bt_fail_guard and checks the old phone channel in
        # waa-on. Current guards omit that field, even after an upgrade.
        case "$(waa_field bt_fail_guard)" in
            present) W_PRODUCT=bt_fence;;
            absent)
                if there "$MX5/logs/bt-fail"; then W_PRODUCT=bt_fence
                elif ! there "$MX5/bt-off" && grep -Fq ' -configFilePath /data_persist/mx5-aa-dr/bt/BdsConfiguration.xml"' "$WG/normal.trial" 2>/dev/null; then
                    W_PRODUCT=imu
                fi;;
        esac
    fi
    W_LOCK=absent; if [ -f "$WAA_DIR/lock" ]; then if waa_lock_held; then W_LOCK=held; else W_LOCK=free; fi; fi
    # the daemon's record: "<boot> <failures> <stopped> <pid> ..."; stopped=1 when it stopped
    # offering for this boot (its failure limit). Anything but a plain 0/1 reads as not stopped.
    W_DREC=$(head -n 1 "$WAA_DIR/state" 2>/dev/null | awk 'NF >= 6 {print $1 " " $4 " " ($3 == "1" ? "stopped" : "offering")}')
    W_DBOOT=${W_DREC%% *}
    # an earlier boot's record says nothing of this start (car boot 109 logged one as this start's)
    [ "$W_DBOOT" = "$W_B1" ] || W_DREC=
    W_DSTOP=no; case "$W_DREC" in *' stopped') W_DSTOP=yes;; esac
    # the car's Wi-Fi for the phone: ap.sh marks it ready. The record also says how often the
    # daemon failed, the last reason word and how far its two Wi-Fi tries are (radio=0: the first
    # is still open). Anything that is not such a word prints as "?".
    W_AP=no; [ ! -f "$ROOT/var/run/waa-ap/ready" ] || W_AP=up
    W_DAP=$([ -z "$W_DREC" ] || head -n 1 "$WAA_DIR/state" 2>/dev/null | awk 'NF >= 8 {
        print "failures=" ($2 ~ /^[0-9]+$/ ? $2 : "?") " why=" ($6 ~ /^[a-z0-9-]+$/ ? substr($6, 1, 32) : "?") " radio=" ($8 ~ /^[0-2]$/ ? $8 : "?")}')
    W_RADIO=${W_DAP##*radio=}
    # field 7 of the record (signal_seen; logged only, round 9 D)
    W_DIAL=$([ -z "$W_DREC" ] || head -n 1 "$WAA_DIR/state" 2>/dev/null | awk 'NF >= 8 {print ($7 ~ /^[01]$/ ? $7 : "?")}')
    # the installed daemon alive: only asked where it counts (the lifetime lock held); "-" = not asked
    W_DAEMON=-
    if [ "$W_LOCK" = held ]; then
        w_pid=${W_DREC#* }; w_pid=${w_pid%% *}
        W_DAEMON=no; ! waa_daemon_alive "$w_pid" || W_DAEMON=yes
    fi
    # The story of this start's wireless for the stick, also when SAVE LOGS cannot run, and the
    # phone's state, in one pass over the daemon's two log segments (the older first; the active
    # one can start without a startup row after a rotation). Rows of THIS boot: after any startup
    # row of this boot (the stop helper's reconcile run writes a second one), without the
    # periodic ones, each class its own window, printed in file order: Wi-Fi rows (second word
    # ap...) the last 40, bca the last 8, startup the last 2, the other kept words the last 24;
    # each cut at 300. The daemon never writes a key, a PIN or an SSID in these rows. The phone
    # (stdout): no_dial (the phone never dialed in this start and the latest no-dial row says
    # Hands-free connected and no wired session, with no wired row after it) or waiting. Whether
    # a session runs NOW is not in these rows (a phone whose tries fail dials again at once, a
    # failed try's lapse row is written only every 30 s, a deferred try goes on without a new
    # dial row): that is the receiver's own state line below. no_bt: the same, but the latest
    # Hands-free state (bca service=1 rows, change-only, and the no-dial row's handsfree=) is not
    # connected (status other than 3): on the car 2026-11-22 the screen said "waiting" for minutes
    # while the phone was off Bluetooth (rows "bca service=1 status=6", "handsfree=6/0"); it dialed
    # once it was connected again (daemon rows of boot 1fd3515b, cmu-20261122-slhx).
    W_PHONE=waiting; : > "$OUT.rows"
    if [ "$W_DBOOT" = "$W_B1" ] && [ -n "$W_B1" ]; then
        W_PHONE=$(cat "$WAA_DIR/daemon.log.1" "$WAA_DIR/daemon.log" 2>/dev/null | W_ROW_LAST=$W_ROW_LAST awk -v me="boot=$W_B1" -v out="$OUT.rows" '
            function keep(c, w,   s) { q++; s = (cnt[c]++) % w; if ((c, s) in seq) delete txt[seq[c, s]]; seq[c, s] = q; txt[q] = $0 }
            $2 == "startup" {mine = ($3 == me); if (mine) seen = 1}
            !mine {next}
            $2 == "rfcomm" {ever = 1}
            $2 == "bca" && $3 == "service=1" {hf = ($4 ~ /^status=[0-9]+$/) ? substr($4, 8) : ""}
            $2 == "no_dial_archives" {nd = index($0, " wired=0") ? 1 : 0; hf = ""
                for (i = 3; i <= NF; i++) if ($i ~ /^handsfree=[0-9]+\//) hf = substr($i, 11, index($i, "/") - 11)}
            ($2 == "resources" && index($0, " transport=wired ")) || ($2 == "admission_wait" && index($0, "reason=wired-session")) {nd = 0}
            $2 ~ /^ap/ {keep("a", 40); next}
            $2 == "bca" {keep("b", 8); next}
            $2 == "startup" {keep("s", 2); next}
            $2 ~ /^(admission_wait|offers_|no_dial|finish|rfcomm|activation_|projection_activated|tcp_accepted|credential|memory_block|bds_config_missing|listen_|lapse|arm_pending|shim|exit|hmi_|wpp=|first_frame|redial_hold_timeout|bca_refused|bca_query_failed|bt_fail|state_write|incident_|recover|disable_marker|log_rotated)/ {keep("o", 24)}
            END {
                nr = 0; if (!seen) row[++nr] = "wireless: daemon.log no rows of this start"
                n = 0
                for (c = 0; c < 4; c++) { k = substr("abos", c + 1, 1); w = (k == "a") ? 40 : (k == "b") ? 8 : (k == "o") ? 24 : 2
                    m = cnt[k] < w ? cnt[k] : w
                    for (i = 0; i < m; i++) pick[n++] = seq[k, i] }
                for (i = 0; i < n; i++) for (j = i + 1; j < n; j++) if (pick[j] < pick[i]) { t = pick[i]; pick[i] = pick[j]; pick[j] = t }
                for (i = 0; i < n; i++) row[++nr] = "wireless: daemon.log " substr(txt[pick[i]], 1, 300)
                # only the rows after the last one logged by an earlier reading (all when it is gone)
                from = 1; for (i = 1; i <= nr; i++) if (row[i] == ENVIRON["W_ROW_LAST"]) from = i + 1
                for (i = from; i <= nr; i++) print row[i] > out
                if (nr) print row[nr] > (out ".last")
                print ((!ever && nd && hf == "3") ? "no_dial" : (!ever && nd && hf != "") ? "no_bt" : "waiting")
            }' 2>/dev/null) || W_PHONE=waiting
        case "$W_PHONE" in no_dial|no_bt|waiting) ;; *) W_PHONE=waiting;; esac
        # the receiver's own word now (its state file, one line): a cable or dongle session needs
        # no advice about the phone; a wireless session is "running" once the receiver is
        # connected (active) AND the car activated it (activated=1, what the daemon's own
        # projection_activated row and its activation timeout go by). A connection that is only
        # accepted or not yet activated can still fail within seconds: waiting, the menus stay open
        case " $(head -n 1 "$ROOT/tmp/waa/state" 2>/dev/null) " in
            *' wired_busy=1 '*) W_PHONE=waiting;;
            *' state=active '*' activated=1 '*) W_PHONE=dialed;;
        esac
    fi
    W_START=$(awk -v b="boot=$W_B1 " 'NR == 1 {mine = (index($0, b) == 1)} mine && /^failed=/ {f = $1}
        END {if (!mine) print "none"; else if (f != "") print f; else print "launching"}' "$WG/waa-startup" 2>/dev/null)
    W_ONCE=no; [ ! -d "$ROOT/tmp/mx5dr-waa-once" ] || W_ONCE=yes
    W_RECEIPT=no; ! waa_this_receipt || W_RECEIPT=yes
    W_EXIT=no; ! waa_exit_snapshot || W_EXIT=yes
    # positive evidence that wireless runs in this start: this start's committed receipt, or the
    # lifetime lock held while the installed daemon is alive (TURN OFF then stops it, joined)
    W_LIVE=no
    if { [ "$W_RECEIPT" = yes ] && [ "$(sed -n 4p "$WG/waa-last" 2>/dev/null)" = committed=yes ]; } ||
       { [ "$W_LOCK" = held ] && [ "$W_DAEMON" = yes ]; }; then W_LIVE=yes; fi
    W_UP=$(uptime_s)
    W_B2=$(boot_id)
    WS=unknown; WT=normal; WN=normal; WR=; W_GEN=current; W_NONE=no; W_BAD=no
    if [ "$WAA_LATCH" = yes ]; then WR=unresolved
    elif [ -z "$W_B1" ] || [ "$W_B1" != "$W_B2" ]; then WR=boot_changed
    elif [ "$W_G" != ok ]; then WR=guard_status
        # no guard file at all, AA DR not installed, nothing wireless left: nothing to be unsure
        # about (a clean car): INSTALL brings it, turned on
        if ! there "$g" && [ "$W_PRODUCT" = not_installed ] && ! waa_setting && [ "$W_LOCK" = absent ]; then W_NONE=yes; fi
    else
        # WN=on: the owner's setting (waa_on=yes). A guard without waa_on= is one of the one-start
        # versions (v1.6.0/v1.6.1): its pending grant is on for one start (W_GEN=old), and TURN ON
        # needs this version installed first (it could only grant one start).
        case "$(waa_field waa_on):$W_ARM" in
            yes:*) WN=on;; no:*) ;;
            invalid:*) WN=on; W_BAD=yes;;   # the setting is there but damaged (guard waa_on_read)
            :pending) WN=on; W_GEN=old;; :absent|:consumed) W_GEN=old;;
            *) WR=request_record;;
        esac
        case "$W_THIS" in
            yes:ok)
                if [ "$W_LOCK" = held ]; then
                    # running: the lifetime lock, the installed daemon alive, its record of this boot
                    if [ "$W_DAEMON" = yes ] && [ "$W_DBOOT" = "$W_B1" ]; then
                        WT=running
                        # no Wi-Fi yet: the first try is over at about 270 s at the latest
                        if [ "$W_AP" != up ]; then
                            if [ "$W_RADIO" = 0 ] && [ "$W_UP" -lt 300 ]; then WT=starting; else WT=no_wifi; fi
                        fi
                        # Wi-Fi up: what the phone did, from the daemon's rows (round 9 D). No dial
                        # while Hands-free is connected and no wired session: a phone bonded before
                        # the service existed keeps its old list (T10)
                        if [ "$WT" = running ]; then case "$W_PHONE" in no_dial|no_bt|waiting) WT=$W_PHONE;; esac; fi
                        case "$W_DSTOP:$W_STATE" in yes:*|no:waa_bt_fail|no:waa_disabled) WT=offers_stopped;; esac
                    else WR=lock_holder; fi
                elif [ "$W_EXIT" = yes ]; then WT=ended
                else
                    case "$W_START:$W_STATE" in
                        failed=storage*|failed=snapshot*) WT=failed:storage;;
                        # the launcher refused the daemon in this start (start_waa.sh)
                        failed=launch_*) WT=failed:launch;;
                        # it latched itself in this start
                        *:waa_bt_fail|*:waa_disabled) WT=offers_stopped;;
                        *:daemon_stop) WT=ended;;
                        *) if [ "$W_UP" -lt 150 ]; then WT=starting; else WT=unconfirmed; fi;;
                    esac
                fi;;
            no:*) WT=refused;;
            none) # this boot's launcher ran or a receipt of this boot exists, yet the guard says none
                  if [ "$W_ONCE" = yes ] || [ "$W_RECEIPT" = yes ]; then WR=attempt_mismatch; fi;;
            *) WR=this_boot;;
        esac
        [ "$W_LOCK" != held ] || [ "$W_THIS" = yes:ok ] || WR=lock_holder
        [ "$W_STATE" != daemon_lock_held ] || [ "$W_LOCK" = held ] || WR=${WR:-lock_changed}
        case "$W_STATE" in ok|daemon_stop|waa_bt_fail|waa_disabled|state_missing|daemon_lock_held) ;; *) WR=${WR:-state_unreadable};; esac
    fi
    if [ "$W_NONE" = yes ]; then WS=unavailable; WR=not_installed
    elif [ -n "$WR" ]; then WS=unknown
    else
        case "$WT" in normal|refused)
            # why this start is not wireless and what the next start will do: product-level
            # reasons first, then a latch of an earlier start (its text never promises what one
            # of them would refuse) and the phone motion option. With wireless on
            # the stick's parts do not matter (they are only needed to turn it on or off).
            # the board, then the setting as it is now (not an older start's refusal of it)
            if [ "$W_WCP" = yes ]; then WR=wcp
            elif [ "$W_BAD" = yes ]; then WR=on_invalid
            elif [ "$WN" != on ] && ! waa_on_stick; then WR=no_payload
            elif [ "$WN" != on ] && [ "$W_GEN" = old ]; then WR=needs_install
            elif [ "$W_FW" != ok ]; then WR=firmware
            elif [ "$W_PRODUCT" != ok ]; then WR=$W_PRODUCT
            else case "$W_PREP" in
                yes:ok) ;; no:no_space) WR=space;; *) WR=reinstall;; esac
            fi
            if [ -z "$WR" ]; then
                if [ "$W_VERIFY" != ok ] || [ "$W_PERSIST" != enabled ]; then WR=aadr
                elif [ "$W_INPUTS" != ok ]; then WR=files
                elif [ "$W_STATE" = waa_bt_fail ] || [ "$W_STATE" = waa_disabled ]; then WR=latch
                elif [ "$W_STATE" = state_missing ]; then WR=reinstall
                # this start was refused (guard waa_select) for a reason no restart changes: its
                # own words, never "it starts with the next start" (adv14 D06); the other refusal
                # words are one start's (turned on in it, a write that failed) or read above
                elif [ "$WN" = on ] && [ "$WT" = refused ]; then
                    case "${W_THIS#no:}" in imu_not_off) WR=bt_files;; esac
                fi
            fi
            if [ "$WN" = on ]; then WS=on
            elif [ "$WR" = latch ]; then WS=blocked
            elif [ -n "$WR" ]; then WS=unavailable
            else WS=ready; fi;;
        *) WS=this;;
        esac
    fi
    log_line "wireless: boot=$(echo "$W_B1" | cut -c1-8) fw=$W_FW prep=$W_PREP product=$W_PRODUCT guard=$W_G verify=$W_VERIFY persist=$W_PERSIST arm=$W_ARM prev=$(waa_field previous) inputs=$W_INPUTS state=$W_STATE this=$W_THIS lock=$W_LOCK daemon=${W_DREC:-none} ${W_DAP:-failures=none} ap=$W_AP dial=${W_DIAL:-none} alive=$W_DAEMON exit=$W_EXIT startup=${W_START:-none} once=$W_ONCE receipt=$W_RECEIPT up=$W_UP stick=$(waa_on_stick && echo wireless || echo base) owner=$W_OWNER -> $WS $WT $WN ${WR:-}"
    [ ! -s "$OUT.rows" ] || cat "$OUT.rows" >> "$LOG" 2>/dev/null
    [ ! -f "$OUT.rows.last" ] || { IFS= read -r W_ROW_LAST < "$OUT.rows.last"; } 2>/dev/null
    rm -f "$OUT.rows" "$OUT.rows.last"
    [ ! -f "$WAA_DIR/launch.log" ] || waa_refusal_line launch.log "$(tail -n 1 "$WAA_DIR/launch.log" 2>/dev/null | cut -c1-160)"
    [ ! -f "$WG/waa-launch-refusal" ] || waa_refusal_line refusal "$(head -n 1 "$WG/waa-launch-refusal" 2>/dev/null | cut -c1-160)"
    [ ! -f "$ROOT/tmp/waa/state" ] || log_line "wireless: receiver $(head -n 3 "$ROOT/tmp/waa/state" 2>/dev/null | tr '\n' ' ' | cut -c1-400)"
}
# One wireless dialog: two buttons ($2 $3) or three ($2 $3 $4). answer = 0, 1 (or 2 when a third
# button was rendered); anything else is 9 (no usable answer). The first-boot confirmation runs
# only after a usable answer. Every button keeps its place (LEFT back, MIDDLE REFRESH, RIGHT the
# action); the owner chose fixed places over alternating ones (installer/SCREENS_V4.md).
waa_ask() {
    ST_KEEP=no; dismiss; answer=0; shown=$(uptime_s)
    if [ -n "${4:-}" ]; then
        "$DIALOG" --3-button-dialog --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" \
            --button3-label="$4" >/dev/null 2>&1 || answer=$?
        case "$answer" in 0|1|2) ;; *) answer=9;; esac
    else
        "$DIALOG" --confirm --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" >/dev/null 2>&1 || answer=$?
        case "$answer" in 0|1) ;; *) answer=9;; esac
    fi
    answered=
    case "$answer:$3:${4:-}" in
        1:TURN\ OFF:*|2:*:TURN\ OFF|1:RESTART:*|2:*:RESTART) radio_owner_stop;;
    esac
    [ -n "$answered" ] || answered=$(uptime_s)
    screen_row "$1" "$2" "$3" "${4:-}"
    [ "$answer" = 9 ] && log_line "wireless: dialog gave no usable answer" || screen_ok
}
# One run of the wrapper; W_RES = armed already canceled needs_install off unknown. Accepted: exactly one
# result line, the last line, ending in a newline, no NUL byte, with an agreeing exit code.
waa_call() {
    w_rc=0
    if [ -n "$1" ]; then sh "$USB/waa_arm.sh" "$1" < /dev/null > "$OUT" 2>/dev/null || w_rc=$?
    else sh "$USB/waa_arm.sh" < /dev/null > "$OUT" 2>/dev/null || w_rc=$?; fi
    W_RES=unknown; W_OFF=
    w_last=$(tail -n 1 "$OUT")
    if [ "$(grep -c '^waa_arm_result=' "$OUT")" = 1 ] && [ -s "$OUT" ] && [ -z "$(tail -c 1 "$OUT")" ] &&
       tr -d '\000' < "$OUT" | cmp -s - "$OUT"; then
        case "${1:-arm}:$w_rc:${w_last#waa_arm_result=}" in
            arm:0:armed) W_RES=armed;;
            arm:0:already_pending) W_RES=already;;
            --cancel:0:canceled) W_RES=canceled;;
            arm:1:needs_install) W_RES=needs_install;;
            *:1:off\ reason=*) W_OFF=${w_last#waa_arm_result=off reason=}
                case "$W_OFF" in ''|*[!a-z0-9_:]*) W_OFF=;; *) W_RES=off;; esac;;
        esac
        case "$w_last" in waa_arm_result=*) ;; *) W_RES=unknown;; esac
    fi
    case "$W_RES" in canceled|off) WAA_LATCH=no;; unknown) WAA_LATCH=yes;; esac
    w_summary="wireless: waa_arm.sh ${1:-} exit=$w_rc result=$W_RES${W_OFF:+ reason=$W_OFF}"
    if [ "$W_RES" = unknown ]; then log_line "$w_summary"
    else log_block "$w_summary" "$OUT"; fi
    note_ro
}
# ---- the wireless screens (installer/SCREENS_V4.md, owner-approved): fixed button places on
# every screen: LEFT goes back (BACK, CANCEL, LATER; CLOSE on a note), MIDDLE is REFRESH on status
# screens, RIGHT is the one action (TURN ON, TURN OFF, RESTART). One vocabulary: on / off.
WAA_OFF_NOTE='Wireless Android Auto is off.\nEvery start is as before.'
WAA_UNSURE='Can'"'"'t tell if wireless Android\nAuto is on.'
WAA_NO_OFF='TURN OFF needs the wireless stick.'
WAA_NEEDS_INSTALL='Wireless Android Auto needs this\nversion installed first.\nPress INSTALL on the first screen.'
WAA_BY_INSTALL='Wireless Android Auto is off.\nINSTALL on the first screen\nturns it on.'
# the phone is not on the car's Bluetooth at all (Hands-free not connected, owner's car 2026-11-22)
WAA_NO_BT='Wireless Android Auto is on, but\nthe phone is not connected by\nBluetooth. Turn Bluetooth on, or\npair the phone with the car again.'
WAA_SELF_STOP='Wireless Android Auto stopped\nitself this time; it tries again\nat the next start. BACK, SAVE\nLOGS keeps the details.'
# why a latch keeps wireless paused (its file's first word; daemon's bt-fail: Bluetooth)
waa_latch_text() {
    case "$W_STATE:$W_LATCH" in
        waa_disabled:reason=reset-in-wireless-boot) printf '%s' 'An earlier version paused wireless\nAndroid Auto after a CMU restart.\nUse MORE, TOOLS, REINSTALL.';;
        waa_disabled:reason=pin-failed|waa_disabled:reason=credentials-unavailable)
            printf '%s' 'Wireless Android Auto is paused:\na setup check failed. BACK, SAVE\nLOGS keeps the details. To try\nagain: REMOVE, then INSTALL.';;
        waa_disabled:reason=bt-fail-write-failed|waa_bt_fail:*)
            printf '%s' 'Wireless Android Auto is paused:\nBluetooth problem. BACK, SAVE\nLOGS keeps the details. To try\nagain: REMOVE, then INSTALL.';;
        *) printf '%s' 'Wireless Android Auto is paused:\nit stopped itself. BACK, SAVE\nLOGS keeps the details.';;
    esac
}
# The reason words of a start that cannot be wireless, after "turned on: " or "can't start: ".
waa_reason_text() {
    case "$WS:$W_STATE:$WR" in
        # Old installed guards can still block on a reset they recorded.
        blocked:waa_disabled:*) case "$W_LATCH" in
                reason=reset-in-wireless-boot) printf '%s' 'an earlier version\npaused it. Use MORE, TOOLS,\nREINSTALL.';;
                reason=bt-fail-write-failed) printf '%s' 'Bluetooth problem last\ntime. BACK, SAVE LOGS keeps the\ndetails. To try again: REMOVE,\nthen INSTALL.';;
                reason=pin-failed|reason=credentials-unavailable) printf '%s' 'a setup check failed\nlast time. BACK, SAVE LOGS keeps\nthe details. To try again: REMOVE,\nthen INSTALL.';;
                *) printf '%s' 'it stopped itself last\ntime. BACK, SAVE LOGS keeps the\ndetails.';;
            esac;;
        blocked:waa_bt_fail:*|*:bt_fence) printf '%s' 'Bluetooth problem last\ntime. BACK, SAVE LOGS keeps the\ndetails. To try again: REMOVE,\nthen INSTALL.';;
        *:aadr) printf '%s' 'AA DR is not running.\nFix it with MORE, TOOLS, REINSTALL.';;
        *:space) printf '%s' 'not enough space on\nthe CMU.';;
        *:firmware) printf '%s' 'this CMU version is\nnot supported.';;
        *:transaction) printf '%s' 'an install did not\nfinish. Use MORE, TOOLS, REINSTALL.';;
        *:imu) printf '%s' 'the phone motion option\nis on.';;
        *:files) printf '%s' 'car files changed.\nUse MORE, TOOLS, REINSTALL.';;
        *:not_installed) printf '%s' 'AA DR is not installed.\nUse INSTALL first.';;
        *:no_payload) printf '%s' 'this USB stick has no\nwireless parts.';;
        # the CMU's board starts sm_WCP.conf (stock autostart, board type 2): every start
        *:wcp) printf '%s' 'this CMU model is not\nsupported (wireless CarPlay unit).';;
        *:on_invalid) printf '%s' 'its setting is damaged.\nPress TURN OFF, then TURN ON.';;
        # the phone motion parts did not pass their file check (guard bt_decide: not off)
        *:bt_files) printf '%s' 'a Bluetooth file check\nfailed. Use MORE, TOOLS, REINSTALL.';;
        *) printf '%s' 'it is not prepared.\nUse MORE, TOOLS, REINSTALL.';;
    esac
}
# The status screen for the last reading: W_TEXT and the buttons after BACK, W_MID and W_RIGHT
# (empty: none). Places (owner): LEFT back, MIDDLE REFRESH where a re-read can change what the
# screen says, RIGHT the one action. A state that only a restart makes take effect (on from the
# next start; off in a start that ran wireless) offers RESTART on the right in every state (owner
# rule 2026-11-22); "on from the next start" cannot change by a re-read, so its middle holds
# TURN OFF there. With wireless on, every start is wireless until TURN OFF or REMOVE (owner
# decision 2026-11-21); a stick without the wrapper offers no TURN ON / TURN OFF and says what
# turns it off instead.
waa_status_text() {
    W_MID=REFRESH; W_RIGHT=; w_rst=no
    if [ "$WS" = unknown ]; then
        if waa_on_stick; then W_TEXT="$WAA_UNSURE\nStay parked and press TURN OFF."; W_RIGHT='TURN OFF'
        else W_TEXT="$WAA_UNSURE\n$WAA_NO_OFF"; fi
        return 0
    fi
    case "$WS" in
        ready)
            W_TEXT='Wireless Android Auto is off.\nTurn it on to use it from the\nnext start on.'
            W_RIGHT='TURN ON'; return 0;;
        blocked|unavailable)
            W_TEXT="Wireless Android Auto can't be\nturned on: $(waa_reason_text)"
            [ "$WR" != needs_install ] || W_TEXT=$WAA_NEEDS_INSTALL
            # nothing installed yet: INSTALL brings it, turned on (owner 2026-11-22)
            [ "$WR" != not_installed ] || ! waa_on_stick || W_TEXT=$WAA_BY_INSTALL
            return 0;;
        this)
            if [ "$WN" != on ]; then
                # turned off in a start that ran wireless
                case "$WT" in
                    ended) W_TEXT="$WAA_OFF_NOTE";;
                    *) W_TEXT='Wireless Android Auto is off.\nIt stops at the next restart.';;
                esac
                W_TEXT="$W_TEXT\nTo turn it on again, restart first."
                W_RIGHT=RESTART; return 0
            fi
            case "$WT" in
                running) W_TEXT='Wireless Android Auto is on\nand running.';;
                waiting) W_TEXT='Wireless Android Auto is on and\nwaiting for the phone.';;
                no_dial) W_TEXT='Wireless Android Auto is on, but\nthe phone has not connected.\nOn the phone: Android Auto, forget\nthis car; Bluetooth off and on.\nIf still nothing: pair it again.';;
                no_bt) W_TEXT=$WAA_NO_BT;;
                starting) W_TEXT='Wireless Android Auto is on\nand starting. Press REFRESH\nto see the newest state.';;
                no_wifi)
                    case "$W_RADIO" in
                        1|2) W_TEXT='Wireless Android Auto is on.\nWi-Fi is retrying now.\nPress REFRESH to check again.';;
                        *) W_TEXT='Wireless Android Auto is on,\nbut its Wi-Fi is not ready.\nPress REFRESH to check again.\nBACK, SAVE LOGS keeps the details.';;
                    esac;;
                offers_stopped)
                    case "$W_STATE" in
                        waa_bt_fail|waa_disabled) W_TEXT=$(waa_latch_text);;
                        *) W_TEXT=$WAA_SELF_STOP;;
                    esac;;
                failed:storage) W_TEXT='Wireless Android Auto did not start\nthis time: a storage problem.\nBACK, SAVE LOGS keeps the details.';;
                failed:launch) W_TEXT='Wireless Android Auto did not start\nthis time; it tries again at the\nnext start. BACK, SAVE LOGS keeps\nthe details.';;
                unconfirmed) W_TEXT='Can'"'"'t tell if wireless Android\nAuto started.\nBACK, SAVE LOGS keeps the details.';;
                *)  # ended: only SAVE LOGS' stop marker says who stopped it; a latch comes first
                    case "$W_STATE" in
                        waa_bt_fail|waa_disabled) W_TEXT=$(waa_latch_text);;
                        daemon_stop) W_TEXT='Wireless Android Auto is paused\nuntil the next start: SAVE LOGS\nstopped it.';;
                        *) W_TEXT=$WAA_SELF_STOP;;
                    esac;;
            esac;;
        on)
            case "$WR" in
                '') W_TEXT='Wireless Android Auto is on.\nIt starts with the next start.'; w_rst=yes
                    [ "$W_GEN" != old ] || W_TEXT='Wireless Android Auto is on for\nthe next start only. For every\nstart, press INSTALL first.';;
                latch) W_TEXT=$(waa_latch_text);;
                *) W_TEXT="Wireless Android Auto is on, but it\ncan't start: $(waa_reason_text)";;
            esac;;
    esac
    # five lines at most: a long reason keeps its own way forward instead of the stick line
    if waa_on_stick; then
        if [ "$w_rst" = yes ]; then W_MID='TURN OFF'; W_RIGHT=RESTART; else W_RIGHT='TURN OFF'; fi
        return 0
    fi
    if [ "$(printf '%s' "$W_TEXT" | awk '{n += gsub(/\\n/, "")} END {print n + 1}')" -lt 5 ]; then W_TEXT="$W_TEXT\n$WAA_NO_OFF"; fi
    [ "$w_rst" = no ] || W_MID=RESTART   # BACK | RESTART
}
# with the setting on, this start is not wireless for a reason of its own (a latch, AA DR, the
# stick's parts) or wireless stopped in it
waa_paused() {
    case "$WS:$WR" in on:) return 1;; on:*) return 0;; esac
    [ "$WS" = this ] && case "$WT" in running|no_dial|no_bt|waiting|starting|no_wifi|unconfirmed) false;; *) true;; esac
}
# a restart makes the next start wireless: what the status screen offers RESTART for (on, nothing
# that keeps the next start from being wireless)
waa_restart_ok() { [ "$WS" = on ] && [ -z "$WR" ]; }
waa_withdraw() { show_progress 'Turning wireless Android Auto off...'; waa_call --cancel; }
# TURN OFF from a status screen, at once (owner 2026-11-22: no question; the button says what
# happens). In a start with positive evidence that wireless runs (W_LIVE: this start's committed
# receipt, or the installed daemon holding its lifetime lock; also when the rest of the reading
# is unclear) it stops now (the stick's stop helper, joined, as SAVE LOGS stops it) and a restart
# is offered for wired Android Auto. In any other start the status screen then simply reads off.
# 1 = the CMU restarts.
waa_turn_off() {
    if [ "$W_LIVE" = yes ]; then
        waa_withdraw
        case "$W_RES" in canceled|off) ;; *) log_line 'wireless: turning off is unclear'; return 0;; esac
        show_progress 'Stopping wireless Android Auto...'
        w_text='Wireless Android Auto is off.\nRestart now for wired Android\nAuto?'
        if sh "$USB/stop_waa.sh" < /dev/null > "$OUT" 2>&1; then log_block 'wireless: stop_waa.sh' "$OUT"
        else log_block 'wireless: stop_waa.sh failed' "$OUT"; w_text='Wireless Android Auto is off.\nIt stops at the next restart.\nRestart now?'; fi
        note_ro
        waa_ask "$w_text" LATER RESTART
        [ "$answer" = 1 ] || return 0
        do_restart; [ "$RESTARTED" = 0 ] || return 1; return 0
    fi
    waa_withdraw
    case "$W_RES" in canceled|off) ;; *) log_line 'wireless: turning off is unclear';; esac
}
# the checked withdrawal after an unclear TURN ON
waa_off_result() {
    case "$W_RES" in canceled|off) note "$WAA_OFF_NOTE";; *) log_line 'wireless: turning off is unclear';; esac
}
# TURN ON from a status screen, at once (owner 2026-11-22: no question). Its result always
# offers RESTART: the next start is the first wireless one. 1 = the CMU restarts.
waa_turn_on() {
    prev_arm=$W_ARM
    waa_read "$W_FW"
    if [ "$WS" != ready ] || [ "$W_ARM" != "$prev_arm" ]; then
        log_line "wireless: the car changed ($WS $W_ARM); nothing turned on"
        note 'The car changed meanwhile, so\nnothing was turned on.'; return 0
    fi
    show_progress 'Turning wireless Android Auto on...'
    waa_call ''
    case "$W_RES" in
        armed|already) ;;
        needs_install) note "$WAA_NEEDS_INSTALL"; return 0;;
        off)
            case "$W_OFF" in
                imu_on) r='the phone motion option is on';;
                waa_bt_fail|waa_disabled) r='a problem last time';;
                arm_unconfirmed) r='no clear answer';;
                *) r='a check did not pass';;
            esac
            note "Couldn't turn on wireless Android\nAuto: $r.\nIt stays off."; return 0;;
        *)  # a missing or garbled answer: one checked withdrawal while the screen still works
            log_line 'wireless: no clear answer to turning on; turning off once'
            waa_withdraw; waa_off_result; return 0;;
    esac
    # the outcome is known only after reading the car again
    waa_read "$W_FW"
    if [ "$WN" != on ]; then
        log_line "wireless: after turning on the car reads $WS $WN"
        note "$WAA_UNSURE\nNothing was restarted."; return 0
    fi
    # on, but the next start cannot be wireless: no restart offered; the status screen that
    # follows says why (adv14c E3)
    if ! waa_restart_ok; then log_line "wireless: on, but the car reads $WS ${WR:-}; no restart offered"; return 0; fi
    waa_ask 'Wireless Android Auto is on.\nIt starts with the next start.\nRestart now to use it?' LATER RESTART
    # TURN ON was confirmed above. Losing this screen at ACC off means LATER.
    [ "$answer" = 1 ] || return 0
    # checked again at the press: only a car that still reads "on" restarts
    waa_read "$W_FW"
    if waa_restart_ok; then do_restart; [ "$RESTARTED" = 0 ] || return 1; return 0; fi
    log_line "wireless: at RESTART the car reads $WS ${WR:-}; no restart"
    if [ "$WS" = unknown ]; then note "$WAA_UNSURE\nNothing was restarted."
    else note 'The car changed meanwhile, so\nnothing was restarted.'; fi
    return 0
}
# RESTART on a status screen: the car is read again at the press, and only a car that still
# shows the same screen restarts. 1 = the CMU restarts.
waa_restart() {
    w_shown=$W_TEXT
    waa_read "$W_FW"; waa_status_text
    # 1 only when the restart was issued (do_restart said why not otherwise: adv14 D06)
    if [ "$W_TEXT" = "$w_shown" ]; then do_restart; [ "$RESTARTED" = 0 ] || return 1; return 0; fi
    log_line "wireless: at RESTART the car reads $WS $WT $WN; no restart"
    note 'The car changed meanwhile, so\nnothing was restarted.'
    return 0
}
# The wireless status screens (2, 5-8), from the first screen's WIRELESS AA or, with wireless on
# for the next start or unsure, before a screen that would end the session. $1 = the firmware word.
# 0 = BACK; 1 = the CMU restarts.
waa_screens() {
    WAA_CTX=yes
    w_rounds=0; w_once=no
    # bounded in case a dialog keeps answering without a person; high enough that an owner who
    # presses REFRESH through a "starting" screen is not dropped without a word
    while [ "$w_rounds" -lt 40 ]; do
        w_rounds=$((w_rounds + 1))
        waa_read "$1"; waa_status_text
        waa_ask "$W_TEXT" BACK "$W_MID" "$W_RIGHT"
        case "$answer" in
            1) w_act=$W_MID;;
            2) w_act=$W_RIGHT;;
            9)  # an unusable screen while the outcome is unresolved: one more checked turn-off
                if [ "$WAA_LATCH" = yes ] && [ "$w_once" = no ] && waa_on_stick; then
                    w_once=yes; log_line 'wireless: the status screen failed while unresolved; turning off'
                    waa_withdraw; continue
                fi
                return 0;;
            *) return 0;;
        esac
        case "$w_act" in
            REFRESH) ;;
            'TURN OFF') waa_turn_off || return 1;;
            'TURN ON') waa_turn_on || return 1;;
            RESTART) waa_restart || return 1;;
            *) return 0;;
        esac
    done
    return 0
}
# Wireless on for the next start or unsure: the wireless screen comes before a screen that would
# end the session (cannot install, FIX, after a rollback, unsupported version). 1 = restarted.
waa_residue_first() {
    waa_present || [ "$WAA_LATCH" = yes ] || return 0
    waa_on_next || {
        waa_read "$1"; [ "$WS" = unknown ] || [ "$WN" = on ] || return 0; }
    waa_screens "$1"
}

main_menu() {
    # a window at once: the readings below take 10-20 s at boot; they only read
    show_progress 'Checking the car...\n\nNothing changes until you press a\nbutton.'
    # one reading of the car for everything up to the first screen (the first plan too)
    ST_KEEP=no; fw=$(state 'firmware  :'); ST_KEEP=yes
    p1=$(state 'phase1    :')
    # Screens below that end the session before the first screen: with wireless on for the next
    # start or unsure, the wireless screen comes first (FIX shows it after its hold note).
    if [ "$fw" != ok ]; then
        waa_residue_first "$fw" || return 0
        cannot 'This CMU version is not supported.'
        return 0
    fi
    prof=$(field "$(state 'profiler  :')")
    case "$p1:$prof" in
        on:*) ;;
        # An older REMOVE can clear both stages while leaving newer edits.
        off:off) if optional_left_screen '' first; then do_fix; return 0; fi;;
        off:*) if optional_left_screen || ! ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1; then do_fix; return 0; fi;;
        # a partly updated car under a newer stick takes the normal update path (review F1);
        # any other mixed state is an unfinished install or removal: FIX
        mixed:*) if mixed_updatable; then :; else do_fix; return 0; fi;;
        *) waa_residue_first "$fw" || return 0; cannot 'Another tool changed the files\nCMU TUNE needs.'; return 0;;
    esac
    if ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1; then
        if [ "$p1" = off ]; then
            waa_residue_first "$fw" || return 0
            after_rollback && return 0   # records stay on the car: the usual screens follow
        # installed again since a finished rollback (an install of an earlier version kept its
        # records): they only wait for SAVE LOGS
        elif rollback_done; then retire_rollbacks
        else do_fix; return 0; fi
    fi
    rounds=0
    # BACK from a wireless screen, a held step and BACK from MORE return here; bounded in case a
    # dialog keeps answering without a person, high enough never to close on the owner (it closed
    # itself at the fifth return: survey 2026-11-22), as waa_screens
    while [ "$rounds" -lt 40 ]; do
        rounds=$((rounds + 1))
        [ "$rounds" = 1 ] && plan   # once: it runs AA DR's guard checks; BACK shows the same plan
        if [ -n "$BLOCK" ]; then waa_residue_first "$fw" || return 0; cannot "$BLOCK"; return 0; fi
        head=$ROWS   # four lines, each ending in \n (five with the WIRELESS AA row, the last without)
        answer=0
        # WIRELESS AA in the middle with the wireless parts on the stick (the fifth row), or with
        # wireless prepared on the car or residue.
        # WAA_HELD=yes after a step: a hold note or an incomplete wireless save, back to this screen
        WAA_HELD=no
        if [ -n "$WA_DO" ] || waa_present || [ "$WAA_LATCH" = yes ]; then
            if [ -n "$WA_DO" ]; then
                # five rows (the fifth is WIRELESS AA), no info line; the buttons as before
                if [ "$rounds" -gt 1 ]; then waa_rows; head=$ROWS; fi   # BACK from a wireless screen: the row again
                if [ "$TODO" -gt 0 ]; then
                    ask_three "$head" MORE 'WIRELESS AA' INSTALL || :; act=do_all
                else
                    ask_three "$head" MORE 'WIRELESS AA' 'SAVE LOGS' || :; act=do_save_all
                fi
            else
                waa_read "$fw"
                if [ "$TODO" -gt 0 ]; then
                    ask_three "${head}INSTALL: marked items, one restart." MORE 'WIRELESS AA' INSTALL || :; act=do_all
                else
                    if [ "$WN" != on ]; then l5='Everything is up to date.'
                    elif waa_paused; then l5='Wireless AA is on but paused.'
                    elif [ "$W_GEN" = old ]; then l5='Wireless AA is on for one start.'
                    else l5='Wireless Android Auto is on.'; fi
                    ask_three "$head$l5" MORE 'WIRELESS AA' 'SAVE LOGS' || :; act=do_save_all
                fi
            fi
            case "$answer" in
                0) do_more || continue; [ "$WAA_HELD" = no ] || continue; return 0;;
                1) waa_screens "$fw" || return 0; continue;;
                2) "$act"; [ "$WAA_HELD" = no ] || continue; return 0;;
                *) return 0;;
            esac
        elif [ "$TODO" -gt 0 ]; then
            ask_two "${head}INSTALL: marked items, one restart." MORE INSTALL || :
            case "$answer" in 1) do_all; return 0;; 0) do_more || continue; [ "$WAA_HELD" = no ] || continue; return 0;; *) return 0;; esac
        else
            ask_two "${head}Everything is up to date." MORE 'SAVE LOGS' || :
            case "$answer" in 1) do_save_all;; 0) do_more || continue;; *) return 0;; esac
            [ "$WAA_HELD" = no ] || continue; return 0
        fi
    done
}

# Screen C: nothing can be installed; nothing changed.
cannot() {
    answer=0
    ask_two "Cannot install. Nothing changed.\n$1" MORE 'SAVE LOGS' || :
    case "$answer" in 1) do_save_all;; 0) do_more || :;; esac
}

log_line "touch: started $(date 2>/dev/null) uptime=$(uptime_s)"
# Record which launcher settings were supplied, without copying their values.
log_line "touch: env XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR+set} WAYLAND_DISPLAY=${WAYLAND_DISPLAY+set} HOME=${HOME+set} PATH=${PATH+set} cpus=$(awk '/^Cpus_allowed_list:/ {print $2}' /proc/$$/status 2>/dev/null)"
START_SUM=$(sm_sum)
ROOT_RW_AT_START=no; root_is_rw && ROOT_RW_AT_START=yes
if [ "$NO_DIALOG" = 1 ]; then no_dialog_restore
elif finish_pending_remove; then
    # a removal this USB could not finish keeps its mark and is tried again at every entry; the first
    # screen follows its note, so INSTALL is never out of reach (owner car 2026-12-13: every entry
    # repeated the failed finish and ended)
    [ ! -f "$REMOVE_MARK" ] || main_menu
else main_menu; fi
[ "$RESTARTED" = 1 ] || ensure_registered   # do_restart already ran it
ro_report
# never leave a progress window behind, except after an accepted restart request: its "Restarting"
# window stays until the restart takes the screen (killed here, it could vanish before it is drawn)
[ "$RESTARTED" = 1 ] || dismiss
rm -f "$OUT" "$OUT.st" "$OUT.snap0" "$OUT.snap1" "$OUT.err" 2>/dev/null || :
sync 2>/dev/null || :
