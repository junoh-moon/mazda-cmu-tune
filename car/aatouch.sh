#!/bin/sh
# AA touch (oem-aa-mod) on the car, for the unified INSTALL (UNIFIED_RELEASE_KO.md section 5).
#   sh aatouch.sh status    prints one line: "aatouch: on | off | partial"
#   sh aatouch.sh check     what install would check, changing nothing; "AA touch can be added"
#   sh aatouch.sh install   off -> on; prints "AA touch on" when done, "FAIL: ..." otherwise
#   sh aatouch.sh remove    takes back the last install, only while every file it wrote is
#                           still exactly what it wrote; "AA touch off" when done
#
# Does what oem-aa-mod 0.9.1's own installer (run.sh in its -installer.zip) does, written anew in
# the cmu-tune way (no code taken from it): the package's DSOs and libpatch.conf go to
# /data_persist/oem-aa-mod; in /jci/sm/sm.conf and sm_WCP.conf an LD_PRELOAD line goes right
# after the opening line of jciAAPA and jcinavi (and aap_service when libpatch.conf has
# use_protocol_v1_6 on, with its DSO); /etc/aap_system_attributes.xml and _UCP.xml are replaced.
# Differences: the shared mount lock is held before the sm files are read; every file is
# replaced only while it still has the bytes the new content was made from; each run keeps its
# own backups ($BASE/aatouch-backup/run-*: originals, plus written.md5 = what it wrote); a failure
# puts back what this run changed; a car where only a part of AA touch is present is refused. It
# does not restart the CMU (the caller does once at the end).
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

RUN=''    # this run's backup folder
UNDO=''   # what this run changed, newest first: "f:<path>" restored from backup, "d:<path>" removed
undo() {
    for u in $UNDO; do
        case "$u" in
            f:*) p=${u#f:}; b=$(backup_name_aa "$RUN" "$p")
                 w=$(awk -v p="$p" '$2==p {print $1}' "$RUN/written.md5" 2>/dev/null)
                 # only what this run wrote is put back (an unchanged file needs nothing)
                 c=$(md5 "$ROOT$p")
                 if [ "$c" = "$(md5 "$b")" ]; then :
                 elif [ -n "$w" ] && [ "$c" = "$w" ]; then put_file "$p" "$b" "$(md5 "$b")" "$w" || echo "UNDO FAILED: $p"
                 else echo "UNDO FAILED: $p changed by someone else"; fi;;
            d:*) rm -f "$ROOT${u#d:}" || echo "UNDO FAILED: ${u#d:}";;
        esac
    done
    rmdir "$ROOT$DEST" 2>/dev/null || :
}
backup_name_aa() { echo "$1/$(echo "$2" | sed 's#^/##; s#/#__#g').orig"; }
backup() {   # this run's copy of $1, synced before anything is written
    b=$(backup_name_aa "$RUN" "$1")
    cp -p "$ROOT$1" "$b.tmp" && sync && mv -f "$b.tmp" "$b" ||
        { rm -f "$b.tmp"; err "cannot back up $1"; return 1; }
}
give_up() { echo "FAIL: $*"; undo; finish_mounts; exit 1; }

aa_precheck() {   # everything install checks before it writes; nothing changes
    s=$(aa_status)
    [ "$s" = off ] || { echo "FAIL: AA touch is $s, not off"; return 1; }
    check_firmware || { echo 'FAIL: firmware is not NA 74.00.324A'; return 1; }
    for f in libpatch-blmjciaapa.so libpatch-svcjcinavi.so libpatch-aap_service.so resources/libpatch.conf \
             resources/aap_system_attributes.xml resources/aap_system_attributes_UCP.xml; do
        [ -s "$PKG/$f" ] || { echo "FAIL: package has no $f"; return 1; }
    done
    for f in $XMLS $SMS; do [ -f "$ROOT$f" ] || { echo "FAIL: no $f"; return 1; }; done
    V16=no; v16_on && V16=yes
    tmp=$ROOT/tmp/cmutune-aatouch.$$
    rm -rf "$tmp"; mkdir -p "$tmp" || { echo 'FAIL: no scratch'; return 1; }
    for f in $SMS; do
        sm_patched "$f" "$tmp/$(basename "$f")" || { rm -rf "$tmp"; echo "FAIL: $f: service lines not as expected"; return 1; }
    done
    return 0
}

aa_install() {
    lock_mounts   # held from before the sm files are read until the end
    aa_precheck || { finish_mounts; exit 1; }
    # the bytes each patched file was made from: a replace happens only while the file still has them
    for f in $SMS $XMLS; do eval "was_$(basename "$f" | tr '.-' '__')=$(md5 "$ROOT$f")"; done
    root_rw
    RUN=$BK/run-$(date +%Y%m%d%H%M%S 2>/dev/null)-$$
    n=0; while [ -e "$RUN" ]; do n=$((n + 1)); RUN=$BK/run-$(date +%Y%m%d%H%M%S 2>/dev/null)-$$-$n; done
    mkdir -p "$BK" && mkdir "$RUN" || give_up 'cannot create the backup folder'
    : > "$RUN/written.md5"
    # 1. the libraries and config (nothing loads them before sm.conf names them)
    mkdir -p "$ROOT$DEST" || give_up "cannot create $DEST"
    dsos='libpatch-blmjciaapa.so libpatch-svcjcinavi.so'; [ "$V16" = yes ] && dsos="$dsos libpatch-aap_service.so"
    for f in $dsos resources/libpatch.conf; do
        t=$DEST/$(basename "$f")
        cp "$PKG/$f" "$ROOT$t.tmp" && chmod 0644 "$ROOT$t.tmp" && mv -f "$ROOT$t.tmp" "$ROOT$t" ||
            { rm -f "$ROOT$t.tmp"; give_up "cannot copy $t"; }
        UNDO="d:$t $UNDO"; echo "$(md5 "$ROOT$t") $t" >> "$RUN/written.md5"
        [ "$(md5 "$ROOT$t")" = "$(md5 "$PKG/$f")" ] || give_up "verify failed: $t"
    done
    # 2. the AA system attribute files, 3. the service lines
    for f in $XMLS $SMS; do
        case "$f" in /jci/sm/*) src=$tmp/$(basename "$f");; *) src=$PKG/resources/$(basename "$f");; esac
        eval "was=\$was_$(basename "$f" | tr '.-' '__')"
        [ "$(md5 "$ROOT$f")" = "$was" ] || give_up "concurrent edit: $f"
        backup "$f" || give_up "backup $f"
        [ "$(md5 "$(backup_name_aa "$RUN" "$f")")" = "$was" ] || give_up "backup differs: $f"
        echo "$(md5 "$src") $f" >> "$RUN/written.md5"; sync
        UNDO="f:$f $UNDO"
        put_file "$f" "$src" "$(md5 "$src")" "$was" || give_up "write $f"
    done
    rm -rf "$tmp"
    [ "$(aa_status)" = on ] || give_up 'AA touch not on after the write'
    # the install "remove" takes back: named here, not found by sorting (the clock can reset)
    echo "$RUN" > "$BK/last.tmp" && mv -f "$BK/last.tmp" "$BK/last" || give_up 'cannot record the install'
    sync
    finish_mounts || { echo "RO-FAIL: AA touch on"; exit 0; }
    echo 'AA touch on'
}

# Take back the newest install: only when every file it wrote still has the bytes it wrote.
aa_remove() {
    lock_mounts
    RUN=$(cat "$BK/last" 2>/dev/null)
    case "$RUN" in "$BK"/run-*) ;; *) RUN=;; esac
    [ -n "$RUN" ] && [ -s "$RUN/written.md5" ] || { finish_mounts; echo 'FAIL: no AA touch install to take back'; exit 1; }
    while read -r w p; do
        [ "$(md5 "$ROOT$p")" = "$w" ] || { finish_mounts; echo "FAIL: $p changed since AA touch was added"; exit 1; }
    done < "$RUN/written.md5"
    root_rw
    UNDO=; while read -r w p; do case "$p" in "$DEST"/*) UNDO="d:$p $UNDO";; *) UNDO="f:$p $UNDO";; esac; done < "$RUN/written.md5"
    out=$(undo); echo "$out"
    if echo "$out" | grep -q 'UNDO FAILED'; then finish_mounts; echo 'FAIL: AA touch not fully taken back'; exit 1; fi
    rm -f "$BK/last"; mv -f "$RUN" "$RUN.removed" 2>/dev/null || :
    sync
    finish_mounts || { echo "RO-FAIL: AA touch off"; exit 0; }
    echo 'AA touch off'
}

case "${1:-}" in
    status) echo "aatouch: $(aa_status)";;
    check) if aa_precheck; then rm -rf "$tmp"; echo 'AA touch can be added'; else exit 1; fi;;
    install) aa_install;;
    remove) aa_remove;;
    *) echo 'usage: aatouch.sh status | check | install | remove' >&2; exit 2;;
esac
