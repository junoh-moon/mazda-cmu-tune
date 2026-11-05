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
    note_ro
    return "$menu_rc"
}
RO_FAILED=0; RESTARTED=0
# a helper's run ($OUT) reported that the root stayed writable (menu, AA TOUCH, AA DR wordings);
# ro_report also checks the real mount state, for helpers that only log it elsewhere
note_ro() {
    if grep -q -i -e '^RO-FAIL' -e 'READ-ONLY RESTORE FAILED' -e 'RESTORE READ-ONLY FAILED' "$OUT" "$OUT.err" 2>/dev/null; then RO_FAILED=1; fi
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
    note_ro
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
    note_ro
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
        legacy) printf '%s' 'AA DR on this car is too old to\nfollow the change and stays off.\nUse MORE, TOOLS, REINSTALL.';;
        update_failed) printf '%s' 'AA DR could not be updated.';;
        tripped:*) printf '%s' "AA DR had stopped itself\n(${REG_WHY#tripped:}). It stays off until\nMORE, TOOLS, REINSTALL.";;
        partial:*) printf '%s' "AA DR update stopped half way\n(${REG_WHY#partial:}). It stays off until\nMORE, TOOLS, REINSTALL.";;
        *:runtime_disabled) printf '%s' 'AA DR is set to stay off at the\nnext start. MORE, TOOLS, REINSTALL\nturns it on.';;
        precheck_failed:locked) printf '%s' 'Another installer was busy, so\nAA DR was not updated.';;
        *) printf '%s' "AA DR could not be updated\n(${REG_WHY:-unknown}).";;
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

state() { run_menu >/dev/null 2>&1; awk -v k="$1" 'index($0, k)==1 {sub(/^[^:]*: */, ""); print; exit}' "$OUT"; }
field() { echo "$1" | awk '{print $1}'; }

uptime_s() { cut -d' ' -f1 "$ROOT/proc/uptime" | cut -d. -f1; }
# A screen that changes nothing (kept name: callers below still use it).
mx5dr_screen() { note "$1"; }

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
# "/" mounted read-write right now (/proc/mounts, as lib.sh root_rw reads it). Covers every helper,
# including those whose read-only failure is only in their own log (TouchTune) or wording (AA DR).
root_is_rw() { awk '$2 == "/" {o = $4} END {exit !(("," o ",") ~ /,rw,/)}' "$ROOT/proc/mounts" 2>/dev/null; }
ro_report() {
    [ "$RESTARTED" = 0 ] || return 0
    [ "$ROOT_RW_AT_START" = yes ] || ! root_is_rw || RO_FAILED=1
    [ "$RO_FAILED" = 1 ] || return 0
    log_line 'readonly: root stays writable until the next restart'
    note 'One last step did not finish.\nTurn the car off and on again.\n\nLogs: cmutune-touch-log.txt'
}

# Back to the original files (phase 1 off, mazda-aa-dr following them, profiler off, rollback
# records exported and archived). $1=always: align mazda-aa-dr even when the files did not change;
# $1=noalign: never (REMOVE uninstalls mazda-aa-dr right after).
# 0 = done; 1 = not all back (files mixed or profiler still on); 2 = files back but mazda-aa-dr
# not following (REG_WHY).
to_original() {
    before=$(sm_sum)
    run_menu 4 || :
    p1=$(state 'phase1    :')
    if [ "$p1" != off ]; then log_line "original: phase1 '$p1'"; return 1; fi
    if optional_left_screen; then log_line 'original: optional files not original yet'; return 1; fi
    reg=0
    if [ "${1:-}" = noalign ]; then :
    elif [ "$(sm_sum)" != "$before" ] || [ "${1:-}" = always ]; then mx5dr_align || reg=2; fi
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

# ---------------------------------------------------------------- unified INSTALL (v1.1.0)
# One button brings every part to this stick (UNIFIED_RELEASE_KO.md section 5):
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
row() { printf '%-12s %-18s %s\n' "$1" "$2" "$3"; }

# Sets CT_DO, DR_DO (add | update | repair | register | none | block), AT_DO, DT_DO (add | none |
# check), ROWS (the first-screen table), TODO (how many parts change) and BLOCK (why INSTALL
# cannot run; empty when it can). $1=reinstall: CMU TUNE and AA DR again, never older than the car.
plan() {
    force=${1:-}; BLOCK=
    p1=$(state 'phase1    :'); uv=$(head -n 1 "$HERE/version.txt")
    iv=$(head -n 1 "$BASE/installed-version" 2>/dev/null)
    if [ "$p1" = off ]; then CT_DO=add; ct="not installed > $uv"
    elif [ -n "$iv" ] && ver_lt "$uv" "$iv"; then CT_DO=none; ct="$iv (USB older)"
    elif [ -n "$force" ]; then CT_DO=update; ct="$iv again"
    elif [ -z "$iv" ] || ver_lt "$iv" "$uv"; then CT_DO=update; ct="${iv:-old} > $uv"
    else CT_DO=none; ct=$iv; fi
    u=$(usb_version); dr_health; DR_STOPPED=
    case "$DRH" in
        absent)
            if mx5dr_present; then DR_DO=add; dr="not installed > $u"; else DR_DO=none; dr='not on this USB'; fi;;
        interrupted)   # a first install cut off: nothing installed has records to keep
            if mx5dr_present; then DR_DO=recover; dr="interrupted > $u"; else DR_DO=none; dr='interrupted, not on USB'; fi;;
        stopped)   # records first: INSTALL refuses, REINSTALL exports them, then installs (and recovers)
            DR_STOPPED=$DRH_WHY; DR_DO=block; dr="$(car_version) stopped"
            if [ "$DRH_WHY" = interrupted ]; then BLOCK='AA DR was cut off while updating.\nUse MORE, TOOLS, REINSTALL\n(it saves AA DR logs first).'
            else BLOCK='AA DR stopped itself.\nUse MORE, TOOLS, REINSTALL\n(it saves AA DR logs first).'; fi
            if [ -n "$force" ]; then
                if mx5dr_present && ! usb_older; then
                    if mx5dr_pending || [ "$DRH_WHY" = interrupted ]; then DR_DO=recover; else DR_DO=repair; fi
                    dr="$(car_version) again"; BLOCK=
                else BLOCK="AA DR has stopped, and this USB\nhas no AA DR $(car_version) or newer\nto install it again."; fi
            fi;;
        legacy)   # before rebaseline.sh: its state cannot be read, so a stop cannot be ruled out
            DR_STOPPED=legacy; DR_DO=block; dr='too old'
            if mx5dr_present && usb_newer; then
                BLOCK='AA DR on this car is too old to\nreport its state. Use MORE, TOOLS,\nREINSTALL (it saves AA DR logs first).'
                [ -z "$force" ] || { DR_DO=update; dr="old > $u"; BLOCK=; }
            else BLOCK='AA DR on this car is too old for\nthis USB.'; fi;;
        notready)
            DR_STOPPED="notready:$DRH_WHY"; DR_DO=block; dr='not ready'
            if mx5dr_present && ! usb_older; then
                BLOCK="AA DR is not ready ($DRH_WHY).\nUse MORE, TOOLS, REINSTALL."
                [ -z "$force" ] || { DR_DO=repair; dr="$(car_version) again"; BLOCK=; }
            else BLOCK="AA DR is not ready ($DRH_WHY).\nIt needs a USB with AA DR\n$(car_version) or newer to repair it."; fi;;
        *)   # match, policy, mismatch: healthy enough to be replaced by a newer copy or registered again
            case "$DRH" in mismatch) DR_DO=register; dr="$(car_version) off";; *) DR_DO=none; dr=$(car_version);; esac
            if ! mx5dr_present; then dr="$dr (not on USB)"
            elif usb_newer; then DR_DO=update; dr="$(car_version) > $u"
            elif usb_older; then dr="$dr (USB older)"
            elif [ -n "$force" ]; then DR_DO=repair; dr="$(car_version) again"
            fi
            # a one-boot trial reports its policy before any stop state: replaced only after its logs
            if [ "$DRH" = policy ] && [ "$DR_DO" != none ]; then
                DR_STOPPED=policy
                if [ -z "$force" ]; then DR_DO=block; BLOCK='AA DR is installed for one boot\nonly. Use MORE, TOOLS, REINSTALL\n(it saves AA DR logs first).'; fi
            fi;;
    esac
    case "$(aa_state)" in
        on) AT_DO=none; at=installed;;
        off) if ! aa_on_stick; then AT_DO=none; at='not on this USB'
             elif [ "$p1" = on ] && [ -n "$iv" ] && ver_lt "$uv" "$iv"; then
                 # adding it turns CMU TUNE off and on again from this stick: never an older one
                 AT_DO=check; at='needs newer USB'
             elif sh "$HERE/aatouch.sh" check > "$OUT" 2>&1 && grep -q '^AA touch can be added' "$OUT"; then
                 AT_DO=add; at='not installed'
             else AT_DO=check; at='cannot be added'; log_block 'aatouch check (plan)' "$OUT"; fi;;
        *) AT_DO=check; at='partly installed';;
    esac
    case "$(dt_state)" in
        on) DT_DO=none; dt=set;;
        off) if dt_on_stick; then DT_DO=add; dt='not set'; else DT_DO=none; dt='not on this USB'; fi;;
        *) DT_DO=check; dt='changed by a tool';;
    esac
    TODO=0; ROWS=
    for c in "CMU TUNE|$ct|$CT_DO" "AA DR|$dr|$DR_DO" "AA TOUCH|$at|$AT_DO" "DRIVE TOUCH|$dt|$DT_DO"; do
        n=${c%%|*}; r=${c#*|}; t=${r%|*}; d=${r##*|}
        case "$d" in add) w=ADD; TODO=$((TODO + 1));; update) w=UPDATE; TODO=$((TODO + 1));;
                     repair|register|recover) w=REPAIR; TODO=$((TODO + 1));; check|block) w=CHECK;; *) w=OK;; esac
        ROWS="$ROWS$(row "$n" "$t" "$w")\n"
    done
    log_line "plan: CT=$CT_DO DR=$DR_DO AT=$AT_DO DT=$DT_DO todo=$TODO block=${BLOCK:+yes}"
}

# AA DR's state, classified in one place for the plan, the snapshot, SAVE LOGS and the last check
# before arming it. Sets DRH and DRH_WHY:
#   absent       not installed, nothing left over
#   interrupted  not installed, a first install was cut off (pending marker or install lock)
#   stopped      installed and stopped (tripped, any runtime_disabled* code), or installed with a
#                cut-off transaction (its --check says "pending" before it looks at a stop marker, so
#                a stop cannot be ruled out); DRH_WHY says which
#   legacy       installed before rebaseline.sh existed (no health to read)
#   notready     installed, --check says something else is wrong (DRH_WHY)
#   mismatch     installed and healthy, registered for other sm files
#   match        installed, registered for these files and running
#   policy       a one-boot trial, not a permanent install
dr_health() {
    DRH_WHY=
    if ! mx5dr_installed; then
        if mx5dr_pending; then DRH=interrupted; else DRH=absent; fi; return 0
    fi
    if mx5dr_pending; then DRH=stopped; DRH_WHY=interrupted; return 0; fi
    if [ ! -f "$REBASE" ]; then DRH=legacy; return 0; fi
    reg_call --check
    case "$reg_rc:$reg_res" in
        0:match) DRH=match;;
        1:unknown:unsupported_policy) DRH=policy;;
        4:*) DRH=mismatch;;
        *:no-result:*) DRH=notready; DRH_WHY=no-result;;   # its tool is broken: trial 1 installs it again
        2:*) DRH=stopped; DRH_WHY=${reg_res#*:}; DRH_WHY=${DRH_WHY:-tripped};;
        *:*runtime_disabled*) DRH=stopped; DRH_WHY=${reg_res#*:};;
        *:*pending*) DRH=stopped; DRH_WHY=interrupted;;   # cut off: a stop cannot be ruled out
        *) DRH=notready; DRH_WHY=${reg_res#*:};;
    esac
}

STEPS=; STEP_N=0; STEP_M=0; DONE_LIST=
lbl() { echo "$1" | tr '_' ' '; }
step_begin() {   # $1 = step; the progress window lists done, current and coming steps
    STEP_N=$((STEP_N + 1)); cur=$1
    list=; for x in $STEPS; do
        case " $DONE_LIST " in *" $x "*) m=x;; *) if [ "$x" = "$cur" ]; then m='>'; else m=' '; fi;; esac
        list="$list[$m] $(lbl "$x")\n"
    done
    show_progress "Installing $STEP_N of $STEP_M\n\n$list\nDo not remove the USB.\nDo not turn the car off."
}
step_done() { DONE_LIST="$DONE_LIST $1"; }

# ---- what the car is, taken from the car itself (never from which branch ran): one line per part
# CMU TUNE: off | on <installed-version> | mixed | foreign; AA DR: none | <version> <registration>;
# AA TOUCH / DRIVE TOUCH: their status scripts' word; sm: the md5 of the two pinned sm files.
snap() {
    s_p1=$(state 'phase1    :')
    case "$s_p1" in on) s_ct="on $(head -n 1 "$BASE/installed-version" 2>/dev/null)";; *) s_ct=$s_p1;; esac
    s_ct="$s_ct, profiler $(field "$(state 'profiler  :')")"
    dr_health
    case "$DRH" in
        absent) s_dr=none;; interrupted) s_dr=interrupted;;
        match|policy|legacy) s_dr="$(car_version) follows";;
        mismatch) s_dr="$(car_version) not-registered";;
        stopped) s_dr="$(car_version) stopped";; *) s_dr="$(car_version) not-ready";;
    esac
    s_keys=; for k in bus_bcm_speed_restriction lvds_speed_restriction; do   # a missing key is "enable"
        v=$(cat "$ROOT/sys/class/nvram/nv-config/keys/$k" 2>/dev/null | tr -d '\r\n'); s_keys="$s_keys ${k%%_*}=${v:-enable}"
    done
    printf 'CMU_TUNE|%s\nAA_DR|%s\nAA_TOUCH|%s\nDRIVE_TOUCH|%s\nsm|%s\n' \
        "$s_ct" "$s_dr" "$(aa_state)" "$(dt_state | cut -d' ' -f1) Common.js=$(sh "$HERE/drivetouch.sh" common 2>/dev/null)$s_keys" "$(sm_sum)"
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
            if ($2 ~ / not-registered$/) print "AA DR does not match the files now\\nand stays off until MORE, TOOLS,\\nREINSTALL."
            else if ($2 ~ / stopped$/) print "AA DR stopped itself. Use MORE,\\nTOOLS, REINSTALL."
            else print "AA DR is not ready now. Use MORE,\\nTOOLS, REINSTALL." }' "$OUT.snap0" "$OUT.snap1")
}

# Any step that fails: back toward the start (CMU TUNE off, AA TOUCH out if this run added it,
# CMU TUNE on again if it was, AA DR registered for the files then in place), then one screen that
# says what differs from the start, taken from the car itself. $1 = step, $2 = why. No restart follows.
step_fail() {
    log_line "install: stopped at $1 ($2)"
    mixed=no
    if [ "$1" != DRIVE_TOUCH ] && { [ "$CT_RAN" = yes ] || [ "$AT_RAN" = yes ]; }; then
        if [ "$CT_RAN" = yes ] || [ "$ct_was" = on ]; then to_original noalign >/dev/null; [ $? = 1 ] && mixed=yes; fi
        if [ "$AT_RAN" = yes ]; then
            sh "$HERE/aatouch.sh" remove > "$OUT" 2>&1; log_block 'aatouch remove' "$OUT"; note_ro
        fi
        if [ "$ct_was" = on ] && [ "$mixed" = no ] && [ "$(state 'phase1    :')" != on ] && ! ct_apply; then
            # it failed again: all the way off (profiler too), or FIX when even that leaves it mixed
            to_original noalign >/dev/null; [ $? = 1 ] && mixed=yes
        fi
    fi
    # AA DR follows whatever files are in place now, if this run changed them (a failed AA DR
    # registration alone is not retried)
    # (a failed alignment is reported by the AA DR line of the screen, from the snapshots)
    if [ "$mixed" = no ] && { [ "$CT_RAN" = yes ] || [ "$AT_RAN" = yes ]; }; then mx5dr_align || :; fi
    compare_to_start
    log_block 'install: compared with the start' "$OUT.snap1"
    if [ -z "$CHANGED" ]; then what='Nothing was changed.'
    else what="Changed from before:\n${CHANGED}These start with the next restart."; fi
    [ -z "$DR_NOTE" ] || what="$what\n$DR_NOTE"
    [ "$mixed" = no ] || what="$what\nCMU TUNE files are mixed: use FIX."
    answer=0
    paused=
    # saving the logs paused AA DR; a restart brings it back only for a copy that was running (one
    # whose state could not be read: legacy, one-boot) and is still installed. A stopped or not-ready
    # one stays off after a restart too, and REINSTALL is how it comes back.
    if [ "${DR_EXPORTED:-no}" = yes ] && mx5dr_installed && ! mx5dr_pending; then
        case "$DR_STOPPED" in
            legacy|policy) paused='AA DR is paused since its logs were\nsaved; a restart turns it back on.\n';;
            *) paused=; what="$what\nAA DR stays off: use REINSTALL.";;
        esac
    fi
    ask_two "Stopped at: $(lbl "$1") ($2)\n\n$what\n${paused}The unit was not restarted.\nLogs: cmutune-touch-log.txt" CLOSE 'SAVE LOGS' || answer=$?
    saved=no; [ "$answer" = 1 ] && { do_save_all; saved=yes; }   # SAVE LOGS asks about a restart itself
    if [ -n "$paused" ] && [ "$saved" = no ] && [ "$mixed" = no ] && [ "$RESTARTED" = 0 ]; then
        answer=0
        ask_two 'AA DR is paused for this drive.\nRestart now to turn it back on?' LATER RESTART || answer=$?
        [ "$answer" = 1 ] && do_restart
    fi
    [ "$mixed" = no ] || do_fix
}

# CMU TUNE phase 1 (and the profiler that guards its first boot) on, as INSTALL always did.
ct_apply() {
    prof_was=$(field "$(state 'profiler  :')")
    if [ "$prof_was" != on ] && ! { run_menu 1 && menu_said 'Profiler on'; }; then
        [ "$(field "$(state 'profiler  :')")" = off ] || run_menu 2 || :
        return 1
    fi
    ok3=no; run_menu 3 && menu_said 'Phase 1 on' && ok3=yes
    [ "$(state 'phase1    :')" = on ] && [ "$ok3" = yes ]
}
# AA DR follows the sm files now in place: installed or updated from the stick (trial 1, which
# registers the current files), or just registered again. Success is judged by the contract
# (installed.txt version= and rebaseline.sh --check), not by trial's wording.
dr_apply() {
    REG_WHY=
    case "$DR_DO" in
        add|update|repair|recover) REG_TOUCHED=1
            # last look before it is armed: it can stop itself at any moment, also during this INSTALL;
            # a stopped one is armed again only after its records were exported in this session
            if [ "${DR_EXPORTED:-no}" != yes ]; then
                dr_health
                # anything that cannot rule out a stop: armed only after an export in this session
                case "$DRH" in stopped|legacy|notready|policy) REG_WHY=stopped_meanwhile; return 1;; esac
            fi
            if mx5dr_pending || { [ "$DR_DO" = recover ] && [ "${DR_RECOVERED:-no}" != yes ]; }; then   # a cut-off transaction: its menu 4 recovers it, then a clean install
                run_trial 4 || :
                if mx5dr_pending; then REG_WHY=recovery_failed; return 1; fi
            fi
            inst_before=$(md5 "$MX5/installed.txt" 2>/dev/null)
            run_trial 1 0
            if [ -f "$REBASE" ] && [ "$(car_version)" = "$(usb_version)" ] &&
               [ "$(md5 "$MX5/installed.txt" 2>/dev/null)" != "$inst_before" ]; then reg_call --check
            else reg_rc=x; reg_res=not_installed; fi
            [ "$reg_rc:$reg_res" = 0:match ] || { REG_WHY=update_failed; FAILED_SUM=$(sm_sum); return 1; };;
        register) mx5dr_rebaseline || return 1;;
        block) REG_WHY=not_ready; return 1;;
        *) if [ "$(sm_sum)" != "$START_SUM" ]; then mx5dr_rebaseline || [ "$REG_WHY" = unsupported_policy ] || return 1; fi;;
    esac
    return 0
}
aa_ok() { note_ro; menu_said "$1"; }   # the AA TOUCH script's last run ($OUT) finished

do_all() {   # $1 = reinstall (TOOLS) or empty (INSTALL)
    # the car may have changed while the screen was open (AA DR can stop itself at any time):
    # plan again from the car as it is now, and refuse what the new plan refuses
    plan "${1:-}"
    if [ -n "$BLOCK" ]; then cannot "$BLOCK"; return 0; fi
    if [ -n "$DR_STOPPED" ] && [ "${DR_EXPORTED:-no}" != yes ]; then
        cannot 'AA DR stopped itself just now.\nUse MORE, TOOLS, REINSTALL\n(it saves AA DR logs first).'; return 0
    fi
    DONE_LIST=; STEP_N=0; CT_RAN=no; AT_RAN=no
    ct_was=$p1   # to_original below sets p1; this keeps what the car had when INSTALL was pressed
    snap > "$OUT.snap0"; log_block 'install: start' "$OUT.snap0"   # what every failure is compared with
    if [ "$DR_DO" = recover ] && ! mx5dr_installed; then
        # AA DR must be able to follow before anything changes: its own menu 4 recovers it first
        run_trial 4 || :
        if mx5dr_pending; then step_fail AA_DR recovery_failed; return 0; fi
        DR_RECOVERED=yes   # dr_apply goes straight to its install
    fi
    STEPS=
    [ "$AT_DO" = add ] && STEPS="$STEPS AA_TOUCH"
    case "$CT_DO" in add|update) STEPS="$STEPS CMU_TUNE";; *) [ "$AT_DO" = add ] && [ "$ct_was" = on ] && STEPS="$STEPS CMU_TUNE";; esac
    STEPS="$STEPS AA_DR"
    [ "$DT_DO" = add ] && STEPS="$STEPS DRIVE_TOUCH"
    STEP_M=$(echo $STEPS | wc -w)
    if [ "$AT_DO" = add ]; then
        step_begin AA_TOUCH
        # everything AA TOUCH would refuse is checked before CMU TUNE is turned off for it
        sh "$HERE/aatouch.sh" check > "$OUT" 2>&1; log_block 'aatouch check' "$OUT"
        if ! grep -q '^AA touch can be added' "$OUT"; then step_fail AA_TOUCH 'cannot be added'; return 0; fi
        if [ "$ct_was" = on ]; then   # CMU TUNE refuses sm files another tool changed: off first
            CT_RAN=yes; to_original noalign >/dev/null
            [ "$(state 'phase1    :')" = off ] || { step_fail AA_TOUCH 'CMU TUNE not off'; return 0; }
        fi
        sh "$HERE/aatouch.sh" install > "$OUT" 2>&1; log_block 'aatouch install' "$OUT"
        if ! aa_ok 'AA touch on'; then step_fail AA_TOUCH failed; return 0; fi
        AT_RAN=yes; step_done AA_TOUCH
    fi
    case " $STEPS " in *' CMU_TUNE '*)
        step_begin CMU_TUNE
        CT_RAN=yes
        if ! ct_apply; then step_fail CMU_TUNE failed; return 0; fi
        step_done CMU_TUNE;;
    esac
    step_begin AA_DR
    if ! dr_apply; then step_fail AA_DR "${REG_WHY:-failed}"; return 0; fi
    step_done AA_DR
    if [ "$REG_WHY" = unsupported_policy ]; then
        note 'AA DR is a one-boot trial, not a\npermanent install, and was not\nupdated for the new files. Arm it\nagain from its own USB if needed.'
    fi
    if [ "$DT_DO" = add ]; then
        step_begin DRIVE_TOUCH
        dt_rc=0; sh "$HERE/drivetouch.sh" install > "$OUT" 2>&1 || dt_rc=$?
        log_block "drivetouch install exit=$dt_rc" "$OUT"; note_ro
        case "$dt_rc" in
            0)  # TouchTune's SafeReboot was accepted: no second request, but watch that it happens
                RESTARTED=1; show_progress 'Done. Restarting...'
                log_line 'touchtune: it requested the restart; watcher armed'
                reboot_watch "$LOG"; return 0;;
            3)  # its SafeReboot reply was lost or refused: a shutdown may already be under way, so
                # give it time before asking again (a second request could cut it short)
                step_done DRIVE_TOUCH; show_progress 'Done. Restarting...'
                sleep "${CMUTUNE_TT_SETTLE:-45}"; do_restart; return 0;;
            *)  step_fail DRIVE_TOUCH failed;;   # the screen shows what TouchTune left, checked again
        esac
        return 0
    fi
    show_progress 'Done. Restarting...'
    do_restart
}

# REMOVE (TOOLS): CMU TUNE and AA DR back to original; AA TOUCH and DRIVE TOUCH stay.
do_remove() {
    answer=0
    ask_two 'Remove CMU TUNE and AA DR?\n\nAA TOUCH and DRIVE TOUCH stay.\nThe unit restarts once.' CANCEL REMOVE || answer=$?
    [ "$answer" = 1 ] || return 0
    dr_removable=no
    if { mx5dr_installed || mx5dr_pending; } && mx5dr_present && ! { mx5dr_installed && usb_older; }; then dr_removable=yes; fi
    if [ "$(state 'phase1    :')" = off ] && [ "$(field "$(state 'profiler  :')")" = off ] && [ "$dr_removable" = no ]; then
        note 'Nothing here can be removed from\nthis USB. Nothing was changed.'; return 0
    fi
    if [ "$dr_removable" = yes ] && mx5dr_installed; then
        dr_health
        case "$DRH" in stopped|legacy|notready|policy)   # its records reach the USB before it is removed
            show_progress 'Saving AA DR logs first...'
            d=$(logs_dir) && mx5dr_export "$d" ||
                { export_failed 'nothing was removed'; return 0; };;
        esac
    fi
    show_progress 'Removing CMU TUNE and AA DR...'
    # AA DR is uninstalled next: no registration for the files in between
    if { mx5dr_installed || mx5dr_pending; } && mx5dr_present && ! { mx5dr_installed && usb_older; }; then to_original noalign
    else to_original; fi; rc=$?
    if [ "$rc" = 1 ]; then do_fix; return 0; fi
    if mx5dr_installed && ! mx5dr_present; then
        if [ "$rc" = 2 ]; then note "CMU TUNE was removed.\nAA DR is not on this USB, so it stays.\n\n$(reg_msg)"
        else note 'CMU TUNE was removed.\nAA DR is not on this USB, so it\nstays installed.'; fi
        show_progress 'Restarting...'; do_restart; return 0
    fi
    if mx5dr_installed && mx5dr_present && usb_older; then
        msg="CMU TUNE was removed.\nAA DR on the car ($(car_version)) is newer than\nthis USB's, so it stays installed."
        if [ "$rc" = 2 ]; then note "$msg\n\n$(reg_msg)"; else note "$msg"; fi
        show_progress 'Restarting...'; do_restart; return 0
    fi
    if { mx5dr_installed || mx5dr_pending; } && mx5dr_present; then
        run_trial 4 || :   # its menu 4 ends with exit 0 whatever happened: judged by what it left
        if mx5dr_installed || mx5dr_pending; then
            note "CMU TUNE was removed.\nAA DR could not be removed.\n\nLogs: cmutune-touch-log.txt"
            show_progress 'Restarting...'; do_restart; return 0
        fi
    fi
    show_progress 'Removed. Restarting...'
    do_restart
}

# An earlier install or removal stopped half way (or an automatic rollback could not finish).
do_fix() {
    [ "$RESTARTED" = 0 ] || return 0   # SAVE LOGS, RESTART on a failure screen already restarts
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

# stdin lines that are not lines of $1 (what a save made: the names after minus those before)
not_in() { awk -v b="$1" 'BEGIN { n = split(b, a, "\n"); for (i = 1; i <= n; i++) seen[a[i]] = 1 } !($0 in seen)'; }

# AA DR's own export (trial 3) into $1/aa-dr; 0 only when this run left a finished archive with its
# .sha256 (its menu 3 ends with exit 0 whatever happened, so the archive is the proof).
mx5dr_export() {
    before=$(ls "$USB"/mx5dr-logs-* 2>/dev/null)
    run_trial 3 || :
    new=$(ls "$USB"/mx5dr-logs-*.tar* 2>/dev/null | grep -v -e '\.sha256$' -e '\.partial' | not_in "$before")
    [ -n "$new" ] && [ "$(echo "$new" | wc -l)" = 1 ] && [ -f "$new.sha256" ] &&
        mkdir -p "$1/aa-dr" && mv "$new" "$new.sha256" "$1/aa-dr/"
}
logs_dir() {   # a new logs-<date> folder on the USB; prints its path
    stamp=$(date +%Y%m%d-%H%M 2>/dev/null); d=$USB/logs-${stamp:-0}
    i=0; while [ -e "$d" ]; do i=$((i + 1)); d=$USB/logs-${stamp:-0}-$i; done
    mkdir -p "$d" && echo "$d"
}

# The export before REMOVE or REINSTALL failed: nothing was removed or installed, but trial 3 may
# already have paused AA DR for this drive (it freezes capture before archiving).
export_failed() {   # $1: what was not done
    answer=0
    ask_two "AA DR logs could not be saved,\nso $1.\n\nAA DR may be paused until the\nunit restarts." LATER RESTART || answer=$?
    [ "$answer" = 1 ] && do_restart
    return 0
}

# SAVE LOGS: CMU TUNE (menu 5) and AA DR (trial 3) into one folder logs-<date>/ on the USB.
# AA DR's export stops it for this drive (its own rule), so a RESTART is offered after.
do_save_all() {
    n=0
    while boot_log_pending && [ "$n" -lt 30 ] && [ "$(uptime_s)" -lt 400 ]; do
        left=$((185 - $(uptime_s))); [ "$left" -ge 10 ] || left=10
        show_progress "Saving logs...\n\nAbout $left s."
        sleep 10; n=$((n + 1))
    done
    dir=$(logs_dir) || { note 'Saving logs did not finish:\nthe USB is not writable.'; return 0; }
    ct=failed; dr=skipped; dr_ran=0
    show_progress 'Saving logs...\n\nCMU TUNE  saving\nAA DR     waiting'
    before=$(ls -d "$USB"/cmutune-logs/save-* 2>/dev/null)
    if run_menu 5 && grep -q 'Copied [0-9]* logs to USB' "$OUT"; then
        # the one folder this save made (menu 5 takes the first free number, not the highest)
        new=$(ls -d "$USB"/cmutune-logs/save-* 2>/dev/null | not_in "$before")
        if [ -n "$new" ] && [ "$(echo "$new" | wc -l)" = 1 ] && mv "$new" "$dir/cmu-tune"; then ct=saved; fi
    fi
    dr_ok_before=no   # a restart brings back only an AA DR that was running
    dr_health; case "$DRH" in match) dr_ok_before=yes;; legacy) dr_ok_before=maybe;; esac
    if mx5dr_installed && mx5dr_present; then
        show_progress "Saving logs...\n\nCMU TUNE  $ct\nAA DR     saving"
        dr_ran=1; dr=failed; mx5dr_export "$dir" && dr=saved
    fi
    sync
    log_line "save: $dir cmu-tune=$ct aa-dr=$dr"
    msg="Logs saved to\n$(basename "$dir")\n\nCMU TUNE  $ct\nAA DR     $dr"
    if [ "$dr_ran" = 1 ] && [ "$dr_ok_before" = maybe ]; then
        answer=0
        ask_two "$msg\n\nIf AA DR was running, it stopped for\nthis drive; a restart turns it back on." LATER RESTART || answer=$?
        [ "$answer" = 1 ] && do_restart
    elif [ "$dr_ran" = 1 ] && [ "$dr_ok_before" = no ]; then
        note "$msg\n\nAA DR was not running and stays so.\nUse MORE, TOOLS, REINSTALL to\nstart it again."
    elif [ "$dr_ran" = 1 ]; then
        answer=0
        ask_two "$msg\n\nAA DR stopped for this drive.\nRestart now to turn it back on." LATER RESTART || answer=$?
        [ "$answer" = 1 ] && do_restart
    else note "$msg"; fi
}

# MORE: CLOSE (leave, nothing changed), SAVE LOGS (from any state), TOOLS (below).
do_more() {
    more_rounds=0
    while [ "$more_rounds" -lt 5 ]; do   # BACK from TOOLS returns here; bounded in case dialogs fail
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
        1) [ "$p1" = on ] || [ "$p1" = off ] || return 0
           answer=0
           ask_two 'Reinstall CMU TUNE and AA DR?\n\nAA DR options go back to their\ndefaults. The unit restarts once.' CANCEL REINSTALL || answer=$?
           [ "$answer" = 1 ] || return 0
           plan reinstall
           if [ -n "$BLOCK" ]; then cannot "$BLOCK"; return 0; fi
           if [ "$TODO" = 0 ]; then note 'Nothing on this USB can be\nreinstalled (the car has the same\nor newer versions). Nothing was\nchanged.'; return 0; fi
           if { [ "$DR_DO" = repair ] || [ "$DR_DO" = recover ] || [ "$DR_DO" = update ]; } && [ -n "$DR_STOPPED" ]; then
               # contract 1: a stopped AA DR's records reach the USB before it is armed again
               show_progress 'Saving AA DR logs first...'
               d=$(logs_dir) && mx5dr_export "$d" ||
                   { export_failed 'AA DR was not installed again'; return 0; }
               DR_EXPORTED=yes
           fi
           do_all reinstall;;
        2) do_remove;;
    esac
    return 0
}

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
        cannot 'This CMU version is not supported.'
        return 0
    fi
    prof=$(field "$(state 'profiler  :')")
    case "$p1:$prof" in
        on:*|off:off) ;;
        off:*) if optional_left_screen || ! ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1; then do_fix; return 0; fi;;
        mixed:*) do_fix; return 0;;
        *) cannot 'Another tool changed the files\nCMU TUNE needs.'; return 0;;
    esac
    if ls "$BASE"/logs/rollback-*.txt >/dev/null 2>&1; then
        if [ "$p1" = off ]; then after_rollback; else do_fix; fi
        return 0
    fi
    rounds=0
    while [ "$rounds" -lt 5 ]; do   # BACK from MORE returns here; bounded in case dialogs fail
        rounds=$((rounds + 1))
        [ "$rounds" = 1 ] && plan   # once: it runs AA DR's guard checks; BACK shows the same plan
        if [ -n "$BLOCK" ]; then cannot "$BLOCK"; return 0; fi
        head="MAZDA CMU TUNE  v$(head -n 1 "$HERE/release.txt" 2>/dev/null || head -n 1 "$HERE/version.txt")\n\n$ROWS\n"
        answer=0
        if [ "$TODO" -gt 0 ]; then
            ask_two "${head}INSTALL does the marked items and\nrestarts the unit once." MORE INSTALL || :
            case "$answer" in 1) do_all; return 0;; 0) do_more || continue; return 0;; *) return 0;; esac
        else
            ask_two "${head}Everything is up to date." MORE 'SAVE LOGS' || :
            case "$answer" in 1) do_save_all; return 0;; 0) do_more || continue; return 0;; *) return 0;; esac
        fi
    done
}

# Screen C: nothing can be installed; nothing changed.
cannot() {
    answer=0
    ask_two "MAZDA CMU TUNE\n\nCannot install:\n$1\n\nNothing was changed. Save logs and\ncheck them on a PC." MORE 'SAVE LOGS' || :
    case "$answer" in 1) do_save_all;; 0) do_more || :;; esac
}

log_line "touch: started $(date 2>/dev/null) uptime=$(uptime_s)"
START_SUM=$(sm_sum)
ROOT_RW_AT_START=no; root_is_rw && ROOT_RW_AT_START=yes
if [ "$NO_DIALOG" = 1 ]; then no_dialog_restore; else main_menu; fi
ensure_registered
ro_report
dismiss   # never leave a progress window behind
rm -f "$OUT" "$OUT.snap0" "$OUT.snap1" "$OUT.err" 2>/dev/null || :
sync 2>/dev/null || :
