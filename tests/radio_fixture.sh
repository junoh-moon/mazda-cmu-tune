# Shared firmware tree and bind stand-ins for the selector and daemon fixtures.
# Source with sh. Pass the fixture root and stand-in bin directory respectively.
# The scripts use CMUTUNE_ROOT when invoked. They accept only the modeled commands.
radio_fixture_prepare() {
    # the two firmware images, their pins, the empty search folder INSTALL made (and its marker)
    for n in psi tim; do
        mkdir -p "$1/data_persist/cmu-tune/radio/fw-$n/ti-connectivity"
        echo "image-$n" > "$1/data_persist/cmu-tune/radio/fw-$n/ti-connectivity/wl128x-fw-4-sr.bin"
        rf_tree=$1/data_persist/cmu-tune/radio
        rf_pin=$(echo "image-$n" | md5sum | cut -c1-32)
        mkdir -p "$rf_tree/images/$rf_pin/ti-connectivity"
        ln "$rf_tree/fw-$n/ti-connectivity/wl128x-fw-4-sr.bin" "$rf_tree/images/$rf_pin/ti-connectivity/"

    done
    printf 'stock %s\ntim %s\npsi-enabled %s\n' "$(echo image-stock | md5sum | cut -c1-32)" \
        "$(echo image-tim | md5sum | cut -c1-32)" "$(echo image-psi | md5sum | cut -c1-32)" \
        > "$1/data_persist/cmu-tune/radio/fw.pins"
    # INSTALL puts this link in the stock helper's versioned base lookup.
    # The previous two updates locations retain their stock priority.
    mkdir -p "$1/var/run" "$1/lib/firmware"
    ln -s "$1/var/run/cmutune-radio-fw/active" "$1/lib/firmware/3.0.35"
    mkdir -p "$1/lib/firmware/updates"; : > "$1/data_persist/cmu-tune/radio/updates-ours"
    mkdir -p "$1/lib/firmware/ti-connectivity"
    echo image-stock > "$1/lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin"
}

radio_fixture_mount_tools() {
    mkdir -p "$1"
# the kernel's bind mount: "mount -o bind SRC DST" shows SRC's files at DST until umount (or the next boot)
# The stock driver's request_firmware name and search folder come from
# libexec/rules.d/50-firmware.rules and the stock helper trace (git show 98b3038b:PHASE1_KO.md, line 177).
# Model a bind with both a live file view and stat's shared device/inode.
cat > "$1/mount" <<'SH'
#!/bin/sh
[ "$#" = 4 ] && [ "$1 $2" = "-o bind" ] || exit 99
/usr/bin/flock -n "$CMUTUNE_ROOT/tmp/.mx5dr-mount.lock" true && echo mount-unlocked >> "$CMUTUNE_ROOT/lock-free"
echo "mount ${3##*/} ${4##*/}" >> "$CMUTUNE_ROOT/trace"
[ ! -f "$CMUTUNE_ROOT/fail-mount" ] || exit 1
fw=$CMUTUNE_ROOT/lib/firmware
name=ti-connectivity/wl128x-fw-4-sr.bin
if [ "$3" = "$fw/$name" ] && [ "$4" = "$fw/updates/$name" ]; then
    [ -f "$3" ] && [ -f "$4" ] || exit 1
    printf '%s\n' "$3" > "$CMUTUNE_ROOT/stock-bind-source"
    exit
fi
src=$3
[ ! -f "$CMUTUNE_ROOT/replace-mount" ] || src="$CMUTUNE_ROOT/foreign"
printf '%s\n' "$src" > "$CMUTUNE_ROOT/mount-source"
printf '/dev/x %s none rw,bind 0 0\n' "$4" > "$CMUTUNE_ROOT/proc/mounts"
for e in "$src"/*; do [ ! -e "$e" ] || /bin/ln -s "$e" "$4/"; done
echo "published ${src##*/}" >> "$CMUTUNE_ROOT/trace"
SH
cat > "$1/umount" <<'SH'
#!/bin/sh
[ "$#" = 2 ] && [ "$1" = -l ] || exit 99
shift
echo "umount ${1##*/}" >> "$CMUTUNE_ROOT/trace"
[ ! -f "$CMUTUNE_ROOT/fail-umount" ] || exit 1
[ -f "$CMUTUNE_ROOT/mount-source" ] || exit 1
/usr/bin/find "$1" -mindepth 1 -maxdepth 1 -exec /bin/rm -rf {} +
/bin/rm -f "$CMUTUNE_ROOT/mount-source" "$CMUTUNE_ROOT/proc/mounts" "$CMUTUNE_ROOT/stock-bind-source"
SH
# Preserve the actual filesystem-stat applet for the tmpfs space check.
if [ -x "$1/stat" ]; then mv "$1/stat" "$1/stat.fs"; else ln -s /usr/bin/stat "$1/stat.fs"; fi
cat > "$1/stat" <<'SH'
#!/bin/sh
if [ "$#" = 4 ] && [ "$1 $2 $3" = "-f -c %a %S" ]; then exec "$0.fs" "$@"; fi
[ "$#" = 3 ] && [ "$1 $2" = "-c %d:%i" ] || exit 99
path=$3
if [ "$path" = "$CMUTUNE_ROOT/lib/firmware/updates" ] && [ -s "$CMUTUNE_ROOT/mount-source" ]; then
    path=$(/bin/cat "$CMUTUNE_ROOT/mount-source")
fi
exec /usr/bin/stat "$1" "$2" "$path"
SH
    chmod +x "$1/mount" "$1/umount" "$1/stat"
}
