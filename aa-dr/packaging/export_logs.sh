#!/bin/sh
# Run after parking. Archive original files directly to USB; only bounded
# current-boot diagnostics are staged, also on USB. No daemon/guard changes.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
[ "$#" = 1 ] || fail 'Usage: sh export_logs.sh /mounted/destination/directory'
dest=$1
case "$dest" in /*) ;; *) fail 'Destination must be absolute';; esac
[ -d "$dest" ] && [ ! -L "$dest" ] || fail 'Destination is not a real directory'
dest=$(CDPATH= cd -P -- "$dest" && pwd -P) || fail 'Cannot resolve export destination'
# SAVE needs the launch form, including after a stock fallback. Translate
# NUL boundaries to | and any literal | or newline to ? before matching.
# Only the selected SM/BDS processes are inspected. No arguments go to USB.
service_argv() {
    sa_form=unknown
    if [ -r "$2" ]; then
        sa_args=$(head -c 4096 "$2" 2>/dev/null | tr '\000|\n' '|??')
        case "$1:$sa_args" in
            sm:'/jci/sm/sm|-f|/tmp/mx5dr-trial-'??????'/sm.conf|-e|/tmp/smevents.txt|') sa_form=trial;;
            sm:'/jci/sm/sm|-f|/jci/sm/sm.conf|'*|sm:'/jci/sm/sm|-f|/jci/sm/sm_WCP.conf|'*)
                case "${sa_args#*|-f|}" in
                    '/jci/sm/sm.conf|'|'/jci/sm/sm.conf|-e|/tmp/smevents.txt|') sa_form=stock;;
                    '/jci/sm/sm_WCP.conf|'|'/jci/sm/sm_WCP.conf|-e|/tmp/smevents.txt|') sa_form=wcp;;
                esac;;
            bds:'bds|'*|bds:'/jci/bds/bds|'*)
                case "${sa_args#*|}" in
                    '-interface|dbus|') sa_form=stock;;
                    '-interface|dbus|-wcp|') sa_form=wcp;;
                    "-interface|dbus|-configFilePath|$BT_XML|"|"-interface|dbus|-wcp|-configFilePath|$BT_XML|") sa_form=imu;;
                    "-interface|dbus|-configFilePath|$WAA_XML|") sa_form=wireless;;
                esac;;
        esac
    fi
    printf '%s=%s\n' "$1" "$sa_form"
}
persist_ok=0
if persist=$(validate_persist; printf '%s\n' "$persist"); then
    persist_ok=1
    BASE=$persist/mx5-aa-dr
    persist_path=$(CDPATH= cd -P -- "$persist" && pwd -P) || fail 'Cannot resolve persistent storage'
    case "$dest/" in "$persist_path/"*) fail 'Export destination must be outside persistent storage; use the mounted USB';; esac
fi
# A detached USB directory is on CMU tmpfs. Check the actual covering mount
# before creating either staging files or an archive there.
require_export_usb() {
    [ -z "$ROOT" ] || return 0
    awk -v p="$dest" '$2=="/" || p==$2 || index(p,$2"/")==1 {
        if(length($2)>=n){n=length($2);device=$1}}
        END{exit !(device ~ /^\/dev\/sd[a-z]+[0-9]+$/)}' /proc/mounts ||
        fail 'Export destination must be on the mounted USB'
}
require_export_usb
ALLOW_REMOUNT=1
[ -z "$ROOT" ] || ALLOW_REMOUNT=0
mount_rw "$dest"
# Hold the actual USB directory for every output open. If its mount pathname
# disappears later, relative writes stay on that filesystem or fail; they must
# never fall back to the newly exposed CMU directory at the old pathname.
cd -P -- "$dest" || fail 'Cannot enter the USB destination'
require_export_usb
[ "$(stat -c '%d:%i' .)" = "$(stat -c '%d:%i' "$dest")" ] || fail 'USB destination changed'
name=mx5dr-logs-$(date +%Y%m%dT%H%M%S)-$$.tar
[ ! -e "$name" ] || fail 'Export already exists'
export_helper=
if [ "$persist_ok" = 1 ] && { [ -e "$persist/waa" ] || [ -L "$persist/waa" ] ||
    [ -e "$BASE/waa" ] || [ -L "$BASE/waa" ] ||
    [ -e "$BASE/guard/waa-last" ] || [ -e "$BASE/guard/waa-startup" ]; }; then
    waa_recovery_helper waa_export.sh || fail 'Cannot verify the export helper. Use the matching wireless trial USB stick.'
    export_helper=$waa_helper
fi
stage=$(mktemp -d ./mx5dr-diagnostics-XXXXXX) || fail 'Cannot stage USB diagnostics'
stage_path=$dest/${stage#./}
report=$stage/collection.txt
printf 'export_schema=2\nscope=current_recovery_boot\nretained_scope=all_retained_boots\nsnapshot=sequential_nonatomic\nproc_cap_bytes=131072\nsource_files=read_only\n' > "$report"
printf 'installation_path=%s\ndiagnostics_path=%s\n' "$BASE" "$stage_path" >> "$report"
diagnostic_partial=0
wireless=
wireless_complete=yes
if [ -n "$export_helper" ]; then
    . "$export_helper"
    if [ "${MX5DR_FINISH_RC:-0}" != 0 ]; then
        wireless_complete=no
        echo 'capture_finish=incomplete' > "$stage/wireless-stop.txt"
    else
        waa_daemon_probe > "$stage/wireless-daemon.txt" 2>/dev/null || :
        waa_stop_capture --menu-locked > "$stage/wireless-stop.txt" || wireless_complete=no
    fi
    waa_stage || wireless_complete=no
    [ "$wireless_complete" = yes ] || diagnostic_partial=1
    printf 'wireless_complete=%s\n' "$wireless_complete" >> "$report"
fi
# The stock side's source and resume lines around our stop (common.sh
# stock_resume_rows; read only). After a wireless stop the stock log gets a
# second to write its session-end lines.
if [ -n "$export_helper" ] && [ -z "$ROOT" ]; then sleep 1; fi
stock_resume_rows > "$stage/stock-resume.txt" 2>/dev/null || :

# bounded_file KEY SOURCE [tail]: at most 128 KiB, the first bytes, or with
# "tail" the last ones (a log whose newest end matters); the report says which
# end a truncation cut.
bounded_file() {
    capture_key=$1; capture_source=$2; capture_end=${3:-head}
    capture_truncated=0
    mkdir -p "$stage/$(dirname -- "$capture_key")"
    if capture_stat=$(stat -c '%F uid=%u gid=%g mode=%a bytes=%s device=%d inode=%i' "$capture_source" 2>/dev/null); then
        printf '%s.metadata=%s\n' "$capture_key" "$capture_stat" >> "$report"
    fi
    if [ ! -e "$capture_source" ] && [ ! -L "$capture_source" ]; then
        printf '%s=missing\n' "$capture_key" >> "$report"
        return
    fi
    if [ ! -f "$capture_source" ]; then
        printf '%s=metadata_only_not_regular\n' "$capture_key" >> "$report"
        return
    fi
    if [ ! -r "$capture_source" ]; then
        printf '%s=unreadable\n' "$capture_key" >> "$report"
        diagnostic_partial=1
        return
    fi
    # Kernel-owned proc aliases are intentionally readable. Ordinary source
    # links are checked separately; never read FIFO/device nodes here.
    if "$capture_end" -c 131073 "$capture_source" > "$stage/$capture_key.part" 2>/dev/null; then
        capture_bytes=$(wc -c < "$stage/$capture_key.part")
        if [ "$capture_bytes" -gt 131072 ]; then
            "$capture_end" -c 131072 "$stage/$capture_key.part" > "$stage/$capture_key.txt"
            rm -f "$stage/$capture_key.part"
            if [ "$capture_end" = tail ]; then capture_cut=start; else capture_cut=end; fi
            printf '%s=truncated cut=%s kept_bytes=131072\n' "$capture_key" "$capture_cut" >> "$report"
            capture_truncated=1
            diagnostic_partial=1
        else
            mv "$stage/$capture_key.part" "$stage/$capture_key.txt"
            printf '%s=captured bytes=%s\n' "$capture_key" "$capture_bytes" >> "$report"
        fi
    else
        mv "$stage/$capture_key.part" "$stage/$capture_key.txt" 2>/dev/null || :
        printf '%s=read_failed\n' "$capture_key" >> "$report"
        diagnostic_partial=1
    fi
}

for source in proc/mounts proc/self/mountinfo proc/sys/kernel/random/boot_id \
              proc/uptime proc/version proc/cmdline proc/meminfo proc/partitions \
              proc/1/status; do
    bounded_file "$source" "$ROOT/$source"
done
if [ ! -L "$HERE/reboot-request.txt" ]; then
    bounded_file usb/reboot-request "$HERE/reboot-request.txt"
fi
if [ ! -L "$HERE/startup-result.txt" ]; then
    bounded_file usb/startup-result "$HERE/startup-result.txt"
fi
if [ "$persist_ok" = 1 ] && [ ! -L "$persist/testmode.conf" ]; then
    mkdir -p "$stage/persist"
    if [ -f "$persist/testmode.conf" ]; then
        head -c 131072 "$persist/testmode.conf" 2>/dev/null | awk '$0=="TDE_TRIG_TEST_MODE" {print; exit}' > "$stage/persist/testmode.conf.txt"
    elif [ ! -e "$persist/testmode.conf" ]; then
        printf 'persist/testmode.conf=missing\n' >> "$report"
    fi
fi
for source in tmp/smevents.txt tmp/redirlogs/stdout tmp/redirlogs/stderr; do
    if [ -L "$ROOT/$source" ]; then
        printf '%s=symlink_not_read\n' "$source" >> "$report"
    else bounded_file "$source" "$ROOT/$source"; fi
done

# Inspect only the relevant process metadata, without reading environments or
# invoking a service. Real proc files can have zero stat size and nonzero data.
process_count=0
for proc_dir in "$ROOT"/proc/[0-9]*; do
    [ -d "$proc_dir" ] && [ ! -L "$proc_dir" ] && [ -f "$proc_dir/comm" ] || continue
    process_name=$(head -c 64 "$proc_dir/comm") || continue
    case "$process_name" in
        init_cmu|autostart|sm|bds|mx5dr-collector|aap_service|L_jciAAPA|L_jciLDS|L_jciVBS) ;; # L_<svc> is the real launcher comm
        sm_svclauncher) # keep only the three services this package touches
            launcher_args=$(tr '\000' ' ' < "$proc_dir/cmdline" 2>/dev/null | head -c 512) || continue
            case "$launcher_args" in *" jciAAPA "*|*" jciLDS "*|*" jciVBS "*) ;; *) continue;; esac;;
        *) continue;;
    esac
    process_count=$((process_count + 1))
    if [ "$process_count" -gt 64 ]; then
        printf 'process_metadata=truncated count_limit=64\n' >> "$report"
        diagnostic_partial=1
        break
    fi
    case "$process_name" in
        sm|bds)
            mkdir -p "$stage/proc/${proc_dir##*/}"
            service_argv "$process_name" "$proc_dir/cmdline" > "$stage/proc/${proc_dir##*/}/cmdline.txt";;
    esac
    for detail in comm status maps limits; do
        bounded_file "proc/${proc_dir##*/}/$detail" "$proc_dir/$detail"
    done
done

oem_log_directory() {
    log_label=$1; log_directory=$2
    if [ ! -d "$log_directory" ] || [ -L "$log_directory" ]; then
        printf 'oem_logs.%s=unavailable\n' "$log_label" >> "$report"
        return
    fi
    log_count=0
    # process-log compresses into the final log_NNNN.tar.gz name and only
    # then advances count.bin: a segment at or above it may be half written.
    # Read count.bin before the listing; one finished meanwhile is missing.
    log_next=$(stock_next_segment "$log_directory/count.bin") || log_next=
    for log_file in "$log_directory"/*; do
        [ -e "$log_file" ] || [ -L "$log_file" ] || continue
        log_count=$((log_count + 1))
        if [ "$log_count" -gt 16 ]; then
            printf 'oem_logs.%s=truncated file_limit=16\n' "$log_label" >> "$report"
            diagnostic_partial=1
            break
        fi
        log_name=${log_file##*/}
        case "$log_name" in *[!A-Za-z0-9._-]*)
            printf 'oem_logs.%s=unsupported_filename\n' "$log_label" >> "$report"
            diagnostic_partial=1; continue;; esac
        if [ ! -f "$log_file" ] || [ -L "$log_file" ]; then
            printf 'oem_logs.%s.%s=not_regular\n' "$log_label" "$log_name" >> "$report"
            continue
        fi
        case "$log_name:$log_next" in log_[0-9]*.tar.gz:[0-9]*)
            log_index=${log_name#log_}; log_index=${log_index%.tar.gz}
            case "$log_index" in *[!0-9]*) ;; *)
                if [ "$log_index" -ge "$log_next" ]; then
                    printf 'oem_logs.%s.%s=open next=%s\n' "$log_label" "$log_name" "$log_next" >> "$report"
                    continue
                fi;;
            esac;;
        esac
        mkdir -p "$stage/oem-logs/$log_label"
        log_bytes=$(stat -c %s "$log_file" 2>/dev/null || echo unknown)
        case "$log_name:$log_bytes" in
            *.gz:unknown|*.tgz:unknown) log_bytes=999999999;;
        esac
        case "$log_name" in *.gz|*.tgz)
            # The tail of a gzip/tar.gz file cannot be decoded (2026-11-04
            # export: 15 such tails, 1.9 MB of unreadable bytes). Copy small
            # compressed logs whole; record only the size of larger ones.
            if [ "$log_bytes" -gt 131072 ]; then
                printf 'oem_logs.%s.%s=compressed_not_captured source_bytes=%s\n' \
                    "$log_label" "$log_name" "$log_bytes" >> "$report"
                continue
            fi;;
        esac
        # The live running-log segment (syslog-ng rotates it at 512 KiB, about
        # one minute) is the minute before SAVE LOGS: take all of it (adv1 C3).
        log_cap=131072
        [ "$log_label/$log_name" != running/log ] || log_cap=1048576
        if tail -c "$log_cap" "$log_file" > "$stage/oem-logs/$log_label/$log_name.txt" 2>/dev/null; then
            printf 'oem_logs.%s.%s=tail_captured cap_bytes=%s source_bytes=%s\n' \
                "$log_label" "$log_name" "$log_cap" "$(stat -c %s "$log_file" 2>/dev/null || echo unknown)" >> "$report"
        else
            printf 'oem_logs.%s.%s=read_failed\n' "$log_label" "$log_name" >> "$report"
            diagnostic_partial=1
        fi
    done
}
# The stock redirection endpoints above are FIFOs, not readable log files.
# Read bounded tails of the two actual OEM sinks; do not run log-save or make
# a second persistent archive. Their boot/session provenance is not inferred.
printf 'oem_log_scope=retained_unknown_boot\n' >> "$report"
oem_log_directory running "$ROOT/var/log/running_log"
[ -z "$wireless" ] || [ ! -d "$wireless" ] || waa_oem_coverage
# The wireless daemon's flash copies of the archived segments travel in the
# private wireless bundle (waa_export.sh), which also deletes them after the
# verified save.
[ "$persist_ok" != 1 ] || oem_log_directory errors "$persist/log/error_logs"

# SM writes its reset reports (meminfo, ps, top, kernel thread stacks, df, dmesg) to /data just
# before it stops the watchdog. They can survive the reboot and show what a hung service was
# waiting on. Keep stale reports as retained evidence, outside the current-boot verdict.
sm_reports_dir=$ROOT/data
[ -d "$sm_reports_dir" ] || sm_reports_dir=$ROOT/tmp/mnt/data
sm_now=$(date +%s) || sm_now=
# Round uptime up for a conservative lower bound with second-resolution mtime.
sm_uptime=$(LC_ALL=C awk 'NR==1 && $1 ~ /^[0-9]+[.][0-9]+$/ {printf "%.0f\n", int($1)+1}' "$ROOT/proc/uptime" 2>/dev/null) || sm_uptime=
sm_truncated=
for sm_report in thread_info.out ps_info.out top_info.out meminfo.out free_info.out df_info.out dmesg.out; do
    sm_path=$sm_reports_dir/$sm_report
    if [ -f "$sm_path" ] && [ ! -L "$sm_path" ]; then
        printf 'sm-reports/%s.mtime=%s\n' "$sm_report" "$(stat -c %y "$sm_path" 2>/dev/null || echo unknown)" >> "$report"
        # The CMU clock can restart near the Unix epoch, leaving older reports
        # dated ahead of today's wall clock as well as before this boot began.
        if [ -n "$sm_now" ] && [ -n "$sm_uptime" ] && sm_mtime=$(stat -c %Y "$sm_path" 2>/dev/null) &&
           { [ "$sm_mtime" -lt "$((sm_now - sm_uptime))" ] || [ "$sm_mtime" -gt "$sm_now" ]; }; then
            printf 'sm-reports/%s.boot_scope=stale\n' "$sm_report" >> "$report"
            (bounded_file "sm-reports/$sm_report" "$sm_path")
            continue
        fi
    fi
    sm_previous_partial=$diagnostic_partial
    bounded_file "sm-reports/$sm_report" "$sm_path"
    if [ "$capture_truncated" = 1 ]; then
        sm_truncated="$sm_truncated $sm_report"
        diagnostic_partial=$sm_previous_partial
    fi
done

sm_reports_retained() (
    # Use the already collected guard state and boot markers. The guard only
    # publishes an attempt for this boot with its pre-SM report fingerprint.
    sm_baseline=$(LC_ALL=C awk -F= '
        $0=="boot_id.status=valid" {boot_ok=1}
        $1=="boot_id.value" {boot=$2}
        $0=="guard.last_boot.status=valid" {last_ok=1}
        $1=="guard.last_boot.value" {last=$2}
        $0=="guard.persist_state.status=valid" {state_ok=1}
        $0=="guard.persist_state.line_1=mx5dr-persist-state-v2" {version_ok=1}
        $1=="guard.persist_state.line_8" && $2=="attempt_boot" && NF==3 {attempt=$3}
        $1=="guard.persist_state.line_9" && $2=="attempt_reports" && NF==3 {digest=$3}
        $0=="guard.persist_state.line_14=tripped=no" {active=1}
        $1=="guard.persist_state.line_15" {extended=1}
        END {
            if (!boot_ok || !last_ok || !state_ok || !version_ok || !active || extended ||
                boot=="" || boot!=last || boot!=attempt || length(digest)!=64 || digest !~ /^[0-9a-f]+$/) exit 1
            print digest
        }' "$stage/startup-diagnostics.txt") || exit 1
    # BusyBox stat drops mtime nanoseconds. The static helper reads the
    # precise metadata and checks the staged prefixes against the source.
    regular "$HERE/mx5dr-sha256"
    sm_tmp=$(mktemp -d /tmp/mx5dr-sm-report.XXXXXX) || exit 1
    trap 'rm -f "$sm_tmp/hash"; rmdir "$sm_tmp"' 0
    cp "$HERE/mx5dr-sha256" "$sm_tmp/hash" && chmod 0700 "$sm_tmp/hash" || exit 1
    set -- "$sm_tmp/hash" --sm-report-fingerprint "$sm_reports_dir" "$stage/sm-reports" "$@"
    [ -n "$ROOT" ] || set -- /usr/bin/timeout -t 5 -s KILL "$@"
    sm_current=$("$@") || exit 1
    [ "$sm_baseline" = "$sm_current" ]
)

# The user's third-party AA patch (oem-aa-mod) interposes the BLM's session functions and decides
# whether the AA hook can observe sessions. Record which files are installed (hash, size) and its
# small config, so the exact libpatch version can be compared with the published releases.
if [ "$persist_ok" = 1 ] && [ -d "$persist/oem-aa-mod" ] && [ ! -L "$persist/oem-aa-mod" ]; then
    for oem_mod in "$persist"/oem-aa-mod/*.so; do
        [ -f "$oem_mod" ] && [ ! -L "$oem_mod" ] || continue
        printf 'oem_aa_mod.%s=sha256:%s bytes=%s\n' "${oem_mod##*/}" \
            "$(hash "$oem_mod" 2>/dev/null | awk 'NR==1{print $1}')" "$(stat -c %s "$oem_mod" 2>/dev/null || echo unknown)" >> "$report"
    done
    patch_conf=$persist/oem-aa-mod/libpatch.conf
    if [ -f "$patch_conf" ] && [ ! -L "$patch_conf" ]; then
        mkdir -p "$stage/oem-aa-mod"
        head -c 131072 "$patch_conf" 2>/dev/null | awk -F= '{
            sub(/#.*/, ""); gsub(/[[:space:]]/, "")
            if (NF==2 && $1 ~ /^(touch|use_protocol_v1_6|block_headunit_media_play)$/ && $2 ~ /^(true|false)$/)
                print $1 " = " $2
        }' > "$stage/oem-aa-mod/libpatch.conf.txt"
    fi
else
    printf 'oem_aa_mod=absent_or_unavailable\n' >> "$report"
fi

bounded_command() {
    capture_key=$1; shift
    # No OEM program, guard or service is executed. Limit output even if a
    # kernel log has grown. A producer's exit is recorded independently.
    # The kernel log keeps its newest end (car log 2026-11-24: the stock USB
    # recovery loop filled the first 128 KiB of a 62 min drive).
    capture_end=head
    [ "$capture_key" != kernel-log ] || capture_end=tail
    (if "$@"; then capture_rc=0; else capture_rc=$?; fi
     printf '%s\n' "$capture_rc" > "$stage/$capture_key.exit") 2>/dev/null |
        "$capture_end" -c 131073 > "$stage/$capture_key.command"
    bounded_file "$capture_key" "$stage/$capture_key.command" "$capture_end"
    rm -f "$stage/$capture_key.command"
}
# The CMU BusyBox ps includes all command arguments, including link probes.
# Read stat instead. RSS is in pages; utime and stime are kernel ticks.
process_summary() {
    if [ "$#" -eq 1 ] && [ ! -r "$1" ]; then
        printf 'processes=unavailable\n' >> "$report"
        return
    fi
    bounded_command processes awk 'BEGIN {
        print "pid comm utime stime rss_pages"
        for (i=1;i<ARGC;i++) {
            path=ARGV[i]
            if ((getline line < path)>0) {
                name=line; sub(/^[0-9]+ \(/,"",name); sub(/\) [^)]*$/,"",name); gsub(/[[:space:]]/,"_",name)
                pid=line; sub(/ .*/,"",pid)
                sub(/.*\) /,"",line)
                if (split(line,f," ")>=22) print pid,name,f[12],f[13],f[22]
            }
            close(path)
        }
        exit
    }' "$@"
}
process_summary "$ROOT"/proc/[0-9]*/stat
if [ -z "$ROOT" ]; then
    bounded_command uname uname -a
    bounded_command kernel-log dmesg
    bounded_command usb-space df -Pk "$dest"
    [ "$persist_ok" != 1 ] || bounded_command persist-space df -Pk "$persist"
    # Read-only flash writeback context for the RAW stream record
    # (validation/TUNNEL_RAW_HOLD_2026-11-15.md): kernel dirty-page timers and
    # the eMMC I/O counters at export time.
    bounded_command vm-writeback grep -H . /proc/sys/vm/dirty_expire_centisecs /proc/sys/vm/dirty_writeback_centisecs \
        /proc/sys/vm/dirty_ratio /proc/sys/vm/dirty_background_ratio
    bounded_command diskstats grep mmcblk0 /proc/diskstats
else
    printf 'commands=fixture_not_executed\n' >> "$report"
fi
if sh "$HERE/startup_diagnostics.sh" > "$stage/startup-diagnostics.txt" 2>/dev/null; then
    diagnostics_rc=0
else diagnostics_rc=$?; diagnostic_partial=1; fi
printf 'startup_diagnostics_exit=%s\n' "$diagnostics_rc" >> "$report"
if [ -n "$sm_truncated" ]; then
    # The list contains only the literal report names from the loop above.
    if sm_reports_retained $sm_truncated 2>/dev/null; then
        printf 'sm_reports_baseline=matched\n' >> "$report"
        for sm_report in $sm_truncated; do
            printf 'sm-reports/%s.boot_scope=stale\n' "$sm_report" >> "$report"
        done
    else diagnostic_partial=1; fi
fi

# Stock tar supports one -C and no append. Root-relative source paths let it
# retain actual UID/GID/mode and link types without copying the installation
# to FAT or reading a symlink target. The USB output is outside every input.
set -- "${stage_path#/}"
# The product binaries are byte copies of this USB bundle (2026-11-04 export:
# 4.5 MB of 15 MB). When an installed binary matches its bundle checksum only
# the checksum is recorded; any other file, or a binary that differs, is
# archived as before. Directory entries are listed one level deep so a binary
# inside guard/ or tools/ can be left out; their own metadata is recorded.
bundle_copy() {
    # $1 installed path, $2 bundle name
    [ -f "$1" ] && [ ! -L "$1" ] && [ -f "$HERE/$2" ] && [ -f "$HERE/$2.sha256" ] || return 1
    bundle_want=$(awk 'NR==1{print $1}' "$HERE/$2.sha256") || return 1
    bundle_have=$(hash "$1") || return 1
    [ -n "$bundle_want" ] && [ "$bundle_have" = "$bundle_want" ] || return 1
    printf 'installation.%s=bundle_copy_not_archived sha256:%s bytes=%s\n' "${1#"$BASE"/}" \
        "$bundle_have" "$(stat -c %s "$1" 2>/dev/null || echo unknown)" >> "$report"
}
if [ "$persist_ok" = 1 ] && [ -d "$BASE" ] && [ ! -L "$BASE" ]; then
    printf 'installation=tree_except_bundle_copies\n' >> "$report"
    printf 'installation./=%s\n' "$(stat -c '%F uid=%u gid=%g mode=%a' "$BASE" 2>/dev/null || echo unknown)" >> "$report"
    for entry in "$BASE"/* "$BASE"/.[!.]* "$BASE"/..?*; do
        [ -e "$entry" ] || [ -L "$entry" ] || continue
        entry_name=${entry##*/}
        case "$entry_name" in
            waa|waa.new.*|credentials|hostapd.conf|dhcp.conf|leases) continue;;
            backups)
                # These are the only backup slots install/rebaseline write.
                [ -d "$entry" ] && [ ! -L "$entry" ] || continue
                for child in "$entry"/bt-fail "$entry"/*/tx-seq "$entry"/*/autostart.before* \
                    "$entry"/*/sm.conf.before* "$entry"/*/sm_WCP.conf.before* \
                    "$entry"/persist-evidence/*/*; do
                    [ -f "$child" ] && [ ! -L "$child" ] && [ ! -L "${child%/*}" ] &&
                        [ ! -L "$entry/persist-evidence" ] || continue
                    case "${child##*/}" in bt-fail|tx-seq|autostart.before|autostart.before.sha256|sm.conf.before|sm.conf.before.sha256|sm_WCP.conf.before|sm_WCP.conf.before.sha256|persist-state|last-decision|disable-next-start|normal.source.sha256|wcp.source.sha256|rebaseline.txt)
                        if [ -n "$wireless" ] && ! waa_public_file "$child"; then
                            printf 'backup_content_withheld=%s\n' "${child##*/}" >> "$report"; continue
                        fi
                        set -- "$@" "${child#/}";;
                    esac
                done
                continue;;
            guard|tools)
                if [ -d "$entry" ] && [ ! -L "$entry" ]; then
                    printf 'installation.%s/=%s\n' "$entry_name" \
                        "$(stat -c '%F uid=%u gid=%g mode=%a' "$entry" 2>/dev/null || echo unknown)" >> "$report"
                    for child in "$entry"/* "$entry"/.[!.]* "$entry"/..?*; do
                        [ -e "$child" ] || [ -L "$child" ] || continue
                        case "$entry_name/${child##*/}" in
                            guard/waa-*|guard/.waa-*|*/credentials|*/hostapd.conf|*/dhcp.conf|*/leases) continue;;
                            guard/mx5dr-guard|tools/mx5dr-sha256)
                                if bundle_copy "$child" "${child##*/}"; then continue; fi;;
                        esac
                        set -- "$@" "${child#/}"
                    done
                    continue
                fi;;
            libmx5dr.so|libmx5dr-vimtap.so|libmx5dr-ldstap.so|mx5dr-collector)
                if bundle_copy "$entry" "$entry_name"; then continue; fi;;
        esac
        set -- "$@" "${entry#/}"
    done
else
    printf 'installation=missing\n' >> "$report"
    diagnostic_partial=1
fi
# Save summary: the trace, RAW and collector stream files as this save
# archives them, with their sizes, so a missing or cut stream file shows
# without unpacking the archive. One listing of logs/, at most 64 files; the
# worker's own counts are in the trace (save_summary row). The closed traces
# that start_collector.sh compresses (trace.4.jsonl.gz and up) are listed
# too. The plain traces and the collector files come first: the compressed
# traces and the RAW files can be many, and the 64-file cut must take those.
if [ "$persist_ok" = 1 ] && [ -d "$BASE/logs" ] && [ ! -L "$BASE/logs" ]; then
    stream_files=0
    for stream_file in "$BASE"/logs/trace.*.jsonl \
                       "$BASE"/logs/collector.*.jsonl "$BASE"/logs/collector.*.jsonl.gz \
                       "$BASE"/logs/trace.*.jsonl.gz "$BASE"/logs/raw.*.jsonl.gz; do
        [ -f "$stream_file" ] && [ ! -L "$stream_file" ] || continue
        if [ "$stream_files" -ge 64 ]; then
            printf 'save_summary=truncated file_limit=64\n' >> "$report"
            break
        fi
        stream_files=$((stream_files + 1))
        printf 'save_summary.%s=bytes=%s\n' "${stream_file##*/}" \
            "$(stat -c %s "$stream_file" 2>/dev/null || echo unknown)" >> "$report"
    done
    printf 'save_summary.files=%s\n' "$stream_files" >> "$report"
else
    printf 'save_summary=logs_unavailable\n' >> "$report"
fi
for source in usr/bin/autostart jci/sm/sm.conf jci/sm/sm_WCP.conf jci/version.ini; do
    source_path=$ROOT/$source
    case "$source" in
        usr/*) parent_a=$ROOT/usr; parent_b=$ROOT/usr/bin;;
        jci/sm/*) parent_a=$ROOT/jci; parent_b=$ROOT/jci/sm;;
        *) parent_a=$ROOT/jci; parent_b=$ROOT/jci;;
    esac
    if [ -L "$parent_a" ] || [ -L "$parent_b" ]; then
        printf '%s=parent_symlink_not_followed\n' "$source" >> "$report"
        diagnostic_partial=1
    elif [ -e "$source_path" ] || [ -L "$source_path" ]; then
        set -- "$@" "${source_path#/}"
        printf '%s=captured\n' "$source" >> "$report"
    else
        printf '%s=missing\n' "$source" >> "$report"
        diagnostic_partial=1
    fi
done
for source_path in "$ROOT"/tmp/mx5dr-trial-??????; do
    if [ -d "$source_path" ] && [ ! -L "$source_path" ]; then
        set -- "$@" "${source_path#/}"
        printf 'active_trial=%s\n' "$source_path" >> "$report"
    fi
done
# One gzip stream over the whole tar (LOG_COMPRESSION_2026-11-04: about 10x
# fewer bytes to write to the USB). Without the helper the archive stays a
# plain .tar, as in earlier versions.
if prepare_gzip_helper; then
    name=$name.gz
    [ ! -e "$name" ] && [ ! -e "$name.partial" ] || fail 'Export already exists'
    printf 'archive_compression=gzip\n' >> "$report"
else
    printf 'archive_compression=none (zlib helper unavailable)\n' >> "$report"
fi
# Exclusions also apply inside historical or unexpected subdirectories.
exclude=$stage/exclude-names
printf '%s\n' credentials hostapd.conf dhcp.conf leases environ waa-arm '.waa-arm.*' > "$exclude"
printf 'diagnostic_partial=%s\n'  "$diagnostic_partial" >> "$report"
# The USB supplies optional snapshots after the verified recovery helper
# has staged the legacy inputs. Keep optional failures inside the subshell.
if [ -n "${MX5DR_WAA_SNAPSHOT:-}" ] && [ -n "$wireless" ] && [ "$wireless_complete" = yes ]; then
    ( verify_bundle_file waa_save_snapshots.sh &&
      . "$HERE/waa_save_snapshots.sh" && waa_stage_snapshots "$@" ) >/dev/null 2>&1 || :
fi
if [ -n "$GZ" ]; then
    # ash has no pipefail: tar's own status goes through a file.
    tar_status=${GZ_DIR:-$stage}/tar.rc
    # Only the status echo goes to the file; tar's archive goes down the pipe.
    { if tar -cf - -X "$exclude" -C / "$@"; then echo 0 > "$tar_status"; else echo $? > "$tar_status"; fi; } |
        "$GZ" --gzip > "$name.partial"
    gz_rc=$?
    tar_rc=$(cat "$tar_status" 2>/dev/null) || tar_rc=unknown
    rm -f "$tar_status"
    [ -n "$tar_rc" ] || tar_rc=unknown
    if [ "$tar_rc" = 0 ] && [ "$gz_rc" != 0 ]; then tar_rc=gzip_$gz_rc; fi
    remove_gzip_helper
elif tar -cf - -X "$exclude" -C / "$@" > "$name.partial"; then tar_rc=0; else tar_rc=$?; fi
if [ "$tar_rc" != 0 ]; then
    echo "archive_tar_exit=$tar_rc; partial archive and USB diagnostics retained: $stage_path"
    if digest=$(hash "$name.partial"); then
        printf '%s  %s.partial\n' "$digest" "$name" > "$name.partial.sha256"
    fi
    fail 'Archive is incomplete; retain .partial, its checksum and the USB diagnostic directory'
fi
sync
digest=$(hash "$name.partial") || fail 'Export checksum failed; archive retained'
if [ "$wireless_complete" != yes ]; then
    fail "Incomplete wireless capture; archive and diagnostics retained at $dest/$name.partial; nothing verified"
fi
if [ -n "$wireless" ]; then
    wireless_rows=$(waa_verify_staged "$name.partial" "$name") || fail 'Wireless archive readback failed; archive, originals and diagnostics retained'
fi
printf '%s  %s\n' "$digest" "$name" > "$name.sha256"
mv "$name.partial" "$name"
if [ -n "$wireless" ]; then
    sync && waa_record_export "$name" "$wireless_rows" || fail 'USB archive retained; wireless receipt incomplete'
    waa_release_oem
    echo 'wireless_export=verified'
fi
rm -rf "$stage"
sync
echo "$dest/$name"
echo "diagnostic_partial=$diagnostic_partial (missing/truncated inputs are listed inside collection.txt)"
echo 'Archive includes the installation (product binaries identical to this USB only by checksum), actual startup/SM files and bounded current-boot diagnostics. Keep it private.'
echo 'Live writer may have rotated during export; partial final JSONL records are possible. Originals retained by this export; menu 3 may then delete the exported journals (prune_logs.sh).'
