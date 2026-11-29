# Sourced after common.sh. Keep the private sibling out of recursive tar.
waa_members='radio-arm want daemon.log daemon.log.1 state state.bad bt-fail disable-next-start volatile.snap volatile.snap.1 volatile.first volatile.first.1 daemon.died launch.log launch.log.1'
# H13: the durable decision state is exported with the logs. It lives in the
# installer directory $BASE/waa (stream.c, vwin.c, common.sh), not in the
# daemon's log directory, and is not part of the pruning receipt. None of
# these files holds a credential (all are fixed words, counts or hashes); each
# is screened by waa_public_file() like every other member.
waa_durable='stream-mode video-window aac-selftest aac-strike payload.sha256'
# Before the stop (adv2 E6): was the daemon running, and if not, its last
# own row and any guard record of its death in this boot. Our rows carry no
# credential; the daemon's row is still screened against the SSID and key.
waa_daemon_probe() (
    state=$persist/waa
    waa_private_dir "$state" || { echo 'daemon_running_at_save=unknown'; exit 0; }
    # Read-only: a state directory that cannot be written is not a held lock
    # (adv3 D6); a lock that cannot even be opened is indeterminate.
    if [ -f "$state/lock" ] && [ ! -L "$state/lock" ]; then
        if ! ( exec 7<"$state/lock" ) 2>/dev/null; then running=unknown
        elif ( exec 7<"$state/lock" && flock -n 7 ); then running=no; else running=yes; fi
    else
        running=no
    fi
    echo "daemon_running_at_save=$running"
    # A power cut is not a crash: the daemon's record names the boot it ran in.
    boot=$(cat "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null) || boot=
    log_boot=
    if [ -f "$state/state" ] && [ ! -L "$state/state" ]; then
        read -r log_boot rest < "$state/state" 2>/dev/null || log_boot=
    fi
    case "$log_boot" in *[!0-9a-f-]*) log_boot=invalid;; esac
    echo "log_boot=${log_boot:-none}"
    case "$boot" in *[!0-9a-f-]*) boot=;; esac
    echo "current_boot=${boot:-unknown}"
    [ "$running" != yes ] || exit 0
    creds=$state/credentials
    [ -f "$creds" ] && [ ! -L "$creds" ] || creds=/dev/null
    for log in daemon.log daemon.log.1; do
        file=$state/$log
        [ -f "$file" ] && [ ! -L "$file" ] && [ -s "$file" ] || continue
        tail -n 1 "$file" | awk -v creds="$creds" '
            BEGIN{getline ssid < creds; getline key < creds; close(creds)}
            {line=tolower($0)}
            key!="" && index(line,tolower(key)){next}
            ssid!="" && index(line,tolower(ssid)){next}
            {print "daemon_last_row=" substr($0, 1, 300)}'
        break
    done
    file=$state/daemon.died
    if [ -f "$file" ] && [ ! -L "$file" ] && [ -n "$boot" ]; then
        awk -v boot="boot=$boot" '$1=="daemon_gone" && $2==boot {print "daemon_died=" substr($0, 1, 200)}' "$file"
    fi
)
waa_private_dir() {
    [ -d "$1" ] && [ ! -L "$1" ] || return 1
    owner=$(id -u) || return 1
    case "$(stat -c '%u:%a' "$1")" in "$owner":700|"$owner":[1-7]700) return 0;; *) return 1;; esac
}
# vidmon.c publishes regular files by rename in the producer's private tmpfs.
# inputs has a 144 * 80 + 40 byte buffer; video writes under VIDMON_LINE (4096).
waa_snapshot_caps='inputs:11560 video:4095'
waa_snapshot_dir_ok() {
    case "${1##*/}" in mx5dr-waa-save.??????) ;; *) return 1;; esac
    [ "${1%/*}" = "$ROOT/tmp" ] && waa_private_dir "$1"
}
waa_snapshot_size() (
    [ -f "$1" ] && [ ! -L "$1" ] || exit 1
    size=$(stat -c %s "$1") && [ "$size" -le "$2" ] || exit 1
    printf '%s\n' "$size"
)
waa_snapshot_capture() (
    snapshot=$1
    source=$ROOT/tmp/waa-aac
    waa_snapshot_dir_ok "$snapshot" && waa_private_dir "$source" &&
        waa_private_dir "$persist/waa" || exit 0
    rm -f "$snapshot/boot-id" "$snapshot/.boot-id" "$snapshot/inputs" "$snapshot/video" \
          "$snapshot/.pin-inputs" "$snapshot/.pin-video" || exit 1
    boot=$(head -c 38 "$ROOT/proc/sys/kernel/random/boot_id") && valid_boot_id "$boot" || exit 0
    umask 077
    # Both directories are on CMU tmpfs. Pin each published inode before
    # reading either file: a producer rename cannot replace either link.
    for member in inputs video; do
        file=$source/$member
        [ -f "$file" ] && [ ! -L "$file" ] || continue
        ln "$file" "$snapshot/.pin-$member" || :
    done
    for entry in $waa_snapshot_caps; do
        member=${entry%:*}; cap=${entry#*:}
        file=$snapshot/.pin-$member
        [ -f "$file" ] && [ ! -L "$file" ] || continue
        head -c "$((cap + 1))" "$file" > "$snapshot/$member" &&
            waa_snapshot_size "$snapshot/$member" "$cap" >/dev/null && continue
        rm -f "$snapshot/$member" || exit 1
    done
    rm -f "$snapshot/.pin-inputs" "$snapshot/.pin-video" || exit 1
    # The marker makes the completed set visible to the exporter.
    printf '%s\n' "$boot" > "$snapshot/.boot-id" &&
        mv "$snapshot/.boot-id" "$snapshot/boot-id"
)
# Check the finished legacy staging tree and the same root-relative inputs
# tar will read. Staging is already paid for by df. Budget the archive,
# including tar padding and long names, and the actual wireless readback.
waa_snapshot_budget() (
    free=$(storage_free_kib .) || exit 1
    cluster=$(stat -f -c %S .) || exit 1
    case "$cluster" in ''|*[!0-9]*) exit 1;; esac
    [ "$cluster" -ge 512 ] || exit 1

    stats=$(
        cd / || exit 1
        # An empty argument makes stat fail if find stopped partway.
        { find "$@" -print0 || printf '\000'; } | xargs -0 stat -c '%s %n'
    ) || exit 1
    sizes=$(stat -c %s "$wireless"/*) || exit 1
    # Account for the verification path, checksum, report growth and new
    # directory entries in allocation units on the stick.
    fixed_clusters=6
    prefix=$stage_path
    while [ -n "$prefix" ]; do
        fixed_clusters=$((fixed_clusters + 3))
        prefix=${prefix%/*}
    done

    reserve_kib=$(printf '%s\n' "$stats" | LC_ALL=C awk \
        -v cluster="$cluster" -v fixed_clusters="$fixed_clusters" -v readback="$sizes" \
        -v gzip="$GZ" '
        function pad(n, unit) {return int((n + unit - 1) / unit) * unit}
        $1 !~ /^[0-9]+$/ {bad=1; next}
        {
            name=length($0) - length($1) - 1
            # Include the member header and an allowance for long links.
            archive += 1536 + pad($1, 512)
            if (name >= 99) archive += 512 + pad(name + 2, 512)
        }
        END {
            if (bad || !NR || readback=="") exit 1
            # End records, tar blocking, report growth and gzip expansion.
            archive += 16384
            if (gzip!="") archive += int(archive / 100) + 1024
            reserve=pad(archive, cluster) + fixed_clusters * cluster
            count=split(readback, sizes, "\n")
            for (i=1; i<=count; i++) {
                if (sizes[i] !~ /^[0-9]+$/) exit 1
                reserve += pad(sizes[i], cluster) + 2 * cluster
            }
            printf "%.0f\n", pad(reserve, 1024) / 1024
        }
    ') || exit 1
    # Stock ash arithmetic is signed 32-bit. Keep df's KiB throughout:
    # even 2 GiB free would overflow if converted to bytes here.
    [ "$free" -ge "$reserve_kib" ] || exit 1
    printf '%s %s\n' "$cluster" "$((free - reserve_kib))"
)
waa_stage_snapshots() (
    snapshot=${MX5DR_WAA_SNAPSHOT:-}
    waa_snapshot_dir_ok "$snapshot" || exit 0
    [ -f "$snapshot/boot-id" ] && [ ! -L "$snapshot/boot-id" ] || exit 0
    boot=$(head -c 38 "$ROOT/proc/sys/kernel/random/boot_id") && valid_boot_id "$boot" &&
        [ "$(head -c 38 "$snapshot/boot-id")" = "$boot" ] || exit 0
    budget=$(waa_snapshot_budget "$@") || exit 0
    cluster=${budget%% *}; space_left_kib=${budget#* }
    for entry in $waa_snapshot_caps; do
        member=${entry%:*}; cap=${entry#*:}
        file=$snapshot/$member
        if [ ! -e "$file" ] && [ ! -L "$file" ]; then
            result=missing
        elif ! size=$(waa_snapshot_size "$file" "$cap") || ! waa_public_file "$file"; then
            result=withheld
        else
            # Charge USB staging, tar (with header, name and padding) and
            # readback. The same allowance is shared by both members.
            copies=$(((size + cluster - 1) / cluster + 1))
            archive=$(((size + ${#stage_path} + 3072 + cluster - 1) / cluster))
            charge_kib=$((((2 * copies + archive) * cluster + 1023) / 1024))
            if [ "$space_left_kib" -lt "$charge_kib" ]; then
                result=no_space
            else
                result=copy_failed
                # A failed temporary write stays outside the archived tree.
                if tmp=$(mktemp ./mx5dr-waa-member.XXXXXX); then
                    if cp "$file" "$tmp" && cmp -s "$file" "$tmp" &&
                        mv "$tmp" "$wireless/$member"; then
                        result="captured bytes=$size"
                        space_left_kib=$((space_left_kib - charge_kib))
                    fi
                    rm -f "$tmp" || :
                fi
            fi
        fi
        printf 'wireless_snapshot.%s=%s\n' "$member" "$result" >> "$report" || :
    done
)
# The request lives outside the daemon directory. Its archive name is just
# "want"; do not follow either parent through a link to unrelated evidence.
waa_request_path() {
    [ ! -L "$persist/cmu-tune" ] && [ ! -L "$persist/cmu-tune/radio" ] || return 1
    printf '%s\n' "$persist/cmu-tune/radio/want"
}
waa_inventory() (
    for member in $waa_members decision-startup.txt; do
        file=$1/$member
        [ "$member" != decision-startup.txt ] || file=$2
        [ "$member" != want ] || file=$3
        [ -e "$file" ] || [ -L "$file" ] || continue
        [ -f "$file" ] && [ ! -L "$file" ] || exit 1
        digest=$(hash "$file") || exit 1
        printf '%s  %s\n' "$digest" "$member"
    done
)
# Match the persistent receipt against these USB bytes and today's private
# evidence. A subsequent write, even of equal length, requires another save.
waa_verified() (
    state=$persist/waa
    record=$state/export.verified
    waa_private_dir "$state" && [ -f "$record" ] && [ ! -L "$record" ] &&
        [ "$(stat -c '%u:%a' "$record")" = "$(id -u):600" ] || exit 1
    [ -f "$1" ] && [ ! -L "$1" ] && [ -f "$1.sha256" ] && [ ! -L "$1.sha256" ] || exit 1
    digest=$(hash "$1") && [ "$digest" = "$(awk 'NR==1{print $1}' "$1.sha256")" ] || exit 1
    want=$(waa_request_path) && rows=$(waa_inventory "$state" "$BASE/guard/waa-startup" "$want") || exit 1
    { printf 'mx5dr-wireless-export-v1\n%s\n%s\n' "${1##*/}" "$digest"
      [ -z "$rows" ] || printf '%s\n' "$rows"; } | cmp -s - "$record"
)
# Match on-device bytes without putting the private SSID or key into argv.
# A damaged state.bad or an old backup can itself be a copy of credentials.
waa_public_file() {
    credentials_file=$persist/waa/credentials
    [ -e "$credentials_file" ] || [ -L "$credentials_file" ] || return 0
    [ -f "$credentials_file" ] && [ ! -L "$credentials_file" ] || return 1
    if grep -F -i -q -f "$credentials_file" "$1"; then return 1; else [ "$?" = 1 ]; fi
}
waa_radio_file() {
    case "$1" in
        want)
            awk 'NR==1 && /^fw=(stock|psi|tim) gen=[0-9]+ seq=[0-9]+$/ {next}
                 NR>1 && NR<=5 && /^gen=[0-9]+ arm=n[1-4] why=[a-z-]+$/ && length($3)<=27 {next}
                 {bad=1} END {exit (bad || !NR)}' "$2";;
        radio-arm)
            # awk also reads an unterminated last row. A durable row ends in LF.
            tail -c 1 "$2" | grep -q '^$' || return 1
            awk 'NR>1 {
                     if (NR>5 || length($0)>382 || (NF<9 || NF>11) || $1!="radio_verdict" || $2 !~ /^arm=n[1-4]$/ ||
                         seen[$2]++ || $3 !~ /^result=(pass|loss|inconclusive|insufficient)$/ || $4 !~ /^next=(old|n[1-4]|-)$/ ||
                         $7 !~ /^ident=(chip|claim|ap)$/ || $NF !~ /^final=[01]$/ ||
                         ($3=="result=inconclusive" && $9 !~ /^why=(identity|minutes|tail|hfp)$/)) bad=1
                     if ($NF=="final=1") delete missing[$2]
                     k=9+($3=="result=inconclusive")
                     if ($k ~ /^legs=(-|[coCOxX]+)$/ && length($k)<=13) k++
                     if (k!=NF) bad=1
                     key=($8 ~ /^cz=/ ? "cz" : ($8 ~ /^cx=/ ? "cx" : "claim"))
                     num=key=="cz" ? "[0-9a-v]+" : (key=="cx" ? "[0-9a-f]+" : "[0-9]+")
                     stat=num "/" num "/" num "/" num "/" num
                     if ($5 !~ ("^old=" stat "$") || $6 !~ ("^chal=" stat "$") ||
                         $8 !~ ("^" key "=" stat "," stat "$")) bad=1
                     next
                 }
                 {for(i=1;i<=NF;i++) {
                     if ($i ~ /^peaks=/) {
                         n=split(substr($i,7), groups, ",")
                         if (groups[1] !~ /^[0-9]+\/[0-9]+$/) bad=1
                         for (j=2;j<=n;j++) {
                             if (groups[j] !~ /^[1-4]\/[0-9]+\/[0-9]+\/[0-9]+\/[0-9]+$/) bad=1
                             arm="arm=n" substr(groups[j],1,1)
                             if (arm in missing) bad=1
                             missing[arm]=1
                         }
                         continue
                     }
                     if ($i ~ /^(gen|pend|rd|ready|ub|na|gp|gr|np|fwbad|fwwait|bootclaim)=[0-9]+$/ ||
                         $i ~ /^boot=[0-9a-f-]+$/ || $i ~ /^(c|dec|next)=(n[1-4]|old|-)$/ ||
                         $i ~ /^(ask|side|last)=[ocx]$/ || $i ~ /^dropped=n[1-4](,n[1-4])*$/ ||
                         $i ~ /^(s|h|claim|before|chipmax|tail)=[0-9,\/]+$/ ||
                         ($i ~ /^legs=(-|[coCOxX]+)$/ && length($i)<=13) || $i ~ /^verdict=(pass|loss)$/ || $i=="score=1" || $i ~ /^hfp=[1-3]$/ || $i=="end") continue
                     bad=1
                 }} END {for (arm in missing) bad=1; exit (bad || !NR)}' "$2";;
    esac
}
waa_stage() {
    wireless=$stage/wireless
    mkdir "$wireless" || return 1
    source_state=$persist/waa
    private_ok=yes
    if ! waa_private_dir "$source_state"; then
        private_ok=no
        file=$BASE/guard/waa-launch-refusal
        if [ ! -L "$BASE" ] && [ ! -L "$BASE/guard" ] && [ -f "$file" ] && [ ! -L "$file" ]; then
            # An unsafe tree cannot supply a trusted credential filter.
            msg='wireless configuration selected but the daemon was not started: state_directory'
            if printf '%s\n' "$msg" | cmp -s - "$file"; then
                printf '%s\n' "$msg" > "$wireless/decision-launch-refusal.txt"
            fi
        fi
    fi
    # Stage the pre-exec record before inspecting the private inventory.
    # A directory at state.bad or volatile.snap is itself a startup fault.
    file=$BASE/guard/waa-startup
    if [ -e "$file" ] || [ -L "$file" ]; then
        [ ! -L "$BASE" ] && [ ! -L "$BASE/guard" ] && [ -f "$file" ] &&
            [ ! -L "$file" ] && [ "$(stat -c %s "$file")" -le 96 ] || return 1
        if [ "$private_ok" != yes ] || ! waa_public_file "$file"; then
            # Without a trusted credential comparison, emit only a constant
            # stage in the partial archive. No input bytes reach the USB.
            stage_name=$(awk '
                NR==1 && /^boot=[0-9a-f-]+ launching$/ {s="launching"; next}
                NR==2 && /^failed=storage_open errno=[0-9]+$/ {s="storage_open"; next}
                NR==2 && /^failed=snapshot_start errno=[0-9]+$/ {s="snapshot_start"; next}
                {exit 1}
                END {if (!s) exit 1; print s}' "$file") &&
                printf '%s\n' "$stage_name" > "$wireless/startup-stage.txt"
            return 1
        fi
        cp "$file" "$wireless/decision-startup.txt" || return 1
    fi
    [ "$private_ok" = yes ] || return 1
    for member in prepare last consumed launch-refusal; do
        file=$BASE/guard/waa-$member
        [ -e "$file" ] || [ -L "$file" ] || continue
        [ ! -L "$BASE" ] && [ ! -L "$BASE/guard" ] && [ -f "$file" ] && [ ! -L "$file" ] &&
            waa_public_file "$file" && cp "$file" "$wireless/decision-$member.txt" || return 1
    done
    # USB holds the staged copy, the archive, and a temporary readback.
    # Five bounded tails (the shim's log and its rotated log.1 at up to
    # 136 KiB each, the AP children's at 32 KiB), argv, guard diagnostics and
    # tar overhead fit in the additional 512 KiB per copy.
    request=$(waa_request_path) || return 1
    capture_bytes=524288
    for member in $waa_members; do
        file=$source_state/$member
        [ "$member" != want ] || file=$request
        [ ! -e "$file" ] && [ ! -L "$file" ] && continue
        [ -f "$file" ] && [ ! -L "$file" ] || return 1
        size=$(stat -c %s "$file") || return 1
        capture_bytes=$((capture_bytes + size))
    done
    for member in $waa_durable; do
        file=$BASE/waa/$member
        [ ! -e "$file" ] && [ ! -L "$file" ] && continue
        [ ! -L "$BASE" ] && [ ! -L "$BASE/waa" ] && [ -f "$file" ] && [ ! -L "$file" ] || return 1
        size=$(stat -c %s "$file") || return 1
        capture_bytes=$((capture_bytes + size))
    done
    # The stock log segments the daemon kept on flash (at most 32 MiB): every
    # one whole, raw like the ring (never screened or parsed; owner
    # 2026-11-20). Final names only: a copy in progress has a dot name.
    keep=$source_state/oem
    oem_files=0
    if [ -e "$keep" ] || [ -L "$keep" ]; then
        waa_private_dir "$keep" || { echo 'wireless_oem=unsafe_directory' >> "$report"; return 1; }
        for file in "$keep"/[0-9]*.tar.gz; do
            [ -e "$file" ] || [ -L "$file" ] || continue
            [ -f "$file" ] && [ ! -L "$file" ] || return 1
            size=$(stat -c %s "$file") || return 1
            capture_bytes=$((capture_bytes + size))
        done
    fi
    free=$(storage_free_kib "$dest") && [ "$free" -ge $(((3*capture_bytes+1023)/1024)) ] ||
        { echo 'wireless_usb_space=insufficient_or_unknown' >> "$report"; return 1; }
    for member in $waa_members; do
        file=$source_state/$member
        [ "$member" != want ] || file=$request
        [ -e "$file" ] || [ -L "$file" ] || continue
        [ -f "$file" ] && [ ! -L "$file" ] && waa_public_file "$file" &&
            waa_radio_file "$member" "$file" && cp "$file" "$wireless/$member" || return 1
    done
    if [ -f "$wireless/radio-arm" ] && [ -f "$wireless/volatile.snap" ] &&
        awk 'NR==2{done=($0=="event=exit" || $0=="event=stop-error")}
             NR==3{stale=($0=="radio_checkpoint=stale"); exit}
             END{exit !(done && stale)}' "$wireless/volatile.snap"; then
        echo 'wireless_radio_checkpoint=stale' >> "$report" || return 1
    fi
    for member in $waa_durable; do
        file=$BASE/waa/$member
        [ -e "$file" ] || [ -L "$file" ] || continue
        [ ! -L "$BASE" ] && [ ! -L "$BASE/waa" ] && [ -f "$file" ] && [ ! -L "$file" ] &&
            waa_public_file "$file" && cp "$file" "$wireless/$member" || return 1
    done
    oem_bytes=0
    for file in "$keep"/[0-9]*.tar.gz; do
        [ -f "$file" ] && [ ! -L "$file" ] || continue
        cp "$file" "$wireless/oem-${file##*/}" || return 1
        oem_files=$((oem_files + 1))
        oem_bytes=$((oem_bytes + $(stat -c %s "$wireless/oem-${file##*/}")))
    done
    echo "wireless_oem_kept=$oem_files bytes=$oem_bytes" >> "$report"
    cp "$ROOT/proc/sys/kernel/random/boot_id" "$wireless/boot-id" || return 1
    # By executable, never by comm ("[SM]MainThread", "BdsMainThread" on the
    # car); entries without a readable exe link (kernel threads) are skipped.
    for proc in "$ROOT"/proc/[0-9]*; do
        waa_exe=$(readlink "$proc/exe" 2>/dev/null) || continue
        case "$waa_exe" in /jci/sm/sm) waa_oem=sm;; /jci/bds/bds) waa_oem=bds;; *) continue;; esac
        head -c 4096 "$proc/cmdline" > "$wireless/$waa_oem-${proc##*/}.argv" || return 1
    done
    # No credential goes in argv, the environment, a USB staging file or a
    # diagnostic row. Drop raw log lines that contain network secrets.
    for member in shim-log.1 shim-log shim-state hostapd.log dhcp.log; do
        case "$member" in
            shim-*) dir=$ROOT/tmp/waa; file=$dir/${member#shim-};;
            *) dir=$ROOT/var/run/waa-ap; file=$dir/$member;;
        esac
        [ ! -L "$dir" ] && [ -f "$file" ] && [ ! -L "$file" ] || continue
        creds=$source_state/credentials
        [ ! -e "$creds" ] || { [ -f "$creds" ] && [ ! -L "$creds" ]; } || return 1
        # The shim rotates at 128 KiB: take each of its two files whole.
        cap=32768
        case "$member" in shim-log|shim-log.1) cap=139264;; esac
        # Discard the first possibly partial line of a bounded tail.
        tail -c "$cap" "$file" | awk -v creds="$creds" -v cap="$cap" -v bytes="$(wc -c < "$file")" '
            BEGIN{getline ssid < creds; getline key < creds; close(creds)}
            NR==1 && bytes>cap{next}
            {line=tolower($0)}
            key!="" && index(line,tolower(key)){next}
            ssid!="" && index(line,tolower(ssid)){next}
            line !~ /passphrase|psk|credential|ssid=/{
                # H14: mask the peer MAC (hostapd) and the leased IP (udhcpd)
                gsub(/[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]/, "xx:xx:xx:xx:xx:xx")
                gsub(/[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+/, "x.x.x.x")
                print
            }
        ' > "$wireless/$member" || return 1
    done
    return 0
}
waa_verify_staged() (
    archive=$1
    # Select only our newly written diagnostic directory. Compare every
    # member after reading it back through tar, then bind the private evidence
    # and the archive digest atomically. Staging and verification use USB.
    check_dir=$(mktemp -d ./mx5dr-verify-XXXXXX) || exit 1
    trap 'rm -rf "$check_dir"' 0
    prefix=${stage_path#/}/wireless
    case "$2" in *.gz) flags=-xzf;; *) flags=-xf;; esac
    tar "$flags" "$archive" -C "$check_dir" "$prefix" || exit 1
    for file in "$wireless"/*; do
        cmp -s "$file" "$check_dir/$prefix/${file##*/}" || exit 1
    done
    request=$(waa_request_path) && captured=$(waa_inventory "$wireless" "$wireless/decision-startup.txt" "$wireless/want") &&
        current=$(waa_inventory "$source_state" "$BASE/guard/waa-startup" "$request") &&
        [ "$captured" = "$current" ] || exit 1
    printf '%s' "$captured"
)
waa_record_export() (
    # Only a synced final archive and sidecar may release a sealed segment.
    tmp=$(mktemp "$source_state/.export.XXXXXX") || exit 1
    { printf 'mx5dr-wireless-export-v1\n%s\n%s\n' "$1" "$digest"
      [ -z "$2" ] || printf '%s\n' "$2"; } > "$tmp" &&
        chmod 0600 "$tmp" && mv -f "$tmp" "$source_state/export.verified" && sync
)
# After the verified, synced save only (owner 2026-11-21, as CMU TUNE does):
# delete from the CMU exactly the kept stock segments this archive holds, each
# still equal to its staged copy that the readback compared. A segment kept
# after the listing stays for the next save.
waa_release_oem() (
    count=0
    bytes=0
    for file in "$wireless"/oem-*; do
        [ -f "$file" ] || continue
        kept=$source_state/oem/${file##*/oem-}
        [ -f "$kept" ] && [ ! -L "$kept" ] && cmp -s "$file" "$kept" && rm -f "$kept" || continue
        count=$((count + 1))
        bytes=$((bytes + $(stat -c %s "$file")))
    done
    [ "$count" = 0 ] || sync
    echo "wireless_oem_released=$count bytes=$bytes"
)
