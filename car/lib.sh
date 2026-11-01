# shellcheck shell=sh
# cmu-tune common functions (BusyBox 1.19 ash on the CMU; also runs on a host fixture).
# CMUTUNE_ROOT points at a fixture root on the host; empty on the car.

ROOT=${CMUTUNE_ROOT:-}
BASE=$ROOT/data_persist/cmu-tune
MOUNT_LOCK=$ROOT/tmp/.mx5dr-mount.lock   # shared with mazda-aa-dr's installer menus
REMOUNTED=''
LOCKED=0

say() { echo "$*"; }

finish_mounts() {
    rc=0
    if [ -n "$REMOUNTED" ]; then
        sync || rc=1
        for mp in $REMOUNTED; do
            mount -o remount,ro "$mp" || { echo "READ-ONLY RESTORE FAILED: $mp"; rc=1; }
        done
        REMOUNTED=''
    fi
    return $rc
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

# Make the root filesystem writable for the duration of the command (car only).
root_rw() {
    lock_mounts
    [ -z "$ROOT" ] || return 0
    opts=$(awk '$2=="/" {o=$4} END {print o}' /proc/mounts)
    case ",$opts," in
        *,ro,*) mount -o remount,rw / || fail 'cannot remount / read-write'; REMOUNTED="/ $REMOUNTED";;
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

# manifest line: <item> <target path> <original md5> <new md5> <payload file>
manifest_lines() { grep -v '^#' "$HERE/manifest.txt" | awk -v i="$1" '$1==i'; }

# State of one item: on | off | mixed | foreign (some file matches neither side).
# mixed is only ever left by this tool (every file is either original or ours) and is
# recoverable with item_off; foreign means another tool changed a file and nothing is touched.
item_state() {
    on=0; off=0; other=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
    while read -r _ path orig new _; do
        cur=$(md5 "$ROOT$path")
        if [ "$cur" = "$new" ]; then on=$((on+1))
        elif [ "$cur" = "$orig" ]; then off=$((off+1))
        else other=$((other+1)); fi
    done < "$ROOT/tmp/cmutune.m.$$"
    rm -f "$ROOT/tmp/cmutune.m.$$"
    if [ "$other" -gt 0 ]; then echo foreign
    elif [ "$on" -gt 0 ] && [ "$off" -gt 0 ]; then echo mixed
    elif [ "$on" -gt 0 ]; then echo on
    else echo off; fi
}

backup_name() { echo "$BASE/backup/$(echo "$1" | sed 's#^/##; s#/#__#g').orig"; }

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
    sync
    [ "$(md5 "$ROOT$1")" = "$3" ] || err "verify after replace failed: $1"
}

# Replace one file after checking its current md5 ($2). $3 source, $4 expected new md5.
swap_file() { put_file "$1" "$3" "$4" "$2"; }

# Check everything an item change needs before the first file is touched ($2 = on | off):
# no foreign file, every payload (on) or backup (off) present and intact. Returns 1 if not.
item_precheck() {
    st=$(item_state "$1")
    [ "$st" != foreign ] || { err "$1: a target was changed by another tool; nothing done"; return 1; }
    pc_rc=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.p.$$"
    while read -r _ path orig new payload; do
        cur=$(md5 "$ROOT$path")
        if [ "$2" = on ]; then
            [ "$cur" != "$new" ] || continue
            [ "$(md5 "$HERE/payload/$payload")" = "$new" ] || { err "bad payload for $path; nothing done"; pc_rc=1; break; }
            [ -f "$ROOT$path" ] && [ -r "$ROOT$path" ] || { err "cannot read $path; nothing done"; pc_rc=1; break; }
        else
            [ "$cur" != "$orig" ] || continue
            b=$(backup_name "$path")
            [ -f "$b" ] && [ "$(md5 "$b")" = "$orig" ] || { err "backup missing or changed: $path; nothing done"; pc_rc=1; break; }
        fi
    done < "$ROOT/tmp/cmutune.p.$$"
    rm -f "$ROOT/tmp/cmutune.p.$$"
    return $pc_rc
}

# All or nothing: after the precheck, every file is backed up and swapped; if any step fails,
# every file holding our content is put back from its backup. Callers read item_state after.
item_on() {
    item_precheck "$1" on || return 1
    [ "$st" != on ] || { say "$1: already on"; return 0; }
    root_rw
    mkdir -p "$BASE/backup" || { err 'cannot create backup folder; nothing done'; return 1; }
    on_rc=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
    while read -r _ path orig new payload; do
        [ "$(md5 "$ROOT$path")" != "$new" ] || continue
        b=$(backup_name "$path")
        if [ ! -f "$b" ] || [ "$(md5 "$b")" != "$orig" ]; then
            { cp -p "$ROOT$path" "$b.tmp" && [ "$(md5 "$b.tmp")" = "$orig" ] && mv -f "$b.tmp" "$b"; } 2>/dev/null ||
                { rm -f "$b.tmp"; err "backup failed: $path"; on_rc=1; break; }
        fi
        swap_file "$path" "$orig" "$HERE/payload/$payload" "$new" || { on_rc=1; break; }
        say "on : $path"
    done < "$ROOT/tmp/cmutune.m.$$"
    rm -f "$ROOT/tmp/cmutune.m.$$"
    if [ "$on_rc" != 0 ]; then
        # Put back every file of the item that holds our content (also ones left by an earlier
        # interrupted run), so the item ends fully original; anything else was never ours.
        manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
        while read -r _ path orig new _; do
            [ "$(md5 "$ROOT$path")" = "$new" ] || continue
            put_file "$path" "$(backup_name "$path")" "$orig" "$new" || :
        done < "$ROOT/tmp/cmutune.m.$$"
        rm -f "$ROOT/tmp/cmutune.m.$$"
        # read back: only every file original counts as undone
        if [ "$(item_state "$1")" = off ]; then err "$1: not turned on; every file is original again"
        else err "$1: not turned on and could not put every file back (state $(item_state "$1"))"; fi
        return 1
    fi
}

# Towards the original files, the safe direction: after the precheck every file is restored
# from its backup; a failing file does not stop the others. Returns 1 unless all are original.
item_off() {
    item_precheck "$1" off || return 1
    [ "$st" != off ] || { say "$1: already off"; return 0; }
    root_rw
    off_rc=0
    manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
    while read -r _ path orig new _; do
        cur=$(md5 "$ROOT$path")
        [ "$cur" != "$orig" ] || continue
        if swap_file "$path" "$new" "$(backup_name "$path")" "$orig"; then say "off: $path"; else off_rc=1; fi
    done < "$ROOT/tmp/cmutune.m.$$"
    rm -f "$ROOT/tmp/cmutune.m.$$"
    [ "$off_rc" = 0 ] || err "$1: not every file is original yet (state $(item_state "$1"))"
}

# syslog-ng serial console output (G1-4). The car's /data/log/syslog-ng.conf is not shipped, so
# this edit is computed on the car: exactly one "destination(d_console);" line becomes
# "destination(d_dummy);" (d_dummy is the stock /dev/null file destination).
SYSLOG=$ROOT/data/log/syslog-ng.conf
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
    [ "$st" != on ] || { say "console: already off (quiet)"; return 0; }
    lock_mounts
    mkdir -p "$BASE/backup" && cp -p "$SYSLOG" "$BASE/backup/syslog-ng.conf.orig" || { err 'backup failed: syslog-ng.conf'; return 1; }
    { cp -p "$SYSLOG" "$SYSLOG.cmutune-new" &&
      sed 's/^\([[:space:]]*\)destination(d_console);\([[:space:]]*\)$/\1destination(d_dummy);\2/' \
        "$SYSLOG" > "$SYSLOG.cmutune-new"; } 2>/dev/null || { rm -f "$SYSLOG.cmutune-new"; err 'edit failed'; return 1; }
    [ "$(grep -c 'destination(d_console);' "$SYSLOG.cmutune-new")" = 0 ] || { rm -f "$SYSLOG.cmutune-new"; err 'edit incomplete'; return 1; }
    { mv -f "$SYSLOG.cmutune-new" "$SYSLOG" && sync; } 2>/dev/null || { rm -f "$SYSLOG.cmutune-new"; err 'cannot replace syslog-ng.conf'; return 1; }
    say 'on : syslog console output -> /dev/null'
}
console_off() {
    st=$(console_state)
    [ "$st" != off ] || { say 'console: already stock'; return 0; }
    [ "$st" = on ] || { err 'syslog-ng.conf has an unexpected shape; console line left as is'; return 1; }
    lock_mounts
    # Reverse only the one line this tool changed; other edits made since are kept.
    { cp -p "$SYSLOG" "$SYSLOG.cmutune-new" &&
      sed 's/^\([[:space:]]*\)destination(d_dummy);\([[:space:]]*\)$/\1destination(d_console);\2/' \
        "$SYSLOG" > "$SYSLOG.cmutune-new"; } 2>/dev/null || { rm -f "$SYSLOG.cmutune-new"; err 'edit failed'; return 1; }
    [ "$(grep -c '^[[:space:]]*destination(d_console);[[:space:]]*$' "$SYSLOG.cmutune-new")" = 1 ] || { rm -f "$SYSLOG.cmutune-new"; err 'restore incomplete'; return 1; }
    { mv -f "$SYSLOG.cmutune-new" "$SYSLOG" && sync; } 2>/dev/null || { rm -f "$SYSLOG.cmutune-new"; err 'cannot replace syslog-ng.conf'; return 1; }
    say 'off: syslog console output restored'
}
