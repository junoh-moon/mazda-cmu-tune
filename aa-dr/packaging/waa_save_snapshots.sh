# USB-side SAVE helpers, sourced by trial and export_logs.sh after waa_export.sh.
# vidmon.c publishes regular files by rename in the producer's private tmpfs.
# inputs has a 144 * 80 + 40 byte buffer; video writes under VIDMON_LINE (4096).
waa_snapshot_caps='inputs:11560 video:4095'
waa_snapshot_dir_ok() {
    case "${1##*/}" in mx5dr-waa-save.??????) ;; *) return 1;; esac
    [ "${1%/*}" = "$ROOT/tmp" ] && waa_private_dir "$1"
}
waa_snapshot_size() {
    [ -f "$1" ] && [ ! -L "$1" ] || return 1
    size=$(stat -c %s "$1") && [ "$size" -le "$2" ] || return 1
    printf '%s\n' "$size"
}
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
        if ! head -c "$((cap + 1))" "$file" > "$snapshot/$member" ||
            ! size=$(waa_snapshot_size "$snapshot/$member" "$cap"); then
            rm -f "$snapshot/$member" || exit 1
        fi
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
        prefix_len=${#prefix}
        prefix=${prefix%/*}
        [ "${#prefix}" -lt "$prefix_len" ] || exit 1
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
