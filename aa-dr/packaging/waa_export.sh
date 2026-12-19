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
                NR==1 && /^boot=[0-9a-f-]+ refused$/ {s="refused"; next}
                NR==2 && s=="refused" && /^failed=launch_[a-z0-9_.-]+$/ {next}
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
        service_argv "$waa_oem" "$proc/cmdline" > "$wireless/$waa_oem-${proc##*/}.argv" || return 1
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
        bytes=$(wc -c < "$file") || return 1
        tail -c "$cap" "$file" | awk -v member="$member" -v creds="$creds" -v cap="$cap" -v bytes="$bytes" '
            BEGIN {
                getline ssid < creds; getline key < creds; close(creds)
                child=(member=="hostapd.log" || member=="dhcp.log")
                if (child) n=split("AP-ENABLED|AP-DISABLED|AP-STA-CONNECTED|AP-STA-DISCONNECTED|" \
                    "WPA: pairwise key handshake completed|authentication failed|Could not configure driver mode|" \
                    "Failed to initialize interface|Failed to set beacon parameters|interface state|Configuration file:|" \
                    "Sending OFFER|Sending ACK|Sending NAK|no free IP addresses|bind|failed|error|started", events, /[|]/)
            }
            NR==1 && bytes>cap{next}
            {line=tolower($0)}
            key!="" && index(line,tolower(key)){next}
            ssid!="" && index(line,tolower(ssid)){next}
            child {
                for (i=1; i<=n; i++) if (index(line, tolower(events[i]))) {print events[i]; next}
                unknown++; next
            }
            line !~ /passphrase|psk|credential|ssid=/{
                # H14: mask the peer MAC (hostapd) and the leased IP (udhcpd)
                gsub(/[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]?:[0-9a-fA-F][0-9a-fA-F]/, "xx:xx:xx:xx:xx:xx")
                gsub(/[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+/, "x.x.x.x")
                print
            }
            END {if (unknown) print "unclassified_lines=" unknown}
        ' > "$wireless/$member" || return 1
        case "$member" in
            hostapd.log|dhcp.log)
                [ -s "$wireless/$member" ] && continue
                rm "$wireless/$member" || return 1
                if [ "$bytes" -eq 0 ]; then child_status=silent; else child_status=filtered; fi
                printf 'wireless_child_log=%s status=%s\n' "$member" "$child_status" >> "$report" || return 1;;
        esac
    done
}
# Does this save hold each boot's stock log whole? Every segment number from
# log_0000 up to the boot's newest must be in it, kept (wireless/oem-*) or,
# for this boot, read from the ring (oem-logs/running, read above). Car boot
# 109 ran without a daemon: 0000-0010 were gone, yet the save read complete.
# On a refused launch the keeper can miss the last completed rotation.
# Only this boot's count.bin names that tail.
waa_oem_coverage() {
    waa_boot=$(cat "$ROOT/proc/sys/kernel/random/boot_id" 2>/dev/null) || waa_boot=
    case "$waa_boot" in ''|*[!0-9a-f-]*) waa_boot=unknown;; esac
    waa_last=
    if [ -f "$wireless/decision-startup.txt" ] &&
       IFS= read -r header < "$wireless/decision-startup.txt" && [ "$header" = "boot=$waa_boot refused" ]; then
        waa_last=$(stock_last_segment "$ROOT/var/log/running_log/count.bin") || waa_last=
    fi
    # A coverage check that dies prints nothing: that is not "nothing missing".
    waa_missing=$( { for file in "$wireless"/oem-[0-9]*.tar.gz "$stage"/oem-logs/running/log_[0-9]*.tar.gz.txt; do
            [ -f "$file" ] && echo "${file##*/}"
        done | awk -v boot="$waa_boot" -v last="$waa_last" '
            BEGIN { if (last != "") { seen[boot] = 1; top[boot] = last + 0 } }
            { b = boot; n = $0 }
            sub(/^oem-[0-9]+\./, "", n) { b = substr(n, 1, index(n, ".") - 1); sub(/^[^.]*\./, "", n) }
            sub(/^log_/, "", n) && sub(/\.tar\.gz(\.txt)?$/, "", n) && n ~ /^[0-9]+$/ {
                # BusyBox 1.19.2 awk reads "0011" as octal (9): drop the leading zeros first.
                sub(/^0+/, "", n); n += 0; have[b "," n] = 1
                if (!seen[b] || n > top[b]) top[b] = n
                seen[b] = 1
            }
            END {
                for (b in seen) {
                    out = ""
                    for (i = 0; i <= top[b]; i++) {
                        if (have[b "," i]) continue
                        j = i; while (j < top[b] && !have[b "," (j + 1)]) j++
                        # Not "out (...)": BusyBox 1.19.2 awk reads that as a call of a function "out".
                        out = (out == "" ? "" : out ",") sprintf("%04d", i) (j > i ? sprintf("-%04d", j) : "")
                        i = j
                    }
                    if (out != "") print "wireless_oem_missing." b "=" out
                }
            }' || echo 'wireless_oem_check=failed'; } | sort)
    if [ -n "$waa_missing" ]; then
        printf '%s\nwireless_oem_complete=no\n' "$waa_missing" >> "$report"
        diagnostic_partial=1
    else
        echo 'wireless_oem_complete=yes' >> "$report"
    fi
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
