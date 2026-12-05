#!/bin/sh
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
# The install record (survey 2026-11-25: an INSTALL boot restarts before any
# boot record): logs/install.log gets, per INSTALL, the uptime at its start
# and end and what it applied, at most 4 KiB (oldest lines go). Best effort.
install_uptime() { awk 'NR==1 && $1 ~ /^[0-9]+(\.[0-9]+)?$/ {u=$1} END {print (u==""?"unknown":u)}' "$ROOT/proc/uptime" 2>/dev/null || echo unknown; }
INSTALL_T0=$(install_uptime)
install_record() {
    rec=$BASE/logs/install.log
    [ -d "$BASE/logs" ] && [ ! -L "$BASE/logs" ] && [ ! -L "$rec" ] || return 0
    if [ -e "$rec" ] && { [ ! -f "$rec" ] || ! rec_bytes=$(wc -c < "$rec"); }; then return 0; fi
    if [ -f "$rec" ] && [ "$rec_bytes" -gt 3584 ]; then
        tail -c 3072 "$rec" | awk 'NR>1' > "$rec.new.$$" && mv -f "$rec.new.$$" "$rec" || { rm -f "$rec.new.$$"; return 0; }
    fi
    printf '%s %s\n' "$1" "$2" >> "$rec" 2>/dev/null || :
}
install_boot=$(read_boot_record "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null | cut -c1-8)
[ -n "$install_boot" ] || install_boot=unknown
# Any menu 1 first takes the menu serialization (the kernel mount lock, as
# every installer, export and the wireless trial wrapper) and, with a guard
# older than the standing setting, withdraws a pending one-boot wireless
# authorization, before anything that can end it early. The owner's setting
# (guard/waa-on) and the owner's TURN OFF (guard/waa-owner-off) are kept: an
# update changes neither. A fresh INSTALL (nothing installed; not the touch
# screen's repair) forgets both left by an earlier installation; at its end
# it turns wireless on like any INSTALL the owner did not turn off.
validate_persist
if [ -z "$ROOT" ] || [ "${MX5DR_FIXTURE_MOUNT_LOCK:-}" = 1 ]; then lock_mounts; fi
if [ ! -f "$BASE/installed.txt" ] && [ "${MX5DR_REPAIR:-}" != 1 ]; then
    waa_setting_off || fail 'Cannot remove the wireless AA setting of an earlier installation (the guard is busy or storage failed); nothing changed. Try again.'
    waa_owner_off_clear || fail 'Cannot remove the wireless AA choice of an earlier installation (storage failed); nothing changed. Try again.'
fi
waa_update_disarm || fail 'Cannot revoke the pending wireless AA authorization (the guard is busy or storage failed); nothing changed. Try again.'
waa_ab=0
waa_active_boot || waa_ab=$?
[ "$waa_ab" != 2 ] || fail 'Cannot tell whether wireless AA runs in this boot (boot ID or record unreadable); nothing changed. Restart the CMU (menu 5), then menu 1.'
MODE=OBSERVE
# Maintainer-selected trial default, never shell-sourced and never ASSIST.
# BETA (SHADOW capture plus the MODEL-domain replacement) is accepted only as
# an explicit bundle default or option; it is never the unmarked default.
# Validate even when an explicit CLI mode overrides it; reject before writes.
if [ -e "$HERE/bundle-default-mode" ] || [ -L "$HERE/bundle-default-mode" ]; then
    regular "$HERE/bundle-default-mode"
    [ "$(wc -c < "$HERE/bundle-default-mode")" -le 8 ] || fail 'Invalid bundle default mode'
    MODE=$(awk 'NR==1 && ($0=="OBSERVE" || $0=="SHADOW" || $0=="BETA") {mode=$0}
        END {if(NR!=1 || mode=="") exit 1; print mode}' "$HERE/bundle-default-mode") || fail 'Invalid bundle default mode'
    case "$MODE" in OBSERVE|SHADOW|BETA) ;; *) fail 'Invalid bundle default mode';; esac
fi
WITH_WCP=0
# BETA is the v1.0 product: installed PERSISTENT, decided again by the guard on
# every boot with an automatic fail-safe. --one-boot keeps the earlier single
# guarded trial for BETA; OBSERVE/SCRUB/SHADOW are always one-boot trials.
FORCE_ONE_BOOT=0
# Running the installer authorizes the temporary writes it needs. Restore every
# mount we changed in common.sh's exit trap, including on installation failure.
ALLOW_REMOUNT=1
[ -z "$ROOT" ] || ALLOW_REMOUNT=0 # Fixtures must never remount the host.
for arg in "$@"; do
    case "$arg" in
      --with-wcp) WITH_WCP=1;;
      --remount) ALLOW_REMOUNT=1;;
      --no-remount) ALLOW_REMOUNT=0;;
      --one-boot) FORCE_ONE_BOOT=1;;
      --mode=OBSERVE|--mode=SCRUB|--mode=SHADOW|--mode=BETA|--mode=OFF) MODE=${arg#--mode=};;
      *) fail "Unknown option $arg (ASSIST is not deployable)";;
    esac
done
[ -z "$ROOT" ] || [ "$ALLOW_REMOUNT" = 0 ] || fail 'No remounts permitted for fixtures'
POLICY=one-boot
if [ "$MODE" = BETA ] && [ "$FORCE_ONE_BOOT" = 0 ]; then POLICY=persistent; fi
if [ "$MODE" != OFF ]; then prepare_arm_boot; fi
# Published bundles carry a full manifest; developer bundles still use the
# mandatory per-binary hashes below. Do not require a separate user command.
if [ -e "$HERE/SHA256SUMS" ] || [ -L "$HERE/SHA256SUMS" ]; then
    verify_bundle_manifest
fi
# Release identity (one line, X.Y.Z or X.Y.Z-tag.N); optional for developer bundles.
VERSION=''
if [ -e "$HERE/bundle-version" ] || [ -L "$HERE/bundle-version" ]; then
    regular "$HERE/bundle-version"
    [ "$(wc -c < "$HERE/bundle-version")" -le 32 ] || fail 'Invalid bundle version'
    VERSION=$(awk 'NR==1 && /^[0-9]+\.[0-9]+\.[0-9]+(-[a-z]+\.[0-9]+)?$/ {v=$0} END {if(NR!=1 || v=="") exit 1; print v}' "$HERE/bundle-version") ||
        fail 'Invalid bundle version'
fi
regular "$HERE/mx5dr-sha256"
regular "$HERE/mx5dr-sha256.sha256"
[ "$(hash "$HERE/mx5dr-sha256")" = "$(awk 'NR==1{print $1}' "$HERE/mx5dr-sha256.sha256")" ] || fail 'Hash helper checksum mismatch'
verify_firmware
# Phone IMU channel, stage 1 record-only (validation/PHONE_IMU_CHANNEL_2026-10-14.md):
# SHADOW/BETA trial templates start the stock bds with our configuration copy.
BT=0
if [ "$MODE" = SHADOW ] || [ "$MODE" = BETA ]; then
    regular "$HERE/edit_bds.awk"
    regular "$HERE/bt.sha256"
    if bt_stock_ok; then BT=1
    else echo 'Phone IMU Bluetooth service not prepared: the stock Bluetooth files differ from the checked ones.'; fi
fi
# Optional wireless Android Auto (waa, common.sh): only the persistent BETA
# product, only a complete checked payload and the pinned stock Bluetooth
# files. Otherwise it is not prepared (WAA_REASON) and aa-dr installs as before.
WAA=0
WAA_REASON=not_persistent_beta
if [ "$MODE" = BETA ] && [ "$POLICY" = persistent ]; then
    if ! waa_bundle_ok; then :
    elif [ "$BT" != 1 ]; then WAA_REASON=stock_bluetooth_differs
    else WAA=1; fi
fi
regular "$HERE/libmx5dr.so"
regular "$HERE/libmx5dr.so.sha256"
[ "$(wc -c < "$HERE/libmx5dr.so")" -ge 52 ] || fail 'Truncated ELF header'
want=$(awk 'NR==1{print $1}' "$HERE/libmx5dr.so.sha256")
[ "$(hash "$HERE/libmx5dr.so")" = "$want" ] || fail 'Payload checksum mismatch'
# ELF magic, 32-bit, little-endian, current version; ET_DYN and EM_ARM.
magic=$(od -An -t u1 -N 7 "$HERE/libmx5dr.so" | tr -s ' ' | sed 's/^ //;s/ $//')
arch=$(od -An -t u1 -j 16 -N 4 "$HERE/libmx5dr.so" | tr -s ' ' | sed 's/^ //;s/ $//')
[ "$magic" = '127 69 76 70 1 1 1' ] && [ "$arch" = '3 0 40 0' ] || fail 'Payload must be little-endian ARM32 ELF shared object'
regular "$HERE/libmx5dr-vimtap.so"
regular "$HERE/libmx5dr-vimtap.so.sha256"
[ "$(wc -c < "$HERE/libmx5dr-vimtap.so")" -ge 52 ] || fail 'Truncated VBS tap ELF header'
tap_want=$(awk 'NR==1{print $1}' "$HERE/libmx5dr-vimtap.so.sha256")
[ "$(hash "$HERE/libmx5dr-vimtap.so")" = "$tap_want" ] || fail 'VBS tap checksum mismatch'
magic=$(od -An -t u1 -N 7 "$HERE/libmx5dr-vimtap.so" | tr -s ' ' | sed 's/^ //;s/ $//')
arch=$(od -An -t u1 -j 16 -N 4 "$HERE/libmx5dr-vimtap.so" | tr -s ' ' | sed 's/^ //;s/ $//')
[ "$magic" = '127 69 76 70 1 1 1' ] && [ "$arch" = '3 0 40 0' ] || fail 'VBS tap must be little-endian ARM32 ELF shared object'
regular "$HERE/libmx5dr-ldstap.so"
regular "$HERE/libmx5dr-ldstap.so.sha256"
[ "$(wc -c < "$HERE/libmx5dr-ldstap.so")" -ge 52 ] || fail 'Truncated LDS tap ELF header'
lds_want=$(awk 'NR==1{print $1}' "$HERE/libmx5dr-ldstap.so.sha256")
[ "$(hash "$HERE/libmx5dr-ldstap.so")" = "$lds_want" ] || fail 'LDS tap checksum mismatch'
magic=$(od -An -t u1 -N 7 "$HERE/libmx5dr-ldstap.so" | tr -s ' ' | sed 's/^ //;s/ $//')
arch=$(od -An -t u1 -j 16 -N 4 "$HERE/libmx5dr-ldstap.so" | tr -s ' ' | sed 's/^ //;s/ $//')
[ "$magic" = '127 69 76 70 1 1 1' ] && [ "$arch" = '3 0 40 0' ] || fail 'LDS tap must be little-endian ARM32 ELF shared object'
regular "$HERE/mx5dr-collector"
regular "$HERE/mx5dr-collector.sha256"
[ "$(wc -c < "$HERE/mx5dr-collector")" -ge 52 ] || fail 'Truncated collector ELF header'
collector_want=$(awk 'NR==1{print $1}' "$HERE/mx5dr-collector.sha256")
[ "$(hash "$HERE/mx5dr-collector")" = "$collector_want" ] || fail 'Collector checksum mismatch'
magic=$(od -An -t u1 -N 7 "$HERE/mx5dr-collector" | tr -s ' ' | sed 's/^ //;s/ $//')
arch=$(od -An -t u1 -j 16 -N 4 "$HERE/mx5dr-collector" | tr -s ' ' | sed 's/^ //;s/ $//')
[ "$magic" = '127 69 76 70 1 1 1' ] || fail 'Collector must be little-endian ARM32 ELF'
case "$arch" in '2 0 40 0'|'3 0 40 0') ;; *) fail 'Collector must be ARM32 executable';; esac
regular "$HERE/mx5dr-guard"
regular "$HERE/mx5dr-guard.sha256"
[ "$(hash "$HERE/mx5dr-guard")" = "$(awk 'NR==1{print $1}' "$HERE/mx5dr-guard.sha256")" ] || fail 'Guard checksum mismatch'
# Same target ABI envelope as the experimental library; never run host helper on CMU.
magic=$(od -An -t u1 -N 7 "$HERE/mx5dr-guard" | tr -s ' ' | sed 's/^ //;s/ $//')
arch=$(od -An -t u1 -j 18 -N 2 "$HERE/mx5dr-guard" | tr -s ' ' | sed 's/^ //;s/ $//')
[ "$magic" = '127 69 76 70 1 1 1' ] && [ "$arch" = '40 0' ] || fail 'Guard must be ARM32 little-endian ELF'
# Do not replace a DSO still referenced by a legacy permanent installation.
# Its removal is a separate, inspectable operation before this one-boot install.
for name in sm.conf sm_WCP.conf; do
    regular "$ROOT/jci/sm/$name"
    ! grep -F "$TOKEN" "$ROOT/jci/sm/$name" >/dev/null || fail 'Legacy persistent mx5dr preload found; run uninstall.sh first, then install one-boot package'
    ! grep -F "$TAP_TOKEN" "$ROOT/jci/sm/$name" >/dev/null || fail 'Persistent VBS tap preload found; run uninstall.sh first, then install one-boot package'
    ! grep -F "$LDS_TOKEN" "$ROOT/jci/sm/$name" >/dev/null || fail 'Persistent LDS tap preload found; run uninstall.sh first, then install one-boot package'
done
payload_bytes=0
for name in libmx5dr.so libmx5dr-vimtap.so libmx5dr-ldstap.so mx5dr-collector mx5dr-guard mx5dr-sha256; do
    payload_bytes=$((payload_bytes + $(wc -c < "$HERE/$name")))
done
# The optional payload never raises the threshold of the base install: when
# only its share is missing, aa-dr installs without it.
# waa_space.sh adds what a wireless trial writes on top of the WAA_FILES
# payload (daemon logs, snapshots, launcher logs, metadata, editor staging).
if [ "$WAA" = 1 ]; then
    waa_bytes=0
    # the suffix is stripped outside the arithmetic: the car's BusyBox 1.19.2 ash garbles ${name%:*}
    # inside $(( $( ) )) (a stray byte after the file name, then "arithmetic syntax error")
    for name in $WAA_FILES; do
        waa_file=${name%:*}
        waa_size=$(wc -c < "$HERE/waa/$waa_file")
        waa_bytes=$((waa_bytes + waa_size))
    done
    if ! waa_extra=$(sh "$HERE/waa_space.sh" 2>/dev/null) || [ -z "$waa_extra" ] ||
       [ -n "$(printf '%s' "$waa_extra" | tr -d '0-9')" ]; then
        waa_extra=-1
    fi
    if [ "$waa_extra" -ge 0 ] && waa_bytes=$((waa_bytes + waa_extra)) &&
       (require_trial_space "$((payload_bytes + waa_bytes))") > /dev/null 2>&1; then
        payload_bytes=$((payload_bytes + waa_bytes))
    else
        WAA=0
        WAA_REASON=no_space
    fi
fi
require_trial_space "$payload_bytes"
# With wireless on, every boot is wireless: the update stops it for the rest
# of this boot (daemon.stop, the daemon's exit joined; as menu 4 and SAVE LOGS
# do), here, after every read-only check and before the first write, so a
# damaged or wrong stick costs nothing (round 8 S4). Replaced files are new
# inodes: the shim stays mapped in the stock process until the restart; the
# next boot is the update's normal probation boot.
if [ "$waa_ab" = 0 ]; then
    waa_stop_capture --menu-locked || fail 'Wireless stop incomplete: nothing changed. Try again.'
    [ -n "$ROOT" ] || sleep 1   # the stock log's session-end lines
fi
# The stock side's source and resume lines at this stop (read only; to the
# INSTALL output, which the touch screen keeps on the stick).
stock_resume_rows 2>/dev/null || :
prepare_collector_storage
install_previous=none
if [ -f "$BASE/installed.txt" ] && [ ! -L "$BASE/installed.txt" ]; then
    install_previous=$(awk -F= '$1=="version" && $2 ~ /^[0-9a-z.-]+$/ {v=$2} END {print (v==""?"none":v)}' "$BASE/installed.txt" 2>/dev/null) ||
        install_previous=unknown
fi
install_record "$INSTALL_T0" "install_start boot=$install_boot bundle=${VERSION:-none} mode=$MODE policy=$POLICY previous=$install_previous"
[ ! -e "$BASE/pending" ] || fail 'Incomplete transaction (an earlier install was interrupted): choose 4, then 1 again'
# The strikes of the previous build do not survive INSTALL (SPEC2 "Installer rules"): clear both
# the durable counter and the per-boot tmpfs flag before the new daemon can read them.
waa_aac_strike_clear || echo 'Warning: the previous AAC strike record could not be cleared; the next start may inherit it.'
waa_fps_counter_clear || echo 'Warning: the old 30/60 fps counter could not be removed.'
# The on-car decoder self-test runs here (once, or twice when the first result is a timeout): the
# wireless daemon was stopped above, and this is before the point of no return (the disarm below).
# Its result decides this INSTALL's stream mode. Then the selection this INSTALL decided is reset
# and verified before anything new is published.
if [ "$WAA" = 1 ]; then
    waa_selftest_run || fail 'Wireless AA: the decoder self-test could not run or its result could not be saved. Nothing else changed: the installed version stays as it was. Restart the CMU (menu 5), then menu 1 again.'
    waa_stream_reset || fail 'Wireless AA: the compressed-audio selection decided by this INSTALL cannot be written and verified (waa/stream-mode or a derived file cannot be replaced). Nothing else changed: the installed version stays as it was. Restart the CMU (menu 5), then menu 1 again.'
    [ "$waa_vwin_ok" = yes ] ||
        echo "Wireless AA video window: not set to $WAA_VWIN_DEFAULT (waa/video-window cannot be replaced); this install runs the window the file already holds, or the stock one."
fi
# Rotated trace files of earlier builds above the persistent cap (counted as
# free space by require_trial_space).
prune_oversize_traces
mount_rw "$ROOT/jci/sm"
mount_rw "$ROOT/usr/bin"
[ ! -L "$BASE/guard" ] || fail 'Symlink guard directory'
mkdir -p "$BASE/guard"
chmod 0700 "$BASE/guard"
if [ -z "$ROOT" ]; then chown 0 "$BASE" "$BASE/guard"; fi
if [ "$BT" = 1 ]; then stage_bt_config; fi
# A retry must not reuse the old trial's boot marker if later staging fails.
if [ "$MODE" != OFF ]; then stash_arm_boot; fi
# Menu 1 resets the persistent state (guard enable) and acknowledges a runtime
# disable marker. Keep the previous files first: numbered, no clock, last 3.
previous=
if [ "$POLICY" = persistent ]; then
    evidence=''
    for item in "$BASE/guard/persist-state" "$BASE/guard/last-decision" "$BASE/logs/disable-next-start"; do
        if [ -e "$item" ] || [ -L "$item" ]; then regular "$item"; evidence="$evidence $item"; fi
    done
    if [ -n "$evidence" ]; then
        previous_trip=unknown
        previous_status=
        guard_exec=$BASE/guard/mx5dr-guard
        if [ -n "$ROOT" ]; then guard_exec=${MX5DR_FIXTURE_GUARD:-$ROOT/missing-guard}; fi
        if [ -e "$BASE/guard/persist" ] && [ -f "$guard_exec" ] && [ -x "$guard_exec" ]; then
            previous_status=$(MX5DR_GUARD_ROOT=$ROOT "$guard_exec" status 2>/dev/null) || previous_status=
            previous_trip=$(printf '%s\n' "$previous_status" |
                awk -F= '$1=="persist" {p=$2} $1=="tripped" {t=$2} END {if(p=="tripped") print t; else if(p!="") print "no"; else print "unknown"}') ||
                previous_trip=unknown
            case "$previous_trip" in ''|*[!a-z_]*) previous_trip=unknown;; esac
        fi
        kept=$BASE/backups/persist-evidence
        [ ! -L "$kept" ] || fail 'Symlink evidence directory'
        mkdir -p "$kept"
        number=0
        for entry in "$kept"/[0-9]*; do
            name=${entry##*/}
            case "$name" in *[!0-9]*) continue;; esac
            [ -d "$entry" ] && [ ! -L "$entry" ] || continue
            [ "$name" -le "$number" ] || number=$name
        done
        number=$((number + 1))
        mkdir "$kept/$number"
        for item in $evidence; do cp -pP "$item" "$kept/$number/" || fail 'Cannot keep previous BETA evidence'; done
        # A wireless update replaces several files bound by one manifest.
        # Keep their old inodes until the new guard has enabled the new set.
        if printf '%s\n' "$previous_status" | awk '$0=="verify=ok"{v=1} $0=="waa_on=yes"{w=1}
            $0=="waa_inputs=ok"{i=1} END{exit !(v && w && i)}'; then
            previous=$kept/$number/boot
            (
                umask 077
                cd "$BASE"
                mkdir -p "$previous/files/guard" "$previous/files/tools" "$previous/files/bt" "$previous/files/waa/ap"
                # Some storage does not support hard links. A failed copy
                # stops the update here, with the original files still live.
                keep_file() { regular "$1"; ln "$1" "$2" 2>/dev/null || cp -p "$1" "$2"; }
                for dir in tools bt waa waa/ap; do [ ! -L "$dir" ] || exit 1; done
                for file in libmx5dr.so libmx5dr-vimtap.so libmx5dr-ldstap.so mx5dr.conf mx5dr-collector installed.txt tunnels-v1.bin \
                    MAP_DATA_NOTICE.md tunnels-v1.manifest.json guard/persist guard/persist-state \
                    guard/*.trial guard/*.source.sha256 guard/waa-prepare bt/BdsConfiguration.xml bt/BdsConfiguration.xml.sha256 \
                    tools/*.sh tools/*.awk tools/*.sha256 tools/mx5dr-sha256 \
                    waa/payload.sha256 waa/BdsConfiguration.xml waa/BdsConfiguration.xml.sha256; do
                    [ ! -f "$file" ] || keep_file "$file" "$previous/files/$file"
                done
                for entry in $WAA_FILES; do
                    file=waa/${entry%:*}
                    keep_file "$file" "$previous/files/$file"
                done
                keep_file guard/mx5dr-guard "$previous/old-guard"
                keep_file guard/mx5dr-guard "$previous/new-guard"
                cp "$ROOT/proc/sys/kernel/random/boot_id" "$previous/boot-id"
                cp "$LOCK/pid" "$previous/install-pid"
            )
            # Install a temporary guard entry last. A later select restores
            # the verified files by rename, then invokes their original guard.
            # The normal boot path has no recovery hook after a finished update.
            entry=$BASE/guard/mx5dr-guard.new.$$
            { printf '#!/bin/sh\nset -eu\nbase=${0%%/guard/*}\nprevious=$base/backups/persist-evidence/%s/boot\n' "$number"
              cat <<'RECOVER'
# Keep the current guard's capability markers for menu callers: waa_on= waa_cancel=
if [ "$1" != select ]; then exec "$previous/new-guard" "$@"; fi
cmp -s "$previous/boot-id" "${MX5DR_GUARD_ROOT:-}/proc/sys/kernel/random/boot_id" && exit 2
cd "$previous/files"
for dir in bt tools waa waa/ap; do
    [ ! -L "$base/$dir" ] || exit 2
    [ -d "$base/$dir" ] || mkdir -m 700 "$base/$dir"
done
for file in * guard/* tools/* bt/* waa/* waa/ap/*; do
    [ -f "$file" ] || continue
    [ "$file" -ef "$base/$file" ] || mv -f "$file" "$base/$file"
done
rm -f "$base/pending"
lock=${base%/*}/.mx5dr-install-lock
if [ -d "$lock" ] && [ ! -L "$lock" ] && [ ! -L "$lock/pid" ] && cmp -s "$lock/pid" "$previous/install-pid"; then
    rm -f "$lock/pid"; rmdir "$lock"
fi
fsync "$base" "$base/guard" "$base/tools" "$base/bt" "$base/waa" "$base/waa/ap"
mv -f "$previous/old-guard" "$0"
fsync "$base/guard"
cd "$base"
rm -rf "$previous"
exec "$0" "$@"
RECOVER
            } > "$entry"
            chmod 0700 "$entry"
            sync
            mv -f "$entry" "$BASE/guard/mx5dr-guard"
        fi
        sync
        for entry in "$kept"/[0-9]*; do
            name=${entry##*/}
            case "$name" in *[!0-9]*) continue;; esac
            if [ -d "$entry" ] && [ ! -L "$entry" ] && [ "$name" -le $((number - 3)) ]; then rm -rf "$entry"; fi
        done
        echo "Kept the previous BETA state in backups/persist-evidence/$number (tripped: $previous_trip)."
        if [ "$previous_trip" != no ] && [ "$previous_trip" != unknown ]; then
            echo "BETA was tripped ($previous_trip). Run menu 3 export first if you have not; menu 1 now re-enables BETA."
        fi
    fi
fi
# Disarm the files being replaced. A verified wireless update has its
# previous boot files behind the temporary guard entry above.
rm -f "$BASE/guard/arm" "$BASE/guard/persist"
clear_capture_markers
# Menu 1 returns every owner switch to the v1.0 default: the stable features
# on (vimchan-off, g3-off and acc-cap-off cleared; the removed diagnostic
# marker diag cleared too), the phone Bluetooth channel OFF (bt-off written)
# and the garage heading carry ON (g3-garage-off cleared, below), whatever an
# earlier menu 7-12 set. tunnelmap-off (map-aided tunnel heading) and
# low-gyro-off (low-speed gyro in GPS outages) are cleared too.
for name in vimchan-off g3-off diag acc-cap-off tunnelmap-off low-gyro-off; do
    if [ -e "$BASE/$name" ] || [ -L "$BASE/$name" ]; then
        if [ -d "$BASE/$name" ] && [ ! -L "$BASE/$name" ]; then fail "Cannot clear $name: it is a directory"; fi
        rm -f "$BASE/$name" || fail "Cannot clear the $name marker"
        echo "Cleared $name (default restored from the next start)."
    fi
done
for name in $EXPERIMENTAL_MARKERS; do
    write_off_marker "$name" || fail "Cannot write the $name marker"
done
# Garage heading carry: default ON (validation/G3_GARAGE_DEFAULT_ON_2026-11-10.md).
# The marker an earlier installation or menu 12 wrote is cleared (the marker
# itself, also a symlink; nothing is written through it). A real directory of
# that name keeps the carry OFF and is left for menu 6, as before.
if [ -d "$BASE/g3-garage-off" ] && [ ! -L "$BASE/g3-garage-off" ]; then
    echo 'Garage heading stays OFF (g3-garage-off is a directory; menu 6 removes it).'
elif [ -e "$BASE/g3-garage-off" ] || [ -L "$BASE/g3-garage-off" ]; then
    rm -f "$BASE/g3-garage-off" || fail 'Cannot clear the g3-garage-off marker'
    echo 'Cleared g3-garage-off (garage heading on from the next start).'
fi
# The garage heading chain (validation/G3_GARAGE_EXIT_FIX_2026-10-17.md,
# fourth fix): an installation may follow days in which this package did not
# run, so a heading stored before it is never carried across it. Removing the
# previous-product-boot token makes the next boot refuse every older record.
# An upgrade over a standing chain keeps it (g3_chain_standing,
# validation/G3_INSTALL_KEEP_2026-11-25.md): this boot's own worker read it
# and saw the car stand, and it keeps observing until the restart (a move
# then rewrites the token as in any boot).
# A directory of that name is never read as a token (no carry either) and is
# left for menu 6. The worker-boot file stays (menu 4 removes it).
G3_TOKEN=removed
if [ "$MODE" = BETA ] && g3_chain_standing; then
    G3_TOKEN=kept
    echo 'Kept the garage heading chain (the car has not moved since the stored heading).'
else
    remove_entry "$BASE/logs/g3-last-start" || fail 'Cannot clear the garage heading chain token'
fi
# The automatic phone channel fallback records (collector logs/bt-fail,
# guard/bt-fail) are cleared as well; the channel itself stays OFF (bt-off).
for item in "$BASE/logs/bt-fail" "$BASE/guard/bt-fail"; do
    if [ -e "$item" ] || [ -L "$item" ]; then
        regular "$item"
        cp -pP "$item" "$BASE/backups/" 2>/dev/null || :
        rm -f "$item" || fail 'Cannot clear a Bluetooth fallback record'
        echo "Cleared ${item#"$BASE/"} (automatic phone channel fallback record)."
    fi
done
if [ "$POLICY" = persistent ]; then
    # A failure from here on must not leave an enablement behind.
    PERSIST_PENDING=1
    # Re-enabling is the owner's acknowledgement of a runtime self-disable
    # (kept above with the previous state).
    if [ -e "$BASE/logs/disable-next-start" ] || [ -L "$BASE/logs/disable-next-start" ]; then
        regular "$BASE/logs/disable-next-start"
        rm -f "$BASE/logs/disable-next-start" || fail 'Cannot clear the runtime disable marker'
        echo 'Cleared the runtime disable marker (disable-next-start) for re-enable.'
    fi
fi
sync
# Backup sets: date and PID name (the CMU clock restarts at 1970, so the name
# order is nominal) plus tx-seq, an increasing number that orders the sets.
# A name taken already (same second and PID after a restart) gets one digit.
tx_seq=$(($(backup_set_seq_max) + 1))
TX=$BASE/backups/$(date +%Y%m%dT%H%M%S)-$$
tx_try=0
while ! mkdir "$TX" 2>/dev/null; do
    tx_try=$((tx_try + 1))
    [ "$tx_try" -le 9 ] || fail 'Cannot create the backup set directory'
    TX=$BASE/backups/$(date +%Y%m%dT%H%M%S)-$$$tx_try
done
printf '%s\n' "$tx_seq" > "$TX/tx-seq"
prune_backup_sets
# Both persistent configs remain clean; the actual board-selected path is gated at boot.
TARGETS='sm.conf sm_WCP.conf'
for name in $TARGETS; do
    file=$ROOT/jci/sm/$name
    regular "$file"
    cp -p "$file" "$TX/$name.before"
    case "$name" in sm.conf) trial=normal.trial;; sm_WCP.conf) trial=wcp.trial;; esac
    trial_to "$TX/$name.before" "$BASE/guard/$trial.new.$$"
    hash "$TX/$name.before" > "$TX/$name.before.sha256"
    cp "$TX/$name.before.sha256" "$BASE/guard/${trial%.trial}.source.sha256.new.$$"
    chmod 0600 "$BASE/guard/${trial%.trial}.source.sha256.new.$$"
done
# The wireless candidate comes from the same normal template (never WCP).
if [ "$WAA" = 1 ] && ! stage_waa "$BASE/guard/normal.trial.new.$$"; then WAA=0; fi
file=$ROOT/usr/bin/autostart
regular "$file"
cp -p "$file" "$TX/autostart.before"
hash "$TX/autostart.before" > "$TX/autostart.before.sha256"
cp -p "$TX/autostart.before" "$file.mx5dr-new.$$"
awk -v action=add -f "$HERE/edit_autostart.awk" "$TX/autostart.before" > "$file.mx5dr-new.$$" || fail 'Unsupported autostart anchors'
sh -n "$file.mx5dr-new.$$" || fail 'Invalid staged autostart shell'
# Never truncate mapped objects. Guard/config are UID 0 owned; the separate
# collector's existing account owns logs (service when cmu itself is UID 0).
for name in libmx5dr.so libmx5dr-vimtap.so libmx5dr-ldstap.so mx5dr-guard mx5dr-collector; do
    dest=$BASE/$name
    [ "$name" != mx5dr-guard ] || dest=$BASE/guard/$name
    if [ "$name" = mx5dr-guard ] && [ -n "$previous" ]; then dest=$previous/new-guard; fi
    cp "$HERE/$name" "$dest.new.$$"
    chmod 0755 "$dest.new.$$"
    if [ -z "$ROOT" ]; then chown 0 "$dest.new.$$"; fi
    mv -f "$dest.new.$$" "$dest"
done
# Map-aided tunnel heading (validation/TUNNEL_MAP_STEER_2026-11-14.md): the
# BETA bundle carries tunnels-v1.bin next to the worker. It is verified before
# it is staged; without it the worker keeps the ordinary tunnel DR. The ODbL
# notice and the manifest travel with the derived database. Another mode
# removes stale copies.
if [ "$MODE" = BETA ]; then
    regular "$HERE/tunnels-v1.bin"
    regular "$HERE/tunnels-v1.bin.sha256"
    [ "$(wc -c < "$HERE/tunnels-v1.bin")" -ge 24 ] || fail 'Truncated tunnel map'
    [ "$(hash "$HERE/tunnels-v1.bin")" = "$(awk 'NR==1{print $1}' "$HERE/tunnels-v1.bin.sha256")" ] || fail 'Tunnel map checksum mismatch'
    for name in tunnels-v1.bin MAP_DATA_NOTICE.md tunnels-v1.manifest.json; do
        regular "$HERE/$name"
        cp "$HERE/$name" "$BASE/$name.new.$$"
        chmod 0644 "$BASE/$name.new.$$"
        if [ -z "$ROOT" ]; then chown 0 "$BASE/$name.new.$$"; fi
        mv -f "$BASE/$name.new.$$" "$BASE/$name"
    done
else
    for name in tunnels-v1.bin MAP_DATA_NOTICE.md tunnels-v1.manifest.json; do
        if [ -e "$BASE/$name" ] || [ -L "$BASE/$name" ]; then
            [ ! -d "$BASE/$name" ] || [ -L "$BASE/$name" ] || fail "Cannot remove a stale $name: it is a directory"
            rm -f "$BASE/$name" || fail "Cannot remove a stale $name"
        fi
    done
fi
set_config
[ ! -L "$BASE/tools" ] || fail 'Symlink tools directory'
mkdir -p "$BASE/tools"
chmod 0755 "$BASE/tools"
if [ -z "$ROOT" ]; then chown 0 "$BASE/tools"; fi
for name in common.sh edit_service.awk edit_autostart.awk edit_bds.awk bt.sha256 arm.sh rebaseline.sh uninstall.sh export_logs.sh start_collector.sh stop_collector.sh finish_capture.sh trial_status.sh trial_status.awk startup_diagnostics.sh firmware.sha256 mx5dr-sha256; do
    cp "$HERE/$name" "$BASE/tools/$name.new.$$"
    chmod 0644 "$BASE/tools/$name.new.$$"
    if [ -z "$ROOT" ]; then chown 0 "$BASE/tools/$name.new.$$"; fi
    mv -f "$BASE/tools/$name.new.$$" "$BASE/tools/$name"
done
# Publish local templates while disarmed, and exercise the real guard against
# the real filesystem/libc before changing the OEM startup script.
if [ "$BT" = 1 ]; then publish_bt_config; else remove_bt_config || fail 'Cannot remove the old Bluetooth configuration'; fi
mv -f "$BASE/guard/normal.trial.new.$$" "$BASE/guard/normal.trial"
mv -f "$BASE/guard/wcp.trial.new.$$" "$BASE/guard/wcp.trial"
mv -f "$BASE/guard/normal.source.sha256.new.$$" "$BASE/guard/normal.source.sha256"
mv -f "$BASE/guard/wcp.source.sha256.new.$$" "$BASE/guard/wcp.source.sha256"
# A base-only stick leaves the installed CMU TUNE selector in place. The old
# daemon has stopped; clear its next-boot request before the transaction sync.
waa_radio_dir=$persist/cmu-tune/radio
if [ -d "$waa_radio_dir" ] && [ ! -L "$persist/cmu-tune" ] && [ ! -L "$waa_radio_dir" ]; then
    rm -f "$waa_radio_dir/want.seed" "$waa_radio_dir/.want.new" "$waa_radio_dir/want" || fail 'Cannot clear the previous Wi-Fi firmware request'
fi
# Optional wireless AA: published with the templates it was built from, or
# removed with any earlier copy. menu 2 reads guard/waa-prepare.
if [ "$WAA" = 1 ] && ! publish_waa; then WAA=0; WAA_REASON=publish_failed; fi
if [ "$WAA" = 1 ] && ! provision_waa_state; then WAA=0; WAA_REASON=state_failed; fi
# The guard's own predicate decides whether the candidate is usable; menu 2
# never says prepared for a candidate the guard would refuse.
WAA_CHECK=ok
if [ "$WAA" = 1 ]; then
    waa_guard_exec
    if [ -z "$waa_guard" ] && [ -n "$ROOT" ]; then WAA_CHECK=unverified   # fixture without a host guard
    else
        waa_inputs=$( [ -n "$waa_guard" ] && MX5DR_GUARD_ROOT=$ROOT "$waa_guard" waa-check 2>/dev/null ) || :
        case "$waa_inputs" in
            waa_inputs=ok) ;;
            waa_inputs=*) WAA=0; WAA_REASON=guard_$(printf '%s' "${waa_inputs#waa_inputs=}" | tr -c 'a-z_' '_' | cut -c1-32);;
            *) WAA=0; WAA_REASON=guard_unavailable;;
        esac
    fi
fi
# The owned autostart block starts the detached wireless launcher only for a
# candidate the guard itself accepted; every other install keeps today's
# block byte for byte. The launcher line is one background job (no wait
# before SM) that does nothing unless this boot holds a positive receipt.
if [ "$WAA" = 1 ] && [ "$WAA_CHECK" = ok ]; then
    awk -v action=add -v wireless=1 -f "$HERE/edit_autostart.awk" "$TX/autostart.before" > "$ROOT/usr/bin/autostart.mx5dr-new.$$" ||
        fail 'Unsupported autostart anchors'
    sh -n "$ROOT/usr/bin/autostart.mx5dr-new.$$" || fail 'Invalid staged autostart shell'
fi
# The wireless tools when the bundle supplies them (stop and export also
# serve an earlier trial's private state after a base-only install).
if [ -d "$HERE/waa" ] && [ ! -L "$HERE/waa" ]; then
    for name in waa_arm.sh start_waa.sh stop_waa.sh waa_export.sh; do
        [ -f "$HERE/$name" ] && [ ! -L "$HERE/$name" ] || continue
        cp "$HERE/$name" "$BASE/tools/$name.new.$$"
        chmod 0644 "$BASE/tools/$name.new.$$"
        if [ -z "$ROOT" ]; then chown 0 "$BASE/tools/$name.new.$$"; fi
        mv -f "$BASE/tools/$name.new.$$" "$BASE/tools/$name"
    done
fi
if [ "$WAA" = 1 ]; then
    record_waa yes "$WAA_CHECK" || fail 'Cannot record the wireless AA preparation'
else
    # In a wireless boot only the candidate goes (round 8 S1, codex-a 3): the
    # running SM still names this boot's XML and shim, and its stop needs the
    # AP helpers and their manifest (REMOVE in this boot); they are replaced
    # or removed by a later menu 1 or menu 4/6 after the restart.
    if [ "$waa_ab" = 0 ]; then remove_waa 0; else remove_waa 1; fi || fail 'Cannot remove the old wireless AA files'
    if [ -e "$HERE/waa" ] || [ -L "$HERE/waa" ]; then
        record_waa no "$WAA_REASON" || fail 'Cannot record the wireless AA preparation'
        echo "Wireless AA (optional) not prepared: $WAA_REASON."
    else
        remove_entry "$BASE/guard/waa-prepare" || fail 'Cannot remove the old wireless AA record'
    fi
fi
if [ -z "$ROOT" ]; then
    "$BASE/guard/mx5dr-guard" check || fail 'Guard preflight failed; autostart not changed'
fi
printf '%s\n' "$POLICY install: baseline configs and autostart" > "$BASE/pending"
sync
for name in $TARGETS; do
    file=$ROOT/jci/sm/$name
    [ "$(hash "$file")" = "$(cat "$TX/$name.before.sha256")" ] || fail "Concurrent edit: $name"
done
file=$ROOT/usr/bin/autostart
[ "$(hash "$file")" = "$(cat "$TX/autostart.before.sha256")" ] || fail 'Concurrent autostart edit'
# A cut during a wireless update must still enter the old wireless boot block.
[ -n "$previous" ] || mv -f "$file.mx5dr-new.$$" "$file"
# Templates bind the current preserved touch settings; later changes decline a trial.
printf 'mode=%s\npolicy=%s\nbackup=%s\npayload_sha256=%s\ntap_sha256=%s\nlds_tap_sha256=%s\n' "$MODE" "$POLICY" "$TX" "$want" "$tap_want" "$lds_want" > "$BASE/installed.txt.new.$$"
# Installed release (docs/INTEROP_KO.md): other tools compare it with a USB
# bundle-version before offering an update. Absent for development bundles.
if [ -n "$VERSION" ]; then printf 'version=%s\n' "$VERSION" >> "$BASE/installed.txt.new.$$"; fi
# H12: the on-car decoder self-test ran above (WAA=1). Record how many attempts
# it took and what the first one answered; the marker format is unchanged.
if [ "$WAA" = 1 ] && [ -n "${WAA_SELFTEST_ATTEMPTS:-}" ]; then
    printf 'waa_selftest_attempts=%s\nwaa_selftest_first=%s\n' \
        "$WAA_SELFTEST_ATTEMPTS" "$WAA_SELFTEST_FIRST" >> "$BASE/installed.txt.new.$$"
fi
mv -f "$BASE/installed.txt.new.$$" "$BASE/installed.txt"
rm -f "$BASE/pending"
sync
if [ -z "$ROOT" ]; then
    if [ "$POLICY" = persistent ]; then
        "$BASE/guard/mx5dr-guard" enable || fail 'Enable command failed; inspect guard status before reboot'
    else
        [ "$MODE" = OFF ] || "$BASE/guard/mx5dr-guard" arm || fail 'Arm command failed; inspect guard status before reboot'
    fi
elif [ -n "${MX5DR_FIXTURE_TARGET_GUARD:-}" ]; then
    # Fixtures that name the host build of the target guard run its enable as
    # the car does (the guard this bundle just installed).
    if [ "$POLICY" = persistent ]; then
        MX5DR_GUARD_ROOT=$ROOT "$MX5DR_FIXTURE_TARGET_GUARD" enable || fail 'Enable command failed; inspect guard status before reboot'
    fi
else
    echo 'Fixture staged only; target guard not executed.'
fi
PERSIST_PENDING=0
if [ -n "$previous" ]; then
    sync
    mv -f "$previous/new-guard" "$BASE/guard/mx5dr-guard"
    sync
    mv -f "$ROOT/usr/bin/autostart.mx5dr-new.$$" "$ROOT/usr/bin/autostart"
    rm -rf "$previous"
fi
# Wireless AA comes with INSTALL (owner 2026-11-22): prepared and accepted by
# the guard, it is turned on here, after the enable, unless the owner turned it
# off (guard/waa-owner-off) or it is on already; the restart that follows is
# the first wireless start. A refusal leaves it off (the touch screen says
# why); an unclear answer may have turned it on, which is what INSTALL wants.
if [ "$WAA" = 1 ] && [ "$WAA_CHECK" = ok ]; then
    if [ -f "$BASE/guard/waa-on" ]; then echo 'Wireless AA (optional) prepared; it stays on (TURN OFF on the touch screen turns it off).'
    elif [ -e "$BASE/guard/waa-owner-off" ] || [ -L "$BASE/guard/waa-owner-off" ]; then
        echo 'Wireless AA (optional) prepared; it stays off (turned off on the touch screen; TURN ON turns it on).'
    else
        waa_target=$BASE/guard/mx5dr-guard
        if [ -n "$ROOT" ]; then waa_target=${MX5DR_FIXTURE_TARGET_GUARD:-}; fi
        if [ -z "$waa_target" ]; then echo 'Wireless AA (optional) prepared; fixture: not turned on (no target guard).'
        else
            waa_answer=$(MX5DR_GUARD_ROOT=$ROOT "$waa_target" waa-on 2>/dev/null) || :
            case "$waa_answer" in
                waa_on=ok) echo 'Wireless AA (optional) prepared and turned on: the next start is wireless.';;
                waa_on=*) echo "Wireless AA (optional) prepared but not turned on: $(printf '%s' "${waa_answer#waa_on=}" | tr -c 'a-z0-9_:' '_' | cut -c1-40)."
                          echo 'The touch screen (WIRELESS AA) says why.';;
                *) echo 'Wireless AA (optional) prepared; no clear answer from the guard about turning it on (the touch screen shows it).';;
            esac
        fi
    fi
fi
# The stream files follow guard/waa-on as this INSTALL leaves it; a WAA dropped to 0
# removed them above. On: the selection the self-test decided and that was verified before
# publishing stays (adv14b2 I1: no second reset; the keeping preparation writes only what is
# absent, and no derived file for stock). Off: no stream files, but keep-marker retains this
# build's passing self-test result for a later TURN ON (A08).
if [ "$WAA" = 1 ]; then
    if [ -f "$BASE/guard/waa-on" ] && [ ! -L "$BASE/guard/waa-on" ]; then
        waa_stream_prepare 0 ||
            echo 'Wireless AA: the stream settings could not be written; the next start may run the stock audio and video window.'
        if [ "$waa_s_xml_fallback" = yes ]; then
            echo 'Warning: Using stock settings for unsupported Android Auto XML.'
        fi
    else
        waa_stream_remove keep-marker || echo 'Warning: an old wireless stream setting could not be removed (wireless is off).'
    fi
fi
if [ "$MODE" != OFF ] && [ "$POLICY" = one-boot ]; then
    if ! record_arm_boot; then
        rm -f "$BASE/guard/arm" || fail 'Arming boot marker failed and arm could not be revoked'
        sync
        fail 'Arming boot marker failed; trial arm revoked. Autostart remains staged but disarmed; use menu 4 to remove it before retrying.'
    fi
fi
ARM_PENDING=0
if [ "$BT" = 1 ]; then
    echo 'Phone Bluetooth channel prepared, OFF (experimental; menu 11 turns it on).'
fi
# After every menu 1: the phone Bluetooth channel OFF (bt-off), the garage
# heading carry ON unless a directory marker keeps it off.
printf '%s\n' 'Experimental: 11 phone Bluetooth OFF.' \
    'To turn it on: menu 11, then 5.' \
    '실험 기능 휴대폰 블루투스는 꺼짐입니다.' \
    '켜려면 메뉴 11, 그다음 5.'
if [ -d "$BASE/g3-garage-off" ] && [ ! -L "$BASE/g3-garage-off" ]; then
    printf '%s\n' '12 garage heading OFF (marker is a dir).'
else
    printf '%s\n' '12 garage heading: ON (unverified).' \
        'To turn it off: menu 12, then 5.' \
        '지하 출구 방위 이월은 켜짐입니다.' \
        '끄려면 메뉴 12, 그다음 5.'
fi
if [ "$POLICY" = persistent ]; then
    echo "Installed $MODE persistent: the guard starts it on every CMU boot. Persistent service configs retain existing touch only. No processes restarted."
    echo 'Automatic fallback: after 2 CMU resets since the last confirmed boot, the guard starts stock only and keeps the logs. Menu 1 re-enables, menu 4 removes.'
fi
if [ "$WAA" = 1 ]; then install_waa="yes:$WAA_CHECK"; else install_waa="no:$WAA_REASON"; fi
install_end="install_end boot=$install_boot result=ok waa=$install_waa g3_token=$G3_TOKEN bt=$BT"
install_record "$(install_uptime)" "$install_end"
echo "$(install_uptime) $install_end"
# install-final-begin: the last owner-facing lines. install.sh is reached from
# three front ends (the unified touch flow, the numbered trial, the standalone
# AA DR touch installer), so it promises no restart, no returning first screen
# and no SAVE LOGS: the front end that started the install says what happens
# next. aa-dr/tests/packaging/test_persistent_beta.py runs this block.
if [ -z "$ROOT" ] && [ "$POLICY" = persistent ]; then
    echo 'Install steps finished. Stay parked with the engine running and this USB connected; the screen or menu that started this install says what happens next.'
    if [ "$WAA" = 1 ] && [ -f "$BASE/guard/waa-on" ]; then
        echo 'Wireless Android Auto is on: no AA dongle is needed, and a dongle used before stays unplugged.'
    fi
fi
# install-final-end
[ "$POLICY" = persistent ] || echo "Staged $MODE for one guarded boot. Persistent service configs retain existing touch only. No processes restarted."
if [ -z "$ROOT" ] && [ "$MODE" != OFF ] && [ "$POLICY" = one-boot ]; then
    echo 'Install steps finished. A vehicle ignition cycle alone does not prove a new CMU Linux boot.'
    echo 'Remain parked with the engine actually running and this USB connected. Choose trial menu 5 to request CMU reboot; do not press the engine start/stop button.'
    echo "The next guarded CMU startup requests automatic $MODE capture; no driving-time commands are needed."
    echo "After CMU restart reopen trial menu 2: check reboot_check=new_boot_observed, startup_state=guard_committed_after_new_boot, one_boot=consumed_this_boot, config_mode=$MODE, runtime_disable_next_start=absent, retained_bytes>0 and collector_poll_recent=observed."
    if [ "$MODE" = BETA ]; then
        echo 'BETA: SHADOW capture plus a dead-reckoned LOCATION only while the original reports no GPS fix. Menu 2 must also show ok BETA armed, ok HOOK and ok FENCE.'
    fi
    echo 'Then exit the menu and replace the USB with the AA dongle while parked, keeping the same engine/CMU boot.'
fi
