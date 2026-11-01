#!/bin/sh
# cmu-tune touch front end: the only car-side interface (no keyboard, no shell typing).
# Started by the USB entry (.up file name evaluated by the CMU update scanner) when the stick is
# inserted. Every choice is a jci-dialog button; each action feeds the cmu-tune menu's own lines
# to its stdin, so there is one implementation of every change. Nothing changes before a press.
#
# The release stick also carries the mazda-aa-dr bundle at its root (its own entry file left
# out, so this is the only entry). Turning phase 1 on/off changes sm.conf, which mazda-aa-dr
# pins; this script therefore re-registers mazda-aa-dr (its trial menu 1) right after, and
# undoes a phase 1 change when that fails, so the two tools never disagree.
#
# Button rule (same as mazda-aa-dr): in two-button dialogs the LEFT button is always the safe one.
HERE=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd -P) || exit 1
USB=$(dirname "$HERE")
ROOT=${CMUTUNE_ROOT:-}
BASE=$ROOT/data_persist/cmu-tune
TITLE='CMU TUNE'
DIALOG=${CMUTUNE_DIALOG:-$ROOT/jci/tools/jci-dialog}
LOG=$USB/cmutune-touch-log.txt
OUT=$ROOT/tmp/cmutune-touch.$$.out
WAIT_MAX=${CMUTUNE_WAIT_MAX:-420}   # give up waiting for the boot log at this uptime
answer=0

[ -n "$ROOT" ] || mount -o rw,remount "$USB" 2>/dev/null || :
log_line() { printf '%s\n' "$1" >> "$LOG" 2>/dev/null || :; }
log_block() { { printf '== %s\n' "$1"; cat "$2"; } >> "$LOG" 2>/dev/null || :; }
[ -x "$DIALOG" ] || { log_line 'touch: jci-dialog missing; nothing changed'; exit 1; }

dismiss() { killall -q jci-dialog 2>/dev/null || :; }
show_progress() {
    dismiss
    "$DIALOG" --info --title="$TITLE" --text="$1" --no-cancel >/dev/null 2>&1 &
}
ask_two() {   # left returns 0 (safe), right returns 1
    dismiss; answer=0
    "$DIALOG" --confirm --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" >/dev/null 2>&1 || answer=$?
    screen_ok
    return "$answer"
}
ask_three() { # 0 / 1 / 2 left to right; only navigates or leads to a two-button confirm
    dismiss; answer=0
    "$DIALOG" --3-button-dialog --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" \
        --button3-label="$4" >/dev/null 2>&1 || answer=$?
    screen_ok
    return "$answer"
}
note() { ask_two "$1" OK CLOSE || :; }

# A press of the right or middle button can only come from a person looking at a working
# screen (an error return could look like the left button's 0), so it confirms phase 1 once.
confirmed=no
screen_ok() {
    [ "$confirmed" = no ] || return 0
    case "$answer" in 1|2) ;; *) return 0;; esac
    confirmed=yes
    [ -f "$BASE/probation" ] || return 0
    run_menu 7 || :
}

run_menu() {  # feed cmu-tune menu lines; a trailing 0 exits the menu
    menu_rc=0
    printf '%s\n' "$@" 0 | sh "$HERE/menu" > "$OUT" 2>&1 || menu_rc=$?
    log_block "menu $* exit=$menu_rc" "$OUT"
    return "$menu_rc"
}
mx5dr_present() { [ -f "$USB/trial" ] && [ -f "$USB/touch.sh" ]; }
mx5dr_installed() { [ -f "$ROOT/data_persist/mx5-aa-dr/installed.txt" ]; }
run_trial() {
    trial_rc=0
    printf '%s\n' "$@" | sh "$USB/trial" > "$OUT" 2>&1 || trial_rc=$?
    log_block "mx5dr trial $* exit=$trial_rc" "$OUT"
    return "$trial_rc"
}

# Re-register mazda-aa-dr against the current sm.conf (its own installer, menu 1).
# SUM_REG: sm files at the last successful registration (assumed registered at start);
# SUM_TRIED: sm files at the last attempt; REG_FAILED: that attempt failed (a failed install
# may leave its registration half updated).
mx5dr_rebaseline() {
    mx5dr_installed || return 0
    SUM_TRIED=$(sm_sum); REG_FAILED=1
    mx5dr_present || return 1
    show_progress 'Updating MX5 AA DR for the new settings.\n\nKeep the engine running and the USB connected.'
    run_trial 1 0 && grep -q '^Installation finished' "$OUT" || return 1
    SUM_REG=$SUM_TRIED; REG_FAILED=0
}

# Safety net before a restart and at exit: if the sm files changed since the last attempt and
# the registration is not known to match them, register again (never repeats an identical try).
ensure_registered() {
    mx5dr_installed || return 0
    cur=$(sm_sum)
    [ "$cur" != "$SUM_TRIED" ] || return 0
    [ "$REG_FAILED" = 1 ] || [ "$cur" != "$SUM_REG" ] || return 0
    log_line 'safety net: registering MX5 AA DR against the current files'
    if mx5dr_rebaseline; then
        note 'MX5 AA DR was updated for the\nfiles now in place.'
    else
        log_line 'safety net: MX5 AA DR registration failed'
        note 'MX5 AA DR could not be updated and\nstays off until you REINSTALL it\nfrom its own screen.\n\nSee cmutune-touch-log.txt.'
    fi
}

# md5 of the two files mazda-aa-dr pins; compared before and after every phase 1 action.
sm_sum() { cat "$ROOT/jci/sm/sm.conf" "$ROOT/jci/sm/sm_WCP.conf" 2>/dev/null | md5sum | cut -d' ' -f1; }

state() { run_menu >/dev/null 2>&1; awk -v k="$1" 'index($0, k)==1 {sub(/^[^:]*: */, ""); print; exit}' "$OUT"; }
field() { echo "$1" | awk '{print $1}'; }

uptime_s() { cut -d' ' -f1 "$ROOT/proc/uptime" | cut -d. -f1; }
boot_logged() {   # this boot's profiler file exists
    b=$(cut -c1-8 "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null)
    ls "$BASE"/logs/boot-*-"$b".txt >/dev/null 2>&1
}

# While measuring, wait until this boot's profiler file exists (written about 180 s after power-on).
wait_boot_log() {
    [ "$(field "$(state 'profiler  :')")" = on ] || return 0
    rounds=$(( (WAIT_MAX - $(uptime_s)) / 10 + 1 ))   # also bounds the loop if uptime stalled
    while ! boot_logged && [ "$(uptime_s)" -lt "$WAIT_MAX" ] && [ "$rounds" -gt 0 ]; do
        left=$((185 - $(uptime_s))); [ "$left" -ge 10 ] || left=10
        show_progress "Saving this boot's measurement first.\n\nAbout $left s left. Keep the engine running."
        sleep 10
        rounds=$((rounds - 1))
    done
    boot_logged || log_line 'wait: boot log still missing at the wait limit'
}

do_restart() {
    wait_boot_log
    ensure_registered
    show_progress 'Restarting the CMU.\n\nKeep the engine running.'
    sync
    if mx5dr_present; then
        run_trial 5 || note 'Restart was not requested.\n\nSee cmutune-touch-log.txt on the USB.'
    elif [ -z "$ROOT" ]; then
        /sbin/reboot
    else
        log_line 'fixture: reboot skipped'
    fi
}

offer_restart() {
    answer=0
    ask_two "$1\n\nRestart the CMU now?\nKeep the engine running." LATER RESTART || answer=$?
    [ "$answer" = 1 ] && do_restart
}

do_measure_on() {
    answer=0
    ask_two 'Start measuring boot time and memory?\n\nNothing else changes.' CANCEL START || answer=$?
    [ "$answer" = 1 ] || return 0
    if run_menu 1 && grep -q '^Profiler on' "$OUT"; then
        offer_restart 'Measuring from the next boot.'
    else
        note 'Could not turn measuring on.\n\nNothing changed. See cmutune-touch-log.txt.'
    fi
}

do_measure_off() {
    answer=0
    ask_two 'Stop measuring?\n\nSaved logs are kept.' CANCEL STOP || answer=$?
    [ "$answer" = 1 ] || return 0
    if run_menu 2 && grep -q '^Profiler off' "$OUT"; then note 'Measuring is off.'
    else note 'Could not stop measuring.\n\nTurn phase 1 off first.'; fi
}

# Every result below is checked against the files (menu state), never inferred from the
# menu's messages; mazda-aa-dr is re-registered whenever sm.conf or sm_WCP.conf changed.
do_phase1_on() {
    answer=0
    ask_two 'Turn phase 1 on?\n\nUnused services off (CD, DVD, TV, DAB,\nSirius, Pandora, Stitcher, Aha).' CANCEL 'TURN ON' || answer=$?
    [ "$answer" = 1 ] || return 0
    show_progress 'Turning phase 1 on.\n\nKeep the engine running and the USB connected.'
    before=$(sm_sum)
    ok3=no; run_menu 3 && grep -q '^Phase 1 on' "$OUT" && ok3=yes
    p1=$(state 'phase1    :')
    if [ "$p1" = off ] && [ "$(sm_sum)" = "$before" ]; then
        note 'Phase 1 was not turned on.\n\nNothing changed. See cmutune-touch-log.txt.'
        return 0
    fi
    # success needs both: the menu finished the whole change and the files say on
    if [ "$p1" != on ] || [ "$ok3" != yes ]; then
        log_line "phase1 on: ended '$p1'"
        do_restore "Phase 1 did not finish ('$p1')."
        return 0
    fi
    if mx5dr_rebaseline; then
        offer_restart 'Phase 1 is on.'
        return 0
    fi
    # Back to the original files; a failed mazda-aa-dr install may have left its registration
    # half updated, so it is registered again against them.
    run_menu 4 || :
    p1=$(state 'phase1    :')
    if [ "$p1" != off ]; then
        log_line "phase1 on: revert after mx5dr failure ended '$p1'"
        do_restore "MX5 AA DR could not be updated and\nphase 1 could not be turned back off."
    elif mx5dr_rebaseline; then
        note 'MX5 AA DR could not be updated,\nso phase 1 was turned back off.\n\nSee cmutune-touch-log.txt.'
    else
        note 'Phase 1 was turned back off, but\nMX5 AA DR could not be updated and\nstays off until you REINSTALL it.\n\nSee cmutune-touch-log.txt.'
    fi
}

do_phase1_off() {
    answer=0
    ask_two 'Turn phase 1 off?\n\nOriginal files come back.' CANCEL 'TURN OFF' || answer=$?
    [ "$answer" = 1 ] || return 0
    phase1_off_now 'Phase 1 is off.'
}

# Turn phase 1 off (also from mixed), re-register mazda-aa-dr if the files changed or $2=always.
phase1_off_now() {
    show_progress 'Putting the original files back.\n\nKeep the engine running and the USB connected.'
    before=$(sm_sum)
    run_menu 4 || :
    p1=$(state 'phase1    :')
    reg=ok
    if [ "$(sm_sum)" != "$before" ] || [ "${2:-}" = always ]; then mx5dr_rebaseline || reg=failed; fi
    if [ "$p1" != off ]; then
        note "Original files are not all back ('$p1').\n\nTry again from the CMU TUNE screen.\nSee cmutune-touch-log.txt."
    elif [ "$reg" = ok ]; then
        archive_rollbacks
        offer_restart "$1"
    else
        offer_restart "$1 MX5 AA DR could not\nbe updated and stays off until you\nREINSTALL it from its own screen."
    fi
}

# An earlier run stopped half way (mixed): offer to put the original files back.
do_restore() {
    answer=0
    ask_two "$1\n\nRESTORE puts the original files back\nand updates MX5 AA DR." LATER RESTORE || answer=$?
    [ "$answer" = 1 ] || return 0
    phase1_off_now 'Original files are back.' always
}

# Rollback records are exported to the USB, then moved aside so the notice shows once.
archive_rollbacks() {
    ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1 || return 0
    run_menu 5 || :
    mkdir -p "$BASE/logs/seen" 2>/dev/null && mv "$BASE"/logs/rollback-*.txt "$BASE/logs/seen/" 2>/dev/null
}

# After an automatic rollback sm.conf is original again, so mazda-aa-dr needs re-registering.
# If the rollback could not finish (phase 1 still on), the original files are put back first.
do_after_rollback() {
    if [ "$1" != off ]; then
        do_restore "Automatic rollback did not finish\n(phase 1 is '$1')."
        return 0
    fi
    answer=0
    ask_two 'Phase 1 was rolled back automatically\n(the screen did not come up twice).\n\nUpdate MX5 AA DR and save logs?' LATER UPDATE || answer=$?
    [ "$answer" = 1 ] || return 0
    if mx5dr_rebaseline; then
        archive_rollbacks
        offer_restart 'MX5 AA DR updated. Logs saved.'
    else
        run_menu 5 || :
        note 'MX5 AA DR could not be updated.\n\nSee cmutune-touch-log.txt.'
    fi
}

do_save() {
    wait_boot_log
    show_progress 'Saving logs to the USB.'
    if run_menu 5 && grep -q '^Copied' "$OUT"; then note "$(grep '^Copied' "$OUT")\n\nFolder: cmutune-logs"
    else note 'Saving logs failed.\n\nSee cmutune-touch-log.txt.'; fi
}

do_mx5dr() {
    mx5dr_present || { note 'MX5 AA DR is not on this USB.'; return 0; }
    dismiss
    sh "$USB/touch.sh"
}

main_menu() {
    run_menu >/dev/null 2>&1
    fw=$(state 'firmware  :'); prof=$(field "$(state 'profiler  :')"); p1=$(state 'phase1    :')
    nlogs=$(ls -1 "$BASE"/logs/boot-*.txt 2>/dev/null | wc -l)
    if [ "$fw" != ok ]; then
        note 'This CMU is not NA 74.00.324A.\n\nCMU TUNE changes nothing here.'
        mx5dr_present && do_mx5dr
        return 0
    fi
    case "$p1" in
        on|off) ;;
        mixed) do_restore 'An earlier phase 1 change did not finish.'; return 0;;
        *) note "Phase 1 files are '$p1'.\n(changed by another tool)\n\nCMU TUNE changes nothing."; return 0;;
    esac
    if ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1; then do_after_rollback "$p1"; return 0; fi
    info="Phase 1: $p1   Measuring: $prof\nBoot logs: $nlogs   Uptime: $(uptime_s) s"
    if [ "$prof" != on ]; then
        ask_three "$info\n\nChoose an action." 'MX5 AA DR' 'SAVE LOGS' MEASURE || :
        case "$answer" in 0) do_mx5dr;; 1) do_save;; 2) do_measure_on;; esac
        return 0
    fi
    ask_three "$info\n\nRESTART waits until this boot is saved." 'MX5 AA DR' MORE RESTART || :
    case "$answer" in
        0) do_mx5dr ;;
        2) do_restart ;;
        1)
            if [ "$p1" = off ]; then
                ask_three 'More actions.' 'STOP MEASURING' 'SAVE LOGS' 'PHASE 1 ON' || :
                case "$answer" in 0) do_measure_off;; 1) do_save;; 2) do_phase1_on;; esac
            else
                ask_three 'More actions.' 'SAVE LOGS' 'CLOSE' 'PHASE 1 OFF' || :
                case "$answer" in 0) do_save;; 2) do_phase1_off;; esac
            fi
            ;;
    esac
}

log_line "touch: started $(date 2>/dev/null) uptime=$(uptime_s)"
SUM_REG=$(sm_sum); SUM_TRIED=$SUM_REG; REG_FAILED=0
main_menu
ensure_registered
dismiss   # never leave a progress window behind
rm -f "$OUT" 2>/dev/null || :
sync 2>/dev/null || :
