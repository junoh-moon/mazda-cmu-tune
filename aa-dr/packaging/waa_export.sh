# Sourced after common.sh. Keep the private sibling out of recursive tar.
waa_members='daemon.log daemon.log.1 state state.bad bt-fail disable-next-start volatile.snap volatile.snap.1 launch.log launch.log.1'
waa_private_dir() {
    [ -d "$1" ] && [ ! -L "$1" ] && [ "$(stat -c '%u:%a' "$1")" = "$(id -u):700" ]
}
waa_inventory() (
    for member in $waa_members; do
        file=$1/$member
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
    rows=$(waa_inventory "$state") || exit 1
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
waa_stage() {
    wireless=$stage/wireless
    mkdir "$wireless" || return 1
    source_state=$persist/waa
    if ! waa_private_dir "$source_state"; then
        file=$BASE/guard/waa-launch-refusal
        if [ ! -L "$BASE" ] && [ ! -L "$BASE/guard" ] && [ -f "$file" ] && [ ! -L "$file" ]; then
            head -c 256 "$file" > "$wireless/decision-launch-refusal.txt"
        fi
        return 1
    fi
    for member in prepare last consumed launch-refusal; do
        file=$BASE/guard/waa-$member
        [ -e "$file" ] || [ -L "$file" ] || continue
        [ ! -L "$BASE" ] && [ ! -L "$BASE/guard" ] && [ -f "$file" ] && [ ! -L "$file" ] &&
            waa_public_file "$file" && cp "$file" "$wireless/decision-$member.txt" || return 1
    done
    # USB holds the staged copy, the archive, and a temporary readback.
    # Four bounded tails, argv, guard diagnostics and tar overhead fit in
    # the additional 256 KiB per copy. Base capture has its own write checks.
    capture_bytes=262144
    for member in $waa_members; do
        file=$source_state/$member
        [ ! -e "$file" ] && [ ! -L "$file" ] && continue
        [ -f "$file" ] && [ ! -L "$file" ] || return 1
        size=$(stat -c %s "$file") || return 1
        capture_bytes=$((capture_bytes + size))
    done
    free=$(storage_free_kib "$dest") && [ "$free" -ge $(((3*capture_bytes+1023)/1024)) ] ||
        { echo 'wireless_usb_space=insufficient_or_unknown' >> "$report"; return 1; }
    for member in $waa_members; do
        file=$source_state/$member
        [ -e "$file" ] || [ -L "$file" ] || continue
        [ -f "$file" ] && [ ! -L "$file" ] && waa_public_file "$file" && cp "$file" "$wireless/$member" || return 1
    done
    cp "$ROOT/proc/sys/kernel/random/boot_id" "$wireless/boot-id" || return 1
    for proc in "$ROOT"/proc/[0-9]*; do
        [ -r "$proc/comm" ] && IFS= read -r comm < "$proc/comm" || continue
        case "$comm" in sm|bds) head -c 4096 "$proc/cmdline" > "$wireless/$comm-${proc##*/}.argv" || return 1;; esac
    done
    # No credential goes in argv, the environment, a USB staging file or a
    # diagnostic row. Drop raw log lines that contain network secrets.
    for member in shim-log shim-state hostapd.log dhcp.log; do
        case "$member" in
            shim-*) dir=$ROOT/tmp/waa; file=$dir/${member#shim-};;
            *) dir=$ROOT/var/run/waa-ap; file=$dir/$member;;
        esac
        [ ! -L "$dir" ] && [ -f "$file" ] && [ ! -L "$file" ] || continue
        creds=$source_state/credentials
        [ ! -e "$creds" ] || { [ -f "$creds" ] && [ ! -L "$creds" ]; } || return 1
        # Discard the first possibly partial line of a bounded tail.
        tail -c 32768 "$file" | awk -v creds="$creds" -v bytes="$(wc -c < "$file")" '
            BEGIN{getline ssid < creds; getline key < creds; close(creds)}
            NR==1 && bytes>32768{next}
            {line=tolower($0)}
            key!="" && index(line,tolower(key)){next}
            ssid!="" && index(line,tolower(ssid)){next}
            line !~ /passphrase|psk|credential|ssid=/{print}
        ' > "$wireless/$member" || return 1
    done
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
    captured=$(waa_inventory "$wireless") && current=$(waa_inventory "$source_state") &&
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
