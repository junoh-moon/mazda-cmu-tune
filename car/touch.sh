#!/bin/sh
# cmu-tune touch front end: the only car-side interface (no keyboard, no shell typing).
# Started by the USB entry (.up file name evaluated by the CMU update scanner) when the stick is
# inserted. Every choice is a jci-dialog button; each action feeds the cmu-tune menu's own lines
# to its stdin, so there is one implementation of every change. Nothing changes before a press.
#
# The screen speaks only of CMU TUNE being installed or not (INSTALL / REMOVE); the parts behind
# it stay out of sight: install = profiler on (it confirms the first boot and drives the
# automatic rollback) + phase 1 on; remove = phase 1 off + profiler off. Both restart the CMU
# without asking; the restart never waits for a measurement.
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
TITLE='CMU TUNE'
DIALOG=${CMUTUNE_DIALOG:-$ROOT/jci/tools/jci-dialog}
LOG=$USB/cmutune-touch-log.txt
OUT=$ROOT/tmp/cmutune-touch.$$.out
answer=0

[ -n "$ROOT" ] || mount -o rw,remount "$USB" 2>/dev/null || :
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
dismiss() { [ "$NO_DIALOG" = 1 ] || killall -q jci-dialog 2>/dev/null || :; }
show_progress() {
    ! no_screen "$1" || return 0
    dismiss
    "$DIALOG" --info --title="$TITLE" --text="$1" --no-cancel >/dev/null 2>&1 &
}
ask_two() {   # left returns 0 (safe), right returns 1
    ! no_screen "$1" || return 0
    dismiss; answer=0; shown=$(uptime_s)
    "$DIALOG" --confirm --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" >/dev/null 2>&1 || answer=$?
    screen_ok
    return "$answer"
}
ask_three() { # 0 / 1 / 2 left to right; only navigates or leads to a two-button confirm
    ! no_screen "$1" || return 0
    dismiss; answer=0; shown=$(uptime_s)
    "$DIALOG" --3-button-dialog --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" \
        --button3-label="$4" >/dev/null 2>&1 || answer=$?
    screen_ok
    return "$answer"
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
        0) [ $(( $(uptime_s) - ${shown:-0} )) -ge 2 ] || return 0;;
        *) return 0;;
    esac
    confirmed=yes
    [ -f "$BASE/probation" ] || return 0
    run_menu 7 || :
}

run_menu() {  # feed cmu-tune menu lines; a trailing 0 exits the menu
    menu_rc=0
    printf '%s\n' "$@" 0 | sh "$HERE/menu" > "$OUT" 2>&1 || menu_rc=$?
    log_block "menu $* exit=$menu_rc" "$OUT"
    # the root filesystem stayed writable: harmless when a restart follows (it comes back
    # read-only), reported at the end otherwise
    if grep -q '^READ-ONLY RESTORE FAILED' "$OUT"; then RO_FAILED=1; fi
    return "$menu_rc"
}
RO_FAILED=0; RESTARTED=0
# The menu finished this change ($1 = start of its last line); also when only the read-only
# restore failed (RO-FAIL: the files are in place; RO_FAILED is set).
menu_said() { grep -q "^$1" "$OUT" || grep -q "^RO-FAIL: $1" "$OUT"; }
MX5=$ROOT/data_persist/mx5-aa-dr
REBASE=$MX5/tools/rebaseline.sh
mx5dr_present() { [ -f "$USB/trial" ] && [ -f "$USB/touch.sh" ]; }
mx5dr_installed() { [ -f "$MX5/installed.txt" ]; }
car_version() { sed -n 's/^version=//p' "$MX5/installed.txt" 2>/dev/null | head -n 1; }
usb_version() { mx5dr_present && head -n 1 "$USB/bundle-version" 2>/dev/null; }
# ver_lt A B: A is older than B. X.Y.Z, and X.Y.Z-tag.N is older than X.Y.Z; exit 2 on a non-version.
ver_lt() {
    awk -v a="$1" -v b="$2" 'function k(v,  p, n) {
            if (v !~ /^[0-9]+\.[0-9]+\.[0-9]+(-[A-Za-z]+\.[0-9]+)?$/) return ""
            n = split(v, p, /[.-]/)
            return sprintf("%09d%09d%09d", p[1], p[2], p[3]) (n > 3 ? sprintf("0%09d", p[5]) : "1000000000")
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
    trial_rc=0
    printf '%s\n' "$@" | sh "$USB/trial" > "$OUT" 2>&1 || trial_rc=$?
    log_block "mx5dr trial $* exit=$trial_rc" "$OUT"
    return "$trial_rc"
}
# sh rebaseline.sh [--check]: reg_rc and reg_res (its last stdout line without "result=")
reg_call() {
    reg_rc=0; t0=$(uptime_s)
    sh "$REBASE" "$@" < /dev/null > "$OUT" 2> "$OUT.err" || reg_rc=$?
    reg_res=$(tail -n 1 "$OUT")
    case "$reg_res" in result=*) reg_res=${reg_res#result=};; *) reg_res="no-result:$reg_res";; esac
    log_block "mx5dr rebaseline $* exit=$reg_rc uptime=$t0-$(uptime_s)" "$OUT"
    log_block "mx5dr rebaseline $* stderr" "$OUT.err"
    rm -f "$OUT.err"
}

# Re-register the car's mazda-aa-dr against the current sm files. REG_WHY says why not:
# legacy (no rebaseline.sh), unsupported_policy (not ours to update), or rebaseline's result.
FAILED_SUM=; REG_TOUCHED=0   # REG_TOUCHED: a registration ran (a partial one may have moved pins)
mx5dr_rebaseline() {
    REG_WHY=
    mx5dr_installed || return 0
    if [ ! -f "$REBASE" ]; then REG_WHY=legacy; FAILED_SUM=$(sm_sum); return 1; fi
    REG_TOUCHED=1
    reg_call
    if [ "$reg_rc:$reg_res" = 0:done ]; then FAILED_SUM=; return 0; fi
    case "$reg_rc:$reg_res" in
        1:precheck_failed:unsupported_policy) REG_WHY=unsupported_policy; return 1;;
    esac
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
        0:match|1:unknown:unsupported_policy) return 0;;
        4:*) mx5dr_rebaseline; return;;
    esac
    REG_WHY=$reg_res
    return 1
}
reg_msg() {
    case "$REG_WHY" in
        legacy) printf '%s' 'MX5 AA DR on this car is too old to\nfollow the change and stays off.\nUpdate it: MORE, TOOLS, MX5 AA DR,\nthen its MORE, REINSTALL.';;
        update_failed) printf '%s' 'MX5 AA DR could not be updated.';;
        tripped:*) printf '%s' "MX5 AA DR had stopped itself\n(${REG_WHY#tripped:}). It stays off until you\nREINSTALL it (MORE, TOOLS,\nMX5 AA DR, then its MORE).";;
        partial:*) printf '%s' "MX5 AA DR update stopped half way\n(${REG_WHY#partial:}). It stays off until you\nREINSTALL it (MORE, TOOLS,\nMX5 AA DR, then its MORE).";;
        *:runtime_disabled) printf '%s' 'MX5 AA DR is set to stay off at the\nnext start. REINSTALL it from its\nscreen to turn it on.';;
        precheck_failed:locked) printf '%s' 'Another installer was busy, so\nMX5 AA DR was not updated.';;
        *) printf '%s' "MX5 AA DR could not be updated\n(${REG_WHY:-unknown}).";;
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
        note 'MX5 AA DR was updated for the\nfiles now in place.'
    else
        log_line "safety net: MX5 AA DR registration failed ($REG_WHY)"
        note "$(reg_msg)\n\nSee cmutune-touch-log.txt."
    fi
}

# md5 of the two files mazda-aa-dr pins; compared before and after every phase 1 action.
sm_sum() { cat "$ROOT/jci/sm/sm.conf" "$ROOT/jci/sm/sm_WCP.conf" 2>/dev/null | md5sum | cut -d' ' -f1; }

state() { run_menu >/dev/null 2>&1; awk -v k="$1" 'index($0, k)==1 {sub(/^[^:]*: */, ""); print; exit}' "$OUT"; }
field() { echo "$1" | awk '{print $1}'; }

uptime_s() { cut -d' ' -f1 "$ROOT/proc/uptime" | cut -d. -f1; }
# Update the car's mazda-aa-dr from this USB (trial menu 1, which also registers the current sm
# files). 0 = the installer succeeded, the car records this USB's version and the new
# rebaseline.sh --check says the files match.
mx5dr_update() {
    REG_TOUCHED=1
    if run_trial 1 0 && [ -f "$REBASE" ] && [ "$(car_version)" = "$(usb_version)" ]; then
        reg_call --check
        if [ "$reg_rc:$reg_res" = 0:match ]; then log_line "mx5dr: updated to $(car_version)"; return 0; fi
    fi
    REG_WHY=update_failed; FAILED_SUM=$(sm_sum)   # shown by the caller; the safety net skips it
    return 1
}
# yes when the car's mazda-aa-dr predates rebaseline.sh and this USB can update it
mx5dr_needs_update() { mx5dr_installed && [ ! -f "$REBASE" ] && mx5dr_present && usb_newer; }

# A screen that changes nothing, with the MX5 AA DR screen one press away.
mx5dr_screen() {
    answer=0
    ask_two "$1" CLOSE 'MX5 AA DR' || answer=$?
    [ "$answer" = 1 ] && do_mx5dr
}

do_restart() {
    ensure_registered
    log_line "restart: requested uptime=$(uptime_s) boot=$(cut -c1-8 "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null)"
    [ "$RO_FAILED" = 0 ] || log_line 'restart: root stayed writable; the restart makes it read-only again'
    # an unwritable log never blocks the restart (tried in a subshell: a failed redirection
    # of a special built-in would end this shell)
    rs_out=$LOG; ( : >> "$LOG" ) 2>/dev/null || rs_out=/dev/null
    if safe_reboot "$LOG" >> "$rs_out" 2>&1; then RESTARTED=1
    else note 'The CMU did not restart.\n\nLogs: cmutune-touch-log.txt'; fi
}
# The root filesystem stayed writable and no restart follows: say so once at the end.
ro_report() {
    [ "$RO_FAILED" = 1 ] && [ "$RESTARTED" = 0 ] || return 0
    log_line 'readonly: root stays writable until the next restart'
    note 'One last step did not finish.\nTurn the car off and on again.\n\nLogs: cmutune-touch-log.txt'
}

# Back to the original files (phase 1 off, mazda-aa-dr following them, profiler off, rollback
# records exported and archived). $1=update: update an old mazda-aa-dr from this USB for it.
# 0 = done; 1 = not all back (files mixed or profiler still on); 2 = files back but mazda-aa-dr
# not following (REG_WHY).
to_original() {
    before=$(sm_sum)
    run_menu 4 || :
    p1=$(state 'phase1    :')
    if [ "$p1" != off ]; then log_line "original: phase1 '$p1'"; return 1; fi
    if optional_left_screen; then log_line 'original: optional files not original yet'; return 1; fi
    reg=0
    if [ "${1:-}" = update ] && mx5dr_needs_update; then mx5dr_update || reg=2
    elif [ "$(sm_sum)" != "$before" ] || [ "${1:-}" = always ]; then mx5dr_align || reg=2
    fi
    archive_rollbacks
    if ! run_menu 2 || [ "$(field "$(state 'profiler  :')")" != off ]; then
        log_line 'original: profiler not turned off'; return 1
    fi
    return "$reg"
}

# Rollback records are exported to the USB, then moved aside so the notice shows once.
archive_rollbacks() {
    ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1 || return 0
    run_menu 5 || :
    mkdir -p "$BASE/logs/seen" 2>/dev/null && mv "$BASE"/logs/rollback-*.txt "$BASE/logs/seen/" 2>/dev/null
}

# Before anything changes: can the car's mazda-aa-dr follow the change? Sets UPD=yes when this
# USB has to update it first. 1 = refused (a screen was shown, nothing changed).
install_ready() {
    UPD=no
    mx5dr_installed || return 0
    if [ ! -f "$REBASE" ]; then
        if mx5dr_needs_update; then UPD=yes; return 0; fi
        note 'MX5 AA DR on this car is too old\nfor CMU TUNE. Use a CMU TUNE USB\nthat carries MX5 AA DR 1.0.4 or newer.\n\nCMU TUNE changes nothing.'
        return 1
    fi
    reg_call --check
    case "$reg_rc:$reg_res" in
        0:match|4:mismatch:*|1:unknown:unsupported_policy) return 0;;
        2:*) mx5dr_screen 'MX5 AA DR stopped itself earlier.\nReinstall it first, then install\nCMU TUNE.';;
        *:unknown:runtime_disabled) mx5dr_screen 'MX5 AA DR is set to stay off at the\nnext start. Reinstall it first, then\ninstall CMU TUNE.';;
        *) mx5dr_screen "MX5 AA DR is not ready ($reg_res).\nCMU TUNE changes nothing.";;
    esac
    return 1
}

# Install failed after something changed: everything goes back, then one screen says so.
# $1 = Install | Reinstall | Update (what the person pressed). An install that fails goes back
# to the original files; so does a failed reinstall or update (the safe state), and says so.
install_failed() {
    to_original; rc=$?
    if [ "$1" = Install ]; then gone='Nothing was changed.'; else gone='CMU TUNE was removed; the original\nfiles are back.'; fi
    case "$rc" in
        0) note "$1 did not finish.\n$gone\n\nLogs: cmutune-touch-log.txt";;
        1) do_fix;;
        *) note "$1 did not finish.\n$gone\n\n$(reg_msg)\n\nLogs: cmutune-touch-log.txt";;
    esac
}

# INSTALL, REINSTALL and UPDATE are one action: profiler on, phase 1 (and the optional items) on,
# mazda-aa-dr registered, restart. $1 = Install | Reinstall | Update; $2 = the question's first line.
do_install() {
    verb=${1:-Install}
    install_ready || return 0
    extra=; [ "$UPD" = yes ] && extra="\nMX5 AA DR is updated to $(usb_version) too."
    answer=0
    ask_two "${2:-Install CMU TUNE?}\n\nThe CMU restarts when done.\nStay parked, engine running.$extra" CANCEL "$(echo "$verb" | tr a-z A-Z)" || answer=$?
    [ "$answer" = 1 ] || return 0
    case "$verb" in
        Install) show_progress 'Installing CMU TUNE...\n\nAbout 1 minute. Do not remove the\nUSB.'; done_msg=Installed;;
        Reinstall) show_progress 'Reinstalling CMU TUNE...\n\nAbout 1 minute. Do not remove the\nUSB.'; done_msg=Reinstalled;;
        *) show_progress 'Updating CMU TUNE...\n\nAbout 1 minute. Do not remove the\nUSB.'; done_msg=Updated;;
    esac
    if [ "$UPD" = yes ] && ! mx5dr_update; then
        note "$verb did not finish.\nCMU TUNE changed nothing.\n\n$(reg_msg)\n\nLogs: cmutune-touch-log.txt"
        return 0
    fi
    prof_was=$(field "$(state 'profiler  :')")
    if [ "$prof_was" != on ] && ! { run_menu 1 && menu_said 'Profiler on'; }; then
        [ "$(field "$(state 'profiler  :')")" = off ] || run_menu 2 || :
        note 'Install did not finish.\nNothing was changed.\n\nLogs: cmutune-touch-log.txt'
        return 0
    fi
    before=$(sm_sum)
    ok3=no; run_menu 3 && menu_said 'Phase 1 on' && ok3=yes
    p1=$(state 'phase1    :')
    # success needs both: the menu finished the whole change and the files say on
    if [ "$p1" != on ] || [ "$ok3" != yes ]; then
        log_line "install: phase1 ended '$p1'"
        install_failed "$verb"
        return 0
    fi
    if mx5dr_rebaseline; then :
    elif [ "$REG_WHY" = unsupported_policy ]; then
        note "$done_msg.\n\nMX5 AA DR is not a permanent install\nand was not updated for CMU TUNE."
    else
        log_line "install: MX5 AA DR did not follow ($REG_WHY)"
        install_failed "$verb"
        return 0
    fi
    show_progress "$done_msg. Restarting the CMU..."
    do_restart
}

do_remove() {
    extra=; mx5dr_needs_update && extra="\nMX5 AA DR is updated to $(usb_version) too."
    answer=0
    ask_two "Remove CMU TUNE?\n\nOriginal files come back.\nThe CMU restarts when done.$extra" CANCEL REMOVE || answer=$?
    [ "$answer" = 1 ] || return 0
    show_progress 'Removing CMU TUNE...'
    to_original update; rc=$?
    case "$rc" in
        1) do_fix; return 0;;
        2) note "Removed.\n\n$(reg_msg)";;
    esac
    show_progress 'Removed. Restarting the CMU...'
    do_restart
}

# An earlier install or removal stopped half way (or an automatic rollback could not finish).
do_fix() {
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
after_rollback() {
    show_progress 'Saving logs to the USB...'
    reg=ok; mx5dr_align || reg=failed
    if ! run_menu 2 || [ "$(field "$(state 'profiler  :')")" != off ]; then
        log_line 'after rollback: profiler not turned off'
        do_fix
        return 0
    fi
    archive_rollbacks
    msg='CMU TUNE was removed automatically:\nthe screen did not start twice.\n\nOriginal files are back. Logs were\nsaved to this USB.'
    if [ "$reg" = ok ]; then note "$msg"; else mx5dr_screen "$msg\n\n$(reg_msg)"; fi
}

boot_logged() {   # this boot's profiler file is published
    b=$(cut -c1-8 "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null)
    ls "$BASE"/logs/boot-*-"$b".txt >/dev/null 2>&1
}
# The profiler of this boot is still writing its record (published about 180 s after power-on).
# Only a running profiler counts, so a profiler turned on this boot never makes anyone wait.
boot_log_pending() { ls "$ROOT"/tmp/cmutune-profile.* >/dev/null 2>&1 && ! boot_logged; }

do_save() {
    n=0
    while boot_log_pending && [ "$n" -lt 30 ] && [ "$(uptime_s)" -lt 400 ]; do
        left=$((185 - $(uptime_s))); [ "$left" -ge 10 ] || left=10
        show_progress "Saving logs to the USB...\n\nAbout $left s."
        sleep 10; n=$((n + 1))
    done
    show_progress 'Saving logs to the USB...'
    if run_menu 5 && grep -q 'Copied [0-9]* logs to USB' "$OUT"; then note 'Logs saved to the USB.\nFolder: cmutune-logs'
    else note 'Saving logs did not finish.\n\nLogs: cmutune-touch-log.txt'; fi
}

do_mx5dr() {
    mx5dr_present || { note 'MX5 AA DR is not on this USB.'; return 0; }
    if mx5dr_installed && usb_older; then
        u=$(usb_version); answer=0
        ask_two "This USB has an older MX5 AA DR\n(${u:-before 1.0.4}) than the car ($(car_version)).\nReinstalling from it goes back.\n\nOpen it anyway?" CANCEL OPEN || answer=$?
        [ "$answer" = 1 ] || return 0
    fi
    dismiss
    sh "$USB/touch.sh"
}

# More: BACK (first screen again: return 1), CLOSE (leave, nothing changed), TOOLS (below).
# jci-dialog has at most three buttons, so the rarely used tools are one level deeper.
do_more() {
    more_rounds=0
    while [ "$more_rounds" -lt 5 ]; do   # BACK from TOOLS returns here; bounded in case dialogs fail
        more_rounds=$((more_rounds + 1))
        ask_three 'More' BACK CLOSE TOOLS || :
        case "$answer" in
            0) return 1;;
            2) do_tools || continue;;
        esac
        return 0
    done
    return 0
}

do_tools() {   # return 1 = BACK to More
    ask_three 'Tools' BACK 'SAVE LOGS' 'MX5 AA DR' || :
    case "$answer" in 0) return 1;; 1) do_save;; 2) do_mx5dr;; esac
    return 0
}

# CMU-owned optional files (menus, cache, meters) still changed: on or mixed in the menu status
optional_left_screen() {
    for k in 'menus     :' 'cache     :' 'meters    :'; do
        case "$(state "$k")" in on|mixed) return 0;; esac
    done
    return 1
}

# CMUTUNE-RESTORE (an empty file at the USB root): back to the original files with no dialog,
# for a screen that keeps restarting. The trigger is renamed first, so a stick left in does not
# repeat it. The work is FIX's (to_original always): every step is atomic and recognised again
# on the next run, so a power cut part way is finished by running it once more. Restarts only
# when something changed and everything is back (as FIX).
restore_snapshot() {   # what the menu reports for every item, and the two pinned sm files
    run_menu > /dev/null 2>&1
    awk '/^(profiler|phase1|console|menus|cache|meters) *:/ {sub(/ *\(.*$/, ""); printf "%s;", $0}' "$OUT"
    sm_sum
}
no_dialog_restore() {
    NO_DIALOG=1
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

main_menu() {
    run_menu >/dev/null 2>&1
    fw=$(state 'firmware  :'); p1=$(state 'phase1    :')
    if [ "$fw" != ok ]; then
        mx5dr_screen 'This CMU version is not supported.\nCMU TUNE changes nothing.'
        return 0
    fi
    prof=$(field "$(state 'profiler  :')")
    case "$p1:$prof" in
        on:*|off:off) ;;
        off:*) if optional_left_screen || ! ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1; then do_fix; return 0; fi;;
        mixed:*) do_fix; return 0;;
        *) note 'Another tool changed the files\nCMU TUNE needs.\nCMU TUNE changes nothing.'; return 0;;
    esac
    if ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1; then
        if [ "$p1" = off ]; then after_rollback; else do_fix; fi
        return 0
    fi
    rounds=0
    while [ "$rounds" -lt 5 ]; do   # BACK from MORE returns here; bounded in case dialogs fail
        rounds=$((rounds + 1))
        answer=0
        if [ "$p1" = off ]; then
            ask_two 'CMU TUNE is not installed.\n\nINSTALL turns off unused services\n(CD, DVD, TV, DAB, Sirius, Pandora,\nStitcher, Aha) for a faster screen.' MORE INSTALL || :
            case "$answer" in 1) do_install; return 0;; 0) do_more || continue; return 0;; *) return 0;; esac
        else
            # installed: compare the version on the car (written at install, none before 0.2.0)
            iv=$(head -n 1 "$BASE/installed-version" 2>/dev/null); uv=$(head -n 1 "$HERE/version.txt")
            if [ -z "$iv" ] || ver_lt "$iv" "$uv"; then
                ask_three "CMU TUNE ${iv:-(an earlier version)} is installed.\nThis USB has $uv." MORE REMOVE UPDATE || :
                act="do_install Update 'Update CMU TUNE to $uv?'"
            elif ver_lt "$uv" "$iv"; then
                ask_two "CMU TUNE $iv is installed.\nThis USB has an older version ($uv)." MORE REMOVE || :
                act=:
            else
                ask_three "CMU TUNE $iv is installed." MORE REMOVE REINSTALL || :
                act="do_install Reinstall 'Reinstall CMU TUNE $uv?'"
            fi
            case "$answer" in 1) do_remove; return 0;; 2) eval "$act"; return 0;; 0) do_more || continue; return 0;; *) return 0;; esac
        fi
    done
}

log_line "touch: started $(date 2>/dev/null) uptime=$(uptime_s)"
START_SUM=$(sm_sum)
if [ "$NO_DIALOG" = 1 ]; then no_dialog_restore; else main_menu; fi
ensure_registered
ro_report
dismiss   # never leave a progress window behind
rm -f "$OUT" 2>/dev/null || :
sync 2>/dev/null || :
