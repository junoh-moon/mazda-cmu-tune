# shellcheck shell=sh
# cmu-tune common functions (BusyBox 1.19 ash on the CMU; also runs on a host fixture).
# CMUTUNE_ROOT points at a fixture root on the host; empty on the car.

ROOT=${CMUTUNE_ROOT:-}
BASE=$ROOT/data_persist/cmu-tune
MOUNT_LOCK=$ROOT/tmp/.mx5dr-mount.lock   # shared with mazda-aa-dr's installer menus
REMOUNTED=''
REPLACED_FILES=''
LOCKED=0
MOUNT_CMD=mount; [ -z "$ROOT" ] || MOUNT_CMD=${CMUTUNE_MOUNT:-}   # fixture: only a fake one

say() { echo "$*"; }

finish_mounts() {
    rc=0
    if [ -n "$REMOUNTED" ]; then
        sync || rc=1
        for mp in $REMOUNTED; do
            # A writer can be just about to close. Retry once before inspecting holders.
            "$MOUNT_CMD" -o remount,ro "$mp" 2>/dev/null && continue
            sleep 1; sync
            fm_error=$(LC_ALL=C "$MOUNT_CMD" -o remount,ro "$mp" 2>&1) && continue
            fm_expected=0
            fm_holders=$(deleted_open "$mp") && fm_expected=1
            case "${CMUTUNE_INSTALL_RO:-0}:$fm_expected:$mp:$fm_error" in
                1:1:/:*'Device or resource busy')
                    echo "READ-ONLY RESTORE PENDING: $mp";;
                *) [ -z "$fm_error" ] || printf '%s\n' "$fm_error"
                   echo "READ-ONLY RESTORE FAILED: $mp"; rc=1;;
            esac
            [ -z "$fm_holders" ] || printf '%s\n' "$fm_holders"
        done
        REMOUNTED=''
    fi
    REPLACED_FILES=''
    return $rc
}

# Why a filesystem cannot go read-only: files deleted while still in use (e.g. a replaced library
# a process still has open or mapped: the stock MMUI maps libjciuiasystem.so, which item noradio
# replaces, until the restart). Lists every /proc/<pid>/fd link and every /proc/<pid>/maps path
# that ends in "(deleted)" and lies on mount point $1 (longest matching mount point in
# /proc/mounts), with pid and comm. Success requires at least one holder and all of them
# holding files this run replaced. SYSV shared-memory mappings do not belong to the flash root.
deleted_open() {
    {
    for do_fd in "$ROOT"/proc/[0-9]*/fd/*; do
        do_l=$(readlink "$do_fd" 2>/dev/null) || continue
        case "$do_l" in /*' (deleted)') ;; *) continue;; esac
        do_pid=${do_fd#"$ROOT"/proc/}; do_pid=${do_pid%%/*}
        printf '%s\t%s\t%s\n' "$do_pid" "$(cat "$ROOT/proc/$do_pid/comm" 2>/dev/null || echo '?')" "$do_l"
    done
    for do_m in "$ROOT"/proc/[0-9]*/maps; do   # a mapping keeps the old file without an fd
        [ -r "$do_m" ] || continue
        do_pid=${do_m#"$ROOT"/proc/}; do_pid=${do_pid%%/*}
        sed -n '/^[^ ]* [^ ]* [^ ]* 00:[[:xdigit:]][[:xdigit:]]* [^ ]* *\/SYSV[[:xdigit:]][[:xdigit:]]* (deleted)$/d
                s/^[^ ]* [^ ]* [^ ]* [^ ]* [^ ]* *\(\/.* (deleted)\)$/\1/p' "$do_m" 2>/dev/null | sort -u |
            while read -r do_l; do
                printf '%s\t%s\t%s\n' "$do_pid" "$(cat "$ROOT/proc/$do_pid/comm" 2>/dev/null || echo '?')" "$do_l"
            done
    done
    } | awk -v mp="$1" -v mounts="$ROOT/proc/mounts" -v replaced="$REPLACED_FILES" '
        BEGIN {
            FS = "\t"
            while ((getline l < mounts) > 0) { split(l, f, " "); m[f[2]] = 1 }
            n = split(replaced, names, "\n")
            for (i = 1; i <= n; i++) changed[names[i]] = 1
        }
        function on(p, t) { return t == "/" || p == t || index(p, t "/") == 1 }
        { p = $3; sub(/ \(deleted\)$/, "", p)
          best = ""; for (t in m) if (on(p, t) && length(t) > length(best)) best = t
          if (best == "") best = "/"
          if (best == mp) {
              print "  open deleted file: pid=" $1 " comm=" $2 " " $3
              seen = 1
              if (!(p in changed)) unexpected = 1
          }
        }
        END { exit !(seen && !unexpected) }'
}

# Restart the CMU the stock way: SafeReboot on the system service bus turns screen and sound
# off, saves settings, stops the services and commits NVRAM before it resets. Its 100 only
# means accepted (a reset thread started), so a detached watcher in its own session (it
# survives our shell being stopped) runs /sbin/reboot if the unit is still up SAFE_REBOOT_WAIT s
# later: a save step that fails leaves the stock path screen-off for good. dbus-send missing,
# failing, silent or a refusal: /sbin/reboot at once. 109 = a shutdown is already under way:
# nothing more. $1 = log file for the watcher (it writes after we return); what happens now
# goes to stdout. On the host fixture nothing restarts; a fake $ROOT/usr/bin/dbus-send drives
# the decision. Returns 1 only when /sbin/reboot itself failed.
SAFE_REBOOT_WAIT=${CMUTUNE_REBOOT_WAIT:-120}
DBUS_WAIT=${CMUTUNE_DBUS_WAIT:-15}
hard_reboot() {
    echo "reboot: $1; /sbin/reboot"
    sync
    if [ -n "$ROOT" ]; then echo 'fixture: reboot skipped'; return 0; fi
    /sbin/reboot
}
# A detached watcher in its own session: /sbin/reboot if the unit is still up SAFE_REBOOT_WAIT s
# from now. For an accepted SafeReboot, ours or one another installer (TouchTune) requested.
# $1 = log file. 8 and 9 (touch screen lock, shared mount lock) are not held by the watcher.
reboot_watch() {
    # shellcheck disable=SC2016
    rw_cmd='sleep "$1"; echo "reboot: still up $1 s after SafeReboot; /sbin/reboot" >> "$2"; sync
        if [ -n "$3" ]; then echo "fixture: reboot skipped" >> "$2"; else /sbin/reboot; fi'
    if command -v setsid > /dev/null 2>&1; then
        setsid sh -c "$rw_cmd" cmutune-reboot-watch "$SAFE_REBOOT_WAIT" "${1:-/dev/null}" "$ROOT" < /dev/null > /dev/null 2>&1 8>&- 9>&- &
    else
        nohup sh -c "$rw_cmd" cmutune-reboot-watch "$SAFE_REBOOT_WAIT" "${1:-/dev/null}" "$ROOT" < /dev/null > /dev/null 2>&1 8>&- 9>&- &
    fi
}
safe_reboot() {
    sr_log=${1:-/dev/null}; sr_bin=$ROOT/usr/bin/dbus-send; sr_out=$ROOT/tmp/cmutune.sr.$$
    sync
    [ -x "$sr_bin" ] || { hard_reboot 'dbus-send missing'; return; }
    rm -f "$sr_out" "$sr_out.pid" "$sr_out.rc" "$sr_out.rc.new"
    # dbus-send in the background, polled, so a bus that never answers cannot hang us
    (
        "$sr_bin" --address=unix:path=/tmp/dbus_service_socket --dest=com.jci.blm.system \
            --type=method_call --print-reply --reply-timeout=10000 \
            /com/jci/blm/system com.jci.blmsystem.Interface.SafeReboot > "$sr_out" 2>&1 &
        echo $! > "$sr_out.pid"
        wait $!
        echo $? > "$sr_out.rc.new" && mv -f "$sr_out.rc.new" "$sr_out.rc"
    ) &
    sr_sub=$!
    sr_n=0
    while [ ! -f "$sr_out.rc" ] && [ "$sr_n" -lt "$DBUS_WAIT" ]; do sleep 1; sr_n=$((sr_n + 1)); done
    if [ ! -f "$sr_out.rc" ]; then
        sr_p=$(cat "$sr_out.pid" 2>/dev/null)
        # our own dbus-send; KILL, as a stuck one may ignore TERM and the wait below needs it gone
        case "$sr_p" in ''|*[!0-9]*) ;; *) kill -9 "$sr_p" 2>/dev/null;; esac
        wait "$sr_sub" 2>/dev/null
        rm -f "$sr_out" "$sr_out.pid" "$sr_out.rc" "$sr_out.rc.new"
        hard_reboot "SafeReboot gave no answer in $DBUS_WAIT s"; return
    fi
    wait "$sr_sub" 2>/dev/null
    sr_rc=$(cat "$sr_out.rc")
    sr_val=$(awk '$1 == "int32" {print $2; exit}' "$sr_out")
    sr_err=$(head -n 1 "$sr_out" | cut -c1-120)
    rm -f "$sr_out" "$sr_out.pid" "$sr_out.rc"
    if [ "$sr_rc" != 0 ] || [ -z "$sr_val" ]; then
        hard_reboot "SafeReboot call failed (exit $sr_rc: $sr_err)"; return
    fi
    case "$sr_val" in
        100)
            echo "reboot: SafeReboot accepted; /sbin/reboot after $SAFE_REBOOT_WAIT s if still up"
            reboot_watch "$sr_log"
            return 0;;
        109) echo 'reboot: a shutdown is already under way (SafeReboot 109); nothing more'; return 0;;
        *) hard_reboot "SafeReboot refused ($sr_val)";;
    esac
}

fail() {
    echo "FAIL: $*"
    finish_mounts
    exit 1
}

md5() { md5sum "$1" 2>/dev/null | cut -d' ' -f1; }

lock_mounts() {
    [ "$LOCKED" = 0 ] || return 0
    [ -d "$ROOT/tmp" ] || fail 'no /tmp'
    if [ ! -e "$MOUNT_LOCK" ]; then (umask 077; : > "$MOUNT_LOCK") 2>/dev/null || :; fi
    [ -f "$MOUNT_LOCK" ] && [ ! -L "$MOUNT_LOCK" ] || fail 'mount lock is not a regular file'
    exec 9<> "$MOUNT_LOCK"
    flock -n 9 || fail 'another installer menu is active'
    LOCKED=1
}

# Make the root filesystem writable for the duration of the command (car only; a host fixture
# remounts nothing unless the test supplies a fake mount command and $ROOT/proc/mounts).
root_rw() {
    lock_mounts
    [ -n "$MOUNT_CMD" ] || return 0
    opts=$(awk '$2=="/" {o=$4} END {print o}' "$ROOT/proc/mounts" 2>/dev/null)
    case ",$opts," in
        *,ro,*) "$MOUNT_CMD" -o remount,rw / || fail 'cannot remount / read-write'; REMOUNTED="/ $REMOUNTED";;
    esac
}

check_firmware() {
    v=$ROOT/jci/version.ini
    grep -q '^JCI_SW_VER="MAZ_CMU-150_74.00.324"' "$v" 2>/dev/null &&
    grep -q '^JCI_SW_FLAVOR="cmu150_NA"' "$v" &&
    grep -q '^JCI_SW_VER_PATCH="A"' "$v"
}


# A failed step prints one FAIL line and returns 1 (callers decide); fail() above exits.
err() { echo "FAIL: $*"; return 1; }

# manifest line: <item> <target path> <recipe kind: sm | text> <recipe file in recipes/>
# (three more kinds change no file content: "link", "hide" and "setting", see their _state functions;
# kind "bin" replaces a few bytes of a stock binary in one or more places, see bin_edit;
# kind "trim" cuts a pinned prefix of a stock file, kind "copy" copies another stock file, see
# trim_edit and copy_edit)
# Nothing OEM-derived is shipped: each target is edited on the car by car/smedit.awk or
# car/textedit.awk from its recipe. What was done is recorded per target in $BASE/applied/*.rec:
#   line 1: md5 of the original (also kept as the backup file)
#   then one or more "<md5 we wrote> <md5 of the recipe that made it>" lines; the last is current
#   (a new line is added before an update swaps the file, so a crash in between is still ours).
manifest_lines() { grep -v '^#' "$HERE/manifest.txt" | awk -v i="$1" '$1==i'; }
# The boot videos (kinds trim and copy) lose bytes that nothing on the car can give back, and REMOVE of
# a release before 1.6.19, which does not know them, deletes $BASE: their backup and record live in $VIDEO.
VIDEO=$ROOT/data_persist/cmu-tune-video
backup_name() {
    case "$1" in /jci/resources/*.ivf) bn_d=$VIDEO;; *) bn_d=$BASE/backup;; esac
    echo "$bn_d/$(echo "$1" | sed 's#^/##; s#/#__#g').orig"
}
rec_name() {
    case "$1" in /jci/resources/*.ivf) bn_d=$VIDEO;; *) bn_d=$BASE/applied;; esac
    echo "$bn_d/$(echo "$1" | sed 's#^/##; s#/#__#g').rec"
}

# Our record for $1: sets r_orig, r_new (the md5 the file has now if it is ours, else the latest)
# and r_recipe; returns 1 when the file is not ours. Installs by 0.1.x-0.3.0 (whole-file payloads,
# no record) are recognised from legacy.txt, but only with the matching backup as proof; such a
# file without its backup is foreign (refused), never "original". legacy.txt lists every file
# those releases could write: they were built only from this car's export (cmu-20261025) and the
# stock rootfs, and each release wrote exactly these bytes; any other content was not written by
# them and is treated as the car's own file.
read_rec() {
    r_orig=; r_new=; r_recipe=; rr_cur=$(md5 "$ROOT$1"); rr_f=$(rec_name "$1")
    if [ -f "$rr_f" ]; then
        r_orig=$(head -n 1 "$rr_f")
        rr_line=$(sed 1d "$rr_f" | awk -v c="$rr_cur" '$1==c {m=$0} {l=$0} END {print (m != "" ? m : l)}')
        r_new=${rr_line%% *}; r_recipe=${rr_line#* }
        [ -n "$r_orig" ] && [ -n "$r_new" ] && return 0
    fi
    r_orig=; r_new=; r_recipe=; rr_legacy=0
    # An older REMOVE can leave the warning hidden without a record, with or
    # without its backup. Recognize only the exact reversible camera edit.
    # A status query never writes; item_precheck runs bin_adopt before restore.
    if [ "$1" = /jci/nativegui/svcjcinativegui.so ] && [ -n "$rr_cur" ] && [ ! -f "$rr_f" ]; then
        r_orig=$(awk -v cur="$rr_cur" '$1=="md5" && $3==cur {print $2; exit}' "$HERE/recipes/camwarn.bin" 2>/dev/null)
        if [ -n "$r_orig" ]; then r_new=$rr_cur; r_recipe=legacy; return 0; fi
    fi
    rr_b=$(backup_name "$1"); rr_bm=$(md5 "$rr_b")
    if [ "${rr_b%/*}" = "$VIDEO" ] && [ -n "$rr_bm" ]; then   # record lost: both md5s pinned in the recipe prove it
        rr_f=$HERE/recipes/$(awk -v t="$1" '$2 == t {print $4; exit}' "$HERE/manifest.txt" 2>/dev/null)
        if [ "$(awk '$1 == "md5" {print $2, $3}' "$rr_f" 2>/dev/null)" = "$rr_bm $rr_cur" ]; then
            r_orig=$rr_bm; r_new=$rr_cur; r_recipe=$(md5 "$rr_f"); return 0
        fi
    fi
    rr_when=$(awk -v t="$1" '$2==t {print ($1=="profiler" ? "profiler" : "phase1"); exit}' "$HERE/manifest.txt" 2>/dev/null)
    # an earlier install (any release) still labelled installed, with its backup, but the file is
    # neither that backup nor anything we know we wrote: changed by another tool
    if [ -n "$rr_bm" ] && [ "$rr_cur" != "$rr_bm" ] && legacy_installed "$rr_when"; then rr_legacy=1; fi
    legacy_pairs > "$ROOT/tmp/cmutune.l.$$" 2>/dev/null
    while read -r rr_t rr_o rr_n rr_when; do
        [ "$rr_t" = "$1" ] || continue
        if [ "$rr_cur" = "$rr_n" ]; then
            rr_legacy=1
            [ "$rr_bm" = "$rr_o" ] || continue
            r_orig=$rr_o; r_new=$rr_n; r_recipe=legacy; break
        fi
        # an old release's install still in place (its label says so, its original backup is
        # there) but the file is neither that original nor what it wrote: changed by another tool
        if [ "$rr_bm" = "$rr_o" ] && [ "$rr_cur" != "$rr_o" ] && legacy_installed "$rr_when"; then rr_legacy=1; fi
    done < "$ROOT/tmp/cmutune.l.$$"
    rm -f "$ROOT/tmp/cmutune.l.$$"
    [ -n "$r_new" ]
}
# What 0.1.x-0.3.0 wrote: legacy.txt (shipped) plus the runtime manifest the old release left on
# the car ("<item> <target> <orig> <new> <file>"; install_runtime keeps it as legacy-manifest.txt
# before the new manifest replaces it).
legacy_pairs() {
    [ ! -f "$HERE/legacy.txt" ] || cat "$HERE/legacy.txt"
    # the kept copy, and the runtime manifest itself while it is still the old format
    for lm in "$BASE/legacy-manifest.txt" "$BASE/manifest.txt"; do
        [ ! -f "$lm" ] ||
            awk '!/^#/ && NF == 5 && $3 ~ /^[0-9a-f]+$/ && length($3) == 32 {print $2, $3, $4, ($1 == "profiler" ? "profiler" : "phase1")}' "$lm"
    done
}
# Did a 0.1.x-0.3.0 release leave this kind of item installed? (they kept only a label)
legacy_installed() {
    case "$1" in
        phase1) [ "$(cat "$BASE/state" 2>/dev/null)" = phase1 ];;
        profiler) [ -f "$BASE/state" ];;
        *) false;;
    esac
}
# fs = on | off | foreign for one target (r_* set as read_rec does; no subshell, callers use them)
file_state_set() {
    if read_rec "$1"; then
        if [ "$rr_cur" = "$r_new" ]; then fs=on
        elif [ "$rr_cur" = "$r_orig" ]; then fs=off
        else fs=foreign; fi
    elif [ "$rr_legacy" = 1 ]; then fs=foreign
    else
        fs=off
        # an unrecorded file is the stock original only if the package ships its stock md5 and the
        # file still has it (review 2026-12-09 round 2 F4); any other bytes are another tool's
        fs_sh=$(stock_hash "$1")
        [ -z "$fs_sh" ] || [ "$fs_sh" = "$rr_cur" ] || fs=foreign
    fi
}
file_state() { file_state_set "$1"; echo "$fs"; }
write_rec() {   # path orig "new recipe"...   (atomic)
    wr_f=$(rec_name "$1"); shift
    mkdir -p "${wr_f%/*}" && printf '%s\n' "$@" > "$wr_f.new" && mv -f "$wr_f.new" "$wr_f" && sync
}

# Link targets (manifest kind "link"; the recipe column is what the link points to): a symbolic
# link this tool adds to the root filesystem (the Meters app folder). on = our link, off = nothing
# at the path, foreign = anything else there (never touched).
link_state() {
    if [ -L "$ROOT$1" ]; then
        if [ "$(readlink "$ROOT$1")" = "$2" ]; then echo on; else echo foreign; fi
    elif [ -e "$ROOT$1" ]; then echo foreign
    else echo off; fi
}
# Hidden files (manifest kind "hide"; the recipe column is "<new name>:<md5>"): a stock file this
# tool renames inside its own folder so that the firmware no longer loads it. Nothing is copied
# or edited, so there is no backup and no record. off = the stock name holds the pinned file and
# the new name is free, on = the reverse, foreign = anything else (never touched).
hide_name() { echo "$ROOT${1%/*}/${2%%:*}"; }
hide_state() {
    hs_n=$(hide_name "$1" "$2"); hs_sum=${2#*:}
    if [ -f "$ROOT$1" ] && [ ! -L "$ROOT$1" ] && [ ! -e "$hs_n" ] && [ ! -L "$hs_n" ] &&
        [ "$(md5 "$ROOT$1")" = "$hs_sum" ]; then echo off
    elif [ ! -e "$ROOT$1" ] && [ ! -L "$ROOT$1" ] && [ -f "$hs_n" ] && [ ! -L "$hs_n" ] &&
        [ "$(md5 "$hs_n")" = "$hs_sum" ]; then echo on
    else echo foreign; fi
}
# One value of the stock settings service (manifest kind "setting"; the target column is the key,
# the recipe column "<stock value>:<our value>"): item btfast. No file of the car is edited and
# there is no backup file: the stock value is in the manifest row and in our record, which is
# written before the value changes ("<stock value>", then "<our value> <item>").
# The value is read and changed only by the packaged tool (car/btfast-set.c), which asks the running
# service; it runs from $BASE, where item_on puts it, only while it has its pinned md5.
# No record = off, and the service is not asked. With a record: on = our value, foreign = another
# value (never touched), mixed = ours, but not known to be restored: no answer, no intact tool in
# $BASE, or the stock value. That one may be only in the service's memory (off cut before its
# flush) and be lost with the next start; only setting_off, after a confirmed flush, removes the
# record. Reading the state writes nothing; only on and off put the tool there.
SETTING_TOOL=$BASE/btfast-set
SETTING_LIB=/jci/lib/libjcisettings.so   # the client library the tool calls: stock-md5.txt pins it
SETTING_USER=/jci/bca/svcjcibca.so       # the reader the value was examined for; pinned too, for on
setting_pinned() {   # folder holding the tool and its md5; the installed copy must also be executable
    setting_bytes "$1" && { [ "$1" != "$BASE" ] || [ -x "$SETTING_TOOL" ]; }
}
setting_bytes() {
    sp_pin=$(cat "$1/btfast-set.md5" 2>/dev/null)
    [ "${#sp_pin}" = 32 ] && [ ! -L "$1/btfast-set" ] && [ "$(md5 "$1/btfast-set")" = "$sp_pin" ]
}
setting_mode() {   # the installed tool with its pinned bytes but no execute permission: put that back
    setting_bytes "$BASE" || return 1
    [ -x "$SETTING_TOOL" ] || { lock_mounts; chmod 0755 "$SETTING_TOOL" 2>/dev/null && sync; }
    setting_pinned "$BASE"
}
setting_store() {   # the stick's tool into $BASE; what is there already may be another version
    [ "$HERE" != "$BASE" ] && setting_pinned "$HERE" || return 1
    lock_mounts
    ! { setting_pinned "$BASE" && cmp -s "$HERE/btfast-set.md5" "$SETTING_TOOL.md5"; } || return 0
    { mkdir -p "$BASE" && cp "$HERE/btfast-set" "$SETTING_TOOL.new" && chmod 0755 "$SETTING_TOOL.new" &&
      cp "$HERE/btfast-set.md5" "$SETTING_TOOL.md5.new" && sync && mv -f "$SETTING_TOOL.new" "$SETTING_TOOL" &&
      mv -f "$SETTING_TOOL.md5.new" "$SETTING_TOOL.md5" && sync; } 2>/dev/null && setting_pinned "$BASE"
}
setting_drop() { rm -f "$SETTING_TOOL" "$SETTING_TOOL.new" "$SETTING_TOOL.md5" "$SETTING_TOOL.md5.new"; }
setting_ask() {   # get | on | off: stock, ours or other:N; nothing when there is no answer or it failed
    setting_pinned "$BASE" || return 0
    LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib "$SETTING_TOOL" "$1" 2>/dev/null | sed -n 's/^btfast=//p'
}
# Until the service answers, at most about $1 s (at boot it starts after stage_1.sh, so after boot.sh)
setting_wait() {
    setting_mode   # a tool that cannot run would never answer
    read -r sw_t _ < /proc/uptime; sw_end=$((${sw_t%%.*} + $1))
    while [ -z "$(setting_ask get)" ]; do
        read -r sw_t _ < /proc/uptime
        [ "${sw_t%%.*}" -lt "$sw_end" ] || return 1
        sleep 1
    done
}
setting_state() {   # key
    [ -f "$(rec_name "$1")" ] || { echo off; return 0; }
    case "$(setting_ask get)" in ours) echo on;; other:*) echo foreign;; *) echo mixed;; esac
}
setting_stock() {   # path: the car's file is the stock one the package names
    ss_h=$(stock_hash "$1")
    [ -n "$ss_h" ] && [ "$(md5 "$ROOT$1")" = "$ss_h" ] || err "$1 is not the pinned stock file; nothing done"
}
setting_precheck_on() {   # key
    check_firmware || { err 'firmware is not NA 74.00.324A; nothing done'; return 1; }
    setting_stock "$SETTING_LIB" && setting_stock "$SETTING_USER" || return 1
    setting_store || { err 'the btfast tool is missing or damaged; nothing done'; return 1; }
    setting_wait 5
    sc_v=$(setting_ask get)
    case "$sc_v" in
        stock|ours) return 0;;
        other:*) err "$1 is ${sc_v#other:}, not the stock value; nothing done";;
        *) err 'the settings service does not answer; nothing done';;
    esac
    [ -f "$(rec_name "$1")" ] || setting_drop
    return 1
}
setting_on() {   # item key stock:ours (after item_precheck)
    lock_mounts
    so_had=no; [ ! -f "$(rec_name "$2")" ] || [ "$sc_v" != ours ] || so_had=yes
    write_rec "$2" "${3%%:*}" "${3#*:} $1" || { err "cannot record $2; nothing done"; return 1; }
    if [ "$(setting_ask on)" = ours ]; then
        sync
        if [ "$so_had" = yes ]; then say "$1: already on"; else say "on : $2"; fi
        return 0
    fi
    # it was ours before this run: a failed reapply is no reason to turn it off
    [ "$sc_v" != ours ] || { err "$1: not confirmed again; left as it was"; return 1; }
    # not confirmed: back to the stock value; without an answer the record stays (state mixed)
    if setting_off "$2" > /dev/null; then err "$1: not turned on; the stock value is in place"
    else err "$1: not turned on and the stock value is not confirmed (state $(item_state "$1"))"; fi
    return 1
}
setting_off() {   # key [retry]: only for undoing an isolated change during failed INSTALL
    lock_mounts
    [ -f "$(rec_name "$1")" ] || { setting_drop; say "$1: already off"; return 0; }
    setting_stock "$SETTING_LIB" || return 1
    setting_mode || setting_store ||
        { err 'the btfast tool is missing or damaged; the stock value is not confirmed'; return 1; }
    so_v=$(setting_ask off)
    if [ -z "$so_v" ] && [ "${2:-}" = retry ]; then
        # The client reads before writing and flushes even an already-stock value.
        say 'btfast: no reply during rollback; retrying off once'
        so_v=$(setting_ask off)
    fi
    case "$so_v" in
        stock) sync; rm -f "$(rec_name "$1")" && setting_drop && sync && say "off: $1"; return;;
        other:*) err "$1 is ${so_v#other:}: changed by another tool; left as it is";;
        *) err 'the settings service does not answer; the stock value is not confirmed';;
    esac
    return 1
}
target_state() {   # path kind recipe
    case "$2" in
        setting) setting_state "$1";;
        link) link_state "$1" "$3";;
        hide) hide_state "$1" "$3";;
        *) file_state "$1";;
    esac
}

# The Meters folder is replaced by two renames (install_runtime). If that was interrupted,
# $BASE/meters is missing: put back the new copy when it is complete (.complete is written last),
# else the old one. Called at boot and before every install.
meters_recover() {
    [ ! -d "$BASE/meters" ] || return 0
    if [ -f "$BASE/meters.new/.complete" ]; then mv "$BASE/meters.new" "$BASE/meters" && echo 'meters: interrupted update finished'
    elif [ -d "$BASE/meters.old" ]; then mv "$BASE/meters.old" "$BASE/meters" && echo 'meters: interrupted update undone'
    fi
}

# Stop this boot's Meters daemon (car only): after "meters off" its page is gone, and before an
# update replaces its folder. Only a process whose command line is our daemon is signalled; it
# saves its learned values on SIGTERM. The new copy starts with the next boot.
meters_stop() {
    [ -z "$ROOT" ] || return 0
    ms_pid=$(cat /tmp/cmumetersd.pid 2>/dev/null)
    case "$ms_pid" in ''|*[!0-9]*) return 0;; esac
    tr '\000' ' ' < "/proc/$ms_pid/cmdline" 2>/dev/null | grep -q '/meters/cmumetersd' || return 0
    kill "$ms_pid" 2>/dev/null || :
}

# Something started from $BASE runs: boot.sh, the profiler, the Meters daemon. They write its
# logs, so nothing there is final (or may be deleted) until a restart has ended them.
ours_running() {   # [e]: the pattern does not match this grep's own command line
    cat "$ROOT"/proc/[0-9]*/cmdline 2>/dev/null | tr '\000' ' ' | grep -q '/data_persist/cmu-tun[e]/'
}

# State of one item: on | off | mixed | foreign.
# mixed is only ever left by this tool (every file is original or ours) and is recoverable with
# item_off; foreign means another tool changed a file since we wrote it, and nothing is touched.
item_state() {
    on=0; off=0; other=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
    while read -r _ path kind recipe; do
        case "$(target_state "$path" "$kind" "$recipe")" in on) on=$((on+1));; off) off=$((off+1));;
            mixed) on=$((on+1)); off=$((off+1));; *) other=$((other+1));; esac
    done < "$ROOT/tmp/cmutune.m.$$"
    rm -f "$ROOT/tmp/cmutune.m.$$"
    if [ "$other" -gt 0 ]; then echo foreign
    elif [ "$on" -gt 0 ] && [ "$off" -gt 0 ]; then echo mixed
    elif [ "$on" -gt 0 ]; then echo on
    else echo off; fi
}

# Whether the car's own manifest ($BASE/manifest.txt, the copy the installed release wrote) has
# every file row of $1 applied and recorded. The USB's manifest lists what a new release would
# write; the car's is what the installed one wrote, so an install or removal that did not finish
# fails here. A missing manifest (nothing of ours installed), no rows for $1, or any row not on:
# no (sets mc_rc).
manifest_core_on() {
    mc_rc=1
    [ -f "$BASE/manifest.txt" ] || return 1
    grep -v '^#' "$BASE/manifest.txt" | awk -v i="$1" '$1 == i && NF == 4' > "$ROOT/tmp/cmutune.c.$$"
    while read -r _ path kind recipe; do
        mc_rc=0
        file_state_set "$path"
        [ "$fs" = on ] || { mc_rc=1; break; }
    done < "$ROOT/tmp/cmutune.c.$$"
    rm -f "$ROOT/tmp/cmutune.c.$$"
    return "$mc_rc"
}

# The stock md5 of a target that the package ships (stock-md5.txt, written with the package): the
# only proof that an unrecorded file is the stock original. Empty when there is none for $1.
stock_hash() { awk -v t="$1" '$1 == t {print $2; exit}' "$HERE/stock-md5.txt" 2>/dev/null; }

# Whether every target an item leaves off is stock that the installed release never touched (no
# applied record): a newer manifest carries more files than the car's installed release wrote, so
# "phase 1 on" installs them like any update. An off link or hide needs the record machinery and
# anything not on or off is foreign or mixed: none of those are. Sets ro_rc (0 = yes). [item]
recordless_off() {
    manifest_lines "$1" > "$ROOT/tmp/cmutune.r.$$"
    ro_rc=0
    while read -r _ path kind recipe; do
        file_state_set "$path"
        case "$fs" in
            on) ;;
            off) case "$kind" in link|hide) ro_rc=1;; *) [ ! -f "$(rec_name "$path")" ] || ro_rc=1;; esac;;
            *) ro_rc=1;;
        esac
        [ "$ro_rc" = 0 ] || break
    done < "$ROOT/tmp/cmutune.r.$$"
    rm -f "$ROOT/tmp/cmutune.r.$$"
    return "$ro_rc"
}

# Binary edit (recipe kind "bin"). Recipe lines (comments and empty lines aside):
#   <offset> <old hex> <new hex>      one per place to change (1 to 16 bytes each), then
#   md5 <md5 of the stock file> <md5 of the result>
# $2 (the stock file; only read) is copied to $3 (must not exist) with the bytes at each offset
# replaced. $3 stays only when $2 had the pinned md5, every place held its old bytes and the
# result has the pinned md5; nothing else is written. The reason for a refusal is printed.
bin_edit() {   # recipe in out
    be_in=$2; be_out=$3; be_n=0
    [ ! -e "$be_out" ] && [ ! -L "$be_out" ] || { echo "output exists: $be_out"; return 1; }
    be_s=$(awk '$1 == "md5" {print $2}' "$1" 2>/dev/null); be_r=$(awk '$1 == "md5" {print $3}' "$1" 2>/dev/null)
    case "$be_s$be_r" in *[!0-9a-f]*) echo 'bad bin recipe'; return 1;; esac
    [ "${#be_s}" = 32 ] && [ "${#be_r}" = 32 ] || { echo 'bad bin recipe'; return 1; }
    [ "$(md5 "$be_in")" = "$be_s" ] || { echo 'not the pinned stock file'; return 1; }
    while read -r be_a be_b be_c be_d; do   # first every place is checked, nothing is written yet
        case "$be_a" in ''|'#'*) continue;; esac
        if [ "$be_a" = md5 ]; then [ -z "$be_d" ] || { echo 'bad bin recipe'; return 1; }; continue; fi
        [ -z "$be_d" ] || { echo 'bad bin recipe'; return 1; }
        case "$be_a" in *[!0-9]*) echo 'bad offset'; return 1;; esac
        case "$be_b$be_c" in ''|*[!0-9a-f]*) echo 'bad bytes'; return 1;; esac
        be_l=$((${#be_b} / 2))
        [ "$be_l" -ge 1 ] && [ "$be_l" -le 16 ] && [ "${#be_b}" = "$((be_l * 2))" ] && [ "${#be_c}" = "${#be_b}" ] ||
            { echo 'bad bytes'; return 1; }
        be_have=$(dd if="$be_in" bs=1 skip="$be_a" count="$be_l" 2>/dev/null | od -An -tx1 | tr -d ' \n')
        [ "$be_have" = "$be_b" ] || { echo "bytes at $be_a are $be_have, not $be_b"; return 1; }
        be_n=$((be_n + 1))
    done < "$1"
    [ "$be_n" -ge 1 ] || { echo 'bad bin recipe'; return 1; }
    cp "$be_in" "$be_out" 2>/dev/null || { rm -f "$be_out"; echo 'cannot copy'; return 1; }
    while read -r be_a be_b be_c be_d; do
        case "$be_a" in ''|'#'*|md5) continue;; esac
        be_esc=''; be_x=$be_c
        while [ -n "$be_x" ]; do   # two hex digits at a time -> \ooo for printf
            be_h=${be_x%"${be_x#??}"}; be_x=${be_x#??}
            be_esc="$be_esc\\$(printf '%03o' "$((0x$be_h))")"
        done
        # shellcheck disable=SC2059
        printf "$be_esc" | dd of="$be_out" bs=1 seek="$be_a" count="$((${#be_c} / 2))" conv=notrunc 2>/dev/null ||
            { rm -f "$be_out"; echo 'write failed'; return 1; }
    done < "$1"
    [ "$(md5 "$be_out")" = "$be_r" ] || { rm -f "$be_out"; echo 'result differs from the pinned md5'; return 1; }
}

# Trimmed copy (item uiprobe Zoom: stock TranLogo.ivf to its 1 s prefix). Recipe lines:
#   size <bytes>
#   md5 <md5 of the stock file> <md5 of the result>
# The suffix is cut with head -c; the pinned md5 proves the exact stock frame boundary.
trim_edit() {   # recipe in out
    tr_r=$1; tr_in=$2; tr_out=$3
    [ ! -e "$tr_out" ] && [ ! -L "$tr_out" ] || { echo "output exists: $tr_out"; return 1; }
    tr_sz=$(awk '$1 == "size" {print $2}' "$tr_r" 2>/dev/null)
    tr_s=$(awk '$1 == "md5" {print $2}' "$tr_r" 2>/dev/null)
    tr_n=$(awk '$1 == "md5" {print $3}' "$tr_r" 2>/dev/null)
    case "$tr_sz" in ''|*[!0-9]*) echo 'bad trim recipe'; return 1;; esac
    case "$tr_s$tr_n" in *[!0-9a-f]*) echo 'bad trim recipe'; return 1;; esac
    [ "${#tr_s}" = 32 ] && [ "${#tr_n}" = 32 ] || { echo 'bad trim recipe'; return 1; }
    [ "$(md5 "$tr_in")" = "$tr_s" ] || { echo 'not the pinned stock file'; return 1; }
    head -c "$tr_sz" "$tr_in" > "$tr_out" 2>/dev/null || { rm -f "$tr_out"; echo 'write failed'; return 1; }
    [ "$(($(wc -c < "$tr_out")))" = "$tr_sz" ] && [ "$(md5 "$tr_out")" = "$tr_n" ] ||
        { rm -f "$tr_out"; echo 'result differs from the pinned md5'; return 1; }
}

# Copied stock file (item uiprobe Zoom: newLoopLogo.ivf from stock LoopLogo.ivf). Recipe lines:
#   source <path relative to the root>
#   md5 <md5 of the target's stock file> <md5 of the source/result>
copy_edit() {   # recipe in out [root]
    cp_r=$1; cp_in=$2; cp_out=$3; cp_root=${4:-$ROOT}
    [ ! -e "$cp_out" ] && [ ! -L "$cp_out" ] || { echo "output exists: $cp_out"; return 1; }
    cp_src=$(awk '$1 == "source" {print $2}' "$cp_r" 2>/dev/null)
    cp_s=$(awk '$1 == "md5" {print $2}' "$cp_r" 2>/dev/null)
    cp_n=$(awk '$1 == "md5" {print $3}' "$cp_r" 2>/dev/null)
    case "$cp_src" in /*) ;; *) echo 'bad copy source'; return 1;; esac
    case "$cp_s$cp_n" in *[!0-9a-f]*) echo 'bad copy recipe'; return 1;; esac
    [ "${#cp_s}" = 32 ] && [ "${#cp_n}" = 32 ] || { echo 'bad copy recipe'; return 1; }
    [ "$(md5 "$cp_in")" = "$cp_s" ] || { echo 'not the pinned stock file'; return 1; }
    [ -f "$cp_root$cp_src" ] && [ "$(md5 "$cp_root$cp_src")" = "$cp_n" ] || { echo 'source differs from the pinned md5'; return 1; }
    cat "$cp_root$cp_src" > "$cp_out" 2>/dev/null || { rm -f "$cp_out"; echo 'write failed'; return 1; }
    [ "$(md5 "$cp_out")" = "$cp_n" ] || { rm -f "$cp_out"; echo 'result differs from the pinned md5'; return 1; }
}

# Grown copy (item radio's module; patches/wl12xx_diag.py). Recipe lines (comments, empty lines aside):
#   md5 <md5 of the stock file> <md5 of the result>     size <stock size> <result size>
#   blob <md5 of our bytes file> <its size>
#   stock <offset> <length> | ours <offset> <length> | zero <n>     appended to the result in order
#   put <offset> <old hex> <new hex>     then 1 to 16 bytes of the result replaced, old bytes checked
# $3 (the stock file) and $2 (our bytes) are only read; $4 (must not exist) stays only when both
# have their pinned md5, every place held its old bytes and the result has the pinned md5 and size.
grow_edit() {   # recipe ours in out
    ge_r=$1; ge_b=$2; ge_in=$3; ge_out=$4; ge_t=$4.tmp
    [ ! -e "$ge_out" ] && [ ! -L "$ge_out" ] || { echo "output exists: $ge_out"; return 1; }
    ge_p=$(awk '$1 == "md5" || $1 == "size" || $1 == "blob" {printf "%s %s ", $2, $3}' "$ge_r" 2>/dev/null)
    set -- $ge_p
    [ "$#" = 6 ] || { echo 'bad grow recipe'; return 1; }
    case "$1$2$5" in *[!0-9a-f]*) echo 'bad grow recipe'; return 1;; esac
    case "$3$4$6" in *[!0-9]*) echo 'bad grow recipe'; return 1;; esac
    [ "$(md5 "$ge_in")" = "$1" ] && [ "$(($(wc -c < "$ge_in")))" = "$3" ] || { echo 'not the pinned stock file'; return 1; }
    [ "$(md5 "$ge_b")" = "$5" ] && [ "$(($(wc -c < "$ge_b")))" = "$6" ] || { echo 'not the pinned bytes of ours'; return 1; }
    ge_md5=$2; ge_size=$4
    rm -f "$ge_t"; : > "$ge_t" || { echo 'cannot write'; return 1; }
    while read -r ge_a ge_x ge_y ge_z; do
        case "$ge_a" in
            stock|ours)
                case "$ge_x$ge_y" in ''|*[!0-9]*) rm -f "$ge_t"; echo 'bad grow recipe'; return 1;; esac
                [ -n "$ge_y" ] && [ -z "$ge_z" ] || { rm -f "$ge_t"; echo 'bad grow recipe'; return 1; }
                if [ "$ge_a" = stock ]; then ge_s=$ge_in; else ge_s=$ge_b; fi
                # dd with the largest block (up to 4 KiB) that divides both: BusyBox 1.19's "tail -c +N"
                # reads from the wrong place in a file this size (stock wl12xx.ko at 167961: other bytes)
                ge_bs=4096
                while [ "$((ge_x % ge_bs))" != 0 ] || [ "$((ge_y % ge_bs))" != 0 ]; do ge_bs=$((ge_bs / 2)); done
                dd if="$ge_s" bs="$ge_bs" skip="$((ge_x / ge_bs))" count="$((ge_y / ge_bs))" 2>/dev/null >> "$ge_t" ||
                    { rm -f "$ge_t"; echo 'write failed'; return 1; };;
            zero)
                case "$ge_x" in ''|*[!0-9]*) rm -f "$ge_t"; echo 'bad grow recipe'; return 1;; esac
                head -c "$ge_x" /dev/zero >> "$ge_t" || { rm -f "$ge_t"; echo 'write failed'; return 1; };;
            put|md5|size|blob|''|'#'*) ;;
            *) rm -f "$ge_t"; echo 'bad grow recipe'; return 1;;
        esac
    done < "$ge_r"
    [ "$(($(wc -c < "$ge_t")))" = "$ge_size" ] || { rm -f "$ge_t"; echo 'result is not the pinned size'; return 1; }
    while read -r ge_a ge_x ge_y ge_z ge_w; do   # every place first, nothing written yet
        [ "$ge_a" = put ] || continue
        case "$ge_x" in ''|*[!0-9]*) rm -f "$ge_t"; echo 'bad offset'; return 1;; esac
        case "$ge_y$ge_z" in ''|*[!0-9a-f]*) rm -f "$ge_t"; echo 'bad bytes'; return 1;; esac
        ge_l=$((${#ge_y} / 2))
        [ -z "$ge_w" ] && [ "$ge_l" -ge 1 ] && [ "$ge_l" -le 16 ] && [ "${#ge_y}" = "$((ge_l * 2))" ] && [ "${#ge_z}" = "${#ge_y}" ] ||
            { rm -f "$ge_t"; echo 'bad bytes'; return 1; }
        ge_have=$(dd if="$ge_t" bs=1 skip="$ge_x" count="$ge_l" 2>/dev/null | od -An -tx1 | tr -d ' \n')
        [ "$ge_have" = "$ge_y" ] || { rm -f "$ge_t"; echo "bytes at $ge_x are $ge_have, not $ge_y"; return 1; }
    done < "$ge_r"
    while read -r ge_a ge_x ge_y ge_z; do
        [ "$ge_a" = put ] || continue
        ge_esc=''; ge_h=$ge_z
        while [ -n "$ge_h" ]; do   # two hex digits at a time -> \ooo for printf
            ge_c=${ge_h%"${ge_h#??}"}; ge_h=${ge_h#??}
            ge_esc="$ge_esc\\$(printf '%03o' "$((0x$ge_c))")"
        done
        # shellcheck disable=SC2059
        printf "$ge_esc" | dd of="$ge_t" bs=1 seek="$ge_x" count="$((${#ge_z} / 2))" conv=notrunc 2>/dev/null ||
            { rm -f "$ge_t"; echo 'write failed'; return 1; }
    done < "$ge_r"
    [ "$(md5 "$ge_t")" = "$ge_md5" ] || { rm -f "$ge_t"; echo 'result differs from the pinned md5'; return 1; }
    mv -f "$ge_t" "$ge_out" || { rm -f "$ge_t"; echo 'write failed'; return 1; }
}

# A bin target that carries exactly our edit but has no record: an older stick's REMOVE deleted
# the records and backups under $BASE and left the file as it was (that release did not know
# the item). The original is rebuilt from the file by the reverse edit (both md5s are pinned in
# the recipe) and kept as the backup, with a record, so that the item reads "on" again and
# item_off can put the original back. Only $BASE is written. Quiet when there is nothing to do.
bin_adopt() {   # path recipe-file
    [ ! -f "$(rec_name "$1")" ] || return 0
    ba_s=$(awk '$1 == "md5" {print $2}' "$2" 2>/dev/null); ba_r=$(awk '$1 == "md5" {print $3}' "$2" 2>/dev/null)
    [ -n "$ba_r" ] && [ "$(md5 "$ROOT$1")" = "$ba_r" ] || return 0
    ba_b=$(backup_name "$1"); ba_t=$ROOT/tmp/cmutune.ba.$$
    awk '/^#/ || NF == 0 {next} $1 == "md5" {print "md5", $3, $2; next} {print $1, $3, $2}' "$2" > "$ba_t" || return 0
    mkdir -p "$BASE/backup" && rm -f "$ba_b.tmp" && bin_edit "$ba_t" "$ROOT$1" "$ba_b.tmp" > /dev/null 2>&1 &&
        mv -f "$ba_b.tmp" "$ba_b" && write_rec "$1" "$ba_s" "$ba_r $(md5 "$2")" &&
        say "adopted: $1 carries our edit without a record; original rebuilt"
    rm -f "$ba_t" "$ba_b.tmp"
}

# $1 kind, $2 recipe, $3 input, $4 output. A text input must end with a newline. 1 on any refusal
# (the editor's reason is printed).
apply_recipe() {
    ae=$ROOT/tmp/cmutune.e.$$
    [ -f "$3" ] && [ -r "$3" ] && [ -s "$3" ] || { err "cannot read $3"; return 1; }
    case "$1" in
        bin|trim|copy) ;;
        *) [ -z "$(tail -c 1 "$3")" ] || { err "$3 does not end with a newline"; return 1; } ;;
    esac
    case "$1" in
        bin) rm -f "$4"; bin_edit "$2" "$3" "$4" > "$ae" 2>&1;;   # $4: a temporary name of ours
        trim) rm -f "$4"; trim_edit "$2" "$3" "$4" > "$ae" 2>&1;;
        copy) rm -f "$4"; copy_edit "$2" "$3" "$4" "$ROOT" > "$ae" 2>&1;;
        sm) awk -v RECIPE="$2" -f "$HERE/smedit.awk" "$3" "$3" > "$4" 2> "$ae" &&
            awk -v MODE=check -v RECIPE="$2" -f "$HERE/smedit.awk" "$4" 2>> "$ae";;
        text) awk -v RECIPE="$2" -f "$HERE/textedit.awk" "$3" > "$4" 2> "$ae";;
        *) echo "unknown recipe kind $1" > "$ae"; false;;
    esac
    ar_rc=$?
    grep -v '^smedit: [0-9]* edits$' "$ae" 2>/dev/null | sed 's/^/  /'
    rm -f "$ae"
    [ "$ar_rc" = 0 ] || { rm -f "$4"; return 1; }
}

# Write $2 over $ROOT$1 atomically (mode and owner kept) and verify md5 $3, but only while the
# target still has md5 $4 (rechecked right before the rename, so a concurrent edit by another
# tool is never overwritten). Already $3: nothing to do. Returns 1 on failure.
put_file() {
    [ "$(md5 "$ROOT$1")" != "$3" ] || return 0
    [ "$(md5 "$ROOT$1")" = "$4" ] || { err "unexpected content: $1"; return 1; }
    [ "$(md5 "$2")" = "$3" ] || err "bad source for $1" || return 1
    stage="$ROOT$1.cmutune-new"
    rm -f "$stage"
    # cp -p keeps the original mode and owner; the content is then overwritten in place.
    { cp -p "$ROOT$1" "$stage" && cat "$2" > "$stage"; } 2>/dev/null || { rm -f "$stage"; err "cannot stage $1"; return 1; }
    [ "$(md5 "$stage")" = "$3" ] || { rm -f "$stage"; err "staged copy differs: $1"; return 1; }
    sync
    [ "$(md5 "$ROOT$1")" = "$4" ] || { rm -f "$stage"; err "concurrent edit: $1"; return 1; }
    mv -f "$stage" "$ROOT$1" 2>/dev/null || { rm -f "$stage"; err "cannot replace $1"; return 1; }
    REPLACED_FILES="$REPLACED_FILES$1
"
    sync
    [ "$(md5 "$ROOT$1")" = "$3" ] || err "verify after replace failed: $1"
}

# Is target $1 ours with the current recipe ($2 = its md5)?
up_to_date() { file_state_set "$1"; [ "$fs" = on ] && [ "$r_recipe" = "$2" ]; }

# Check everything an item change needs before the first file is touched ($2 = on | off):
# no foreign file; on: every recipe applies (to the file, or for an update to its original);
# off: every backup present and intact. Returns 1 if not.
item_precheck() {
    manifest_lines "$1" > "$ROOT/tmp/cmutune.p.$$"
    while read -r _ path kind recipe; do
        [ "$kind" != bin ] || bin_adopt "$path" "$HERE/recipes/$recipe"
    done < "$ROOT/tmp/cmutune.p.$$"
    rm -f "$ROOT/tmp/cmutune.p.$$"
    st=$(item_state "$1")
    [ "$st" != foreign ] || { err "$1: a target was changed by another tool; nothing done"; return 1; }
    pc_rc=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.p.$$"
    while read -r _ path kind recipe; do
        if [ "$kind" = setting ]; then
            [ "$2" = off ] || setting_precheck_on "$path" || { pc_rc=1; break; }
            continue
        fi
        [ "$kind" != hide ] || continue   # foreign is refused above; either way it is one rename
        if [ "$kind" = link ]; then   # foreign is refused above; on needs what it points to
            if [ "$2" = on ] && [ ! -d "$ROOT$recipe" ]; then err "missing $recipe; nothing done"; pc_rc=1; break; fi
            continue
        fi
        if [ "$2" = on ]; then
            rmd5=$(md5 "$HERE/recipes/$recipe")
            [ -n "$rmd5" ] || { err "missing recipe $recipe; nothing done"; pc_rc=1; break; }
            ! up_to_date "$path" "$rmd5" || continue
            src=$ROOT$path
            if [ "$fs" = on ]; then   # update (up_to_date set fs): the new recipe goes on the original
                src=$(backup_name "$path")
                [ "$(md5 "$src")" = "$r_orig" ] || { err "backup missing or changed: $path; nothing done"; pc_rc=1; break; }
            fi
            apply_recipe "$kind" "$HERE/recipes/$recipe" "$src" "$ROOT/tmp/cmutune.dry.$$" ||
                { err "recipe $recipe does not fit $path; nothing done"; pc_rc=1; break; }
            rm -f "$ROOT/tmp/cmutune.dry.$$"
        else
            file_state_set "$path"; [ "$fs" = on ] || continue
            b=$(backup_name "$path")
            [ -f "$b" ] && [ "$(md5 "$b")" = "$r_orig" ] || { err "backup missing or changed: $path; nothing done"; pc_rc=1; break; }
        fi
    done < "$ROOT/tmp/cmutune.p.$$"
    rm -f "$ROOT/tmp/cmutune.p.$$"
    return $pc_rc
}

# Item radio (patches/radio_select.py): besides its two script edits, CMU TUNE keeps in $RADIO the
# selector the edited start_wifi.sh runs (car/radio-pick, as $RADIO/pick), the diagnostic module made
# on the car and the admission record. item_on and item_off call these, so every caller (menu,
# rollback in boot.sh) keeps the order: the record goes first (disarmed: every later boot is stock),
# the payload is then removed independently of any foreign script. The record survives an update (its debts
# and a retirement stay). Explicit REINSTALL grants a fresh budget.
RADIO=$BASE/radio
RADIO_STOCK=/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko
RADIO_FW=/lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin
RADIO_UPDATES=/lib/firmware/updates
RADIO_VERSION=/lib/firmware/3.0.35
RADIO_ACTIVE=/var/run/cmutune-radio-fw/active
# Only the temporary off/on during INSTALL carries the admission history across
# radio_clean. Rename on the same filesystem so a cut can resume either move.
RADIO_SAVED=$BASE/radio-before-touch
radio_move_history() {
    rh_from=$1; rh_to=$2; shift 2
    [ ! -L "$rh_from" ] && [ ! -L "$rh_to" ] && mkdir -p "$rh_to" || return 1
    for rh_name do
        [ -e "$rh_from/$rh_name" ] || [ -L "$rh_from/$rh_name" ] || continue
        mv -f "$rh_from/$rh_name" "$rh_to/$rh_name" || return 1
    done
}
radio_disarm() {
    if [ "${radio_keep_history:-}" != yes ] && [ -d "$RADIO_SAVED" ]; then
        rm -rf "$RADIO_SAVED" && sync || return 1
    fi
    [ -d "$RADIO" ] && [ ! -L "$RADIO" ] || return 0
    # Remove rename sources first. A delayed worker cannot re-arm a
    # partially removed installation after the last state is gone.
    rm -f "$RADIO/prepared.new" "$RADIO/prepared" "$RADIO/initializing.new" "$RADIO/state.new" || return 1
    if [ "${radio_keep_history:-}" = yes ]; then
        radio_move_history "$RADIO" "$RADIO_SAVED" state initializing confirm want start-ready || return 1
    else
        rm -f "$RADIO/initializing" "$RADIO/state" "$RADIO/start-ready" || return 1
    fi
    sync
}
# May also run after AA DR joined the previous daemon on an update.
radio_clear_want() {
    rc_state=$ROOT/data_persist/waa
    if [ -d "$rc_state" ] && [ ! -L "$rc_state" ]; then
        rm -f "$rc_state/radio-arm" "$rc_state/radio-arm-retired" \
            "$rc_state/.radio-arm.new" "$rc_state/.radio-arm-retired.new" || return 1
    fi
    if [ -d "$RADIO" ] && [ ! -L "$RADIO" ]; then
        rm -f "$RADIO/want.seed" "$RADIO/.want.new" "$RADIO/want" || return 1
    fi
    sync
}
radio_sync_file() {
    if command -v fsync >/dev/null 2>&1; then fsync "$1"; else sync; fi
}
radio_store_native() {
    [ -f "$HERE/radio-native" ] && [ ! -L "$HERE/radio-native" ] &&
        IFS= read -r rn_pin < "$HERE/radio-native.md5" || return 1
    case "$rn_pin" in *[!0-9a-f]*) return 1;; esac
    [ "${#rn_pin}" = 32 ] &&
        cp "$HERE/radio-native" "$RADIO/pick-native.new" &&
        rn_sum=$(md5sum "$RADIO/pick-native.new") && [ "${rn_sum%% *}" = "$rn_pin" ] &&
        chmod 0755 "$RADIO/pick-native.new" && radio_sync_file "$RADIO/pick-native.new" &&
        mv -f "$RADIO/pick-native.new" "$RADIO/pick-native" && radio_sync_file "$RADIO"
}
radio_on() {
    [ ! -L "$RADIO" ] && mkdir -p "$RADIO" && chmod 0700 "$RADIO" || return 1
    # Invalidate the previous optional binary before publishing a new dispatcher.
    rm -f "$RADIO/pick-native" "$RADIO/pick-native.new" && radio_sync_file "$RADIO" || return 1
    # Revoke the old selector's inputs before attempting any optional copy.
    # The stock-only package never interprets recipes left on a reused stick.
    if ! radio_clear_want || ! radio_clean_images; then
        echo 'WARN: radio: previous firmware cleanup pending'
        return 1
    fi
    { cp "$HERE/radio-pick" "$RADIO/pick.new" &&
      chmod 0755 "$RADIO/pick.new" && mv -f "$RADIO/pick.new" "$RADIO/pick" && sync; } 2>/dev/null ||
        { rm -f "$RADIO/pick.new"; echo 'WARN: radio: selector not installed'; return 0; }
    if ! radio_store_native; then
        rm -f "$RADIO/pick-native.new" "$RADIO/pick-native" && radio_sync_file "$RADIO" || return 1
        echo 'WARN: radio: using shell selector'
    fi
    if [ -d "$RADIO_SAVED" ]; then
        # Publish diagnostic state last. A previous install may have saved want.
        [ ! -L "$RADIO_SAVED" ] && rm -f "$RADIO_SAVED/want" &&
            radio_move_history "$RADIO_SAVED" "$RADIO" initializing confirm start-ready state &&
            rmdir "$RADIO_SAVED" && sync ||
            { echo 'WARN: radio: cannot restore Wi-Fi admission history'; return 0; }
    fi
    # the diagnostic module, made here from this car's own stock module; then the admission record
    # (new, or its two pins updated: debts and a retirement stay). Failing: every boot stays stock.
    rm_rec=$HERE/recipes/wl12xx-diag.grow
    [ -f "$rm_rec" ] || { echo 'WARN: radio: no module recipe in this package (every boot stays stock)'; return 0; }
    rm_pins=$(awk '$1 == "md5" {print $2, $3}' "$rm_rec")
    rm_want=${rm_pins#* }
    if [ "$(md5 "$RADIO/wl12xx-diag.ko")" != "$rm_want" ]; then
        rm -f "$RADIO/wl12xx-diag.ko.new" "$RADIO/wl12xx-diag.ko.new.tmp"
        rm_why=$(grow_edit "$rm_rec" "$HERE/recipes/wl12xx-diag.ours" "$ROOT$RADIO_STOCK" "$RADIO/wl12xx-diag.ko.new" 2>&1) ||
            { rm -f "$RADIO/wl12xx-diag.ko.new"; echo "WARN: radio: diagnostic module not made ($rm_why; every boot stays stock)"; return 0; }
        { chmod 0644 "$RADIO/wl12xx-diag.ko.new" && sync && mv -f "$RADIO/wl12xx-diag.ko.new" "$RADIO/wl12xx-diag.ko" && sync; } 2>/dev/null ||
            { rm -f "$RADIO/wl12xx-diag.ko.new"; echo 'WARN: radio: diagnostic module not stored (every boot stays stock)'; return 0; }
    fi
    # Touch keeps these verified pins for the success path. Other install
    # steps can still fail or be interrupted after Phase 1 returns.
    [ "${CMUTUNE_RADIO_REARM:-0}" != 1 ] || echo "radio-rearm $rm_pins"
    "$RADIO/pick" install $rm_pins || echo 'WARN: radio: admission record not written (every boot stays stock)'
}
# Another tool may change one radio target (check-config.sh) and leave start_wifi.sh ours: the item reads
# "foreign", but the selector would still be asked at every boot. So for radio, foreign is no reason to leave
# anything of ours: the record goes (disarmed), then each file still ours is put back on its own; the other
# tool's file stays as it is. radio_left means a script or the payload is still ours.
# The other optional items with several files (uiprobe, logquiet) are put back the same way: owned_left
# means an edited file of the item is still ours, owned_off restores those files one by one.
radio_left() { [ -e "$RADIO" ] || [ -L "$RADIO" ] || owned_left radio; }
owned_left() {
    manifest_lines "$1" > "$ROOT/tmp/cmutune.rl.$$"
    rl=1
    while read -r _ path kind recipe; do
        file_state_set "$path"; [ "$fs" != on ] || rl=0
    done < "$ROOT/tmp/cmutune.rl.$$"
    rm -f "$ROOT/tmp/cmutune.rl.$$"
    return $rl
}
# Nothing of the item was ever ours to put back (no backup, no record): a foreign file of it is just the
# car's own, such as a custom boot logo from before the install. Links and renamed files keep neither: not told.
item_unowned() {
    manifest_lines "$1" > "$ROOT/tmp/cmutune.u.$$"
    iu=0
    while read -r _ path kind recipe; do
        case "$kind" in link|hide) iu=1;; esac
        [ ! -e "$(rec_name "$path")" ] && [ ! -e "$(backup_name "$path")" ] || iu=1
    done < "$ROOT/tmp/cmutune.u.$$"
    rm -f "$ROOT/tmp/cmutune.u.$$"
    return $iu
}
owned_off() {
    ro_rc=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.ro.$$"
    while read -r _ path kind recipe; do
        file_state_set "$path"; [ "$fs" = on ] || continue
        b=$(backup_name "$path")
        [ -f "$b" ] && [ "$(md5 "$b")" = "$r_orig" ] || { err "backup missing or changed: $path"; ro_rc=1; continue; }
        root_rw
        if put_file "$path" "$b" "$r_orig" "$r_new"; then rm -f "$(rec_name "$path")" "$b"; say "off: $path"
        else ro_rc=1; fi
    done < "$ROOT/tmp/cmutune.ro.$$"
    rm -f "$ROOT/tmp/cmutune.ro.$$"
    return $ro_rc
}
# The state an item's callers act on (menu optional_off/optional_left, boot.sh rollback): item_state, but a
# foreign item with a file still ours reads "mixed", and so does radio while its payload is there.
opt_state() {
    os_s=$(item_state "$1")
    case "$1:$os_s" in
        radio:off|radio:foreign) if radio_left; then os_s=mixed; fi;;
        *:foreign) if owned_left "$1"; then os_s=mixed; fi;;
    esac
    echo "$os_s"
}
radio_updates_mounted() {
    awk -v d="$ROOT$RADIO_UPDATES" '$2 == d {found=1} END {exit !found}' "$ROOT/proc/mounts" 2>/dev/null
}
# Remove the images and lookup paths installed by older releases. Keep legacy
# bind source directories until detach can be confirmed by device and inode.
radio_clean_images() {
    for rc_tree in fw-tim fw-psi fwroot; do
        rc_image=$RADIO/$rc_tree/${RADIO_FW#/lib/firmware/}
        rm -f "$rc_image" "$rc_image.new" "$rc_image.kept" || return 1
    done
    rm -f "$RADIO/fw-tim.bin" "$RADIO/fw-psi.bin" || return 1
    rm -rf "$RADIO/images" || return 1
    rm -f "$RADIO/fw.pins" "$RADIO/fw.pins.new" || return 1
    if [ "$(readlink "$ROOT$RADIO_VERSION")" = "$ROOT$RADIO_ACTIVE" ]; then
        root_rw
        rc_active=$ROOT$RADIO_ACTIVE
        rc_dir=$rc_active/ti-connectivity
        if [ -L "$rc_active" ]; then
            rm -f "$rc_active" || return 1   # previous selector's link into flash
        elif [ -d "$rc_dir" ] && [ ! -L "$rc_dir" ]; then
            rm -f "$rc_dir/${RADIO_FW##*/}" || return 1
            for rc_file in "$rc_dir"/.bytes.*; do
                case "${rc_file##*.}" in ''|*[!0-9]*) continue;; esac
                rm -f "$rc_file" || return 1
            done
            rmdir "$rc_dir" "$rc_active" 2>/dev/null || :   # preserve unrelated files
        fi
        rm -f "$ROOT$RADIO_VERSION" && sync ||
            { err 'radio: firmware search folder cleanup pending'; return 1; }
    fi
    if [ -f "$RADIO/updates-ours" ] && [ -d "$ROOT$RADIO_UPDATES" ] && [ ! -L "$ROOT$RADIO_UPDATES" ]; then
        # Previous packages could leave a partial tmpfs copy before a mount.
        if radio_updates_mounted || [ -d "$ROOT/tmp/cmutune-radio-fw/ti-connectivity" ] ||
            [ -d "$ROOT/tmp/cmutune-radio-fw.revoked" ]; then
            rc_pick=$HERE/radio-pick
            [ -f "$rc_pick" ] || rc_pick=$RADIO/pick
            /bin/sh "$rc_pick" unbind-remove || { err 'radio: firmware mount cleanup pending'; return 1; }
        fi
        if ! radio_updates_mounted; then
            rc_ownership=$(cat "$RADIO/updates-ours") ||
                { err 'radio: firmware search folder cleanup pending'; return 1; }
            if [ "$rc_ownership" != borrowed ]; then
                rc_entries=$(ls -A "$ROOT$RADIO_UPDATES" 2>/dev/null) ||
                    { err 'radio: firmware search folder cleanup pending'; return 1; }
                # An unrelated file stays with its directory. There is no owned firmware here.
                if [ -z "$rc_entries" ]; then
                    root_rw
                    rmdir "$ROOT$RADIO_UPDATES" 2>/dev/null ||
                        { err 'radio: firmware search folder cleanup pending'; return 1; }
                fi
            fi
        fi
    fi
    rm -rf "$RADIO/fw-tim" "$RADIO/fw-psi" "$RADIO/fwroot" || return 1
    rm -f "$RADIO/updates-ours" "$RADIO/updates-ours.new"
}
radio_clean() {
    [ -d "$RADIO" ] && [ ! -L "$RADIO" ] || return 0
    radio_clean_images && rm -rf "$RADIO" && sync
}

# All or nothing: after the precheck, every file is backed up (first install) and replaced by the
# recipe's result; an update re-applies the new recipe to the original. If any step fails, every
# file holding our content is put back from its backup. Callers read item_state after.
item_on() {
    item_precheck "$1" on || return 1
    set -- "$1" $(manifest_lines "$1" | awk '$3 == "setting" {print $2, $4}')
    [ "$#" = 1 ] || { setting_on "$@"; return; }   # no file changes: / stays read-only
    root_rw
    mkdir -p "$BASE/backup" "$BASE/applied" || { err 'cannot create backup folder; nothing done'; return 1; }
    on_rc=0; did=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
    while read -r _ path kind recipe; do
        if [ "$kind" = link ]; then
            case "$(link_state "$path" "$recipe")" in
                on) continue;;
                foreign) err "changed by another tool meanwhile: $path"; on_rc=1; break;;
            esac
            { ln -s "$recipe" "$ROOT$path" && sync; } 2>/dev/null
            [ "$(link_state "$path" "$recipe")" = on ] || { err "cannot create link $path"; on_rc=1; break; }
            say "on : $path"; did=1
            continue
        fi
        if [ "$kind" = hide ]; then
            case "$(hide_state "$path" "$recipe")" in
                on) continue;;
                foreign) err "changed by another tool meanwhile: $path"; on_rc=1; break;;
            esac
            { mv "$ROOT$path" "$(hide_name "$path" "$recipe")" && sync; } 2>/dev/null
            [ "$(hide_state "$path" "$recipe")" = on ] || { err "cannot hide $path"; on_rc=1; break; }
            say "on : $path"; did=1
            continue
        fi
        rmd5=$(md5 "$HERE/recipes/$recipe")
        ! up_to_date "$path" "$rmd5" || continue
        cur=$rr_cur; b=$(backup_name "$path")   # the content the state was judged on
        # another tool may have changed it since the precheck: never back that up as an original
        [ "$fs" != foreign ] || { err "changed by another tool meanwhile: $path"; on_rc=1; break; }
        if [ "$fs" = on ]; then   # set by up_to_date: an update
            orig=$r_orig; src=$b; keep="$r_new $r_recipe"
        else
            orig=$cur; src=$ROOT$path; keep=
            { mkdir -p "${b%/*}" && cp -p "$ROOT$path" "$b.tmp" && [ "$(md5 "$b.tmp")" = "$orig" ] && mv -f "$b.tmp" "$b"; } 2>/dev/null ||
                { rm -f "$b.tmp"; err "backup failed: $path"; on_rc=1; break; }
        fi
        out=$ROOT/tmp/cmutune.out.$$
        apply_recipe "$kind" "$HERE/recipes/$recipe" "$src" "$out" || { err "recipe failed: $path"; on_rc=1; break; }
        new=$(md5 "$out")
        # record before the swap: whatever happens next, the file is recognised as original or ours
        if [ -n "$keep" ]; then write_rec "$path" "$orig" "$keep" "$new $rmd5"; else write_rec "$path" "$orig" "$new $rmd5"; fi ||
            { rm -f "$out"; err "cannot record $path"; on_rc=1; break; }
        put_file "$path" "$out" "$new" "$cur" || { rm -f "$out"; on_rc=1; break; }
        rm -f "$out"
        write_rec "$path" "$orig" "$new $rmd5" || :
        say "on : $path"; did=1
    done < "$ROOT/tmp/cmutune.m.$$"
    rm -f "$ROOT/tmp/cmutune.m.$$"
    if [ "$on_rc" != 0 ]; then
        # Put back every file of the item that holds our content (also ones left by an earlier
        # interrupted run), so the item ends fully original; anything else was never ours.
        manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
        while read -r _ path kind recipe; do
            if [ "$kind" = link ]; then
                [ "$(link_state "$path" "$recipe")" != on ] || rm -f "$ROOT$path"
                continue
            fi
            if [ "$kind" = hide ]; then
                [ "$(hide_state "$path" "$recipe")" != on ] || mv "$(hide_name "$path" "$recipe")" "$ROOT$path" 2>/dev/null || :
                continue
            fi
            file_state_set "$path"
            # a file that is original again (also one never swapped) keeps no record or backup
            if [ "$fs" = off ]; then rm -f "$(rec_name "$path")" "$(backup_name "$path")"; continue; fi
            [ "$fs" = on ] || continue
            put_file "$path" "$(backup_name "$path")" "$r_orig" "$r_new" && rm -f "$(rec_name "$path")" "$(backup_name "$path")" || :
        done < "$ROOT/tmp/cmutune.m.$$"
        rm -f "$ROOT/tmp/cmutune.m.$$"
        # read back: only every file original counts as undone
        if [ "$(item_state "$1")" = off ]; then err "$1: not turned on; every file is original again"
        else err "$1: not turned on and could not put every file back (state $(item_state "$1"))"; fi
        return 1
    fi
    [ "$did" = 1 ] || say "$1: already on"
    [ "$1" != radio ] || radio_on
}

# Towards the original files, the safe direction: after the precheck every file of ours is
# restored from its backup; a failing file does not stop the others. Returns 1 unless all are
# original.
item_off() {
    if [ "$1" = radio ]; then   # first, whatever else happens, under the shared lock: every later boot is stock
        lock_mounts; radio_disarm || return 1
        if [ "$(item_state radio)" = foreign ]; then
            owned_off radio; ro_status=$?
            radio_clean || return 1
            return "$ro_status"
        fi
    elif [ "$1" != phase1 ] && [ "$(item_state "$1")" = foreign ] && owned_left "$1"; then   # phase 1: all or nothing
        owned_off "$1"; return
    fi
    item_precheck "$1" off || return 1
    set -- "$1" $(manifest_lines "$1" | awk '$3 == "setting" {print $2}')
    [ "$#" = 1 ] || { setting_off "$2"; return; }
    # no early return when already off: records and backups left by an interrupted run are
    # cleared too, so a later change by another tool is not mistaken for ours
    # the shared lock first, also when nothing is to be restored: an install holding it may be
    # between recording a target and swapping it, and its record and backup must stay
    if [ "$st" = off ]; then lock_mounts; else root_rw; fi
    off_rc=0; restored=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
    while read -r _ path kind recipe; do
        if [ "$kind" = link ]; then
            case "$(link_state "$path" "$recipe")" in
                off) continue;;
                foreign) err "changed by another tool meanwhile: $path"; off_rc=1; continue;;
            esac
            rm -f "$ROOT$path" 2>/dev/null; sync
            if [ "$(link_state "$path" "$recipe")" = off ]; then say "off: $path"; restored=1
            else err "cannot remove link $path"; off_rc=1; fi
            continue
        fi
        if [ "$kind" = hide ]; then
            case "$(hide_state "$path" "$recipe")" in
                off) continue;;
                foreign) err "changed by another tool meanwhile: $path"; off_rc=1; continue;;
            esac
            mv "$(hide_name "$path" "$recipe")" "$ROOT$path" 2>/dev/null; sync
            if [ "$(hide_state "$path" "$recipe")" = off ]; then say "off: $path"; restored=1
            else err "cannot put back $path"; off_rc=1; fi
            continue
        fi
        file_state_set "$path"
        case "$fs" in
            off) [ ! -f "$(rec_name "$path")" ] || rm -f "$(rec_name "$path")" "$(backup_name "$path")"; continue;;
            foreign) err "changed by another tool meanwhile: $path"; off_rc=1; continue;;
        esac
        if put_file "$path" "$(backup_name "$path")" "$r_orig" "$r_new"; then
            # original again: no record and no backup left (a stale backup would make a later
            # change by another tool look like an old release's install)
            rm -f "$(rec_name "$path")" "$(backup_name "$path")"; say "off: $path"; restored=1
        else off_rc=1; fi
    done < "$ROOT/tmp/cmutune.m.$$"
    rm -f "$ROOT/tmp/cmutune.m.$$"
    [ "$off_rc" = 0 ] || { err "$1: not every file is original yet (state $(item_state "$1"))"; return 1; }
    [ "$restored" = 1 ] || say "$1: already off"
    [ "$1" != radio ] || radio_clean
}

# syslog-ng serial console output (G1-4). The car's /data/log/syslog-ng.conf is not shipped, so
# this edit is computed on the car: exactly one "destination(d_console);" line becomes
# "destination(d_dummy);" (d_dummy is the stock /dev/null file destination).
# With it, the RAM log leaves out the lines the CMU TUNE pattern rules tag "cmutune_quiet" (item
# logquiet, patches/syslog_rules.py: the maintenance chain's repeated Info lines): the stock user
# filter f_user, used nowhere, gets that test in place of its '"" != ""', and the RAM log path uses
# it. Two more exact lines; when the file does not have them as the stock one does, that part is
# left out (said once) and the console line goes on alone.
SYSLOG=$ROOT/data/log/syslog-ng.conf
SL_U_OLD='        "" != ""'; SL_U_NEW='        not tags("cmutune_quiet")   # cmu-tune (was "" != "")'
SL_R_OLD='        destination(d_ram_log);'; SL_R_NEW='        filter(f_user); destination(d_ram_log);   # cmu-tune'
# $1 = file: both RAM-filter lines as CMU TUNE writes them (quiet), both stock (stock), else other
syslog_quiet_state() {
    # (whole lines: awk; BusyBox 1.19 grep has no -x)
    awk -v uo="$SL_U_OLD" -v un="$SL_U_NEW" -v ro="$SL_R_OLD" -v rn="$SL_R_NEW" '
        $0 == un {q1++} $0 == rn {q2++} $0 == uo {s1++} $0 == ro {s2++}
        END {k = (q1 + 0) ":" (q2 + 0) ":" (s1 + 0) ":" (s2 + 0)
             print (k == "1:1:0:0") ? "quiet" : (k == "0:0:1:1") ? "stock" : "other"}' "$1" 2>/dev/null || echo other
}
# the two RAM-filter lines into $1 (stock -> quiet) or back (quiet -> stock): awk, exact whole lines
syslog_quiet_edit() {   # in out quiet|stock
    awk -v uo="$SL_U_OLD" -v un="$SL_U_NEW" -v ro="$SL_R_OLD" -v rn="$SL_R_NEW" -v to="$3" '
        to == "quiet" && $0 == uo {print un; next}  to == "quiet" && $0 == ro {print rn; next}
        to == "stock" && $0 == un {print uo; next}  to == "stock" && $0 == rn {print ro; next}
        {print}' "$1" > "$2"
}
console_state() {
    a=$(grep -c '^[[:space:]]*destination(d_console);[[:space:]]*$' "$SYSLOG" 2>/dev/null)
    d=$(grep -c '^[[:space:]]*destination(d_dummy);[[:space:]]*$' "$SYSLOG" 2>/dev/null)
    if [ "$a" = 1 ] && [ "$d" = 0 ]; then echo off
    elif [ "$a" = 0 ] && [ "$d" = 1 ] && [ -f "$BASE/backup/syslog-ng.conf.orig" ]; then echo on
    else echo foreign; fi
}
# Can console_on succeed? Checked before phase 1 touches anything.
console_precheck_on() {
    st=$(console_state)
    [ "$st" != on ] || return 0
    [ "$st" = off ] || { err 'syslog-ng.conf has an unexpected shape; nothing done'; return 1; }
    grep -q '^destination d_dummy {' "$SYSLOG" || { err 'd_dummy destination not defined; nothing done'; return 1; }
}
console_on() {
    console_precheck_on || return 1
    if [ "$st" = on ]; then   # an earlier version turned it on: the RAM filter may still be missing
        say "console: already off (quiet)"
        [ "$(syslog_quiet_state "$SYSLOG")" = stock ] || return 0
        lock_mounts
        { cp -p "$SYSLOG" "$SYSLOG.cmutune-new" && syslog_quiet_edit "$SYSLOG" "$SYSLOG.cmutune-new" quiet &&
          [ "$(syslog_quiet_state "$SYSLOG.cmutune-new")" = quiet ] && mv -f "$SYSLOG.cmutune-new" "$SYSLOG" && sync; } 2>/dev/null ||
            { rm -f "$SYSLOG.cmutune-new"; echo 'WARN: RAM log filter not added'; }
        return 0
    fi
    lock_mounts
    mkdir -p "$BASE/backup" && cp -p "$SYSLOG" "$BASE/backup/syslog-ng.conf.orig" || { err 'backup failed: syslog-ng.conf'; return 1; }
    { cp -p "$SYSLOG" "$SYSLOG.cmutune-new" &&
      sed 's/^\([[:space:]]*\)destination(d_console);\([[:space:]]*\)$/\1destination(d_dummy);\2/' \
        "$SYSLOG" > "$SYSLOG.cmutune-new"; } 2>/dev/null || { rm -f "$SYSLOG.cmutune-new"; err 'edit failed'; return 1; }
    [ "$(grep -c 'destination(d_console);' "$SYSLOG.cmutune-new")" = 0 ] || { rm -f "$SYSLOG.cmutune-new"; err 'edit incomplete'; return 1; }
    if [ "$(syslog_quiet_state "$SYSLOG.cmutune-new")" = stock ] && syslog_quiet_edit "$SYSLOG.cmutune-new" "$SYSLOG.cmutune-q" quiet 2>/dev/null &&
       [ "$(syslog_quiet_state "$SYSLOG.cmutune-q")" = quiet ]; then mv -f "$SYSLOG.cmutune-q" "$SYSLOG.cmutune-new"
    else rm -f "$SYSLOG.cmutune-q"; echo 'WARN: RAM log filter left out (syslog-ng.conf not in the stock shape)'; fi
    { mv -f "$SYSLOG.cmutune-new" "$SYSLOG" && sync; } 2>/dev/null || { rm -f "$SYSLOG.cmutune-new"; err 'cannot replace syslog-ng.conf'; return 1; }
    say 'on : syslog console output -> /dev/null'
}
console_off() {
    st=$(console_state)
    [ "$st" != off ] || { say 'console: already stock'; return 0; }
    [ "$st" = on ] || { err 'syslog-ng.conf has an unexpected shape; console line left as is'; return 1; }
    lock_mounts
    # Reverse only the lines this tool changed; other edits made since are kept.
    { cp -p "$SYSLOG" "$SYSLOG.cmutune-new" &&
      sed 's/^\([[:space:]]*\)destination(d_dummy);\([[:space:]]*\)$/\1destination(d_console);\2/' \
        "$SYSLOG" > "$SYSLOG.cmutune-q" && syslog_quiet_edit "$SYSLOG.cmutune-q" "$SYSLOG.cmutune-new" stock; } 2>/dev/null ||
        { rm -f "$SYSLOG.cmutune-new" "$SYSLOG.cmutune-q"; err 'edit failed'; return 1; }
    rm -f "$SYSLOG.cmutune-q"
    [ "$(grep -c '^[[:space:]]*destination(d_console);[[:space:]]*$' "$SYSLOG.cmutune-new")" = 1 ] || { rm -f "$SYSLOG.cmutune-new"; err 'restore incomplete'; return 1; }
    { mv -f "$SYSLOG.cmutune-new" "$SYSLOG" && sync; } 2>/dev/null || { rm -f "$SYSLOG.cmutune-new"; err 'cannot replace syslog-ng.conf'; return 1; }
    say 'off: syslog console output restored'
}
