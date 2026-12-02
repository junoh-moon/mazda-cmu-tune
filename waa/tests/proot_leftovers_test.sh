#!/bin/sh
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
mkdir "$root/etc"
d=$root/host-rootfs
f=$root/etc/ld.so.preload

check_status() {
    actual=0
    sh "$here/proot_leftovers.sh" "$root" "$1" > "$root/cleanup.log" 2>&1 || actual=$?
    if [ "$actual" != "$2" ]; then
        cat "$root/cleanup.log" >&2
        echo "FAIL suite status $1: expected $2 after cleanup, got $actual" >&2
        exit 1
    fi
}

check_status 0 0
for status in 0 42; do
    mkdir -m 000 "$d"
    : > "$f"
    chmod 000 "$f"
    expected=$status
    [ "$expected" -ne 0 ] || expected=1
    check_status "$status" "$expected"
    grep -q 'host-rootfs' "$root/cleanup.log"
    grep -q 'etc/ld.so.preload' "$root/cleanup.log"
    [ ! -e "$d" ] && [ ! -e "$f" ] || exit 1
done

# Nonempty entries and links must survive even when their targets are mode zero.
mkdir "$d"
touch "$d/input"
printf 'real preload\n' > "$f"
chmod 000 "$f"
check_status 0 0
chmod 600 "$f"
[ -e "$d/input" ] && [ "$(cat "$f")" = 'real preload' ] || exit 1
rm "$d/input"
mv "$d" "$root/real-dir"
mv "$f" "$root/real-file"
: > "$root/real-file"
chmod 000 "$root/real-file" "$root/real-dir"
ln -s real-dir "$d"
ln -s ../real-file "$f"
check_status 0 0
chmod 700 "$root/real-dir"
[ -L "$d" ] && [ -L "$f" ] || exit 1
echo 'PASS PRoot cleanup reports leftovers, preserves suite status and retains real files'
