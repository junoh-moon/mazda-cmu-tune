#!/bin/sh
# Menu 3 (and the touch SAVE LOGS button) after a successful capture freeze
# and export: delete the exported journal files from the CMU, so the next
# export carries only the boots after this one (owner request 2026-11-03,
# validation/PRUNE_EXPORTED_LOGS_2026-11-03.md). Fail closed: nothing is
# deleted unless every check passes, and then only the rotating journals
# (trace.N.jsonl, collector.N.jsonl, pimu.N.jsonl and the collector's gzip
# archives collector.N.jsonl.gz, validation/LOG_COMPRESSION_2026-11-04.md, and
# the trace archives trace.N.jsonl.gz, validation/LOG_RETENTION_10H_2026-11-13.md,
# and the RAW stream raw.N.jsonl.gz, validation/TUNNEL_RAW_HOLD_2026-11-15.md).
# The archive may be a plain .tar or a .tar.gz. State files the features
# need (guard, G3 heading record, markers, installation record) stay.
#   - this boot's writers stopped: capture.done holds the current boot ID,
#     no collector PID marker, the collector lock is free;
#   - the archive on the USB re-reads to the checksum written next to it;
#   - every journal to delete is listed in the archive with its current size.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
[ "$#" = 1 ] || fail 'Usage: sh prune_logs.sh /usb/mx5dr-logs-....tar[.gz]'
archive=$1
case "$archive" in /*.tar|/*.tar.gz) ;; *) fail 'Archive must be an absolute .tar or .tar.gz path; nothing deleted';; esac
regular "$archive"
regular "$archive.sha256"
validate_persist
if [ -z "$ROOT" ] && { [ -e "$persist/waa" ] || [ -L "$persist/waa" ]; }; then lock_mounts; fi
logs=$BASE/logs
[ -d "$BASE" ] && [ ! -L "$BASE" ] && [ -d "$logs" ] && [ ! -L "$logs" ] ||
    fail 'Missing or symlink log directory; nothing deleted'
persist_path=$(CDPATH= cd -P -- "$persist" && pwd -P) || fail 'Cannot resolve persistent storage; nothing deleted'
archive_dir=$(CDPATH= cd -P -- "$(dirname -- "$archive")" && pwd -P) || fail 'Cannot resolve the archive directory; nothing deleted'
case "$archive_dir/" in "$persist_path/"*) fail 'Archive is inside persistent storage, not on the USB; nothing deleted';; esac

# 1. Nothing of this boot writes the journals any more.
regular "$ROOT/proc/sys/kernel/random/boot_id"
boot_id=$(cat "$ROOT/proc/sys/kernel/random/boot_id")
valid_boot_id "$boot_id" || fail 'Invalid current boot ID; nothing deleted'
[ -f "$logs/capture.done" ] && [ ! -L "$logs/capture.done" ] ||
    fail 'No capture freeze acknowledgement; nothing deleted'
[ "$(cat "$logs/capture.done")" = "$boot_id" ] ||
    fail 'Capture freeze acknowledgement is not from this boot; nothing deleted'
[ ! -e "$logs/collector.pid" ] && [ ! -L "$logs/collector.pid" ] ||
    fail 'Collector PID marker present; nothing deleted'
if [ -e "$logs/collector.lock" ] || [ -L "$logs/collector.lock" ]; then
    regular "$logs/collector.lock"
    ( exec 7< "$logs/collector.lock" && flock -n 7 ) 2>/dev/null ||
        fail 'Collector still holds its lock; nothing deleted'
fi

# 2. The archive on the USB is the one export_logs.sh wrote.
sync
want=$(awk 'NR==1{print $1}' "$archive.sha256")
have=$(hash "$archive") || fail 'Cannot re-read the archive; nothing deleted'
[ -n "$want" ] && [ "$have" = "$want" ] || fail 'Archive checksum does not match; nothing deleted'

if [ -e "$persist/waa" ] || [ -L "$persist/waa" ]; then
    waa_recovery_helper waa_export.sh || fail 'Cannot verify the export helper. Use the matching wireless trial USB stick; nothing deleted.'
    . "$waa_helper"
    { [ -e "$persist/waa/daemon.stop" ] || [ -L "$persist/waa/daemon.stop" ]; } &&
        waa_verified "$archive" || fail 'Wireless export no longer matches; nothing deleted'
    waa_saved=yes
fi
# The wireless stop marker after a reset in a wireless boot (the guard's reason
# reset-in-wireless-boot) is cleared by a verified, completed save: only after the exported
# journals were deleted and synced (or there were none), and only when its exact bytes are in
# the archive (the receipt row, checked again here). The owner's setting (guard/waa-on) is not touched: it applies again by itself.
# The product's own logs/disable-next-start and bt-fail are not touched. The rows say what is
# true: cleared, kept (the file is still there) or unlinked_not_synced (its removal may not
# survive a power cut). The exit trap's read-only remount comes after the row; no commit
# protocol spans that boundary.
waa_clear_latch() {
    [ "${waa_saved:-no}" = yes ] || return 0
    latch=$persist/waa/disable-next-start
    [ -f "$latch" ] && [ ! -L "$latch" ] && waa_private_dir "$persist/waa" && waa_verified "$archive" &&
        latch_sum=$(hash "$latch") &&
        awk -v row="$latch_sum  disable-next-start" '$0 == row {found = 1} END {exit !found}' "$persist/waa/export.verified" ||
        return 0
    # only the reset-in-a-wireless-start reason; a Bluetooth or setup reason stays until
    # REMOVE + INSTALL (clearing it would only buy the same failure again)
    if ! awk 'NR == 1 && $1 == "reason=reset-in-wireless-boot" {ok = 1} END {exit !(ok && NR == 1)}' "$latch"; then
        echo 'waa_latch=kept file=disable-next-start reason=not_a_reset'
        return 0
    fi
    ALLOW_REMOUNT=1
    mount_rw "$persist"
    if ! rm -f "$latch" || [ -e "$latch" ] || [ -L "$latch" ]; then
        echo 'waa_latch=kept file=disable-next-start reason=remove_failed'
    elif sync; then
        echo "waa_latch=cleared file=disable-next-start reason=verified_export archive=${archive##*/}"
    else
        echo 'waa_latch=unlinked_not_synced file=disable-next-start reason=sync_failed'
    fi
}

# 3. Each journal is in the archive with its current size.
case "$archive" in
    *.tar.gz)
        prepare_gzip_helper || fail 'Cannot read a compressed archive without the zlib helper; nothing deleted'
        # The whole stream must decode (a cut or corrupt gzip fails here).
        "$GZ" --gunzip < "$archive" > /dev/null || fail 'Archive does not decompress; nothing deleted'
        listing=$("$GZ" --gunzip < "$archive" | tar -tvf -) || fail 'Cannot list the archive; nothing deleted'
        remove_gzip_helper;;
    *) listing=$(tar -tvf "$archive") || fail 'Cannot list the archive; nothing deleted';;
esac
prefix=${BASE#/}/logs/
victims=
count=0
bytes=0
for journal in "$logs"/trace.[0-9].jsonl "$logs"/collector.[0-9].jsonl "$logs"/pimu.[0-9].jsonl \
               "$logs"/collector.[0-9].jsonl.gz "$logs"/collector.[0-9][0-9].jsonl.gz \
               "$logs"/trace.[0-9].jsonl.gz "$logs"/trace.[0-9][0-9].jsonl.gz "$logs"/raw.[0-9]*.jsonl.gz; do
    [ -e "$journal" ] || [ -L "$journal" ] || continue
    [ -f "$journal" ] && [ ! -L "$journal" ] || fail "Not a regular file: ${journal##*/}; nothing deleted"
    size=$(wc -c < "$journal") || fail "Cannot read ${journal##*/}; nothing deleted"
    printf '%s\n' "$listing" | awk -v p="$prefix${journal##*/}" -v s="$size" \
        '$NF==p && $3==s {found=1} END{exit !found}' ||
        fail "${journal##*/} is not in the archive with its current size; nothing deleted"
    victims="$victims $journal"
    count=$((count + 1))
    bytes=$((bytes + size))
done
if [ "$count" = 0 ]; then
    waa_clear_latch   # every check passed and nothing else to delete
    echo 'prune=nothing_to_delete'
    exit 0
fi

ALLOW_REMOUNT=1
mount_rw "$persist"
deleted=0
for journal in $victims; do
    rm -f "$journal" || fail "Deleted $deleted of $count exported journals, then failed at ${journal##*/}; the rest stay"
    deleted=$((deleted + 1))
done
sync
waa_clear_latch   # the journals are deleted and synced
echo "prune=done files=$count bytes=$bytes (exported journals deleted from the CMU; the USB archive is now the only copy)"
