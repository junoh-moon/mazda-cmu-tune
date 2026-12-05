#!/bin/sh
# Sourced by packaging entrypoints. No eval; no execution of firmware files.
set -eu
umask 022
ROOT=${MX5DR_FIXTURE_ROOT:-}
case "$ROOT" in ''|/*) ;; *) echo 'Fixture root must be absolute' >&2; exit 2;; esac
if [ -n "$ROOT" ]; then
    [ "$ROOT" != / ] && [ -f "$ROOT/.mx5dr-fixture" ] || { echo 'Not a marked fixture root' >&2; exit 2; }
    ROOT=${ROOT%/}
fi
[ -n "$ROOT" ] || [ "$(id -u)" = 0 ] || { echo "Root installation shell required" >&2; exit 2; }
BASE=$ROOT/data_persist/mx5-aa-dr
TOKEN=/data_persist/mx5-aa-dr/libmx5dr.so
TAP_TOKEN=/data_persist/mx5-aa-dr/libmx5dr-vimtap.so
LDS_TOKEN=/data_persist/mx5-aa-dr/libmx5dr-ldstap.so
BT_XML=/data_persist/mx5-aa-dr/bt/BdsConfiguration.xml
BT_ARG=" -configFilePath $BT_XML"
WAA_TOKEN=/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so
WAA_XML=/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml
WAA_AAC_TOKEN=/data_persist/mx5-aa-dr/waa/libwaa-aacfix.so
LOCK=$ROOT/data_persist/.mx5dr-install-lock
MOUNT_LOCK=$ROOT/tmp/.mx5dr-mount.lock
MOUNT_LOCKED=0
REMOUNTED=''
LOCKED=0
ARM_PENDING=0
PERSIST_PENDING=0
fail() { echo "mx5dr: $*" >&2; exit 1; }
hash() (
    # A stock CMU need not have sha256sum (or its optional -c mode). FAT USB
    # can be noexec and loses executable bits: run our static helper from /tmp.
    if command -v sha256sum >/dev/null 2>&1; then
        result=$(sha256sum "$1") || exit 1
    else
        regular "$HERE/mx5dr-sha256"
        hash_tmp=$(mktemp -d /tmp/mx5dr-hash.XXXXXX) || exit 1
        trap 'rm -f "$hash_tmp/hash"; rmdir "$hash_tmp"' 0
        cp "$HERE/mx5dr-sha256" "$hash_tmp/hash" || exit 1
        chmod 0700 "$hash_tmp/hash" || exit 1
        result=$("$hash_tmp/hash" "$1") || exit 1
    fi
    digest=${result%% *}
    [ "${#digest}" = 64 ] || exit 1
    case "$digest" in *[!0-9a-f]*) exit 1;; esac
    printf '%s\n' "$digest"
)
verify_bundle_manifest() {
    regular "$HERE/SHA256SUMS"
    entries=0
    while read -r expected relative || [ -n "$expected$relative" ]; do
        [ "${#expected}" = 64 ] || fail 'Invalid bundle manifest digest'
        case "$expected" in *[!0-9a-f]*) fail 'Invalid bundle manifest digest';; esac
        case "$relative" in
            ''|/*|..|../*|*/../*|*/..|*[!A-Za-z0-9_./-]*) fail 'Invalid bundle manifest path';;
        esac
        regular "$HERE/$relative"
        actual=$(hash "$HERE/$relative") || fail "Cannot hash bundle file: $relative"
        [ "$actual" = "$expected" ] || fail "Bundle checksum mismatch: $relative; no installation changes made"
        entries=$((entries + 1))
    done < "$HERE/SHA256SUMS"
    [ "$entries" -gt 0 ] || fail 'Empty bundle manifest'
}
# Optional USB code must match its own entry without checking unrelated files.
verify_bundle_file() (
    regular "$HERE/SHA256SUMS"
    regular "$HERE/$1"
    expected=$(awk -v n="$1" '$2==n {v=$1; count++} END {if (count!=1) exit 1; print v}' "$HERE/SHA256SUMS") || exit 1
    actual=$(hash "$HERE/$1") && [ "$actual" = "$expected" ]
)
regular() { [ -f "$1" ] && [ ! -L "$1" ] || fail "Not a regular non-symlink file: $1"; }
# gzip helper (validation/LOG_COMPRESSION_2026-11-04.md): the bundle's own
# collector in --gzip/--gunzip mode (stdin -> stdout through the CMU's zlib),
# copied to /tmp like the hash helper because FAT USB can be noexec, and only
# after its bundle checksum matches. Sets GZ; leaves it empty when unavailable
# (callers then keep the plain tar). Fixtures use only an explicit host helper.
GZ=''
GZ_DIR=''
prepare_gzip_helper() {
    GZ=''
    if [ -n "$ROOT" ]; then
        [ -n "${MX5DR_TEST_GZIP_HELPER:-}" ] && [ -x "$MX5DR_TEST_GZIP_HELPER" ] || return 1
        GZ=$MX5DR_TEST_GZIP_HELPER
        return 0
    fi
    [ -f "$HERE/mx5dr-collector" ] && [ ! -L "$HERE/mx5dr-collector" ] &&
        [ -f "$HERE/mx5dr-collector.sha256" ] && [ ! -L "$HERE/mx5dr-collector.sha256" ] || return 1
    gz_want=$(awk 'NR==1{print $1}' "$HERE/mx5dr-collector.sha256") || return 1
    gz_have=$(hash "$HERE/mx5dr-collector") || return 1
    [ -n "$gz_want" ] && [ "$gz_have" = "$gz_want" ] || return 1
    GZ_DIR=$(mktemp -d /tmp/mx5dr-gzip.XXXXXX) || { GZ_DIR=''; return 1; }
    if cp "$HERE/mx5dr-collector" "$GZ_DIR/gz" && chmod 0700 "$GZ_DIR/gz" &&
        printf 'probe' | "$GZ_DIR/gz" --gzip > /dev/null 2>&1; then
        GZ=$GZ_DIR/gz
        return 0
    fi
    remove_gzip_helper
    return 1
}
remove_gzip_helper() {
    if [ -n "$GZ_DIR" ]; then
        rm -f "$GZ_DIR/gz" "$GZ_DIR/tar.rc"
        rmdir "$GZ_DIR" 2>/dev/null || :
    fi
    GZ_DIR=''
    GZ=''
}
collector_user() {
    # The shipped passwd update names UID 0 "cmu". Use its existing service
    # account for the separate collector; do not rewrite factory accounts.
    cmu_uid=$(id -u cmu) || fail 'cmu account unavailable'
    if [ "$cmu_uid" != 0 ]; then
        printf '%s\n' cmu
    else
        service_uid=$(id -u service) || fail 'service account unavailable'
        [ "$service_uid" != 0 ] || fail 'service must have a nonzero UID'
        printf '%s\n' service
    fi
}
cleanup() {
    rc=${1:-$?}
    trap - 0
    trap '' HUP INT TERM
    remove_gzip_helper
    # A caught signal or failed post-arm diagnostic publication must not leave
    # a live authorization. This cannot cover abrupt power loss.
    if [ "$PERSIST_PENDING" = 1 ]; then
        rm -f "$BASE/guard/persist" || rc=1
        sync || rc=1
    fi
    if [ "$ARM_PENDING" = 1 ]; then
        rm -f "$BASE/guard/arm" || rc=1
        rm -f "$BASE/guard/armed-boot.new.$$" || rc=1
        sync || rc=1
    fi
    if [ "$LOCKED" = 1 ]; then
        # Only this process's staging names, never another install's backups.
        for staged in "$ROOT/usr/bin/autostart.mx5dr-new.$$" "$ROOT/usr/bin/autostart.mx5dr-remove.$$" \
            "$ROOT/jci/sm/sm.conf.mx5dr-remove.$$" "$ROOT/jci/sm/sm_WCP.conf.mx5dr-remove.$$" \
            "$BASE"/*.new.$$ "$BASE/guard"/*.new.$$ "$BASE/tools"/*.new.$$ \
            "$ROOT/jci/sm"/*.mx5dr-remove.$$.tap.$$ "$BASE/guard"/*.new.$$.tap.$$ \
            "$ROOT/jci/sm"/*.mx5dr-remove.$$.lds.$$ "$BASE/guard"/*.new.$$.lds.$$ \
            "$BASE/guard"/*.new.$$.bt.$$ "$ROOT/jci/sm"/*.mx5dr-remove.$$.bt.$$ "$BASE/bt"/*.new.$$ \
            "$BASE/waa"/*.new.$$ "$BASE/waa/ap"/*.new.$$; do
            [ ! -f "$staged" ] || rm -f "$staged" || rc=1
        done
        rm -f "$LOCK/pid" || rc=1
        rmdir "$LOCK" || rc=1
    fi
    if [ "$LOCKED" = 1 ] || [ -n "$REMOUNTED" ]; then sync || rc=1; fi
    for mp in $REMOUNTED; do mount -o remount,ro "$mp" || { echo "RESTORE READ-ONLY FAILED: $mp" >&2; rc=1; }; done
    # Keep the process lock until restoration finishes. Never unlink its inode:
    # another invocation may already have it open. Exit also releases it on error.
    if [ "$MOUNT_LOCKED" = 1 ]; then exec 9>&-; fi
    # Preserve an explicit caller failure (e.g. unresolved authorization).
    [ "${1:-0}" = 0 ] || exit "$1"
    exit "$rc"
}
trap cleanup 0
trap 'exit 1' HUP INT TERM
validate_persist() {
    persist=$ROOT/data_persist
    if [ -L "$persist" ]; then
        case "$(readlink "$persist")" in
            /mnt/data_persist|mnt/data_persist) persist=$ROOT/mnt/data_persist;;
            *) fail 'Unexpected data_persist link target';;
        esac
        if [ -L "$ROOT/mnt" ]; then
            case "$(readlink "$ROOT/mnt")" in
                /tmp/mnt|tmp/mnt) persist=$ROOT/tmp/mnt/data_persist;;
                *) fail 'Unexpected mnt link target';;
            esac
        fi
    fi
    [ -d "$persist" ] && [ ! -L "$persist" ] || fail 'Missing persistent storage directory'
    BASE=$persist/mx5-aa-dr
    LOCK=$persist/.mx5dr-install-lock
}
lock() {
    mkdir "$LOCK" || fail 'Install lock present: another menu is running, or an earlier run was interrupted. If nothing else runs, choose 4, then 1 again.'
    LOCKED=1; echo "$$" > "$LOCK/pid"
}
# Menu 4 recovery of an install lock left by an interrupted run (power loss,
# killed shell). Every installer, rearm, uninstall and purge takes the kernel
# mount lock (lock_mounts) before it creates the lock directory and keeps it
# until the directory is removed, so holding that lock ourselves proves no
# live run owns the directory. Without that proof nothing is removed. Only the
# directory and its one pid file are removed; anything else refuses.
reclaim_stale_lock() {
    STALE_LOCK_RECLAIMED=no
    [ -e "$LOCK" ] || [ -L "$LOCK" ] || return 0
    [ -d "$LOCK" ] && [ ! -L "$LOCK" ] || fail 'Install lock is not a directory; nothing changed'
    [ "$MOUNT_LOCKED" = 1 ] || fail 'Install lock present and its owner cannot be checked; another menu may be running. Nothing changed.'
    for stale_entry in "$LOCK"/* "$LOCK"/.[!.]* "$LOCK"/..?*; do
        [ -e "$stale_entry" ] || [ -L "$stale_entry" ] || continue
        [ "$stale_entry" = "$LOCK/pid" ] && [ -f "$stale_entry" ] && [ ! -L "$stale_entry" ] ||
            fail 'Install lock holds unexpected entries; nothing changed'
    done
    rm -f "$LOCK/pid" || fail 'Cannot remove the stale install lock'
    rmdir "$LOCK" || fail 'Cannot remove the stale install lock'
    sync
    STALE_LOCK_RECLAIMED=yes
    echo 'Removed an install lock left by an interrupted run.'
}
lock_mounts() {
    [ "$MOUNT_LOCKED" = 0 ] || return 0
    if [ ! -e "$MOUNT_LOCK" ]; then
        (set -C; umask 077; : > "$MOUNT_LOCK") 2>/dev/null || :
    fi
    regular "$MOUNT_LOCK"
    [ -O "$MOUNT_LOCK" ] || fail 'Mount lock belongs to another UID'
    chmod 0600 "$MOUNT_LOCK"
    exec 9<> "$MOUNT_LOCK"
    flock -n 9 || fail 'Another installer or USB export is active'
    MOUNT_LOCKED=1
}
mount_rw() {
    if [ -n "$ROOT" ]; then
        # Fixtures never remount. MX5DR_FIXTURE_MOUNT_LOCK=1 makes a fixture
        # take the same kernel lock as the CMU (interrupted-install tests).
        [ "${MX5DR_FIXTURE_MOUNT_LOCK:-}" != 1 ] || lock_mounts
        return 0
    fi
    # Stock BusyBox has flock. Serialize before inspecting the mount table,
    # including the gap after persistent lock removal and before remount,ro.
    lock_mounts
    # Follow the CMU's /data_persist alias before selecting its filesystem.
    # /proc/mounts can contain both rootfs / rw and /dev/root / ro. The last
    # equal-length entry is the effective mount, not the first rootfs entry.
    resolved=$(CDPATH= cd -P -- "$1" && pwd -P) || fail "Cannot resolve directory: $1"
    mp=$(awk -v p="$resolved" '$2=="/" || p==$2 || index(p,$2"/")==1 {if(length($2)>=n){n=length($2);m=$2;o=$4}} END{print m" "o}' /proc/mounts)
    set -- $mp
    [ "$#" = 2 ] || fail 'Cannot determine mount state'
    case "$1" in *\\*|*[!A-Za-z0-9_./-]*) fail 'Unsupported mount path';; esac
    case ",$2," in
      *,ro,*)
        [ "$ALLOW_REMOUNT" = 1 ] || fail "Read-only mount $1; remount disabled by --no-remount"
        mount -o remount,rw "$1" || fail "Cannot remount $1"
        REMOUNTED="$1 $REMOUNTED"
        ;;
    esac
}
prepare_storage() {
    validate_persist
    mount_rw "$persist"
    lock
    [ ! -L "$BASE" ] || fail 'Symlink installation directory'
    mkdir -p "$BASE" "$BASE/logs" "$BASE/backups"
    [ ! -L "$BASE/logs" ] && [ ! -L "$BASE/backups" ] || fail 'Symlink storage directory'
    chmod 0755 "$BASE" "$BASE/backups"
    chmod 0750 "$BASE/logs"
}
storage_free_kib() {
    # -P prevents wrapped device rows; -k pins units on both host and OEM BusyBox.
    space_df=$(LC_ALL=C df -Pk "$1") || return 1
    printf '%s\n' "$space_df" | awk 'NR==2 && NF>=6 && $4 ~ /^[0-9]+$/ {free=$4; valid=1}
        END {if(!valid || NR!=2) exit 1; print free}'
}
require_trial_space() {
    # Count only the remaining log allocation, not another full copy of logs
    # already on the volume. Keep 8 MiB + 64 KiB as in runtime/storage.h, plus
    # 1 MiB for helpers, guard files, configuration backups/staging and
    # filesystem overhead. $1 is the new binary payload size; existing mapped
    # binaries may persist. The caps are the ones this installation writes to
    # mx5dr.conf (set_config) and the collector's own caps for that profile:
    # persistent BETA 3 x 16 MiB trace plus 40 MiB of gzip archives
    # (start_collector.sh) plus the 64 MiB RAW stream (raw.N.jsonl.gz),
    # collector 2 x 1 MiB plus 4 MiB of gzip archives,
    # phone channel
    # 2 x 1 MiB (counted although it is off by default: menu 11 can turn it on
    # without a new check); one-boot trials 3 x 40 MiB and collector 2 x 4 MiB.
    validate_persist
    space_free=$(storage_free_kib "$persist") || fail 'Cannot inspect persistent free space'
    space_missing=0
    space_reclaim=0
    if [ "${POLICY:-}" = persistent ]; then
        space_trace=16777216; space_collector=1048576
    else
        space_trace=41943040; space_collector=4194304
    fi
    if [ "$MODE" != OFF ]; then
        [ ! -L "$BASE" ] && [ ! -L "$BASE/logs" ] || fail 'Symlink log storage'
        # trace.3.jsonl: the closed file start_collector.sh takes out of the
        # ring while it is being archived (LOG_RETENTION_10H_2026-11-13).
        for entry in trace.0.jsonl:$space_trace trace.1.jsonl:$space_trace trace.2.jsonl:$space_trace \
                     trace.3.jsonl:$space_trace \
                     collector.0.jsonl:$space_collector collector.1.jsonl:$space_collector \
                     pimu.0.jsonl:1048576 pimu.1.jsonl:1048576; do
            name=${entry%:*}; cap=${entry#*:}; bytes=0
            if [ -e "$BASE/logs/$name" ] || [ -L "$BASE/logs/$name" ]; then
                regular "$BASE/logs/$name"
                bytes=$(wc -c < "$BASE/logs/$name")
                if [ "$bytes" -gt "$cap" ]; then
                    case "${POLICY:-}:$name" in
                        # prune_oversize_traces removes it after the lock.
                        persistent:trace.1.jsonl|persistent:trace.2.jsonl)
                            space_reclaim=$((space_reclaim + bytes)); bytes=0;;
                        *) bytes=$cap;;
                    esac
                fi
            fi
            space_missing=$((space_missing + cap - bytes))
        done
        # Gzip archives (LOG_COMPRESSION_2026-11-04, LOG_RETENTION_10H_2026-11-13):
        # collector 4 MiB, trace 40 MiB.
        for archive_set in collector:4194304 trace:41943040; do
            archive_bytes=0
            for archive_path in "$BASE"/logs/${archive_set%:*}.[0-9].jsonl.gz "$BASE"/logs/${archive_set%:*}.[0-9][0-9].jsonl.gz; do
                [ -e "$archive_path" ] || [ -L "$archive_path" ] || continue
                regular "$archive_path"
                archive_bytes=$((archive_bytes + $(wc -c < "$archive_path")))
            done
            [ "$archive_bytes" -le "${archive_set#*:}" ] || archive_bytes=${archive_set#*:}
            space_missing=$((space_missing + ${archive_set#*:} - archive_bytes))
        done
        # RAW stream of the persistent profile (runtime raw_hold.h,
        # TUNNEL_RAW_HOLD_2026-11-15): raw.N.jsonl.gz within 64 MiB.
        if [ "${POLICY:-}" = persistent ]; then
            raw_bytes=0
            for raw_path in "$BASE"/logs/raw.[0-9]*.jsonl.gz; do
                [ -e "$raw_path" ] || [ -L "$raw_path" ] || continue
                regular "$raw_path"
                raw_bytes=$((raw_bytes + $(wc -c < "$raw_path")))
            done
            [ "$raw_bytes" -le 67108864 ] || raw_bytes=67108864
            space_missing=$((space_missing + 67108864 - raw_bytes))
        fi
    fi
    space_free=$((space_free + space_reclaim / 1024))
    # The BETA bundle carries the ODbL tunnel database (under 1 MiB) next to
    # the worker (validation/TUNNEL_MAP_STEER_2026-11-14.md); it is copied into
    # the persistent directory, so it counts in the same free-space decision.
    space_map=0
    [ "${MODE:-}" != BETA ] || space_map=1024
    space_need=$((8192 + 64 + 1024 + space_map + (space_missing + $1 + 1023) / 1024))
    echo "storage_available_kib=$space_free required_kib=$space_need remaining_log_kib=$(((space_missing + 1023) / 1024)) reserve_kib=8192 map_db_kib=$space_map reclaimed_old_trace_kib=$((space_reclaim / 1024))"
    [ "$space_free" -ge "$space_need" ] || fail 'Insufficient persistent space; installation/rearm not started. Export existing logs and inspect storage while parked.'
}
# Persistent installs only: rotated trace files above the persistent cap (the
# 40 MiB files of earlier builds) are removed. trace.0 is never touched: the
# running product may still append to it; the runtime rotates it at its next
# start and the next menu 1 removes it then. Regular files only.
prune_oversize_traces() {
    [ "${POLICY:-}" = persistent ] || return 0
    for name in trace.1.jsonl trace.2.jsonl; do
        old_trace=$BASE/logs/$name
        [ -f "$old_trace" ] && [ ! -L "$old_trace" ] || continue
        old_bytes=$(wc -c < "$old_trace") || continue
        [ "$old_bytes" -gt 16777216 ] || continue
        rm -f "$old_trace" || fail "Cannot remove the oversize old trace file $name"
        echo "Removed old $name ($old_bytes bytes, above the 16 MiB cap of this version)."
    done
}
# Installation backup sets (backups/YYYYMMDDTHHMMSS-<pid>). Prints one line
# "<seq> <original> <name>" per set; seq is the set's tx-seq number, 0 when
# absent or invalid (sets of earlier builds, which are therefore the oldest);
# original is 1 when all three *.before copies exist and carry no package
# block or token (a record of the vehicle before this package, the basis of
# the menu 6 comparison), else 0.
backup_set_list() {
    for backup_set in "$BASE"/backups/*; do
        backup_name=${backup_set##*/}
        case "$backup_name" in
            [0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]T[0-9][0-9][0-9][0-9][0-9][0-9]-*) ;;
            *) continue;;
        esac
        case "${backup_name#*-}" in ''|*[!0-9]*) continue;; esac
        [ -d "$backup_set" ] && [ ! -L "$backup_set" ] || continue
        backup_seq=0
        if [ -f "$backup_set/tx-seq" ] && [ ! -L "$backup_set/tx-seq" ]; then
            backup_seq=$(awk 'NR==1 && /^[0-9]+$/ && length($0)<=9 {v=$0} END {print v+0}' "$backup_set/tx-seq" 2>/dev/null) || backup_seq=0
        fi
        backup_original=1
        for backup_file in autostart sm.conf sm_WCP.conf; do
            backup_before=$backup_set/$backup_file.before
            if [ -f "$backup_before" ] && [ ! -L "$backup_before" ]; then
                ! grep -q -e 'MX5DR ONE-BOOT' -e '/mx5-aa-dr/' -e 'libmx5dr' "$backup_before" 2>/dev/null || backup_original=0
            else
                backup_original=0
            fi
            # A record without its digest file is incomplete for menu 6 as well.
            if [ ! -f "$backup_before.sha256" ] || [ -L "$backup_before.sha256" ]; then
                backup_original=0
            fi
        done
        printf '%s %s %s\n' "$backup_seq" "$backup_original" "$backup_name"
    done
}
backup_set_seq_max() {
    backup_set_list | awk 'BEGIN {m=0} $1+0>m {m=$1+0} END {print m}'
}
# Keeps the 3 newest sets (highest seq; equal seq: highest name) and, when
# none of them is an original pre-install record, also the newest original
# one; removes the others. Only directories with a backup set name; never a
# symlink.
prune_backup_sets() {
    backup_old=$(backup_set_list | awk '
        {seq[NR]=$1+0; orig[NR]=$2+0; name[NR]=$3}
        function newer(i, j) { return !j || seq[i]>seq[j] || (seq[i]==seq[j] && name[i]>name[j]) }
        END {
            for (round=1; round<=3; round++) {
                best=0
                for (i=1; i<=NR; i++) if (!kept[i] && newer(i, best)) best=i
                if (best) { kept[best]=1; if (orig[best]) have=1 }
            }
            if (!have) {
                best=0
                for (i=1; i<=NR; i++) if (!kept[i] && orig[i] && newer(i, best)) best=i
                if (best) kept[best]=1
            }
            for (i=1; i<=NR; i++) if (!kept[i]) print name[i]
        }') || return 1
    for backup_name in $backup_old; do
        backup_set=$BASE/backups/$backup_name
        [ -d "$backup_set" ] && [ ! -L "$backup_set" ] || continue
        rm -rf "$backup_set" || fail "Cannot remove the old backup set $backup_name"
    done
}
# Owner switches (markers in the package directory, read once at CMU start by
# the guard, runtime and collector). The experimental feature menu 1 switches
# OFF on every installation: bt-off (phone Bluetooth channel; the guard then
# starts the stock bds arguments). g3-garage-off (garage heading carry) is an
# owner switch only: menu 1 clears it (default ON,
# validation/G3_GARAGE_DEFAULT_ON_2026-11-10.md), menu 12 writes it.
# tunnelmap-off (map-aided tunnel heading, default ON,
# validation/TUNNEL_MAP_STEER_2026-11-14.md) has no menu: a file of that name
# in the package directory turns the map off; menu 1 clears it. low-gyro-off
# (low-speed gyro in GPS outages, default ON,
# validation/ENTRY_HEADING_LOWSPEED_GYRO_2026-11-14.md) works the same way.
EXPERIMENTAL_MARKERS='bt-off'
OWNER_MARKERS='vimchan-off g3-off acc-cap-off diag bt-off g3-garage-off tunnelmap-off low-gyro-off'
# The garage heading chain files in logs/ (runtime g3_heading.h): the
# previous-product-boot token and the worker-boot file. Menu 4 removes both;
# menu 1 only the token (a running worker may still use its boot file).
G3_TOKEN_FILES='g3-last-start g3-worker-boot'
# The stock side's last audio source and AA resume lines when a SAVE LOGS or
# INSTALL stop began (survey 2026-11-25: after such a stop the next boot
# begins on FM; the stock erases its resume info at an ignition-on end).
# process-log archives its 512 KiB running log, advances count.bin, then
# unlinks the live file. A stock line can straddle the rotation boundary.
stock_resume_rows() {
    printf 'stock_resume.uptime=%s\n' "$(awk 'NR==1 {print $1}' "$ROOT/proc/uptime" 2>/dev/null)"
    sr_dir=$ROOT/var/log/running_log
    sr_log=$sr_dir/log
    sr_count=$sr_dir/count.bin
    sr_archive=
    if [ -f "$sr_count" ] && [ ! -L "$sr_count" ]; then
        # The little-endian next index is exactly four bytes, from 1 to 10000
        # after a committed rotation. The next archive may still be incomplete.
        set -- $(od -An -N5 -tu1 "$sr_count" 2>/dev/null)
        if [ "$#" -eq 4 ] && [ "$3" -eq 0 ] && [ "$4" -eq 0 ]; then
            sr_next=$(($2 * 256 + $1))
            if [ "$sr_next" -ge 1 ] && [ "$sr_next" -le 10000 ]; then
                sr_last=$(printf '%s/log_%04d.tar.gz' "$sr_dir" "$((sr_next - 1))")
                if [ -f "$sr_last" ] && [ ! -L "$sr_last" ] && [ "$(stat -c %s "$sr_last")" -le 131072 ]; then
                    sr_archive=$sr_last
                fi
            fi
        fi
    fi
    [ -f "$sr_log" ] && [ ! -L "$sr_log" ] || sr_log=
    if [ -z "$sr_archive$sr_log" ]; then printf 'stock_resume.status=no_log\n'; return 0; fi
    {
        if [ -n "$sr_archive" ]; then
            # One member, with a bound on the expanded tar stream as well.
            gzip -dc "$sr_archive" | head -c 1048576 | tar -xOf - log || printf '\n'
        fi
        if [ -n "$sr_log" ]; then tail -c 1048576 "$sr_log"; fi
    } 2>/dev/null | awk '
        function number(body, key,    i,a,k,v) {
            k=split(body,a,/[ ,]+/)
            for (i=1;i<=k;i++) if (index(a[i],key "=")==1) {
                v=substr(a[i],length(key)+2)
                if (v ~ /^[0-9]+$/ && length(v)<=3) return v+0
            }
            return "unknown"
        }
        function app(v) {
            return v ~ /^(fmradio|amradio|androidauto|carplay|bt_audio|btaudio|usbaudio|NONE)$/ ? v : "unknown"
        }
        /SaveResumeInfo|No Resume|ResumeLastMode|Current Audio Source is|Application name:|setLastModeStack|FindConnectedDeviceSettings/ &&
        !/SetAllSerialIdInfo/ {
            tag=$2; sub(/\[.*/, "", tag)
            if (tag !~ /^(BLM_AAPA|MMUI_COMMON|MMUI_AUDIOAGGREGATOR|MMUI_SYSTEM)$/) tag="unknown"
            t=$1
            if (t !~ /^[0-9][0-9]:[0-5][0-9]:[0-5][0-9]\.[0-9][0-9][0-9]$/) t="-"
            p=index($0, ") "); body=p ? substr($0,p+2) : ""
            if (/FindConnectedDeviceSettings/) {
                msg="FindConnectedDeviceSettings connectMode=" number(body,"connectMode") " lastVideo=" number(body,"lastVideo") " lastAudio=" number(body,"lastAudio")
            } else if (/setLastModeStack/) {
                split(body,f,/, */); msg=app(f[1]) ", " app(f[2]) ", " app(f[3])
            } else if (/Application name:/) {
                sub(/^.*Application name: */, "", body); split(body,f," "); msg="Application name: " app(f[1])
            } else if (/Current Audio Source is/) {
                sub(/^.*Current Audio Source is *= */, "", body); split(body,f," ")
                msg="Current Audio Source is =" (f[1] ~ /^[0-9]+$/ && length(f[1])<=3 ? f[1]+0 : "unknown")
            } else if (/SaveResumeInfo/) {
                msg="SaveResumeInfo=" number(body,"SaveResumeInfo") ", WaitingAAVideoInFocus=" number(body,"WaitingAAVideoInFocus")
            } else if (/No Resume/) msg="No Resume"
            else msg="ResumeLastMode"
            row[n % 12]=t " " tag " " msg; n++
        }
        END {
            k=(n > 12 ? 12 : n+0); print "stock_resume.status=read lines=" k
            for (i=n-k; i<n; i++) print "stock_resume.line=" row[i % 12]
        }'
}
# The record format this bundle's runtime reads (g3_heading.h G3_STORE_VERSION).
G3_RECORD_VERSION=1
# Succeeds only for a standing garage chain that an upgrade INSTALL may keep
# (validation/G3_INSTALL_KEEP_2026-11-25.md): an installation to upgrade, this
# boot's own garage-on worker started (g3-worker-boot names this boot; it read
# the token before), the token still names an earlier boot (this boot did not
# move 2 m, was not blind and wanted no record of its own) and the record on
# disk is that boot's parked S with a heading and the departure flag (no
# departure mark since: no 0.5 m of motion in any boot after it) in this
# bundle's record format. Regular files only; any doubt answers no.
g3_chain_standing() {
    [ -f "$BASE/installed.txt" ] && [ ! -L "$BASE/installed.txt" ] || return 1
    g3_now=$(read_boot_record "$ROOT/proc/sys/kernel/random/boot_id") || return 1
    for g3_file in g3-worker-boot g3-last-start g3-heading.v1; do
        [ -f "$BASE/logs/$g3_file" ] && [ ! -L "$BASE/logs/$g3_file" ] || return 1
    done
    [ "$(wc -c < "$BASE/logs/g3-worker-boot")" -eq 51 ] || return 1
    [ "$(cat "$BASE/logs/g3-worker-boot")" = "mx5g3worker 1 $g3_now" ] || return 1
    [ "$(wc -c < "$BASE/logs/g3-last-start")" -eq 50 ] || return 1
    g3_prev=$(awk 'NR==1 && NF==3 && $1=="mx5g3start" && $2=="1" {p=$3} END {if(NR!=1 || p=="") exit 1; print p}' \
        "$BASE/logs/g3-last-start") || return 1
    valid_boot_id "$g3_prev" && [ "$g3_prev" != "$g3_now" ] || return 1
    [ "$(wc -c < "$BASE/logs/g3-heading.v1")" -le 256 ] || return 1
    awk -v v="$G3_RECORD_VERSION" -v b="$g3_prev" '
        NR==1 && NF==16 && $1=="mx5g3" && $2==v && $4==b && $5=="S" && $6 ~ /^[0-9]+$/ &&
            int($6/4)%2==1 && $6%2==1 {ok=1}
        END {exit !(ok && NR==1)}' "$BASE/logs/g3-heading.v1"
}
# Writes an OFF marker (file content "off"). A symlink of that name is
# removed first (mv would move into a linked directory); a real directory of
# that name already counts as present (OFF) and is left for menu 6.
write_off_marker() {
    off_marker=$BASE/$1
    if [ -d "$off_marker" ] && [ ! -L "$off_marker" ]; then return 0; fi
    if [ -L "$off_marker" ]; then rm -f "$off_marker" || return 1; fi
    off_tmp=$BASE/$1.new.$$
    rm -f "$off_tmp" || return 1
    if ! printf 'off\n' > "$off_tmp" || ! mv -f "$off_tmp" "$off_marker"; then
        rm -f "$off_tmp" || :
        return 1
    fi
}
# Removes one marker or token file (never a directory). Returns 1 on failure.
remove_entry() {
    if [ -f "$1" ] || [ -L "$1" ]; then rm -f "$1" || return 1; fi
    return 0
}
prepare_collector_storage() {
    # Installation/arming need a runnable collector. Recovery must still work
    # after accounts change or disappear, so generic storage has no NSS gate.
    if [ -z "$ROOT" ]; then
        log_user=$(collector_user) || fail 'Cannot select collector account'
    fi
    prepare_storage
    if [ -z "$ROOT" ]; then
        log_uid=$(id -u "$log_user") || fail 'Cannot resolve collector UID'
        collector_lock=$BASE/logs/collector.lock
        if [ ! -e "$collector_lock" ] && [ ! -L "$collector_lock" ]; then
            # Another collector may create the same stable lock first.
            (set -C; umask 077; : > "$collector_lock") 2>/dev/null || :
        fi
        regular "$collector_lock"
        exec 8<> "$collector_lock" || fail 'Cannot open collector ownership lock'
        if ! flock -n 8; then
            # The production collector never unlinks its lock. Do not inspect
            # its mutable PID/journals while it can remove or rotate them.
            log_owner=$(stat -c %u "$BASE/logs") || fail 'Cannot inspect logs ownership'
            lock_owner=$(stat -c %u "$collector_lock") || fail 'Cannot inspect collector lock ownership'
            [ "$log_owner" = "$log_uid" ] && [ "$lock_owner" = "$log_uid" ] ||
                fail 'Collector is active; cannot transfer log ownership'
            exec 8>&-
            return 0
        fi
        # Validate every existing entry while holding the collector's lock,
        # before changing any owner. Never recurse into AA traces or evidence.
        collector_files='collector.lock collector.pid collector.0.jsonl collector.1.jsonl pimu.0.jsonl pimu.1.jsonl bt-fail'
        for collector_path in "$BASE"/logs/collector.archive.tmp "$BASE"/logs/collector.[0-9].jsonl.gz \
                              "$BASE"/logs/collector.[0-9][0-9].jsonl.gz; do
            [ -e "$collector_path" ] || [ -L "$collector_path" ] || continue
            collector_files="$collector_files ${collector_path##*/}"
        done
        for collector_name in $collector_files; do
            collector_path=$BASE/logs/$collector_name
            if [ -e "$collector_path" ] || [ -L "$collector_path" ]; then
                regular "$collector_path"
            fi
        done
        for collector_name in $collector_files; do
            collector_path=$BASE/logs/$collector_name
            if [ -f "$collector_path" ]; then
                file_owner=$(stat -c %u "$collector_path") || fail "Cannot inspect ownership: $collector_name"
                if [ "$file_owner" != "$log_uid" ]; then
                    chown "$log_user" "$collector_path" || fail "Cannot transfer ownership: $collector_name"
                fi
            fi
        done
        log_owner=$(stat -c %u "$BASE/logs") || fail 'Cannot inspect logs ownership'
        if [ "$log_owner" != "$log_uid" ]; then
            chown "$log_user" "$BASE/logs" || fail 'Cannot transfer logs directory ownership'
        fi
        exec 8>&-
    fi
}
edit_to() {
    regular "$1"
    cp -p "$1" "$2"
    awk -v action="$3" -v token="$TOKEN" -f "$HERE/edit_service.awk" "$1" > "$2" || fail "Unsupported service configuration: $1"
    if [ "$3" = remove ] && grep -F "$TAP_TOKEN" "$2" >/dev/null; then
        awk -v action=remove -v target_service=jciVBS -v token="$TAP_TOKEN" -f "$HERE/edit_service.awk" "$2" > "$2.tap.$$" || fail "Unsupported VBS service configuration: $1"
        cat "$2.tap.$$" > "$2"
        rm -f "$2.tap.$$"
    fi
    if [ "$3" = remove ] && grep -F "$BT_ARG" "$2" >/dev/null; then
        awk -v what=args -v action=remove -v xml="$BT_XML" -f "$HERE/edit_bds.awk" "$2" > "$2.bt.$$" || fail "Unsupported bds service configuration: $1"
        cat "$2.bt.$$" > "$2"
        rm -f "$2.bt.$$"
    fi
    if [ "$3" = remove ] && grep -F "$LDS_TOKEN" "$2" >/dev/null; then
        awk -v action=remove -v target_service=jciLDS -v token="$LDS_TOKEN" -f "$HERE/edit_service.awk" "$2" > "$2.lds.$$" || fail "Unsupported LDS service configuration: $1"
        cat "$2.lds.$$" > "$2"
        rm -f "$2.lds.$$"
    fi
}
trial_to() {
    regular "$1"
    awk -v action=add -v token="$TOKEN" -f "$HERE/edit_service.awk" "$1" > "$2" || fail "Unsupported AA service configuration: $1"
    if [ "$MODE" != OFF ]; then
        awk -v action=add -v target_service=jciLDS -v token="$LDS_TOKEN" -f "$HERE/edit_service.awk" "$2" > "$2.lds.$$" || fail "Unsupported LDS service configuration: $1"
        cat "$2.lds.$$" > "$2"
        rm -f "$2.lds.$$"
    fi
    # BETA keeps SHADOW capture, so it needs the same VBS sensor tap.
    if [ "$MODE" = SHADOW ] || [ "$MODE" = BETA ]; then
        awk -v action=add -v target_service=jciVBS -v token="$TAP_TOKEN" -f "$HERE/edit_service.awk" "$2" > "$2.tap.$$" || fail "Unsupported VBS service configuration: $1"
        cat "$2.tap.$$" > "$2"
        rm -f "$2.tap.$$"
    fi
    # Phone IMU Bluetooth service (validation/PHONE_IMU_CHANNEL_2026-10-14.md):
    # only the bds args of this trial template; the guard removes it again on
    # every selection unless bt-off/bt-fail are absent and the XML is intact.
    if [ "${BT:-0}" = 1 ]; then
        awk -v what=args -v action=add -v xml="$BT_XML" -f "$HERE/edit_bds.awk" "$2" > "$2.bt.$$" || fail "Unsupported bds service configuration: $1"
        cat "$2.bt.$$" > "$2"
        rm -f "$2.bt.$$"
    fi
    chmod 0600 "$2"
}
# Stock Bluetooth inputs of the phone IMU service: the configuration the XML
# is generated from and the bds binary the offline parse check ran
# (tests/packaging/test_bds_parse_qemu.py). A mismatch only skips the service.
bt_stock_ok() {
    while read -r want name; do
        [ -n "$want" ] || continue
        [ -f "$ROOT/$name" ] && [ ! -L "$ROOT/$name" ] || return 1
        [ "$(hash "$ROOT/$name")" = "$want" ] || return 1
    done < "$HERE/bt.sha256"
}
# Generates BASE/bt/BdsConfiguration.xml (+ .sha256 for the guard) from the
# stock XML with exactly one added serialPort line; never touches /jci/bds.
stage_bt_config() {
    [ ! -L "$BASE/bt" ] || fail 'Symlink bt directory'
    mkdir -p "$BASE/bt"
    chmod 0755 "$BASE/bt"
    if [ -z "$ROOT" ]; then chown 0 "$BASE/bt"; fi
    bt_new=$BASE/bt/BdsConfiguration.xml.new.$$
    awk -v what=xml -f "$HERE/edit_bds.awk" "$ROOT/jci/bds/BdsConfiguration.xml" > "$bt_new" || fail 'Unsupported stock Bluetooth configuration'
    bt_lines_in=$(wc -l < "$ROOT/jci/bds/BdsConfiguration.xml")
    bt_lines_out=$(wc -l < "$bt_new")
    [ "$bt_lines_out" -eq $((bt_lines_in + 1)) ] || fail 'Bluetooth configuration edit is not one added line'
    [ "$(grep -c -F 'name="MX5DR IMU"' "$bt_new")" = 1 ] || fail 'Bluetooth configuration edit is not one added line'
    grep -v -F 'name="MX5DR IMU"' "$bt_new" | cmp -s - "$ROOT/jci/bds/BdsConfiguration.xml" || fail 'Bluetooth configuration edit changed stock lines'
    hash "$bt_new" > "$BASE/bt/BdsConfiguration.xml.sha256.new.$$" || fail 'Cannot hash the Bluetooth configuration'
    chmod 0644 "$bt_new" "$BASE/bt/BdsConfiguration.xml.sha256.new.$$"
    if [ -z "$ROOT" ]; then chown 0 "$bt_new" "$BASE/bt/BdsConfiguration.xml.sha256.new.$$"; fi
}
publish_bt_config() {
    mv -f "$BASE/bt/BdsConfiguration.xml.new.$$" "$BASE/bt/BdsConfiguration.xml"
    mv -f "$BASE/bt/BdsConfiguration.xml.sha256.new.$$" "$BASE/bt/BdsConfiguration.xml.sha256"
}
remove_bt_config() {
    [ ! -L "$BASE/bt" ] || fail 'Symlink bt directory'
    [ -d "$BASE/bt" ] || return 0
    rm -f "$BASE/bt/BdsConfiguration.xml" "$BASE/bt/BdsConfiguration.xml.sha256" || return 1
    rmdir "$BASE/bt" 2>/dev/null || :
}
# Optional wireless Android Auto (waa), unit 2 of the parked trial: the payload
# is opaque here. Prepared only by menu 1 of the persistent BETA product, only
# from a complete bundle folder waa/ whose payload.sha256 lists exactly the
# WAA_FILES payload in this order (byte caps as in the guard). Nothing here ever
# fails or changes the aa-dr installation; WAA_REASON says why not prepared.
# The guard selects the candidate only while the owner has turned wireless on
# (guard/waa-on, waa_arm.sh); then on every later boot until it is turned off.
WAA_FILES='libwaa-jciaapa.so:2097152 waa-daemon:2097152 ap/ap.sh:262144 ap/lib.sh:262144 libwaa-aacfix.so:262144 aac-selftest.sh:16384 aac-selftest.aac:1048576'
WAA_REASON=''
waa_bundle_ok() {
    WAA_REASON=payload_absent
    [ -e "$HERE/waa" ] || [ -L "$HERE/waa" ] || return 1
    WAA_REASON=payload_invalid
    [ -d "$HERE/waa" ] && [ ! -L "$HERE/waa" ] && [ -d "$HERE/waa/ap" ] && [ ! -L "$HERE/waa/ap" ] || return 1
    waa_manifest=$HERE/waa/payload.sha256
    [ -f "$waa_manifest" ] && [ ! -L "$waa_manifest" ] || return 1
    waa_list=; waa_n=0
    for waa_entry in $WAA_FILES; do
        waa_list="$waa_list${waa_list:+
}${waa_entry%:*}"; waa_n=$((waa_n + 1))
    done
    [ "$(wc -c < "$waa_manifest")" -le 1024 ] && [ "$(wc -l < "$waa_manifest")" -eq "$waa_n" ] || return 1
    waa_names=$(awk 'length($0)>66 && substr($0,65,2)=="  " && substr($0,1,64) !~ /[^0-9a-f]/ {print substr($0,67); next}
        {print "!"}' "$waa_manifest") || return 1
    [ "$waa_names" = "$waa_list" ] || return 1
    for waa_entry in $WAA_FILES; do
        waa_name=${waa_entry%:*}
        waa_file=$HERE/waa/$waa_name
        [ -f "$waa_file" ] && [ ! -L "$waa_file" ] || return 1
        [ "$(wc -c < "$waa_file")" -le "${waa_entry#*:}" ] || return 1
        waa_want=$(awk -v n="$waa_name" 'substr($0,67)==n {print substr($0,1,64)}' "$waa_manifest") || return 1
        waa_have=$(hash "$waa_file") || return 1
        [ -n "$waa_want" ] && [ "$waa_have" = "$waa_want" ] || return 1
    done
}
# Stages the payload (root-only), the waa Bluetooth XML (stock plus service 16
# and the hands-free eSCO S4 bit) and the NORMAL-only candidate from the freshly
# generated normal template $1: the canonical result (the template without the
# IMU argument, as the guard stages it with the IMU off) plus exactly three
# differences, proven by undoing them. Returns 1 with WAA_REASON.
stage_waa() {
    WAA_REASON=stock_has_waa
    for waa_conf in "$ROOT/jci/sm/sm.conf" "$ROOT/jci/sm/sm_WCP.conf"; do
        ! grep -F '/data_persist/mx5-aa-dr/waa/' "$waa_conf" >/dev/null || return 1
    done
    WAA_REASON=stage_failed
    for waa_dir in "$BASE/waa" "$BASE/waa/ap"; do
        [ ! -L "$waa_dir" ] || return 1
        mkdir -p "$waa_dir" && chmod 0700 "$waa_dir" || return 1
        if [ -z "$ROOT" ]; then chown 0 "$waa_dir" || return 1; fi
    done
    for waa_entry in $WAA_FILES payload.sha256:0; do
        waa_name=${waa_entry%:*}
        waa_new=$BASE/waa/$waa_name.new.$$
        case "$waa_name" in waa-daemon|ap/ap.sh) waa_mode=0700;; *) waa_mode=0600;; esac
        cp "$HERE/waa/$waa_name" "$waa_new" && chmod "$waa_mode" "$waa_new" || return 1
        if [ -z "$ROOT" ]; then chown 0 "$waa_new" || return 1; fi
        cmp -s "$HERE/waa/$waa_name" "$waa_new" || return 1
    done
    WAA_REASON=xml_failed
    waa_xml_new=$BASE/waa/BdsConfiguration.xml.new.$$
    waa_stock=$ROOT/jci/bds/BdsConfiguration.xml
    waa_hfp_stock=' hfpSupportedFeatures="0x0000006F"'
    waa_hfp_s4=' hfpSupportedFeatures="0x0000026F"'
    awk -v what=xml -v entry=waa -f "$HERE/edit_bds.awk" "$waa_stock" > "$waa_xml_new" || return 1
    [ "$(wc -l < "$waa_xml_new")" -eq $(($(wc -l < "$waa_stock") + 1)) ] || return 1
    [ "$(grep -c -F 'name="AA Wireless"' "$waa_xml_new")" = 1 ] || return 1
    [ "$(grep -c -F "$waa_hfp_s4" "$waa_xml_new")" = 1 ] || return 1
    grep -v -F 'name="AA Wireless"' "$waa_xml_new" |
        sed "s/$waa_hfp_s4/$waa_hfp_stock/" | cmp -s - "$waa_stock" || return 1
    hash "$waa_xml_new" > "$BASE/waa/BdsConfiguration.xml.sha256.new.$$" || return 1
    chmod 0600 "$waa_xml_new" "$BASE/waa/BdsConfiguration.xml.sha256.new.$$" || return 1
    if [ -z "$ROOT" ]; then chown 0 "$waa_xml_new" "$BASE/waa/BdsConfiguration.xml.sha256.new.$$" || return 1; fi
    stage_waa_candidate "$1"
}
# The NORMAL-only candidate (guard/normal.waa.trial.new.$$) of the normal
# template $1 (menu 1, and rebaseline for its new template: the owner's
# setting outlives both). Returns 1 with WAA_REASON.
stage_waa_candidate() {
    WAA_REASON=candidate_failed
    waa_canonical=$BASE/guard/waa-canonical.new.$$
    waa_preload=$BASE/guard/waa-preload.new.$$
    waa_undo=$BASE/guard/waa-undo.new.$$
    waa_back=$BASE/guard/waa-back.new.$$
    waa_cand=$BASE/guard/normal.waa.trial.new.$$
    if grep -F -- "$BT_ARG" "$1" >/dev/null; then
        awk -v what=args -v action=remove -v xml="$BT_XML" -f "$HERE/edit_bds.awk" "$1" > "$waa_canonical" || return 1
    else
        cp "$1" "$waa_canonical" || return 1
    fi
    ! grep -F '/data_persist/mx5-aa-dr/waa/' "$waa_canonical" >/dev/null || return 1
    awk -v action=add -v token="$WAA_TOKEN" -f "$HERE/edit_service.awk" "$waa_canonical" > "$waa_preload" || return 1
    awk -v what=args -v action=add -v xml="$WAA_XML" -f "$HERE/edit_bds.awk" "$waa_preload" > "$waa_back" || return 1
    awk -v action=add -v token="$WAA_AAC_TOKEN" -v target_service=aap_service -f "$HERE/edit_service.awk" "$waa_back" > "$waa_cand" || return 1
    # The three differences, where they belong: the shim before our preload in
    # jciAAPA, the waa XML on the stock normal bds arguments, the AAC adapter
    # first in aap_service's preload (waa/aacfix: the AAC adapter, inert unless stream mode aac,
    # and the read-only video measurement, waa/aacfix/vidmon.c).
    [ "$(grep -c -F "env_value=\"$WAA_TOKEN:$TOKEN" "$waa_cand")" = 1 ] || return 1
    [ "$(grep -c -F "env_value=\"$WAA_AAC_TOKEN" "$waa_cand")" = 1 ] || return 1
    [ "$(grep -c -F "args=\"-interface dbus -configFilePath $WAA_XML\"" "$waa_cand")" = 1 ] || return 1
    # Undoing exactly those three gives the canonical bytes back, and the
    # canonical bytes plus the IMU argument (if any) give the template.
    awk -v action=remove -v token="$WAA_AAC_TOKEN" -v target_service=aap_service -f "$HERE/edit_service.awk" "$waa_cand" > "$waa_back" || return 1
    awk -v action=remove -v token="$WAA_TOKEN" -f "$HERE/edit_service.awk" "$waa_back" > "$waa_undo" || return 1
    awk -v what=args -v action=remove -v xml="$WAA_XML" -f "$HERE/edit_bds.awk" "$waa_undo" > "$waa_back" || return 1
    cmp -s "$waa_back" "$waa_canonical" || return 1
    if grep -F -- "$BT_ARG" "$1" >/dev/null; then
        awk -v what=args -v action=add -v xml="$BT_XML" -f "$HERE/edit_bds.awk" "$waa_canonical" > "$waa_back" || return 1
        cmp -s "$waa_back" "$1" || return 1
    fi
    rm -f "$waa_canonical" "$waa_preload" "$waa_undo" "$waa_back" || return 1
    chmod 0600 "$waa_cand" || return 1
}
# Publishes what stage_waa staged; the candidate last (its presence is what
# a later TURN ON checks). Returns 1 on failure.
publish_waa() {
    for waa_entry in $WAA_FILES payload.sha256:0 BdsConfiguration.xml:0 BdsConfiguration.xml.sha256:0; do
        waa_name=${waa_entry%:*}
        mv -f "$BASE/waa/$waa_name.new.$$" "$BASE/waa/$waa_name" || return 1
    done
    mv -f "$BASE/guard/normal.waa.trial.new.$$" "$BASE/guard/normal.waa.trial" || return 1
}
# Removes the candidate and (all=1) the XML and the payload. Menu 4 removes
# only the candidate: a running wireless boot may still need the rest (bds can
# reopen the XML when it restarts, the shim stays mapped); menu 6 deletes it
# after a reboot. Never follows a symlink: a link of a waa directory name is
# removed itself. Returns 1 on failure.
remove_waa() {
    remove_entry "$BASE/guard/normal.waa.trial" || return 1
    waa_stream_remove || return 1 # the receiver parsed its file at this start already
    [ "${1:-0}" = 1 ] || return 0
    if [ -L "$BASE/waa" ]; then rm -f "$BASE/waa" || return 1; return 0; fi
    [ -d "$BASE/waa" ] || return 0
    for waa_entry in BdsConfiguration.xml BdsConfiguration.xml.sha256 $WAA_FILES payload.sha256; do
        waa_name=${waa_entry%:*}
        case "$waa_name" in ap/*) continue;; esac   # below, never through a link
        remove_entry "$BASE/waa/$waa_name" || return 1
    done
    if [ -L "$BASE/waa/ap" ]; then rm -f "$BASE/waa/ap" || return 1
    elif [ -d "$BASE/waa/ap" ]; then
        remove_entry "$BASE/waa/ap/ap.sh" && remove_entry "$BASE/waa/ap/lib.sh" || return 1
        rmdir "$BASE/waa/ap" 2>/dev/null || :
    fi
    rmdir "$BASE/waa" 2>/dev/null || :
}
# Wireless stream mode (waa/shim/CONTROL.md "Stream mode"): the aac copies advertise AAC-LC
# media and 30 fps; aac60 keeps the supported live video bytes. WAA_DERIVE_AWK checks the edits
# and records the source and body SHA-256 for the shim to verify. An unsupported source
# leaves no copy for that path, so the receiver uses the live file.
WAA_STREAM_FILES='aap-ucp.aac.xml aap-plain.aac.xml aap-ucp.aac60.xml aap-plain.aac60.xml'
# Match the complete video block in the supported factory and oem-aa-mod layouts.
# Only the factory layout needs its legacy fps and depth moved into resolution.
# Count candidates in the whole input including comments, and edit the actual video
# block and media field. Keep the other bytes, indentation and XML declaration.
WAA_DERIVE_AWK='
function die(s) { print "derive_aap: " s > "/dev/stderr"; bad=1; exit 3 }
{ all=all $0 "\n" }
END {
    if (bad) exit 3
    if (index(all,"\r")) die("CRLF unsupported")
    if (header != "") {
        if (mode != "") die("header and mode")
        if (header !~ /^<!-- waa-derived mode=aac(60)? src-sha256=[0-9a-f]+ body-sha256=[0-9a-f]+ -->$/) die("bad header")
        if (substr(all,1,5) == "<?xml") {
            i=index(all,"\n")
            printf "%s%s\n%s", substr(all,1,i), header, substr(all,i+1)
        } else printf "%s\n%s", header, all
        exit 0
    }
    if (mode != "aac" && mode != "aac60") die("unsupported mode")
    if (index(all,"waa-derived")) die("already derived")
    if (split(all, parts, /<fps([[:space:]\/>])/) != 2) die("expected one fps field")
    if (split(all, parts, /<stream_media>[[:space:]]*<type>PCM_48KHZ_2<\/type>/) != 2)
        die("expected one PCM stream_media type")
    shape=all
    gsub(/<!--([^-]|-[^-])*-->/, "", shape)
    if (index(shape, "<!--") || !match(shape, /<application>[[:space:]]*<video>/)) die("expected application video")
    tail=substr(shape, RSTART+RLENGTH)
    end=index(tail, "</video>")
    if (!end || substr(tail, end) !~ /^<\/video>[[:space:]]*<audio>[[:space:]]*<stream_media>[[:space:]]*<type>PCM_48KHZ_2<\/type>/)
        die("expected application media type PCM_48KHZ_2")
    video=substr(tail, 1, end-1)
    # Locate those exact bytes in the original. A comment inside video is unsupported.
    if (!match(all, /<application>[ \t\n]*<video>/)) die("expected application video")
    video_at=RSTART+RLENGTH
    if (substr(all, video_at, length(video)+8) != video "</video>") die("expected uncommented video")

    layout="<video>" video "</video>"
    gsub(/>[ \t\n]+</, "><", layout)
    start="<video><resolution><value>800x480</value><density>141</density>"
    depth="<decoder_additional_depth>3</decoder_additional_depth>"
    codec="<codec_profile><value>H.264_BP_L3.1</value>"
    oem=start "<real_density>141</real_density><par>10670</par><fps>60</fps>" depth "</resolution>" codec "</codec_profile></video>"
    factory=start "</resolution>" codec depth "</codec_profile><fps>60</fps></video>"
    video_len=length(video)
    if (layout != oem && layout != factory) die("expected supported video layout")
    if (mode == "aac" && layout == oem) {
        sub(/<fps>60<\/fps>/, "<fps>30</fps>", video)
    } else if (mode == "aac") {
        # Move both fields and spell out the density the factory receiver offers (160).
        if (!sub(/<density>141<\/density>\n            <\/resolution>/,
                 "<density>160</density>\n                <fps>30</fps>\n                <decoder_additional_depth>3</decoder_additional_depth>\n            </resolution>", video) ||
            !sub(/\n                <decoder_additional_depth>3<\/decoder_additional_depth>\n            <\/codec_profile>\n            <fps>60<\/fps>\n        $/,
                 "\n            </codec_profile>\n        ", video))
            die("expected factory video layout")
    }
    all=substr(all,1,video_at-1) video substr(all,video_at+video_len)
    match(all, /<stream_media>[[:space:]]*<type>PCM_48KHZ_2<\/type>/)
    at=RSTART; len=RLENGTH
    seg=substr(all,at,len); sub(/PCM_48KHZ_2/,"AAC_LC_48KHZ_2",seg)
    printf "%s%s%s", substr(all,1,at-1), seg, substr(all,at+len)
}
'
# waa_derive LIVE MODE OUT: 0 writes OUT, 2 means unsupported source, 1 means I/O failure.
# Both failures leave OUT absent unless the filesystem refused the removal.
waa_derive() {
    waa_d_tmp=$3.src.$$
    rm -f "$3" "$waa_d_tmp" "$3.body.$$" "$3.new.$$" || return 1
    waa_d_result=1
    if cp "$1" "$waa_d_tmp"; then
        waa_d_awk=0
        awk -v mode="$2" "$WAA_DERIVE_AWK" "$waa_d_tmp" > "$3.body.$$" || waa_d_awk=$?
        if [ "$waa_d_awk" = 3 ] ||
            { [ "$waa_d_awk" = 0 ] && [ "$(wc -l < "$3.body.$$")" -ne "$(wc -l < "$waa_d_tmp")" ]; }; then
            # awk adds a final newline to an unterminated source line.
            waa_d_result=2
        elif [ "$waa_d_awk" = 0 ] &&
            waa_d_src=$(hash "$waa_d_tmp") && waa_d_body=$(hash "$3.body.$$") &&
            awk -v header="<!-- waa-derived mode=$2 src-sha256=$waa_d_src body-sha256=$waa_d_body -->" \
                "$WAA_DERIVE_AWK" "$3.body.$$" > "$3.new.$$" &&
            [ "$(wc -l < "$3.new.$$")" -eq $(($(wc -l < "$waa_d_tmp") + 1)) ] &&
            chmod 0600 "$3.new.$$" && { [ -n "$ROOT" ] || chown 0 "$3.new.$$"; } &&
            mv -f "$3.new.$$" "$3"; then
            waa_d_result=0
        fi
    fi
    rm -f "$waa_d_tmp" "$3.body.$$" "$3.new.$$" || :
    return "$waa_d_result"
}
# With guard/waa-on, INSTALL resets stream-mode from the self-test and video-window to 8.
# TURN ON and rebaseline keep valid settings. The copies follow aac or a repairable timeout.
# With wireless off the copies go, and a rebaseline keeps the settings as TURN OFF does.
waa_stream_sync() {
    if [ -f "$BASE/guard/waa-on" ] && [ ! -L "$BASE/guard/waa-on" ]; then waa_stream_prepare "$1"
    elif [ "$1" = 0 ]; then waa_stream_remove keep-mode
    else waa_stream_remove; fi
}
# The stock media player library the AAC adapter's slot repair is built for
# (waa/aacfix/README.md "Slot repair"; NA 74.00.324A): without the repair an AAC
# advert can be silent, so no derived file on any other library. aap_service
# checks the same at run time (the adapter opens the live file when unarmed).
WAA_PLAYER_SHA256=9890b470d345ca6c2dc684b49d638fd4e65b902c8ec13f4847403b8855f54360
# The on-car decoder self-test (SPEC.md "The design" 1 and "Interface"). The payload script prints one
# marker line WITHOUT build= and exits 0 (pass) or 1 (fail); we append this bundle's build id, the first
# 12 hex of the daemon's own digest (resources.c build_id()). The script bounds itself at 15 s; our hard
# bound WAA_SELFTEST_LIMIT (17 s) uses the car's BusyBox 1.19.2 syntax. MX5DR_FIXTURE_SELFTEST_LIMIT is
# a fixture-only shortening; MX5DR_FIXTURE_SELFTEST selects the stand-in's pass/fail/hang output.
WAA_SELFTEST_LIMIT=${MX5DR_FIXTURE_SELFTEST_LIMIT:-17}
WAA_SELFTEST_BUILD=''
# SPEC2 "Daemon rules"/"Installer rules": the strike file and the per-boot tmpfs flag belong to the
# daemon, but a new build must not inherit a verdict debt from the old one, so INSTALL clears both.
# The names mirror waa/daemon/stream.c's setting() seams; the host fixture overrides them so it never
# writes the car's /tmp/waa-aac.
WAA_AAC_STRIKE=${WAA_AAC_STRIKE:-$BASE/waa/aac-strike}
WAA_AAC_DIR=${WAA_AAC_DIR:-/tmp/waa-aac}
waa_aac_strike_clear() {
    remove_entry "$WAA_AAC_STRIKE" || return 1
    remove_entry "$WAA_AAC_DIR/strike-recorded"
}
# v1.6.13 alternated 30 and 60 fps with this counter; the shim no longer keeps one.
waa_fps_counter_clear() {
    [ -d "$BASE/waa" ] && [ ! -L "$BASE/waa" ] || return 0
    remove_entry "$BASE/waa/fps-trial-count" || return 1
    remove_entry "$BASE/waa/fps-trial-count.new"
}
waa_selftest_build() {
    waa_b_digest=$(hash "$1") || return 1
    printf '%s\n' "${waa_b_digest%${waa_b_digest#????????????}}"
}
waa_selftest_timeout() {
    # The script self-bounds at 15 s (wall about 15.3 s). Our hard bound is 17 s on the car: 1.7 s of
    # margin. Put the script in its OWN session so the bound kills the shell AND the decoder child it
    # started; killing only the shell leaves a gst-launch child playing after INSTALL gave up.
    waa_st_secs=$1; shift
    setsid "$@" &
    waa_st_pid=$!
    # The watcher in its own session too: after a pass its whole group is killed, the `sleep`
    # with it. A `sleep` left behind kept every inherited descriptor for the whole limit, among
    # them the stick screen's lock (fd 8 of car/touch.sh): its next start was ignored.
    setsid sh -c 'sleep "$1"; kill -KILL -"$2" 2>/dev/null || :' sh "$waa_st_secs" "$waa_st_pid" \
        >/dev/null 2>&1 &  # do not hold the $( ) stdout pipe: a fast pass must return at once (D4)
    waa_st_watch=$!
    wait "$waa_st_pid"
    waa_st_rc=$?
    kill -KILL -"$waa_st_watch" 2>/dev/null || :
    wait "$waa_st_watch" 2>/dev/null || :
    return "$waa_st_rc"
}
waa_selftest_write() { # one marker line, replaced atomically, 0600 and root-owned
    waa_st_new=$BASE/waa/aac-selftest.new.$$
    if [ -L "$BASE/waa/aac-selftest" ]; then rm -f "$BASE/waa/aac-selftest" || return 1
    elif [ -d "$BASE/waa/aac-selftest" ]; then rmdir "$BASE/waa/aac-selftest" || return 1; fi
    if printf '%s\n' "$1" > "$waa_st_new" && chmod 0600 "$waa_st_new" &&
        { [ -n "$ROOT" ] || chown 0 "$waa_st_new"; } &&
        mv -f "$waa_st_new" "$BASE/waa/aac-selftest"; then return 0; fi
    rm -f "$waa_st_new"
    return 1
}
# Derive the stream default from the marker: pass -> aac, anything else -> stock with why=selftest-<reason>.
# A marker of another build (or a damaged one) is as absent. The caller in INSTALL sets WAA_SELFTEST_BUILD
# before the new daemon is staged; TURN ON and a rebaseline hash the installed one instead.
waa_selftest_default() {
    WAA_STREAM_DEFAULT=stock
    WAA_STREAM_WHY=selftest-missing
    waa_st_marker=$BASE/waa/aac-selftest
    [ -f "$waa_st_marker" ] && [ ! -L "$waa_st_marker" ] || return 0
    [ "$(wc -l < "$waa_st_marker")" -eq 1 ] || return 0
    waa_st_line=$(sed -n '1p' "$waa_st_marker" 2>/dev/null) || return 0
    if [ -n "$WAA_SELFTEST_BUILD" ]; then waa_st_build=$WAA_SELFTEST_BUILD
    else waa_st_build=$(waa_selftest_build "$BASE/waa/waa-daemon") || return 0; fi
    case "$waa_st_line" in
        "pass ms="*" bytes="*" build=$waa_st_build")
            printf '%s\n' "$waa_st_line" | grep -Eq '^pass ms=[0-9]+ bytes=[0-9]+ build=[0-9a-f]+$' || return 0
            WAA_STREAM_DEFAULT=aac; WAA_STREAM_WHY=; return 0;;
        "fail why="*" ms="*" build=$waa_st_build")
            waa_st_why=$(printf '%s\n' "$waa_st_line" | sed -n 's/^fail why=\([a-z-]*\) ms=[0-9][0-9]* build=[0-9a-f][0-9a-f]*$/\1/p')
            case "$waa_st_why" in
                eos|error|short|timeout|missing) WAA_STREAM_WHY=selftest-$waa_st_why; return 0;;
            esac;;
    esac
    return 0
}
# Run the self-test, with the wireless daemon already stopped (install.sh), then publish the result
# and the default. A `timeout` first result gets ONE more attempt (Fable S3 / SPEC2 additions: a
# stall may be a busy car, unlike error/short/eos/missing). Each attempt is bounded by
# WAA_SELFTEST_LIMIT, so the two together are at most twice that (34 s on the car). Returns 1 only
# when the test cannot be run or its marker cannot be written.
waa_selftest_run() {
    waa_st_script=$HERE/waa/aac-selftest.sh
    waa_st_clip=$HERE/waa/aac-selftest.aac
    [ -f "$waa_st_script" ] && [ ! -L "$waa_st_script" ] &&
        [ -f "$waa_st_clip" ] && [ ! -L "$waa_st_clip" ] || return 1
    WAA_SELFTEST_BUILD=$(waa_selftest_build "$HERE/waa/waa-daemon") || return 1
    if [ ! -d "$BASE/waa" ] || [ -L "$BASE/waa" ]; then
        mkdir -p "$BASE/waa" && chmod 0700 "$BASE/waa" || return 1
        [ -n "$ROOT" ] || chown 0 "$BASE/waa" || return 1
    fi
    waa_st_tmp=$(mktemp -d /tmp/waa-selftest.XXXXXX) || return 1
    waa_st_attempt=0
    waa_st_first=
    while :; do
        waa_st_attempt=$((waa_st_attempt + 1))
        if [ "$waa_st_attempt" = 1 ]; then
            echo 'Compressed audio: self-test running (first attempt)…'
        else
            echo 'Compressed audio: self-test running (second attempt)…'
        fi
        waa_st_rc=0
        waa_st_out=
        waa_st_out=$(waa_selftest_timeout "$WAA_SELFTEST_LIMIT" sh "$waa_st_script" "$waa_st_clip" "$waa_st_tmp" 2>/dev/null) ||
            waa_st_rc=$?
        waa_st_line=$(printf '%s\n' "$waa_st_out" | sed -n '1p') || waa_st_line=
        case "$waa_st_rc" in
            0) printf '%s\n' "$waa_st_line" | grep -Eq '^pass ms=[0-9]+ bytes=[0-9]+$' ||
               waa_st_line='fail why=missing ms=0';;
            1) printf '%s\n' "$waa_st_line" | grep -Eq '^fail why=(eos|error|short|timeout|missing) ms=[0-9]+$' ||
               waa_st_line='fail why=missing ms=0';;
            *) waa_st_line="fail why=timeout ms=$((WAA_SELFTEST_LIMIT * 1000))";;
        esac
        # H12: keep the first attempt's result (without build=) for installed.txt;
        # the marker file's format is unchanged (the daemon reads it).
        [ "$waa_st_attempt" != 1 ] || waa_st_first=$waa_st_line
        case "$waa_st_line" in
            'fail why=timeout ms='*)
                if [ "$waa_st_attempt" -ge 2 ]; then break; fi;;
            *) break;;
        esac
    done
    rm -rf "$waa_st_tmp" || :
    WAA_SELFTEST_ATTEMPTS=$waa_st_attempt
    WAA_SELFTEST_FIRST=$waa_st_first
    waa_selftest_write "$waa_st_line build=$WAA_SELFTEST_BUILD" || return 1
    waa_selftest_default
    case "$WAA_STREAM_DEFAULT" in
        aac) echo 'Compressed audio: on';;
        *) echo "Compressed audio: off ($WAA_STREAM_WHY)";;
    esac
    return 0
}
# The stream mode every INSTALL writes (and TURN ON or a rebaseline over an absent or invalid one).
# It is not a constant: the on-car self-test decides it for this INSTALL, and the marker keeps it for
# later TURN ON/rebaseline. A unit that settled on stock stays there until the next INSTALL.
WAA_STREAM_DEFAULT=stock
WAA_STREAM_WHY=''
# The video window every INSTALL writes (waa/aacfix/README.md "Video window": the stock
# receiver's video max_unacked); the preload takes 4..12 (VWIN_MIN, VWIN_MAX in
# waa/aacfix/vwin.c) or stock, which the daemon writes after a session without video.
WAA_VWIN_DEFAULT=8
# waa_mode_file NAME DEFAULT RESET VALID...: waa/NAME kept when its first line is one of
# VALID and RESET is not 1, else DEFAULT written in its place; the line in force in
# waa_s_line. A new file is renamed over the old one, never removed first (adv14b2 I1):
# a failed write leaves the old file and returns 1. Only a link or an empty directory in
# its place goes first (mv -f would write through the one, into the other).
waa_mode_file() {
    waa_m_name=$1; waa_m=$BASE/waa/$1; waa_s_line=$2; waa_m_reset=$3; shift 3
    if [ "$waa_m_reset" != 1 ] && [ -f "$waa_m" ] && [ ! -L "$waa_m" ]; then
        waa_m_now=$(sed -n '1p' "$waa_m" 2>/dev/null) || waa_m_now=
        for waa_m_ok do [ "$waa_m_now" != "$waa_m_ok" ] || { waa_s_line=$waa_m_now; return 0; }; done
    fi
    if [ -L "$waa_m" ]; then rm -f "$waa_m" || return 1
    elif [ -d "$waa_m" ]; then rmdir "$waa_m" || return 1; fi
    # stock carries the reason the self-test gave (the daemon writes its own why= on a lowered file)
    waa_m_text=$waa_s_line
    if [ "$waa_m_name" = stream-mode ] && [ "$waa_s_line" = stock ] && [ -n "${WAA_STREAM_WHY:-}" ]; then
        waa_m_text="stock
why=$WAA_STREAM_WHY"
    fi
    if printf '%s\n' "$waa_m_text" > "$waa_m.new.$$" &&
        chmod 0600 "$waa_m.new.$$" && { [ -n "$ROOT" ] || chown 0 "$waa_m.new.$$"; } &&
        mv -f "$waa_m.new.$$" "$waa_m"; then return 0; fi
    rm -f "$waa_m.new.$$"
    return 1
}
# Prepare each supported copy on the pinned player library. Its caller selects aac or a
# repairable timeout during INSTALL, TURN ON or rebaseline.
waa_stream_derive() {
    waa_s_player=$ROOT/usr/lib/libaap_adplayer.so
    waa_s_pinned=0
    if [ -f "$waa_s_player" ] && [ ! -L "$waa_s_player" ] &&
        [ "$(hash "$waa_s_player" 2>/dev/null)" = "$WAA_PLAYER_SHA256" ]; then waa_s_pinned=1; fi
    waa_s_status=0
    for waa_s in $WAA_STREAM_FILES; do
        case "$waa_s" in aap-ucp.*) waa_s_live=$ROOT/etc/aap_system_attributes_UCP.xml;; *) waa_s_live=$ROOT/etc/aap_system_attributes.xml;; esac
        waa_s_out=$BASE/waa/$waa_s
        waa_s_result=2
        if [ "$waa_s_pinned" = 1 ] && [ ! -L "$waa_s_live" ] && [ -f "$waa_s_live" ]; then
            waa_s_result=0
            waa_s_mode=${waa_s#*.}
            waa_derive "$waa_s_live" "${waa_s_mode%.xml}" "$waa_s_out" || waa_s_result=$?
        fi
        case "$waa_s_result" in
            0) :;;
            2) if [ "$waa_s_pinned" = 1 ]; then waa_s_xml_fallback=yes; fi
               remove_entry "$waa_s_out" || waa_s_status=1;;
            *) waa_s_status=1;;
        esac
    done
    return "$waa_s_status"
}
# stream-mode and video-window (RESET=1, or keep a valid one at TURN ON/rebaseline), then the derived
# files only while the mode says aac. The default follows the self-test marker for this build.
waa_stream_prepare() {
    waa_s_xml_fallback=no
    [ -d "$BASE/waa" ] && [ ! -L "$BASE/waa" ] || return 1
    waa_selftest_default
    waa_mode_file stream-mode "$WAA_STREAM_DEFAULT" "$1" stock aac || return 1
    waa_s_now=$waa_s_line
    # A kept "stock\nwhy=selftest-timeout" must keep its derived files too: the daemon's once-per-boot
    # repair can pass at the next start and the shim then needs the files (D3). Read the reason from the
    # file in place; WAA_STREAM_WHY is the marker's reason and may not match a lowered stock file.
    waa_s_why=$(sed -n 's/^why=//p' "$BASE/waa/stream-mode" 2>/dev/null) || waa_s_why=
    waa_mode_file video-window "$WAA_VWIN_DEFAULT" "$1" stock 4 5 6 7 8 9 10 11 12 || return 1
    if [ "$waa_s_now" != aac ] && [ "$waa_s_why" != selftest-timeout ]; then
        waa_stream_remove keep-mode; return
    fi
    waa_stream_derive
}
# INSTALL, before its point of no return (install.sh: the disarm): the selection this INSTALL decided
# (stream-mode from the self-test, video-window default, derived files for aac) is reset and VERIFIED.
# The old rule "audio provably stock" becomes "the selection is exactly what this INSTALL decided":
# mode and derived files must agree, or the caller stops while the previous installation is intact.
waa_stream_reset() {
    waa_vwin_ok=yes
    [ -e "$BASE/waa" ] || [ -L "$BASE/waa" ] || return 0   # nothing installed: nothing to select
    [ -d "$BASE/waa" ] && [ ! -L "$BASE/waa" ] || return 1
    waa_selftest_default
    # D3: "stock why=selftest-timeout" is the ONE stock state that keeps the derived files. The daemon
    # re-runs the self-test at the next boot; a pass writes mode aac, and without the files the shim
    # would serve the stock attribute file (derived-absent) with a log that says the repair worked.
    waa_s_keep=no
    if [ "$WAA_STREAM_DEFAULT" = aac ] || [ "$WAA_STREAM_WHY" = selftest-timeout ]; then waa_s_keep=yes; fi
    waa_mode_file stream-mode "$WAA_STREAM_DEFAULT" 1 || :
    waa_mode_file video-window "$WAA_VWIN_DEFAULT" 1 || :
    for waa_s in $WAA_STREAM_FILES; do
        remove_entry "$BASE/waa/$waa_s" || :
        # an empty directory placeholder goes too (one with content stays: the shim opens none)
        [ ! -d "$BASE/waa/$waa_s" ] || [ -L "$BASE/waa/$waa_s" ] || rmdir "$BASE/waa/$waa_s" 2>/dev/null || :
    done
    if [ "$waa_s_keep" = yes ]; then waa_stream_derive || return 1; fi
    sync
    waa_s_file=$BASE/waa/video-window
    [ -f "$waa_s_file" ] && [ ! -L "$waa_s_file" ] &&
        [ "$(cat "$waa_s_file" 2>/dev/null)" = "$WAA_VWIN_DEFAULT" ] || waa_vwin_ok=no
    waa_s_file=$BASE/waa/stream-mode
    [ -f "$waa_s_file" ] && [ ! -L "$waa_s_file" ] &&
        [ "$(sed -n '1p' "$waa_s_file" 2>/dev/null)" = "$WAA_STREAM_DEFAULT" ] || return 1
    # waa_stream_derive already checked each write or removed an unsupported copy.
    if [ "$waa_s_keep" = no ]; then
        for waa_s in $WAA_STREAM_FILES; do
            [ ! -f "$BASE/waa/$waa_s" ] || [ -L "$BASE/waa/$waa_s" ] || return 1
        done
    fi
    return 0
}
# REMOVE and every install that does not prepare wireless delete the marker too; with keep-mode
# (TURN OFF, a rebaseline while off) the marker, mode and window stay, only the derived files go.
# With keep-marker (INSTALL that finishes with wireless off, A08) the mode and window go but this
# build's self-test marker stays, so a later TURN ON derives the aac files instead of falling back
# to stock on a missing marker.
waa_stream_remove() {
    [ -d "$BASE/waa" ] && [ ! -L "$BASE/waa" ] || return 0
    for waa_s in $WAA_STREAM_FILES; do
        remove_entry "$BASE/waa/$waa_s" || return 1
    done
    # Fable B10: only INSTALL used to clear the debt. A full removal (REMOVE, failed rebaseline) must
    # take the durable strike and the tmpfs flag with it, or the next build inherits a verdict debt.
    if [ -z "${1:-}" ]; then
        waa_aac_strike_clear || return 1
        waa_fps_counter_clear || return 1
    fi
    if [ "${1:-}" = keep-mode ]; then return 0; fi
    remove_entry "$BASE/waa/stream-mode" || return 1
    remove_entry "$BASE/waa/video-window" || return 1
    if [ "${1:-}" = keep-marker ]; then return 0; fi
    remove_entry "$BASE/waa/aac-selftest"
}
# A current base stick has the two recovery digests, without the optional
# scripts. Only use installed code of the revision this stick understands.
waa_recovery_helper() {
    case "$1" in stop_waa.sh|waa_export.sh) ;; *) return 1;; esac
    waa_helper=$HERE/$1
    if [ -e "$waa_helper" ] || [ -L "$waa_helper" ]; then
        [ -f "$waa_helper" ] && [ ! -L "$waa_helper" ]
        return
    fi
    waa_helper=$BASE/tools/$1
    for waa_dir in "$BASE" "$BASE/tools"; do
        [ -d "$waa_dir" ] && [ ! -L "$waa_dir" ] || return 1
    done
    [ -f "$waa_helper" ] && [ ! -L "$waa_helper" ] || return 1
    for waa_path in "$BASE" "$BASE/tools" "$waa_helper"; do
        [ -O "$waa_path" ] || return 1
        waa_mode=$(stat -c %a "$waa_path") && [ "$((0$waa_mode & 022))" = 0 ] || return 1
    done
    waa_pins=$HERE/waa-recovery.sha256
    [ -f "$waa_pins" ] && [ ! -L "$waa_pins" ] || return 1
    waa_want=$(awk -v n="$1" '$2==n {v=$1; count++} END {if (count!=1) exit 1; print v}' "$waa_pins") || return 1
    waa_have=$(hash "$waa_helper") && [ "$waa_have" = "$waa_want" ]
}
waa_stop_capture() {
    waa_recovery_helper stop_waa.sh || fail 'Cannot verify the stop helper. Use the matching wireless trial USB stick.'
    # Even an older installed stop script sources common.sh beside $0.
    # Give it the USB entry path so its common and SHA helper come from here.
    sh -c 'script=$1; shift; . "$script"' "$HERE/stop_waa.sh" "$waa_helper" "$@"
}
# The guard binary for a menu action (fixtures: the host build named by
# MX5DR_FIXTURE_GUARD). Empty when none is installed.
waa_guard_exec() {
    waa_guard=$BASE/guard/mx5dr-guard
    if [ -n "$ROOT" ]; then waa_guard=${MX5DR_FIXTURE_GUARD:-}; fi
    [ -n "$waa_guard" ] && [ -f "$waa_guard" ] && [ -x "$waa_guard" ] || waa_guard=''
}
# The one way a menu withdraws a pending wireless AA authorization: the
# guard's waa-cancel (under the guard lock, so never while a selection
# decides; unlink, checked directory fsync even when nothing is pending,
# verified absent). With a current guard every other outcome (lock busy,
# barrier failed, answer lost) is unresolved: the menu action stops and the
# operator retries. Only without a guard, or with a guard positively
# identified as older than waa (no waa-cancel), or one that cannot be
# executed, an unlink and a global sync.
# Returns 1 when the authorization may still exist.
# What the installed guard can do: current (it has waa-cancel), legacy (read
# fine, no waa-cancel: older than waa), none (no guard file at all), inert
# (a regular file without execute permission), unknown (not a regular file,
# or its bytes could not be read).
waa_guard_kind() {
    waa_guard=$BASE/guard/mx5dr-guard
    if [ -n "$ROOT" ]; then waa_guard=${MX5DR_FIXTURE_GUARD:-}; fi
    waa_kind=none; waa_persistent=no
    if [ -z "$waa_guard" ] || { [ ! -e "$waa_guard" ] && [ ! -L "$waa_guard" ]; }; then waa_guard=''; return 0; fi
    waa_kind=unknown
    [ -f "$waa_guard" ] && [ ! -L "$waa_guard" ] || return 0
    # Read first: a read error leaves the capability unknown (grant kept).
    # Stock BusyBox grep reports a read error after open as "no match" (1),
    # so the whole file must be read successfully before that answer counts.
    cat "$waa_guard" > /dev/null 2>&1 || return 0
    if grep -q 'waa_cancel=' "$waa_guard" 2>/dev/null; then waa_capable=yes
    elif [ "$?" = 1 ]; then waa_capable=no
    else return 0; fi
    # A guard that keeps the owner's setting (guard/waa-on) answers waa_on=.
    if grep -q 'waa_on=' "$waa_guard" 2>/dev/null; then waa_persistent=yes
    elif [ "$?" = 1 ]; then waa_persistent=no
    else return 0; fi
    # A readable regular guard file nobody can execute (mode lost) cannot
    # select or hold the guard lock: the menus withdraw beside it, menu 1
    # replaces it.
    if [ ! -x "$waa_guard" ]; then waa_kind=inert; return 0; fi
    if [ "$waa_capable" = yes ]; then waa_kind=current; else waa_kind=legacy; fi
}
# The installed current guard's own checked turn-off (waa_guard_kind first):
# `waa-off` with a guard that keeps the setting, `waa-cancel` with a one-start
# guard (v1.6.0/v1.6.1; with the setting guard that command removes only the
# one-start files, never guard/waa-on). Sets waa_off to absent, revoked or
# unclear; returns 1 when unclear.
waa_guard_off() {
    waa_off=unclear
    if [ "$waa_persistent" = yes ]; then
        waa_answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-off 2>/dev/null) || return 1
        case "$waa_answer" in waa_off=absent|waa_off=revoked) waa_off=${waa_answer#waa_off=};; esac
    else
        waa_answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-cancel 2>/dev/null) || return 1
        case "$waa_answer" in waa_cancel=absent|waa_cancel=revoked) waa_off=${waa_answer#waa_cancel=};; esac
    fi
    [ "$waa_off" != unclear ] || return 1
    # off: no derived file. stream-mode stays: the daemon judges the stopped session after this, and a
    # later TURN ON must not bring back an AAC it lowered (REMOVE and INSTALL remove or rewrite it)
    waa_stream_remove keep-mode || :
}
waa_disarm() {
    if [ ! -d "$BASE/guard" ] || [ -L "$BASE/guard" ]; then return 0; fi
    waa_guard_kind
    # An unknown capability is unresolved: never a raw unlink next to a guard
    # that may be current (the operator retries).
    [ "$waa_kind" != unknown ] || return 1
    if [ "$waa_kind" = current ]; then
        waa_guard_off || return 1
        [ "$waa_off" != revoked ] || echo 'Wireless AA authorization revoked.'
        return 0
    fi
    waa_on_files=no
    for waa_name in waa-arm waa-on; do
        [ -e "$BASE/guard/$waa_name" ] || [ -L "$BASE/guard/$waa_name" ] || continue
        waa_on_files=yes
        rm -f "$BASE/guard/$waa_name" 2>/dev/null || rmdir "$BASE/guard/$waa_name" 2>/dev/null || :
    done
    [ "$waa_on_files" = yes ] || return 0
    sync
    for waa_name in waa-arm waa-on; do
        [ ! -e "$BASE/guard/$waa_name" ] && [ ! -L "$BASE/guard/$waa_name" ] || return 1
    done
    echo 'Wireless AA authorization revoked.'
}
# Menu 1 (an update) and rebaseline keep the owner's wireless setting when the
# installed guard has one (owner decision 2026-11-21: on until turned off).
# With an older guard (one-boot authorizations) they withdraw a pending one
# as before; that update then turns it on (no choice recorded). Returns 1
# when it may still be pending.
# The owner's setting (guard/waa-on) removed outright: through a guard that
# keeps it (waa-off, under its lock), otherwise unlink, sync, verified gone.
# Menu 1 uses it where the setting cannot be the owner's current one (round 9
# H): a fresh INSTALL (no installed.txt; not the touch repair, MX5DR_REPAIR=1)
# and an INSTALL over a one-start guard, which never read it (a v1.6.x stick's
# REMOVE or INSTALL leaves it). Returns 1 when it may still exist.
waa_setting_off() {
    if [ ! -d "$BASE/guard" ] || [ -L "$BASE/guard" ]; then return 0; fi
    [ -e "$BASE/guard/waa-on" ] || [ -L "$BASE/guard/waa-on" ] || return 0
    waa_guard_kind
    if [ "$waa_kind" = current ] && [ "$waa_persistent" = yes ]; then waa_guard_off || return 1
    else
        rm -f "$BASE/guard/waa-on" 2>/dev/null || rmdir "$BASE/guard/waa-on" 2>/dev/null || :
        sync
        [ ! -e "$BASE/guard/waa-on" ] && [ ! -L "$BASE/guard/waa-on" ] || return 1
    fi
    echo 'The wireless AA setting of an earlier installation was removed.'
}
# The owner's TURN OFF, kept beside the setting (owner 2026-11-22: INSTALL turns
# wireless on unless the owner turned it off). guard/waa-owner-off only matters
# while guard/waa-on is absent: the setting decides every start, the marker only
# tells INSTALL (and the first screen) that "off" was the owner's choice. So
# TURN OFF writes it BEFORE the setting goes and TURN ON removes it AFTER the
# setting is written: a power cut between the two steps leaves the old state
# ("on" with a marker reads on), never an off that a later update turns on.
# Written temp + rename + sync, then checked; returns 1 when not confirmed.
waa_owner_off_write() {
    [ -d "$BASE/guard" ] && [ ! -L "$BASE/guard" ] || return 1
    waa_mark=$BASE/guard/waa-owner-off
    if [ -f "$waa_mark" ] && [ ! -L "$waa_mark" ]; then return 0; fi
    remove_entry "$waa_mark" || return 1
    printf 'mx5dr-waa-owner-off-v1\n' > "$waa_mark.new.$$" && chmod 0600 "$waa_mark.new.$$" &&
        mv -f "$waa_mark.new.$$" "$waa_mark" && sync || { rm -f "$waa_mark.new.$$"; return 1; }
    [ -f "$waa_mark" ] && [ ! -L "$waa_mark" ]
}
# TURN ON, REMOVE and a fresh INSTALL forget it (any type of that name; a
# directory counts as present for the readers, so it goes too).
waa_owner_off_clear() {
    waa_mark=$BASE/guard/waa-owner-off
    [ -e "$waa_mark" ] || [ -L "$waa_mark" ] || return 0
    rm -f "$waa_mark" 2>/dev/null || rmdir "$waa_mark" 2>/dev/null || :
    sync
    [ ! -e "$waa_mark" ] && [ ! -L "$waa_mark" ]
}
waa_update_disarm() {
    if [ ! -d "$BASE/guard" ] || [ -L "$BASE/guard" ]; then return 0; fi
    waa_guard_kind
    if [ "$waa_kind" != current ] || [ "$waa_persistent" != yes ]; then waa_disarm && waa_setting_off || return 1; fi
    # The one-boot files of earlier versions: a guard with the standing setting
    # never reads them (the update that brings it turns wireless on).
    waa_legacy=no
    for waa_name in waa-arm waa-consumed; do
        [ -e "$BASE/guard/$waa_name" ] || [ -L "$BASE/guard/$waa_name" ] || continue
        waa_legacy=yes
        rm -f "$BASE/guard/$waa_name" 2>/dev/null || rmdir "$BASE/guard/$waa_name" 2>/dev/null || return 1
    done
    [ "$waa_legacy" = no ] || echo 'An old one-start wireless AA request was removed (the wireless setting is unchanged).'
}
# True when the current boot runs the wireless candidate (a positive
# guard/waa-last of this kernel boot): its files stay until a verified new boot.
# Returns 0 active, 1 inactive (no positive receipt, or one of a verified
# different boot), 2 unknown (a positive receipt, or an unreadable record,
# with no readable kernel boot id): callers refuse replacement on 0 and 2.
waa_active_boot() {
    waa_last=$BASE/guard/waa-last
    [ -e "$waa_last" ] || [ -L "$waa_last" ] || return 1
    [ -f "$waa_last" ] && [ ! -L "$waa_last" ] && [ -r "$waa_last" ] || return 2
    [ "$(wc -c < "$waa_last")" -le "$((256 + ${#ROOT}))" ] || return 2
    waa_receipt=$(awk -v prefix="$ROOT/tmp/mx5dr-trial-" '
        NR==1 && $0=="mx5dr-waa-v1" {h=1}
        NR==2 && /^boot_id=/ {b=substr($0,9)}
        NR==3 && $0=="requested=yes" {q=1}
        NR==4 && /^committed=(yes|no)$/ {c=substr($0,11)}
        NR==5 && /^reason=[a-z0-9_:]+$/ {r=substr($0,8)}
        NR==6 && /^trial=/ {t=substr($0,7)}
        END {
            if (!h || !q || NR!=6 || !b || !r) exit 1
            if (c=="no" && t=="none") print "inactive"
            else if (c=="yes" && r=="ok" && index(t,prefix)==1 && length(t)==length(prefix)+14 &&
                     substr(t,length(prefix)+1,6) ~ /^[a-zA-Z0-9]+$/ && substr(t,length(t)-7)=="/sm.conf") print b
            else exit 1
        }' "$waa_last" 2>/dev/null) || return 2
    [ "$waa_receipt" != inactive ] || return 1
    valid_boot_id "$waa_receipt" || return 2
    waa_boot=$(read_boot_record "$ROOT/proc/sys/kernel/random/boot_id") || return 2
    [ "$waa_receipt" = "$waa_boot" ] || return 1
    return 0
}
# The daemon's private state directory (waa/daemon storage.c): created by an
# explicit preparation, root-owned, mode 0700. An existing one is left as it
# is (the guard and menu 2 report a wrong owner or mode as waa_state), except
# the AP worker's start records (waa/ap/ap.sh: every ap-* file there): a try
# mark left by a death inside a tuned start keeps later starts plain and
# without a scan, and this version may carry another tuned file and scan, so
# this INSTALL forgets them all, by pattern (remove_entry skips the pattern
# itself when nothing matches, and directories).
provision_waa_state() {
    waa_state_dir=$persist/waa
    if [ ! -e "$waa_state_dir" ] && [ ! -L "$waa_state_dir" ]; then
        # Created 0700 in one step: a power cut never leaves a wider directory
        # (stop_waa.sh, and so menu 4, refuse an unsafe one).
        (umask 077; mkdir "$waa_state_dir") && chmod 0700 "$waa_state_dir" || return 1
        if [ -z "$ROOT" ]; then chown 0 "$waa_state_dir" || return 1; fi
    fi
    [ -d "$waa_state_dir" ] && [ ! -L "$waa_state_dir" ] || return 0
    for waa_record in "$waa_state_dir"/ap-* "$waa_state_dir/radio-arm" "$waa_state_dir/.radio-arm.new" \
                      "$waa_state_dir/radio-arm-retired" "$waa_state_dir/.radio-arm-retired.new"; do
        remove_entry "$waa_record" || {
            echo 'Warning: cannot forget the access point start records; it may keep its plain settings.'
            break
        }
    done
}
# guard/waa-prepare: menu 1's result for menu 2 (prepared yes/no, reason).
record_waa() {
    printf 'mx5dr-waa-prepare-v1\nprepared=%s\nreason=%s\n' "$1" "$2" > "$BASE/guard/waa-prepare.new.$$" &&
        chmod 0600 "$BASE/guard/waa-prepare.new.$$" &&
        mv -f "$BASE/guard/waa-prepare.new.$$" "$BASE/guard/waa-prepare"
}
verify_firmware() {
    regular "$ROOT/jci/version.ini"
    grep -q '^JCI_SW_VER="MAZ_CMU-150_74.00.324"$' "$ROOT/jci/version.ini" || fail 'Wrong firmware version'
    grep -q '^JCI_SW_FLAVOR="cmu150_NA"$' "$ROOT/jci/version.ini" || fail 'Wrong firmware region'
    grep -q '^JCI_SW_VER_PATCH="A"$' "$ROOT/jci/version.ini" || fail 'Wrong firmware patch'
    while read -r want name; do
        [ -n "$want" ] || continue
        regular "$ROOT/$name"
        [ "$(hash "$ROOT/$name")" = "$want" ] || fail "Firmware hash mismatch: $name"
    done < "$HERE/firmware.sha256"
}
set_config() {
    tmp=$BASE/mx5dr.conf.new.$$
    # The always-on BETA install (persistent policy) uses the quiet journal
    # profile and a 48 MiB trace ring (3 x 16 MiB; boots append to trace.0
    # until it is full, so the ring is the newest rows whatever the number
    # of boots, validation/LOG_RETENTION_2026-10-10.md);
    # one-boot trials keep the full profile.
    if [ "${POLICY:-}" = persistent ]; then
        printf 'mode=%s\nmax_log_bytes=16777216\nmax_log_files=3\nsample_ms=1000\nlog_profile=persistent\n' "$MODE" > "$tmp"
    else
        printf 'mode=%s\nmax_log_bytes=41943040\nmax_log_files=3\nsample_ms=1000\n' "$MODE" > "$tmp"
    fi
    chmod 0644 "$tmp"
    if [ -z "$ROOT" ]; then chown 0 "$tmp"; fi
    mv -f "$tmp" "$BASE/mx5dr.conf"
}

# Only explicit installation/rearm may prepare another capture session.
# Never discard journal files or recursively remove an unexpected marker.
clear_capture_markers() {
    if [ -e "$BASE/logs/capture.stop" ] || [ -L "$BASE/logs/capture.stop" ]; then
        [ -d "$BASE/logs/capture.stop" ] && [ ! -L "$BASE/logs/capture.stop" ] || fail 'Invalid capture stop marker'
        rmdir "$BASE/logs/capture.stop" || fail 'Capture stop marker is not empty'
    fi
    if [ -e "$BASE/logs/capture.done" ] || [ -L "$BASE/logs/capture.done" ]; then
        regular "$BASE/logs/capture.done"
        rm "$BASE/logs/capture.done" || fail 'Cannot clear capture acknowledgement'
    fi
}

valid_boot_id() {
    printf '%s\n' "$1" | awk '
        NR==1 {
            s=$0
            if (length(s)!=36 || substr(s,9,1)!="-" || substr(s,14,1)!="-" ||
                substr(s,19,1)!="-" || substr(s,24,1)!="-") bad=1
            gsub(/-/,"",s)
            if (length(s)!=32 || s !~ /^[0-9a-f]+$/) bad=1
        }
        NR>1 {bad=1}
        END {exit (NR!=1 || bad)}'
}
read_boot_record() {
    boot_record_path=$1
    [ -f "$boot_record_path" ] && [ ! -L "$boot_record_path" ] || return 1
    boot_record_bytes=$(wc -c < "$boot_record_path") || return 1
    [ "$boot_record_bytes" -eq 37 ] || return 1
    boot_record_id=$(cat "$boot_record_path") || return 1
    valid_boot_id "$boot_record_id" || return 1
    # Command substitution can discard NUL and trailing LF. Compare the file's
    # actual bytes so neither corruption can become a qualified boot marker.
    boot_record_actual_raw=$(od -v -An -t x1 "$boot_record_path") || return 1
    boot_record_expected_raw=$(printf '%s\n' "$boot_record_id" | od -v -An -t x1) || return 1
    boot_record_actual=$(printf '%s\n' "$boot_record_actual_raw" | tr -d '[:space:]') || return 1
    boot_record_expected=$(printf '%s\n' "$boot_record_expected_raw" | tr -d '[:space:]') || return 1
    [ "${#boot_record_actual}" -eq 74 ] && [ "${#boot_record_expected}" -eq 74 ] || return 1
    [ "$boot_record_actual" = "$boot_record_expected" ] || return 1
    [ "${2:-}" = quiet ] && return 0
    printf '%s\n' "$boot_record_id"
}

# Check before changing service startup or rearm templates. Do not replace a
# previous trial's diagnostic marker until the target guard has actually armed.
prepare_arm_boot() {
    arm_boot_id=$(read_boot_record "$ROOT/proc/sys/kernel/random/boot_id") || fail 'Invalid arming boot ID'
}

# Keep the prior trial's boot ID for export, but never pair it with a new arm.
# A failed retry then remains diagnostically unconfirmed without deleting raw
# logs or the earlier ID.
stash_arm_boot() {
    arm_marker_old=$BASE/guard/armed-boot
    arm_marker_previous=$BASE/guard/armed-boot.previous
    # A malformed old marker is itself a failed rearm. Revoke the old arm on
    # any failure after entering this transaction, including type validation.
    ARM_PENDING=1
    if [ -e "$arm_marker_old" ] || [ -L "$arm_marker_old" ]; then
        read_boot_record "$arm_marker_old" quiet || fail 'Invalid prior arming boot marker; menu 6 removes it, then menu 1'
    fi
    if [ -e "$arm_marker_previous" ] || [ -L "$arm_marker_previous" ]; then
        read_boot_record "$arm_marker_previous" quiet || fail 'Invalid previous arming boot marker; menu 6 removes it, then menu 1'
    fi
    if [ -e "$arm_marker_old" ]; then
        mv -f "$arm_marker_old" "$arm_marker_previous" || fail 'Cannot preserve prior arming boot marker'
        sync
    fi
}

# Diagnostic only: selection still belongs to the target guard at autostart.
# The caller revokes arm if this post-arm publication fails.
record_arm_boot() {
    arm_boot_tmp=$BASE/guard/armed-boot.new.$$
    [ ! -e "$arm_boot_tmp" ] && [ ! -L "$arm_boot_tmp" ] || return 1
    if [ -e "$BASE/guard/armed-boot" ] || [ -L "$BASE/guard/armed-boot" ]; then
        [ -f "$BASE/guard/armed-boot" ] && [ ! -L "$BASE/guard/armed-boot" ] || return 1
    fi
    printf '%s\n' "$arm_boot_id" > "$arm_boot_tmp" || return 1
    chmod 0600 "$arm_boot_tmp" || return 1
    if [ -z "$ROOT" ]; then chown 0 "$arm_boot_tmp" || return 1; fi
    sync || return 1
    mv -f "$arm_boot_tmp" "$BASE/guard/armed-boot" || return 1
    sync || return 1
}
