#!/bin/sh
# The caller must be able to start SM immediately, even if flash is stalled.
if [ "${1:-}" != --worker ]; then
    ( trap '' HUP; exec /bin/sh "$0" --worker "$@" ) </dev/null >/dev/null 2>&1 &
    exit 0
fi
shift
# On the CMU an ordinary boot needs only ash builtins, before even loading
# common.sh. Fixtures resolve their private copy of the mount links first.
# A receipt of this boot that says the authorization was declined
# (committed=no) means this boot runs the canonical configuration: nothing
# was selected, so nothing is refused or recorded here (adv3 opus-a R2). The
# guard's waa-last keeps its reason.
current_receipt() {
    [ -f "$1" ] && [ ! -L "$1" ] || return 1
    IFS= read -r boot < "$2" || return 1
    committed=
    { IFS= read -r header && IFS= read -r receipt_boot &&
      { IFS= read -r requested; IFS= read -r committed; :; }; } < "$1" || return 1
    [ "$receipt_boot" = "boot_id=$boot" ] && [ "$committed" != committed=no ]
}
if [ -z "${MX5DR_FIXTURE_ROOT:-}" ]; then
    current_receipt /data_persist/mx5-aa-dr/guard/waa-last /proc/sys/kernel/random/boot_id || exit 0
fi
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
trap '' HUP
unset LD_PRELOAD LD_AUDIT
validate_persist
umask 077
state=$persist/waa
guard=$BASE/guard
trial=${1:-}
boot_file=$ROOT/proc/sys/kernel/random/boot_id
if [ -n "$ROOT" ]; then current_receipt "$guard/waa-last" "$boot_file" || exit 0; fi
safe_file() {
    [ -f "$1" ] && [ ! -L "$1" ] && [ "$(stat -c %u "$1")" = 0 ] || return 1
    mode=$(stat -c %a "$1") && [ "$((0$mode & 022))" = 0 ]
}
private() {
    [ -d "$state" ] && [ ! -L "$state" ] || return 1
    case "$(stat -c '%u:%a' "$state")" in 0:700|0:[1-7]700) return 0;; *) return 1;; esac
}
log_refusal() (
    private || return 1
    exec 5<"$state"
    flock -n 5 || return 1
    for log in launch.log launch.log.1; do
        [ ! -L "$state/$log" ] && { [ ! -e "$state/$log" ] || safe_file "$state/$log"; } || return 1
    done
    if [ -f "$state/launch.log" ] && [ "$(wc -c < "$state/launch.log")" -ge 4096 ]; then
        mv -f "$state/launch.log" "$state/launch.log.1" || return 1
    fi
    printf '%s\n' "$1" >> "$state/launch.log" && fsync "$state/launch.log" "$state"
)
refuse() {
    msg="wireless configuration selected but the daemon was not started: $1"
    if ! log_refusal "$msg" && [ ! -L "$BASE" ] && [ -d "$guard" ] && [ ! -L "$guard" ]; then
        tmp=$(mktemp "$guard/.refusal.XXXXXX") && echo "$msg" > "$tmp" &&
            mv -f "$tmp" "$guard/waa-launch-refusal" && fsync "$guard/waa-launch-refusal" "$guard"
    fi
    # No daemon this boot (car boot 109): the startup record says so for this
    # boot (the earlier boot's stayed and SAVE LOGS and the touch status read
    # it), and its stock log segments are kept as the daemon keeps them (the
    # first 900 s were lost). Once per boot, never beside a running daemon or
    # a stop, the keeper until a stop marker.
    case "$once:$1" in
        yes:daemon_busy|yes:stop_in_progress|yes:*startup_record) ;;
        yes:*)
            startup=$guard/waa-startup
            if [ ! -L "$BASE" ] && [ -d "$guard" ] && [ ! -L "$guard" ] && [ ! -L "$startup" ] &&
               { [ ! -e "$startup" ] || safe_file "$startup"; }; then
                tmp=$(mktemp "$guard/.startup.XXXXXX") &&
                    printf 'boot=%s refused\nfailed=launch_%s\n' "$boot" "$1" > "$tmp" &&
                    mv -f "$tmp" "$startup" && fsync "$startup" "$guard"
            fi
            [ ! -x "$BASE/waa/waa-daemon" ] ||
                WAA_STATE="$ROOT/data_persist/waa" exec "$BASE/waa/waa-daemon" --oem-keep;;
    esac
    exit 1
}
once=no
private || refuse state_directory
mkdir "$ROOT/tmp/mx5dr-waa-once" 2>/dev/null || refuse already_attempted
once=yes
case "$trial" in /tmp/mx5dr-trial-??????/sm.conf) ;; *) refuse trial_path;; esac
suffix=${trial#/tmp/mx5dr-trial-}
case "${suffix%/sm.conf}" in *[!a-zA-Z0-9]*) refuse trial_path;; esac
valid_boot_id "$boot" || refuse boot_id
policy() {
    private || refuse state_directory
    # Only this boot's stop fence refuses. The cross-boot bt-fail and
    # disable-next-start of v1.6.13 and earlier stay as evidence (owner
    # 2026-12-05: wireless starts on every boot).
    [ ! -e "$state/daemon.stop" ] && [ ! -L "$state/daemon.stop" ] || refuse daemon.stop
    for name in state lock launch.lock; do
        [ ! -L "$state/$name" ] && { [ ! -e "$state/$name" ] || safe_file "$state/$name"; } || refuse "unsafe_$name"
    done
    for name in waa-last last-boot persist-state persist waa-prepare; do
        safe_file "$guard/$name" || refuse "$name"
    done
    [ ! -L "$BASE" ] && [ ! -L "$guard" ] || refuse guard_directory
    for file in "$guard/bt-fail" "$BASE/logs/bt-fail" "$BASE/pending"; do
        [ ! -e "$file" ] && [ ! -L "$file" ] || refuse product_fence
    done
    [ "$(stat -c %s "$guard/waa-last")" -le 256 ] || refuse receipt
    if ! printf '%s\n' mx5dr-waa-v1 "boot_id=$boot" requested=yes committed=yes reason=ok "trial=$trial" |
        cmp -s - "$guard/waa-last"; then
        reason=$(sed -n '5s/^reason=//p' "$guard/waa-last")
        [ "${#reason}" -le 64 ] || refuse receipt
        case "$reason" in ''|*[!a-z0-9_:]*) refuse receipt;; esac
        printf '%s\n' mx5dr-waa-v1 "boot_id=$boot" requested=yes committed=no "reason=$reason" trial=none |
            cmp -s - "$guard/waa-last" && refuse "guard_$reason"
        refuse receipt
    fi
    if [ -e "$guard/last-decision" ] || [ -L "$guard/last-decision" ]; then
        safe_file "$guard/last-decision" || refuse last_decision
        if awk -v line="boot_id=$boot" '$0==line{found=1} END{exit !found}' "$guard/last-decision"; then
            refuse selection_superseded
        fi
    fi
    cmp -s "$boot_file" "$guard/last-boot" || refuse last_boot
    printf '%s\n' mx5dr-waa-prepare-v1 prepared=yes reason=ok | cmp -s - "$guard/waa-prepare" || refuse preparation
    awk -v b="attempt_boot=$boot" -v t="attempt_trial=$trial" '
        NR==1 && $0=="mx5dr-persist-state-v2"{ok++}
        $0==b && NR==8{ok++} $0==t && NR==10{ok++} NR==14 && $0=="tripped=no"{ok++}
        END{exit !(NR==14 && ok==4)}' "$guard/persist-state" || refuse attempt
    [ ! -e "$BASE/logs/disable-next-start" ] && [ ! -L "$BASE/logs/disable-next-start" ] || refuse product_disabled
}
# Compare bytes: argv containing spaces, an extra argument, or a missing
# final NUL cannot compare equal. Every live instance of each OEM exe must
# carry the expected argv. Two can be live at once: the stock SM (system(),
# posix_spawn) and bds fork children that keep the parent's exe and argv
# until their exec; refusing the second one lost wireless on car boot 109.
argv_is() { printf '%s\000' "$@" | cmp -s - "$proc/cmdline"; }
# OEM processes are found by their executable, never by comm: the stock SM
# names its main thread "[SM]MainThread" and bds "BdsMainThread" (car process
# listings; the VM kept "bds"). Kernel threads and exited or unreadable
# entries have no readable exe link and are skipped. /proc/[0-9]* lists only
# thread-group leaders. A replaced binary reads "<path> (deleted)": refused.
# This poll runs every 2 s in every wireless start while the CMU's first CPU
# has no idle time (fable-a C): only entries whose argv starts like the SM or
# bds with its first option (the shell's own read of the first 12 bytes, no
# process; it drops the NULs, so "/jci/sm/sm" "-f" reads "/jci/sm/sm-") get
# the readlink of their executable, which then decides exactly as before. The
# "-" matters: the car runs 53 to 78 stock services as "/jci/sm/sm_svclauncher
# -l <name>" (its process listings), which a bare "/jci/sm/sm*" let through.
observe() {
    sm=0; bds=0
    for proc in "$ROOT"/proc/[0-9]*; do
        first=
        IFS= read -r -n 12 first 2>/dev/null < "$proc/cmdline" || :
        case "$first" in /jci/sm/sm-*|/jci/bds/bds*|bds-*) ;; *) continue;; esac
        exe=$(readlink "$proc/exe" 2>/dev/null) || continue
        case "$exe" in
            '/jci/sm/sm (deleted)') refuse sm_executable;;
            '/jci/bds/bds (deleted)') refuse bds_executable;;
            /jci/sm/sm)
                if ! argv_is /jci/sm/sm -f "$trial" -e /tmp/smevents.txt; then
                    # A fork child may have exited or exec'd sm_svclauncher
                    # between the exe and cmdline reads.
                    case "$(readlink "$proc/exe" 2>/dev/null)" in
                        /jci/sm/sm) refuse sm_argv;;
                        '/jci/sm/sm (deleted)') refuse sm_executable;;
                        *) continue;;
                    esac
                fi
                sm=1;;   # a second one is the SM's own fork before its exec (car boot 109)
            /jci/bds/bds)
                for argv0 in /jci/bds/bds bds; do
                    if argv_is "$argv0" -interface dbus -configFilePath "$WAA_XML"; then bds=1; break; fi
                    argv_is "$argv0" -interface dbus && refuse bds_stock
                    argv_is "$argv0" -interface dbus -configFilePath "$BT_XML" && refuse bds_imu
                    argv_is "$argv0" -interface dbus -wcp && refuse bds_wcp
                done
                [ "$bds" = 1 ] || refuse bds_unknown;;
        esac
    done
    [ "$sm:$bds" = 1:1 ]
}
policy
# In owner captures BDS reaches STARTED 28-33 s after SM. Poll for 90 s.
limit=90
if [ -n "$ROOT" ]; then limit=${MX5DR_FIXTURE_LAUNCH_WAIT:-90}; fi
elapsed=0
while ! observe; do
    [ "$elapsed" -lt "$limit" ] || refuse "wait_sm_${sm}_bds_${bds}"
    sleep 2
    elapsed=$((elapsed+2))
done
# stop_waa takes the same gate to publish its fence. The daemon closes fd 8
# after acquiring its lifetime lock, covering the exec-to-storage_open gap.
# A redirection failure on ash's special builtin exec terminates the shell.
# Open on the enclosing group so an I/O error reaches the refusal logger.
{ exec 8>&3; } 3>>"$state/launch.lock" || refuse launch_lock
flock -n 8 || refuse stop_in_progress
safe_file "$guard/lock" || refuse guard_lock
{ exec 6<&3; } 3<"$guard/lock" || refuse guard_lock
# The guard holds its lock only for one command (confirm about 90 s after the
# selection, a menu action): wait for it, bounded, instead of losing the boot.
waited=0
until flock -n 6; do
    [ "$waited" -lt 30 ] || refuse guard_busy
    sleep 1
    waited=$((waited+1))
done
# status runs the guard's canonical manifest and persist-state parsers, plus
# the same wireless payload verification used by waa-check at installation.
status=$("$guard/mx5dr-guard" status) || refuse guard_status
for field in verify=ok persist=enabled selected_this_boot=yes last_decision=none waa_state=ok waa_inputs=ok waa_this_boot=yes:ok; do
    printf '%s\n' "$status" | awk -v field="$field" '$0==field{n++} END{exit !(n==1)}' || refuse "${field%%=*}"
done
imu=$(printf '%s\n' "$status" | awk -F= '$1=="bt_this_boot"{print $2}')
case "$imu" in no:off) [ -e "$BASE/bt-off" ] || refuse imu_enabled;;
    no:not_installed) ;; *) refuse imu_decision;; esac
[ -x "$BASE/waa/waa-daemon" ] && [ -x "$BASE/waa/ap/ap.sh" ] || refuse payload_mode
observe || refuse process_exited
if [ -e "$state/lock" ]; then
    ( exec 7<"$state/lock"; flock -n 7 ) || refuse daemon_busy
fi
policy
# This single record lives alongside the selection receipt so a failure in
# the daemon's private storage cannot hide it. Only the startup error paths
# append to fd 4. Loader/exec failures leave the synced boot marker alone.
startup=$guard/waa-startup
[ ! -L "$startup" ] && { [ ! -e "$startup" ] || safe_file "$startup"; } || refuse unsafe_startup_record
{ exec 4>&3; } 3>"$startup" || refuse startup_record
printf 'boot=%s launching\n' "$boot" >&4 && fsync "$startup" "$guard" || refuse startup_record
export WAA_STARTUP_FD=4
export WAA_STATE="$ROOT/data_persist/waa" WAA_BDS_XML="$WAA_XML" WAA_AP="$ROOT/data_persist/mx5-aa-dr/waa/ap/ap.sh" WAA_LAUNCH_GATE=8
exec "$BASE/waa/waa-daemon"
