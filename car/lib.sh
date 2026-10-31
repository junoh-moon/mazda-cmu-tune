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

# manifest line: <item> <target path> <original md5> <new md5> <payload file>
manifest_lines() { grep -v '^#' "$HERE/manifest.txt" | awk -v i="$1" '$1==i'; }

# State of one item: on | off | mixed | foreign (some file matches neither side)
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

# Replace one file atomically after verifying both sides. $1 path, $2 expected current md5,
# $3 source file, $4 expected new md5.
swap_file() {
    [ "$(md5 "$ROOT$1")" = "$2" ] || fail "unexpected content: $1"
    [ "$(md5 "$3")" = "$4" ] || fail "bad payload for $1"
    stage="$ROOT$1.cmutune-new"
    rm -f "$stage"
    # cp -p keeps the original mode and owner; the content is then overwritten in place.
    cp -p "$ROOT$1" "$stage" && cat "$3" > "$stage" || { rm -f "$stage"; fail "cannot stage $1"; }
    [ "$(md5 "$stage")" = "$4" ] || { rm -f "$stage"; fail "staged copy differs: $1"; }
    sync
    [ "$(md5 "$ROOT$1")" = "$2" ] || { rm -f "$stage"; fail "concurrent edit: $1"; }
    mv -f "$stage" "$ROOT$1" || fail "cannot replace $1"
    sync
    [ "$(md5 "$ROOT$1")" = "$4" ] || fail "verify after replace failed: $1"
}

backup_name() { echo "$BASE/backup/$(echo "$1" | sed 's#^/##; s#/#__#g').orig"; }

item_on() {
    st=$(item_state "$1")
    [ "$st" != foreign ] || fail "$1: a target was changed by another tool; nothing done"
    [ "$st" != on ] || { say "$1: already on"; return 0; }
    root_rw
    mkdir -p "$BASE/backup"
    manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
    while read -r _ path orig new payload; do
        [ "$(md5 "$ROOT$path")" != "$new" ] || continue
        b=$(backup_name "$path")
        if [ ! -f "$b" ] || [ "$(md5 "$b")" != "$orig" ]; then
            cp -p "$ROOT$path" "$b.tmp" && [ "$(md5 "$b.tmp")" = "$orig" ] && mv -f "$b.tmp" "$b" ||
                fail "backup failed: $path"
        fi
        swap_file "$path" "$orig" "$HERE/payload/$payload" "$new"
        say "on : $path"
    done < "$ROOT/tmp/cmutune.m.$$"
    rm -f "$ROOT/tmp/cmutune.m.$$"
}

item_off() {
    st=$(item_state "$1")
    [ "$st" != foreign ] || fail "$1: a target was changed by another tool; nothing done"
    [ "$st" != off ] || { say "$1: already off"; return 0; }
    root_rw
    manifest_lines "$1" > "$ROOT/tmp/cmutune.m.$$"
    while read -r _ path orig new _; do
        [ "$(md5 "$ROOT$path")" != "$orig" ] || continue
        b=$(backup_name "$path")
        [ -f "$b" ] && [ "$(md5 "$b")" = "$orig" ] || fail "backup missing or changed: $path"
        swap_file "$path" "$new" "$b" "$orig"
        say "off: $path"
    done < "$ROOT/tmp/cmutune.m.$$"
    rm -f "$ROOT/tmp/cmutune.m.$$"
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
console_on() {
    st=$(console_state)
    [ "$st" != on ] || { say "console: already off (quiet)"; return 0; }
    [ "$st" = off ] || fail 'syslog-ng.conf has an unexpected shape; nothing done'
    grep -q '^destination d_dummy {' "$SYSLOG" || fail 'd_dummy destination not defined'
    lock_mounts
    mkdir -p "$BASE/backup"
    cp -p "$SYSLOG" "$BASE/backup/syslog-ng.conf.orig" || fail 'backup failed: syslog-ng.conf'
    cp -p "$SYSLOG" "$SYSLOG.cmutune-new" || fail 'stage failed'
    sed 's/^\([[:space:]]*\)destination(d_console);\([[:space:]]*\)$/\1destination(d_dummy);\2/' \
        "$SYSLOG" > "$SYSLOG.cmutune-new" || fail 'edit failed'
    [ "$(grep -c 'destination(d_console);' "$SYSLOG.cmutune-new")" = 0 ] || fail 'edit incomplete'
    mv -f "$SYSLOG.cmutune-new" "$SYSLOG" && sync || fail 'cannot replace syslog-ng.conf'
    say 'on : syslog console output -> /dev/null'
}
console_off() {
    st=$(console_state)
    [ "$st" != off ] || { say 'console: already stock'; return 0; }
    [ "$st" = on ] || fail 'syslog-ng.conf has an unexpected shape; nothing done'
    lock_mounts
    # Reverse only the one line this tool changed; other edits made since are kept.
    cp -p "$SYSLOG" "$SYSLOG.cmutune-new" &&
    sed 's/^\([[:space:]]*\)destination(d_dummy);\([[:space:]]*\)$/\1destination(d_console);\2/' \
        "$SYSLOG" > "$SYSLOG.cmutune-new" || fail 'edit failed'
    [ "$(grep -c '^[[:space:]]*destination(d_console);[[:space:]]*$' "$SYSLOG.cmutune-new")" = 1 ] || fail 'restore incomplete'
    mv -f "$SYSLOG.cmutune-new" "$SYSLOG" && sync || fail 'cannot replace syslog-ng.conf'
    say 'off: syslog console output restored'
}
