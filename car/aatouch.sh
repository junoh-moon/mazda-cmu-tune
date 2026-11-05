#!/bin/sh
# AA touch (oem-aa-mod) on the car, for the unified INSTALL (UNIFIED_RELEASE_KO.md section 5).
#   sh aatouch.sh status    prints one line: "aatouch: on | off | partial"
#   sh aatouch.sh install   off -> on; prints "AA touch on" when done, "FAIL: ..." otherwise
#
# Does what oem-aa-mod 0.9.1's own installer (run.sh in its -installer.zip) does, written anew in
# the cmu-tune way (no code taken from it): the package's DSOs and libpatch.conf go to
# /data_persist/oem-aa-mod; in /jci/sm/sm.conf and sm_WCP.conf an LD_PRELOAD line goes right
# after the opening line of jciAAPA and jcinavi (and aap_service when libpatch.conf has
# use_protocol_v1_6 on, with its DSO); /etc/aap_system_attributes.xml and _UCP.xml are replaced.
# Differences: every file it changes is backed up under $BASE/aatouch-backup first and checked
# after the write, a failure puts back what this run changed, and it refuses a car where only a
# part of AA touch is present. It does not restart the CMU (the caller does once at the end).
#
# Order rule (enforced by the caller): it changes sm.conf, so CMU TUNE phase 1 must be off while
# it runs and mazda-aa-dr must be registered after it.
set -u
HERE=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd -P) || exit 1
USB=$(dirname "$HERE")
. "$HERE/lib.sh"
PKG=${CMUTUNE_AATOUCH_PKG:-$USB/third_party/oem-aa-mod}
DEST=/data_persist/oem-aa-mod
SMS='/jci/sm/sm.conf /jci/sm/sm_WCP.conf'
XMLS='/etc/aap_system_attributes.xml /etc/aap_system_attributes_UCP.xml'
BK=$BASE/aatouch-backup

has_patch() { grep -q 'libpatch-blmjciaapa' "$ROOT$1" 2>/dev/null; }
mentions() { grep -q '/data_persist/oem-aa-mod/' "$ROOT$1" 2>/dev/null; }

aa_status() {
    n=0; m=0
    for f in $SMS; do has_patch "$f" && n=$((n + 1)); mentions "$f" && m=$((m + 1)); done
    dso=no; [ -f "$ROOT$DEST/libpatch-blmjciaapa.so" ] && dso=yes
    if [ "$n" = 2 ] && [ "$dso" = yes ]; then echo on
    elif [ "$m" = 0 ] && [ "$dso" = no ] && [ ! -e "$ROOT$DEST/libpatch.conf" ]; then echo off
    else echo partial; fi
}

v16_on() {   # libpatch.conf: last use_protocol_v1_6 assignment, comments dropped (as run.sh reads it)
    v=$(sed 's/#.*//' "$PKG/resources/libpatch.conf" | grep -i '^[[:space:]]*use_protocol_v1_6[[:space:]]*=' |
        tail -n 1 | cut -d= -f2- | tr -d ' \t\r' | tr 'A-Z' 'a-z')
    case "$v" in true|1|yes|on) return 0;; esac
    return 1
}

# sm file $1 with the LD_PRELOAD lines inserted, written to $2. 1 when a service line is missing
# or occurs more than once (the insertion point would be a guess).
sm_patched() {
    awk -v v16="$V16" '
        function ins(svc) { print "            <environ_var env_name=\"LD_PRELOAD\" env_value=\"/data_persist/oem-aa-mod/libpatch-" svc ".so\"/>" }
        { print }
        /name="jciAAPA"/ { a++; ins("blmjciaapa") }
        /name="jcinavi"/ { n++; ins("svcjcinavi") }
        /name="aap_service"/ { s++; if (v16 == "yes") ins("aap_service") }
        END { exit !(a == 1 && n == 1 && s == 1) }' "$ROOT$1" > "$2"
}

UNDO=''   # what this run changed, newest first: "f:<path>" restored from backup, "d:<path>" removed
undo() {
    for u in $UNDO; do
        case "$u" in
            f:*) p=${u#f:}; put_file "$p" "$(backup_name_aa "$p")" "$(md5 "$(backup_name_aa "$p")")" "$(md5 "$ROOT$p")" ||
                    echo "UNDO FAILED: $p";;
            d:*) rm -f "$ROOT${u#d:}" || echo "UNDO FAILED: ${u#d:}";;
        esac
    done
    rmdir "$ROOT$DEST" 2>/dev/null || :
}
backup_name_aa() { echo "$BK/$(echo "$1" | sed 's#^/##; s#/#__#g').orig"; }
backup() {   # keep the first original of $1 (an earlier run's backup is never overwritten)
    b=$(backup_name_aa "$1")
    [ -f "$b" ] && return 0
    mkdir -p "$BK" && cp -p "$ROOT$1" "$b.tmp" && sync && mv -f "$b.tmp" "$b" ||
        { rm -f "$b.tmp"; err "cannot back up $1"; return 1; }
}
give_up() { echo "FAIL: $*"; undo; finish_mounts; exit 1; }

aa_install() {
    s=$(aa_status)
    [ "$s" = off ] || { echo "FAIL: AA touch is $s, not off"; exit 1; }
    check_firmware || { echo 'FAIL: firmware is not NA 74.00.324A'; exit 1; }
    for f in libpatch-blmjciaapa.so libpatch-svcjcinavi.so libpatch-aap_service.so resources/libpatch.conf \
             resources/aap_system_attributes.xml resources/aap_system_attributes_UCP.xml; do
        [ -s "$PKG/$f" ] || { echo "FAIL: package has no $f"; exit 1; }
    done
    for f in $XMLS $SMS; do [ -f "$ROOT$f" ] || { echo "FAIL: no $f"; exit 1; }; done
    V16=no; v16_on && V16=yes
    tmp=$ROOT/tmp/cmutune-aatouch.$$
    rm -rf "$tmp"; mkdir -p "$tmp" || { echo 'FAIL: no scratch'; exit 1; }
    for f in $SMS; do
        sm_patched "$f" "$tmp/$(basename "$f")" || { rm -rf "$tmp"; echo "FAIL: $f: service lines not as expected"; exit 1; }
    done
    root_rw
    # 1. the libraries and config (nothing loads them before sm.conf names them)
    mkdir -p "$ROOT$DEST" || give_up "cannot create $DEST"
    dsos='libpatch-blmjciaapa.so libpatch-svcjcinavi.so'; [ "$V16" = yes ] && dsos="$dsos libpatch-aap_service.so"
    for f in $dsos resources/libpatch.conf; do
        t=$DEST/$(basename "$f")
        cp "$PKG/$f" "$ROOT$t.tmp" && chmod 0644 "$ROOT$t.tmp" && mv -f "$ROOT$t.tmp" "$ROOT$t" ||
            { rm -f "$ROOT$t.tmp"; give_up "cannot copy $t"; }
        UNDO="d:$t $UNDO"
        [ "$(md5 "$ROOT$t")" = "$(md5 "$PKG/$f")" ] || give_up "verify failed: $t"
    done
    # 2. the AA system attribute files, 3. the service lines
    for f in $XMLS; do
        backup "$f" || give_up "backup $f"
        src=$PKG/resources/$(basename "$f")
        UNDO="f:$f $UNDO"
        put_file "$f" "$src" "$(md5 "$src")" "$(md5 "$ROOT$f")" || give_up "write $f"
    done
    for f in $SMS; do
        backup "$f" || give_up "backup $f"
        src=$tmp/$(basename "$f")
        UNDO="f:$f $UNDO"
        put_file "$f" "$src" "$(md5 "$src")" "$(md5 "$ROOT$f")" || give_up "write $f"
    done
    rm -rf "$tmp"
    [ "$(aa_status)" = on ] || give_up 'AA touch not on after the write'
    sync
    finish_mounts || echo "RO-FAIL: AA touch on"
    echo 'AA touch on'
}

case "${1:-}" in
    status) echo "aatouch: $(aa_status)";;
    install) aa_install;;
    *) echo 'usage: aatouch.sh status | install' >&2; exit 2;;
esac
