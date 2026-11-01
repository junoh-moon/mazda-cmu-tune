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
    return "$answer"
}
ask_three() { # 0 / 1 / 2 left to right; only navigates or leads to a two-button confirm
    dismiss; answer=0
    "$DIALOG" --3-button-dialog --title="$TITLE" --text="$1" --ok-label="$2" --cancel-label="$3" \
        --button3-label="$4" >/dev/null 2>&1 || answer=$?
    return "$answer"
}
note() { ask_two "$1" OK CLOSE || :; }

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
mx5dr_rebaseline() {
    mx5dr_installed || return 0
    mx5dr_present || return 1
    show_progress 'Updating MX5 AA DR for the new settings.\n\nKeep the engine running and the USB connected.'
    run_trial 1 0 && grep -q '^Installation finished' "$OUT"
}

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

do_phase1_on() {
    answer=0
    ask_two 'Turn phase 1 on?\n\nUnused services off (CD, DVD, TV, DAB,\nSirius, Pandora, Stitcher, Aha).' CANCEL 'TURN ON' || answer=$?
    [ "$answer" = 1 ] || return 0
    show_progress 'Turning phase 1 on.\n\nKeep the engine running and the USB connected.'
    if ! { run_menu 3 && grep -q '^Phase 1 on' "$OUT"; }; then
        note 'Phase 1 was not turned on.\n\nNothing changed. See cmutune-touch-log.txt.'
        return 0
    fi
    if mx5dr_rebaseline; then
        offer_restart 'Phase 1 is on.'
    else
        run_menu 4 || :
        mx5dr_rebaseline || :
        note 'MX5 AA DR could not be updated,\nso phase 1 was turned back off.\n\nSee cmutune-touch-log.txt.'
    fi
}

do_phase1_off() {
    answer=0
    ask_two 'Turn phase 1 off?\n\nOriginal files come back.' CANCEL 'TURN OFF' || answer=$?
    [ "$answer" = 1 ] || return 0
    show_progress 'Turning phase 1 off.\n\nKeep the engine running and the USB connected.'
    if ! { run_menu 4 && grep -q '^Phase 1 off' "$OUT"; }; then
        note 'Phase 1 was not turned off.\n\nSee cmutune-touch-log.txt.'
        return 0
    fi
    if mx5dr_rebaseline; then offer_restart 'Phase 1 is off.'
    else offer_restart 'Phase 1 is off. MX5 AA DR could not\nbe updated and stays off until you\nREINSTALL it from its own screen.'; fi
}

# After an automatic rollback sm.conf is original again, so mazda-aa-dr needs re-registering.
do_after_rollback() {
    answer=0
    ask_two 'Phase 1 was rolled back automatically\n(the screen did not come up twice).\n\nUpdate MX5 AA DR and save logs?' LATER UPDATE || answer=$?
    [ "$answer" = 1 ] || return 0
    run_menu 5 || :
    if mx5dr_rebaseline; then
        mkdir -p "$BASE/logs/seen" 2>/dev/null && mv "$BASE"/logs/rollback-*.txt "$BASE/logs/seen/" 2>/dev/null
        offer_restart 'MX5 AA DR updated. Logs saved.'
    else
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
    case "$p1" in on|off) ;; *)
        note "Phase 1 files are '$p1'.\n(changed by another tool)\n\nCMU TUNE changes nothing."; return 0;;
    esac
    if ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1; then do_after_rollback; return 0; fi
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
main_menu
rm -f "$OUT" 2>/dev/null || :
sync 2>/dev/null || :
