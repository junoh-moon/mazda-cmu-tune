#!/bin/sh
# Item radio at boot, as the car runs it: the stock /jci/scripts/start_wifi.sh with the item's recipe
# (car/textedit.awk), the selector car/radio-pick and its admission record, under the CMU's own
# BusyBox 1.19.2 (PRoot + qemu-arm over the stock root, guest-only PATH, as tests/touch_wireless_stock.sh).
#   1. start_wifi.sh: selector absent, failing, lying, killed by its bound, module already loaded,
#      calibration boot, wireless off, candidate chosen, candidate insertion failing;
#   2. the first-check witness line of check-config.sh (the recipe's own line);
#   3. the record: duplicate runs, confirmation (same boot only), unconfirmed attempts never retire,
#      corruption, hash mismatches, the shared mount lock, INSTALL keeping debts, and a process cut at
#      every write boundary of the first attempt followed by later boots.
# Kernel and hardware endpoints are the only stand-ins: insmod (records, and "loads" by creating
# sys/module/<name>), ifconfig, and the absolute paths of the edited script mapped into the fixture
# root (each mapping must hit the expected number of places, so a changed stock script fails here).
# Usage: sh tests/radio_pick_test.sh <stock rootfs>   (after tools/build_package.py)
#   QEMU_ARM and MX5DR_PROOT name qemu-arm and proot (release.conf has both).
#   TEST_SHELL=sh: the host shell and tools instead.
#   --base-update <bundle>: run the standalone packaging fixture's update and first boot.
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
ROOTFS=$1
PKG=$REPO/out/cmutune
pass=0; failn=0
ok() { pass=$((pass+1)); echo "ok   $*"; }
bad() { failn=$((failn+1)); echo "FAIL $*"; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; [ -z "${3:-}" ] || eval "$3" 2>&1 | sed 's/^/  | /'; fi; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
F=$T/root; M=$T/mock
mkdir -p "$M"
if [ -z "${TEST_SHELL:-}" ]; then
    : "${QEMU_ARM:?set QEMU_ARM}" "${MX5DR_PROOT:?set MX5DR_PROOT}"
    cat > "$T/carsh" <<SH
#!/bin/sh
PROOT_NO_SECCOMP=1 exec "$MX5DR_PROOT" -q "$QEMU_ARM" -r "$ROOTFS" -b /tmp -b /dev -b /proc -w / \\
    /usr/bin/env PATH=$M:/bin:/usr/bin:/sbin:/usr/sbin /bin/sh "\$@"
SH
    chmod +x "$T/carsh"; SH_RUN=$T/carsh
    # The record and the module run many applets: there the plain qemu-user shell (BusyBox runs its applets
    # in its own process, as tests/car_fixture_test.sh's carsh does). Measured 2026-11-25: under PRoot +
    # qemu-arm, od, tr or md5sum fail now and then with EFAULT ("Bad address"), 2 of 8 module builds;
    # plain qemu-user 10 of 10. The upgrade case also runs the launcher inside the stock root.
    printf '#!/bin/sh\nexec "%s" -L "%s" "%s/bin/busybox" sh "$@"\n' "$QEMU_ARM" "$ROOTFS" "$ROOTFS" > "$T/carsh-direct"
    chmod +x "$T/carsh-direct"; SH_DIRECT=$T/carsh-direct
    # Under plain qemu-user the shell runs every applet it does not keep in its own process by PATH (the host's
    # md5sum, grep, fsync...): so each applet of the stock BusyBox stands on PATH as itself (qemu-user), the
    # kernel stand-ins below (insmod, ifconfig, mount and umount) replace theirs. (Inside PRoot, used for the
    # stock-root cases, the stock root's own /bin/fsync.)
    for a in $("$QEMU_ARM" -L "$ROOTFS" "$ROOTFS/bin/busybox" --list); do
        case "$a" in sh|ash|'['|'[['|test|echo|printf|true|false|kill|pwd|read) continue;; esac
        printf '#!/bin/sh\n[ ! -e /bin/busybox ] || [ ! -e /jci ] || exec /bin/busybox %s "$@"\nexec "%s" -L "%s" "%s/bin/busybox" %s "$@"\n' \
            "$a" "$QEMU_ARM" "$ROOTFS" "$ROOTFS" "$a" > "$M/$a"
        chmod +x "$M/$a"
    done
    "$SH_RUN" -c 'grep -x a /dev/null' 2>&1 | grep -q 'invalid option' || { echo 'FAIL the shell does not use the stock grep'; exit 1; }
    PATH=$M:$PATH "$SH_DIRECT" -c 'grep -x a /dev/null' 2>&1 | grep -q 'invalid option' || { echo 'FAIL the plain shell does not use the stock grep'; exit 1; }
    echo 'ok   stock BusyBox 1.19.2 applets in use (grep has no -x)'
    SH_RUN=$SH_DIRECT
else
    SH_RUN=$TEST_SHELL; SH_DIRECT=$TEST_SHELL
fi
cat > "$M/insmod" <<'SH'
#!/bin/sh
b=${1##*/}; n=${b%.ko}; [ "$n" != wl12xx-diag ] || n=wl12xx   # the copy is module wl12xx too
echo "insmod $b" >> "$CMUTUNE_ROOT/trace"
case "$b" in wl12xx.ko|wl12xx-diag.ko)
    if [ -f "$CMUTUNE_ROOT/cpu-stat.end" ]; then
        /bin/cp "$CMUTUNE_ROOT/cpu-stat.end" "$CMUTUNE_ROOT/proc/stat"
    fi;;
esac
if [ "$b" = wl12xx-diag.ko ] && [ -f "$CMUTUNE_ROOT/timed-pick" ]; then
    printf '101.51 0.00\n' > "$CMUTUNE_ROOT/proc/uptime"
fi
if [ "$b" = wl12xx-diag.ko ] && [ -f "$CMUTUNE_ROOT/fail-correction" ]; then
    d=$CMUTUNE_ROOT/data_persist/cmu-tune/radio
    /bin/mkdir "$d/prepared.new" "$d/initializing.new"
fi
sample_image() {
    fw=$CMUTUNE_ROOT/lib/firmware; name=ti-connectivity/wl128x-fw-4-sr.bin
    for dir in "$fw/updates/3.0.35" "$fw/updates" "$fw/3.0.35" "$fw"; do
        [ -f "$dir/$name" ] || continue
        image=$dir/$name
        if [ "$dir" = "$fw/updates" ] && [ -f "$CMUTUNE_ROOT/stock-bind-source" ]; then
            image=$(/bin/cat "$CMUTUNE_ROOT/stock-bind-source")
        fi
        /bin/cat "$image" > "$1"
        break
    done
}
if [ "$b" = wl12xx_sdio.ko ]; then
    /bin/cat "$CMUTUNE_ROOT/sys/module/wl12xx/initstate" > "$CMUTUNE_ROOT/sdio-state" 2>/dev/null
    /bin/cat "$CMUTUNE_ROOT/tmp/cmutune-radio" > "$CMUTUNE_ROOT/sdio-row" 2>/dev/null
    sample_image "$CMUTUNE_ROOT/sdio-image"
fi
if [ "$b" = wl12xx.ko ] && [ -e "$CMUTUNE_ROOT/name-taken" ]; then
    # load_module can reserve the name before sysfs publishes initstate.
    # The initializer may also fail before the stock caller observes EEXIST.
    if [ "$(/bin/cat "$CMUTUNE_ROOT/name-taken")" = released ]; then
        /bin/rm "$CMUTUNE_ROOT/name-taken"
        echo duplicate >> "$CMUTUNE_ROOT/trace"
        exit 1
    fi
    /bin/mkdir -p "$CMUTUNE_ROOT/sys/module/wl12xx"
    /bin/cat "$CMUTUNE_ROOT/name-taken" > "$CMUTUNE_ROOT/sys/module/wl12xx/initstate"
    echo duplicate >> "$CMUTUNE_ROOT/trace"
    exit 1
fi
if [ "$b" = wl12xx.ko ]; then
    [ ! -f "$CMUTUNE_ROOT/stock-finish-clock" ] || /bin/cat "$CMUTUNE_ROOT/stock-finish-clock" > "$CMUTUNE_ROOT/proc/uptime"
    /bin/date +%s%N > "$CMUTUNE_ROOT/stock-ns"
    sample_image "$CMUTUNE_ROOT/stock-image"
fi
if [ "$b" = wl12xx-diag.ko ]; then
    if [ -s "$CMUTUNE_ROOT/hash-pid" ] && kill -0 "$(/bin/cat "$CMUTUNE_ROOT/hash-pid")" 2>/dev/null; then
        /usr/bin/timeout 1 /bin/sh -c 'echo done > "$CMUTUNE_ROOT/firmware-release"' || exit 1
    fi
    /usr/bin/flock -n "$CMUTUNE_ROOT/tmp/.mx5dr-mount.lock" true && echo insert-unlocked >> "$CMUTUNE_ROOT/lock-free"
    if [ -d "$CMUTUNE_ROOT/at-insert" ]; then
        for row in state prepared initializing; do
            src=$CMUTUNE_ROOT/data_persist/cmu-tune/radio/$row
            [ ! -f "$src" ] || /bin/cp "$src" "$CMUTUNE_ROOT/at-insert/$row"
        done
    fi
fi
[ ! -f "$CMUTUNE_ROOT/fail-$b" ] || exit 1
if ! /bin/mkdir "$CMUTUNE_ROOT/sys/module/$n" 2>/dev/null; then
    echo "duplicate $b" >> "$CMUTUNE_ROOT/trace"
    exit 1
fi
echo live > "$CMUTUNE_ROOT/sys/module/$n/initstate"
[ "$n" != wl12xx ] || echo "$b" > "$CMUTUNE_ROOT/module-choice"
# Host tools in the stand-ins: $M holds the stock BusyBox applets.
SH
printf '#!/bin/sh\necho "ifconfig $*" >> "$CMUTUNE_ROOT/trace"\n' > "$M/ifconfig"
. "$REPO/tests/radio_fixture.sh"
radio_fixture_mount_tools "$M"
if [ -x "$M/fsync" ]; then mv "$M/fsync" "$M/fsync.stock"; fi
cat > "$M/fsync" <<'SH'
#!/bin/sh
if [ "$1" = . ] && [ -f ./initializing ] && [ -f "$CMUTUNE_ROOT/kill-handoff" ]; then
    selector=$(/bin/cat "$CMUTUNE_ROOT/selector-pid")
    /bin/kill -KILL "$selector" || exit 1
    echo "$PPID" > "$CMUTUNE_ROOT/handoff-pid"
    /bin/rm "$CMUTUNE_ROOT/kill-handoff"
    # The launcher reaps the selector and closes the timing pipe before
    # this fsync can return control to the handoff child.
    while kill -0 "$selector" 2>/dev/null; do /bin/sleep .05; done
fi
if [ -f "$CMUTUNE_ROOT/timed-pick" ]; then
    case "$1" in
        ./prepared.new) clock=101.18;;
        .)
            if [ -f ./initializing ]; then clock=101.34
            elif [ -f ./prepared ]; then clock=101.23
            else clock=101.66; fi;;
        *) clock=;;
    esac
    [ -z "$clock" ] || printf '%s 0.00\n' "$clock" > "$CMUTUNE_ROOT/proc/uptime"
fi
if [ -x "${0}.stock" ]; then exec "${0}.stock" "$@"; fi
exec /usr/bin/sync "$@"
SH
chmod +x "$M/fsync"
if [ -x "$M/md5sum" ]; then mv "$M/md5sum" "$M/md5sum.real"; else ln -s /usr/bin/md5sum "$M/md5sum.real"; fi
cat > "$M/md5sum" <<'SH'
#!/bin/sh
if [ -f "$CMUTUNE_ROOT/timed-pick" ]; then
    # The module reads overlap. Advance the shared fixture clock only after
    # the selector samples the stock completion, so each column has its own tick.
    await() {
        n=0
        while [ ! -f "$CMUTUNE_ROOT/$1" ] && [ "$n" -lt 100 ]; do /bin/sleep .05; n=$((n + 1)); done
        [ -f "$CMUTUNE_ROOT/$1" ] || echo "$2" >> "$CMUTUNE_ROOT/timed-order"
    }
    case "${1:-}" in
        */wl12xx.ko)
            await timed-copy-started 'the copy hash did not start beside the stock module hash'
            printf '101.03 0.00\n' > "$CMUTUNE_ROOT/proc/uptime";;
        */wl12xx-diag.ko)
            : > "$CMUTUNE_ROOT/timed-copy-started"
            await timed-stock-at 'stock hash completion was not timestamped'
            printf '101.08 0.00\n' > "$CMUTUNE_ROOT/proc/uptime";;
    esac
fi
case "${1:-}" in */wl128x-fw-4-sr.bin)
    if [ -p "$CMUTUNE_ROOT/firmware-release" ]; then
        echo "$$" > "$CMUTUNE_ROOT/hash-pid"
        IFS= read -r release < "$CMUTUNE_ROOT/firmware-release" || exit 1
    fi;;
esac
if [ -f "$CMUTUNE_ROOT/hold-firmware" ]; then
    case "${1:-}" in */wl128x-fw-4-sr.bin) exec /bin/sleep 19;; esac
fi
if [ -f "$CMUTUNE_ROOT/fail-hash" ] && [ "${1##*/}" = "$(/bin/cat "$CMUTUNE_ROOT/fail-hash")" ]; then
    "$0.real" "$@" && exit 1   # valid-looking digest on stdout, failed read
fi
# j_read hashes a pipe from head. j_write hashes the temporary regular file.
if [ "$#" = 0 ] && [ -f "$CMUTUNE_ROOT/fail-checksum" ]; then
    if [ -p /dev/stdin ]; then input=read; else input=write; fi
    if [ "$input" = "$(/bin/cat "$CMUTUNE_ROOT/fail-checksum")" ]; then
        "$0.real" && exit 1
    fi
fi
if [ -f "$CMUTUNE_ROOT/fail-stock-read" ] && [ "${1:-}" = "$CMUTUNE_ROOT/lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin" ]; then
    exit 1
fi
if [ -f "$CMUTUNE_ROOT/corrupt-mount" ] && [ "${1:-}" = "$CMUTUNE_ROOT/lib/firmware/updates/ti-connectivity/wl128x-fw-4-sr.bin" ]; then
    echo '00000000000000000000000000000000  corrupt'
    exit 0
fi
exec "${0}.real" "$@"
SH
chmod +x "$M/md5sum"
chmod +x "$M/insmod" "$M/ifconfig"

# the edited stock scripts, their absolute paths mapped into the fixture root
STOCKW=$ROOTFS/jci/scripts/start_wifi.sh; STOCKC=$ROOTFS/jci/scripts/check-config.sh
if [ "${2:-}" = --base-update ]; then
    # The packaging fixture supplies its running wireless boot and a base-only stick.
    # Install v1.6.8's radio files on the same flash the AA DR update will see.
    set -e
    F=${MX5DR_FIXTURE_ROOT:?}
    [ -f "$F/.mx5dr-fixture" ] && [ -f "$F/data_persist/mx5-aa-dr/guard/waa-on" ] || exit 1
    git -C "$REPO" archive -o "$T/v168.tar" v1.6.8 car patches tools/make_recipes.py profiles
    tar -xf "$T/v168.tar" -C "$T"
    PKG=$T/car
    python3 -I "$T/tools/make_recipes.py" "$PKG/recipes" > /dev/null
    module=lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko
    firmware=lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin
    mkdir -p "$F/${module%/*}" "$F/${firmware%/*}" "$F/jci/scripts" "$F/config-mfg" "$F/proc/sys/net/ipv6/conf/wlan0"
    cp "$ROOTFS/$module" "$F/$module"; cp "$ROOTFS/$firmware" "$F/$firmware"
    : > "$F/config-mfg/wl1271-nvs.bin"
    "${CROSS_COMPILE:-$REPO/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-}gcc" \
        -c "$T/patches/wl12xx_diag.s" -o "$T/diag.o"
    python3 -I "$T/patches/wl12xx_diag.py" "$F/$module" "$T/diag.o" "$PKG/recipes"
    CMUTUNE_ROOT=$F HERE=$PKG "$SH_DIRECT" -c '. "$HERE/lib.sh"; radio_on'
    rd=$F/data_persist/cmu-tune/radio
    [ -s "$rd/fw-tim/ti-connectivity/wl128x-fw-4-sr.bin" ]
    awk -v RECIPE="$PKG/recipes/startwifi.txt" -f "$PKG/textedit.awk" "$STOCKW" > "$F/jci/scripts/start_wifi.sh"
    # Boot 85's pending request. A completed base update keeps the owner's wireless setting.
    for name in want want.seed .want.new; do echo 'fw=tim gen=3 seq=0' > "$rd/$name"; done
    "$SH_DIRECT" "$3/install.sh" --mode=BETA > "$T/install.log" || { cat "$T/install.log"; exit 1; }
    grep 'waa_stop=' "$T/install.log" && grep 'install_end .*result=ok waa=no:' "$T/install.log" || exit 1
    [ -f "$F/data_persist/mx5-aa-dr/guard/waa-on" ]
    cp "$F/jci/scripts/start_wifi.sh" "$T/start_wifi.sh"
else
    awk -v RECIPE="$PKG/recipes/startwifi.txt" -f "$REPO/car/textedit.awk" "$STOCKW" > "$T/start_wifi.sh" || { echo 'FAIL start_wifi recipe'; exit 1; }
    awk -v RECIPE="$PKG/recipes/checkconfig.txt" -f "$REPO/car/textedit.awk" "$STOCKC" > "$T/check-config.sh" || { echo 'FAIL check-config recipe'; exit 1; }
    cmp -s "$T/start_wifi.sh" "$REPO/out/cmutune-oracle/start_wifi.sh" || bad 'start_wifi.sh recipe result is not the oracle'
fi
map() {   # file from to expected-count
    n=$(grep -cF -- "$2" "$1")
    [ "$n" = "$4" ] || { bad "map $2: $n lines, expected $4 (the stock script changed?)"; return; }
    sed "s#$2#$3#g" "$1" > "$1.m" && mv "$1.m" "$1"
}
map_launcher() {
    W=$1
    map "$W" /data_persist/cmu-tune/radio/pick "$F/data_persist/cmu-tune/radio/pick" 1
    map "$W" '< /proc/modules' "< $F/proc/modules" 1
    map "$W" /sys/module/wl12xx "$F/sys/module/wl12xx" 1
    map "$W" 'FW_RAM=/var/run/cmutune-radio-fw' "FW_RAM=$F/var/run/cmutune-radio-fw" 1
    map "$W" 'radio_lock=/tmp/.mx5dr-mount.lock' "radio_lock=$F/tmp/.mx5dr-mount.lock" 1
    map "$W" 'radio_report=/tmp/cmutune-radio' "radio_report=$F/tmp/cmutune-radio" 1
    if grep -q '^radio_boot_id=' "$W"; then
        map "$W" 'radio_boot_id=/proc/sys/kernel/random/boot_id' "radio_boot_id=$F/proc/sys/kernel/random/boot_id" 1
    fi
    map "$W" 'insmod /lib/modules/' "insmod $F/lib/modules/" 6   # five, and the stock comment's rfkill
    map "$W" /proc/sys/net/ipv6/conf/wlan0/disable_ipv6 "$F/proc/sys/net/ipv6/conf/wlan0/disable_ipv6" 1
    map "$W" /var/run/start_wifi_ready "$F/var/run/start_wifi_ready" 1
    map "$W" /data_persist/testmode.conf "$F/data_persist/testmode.conf" 1
    # Published launchers before the cpu1 field never read this file.
    if grep -qF '< /proc/stat' "$W"; then map "$W" '< /proc/stat' "< $F/proc/stat" 1; fi
    chmod +x "$W"
}
map_launcher "$T/start_wifi.sh"
ST=$F/data_persist/cmu-tune/radio/state
PICK=$F/data_persist/cmu-tune/radio/pick
PICK_SCRIPT=$PICK.script
fresh() {   # a car between boots: stock module, our copy, wireless on, calibrated, no record
    rm -rf "$F"; mkdir -p "$F/sys/module" "$F/tmp" "$F/var/run" "$F/proc/sys/kernel/random" \
        "$F/proc/sys/net/ipv6/conf/wlan0" "$F/config-mfg" "$F/data_persist/mx5-aa-dr/guard" \
        "$F/data_persist/cmu-tune/radio" "$F/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx"
    : > "$F/data_persist/mx5-aa-dr/guard/waa-on"; : > "$F/config-mfg/wl1271-nvs.bin"
    echo stock-module > "$F/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko"
    echo our-copy > "$F/data_persist/cmu-tune/radio/wl12xx-diag.ko"
    cp "$PKG/radio-pick" "$PICK_SCRIPT"
    printf '#!/bin/sh\nexec "%s" "%s" "$@"\n' "$SH_DIRECT" "$PICK_SCRIPT" > "$PICK"
    chmod 0755 "$PICK"
    radio_fixture_prepare "$F"
    boot 1
}
SMD5=$(echo stock-module | md5sum | cut -c1-32); CMD5=$(echo our-copy | md5sum | cut -c1-32)
arm() { CMUTUNE_ROOT=$F "$SH_DIRECT" "$PICK_SCRIPT" install "$SMD5" "$CMD5"; }
boot() {   # a new boot: new boot id, tmpfs, loaded modules and binds gone
    rm -f "$F/proc/mounts" "$F/mount-source" "$F/stock-image" "$F/lock-free" "$F/stock-bind-source"
    rm -rf "$F/sys/module" "$F/tmp" "$F/var/run" "$F/trace"; mkdir -p "$F/sys/module" "$F/tmp" "$F/var/run"
    [ ! -d "$F/lib/firmware/updates" ] || find "$F/lib/firmware/updates" -mindepth 1 -maxdepth 1 -exec rm -rf {} +
    printf '%08d-0000-4000-8000-%012d\n' "$1" "$1" > "$F/proc/sys/kernel/random/boot_id"
    : > "$F/trace"
}
wifi() { PATH=$M:$PATH CMUTUNE_ROOT=$F CMUTUNE_RADIO_CUT=${CUT:-} "$SH_RUN" "$W" > "$T/out" 2>&1; echo $? > "$T/rc"; }
pick() {
    CMUTUNE_ROOT=$F CMUTUNE_PATH=$M CMUTUNE_RADIO_CUT=${CUT:-} "$SH_DIRECT" "$PICK_SCRIPT" > "$T/out" 2>&1
}
# The synchronous entry returns before stock SDIO and interface setup. These
# record-only fixtures model a completed caller by providing its tail receipt.
completed_pick() {
    pick || return $?
    printf 'boot=%s\n' "$(rec boot)" > "${ST%/*}/start-ready"
}
trace() { awk '{n = $NF; sub(/^.*\//, "", n); print ($1 == "insmod" ? n : $0)}' "$F/trace" | tr '\n' ' '; }
said() { cat "$F/tmp/cmutune-radio" 2>/dev/null; }
rec() { sed -n "s/^$1=//p" "$ST"; }
STOCK_SEQ='compat.ko cfg80211.ko mac80211.ko wl12xx.ko wl12xx_sdio.ko ifconfig wlan0 up '
DIAG_SEQ='compat.ko cfg80211.ko mac80211.ko wl12xx-diag.ko wl12xx_sdio.ko ifconfig wlan0 up '
ready() { [ -f "$F/var/run/start_wifi_ready" ] && [ "$(cat "$T/rc")" = 0 ]; }
export CMUTUNE_PATH=$M   # the edited script runs the selector with the host environment

if [ "${2:-}" = --base-update ]; then
    boot 3
    CMUTUNE_ROOT=$F "$T/carsh" "$W" > "$T/out" 2>&1 || { cat "$T/out"; exit 1; }
    said
    check 'base-only AA DR update: v1.6.8 launcher delivers stock bytes at SDIO' \
        'cmp -s "$ROOTFS/$firmware" "$F/sdio-image" && [ "$(cat "$F/module-choice")" = wl12xx-diag.ko ] && [ -f "$F/var/run/start_wifi_ready" ]'
    check 'base-only AA DR update clears all three request files' \
        '[ ! -e "$rd/want" ] && [ ! -e "$rd/want.seed" ] && [ ! -e "$rd/.want.new" ]'
    exit "$failn"
fi

for sample in slow during-insert early-refusal failed split missing multiline-id partial-state no-worker; do
    fresh; arm
    pins=${ST%/*}/fw.pins
    expected='driver=diag reason=armed out=1 fw=unknown'
    driver=wl12xx-diag.ko; debt=1
    case "$sample" in
        slow) : > "$F/hold-firmware";;
        during-insert) mkfifo "$F/firmware-release"; expected='driver=diag reason=armed out=1 fw=stock';;
        early-refusal) rm "$F/data_persist/mx5-aa-dr/guard/waa-on"; : > "$F/hold-firmware"
            expected='driver=stock reason=wireless-off out=- fw=unknown'; driver=wl12xx.ko; debt=0;;
        failed) echo 'stock none' > "$pins"; echo wl128x-fw-4-sr.bin > "$F/fail-hash";;
        split) pin=$(awk '$1=="stock" {print $2}' "$pins")
            printf 'stock %.16s\nstock %s\n' "$pin" "$(printf %s "$pin" | cut -c17-)" > "$pins";;
        missing) rm "$pins"
            # radio_on removes fw.pins. Use the car image for the built-in pin.
            fw=lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin
            cp "$ROOTFS/$fw" "$F/$fw"; expected='driver=diag reason=armed out=1 fw=stock';;
        multiline-id) echo junk >> "$F/proc/sys/kernel/random/boot_id"
            expected='driver=stock reason=boot-id '; driver=wl12xx.ko; debt=0;;
        partial-state) printf junk >> "$ST"
            expected='driver=stock reason=state-unreadable '; driver=wl12xx.ko; debt=0;;
        no-worker) rm "$PICK"; expected='driver=stock reason=selector-unavailable out=- fw=unknown'
            driver=wl12xx.ko; debt=0;;
    esac
    wifi
    sequence=$DIAG_SEQ; [ "$driver" != wl12xx.ko ] || sequence=$STOCK_SEQ
    check "selector $sample at SDIO" \
        'ready && [ "$(trace)" = "$sequence" ] && [ "$(cat "$F/module-choice")" = "$driver" ] && [ "$(rec out)" = "$debt" ] && grep -Fq "$expected" "$F/sdio-row"' \
        'echo "driver=$(cat "$F/module-choice") out=$(rec out) row=$(said)"'
done

# A prepare call can use the installed native worker. Only its pure
# protocol check can fall back to the shell on this ignition.
native_dispatch() {
    fresh; arm || return 1
    native_dir=${ST%/*}
    cat > "$native_dir/pick-native" <<'NATIVE'
#!/bin/sh
printf '%s\n' "$*" >> "$CMUTUNE_ROOT/native-calls"
case "$1" in
    check-v1) [ ! -f "$CMUTUNE_ROOT/reject-check" ];;
    prepare) exit 93;;
    *) exit 94;;
esac
NATIVE
    chmod 0755 "$native_dir/pick-native"
    : > "$F/reject-check"; wifi
    check 'native preflight rejection admits through shell once' \
        '[ "$(cat "$F/native-calls")" = check-v1 ] && ready && [ "$(trace)" = "$DIAG_SEQ" ] && [ "$(rec out)" = 1 ]'
    boot 2; rm "$F/reject-check" "$F/native-calls" 2>/dev/null; wifi
    # The worker gets the owner and the launcher's entry second like the shell.
    check 'native prepare failure goes to launcher with no second admission' \
        'sed -n 1p "$F/native-calls" | grep -qx check-v1 && sed -n 2p "$F/native-calls" | grep -Eqx "prepare [0-9]+ [1-9][0-9]*" && [ "$(wc -l < "$F/native-calls")" = 2 ] && ready && [ "$(trace)" = "$STOCK_SEQ" ] && [ "$(rec out)" = 1 ] && said | grep -q "^radio_pick driver=stock reason=selector-unavailable out=- fw=unknown "' \
        'cat "$F/native-calls"; said'
    boot 3; chmod 0644 "$native_dir/pick-native"; wifi
    check 'nonexecutable native worker uses the shell' \
        'ready && [ "$(trace)" = "$DIAG_SEQ" ] && [ "$(rec out)" = 2 ]'
}
native_dispatch
if [ "${RADIO_NATIVE_DISPATCH_ONLY:-0}" = 1 ]; then echo "$pass passed, $failn failed"; exit "$failn"; fi

# INSTALL can replace the launcher and selector separately.
mkdir -p "$T/legacy/patches" "$T/legacy/car"
for tag in v1.6.9 v1.6.10; do
    for file in patches/radio_select.py patches/start_wifi_radio.sh car/radio-pick; do
        git -C "$REPO" show "$tag:$file" > "$T/legacy/$file" || exit 1
    done
    python3 -I "$T/legacy/patches/radio_select.py" "$STOCKW" "$T/legacy-start" "$STOCKC" "$T/legacy-config" || exit 1
    for legacy in selector launcher; do
        fresh; arm
        if [ "$legacy" = selector ]; then cp "$T/legacy/car/radio-pick" "$PICK_SCRIPT"
        else map_launcher "$T/legacy-start"
        fi
        wifi
        check "mixed update with $tag $legacy spends one verified attempt" \
            'ready && [ "$(trace)" = "$DIAG_SEQ" ] && [ "$(rec out)" = 1 ] && said | grep -q "^radio_pick driver=diag reason=armed out=1 fw=stock"' \
            'trace; said; cat "$T/out"'
        if [ "$legacy" = launcher ]; then
            check "$tag launcher retains its row without the timing split" '! said | grep -q " cs="'
        else
            check "$tag selector leaves worker-only intervals unknown" \
                'said | grep -Eq " cs=[0-9]+/-/-/-/[0-9]+ cpu1=-$"' 'said'
        fi
        mixed_start=$W
        fresh; arm
        if [ "$legacy" = selector ]; then cp "$T/legacy/car/radio-pick" "$PICK_SCRIPT"; fi
        # Stop at the actual SDIO line, after the worker has committed.
        sed '/^insmod .*wl12xx_sdio.ko$/i\
exit 72
' "$mixed_start" > "$T/mixed-cut"
        W=$T/mixed-cut; wifi; W=$mixed_start
        check "$tag $legacy cut reached the committed core before SDIO" \
            '[ "$(cat "$T/rc")" = 72 ] && [ "$(rec out)" = 1 ] && [ ! -e "$F/sdio-state" ]' 'trace; said'
        boot 2; wifi
        check "$tag $legacy selects plain stock on the recovery boot" \
            'ready && [ "$(trace)" = "$STOCK_SEQ" ] && [ "$(rec out)" = 1 ]' 'trace; said'
        boot 3; wifi
        check "$tag $legacy preserves the remaining attempt after the stock boot" \
            'ready && [ "$(trace)" = "$DIAG_SEQ" ] && [ "$(rec out)" = 2 ]' 'trace; said'
        W=$T/start_wifi.sh
    done
done

matrix() {
    fresh; arm || return 1
    printf '#!/bin/sh\nexec "%s" -L "%s" "%s/bin/busybox" "$@"\n' "$QEMU_ARM" "$ROOTFS" "$ROOTFS" > "$T/fault-bb"
    chmod +x "$T/fault-bb"
    python3 -I "$REPO/tests/radio_fault_matrix.py" "$F" "$SH_DIRECT" "$M" "$T/fault-bb" "$@"
}
if [ -n "${RADIO_HISTORY:-}" ]; then matrix --history "$RADIO_HISTORY"; exit $?; fi
if [ "${RADIO_MATRIX_ONLY:-0}" = 1 ]; then matrix; exit $?; fi

# Run both the launcher and selector under the stock BusyBox shell.
# After each ignition only the flash files survive, including a v1.6.8 request
# and valid pinned images. Observe the bytes the SDIO helper would open.
if [ -z "${TEST_SHELL:-}" ]; then
    fresh; arm
    # Keep fresh's wrapper: the raw selector's #!/bin/sh would run the host shell.
    check 'legacy tim: selector uses the stock shell wrapper' \
        'grep -Fq "exec \"$SH_DIRECT\" \"$PICK_SCRIPT\"" "$PICK"'
    echo 'fw=tim gen=3 seq=0' > "$F/data_persist/cmu-tune/radio/want"
    for ignition in 1 2 3; do
        boot "$ignition"
        # Plain qemu-user with the stock BusyBox shell (SH_RUN = SH_DIRECT), like every other
        # wifi call here. Under PRoot + qemu-arm, fsync/ls intermittently fail with EFAULT
        # ("Bad address") on this host (observed 2026-12-28: fsync rc=2, then /bin/ls: Bad
        # address), which made this three-boot loop fail in the unified run even though the
        # car-side fallback was correct.
        wifi
        # The proof is written by a background child on exit; on a real car the next ignition is later.
        proof_boot=$(rec boot)
        for _ in $(seq 1 50); do
            [ "$(cat "${ST%/*}/start-ready" 2>/dev/null)" = "boot=$proof_boot" ] && break
            sleep 0.1
        done
        check "stock BusyBox: legacy tim boot $ignition uses stock at SDIO" \
            'ready && [ "$(cat "$F/sdio-image")" = image-stock ] && [ "$(rec fw)" = stock ] && said | grep -q "fw=stock"' \
            'trace; said; cat "$T/out"'
        echo "boot=$(rec boot)" > "$F/data_persist/cmu-tune/radio/confirm"
    done
fi
if [ "${RADIO_PROOT_ONLY:-0}" = 1 ]; then echo "$pass passed, $failn failed"; exit "$failn"; fi

# /proc/uptime uses two decimals on the car (boot 78's diagnostics/proc/uptime.txt).
# Step completions advance that clock across a second boundary without sleeps.
sed "s@/proc/uptime@$F/proc/uptime@g" "$W" > "$T/timed-start"
W=$T/timed-start
timed_pick() {
    fresh; arm
    # Kernel order as recorded in boot 89's profiler cpu_stat rows. Guest
    # ticks are already in user/nice. CPU0 and the aggregate are unrelated.
    printf 'cpu  999 0 0 0 0 0 0 0 0 0\ncpu0 0 0 0 0 0 0 0 0 0 0\ncpu1 10 1 20 500 2 3 4 0 2 0\n' > "$F/proc/stat"
    printf 'cpu  999 0 0 0 0 0 0 0 0 0\ncpu0 0 0 0 0 0 0 0 0 0 0\ncpu1 12 4 24 585 9 8 10 7 4 3\n' > "$F/cpu-stat.end"
    printf '100.80 0.00\n' > "$F/proc/uptime"
    # Only advance the fixture clock at observable boundaries. The selector
    # still hashes, commits and replies. The launcher still probes and publishes.
    cat > "$T/clock-hooks" <<'SH'
mkfifo() { command mkfifo "$@" && echo '100.90 0' > "$CMUTUNE_ROOT/proc/uptime"; }
read() {
    command read "$@" || return $?
    [ "${radio_state:-}" != live ] || echo '101.99 0' > "$CMUTUNE_ROOT/proc/uptime"
}
SH
    { cat "$T/clock-hooks"; cat "$W"; } > "$T/split-start"
    mv "$PICK" "$PICK.real"
    cat > "$PICK" <<'SH'
#!/bin/sh
echo '100.96 0' > "$CMUTUNE_ROOT/proc/uptime"
"$0.real" "$@"; rc=$?
echo '101.77 0' > "$CMUTUNE_ROOT/proc/uptime"
exit "$rc"
SH
    chmod +x "$PICK"
    W=$T/split-start
    sed -i '/radio_clock; echo "stock-at /a\
        : > "$CMUTUNE_ROOT/timed-stock-at"
' "$PICK_SCRIPT"
    : > "$F/timed-pick"
    wifi
    # both module hashes count from their common start: 100.96 -> 101.03 and 100.96 -> 101.08
    check 'radio_pick times each module hash from their common start, each journal step and insmod in ms' \
        'ready && [ "$(trace)" = "$DIAG_SEQ" ] && [ ! -e "$F/timed-order" ] && [ "$(said)" = "radio_pick driver=diag reason=armed out=1 fw=stock ms=70/120/-/150/110/170/-/150 path_ms=1190 cs=10/6/0/11/22 cpu1=27/7/85" ]' \
        'trace; said; cat "$T/out" "$F/timed-order"'
}
timed_pick

# The helper processes of an admitted start, as the selector starts them. On the car every process start
# and every flash read on this path waits behind the services the Service Manager starts at the same
# moment (the same two-process journal step took 20 to 120 ms over boots 80-89), and whatever runs after
# the copy's insertion delays SDIO directly (kernel stamps of those boots: 0.29 to 0.77 s against 0.02 s).
mkdir "$T/count"
for a in awk cat cut flock fsync head insmod md5sum mkdir mv rm; do
    if [ -x "$M/$a" ]; then next=$M/$a; else next=$(command -v "$a"); fi
    printf '#!/bin/sh\nlast=-; for last do :; done\necho "%s ${last##*/}" >> "$CMUTUNE_ROOT/applets"\nexec "%s" "$@"\n' "$a" "$next" > "$T/count/$a"
    chmod +x "$T/count/$a"
done
fresh; arm
CMUTUNE_ROOT=$F CMUTUNE_PATH=$T/count:$M "$SH_DIRECT" "$PICK_SCRIPT" > "$T/out" 2>&1
sed -E 's/^rm (enter|hash)\.[0-9]+$/rm \1.PID/' "$F/applets" > "$T/applets"
sed '/^insmod /,$d' "$T/applets" | sort | tr '\n' ',' > "$T/applets-before"
sed '1,/^insmod /d' "$T/applets" | tr '\n' ',' > "$T/applets-after"
check 'admitted start: one process per hash, lock, record read and journal step before the insertion' \
    'grep -q "driver=diag reason=armed out=1 fw=stock" "$T/out" && [ "$(cat "$T/applets-before")" = "flock 9,fsync .,fsync .,fsync prepared.new,head state,md5sum -,md5sum -,md5sum wl128x-fw-4-sr.bin,md5sum wl12xx-diag.ko,md5sum wl12xx.ko,mkdir cmutune-radio-fw,mv initializing,mv prepared,rm hash.PID," ]' \
    'cat "$T/out" "$T/applets"'
check 'admitted start: after the insertion only the commit (no hash, no pin lookup) before the row' \
    '[ "$(cat "$T/applets-after")" = "mv state,fsync .,rm enter.PID," ]' 'cat "$T/applets"'
for left in file link; do
    fresh; arm
    case "$left" in
        file) echo stale > "$F/old-inode"; ln "$F/old-inode" "${ST%/*}/prepared.new";;
        link) ln -s "$F/elsewhere" "${ST%/*}/prepared.new";;
    esac
    pick
    check "a stale prepared.new ($left) is cleared before the record is written, never written through" \
        'grep -q "driver=diag reason=armed out=1" "$T/out" && [ ! -e "$F/elsewhere" ] && { [ "$left" != file ] || [ "$(cat "$F/old-inode")" = stale ]; } && [ ! -e "${ST%/*}/prepared.new" ] && [ ! -L "${ST%/*}/prepared.new" ] && [ "$(rec out)" = 1 ]' \
        'cat "$T/out"; ls -la "${ST%/*}"'
done
W=$T/timed-start
for end in 1200.00 99.99; do
    fresh; arm; rm "$F/data_persist/mx5-aa-dr/guard/waa-on"
    echo '100.00 0' > "$F/proc/uptime"
    echo "$end 0" > "$F/stock-finish-clock"
    if [ "$end" = 1200.00 ]; then
        # iowait can decrease. Missing and regressed samples both yield unknown.
        printf 'cpu 0\ncpu0 0\ncpu1 2 0 0 3 7 0 0 0 0 0\n' > "$F/proc/stat"
        printf 'cpu 0\ncpu0 0\ncpu1 3 0 0 4 6 0 0 0 0 0\n' > "$F/cpu-stat.end"
    fi
    wifi
    case "$end" in 1200.00) ms=999999; post=max;; *) ms=-; post=-;; esac
    check "stock decision at $end reports path_ms=$ms at SDIO" \
        'ready && [ "$(cat "$F/sdio-row")" = "radio_pick driver=stock reason=wireless-off out=- fw=unknown path_ms=$ms cs=0/-/-/0/$post cpu1=-" ]' 'trace; said'
done
W=$T/start_wifi.sh

# v153f saw stock ash report the worker alive on the first kill -0 after FIFO
# EOF. Synchronize worker exit to the first probe. Force that one extra live
# observation in the race case and record the launcher's actual sleep calls.
cat > "$T/reap-hooks" <<'SH'
probes=0
kill() {
    if [ "$1" = -0 ] && [ "$2" = "$radio_pid" ]; then
        probes=$((probes + 1))
        if [ "$probes" = 1 ]; then
            IFS=' .' read -r t0 cs0 _ < /proc/uptime
            : > "$CMUTUNE_ROOT/waiting"
            return 0
        fi
        if [ "$probes" = 2 ]; then
            [ -s "$FW_RAM/reply.$$" ] || echo no-wake >> "$CMUTUNE_ROOT/sleeps"
            IFS=' .' read -r t1 cs1 _ < /proc/uptime
            gap=$(((t1-t0)*100 + 1$cs1 - 1$cs0))
            [ "$gap" -lt 80 ] || echo "late-wake ${gap}cs" >> "$CMUTUNE_ROOT/sleeps"
            wait "$radio_pid"   # control when the kernel has reaped this test worker
            [ ! -f "$CMUTUNE_ROOT/race" ] || return 0
        fi
    fi
    command kill "$@"
}
sleep() { echo "$1" >> "$CMUTUNE_ROOT/sleeps"; command sleep "$@"; }
SH
{ cat "$T/reap-hooks"; cat "$W"; } > "$T/reap-start"
for case_name in wake race; do
    fresh; arm; : > "$F/sleeps"
    [ "$case_name" != race ] || : > "$F/race"
    cat > "$PICK" <<'SH'
#!/bin/sh
for i in 1 2 3 4 5 6 7 8 9 10; do
    [ ! -f "$CMUTUNE_ROOT/waiting" ] || break
    /bin/sleep .02
done
[ -f "$CMUTUNE_ROOT/waiting" ] || exit 1
/bin/sleep .10
echo '- radio_pick driver=stock reason=wireless-off out=- fw=unknown'
SH
    # dash has no timed read. Use bash for the timed-read host fixture.
    reap_shell=$SH_RUN; [ -z "${TEST_SHELL:-}" ] || reap_shell=bash
    CMUTUNE_ROOT=$F PATH=$M:$PATH "$reap_shell" "$T/reap-start" > "$T/out" 2>&1; echo $? > "$T/rc"
    if [ "$case_name" = wake ]; then
        check 'worker exit wakes the selector wait before a 200 ms poll' \
            'ready && said | grep -q reason=wireless-off && [ ! -s "$F/sleeps" ]' 'cat "$F/sleeps" "$T/out"'
    else
        check 'one short reap re-check avoids the 200 ms poll after EOF' \
            'ready && [ "$(cat "$F/sleeps")" = 0.02 ] && said | grep -q reason=wireless-off' 'cat "$F/sleeps" "$T/out"'
    fi
done

# Boot kernel stamps in the owner’s uploads put the selector well past 1 s
# (boot 87: compat load to SDIO 2.24 s). Use fixed worker times and real reap.
{ echo 'sleep() { echo "$1" >> "$CMUTUNE_ROOT/sleeps"; command sleep "$@"; }'; cat "$W"; } > "$T/slow-start"
for duration in 1.5 2.3; do
    fresh; arm; : > "$F/sleeps"
    printf '#!/bin/sh\n/bin/sleep %s\necho "- radio_pick driver=stock reason=wireless-off out=- fw=unknown"\n' "$duration" > "$PICK"
    CMUTUNE_ROOT=$F PATH=$M:$PATH "$reap_shell" "$T/slow-start" > "$T/out" 2>&1; echo $? > "$T/rc"
    check "${duration}s worker reaches stock insmod without a polling sleep" \
        'ready && [ "$(trace)" = "$STOCK_SEQ" ] && said | grep -q reason=wireless-off && ! grep -qvx 0.02 "$F/sleeps"' \
        'cat "$F/sleeps" "$T/out"; trace; said'
done

# Failure to create the notification endpoint must not spend an attempt.
fresh; arm
{ echo 'mkfifo() { return 1; }'; cat "$W"; } > "$T/no-fifo"
W=$T/no-fifo; wifi; W=$T/start_wifi.sh
check 'FIFO creation failure selects stock at SDIO without a debit' \
    'ready && [ "$(trace)" = "$STOCK_SEQ" ] && [ "$(rec out)" = 0 ] && grep -q "driver=stock reason=selector-unavailable " "$F/sdio-row"' \
    'trace; said'

for module in wl12xx.ko wl12xx-diag.ko; do
    fresh; arm; echo "$module" > "$F/fail-hash"; wifi
    check "md5sum error with matching output for $module stays stock" \
        'ready && [ "$(trace)" = "$STOCK_SEQ" ] && [ "$(rec out)" = 0 ]' 'trace; said'
done
for operation in read write; do
    fresh; arm; cp "$ST" "$T/initial-state"; echo "$operation" > "$F/fail-checksum"
    case "$operation" in read) reason=state-unreadable;; write) reason=state-unwritable;; esac
    wifi
    check "record checksum $operation error with matching output preserves state and selects stock" \
        'ready && [ "$(trace)" = "$STOCK_SEQ" ] && cmp -s "$ST" "$T/initial-state" && said | grep -q "reason=$reason "' 'trace; said'
done
fresh; arm; echo wl128x-fw-4-sr.bin > "$F/fail-hash"; wifi
check 'firmware read error with matching output: the copy is admitted, the image unverified (fw=unknown)' \
    'ready && [ "$(trace)" = "$DIAG_SEQ" ] && said | grep -q "driver=diag reason=armed out=1 fw=unknown"' 'trace; said'
# The original shell reads the module state itself before SDIO (it does not take the worker's word).
# Once is the proof: a loaded module is never unloaded, so the follower starts no second reader.
fresh; arm
{ echo 'read() { case "$*" in *radio_state*) echo read >> "$CMUTUNE_ROOT/state-reads";; esac; command read "$@"; }'; cat "$W"; } > "$T/probe-start"
W=$T/probe-start; wifi; W=$T/start_wifi.sh
check 'accepted copy: the original shell reads initstate once, live, before SDIO' \
    'ready && [ "$(trace)" = "$DIAG_SEQ" ] && [ "$(cat "$F/sdio-state")" = live ] && [ "$(grep -c read "$F/state-reads")" = 1 ] && said | grep -q "driver=diag reason=armed out=1 fw=stock"' \
    'cat "$F/state-reads"; trace; said'
# A reader blocked opening this FIFO cannot answer before the timeout.
fresh; mkfifo "$F/stuck"
{
    sed -n '/^radio_probe() {/,/^}/p' "$W"
    cat <<'SH'
held() { IFS= read -r value < "$CMUTUNE_ROOT/stuck"; }
sleep() { echo "$1" >> "$CMUTUNE_ROOT/waits"; }
kill() {
    [ "$1" != -KILL ] || echo "$2" > "$CMUTUNE_ROOT/killed-reader"
    command kill "$@"
}
radio_probe held; rc=$?
if [ "$(cat "$CMUTUNE_ROOT/killed-reader")" != "$radio_reader" ]; then
    command kill -KILL "$radio_reader" 2>/dev/null
    rc=1
fi
wait "$radio_reader" 2>/dev/null
exit "$rc"
SH
} > "$T/held-probe"
CMUTUNE_ROOT=$F "$SH_DIRECT" "$T/held-probe"; probe_rc=$?
check 'module state reader times out after the complete 0.2 s schedule' \
    '[ "$probe_rc" = 2 ] && [ "$(tr "\n" " " < "$F/waits")" = "0.01 0.04 0.05 0.05 0.05 " ]' 'cat "$F/waits"'

# Only validated fixed vocabulary may enter the report from a damaged record.
fresh; arm
sed '2s/.*//; 3c\
out=broken-field' "$ST" > "$T/damaged"
cp "$T/damaged" "$ST"; wifi
check 'a damaged boot and debt field stays stock without copying record text into the row' \
    'ready && [ "$(trace)" = "$STOCK_SEQ" ] && ! said | grep -q broken-field' 'trace; said'
# A one-off flash read failure leaves the record intact for the released worker.
fresh; arm; cp "$ST" "$T/readable-state"
cp "$T/legacy/car/radio-pick" "$PICK_SCRIPT"  # real v1.6.10 worker
cat > "$T/read-once" <<'SH'
read() {
    if [ ! -e "$CMUTUNE_ROOT/read-error" ] &&
       [ /proc/self/fd/0 -ef "$CMUTUNE_ROOT/data_persist/cmu-tune/radio/state" ]; then
        : > "$CMUTUNE_ROOT/read-error"; return 1
    fi
    command read "$@"
}
SH
{ cat "$T/read-once"; cat "$W"; } > "$T/transient-state"
W=$T/transient-state; wifi; W=$T/start_wifi.sh
check 'one unreadable launcher state header keeps the released worker stock without a debit' \
    '[ -e "$F/read-error" ] && ready && [ "$(trace)" = "$STOCK_SEQ" ] && cmp -s "$ST" "$T/readable-state"' \
    'trace; said; cat "$T/out" "$ST"'

# Cut in the stock tail after the diagnostic core returns, before SDIO and ready.
fresh; arm
sed '/^radio_note() {/a\
    case "$radio_line" in "radio_pick driver=diag "*) exit 72;; esac
' "$W" > "$T/cut-before-sdio"
W=$T/cut-before-sdio; wifi; W=$T/start_wifi.sh
check 'power cut after core insertion interrupts the stock tail before SDIO' \
    '[ "$(cat "$T/rc")" = 72 ] && [ ! -e "$F/sdio-state" ] && ! ready' 'trace; said'
boot 2; wifi
check 'boot after interruption before Wi-Fi ready takes the stock path' \
    'ready && [ "$(trace)" = "$STOCK_SEQ" ]' 'trace; said'
# A phone can confirm traffic once the interface is up. Kill the stock shell
# at its later ready marker, with and without that independent confirmation.
sed '/^touch .*\/start_wifi_ready$/i\
exit 72
' "$W" > "$T/cut-before-ready"
for retry in direct confirmed; do
    fresh; arm
    W=$T/cut-before-ready; wifi; W=$T/start_wifi.sh
    check "$retry cut reached ifconfig without publishing ready" \
        '[ "$(cat "$T/rc")" = 72 ] && [ "$(trace)" = "$DIAG_SEQ" ] && [ ! -f "$F/var/run/start_wifi_ready" ] && [ "$(rec out)" = 1 ]' 'trace; said'
    if [ "$retry" = confirmed ]; then echo "boot=$(rec boot)" > "${ST%/*}/confirm"; fi
    boot 2
    if [ "$retry" = direct ]; then
        pick
        check 'synchronous selector requires stock after an interrupted stock tail' \
            'said | grep -q "driver=stock " && [ "$(rec out)" = 1 ] && ! grep -q wl12xx-diag "$F/trace"' 'trace; said'
    else
        wifi
        check 'a matching phone confirmation cannot substitute for stock Wi-Fi readiness' \
            'ready && [ "$(trace)" = "$STOCK_SEQ" ] && [ "$(rec out)" = 1 ]' 'trace; said'
    fi
done
# A clean tail earns readiness even when there is no phone to confirm the attempt.
fresh; arm; wifi
for tick in 1 2 3 4 5 6 7 8 9 10; do
    [ -s "${ST%/*}/start-ready" ] && break
    /bin/sleep .05
done
check 'stock readiness is recorded separately from phone confirmation' \
    '[ "$(cat "${ST%/*}/start-ready")" = "boot=$(rec boot)" ] && [ ! -e "${ST%/*}/confirm" ]' 'trace; said'
boot 2; wifi
check 'a completed start without a phone retains the second attempt' \
    'ready && [ "$(trace)" = "$DIAG_SEQ" ] && [ "$(rec out)" = 2 ]' 'trace; said'

# The shipped kernel publishes sysfs at 0x800b0364 before calling init at
# 0x800b0910. A failed init removes the object. Model each later outcome.
# A final sysfs probe may return across the boundary even if it began on time.
cat > "$T/late-read" <<'SH'
read() {
    if [ "${2:-}" = radio_state ] && [ -s "$CMUTUNE_ROOT/final-clock" ]; then
        command read -r edge < "$CMUTUNE_ROOT/final-clock"
        echo "$edge 0" > "$CMUTUNE_ROOT/uptime"
        echo live > "$CMUTUNE_ROOT/sys/module/wl12xx/initstate"
    fi
    command read "$@"
}
SH
for late in coming fail live live-after; do
    fresh; arm
    cat > "$PICK" <<'SH'
#!/bin/sh
dir=$CMUTUNE_ROOT/sys/module/wl12xx
/bin/mkdir "$dir" && echo coming > "$dir/initstate"
SH
    { cat "$T/late-read"; sed "s@/proc/uptime@$F/uptime@g" "$W"; } > "$T/late-start"
    echo '100.00 0' > "$F/uptime"
    [ ! -f "$M/sleep" ] || mv "$M/sleep" "$M/sleep.saved"
    cat > "$M/sleep" <<SH
#!/bin/sh
case "\$1" in
    1)
        case $late in
            live|live-after)
                echo '134.99 0' > "$F/uptime"
                if [ "$late" = live ]; then echo 135.00; else echo 135.01; fi > "$F/final-clock";;
            fail) /bin/rm -rf "$F/sys/module/wl12xx"; echo '135.00 0' > "$F/uptime";;
            coming) echo '135.00 0' > "$F/uptime";;
        esac;;
    *) /bin/sleep "\$1";;
esac
SH
    chmod +x "$M/sleep"
    CMUTUNE_ROOT=$F PATH=$M:$PATH "$SH_RUN" "$T/late-start" > "$T/out" 2>&1; echo $? > "$T/rc"
    rm "$M/sleep"; [ ! -e "$M/sleep.saved" ] || mv "$M/sleep.saved" "$M/sleep"
    case $late in
        coming) expect='! ready && ! grep -q wl12xx_sdio "$F/trace"';;
        fail) expect='ready && [ "$(cat "$F/module-choice")" = wl12xx.ko ]';;
        live) expect='ready && [ "$(cat "$F/uptime")" = "135.00 0" ] && said | grep -q "reason=late .*fw=unknown"';;
        live-after) expect='! ready && [ "$(cat "$F/uptime")" = "135.01 0" ] && ! grep -q wl12xx_sdio "$F/trace"';;
    esac
    check "late init $late: stock continuation or bounded stop" "$expect" 'trace; said'

done
if [ "${RADIO_TIMING_ONLY:-0}" = 1 ]; then echo "$pass passed, $failn failed"; exit "$failn"; fi

bounded_wifi() {
    sed "s@/proc/uptime@$F/uptime@g; s@sleep 1 @/bin/sleep .25 \&\& echo '135.00 0' > $F/uptime @" "$W" > "$T/bounded-start"
    echo '100.00 0' > "$F/uptime"
    CMUTUNE_ROOT=$F PATH=$M:$PATH "$SH_RUN" "$T/bounded-start" > "$T/out" 2>&1; echo $? > "$T/rc"
}
# Sysfs is published in stages in load_module. A failed initstate read
# and an unavailable /proc/modules give no proof that a visible name is free.
fresh; arm; mkdir "$F/sys/module/wl12xx"
bounded_wifi
check 'unreadable module state: follow a visible name to 35 without stock insertion' \
    '! ready && ! grep -q "^insmod wl12xx.ko$" "$F/trace" && grep -q "^135.00 " "$F/uptime"' 'trace; cat "$F/uptime"'
for race in coming live; do
    fresh; arm
    printf '#!/bin/sh\necho %s > "$CMUTUNE_ROOT/name-taken"\n' "$race" > "$PICK"
    bounded_wifi
    case $race in
        coming) expected='[ ! -e "$F/var/run/start_wifi_ready" ] && ! grep -q wl12xx_sdio "$F/trace"';;
        live) expected='ready && grep -q wl12xx_sdio "$F/trace"';;
    esac
    check "d1-1/m1-2 duplicate stock insertion with $race initstate: consistent continuation" \
        "$expected && said | grep -q 'fw=unknown' && grep -q duplicate \"\$F/trace\"" 'trace; said'
done
fresh; arm
cat > "$PICK" <<'SH'
#!/bin/sh
read -r launcher < "$CMUTUNE_ROOT/launcher-pid"
if [ "$PPID" != "$launcher" ]; then /bin/kill -KILL "$PPID"; fi
/bin/kill -KILL "$$"
SH
sed '2i echo $$ > "$CMUTUNE_ROOT/launcher-pid"' "$W" > "$T/observed-start"
CMUTUNE_ROOT=$F PATH=$M:$PATH "$SH_RUN" "$T/observed-start" > "$T/out" 2>&1
check 'd1-2 killing the launcher child retains the literal stock insertion' \
    '[ "$(cat "$F/module-choice")" = wl12xx.ko ] && [ -e "$F/var/run/start_wifi_ready" ]' 'trace'
fresh; arm
cat > "$PICK" <<'SH'
#!/bin/sh
dir=$CMUTUNE_ROOT/sys/module/wl12xx
/bin/mkdir "$dir" && echo live > "$dir/initstate"
exit 137
SH
wifi
check 'm1-2 late live diagnostic without a result is explicitly unscored' \
    'ready && said | grep -q "driver=existing reason=late .*fw=unknown"' 'trace; said'
check 'm1-1 documents an 18 second Wi-Fi decision in both release documents' \
    'grep -q "R1.*18초" "$REPO/car/radio/README.md" && grep -q "radio.*18초" "$REPO/README.md" && ! grep -Eq "Wi-Fi 시작 지연 상한 20초|순정 삽입이 20초" "$REPO/car/radio/README.md" "$REPO/README.md"'
fresh; arm; echo 'fw=tim gen=1 seq=1' > "$F/data_persist/cmu-tune/radio/want"
# Fail both old revocation applets even on a tmpfs with space remaining.
for a in mv rm; do
    if [ -x "$M/$a" ]; then mv "$M/$a" "$M/$a.real"; else ln -s "/bin/$a" "$M/$a.real"; fi
    cat > "$M/$a" <<'SH'
#!/bin/sh
case " $* " in *cmutune-radio-fw/ti-connectivity\ *) exit 1;; esac
exec "$0.real" "$@"
SH
    chmod +x "$M/$a"
done
CUT=7; wifi; CUT=
check 'd1-3 revocation fails after selector death: stock insertion reads stock' \
    '[ "$(cat "$F/stock-image")" = image-stock ]' 'trace; cat "$F/stock-image"'
for a in mv rm; do mv "$M/$a.real" "$M/$a"; done
fresh; arm
if [ -x "$M/fsync" ]; then mv "$M/fsync" "$M/fsync.saved"; fi
cat > "$M/fsync" <<'SH'
#!/bin/sh
case "$1" in */prepared.new)
    echo "$$" > "$CMUTUNE_ROOT/helper-pid"
    /bin/kill -KILL "$(/bin/cat "$CMUTUNE_ROOT/selector-pid")"
    while [ ! -e "$CMUTUNE_ROOT/release" ]; do /bin/sleep .05; done
    : > "$CMUTUNE_ROOT/helper-released";;
esac
SH
chmod +x "$M/fsync"
sed -i '2i echo $$ > "$CMUTUNE_ROOT/selector-pid"' "$PICK_SCRIPT"
wifi
check 'd1-5 surviving flash fsync leaves installer lock available at fallback' \
    '[ -f "$F/helper-pid" ] && flock -n "$F/tmp/.mx5dr-mount.lock" true' 'trace'
: > "$F/release"
if [ -e "$F/helper-pid" ]; then
    for i in $(seq 1 100); do [ ! -f "$F/helper-released" ] || break; sleep .05; done
fi
rm "$M/fsync"; [ ! -e "$M/fsync.saved" ] || mv "$M/fsync.saved" "$M/fsync"
fresh; arm
sed -i '2i echo $$ > "$CMUTUNE_ROOT/selector-pid"' "$PICK_SCRIPT"
: > "$F/kill-handoff"
wifi
# The launcher may finish while the handoff child is still withdrawing.
handoff_done=no
if [ -s "$F/handoff-pid" ]; then
    handoff_pid=$(cat "$F/handoff-pid")
    for i in $(seq 1 100); do
        case "$(ps -o stat= -p "$handoff_pid")" in
            ''|Z*) handoff_done=yes; break;;
        esac
        sleep .05
    done
fi
check 'cancelled handoff withdraws initializing before insmod' \
    '[ "$handoff_done" = yes ] && ready && [ "$(trace)" = "$STOCK_SEQ" ] &&
     [ ! -e "${ST%/*}/initializing" ] && [ "$(rec out)" = 0 ]' \
    'echo "handoff_done=$handoff_done out=$(rec out)"; ls "${ST%/*}"; echo "$(trace)"; said'
boot 2; wifi
check 'boot after cancelled handoff selects diag armed out=1' \
    'ready && [ "$(trace)" = "$DIAG_SEQ" ] && said | grep -q "driver=diag reason=armed out=1"' 'echo "$(trace)"; said'
fresh; arm; echo 'fw=tim gen=1 seq=1' > "$F/data_persist/cmu-tune/radio/want"
sed -i '2i echo $$ > "$CMUTUNE_ROOT/selector-pid"' "$PICK_SCRIPT"
# Once the optional selector dies, no subsequent selector invocation is
# available to protect the next boot. The original launcher owns that path.
sed -i '2i [ "${1:-}" != pending ] || exit 71' "$PICK"
# An ACC cut during the diagnostic insmod: the selector dies there.
cat > "$M/insmod.cut" <<'SH'
#!/bin/sh
case "$1" in */wl12xx-diag.ko)
    /bin/mkdir "$CMUTUNE_ROOT/sys/module/wl12xx"
    echo coming > "$CMUTUNE_ROOT/sys/module/wl12xx/initstate"
    /bin/kill -KILL "$(/bin/cat "$CMUTUNE_ROOT/selector-pid")"
    exit 1;;
esac
exec "$0.ready" "$@"
SH
chmod +x "$M/insmod.cut"
cut_wifi() { mv "$M/insmod" "$M/insmod.ready"; cp "$M/insmod.cut" "$M/insmod"; bounded_wifi; mv "$M/insmod.ready" "$M/insmod"; }
cut_wifi
check 'R3 interrupted init leaves a durable pending admission before any publication' \
    '[ -f "$F/data_persist/cmu-tune/radio/initializing" ] && ! ready' 'trace; said'
boot 2; wifi
check 'R3 the boot after an interrupted init uses the stock driver once' \
    'ready && [ "$(cat "$F/module-choice")" = wl12xx.ko ] && ! grep -q wl12xx-diag "$F/trace" && said | grep -q "driver=stock reason=init-incomplete"' 'trace; said'
check 'R3 that boot settles the marker: the attempt counts, no REINSTALL needed' \
    '[ ! -e "${ST%/*}/initializing" ] && [ "$(rec boot)" = 00000001-0000-4000-8000-000000000001 ] && [ "$(rec out)" = 1 ] &&
     [ "$(cat "${ST%/*}/start-ready")" = stock=00000001-0000-4000-8000-000000000001/00000002-0000-4000-8000-000000000002 ]' 'ls "${ST%/*}"; cat "$ST" "${ST%/*}/start-ready"'
rm -rf "$F/sys/module/wl12xx"; pick
check 'R3 a second selector run in that boot stays stock' 'grep -q "driver=stock reason=start-incomplete" "$T/out"' 'cat "$T/out"'
boot 3; wifi
check 'R3 the boot after that uses the diagnostic copy again' \
    'ready && [ "$(trace)" = "$DIAG_SEQ" ] && said | grep -q "driver=diag reason=armed out=2"' 'trace; said'
# Cuts during insmod on every other boot never stick.
seq=
for b in 4 5 6 7 8 9; do
    boot "$b"
    if [ $((b % 2)) = 0 ]; then cut_wifi; else wifi; fi
    if [ -f "${ST%/*}/initializing" ]; then seq="${seq}cut,"
    elif grep -q 'wl12xx-diag' "$F/trace"; then seq="${seq}diag,"
    else seq="$seq$(said | sed -n 's/.*reason=\([^ ]*\).*/\1/p'),"; fi
done
boot 10; wifi
check 'R3 repeated insmod cuts alternate with one stock boot and never stick' \
    '[ "$seq" = cut,init-incomplete,cut,init-incomplete,cut,init-incomplete, ] && ready && [ "$(trace)" = "$DIAG_SEQ" ]' 'echo "$seq"; trace; said'
# Kill the worker or refuse its post-insert rename, including after a
# rejected insert. Keep the fault active on every simulated boot.
if [ -x "$M/mv" ]; then mv "$M/mv" "$M/mv.real"; else ln -s /bin/mv "$M/mv.real"; fi
cat > "$M/mv" <<'SH'
#!/bin/sh
if [ "${3:-}" = ./state ] && [ -f "$CMUTUNE_ROOT/finish-fault" ]; then
    case "$(/bin/cat "$CMUTUNE_ROOT/finish-fault")" in
        kill) /bin/kill -KILL "$(/bin/cat "$CMUTUNE_ROOT/selector-pid")";;
        rename|rejected) exit 1;;
    esac
    exit 1
fi
exec "$0.real" "$@"
SH
chmod +x "$M/mv"
for fault in kill rename rejected rejected-kill; do
    fresh; arm
    case "$fault" in rejected*) : > "$F/fail-wl12xx-diag.ko";; esac
    if [ "$fault" = rejected-kill ]; then
        # Kill the selector as insmod returns, before its caller can branch on $?.
        sed -i '2i insmod() { command insmod "$@"; rc=$?; kill -KILL "$$"; return "$rc"; }' "$PICK_SCRIPT"
    fi
    echo "$fault" > "$F/finish-fault"
    sed -i '2i echo $$ > "$CMUTUNE_ROOT/selector-pid"' "$PICK_SCRIPT"
    attempts=0
    for b in 1 2 3 4; do
        boot "$b"; wifi
        grep -q '^insmod wl12xx-diag.ko$' "$F/trace" && attempts=$((attempts + 1))
        check "post-insert $fault boot $b delivers stock firmware and one ready tail" \
            'ready && [ "$(grep -c "^insmod wl12xx_sdio.ko$" "$F/trace")" = 1 ] && [ "$(cat "$F/sdio-image")" = image-stock ]' 'trace; said'
        if [ "$fault" = rejected-kill ]; then
            check "post-insert $fault boot $b uses one literal stock insert" \
                '[ "$(grep -c "^insmod wl12xx.ko$" "$F/trace")" = 1 ]' 'trace; said'
        elif [ "$b" = 1 ] && [ "$fault" != rejected ]; then
            check "post-insert $fault reaches live fallback on the diagnostic core" \
                '[ "$attempts" = 1 ] && said | grep -q "driver=existing reason=late .*fw=unknown"' 'trace; said'
        fi
    done
    check "post-insert $fault respects the two-attempt budget across four boots" \
        '[ "$attempts" -ge 1 ] && [ "$attempts" -le 2 ] && [ "$(cat "$F/module-choice")" = wl12xx.ko ]' 'echo "diagnostic inserts=$attempts out=$(rec out)"; said'
done
mv "$M/mv.real" "$M/mv"
# Keep only the journal visible at the first kernel call. No later selector
# or launcher instruction survives this simulated power cut.
fresh; arm; mkdir "$F/at-insert"; wifi
mv "$F/at-insert" "$F/cut-journal"
attempts=$(grep -c '^insmod wl12xx-diag.ko$' "$F/trace")
rm -f "${ST%/*}/state" "${ST%/*}/prepared" "${ST%/*}/initializing"
cp "$F/cut-journal/"* "${ST%/*}/"
seq=
for b in 2 3 4; do
    boot "$b"; wifi
    if grep -q '^insmod wl12xx-diag.ko$' "$F/trace"; then seq="${seq}diag,"; else seq="${seq}stock,"; fi
done
check 'power cut at diagnostic insertion: the next boot stock once, then the copy again' \
    '[ "$attempts" = 1 ] && [ "$seq" = stock,diag,diag, ] && ready' 'echo "first inserts=$attempts then $seq"'
for jump in 119.00 99.00; do
    fresh; arm; echo 'fw=tim gen=1 seq=1' > "$F/data_persist/cmu-tune/radio/want"
    # Move the clock on return from the launcher's successful initstate read.
    sed -e "s@/proc/uptime@$F/uptime@g" -e '/^radio_live() {/i\
read() { command read "$@" && { [ "${radio_state:-}" != live ] || echo '"$jump"' > "$CMUTUNE_ROOT/uptime"; }; }' "$W" > "$T/clock-start"
    echo '100.00 0' > "$F/uptime"
    CMUTUNE_ROOT=$F PATH=$M:$PATH "$SH_RUN" "$T/clock-start" > "$T/out" 2>&1
    check "launcher clock $jump at live handoff: stock bytes" \
        '[ "$(cat "$F/sdio-image")" = image-stock ] && said | grep -q "fw=unknown"' 'trace; said'
done
fresh; arm; CUT=5; pick; CUT=; boot 2; wifi
check 'interrupted admission before insmod leaves both attempts available' \
    'ready && said | grep -q "driver=diag reason=armed out=1"' 'trace; said'
fresh; arm; echo 'fw=psi gen=1 seq=1' > "$F/data_persist/cmu-tune/radio/want"
mkdir -p "$F/var/run/cmutune-radio-fw"
CMUTUNE_ROOT=$F "$SH_DIRECT" "$PICK_SCRIPT" prepare > "$T/out" 2>&1; rc=$?
check 'previous launcher protocol without an owner stays stock and spends no attempt' \
    '[ "$rc" != 0 ] && [ ! -d "$F/sys/module/wl12xx" ] && [ "$(rec out)" = 0 ]' 'cat "$T/out"'
# A verdict must not put another optional helper between the decision and SDIO.
fresh; arm
if [ -x "$M/mv" ]; then mv "$M/mv" "$M/mv.saved"; else ln -s /bin/mv "$M/mv.saved"; fi
cat > "$M/mv" <<'SH'
#!/bin/sh
case "$*" in *cmutune-radio.*.new*) /bin/sleep 19;; esac
exec "$0.saved" "$@"
SH
chmod +x "$M/mv"
start=$(date +%s%N); wifi; end=$(date +%s%N)
mv "$M/mv.saved" "$M/mv"
check 'R1 a stalled report rename cannot delay the continuation' \
    'ready && awk -v a="$start" -v b="$end" "BEGIN {exit !(b-a <= 18e9)}"' 'trace; said'
if [ "${RADIO_REVIEW_ONLY:-0}" = 1 ]; then echo "$pass passed, $failn failed"; exit "$failn"; fi

# ---- 1. start_wifi.sh
fresh; arm; printf '#!/bin/sh\nexit 1\n' > "$F/data_persist/cmu-tune/radio/pick"; wifi
check 'selector failing: the stock insertion' '[ "$(trace)" = "$STOCK_SEQ" ] && ready' 'trace; cat "$T/out"'
fresh; arm; printf '#!/bin/sh\nexit 0\n' > "$F/data_persist/cmu-tune/radio/pick"; wifi
check 'selector answering 0 without loading anything: the stock insertion still' '[ "$(trace)" = "$STOCK_SEQ" ] && ready' 'trace'
fresh; arm; wifi
check 'candidate chosen: our copy instead of the stock module, the rest as stock' '[ "$(trace)" = "$DIAG_SEQ" ] && ready && said | grep -q "^radio_pick driver=diag reason=armed out=1 fw=stock path_ms=[0-9][0-9]* cs=[0-9][0-9]*/-/-/-/[0-9][0-9]* cpu1=-$"' 'trace; said; cat "$T/out"'
check 'candidate chosen: the attempt is recorded (boot, out=1) before the insertion' '[ "$(rec boot)" = "$(cat "$F/proc/sys/kernel/random/boot_id")" ] && [ "$(rec out)" = 1 ] && [ "$(rec retired)" = - ]' 'cat "$ST"'
fresh; arm; mkdir "$F/sys/module/wl12xx"; echo live > "$F/sys/module/wl12xx/initstate"; wifi
check 'module already loaded (calibration earlier this boot): nothing unloaded or inserted, unscored' '[ "$(trace)" = "compat.ko cfg80211.ko mac80211.ko wl12xx_sdio.ko ifconfig wlan0 up " ] && ready && said | grep -q "driver=existing reason=loaded" && [ "$(rec out)" = 0 ]' 'trace; said'
fresh; arm; mkdir "$F/tmp/cmutune-radio-cfg"; wifi
check 'calibration boot (first check found no calibration file): stock, unscored' '[ "$(trace)" = "$STOCK_SEQ" ] && ready && said | grep -q "driver=stock reason=calibration" && [ "$(rec out)" = 0 ]' 'trace; said'
fresh; arm; rm "$F/config-mfg/wl1271-nvs.bin"; wifi
check 'no witness and no calibration file: stock' '[ "$(trace)" = "$STOCK_SEQ" ] && said | grep -q "reason=calibration"' 'said'
fresh; arm; mkdir "$F/tmp/cmutune-radio-cfg"; : > "$F/tmp/cmutune-radio-cfg/nvs"; wifi
check 'witness with the calibration file: candidate' '[ "$(trace)" = "$DIAG_SEQ" ]' 'trace; said'
fresh; arm; rm "$F/data_persist/mx5-aa-dr/guard/waa-on"; wifi
check 'wireless off (nothing could confirm): stock, unscored' '[ "$(trace)" = "$STOCK_SEQ" ] && said | grep -q "reason=wireless-off" && [ "$(rec out)" = 0 ]' 'said'
fresh; arm; : > "$F/fail-wl12xx-diag.ko"; wifi
check 'candidate insertion failing: the stock module in the same boot, the attempt stays counted' '[ "$(trace)" = "compat.ko cfg80211.ko mac80211.ko wl12xx-diag.ko wl12xx.ko wl12xx_sdio.ko ifconfig wlan0 up " ] && ready && said | grep -q "reason=insert-failed" && [ "$(rec out)" = 1 ]' 'trace; said'

# ---- 2. check-config.sh: the witness line exactly as the recipe adds it
grep -F '# cmu-tune: first check of this boot' "$T/check-config.sh" | sed "s#/tmp/cmutune-radio-cfg#$F/tmp/cmutune-radio-cfg#g" > "$T/witness.sh"
check 'check-config.sh: one witness line, before the stock calibration test' '[ "$(wc -l < "$T/witness.sh")" = 1 ] && [ "$(grep -A1 "first check of this boot" "$T/check-config.sh" | tail -n 1)" = "if [ ! -f \"\$WLAN_CAL\" ]; then" ]'
boot 2; WLAN_CAL=$F/nvs-missing "$SH_RUN" -c ". $T/witness.sh; : > $F/nvs-missing; . $T/witness.sh; WLAN_CAL=$F/nvs-missing; . $T/witness.sh"
check 'witness: the first check found no file: stays a calibration boot after the file appears' '[ -d "$F/tmp/cmutune-radio-cfg" ] && [ ! -e "$F/tmp/cmutune-radio-cfg/nvs" ]'
boot 3; : > "$F/nvs-there"; WLAN_CAL=$F/nvs-there "$SH_RUN" -c "WLAN_CAL=$F/nvs-there; . $T/witness.sh; . $T/witness.sh"
check 'witness: the first check found the file' '[ -f "$F/tmp/cmutune-radio-cfg/nvs" ]'
rm -f "$F/nvs-missing" "$F/nvs-there"

# ---- 3. the admission record
fresh; pick
check 'no record (not installed or REMOVE): stock' 'grep -q "reason=not-armed" "$T/out"' 'cat "$T/out"'
arm; check 'INSTALL writes the record: out 0, not retired, the two pins' '[ "$(rec out)" = 0 ] && [ "$(rec retired)" = - ] && [ "$(rec stock)" = "$SMD5" ] && [ "$(rec cand)" = "$CMD5" ]' 'cat "$ST"'
completed_pick; rm -rf "$F/sys/module/wl12xx"; pick
check 'a second run in the same boot (module meanwhile gone): stock, no second debit' 'grep -q "reason=repeat" "$T/out" && [ "$(rec out)" = 1 ]' 'cat "$T/out" "$ST"'
boot 4; completed_pick
check 'prior boot without phone confirmation: second diagnostic attempt with stock firmware' \
    'grep -q "driver=diag reason=armed out=2 " "$T/out" && [ "$(rec out)" = 2 ] && [ "$(rec fw)" = stock ] && [ "$(rec retired)" = - ]' 'cat "$T/out" "$ST"'
boot 5; pick
check 'third boot after two unconfirmed attempts: the copy again, the debt stays at two, never retired' 'grep -q "driver=diag reason=armed out=2 " "$T/out" && [ "$(rec out)" = 2 ] && [ "$(rec retired)" = - ]' 'cat "$T/out" "$ST"'
boot 6; pick
check 'start of the third attempt interrupted (no ready receipt): one stock boot, the debt kept' 'grep -q "driver=stock reason=start-incomplete" "$T/out" && [ "$(rec out)" = 2 ] && [ ! -d "$F/sys/module/wl12xx" ]' 'cat "$T/out" "$ST"'
boot 7; completed_pick
check 'after the stock boot the copy again' 'grep -q "driver=diag reason=armed out=2 " "$T/out" && [ "$(rec out)" = 2 ]' 'cat "$T/out" "$ST"'
echo "boot=$(cat "$F/proc/sys/kernel/random/boot_id")" > "$F/data_persist/cmu-tune/radio/confirm"
boot 8; completed_pick
check 'a confirmation clears the debt of two: only the new stock-firmware attempt is outstanding' \
    'grep -q "driver=diag reason=armed out=1 " "$T/out" && [ "$(rec out)" = 1 ] && [ "$(rec fw)" = stock ]' 'cat "$T/out" "$ST"'
arm; check 'INSTALL (update) keeps the debt' '[ "$(rec retired)" = - ] && [ "$(rec out)" = 1 ]' 'cat "$ST"'
fresh; arm; completed_pick; echo "boot=$(cat "$F/proc/sys/kernel/random/boot_id")" > "$F/data_persist/cmu-tune/radio/confirm"
boot 7; completed_pick
check 'confirmed in the boot of the attempt: the debt is cleared (this attempt is the only one out)' 'grep -q "driver=diag" "$T/out" && [ "$(rec out)" = 1 ]' 'cat "$T/out" "$ST"'
echo 'boot=00000001-0000-4000-8000-000000000001' > "$F/data_persist/cmu-tune/radio/confirm"
boot 8; completed_pick; boot 9; completed_pick
check 'a confirmation of another boot clears nothing: the debt stays at two' 'grep -q "driver=diag reason=armed out=2 " "$T/out" && [ "$(rec out)" = 2 ]' 'cat "$T/out" "$ST"'
# A record an earlier release retired after two unconfirmed attempts: no longer a reason for stock.
fresh; arm; sed -e '/^sum=/d' -e 's/^boot=.*/boot=00000001-0000-4000-8000-000000000001/' -e 's/^out=.*/out=2/' \
    -e 's/^retired=.*/retired=two-unconfirmed/' "$ST" > "$ST.t"
printf 'sum=%s\n' "$(md5sum < "$ST.t" | cut -c1-32)" >> "$ST.t"; mv "$ST.t" "$ST"
arm > "$T/arm-out" 2>&1
check 'INSTALL (update) keeps a record an earlier release retired, without a pause notice' '[ "$(rec retired)" = two-unconfirmed ] && ! grep -q paused "$T/arm-out"' 'cat "$T/arm-out" "$ST"'
echo 'boot=00000001-0000-4000-8000-000000000001' > "${ST%/*}/start-ready"
boot 10; completed_pick
check 'a record an earlier release retired: the copy again, the retirement cleared' 'grep -q "driver=diag reason=armed out=2 " "$T/out" && [ "$(rec retired)" = - ] && [ "$(rec out)" = 2 ]' 'cat "$T/out" "$ST"'
fresh; arm; head -c 40 "$ST" > "$ST.t"; mv "$ST.t" "$ST"; pick
check 'a torn record: stock, unscored' 'grep -q "reason=state-unreadable" "$T/out" && [ ! -d "$F/sys/module/wl12xx" ]' 'cat "$T/out"'
arm; check 'ordinary INSTALL preserves an unreadable record for explicit REINSTALL or REMOVE' '[ "$(wc -c < "$ST")" = 40 ]'
fresh; arm; sed 's/^out=0$/out=1/' "$ST" > "$ST.t"; mv "$ST.t" "$ST"; pick
check 'a record changed without its checksum: stock' 'grep -q "reason=state-unreadable" "$T/out"' 'cat "$T/out"'
fresh; arm; echo other >> "$F/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko"; pick
check 'stock module not the pinned one: stock, unscored (no debit)' 'grep -q "reason=stock-mismatch" "$T/out" && [ "$(rec out)" = 0 ]' 'cat "$T/out"'
fresh; arm; echo other >> "$F/data_persist/cmu-tune/radio/wl12xx-diag.ko"; pick
check 'copy not the pinned one: stock, unscored (no debit)' 'grep -q "reason=candidate-mismatch" "$T/out" && [ "$(rec out)" = 0 ]' 'cat "$T/out"'
fresh; arm; rm "$F/data_persist/cmu-tune/radio/wl12xx-diag.ko"; pick
check 'no copy: stock, unscored' 'grep -q "reason=no-candidate" "$T/out" && [ "$(rec out)" = 0 ]' 'cat "$T/out"'
fresh; arm; ( flock 8; : > "$T/held"; sleep 6 ) 8> "$F/tmp/.mx5dr-mount.lock" &
while [ ! -f "$T/held" ]; do sleep 0.1; done; pick; wait; rm -f "$T/held"
check 'installer mount lock held: stock, unscored' 'grep -q "reason=busy" "$T/out" && [ "$(rec out)" = 0 ]' 'cat "$T/out"'
fresh; arm; [ ! -f "$M/fsync" ] || mv "$M/fsync" "$M/fsync.real"; printf '#!/bin/sh\nexit 1\n' > "$M/fsync"; printf '#!/bin/sh\nexit 1\n' > "$M/sync"; chmod +x "$M/fsync" "$M/sync"
pick; rm -f "$M/fsync" "$M/sync"
check 'fsync and sync both failing: the attempt is not durable: stock, unscored, nothing inserted' 'grep -q "driver=stock reason=state-unwritable" "$T/out" && [ ! -d "$F/sys/module/wl12xx" ] && [ "$(rec out)" = 0 ] && ! grep -q insmod "$F/trace"' 'cat "$T/out" "$F/trace" "$ST"'
[ ! -f "$M/fsync.real" ] || mv "$M/fsync.real" "$M/fsync"
fresh; arm; [ ! -f "$M/fsync" ] || mv "$M/fsync" "$M/fsync.real"; printf '#!/bin/sh\nexit 1\n' > "$M/fsync"; chmod +x "$M/fsync"
pick; rm -f "$M/fsync"; [ ! -f "$M/fsync.real" ] || mv "$M/fsync.real" "$M/fsync"
check 'fsync failing (the applet there): stock, unscored, even though sync works' 'grep -q "driver=stock reason=state-unwritable" "$T/out" && [ ! -d "$F/sys/module/wl12xx" ] && [ "$(rec out)" = 0 ]' 'cat "$T/out" "$ST"'
fresh; arm; echo 'garbage' > "$F/proc/sys/kernel/random/boot_id"; pick
check 'unreadable boot id: stock' 'grep -q "reason=boot-id" "$T/out"' 'cat "$T/out"'

# process cut at each write boundary of the first attempt, then four ordinary boots: the copy on
# each of them (unconfirmed attempts never retire it), and the record always readable
for c in 1 2 3 4 5 6; do
    fresh; arm; CUT=$c; pick; rc=$?; CUT=
    [ ! -d "$F/sys/module/wl12xx" ] || rc=inserted
    seq=''; n=0; : > "$T/cutlog"
    for b in 11 12 13 14; do
        boot "$b"; completed_pick; cat "$T/out" >> "$T/cutlog"
        if grep -q 'driver=diag' "$T/out"; then seq="${seq}diag,"; n=$((n + 1)); else seq="$seq$(sed -n 's/.*reason=\([^ ]*\).*/\1/p' "$T/out"),"; fi
    done
    want='diag,diag,diag,diag,'
    check "cut $c of the first attempt (exit $rc, no copy inserted): later boots $seq" '[ "$rc" = 70 ] && [ "$seq" = "$want" ]' 'echo "want=$want"; cat "$T/cutlog" "$ST"'
done

# ---- 3b. the firmware image the daemon asks for (radio/want), for this boot only
WANT=$F/data_persist/cmu-tune/radio/want; UPD=$F/lib/firmware/3.0.35/ti-connectivity/wl128x-fw-4-sr.bin
loaded() { cat "$F/lib/firmware/updates/ti-connectivity/wl128x-fw-4-sr.bin" 2>/dev/null || cat "$UPD" 2>/dev/null; }
helper_image() {
    fw=$F/lib/firmware; name=ti-connectivity/wl128x-fw-4-sr.bin
    for dir in "$fw/updates/3.0.35" "$fw/updates" "$fw/3.0.35" "$fw"; do
        [ ! -f "$dir/$name" ] || { cat "$dir/$name"; return; }
    done
}
fwline() { sed -n 's/.* fw=\([a-z]*\).*/\1/p' "$T/out"; }
fresh; arm; pick
check 'want absent: the copy, the stock image (no published link)' 'grep -q "driver=diag reason=armed out=1 fw=stock$" "$T/out" && [ -z "$(loaded)" ] && [ "$(rec fw)" = stock ]' 'cat "$T/out" "$ST"'
for w in stock tim psi; do
    fresh; arm
    echo "fw=$w gen=3 seq=0" > "$WANT"
    for ignition in 1 2 3; do
        boot "$ignition"; wifi
        check "legacy $w request boot $ignition: stock bytes at SDIO; no staging or trial" \
            'ready && [ "$(cat "$F/sdio-image")" = image-stock ] && [ "$(rec fw)" = stock ] && [ ! -e "$UPD" ] && said | grep -q "fw=stock"' 'trace; said'
        echo "boot=$(rec boot)" > "${WANT%/*}/confirm"
    done
done
fresh; arm; echo 'fw=tim gen=1 seq=1' > "$WANT"
CUT=7; wifi; CUT=
check 'selector cut 7 before insertion: stock module and stock helper bytes' \
    'ready && ! grep -q "^mount .* updates$" "$F/trace" && [ "$(cat "$F/module-choice")" = wl12xx.ko ] && [ "$(cat "$F/stock-image")" = image-stock ] && [ ! -e "$UPD" ]' \
    'trace; cat "$F/stock-image" "$T/out"'
boot 2; wifi
check 'launcher fallback before insmod preserves both attempts for the next boot' \
    'ready && said | grep -q "driver=diag reason=armed out=1"' 'trace; said'
for fallback in missing failing; do
    fresh; arm; echo 'fw=psi gen=1 seq=1' > "$WANT"
    CUT=7; pick; CUT=
    case "$fallback" in
        missing) rm "$F/data_persist/cmu-tune/radio/pick";;
        failing) printf '#!/bin/sh\nexit 1\n' > "$F/data_persist/cmu-tune/radio/pick";;
    esac
    : > "$F/trace"; wifi
    check "abandoned admission, $fallback selector: stock insertion and stock helper bytes" \
        'ready && [ "$(cat "$F/stock-image")" = image-stock ] && [ ! -e "$UPD" ] && grep -q "^insmod wl12xx.ko$" "$F/trace"' \
        'trace; cat "$F/stock-image" "$T/out"'
done
if [ -z "${TEST_SHELL:-}" ]; then
    if matrix; then ok 'R1-R4 boundary matrix'; else bad 'R1-R4 boundary matrix'; fi
fi
fresh; arm
mkdir -p "$F/foreign/ti-connectivity"; echo foreign > "$F/foreign/ti-connectivity/wl128x-fw-4-sr.bin"
CMUTUNE_ROOT=$F "$M/mount" -o bind "$F/foreign" "$F/lib/firmware/updates"
: > "$F/tmp/cmutune-radio-bind"; rm -f "$F/data_persist/mx5-aa-dr/guard/waa-on"
wifi
check 'stale selector marker: stock fallback leaves the foreign mount alone'     'ready && [ "$(loaded)" = foreign ] && ! grep -q "^umount" "$F/trace"' 'trace; cat "$T/out"'
for base in replaced unreadable; do
    fresh; arm
    case "$base" in
        replaced) echo replacement > "$F/lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin";;
        unreadable) : > "$F/fail-stock-read";;
    esac
    pick
    check "primary firmware $base: fw=unknown" 'said | grep -q "driver=diag.*fw=unknown$"' 'said'
done
fresh
for verb in invalid tmpfs-bound unbind; do
    CMUTUNE_ROOT=$F "$SH_DIRECT" "$PICK_SCRIPT" "$verb" > "$T/out"; rc=$?
    check "unsupported selector verb $verb: usage advertises unbind-remove" \
        '[ "$rc" = 2 ] && grep -q " | unbind-remove]" "$T/out"' 'cat "$T/out"'
done
fresh; arm; echo 'fw=stock gen=1 seq=1' > "$WANT"; pick
check 'want stock: the stock image' 'grep -q "fw=stock$" "$T/out" && [ -z "$(loaded)" ]' 'cat "$T/out"'
# a version 1 record (before the images) still reads
fresh; printf 'cmutune-radio 1\nboot=-\nout=0\nretired=-\nstock=%s\ncand=%s\n' "$SMD5" "$CMD5" > "$ST"
printf 'sum=%s\n' "$(md5sum < "$ST" | cut -c1-32)" >> "$ST"; echo 'fw=tim gen=1 seq=1' > "$WANT"; pick
check 'a version 1 record: read (fw=stock, nothing failed), written back as version 2 with the attempt' 'grep -q "driver=diag.*fw=stock$" "$T/out" && [ "$(sed -n 1p "$ST")" = "cmutune-radio 2" ]' 'cat "$T/out" "$ST"'
# a power cut at every write boundary of an image attempt, then ordinary boots without the image wanted
for c in 1 2 3 4 5 6 7; do
    fresh; arm; echo 'fw=tim gen=1 seq=1' > "$WANT"; CUT=$c; pick; rc=$?; CUT=
    published=$(loaded); rm -f "$WANT"; seq=''
    for b in 21 22 23; do boot "$b"; completed_pick; seq="$seq$(fwline)/$(sed -n 's/.*reason=\([^ ]*\).*/\1/p' "$T/out"),"; done
    check "image attempt cut $c (published in the cut boot: ${published:-no}): later boots $seq never the image" '[ "$rc" = 70 ] && case "$seq" in *tim*) false;; *) true;; esac && [ -z "$(loaded)" ]' 'cat "$ST"'
done

# ---- 4. the diagnostic module as INSTALL makes it: car/lib.sh grow_edit in this shell, from the stock module
# (the package copied under /tmp: the only host folder the stock shell sees besides /dev and /proc)
mkdir -p "$T/pkg"; cp "$PKG/lib.sh" "$T/pkg/"; cp "$PKG"/recipes/wl12xx-diag.* "$T/pkg/" 2>/dev/null
GR=$T/pkg/wl12xx-diag.grow; GO=$T/pkg/wl12xx-diag.ours
WLKO=$ROOTFS/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko
WLKO_IN=$WLKO
grow() { PATH=$M:$PATH "$SH_DIRECT" -c '. "$1"; grow_edit "$2" "$3" "$4" "$5"' grow "$T/pkg/lib.sh" "$@" > "$T/out" 2>&1; }
if [ ! -f "$GR" ]; then bad 'package without the module recipe (build it with --arm-cc, as the release does)'
else
    grow "$GR" "$GO" "$WLKO_IN" "$T/diag.ko"
    check 'grow_edit: the copy made from the stock module has the pinned md5, the oracle'"'"'s bytes' '[ "$(md5sum < "$T/diag.ko" | cut -c1-32)" = "$(awk '"'"'$1 == "md5" {print $3}'"'"' "$GR")" ] && cmp -s "$T/diag.ko" "$REPO/out/cmutune-oracle/wl12xx-diag.ko"' 'cat "$T/out"'
    grow "$GR" "$GO" "$WLKO_IN" "$T/diag.ko"
    check 'grow_edit: an existing output is refused, left as it was' 'grep -q "output exists" "$T/out" && cmp -s "$T/diag.ko" "$REPO/out/cmutune-oracle/wl12xx-diag.ko"' 'cat "$T/out"'
    cp "$WLKO" "$T/other.ko"; printf '\001' | dd of="$T/other.ko" bs=1 seek=100000 count=1 conv=notrunc 2>/dev/null
    grow "$GR" "$GO" "$T/other.ko" "$T/x.ko"
    check 'grow_edit: another stock module refused, nothing written' 'grep -q "not the pinned stock file" "$T/out" && [ ! -e "$T/x.ko" ] && [ ! -e "$T/x.ko.tmp" ]' 'cat "$T/out"'
    cp "$GO" "$T/ours"; printf '\001' >> "$T/ours"
    grow "$GR" "$T/ours" "$WLKO_IN" "$T/x.ko"
    check 'grow_edit: other bytes of ours refused' 'grep -q "not the pinned bytes of ours" "$T/out" && [ ! -e "$T/x.ko" ]' 'cat "$T/out"'
    awk '$1 == "put" && !d {$3 = "00000000"; d = 1} {print}' "$GR" > "$T/r.grow"
    grow "$T/r.grow" "$GO" "$WLKO_IN" "$T/x.ko"
    check 'grow_edit: a place without its old bytes refused, nothing left' 'grep -q "bytes at .* are" "$T/out" && [ ! -e "$T/x.ko" ] && [ ! -e "$T/x.ko.tmp" ]' 'cat "$T/out"'
    sed 's/^stock 52 /stock 56 /' "$GR" > "$T/r.grow"
    grow "$T/r.grow" "$GO" "$WLKO_IN" "$T/x.ko"
    check 'grow_edit: a recipe whose result is not the pinned one refused' 'grep -q "bytes at\|differs from the pinned md5" "$T/out" && [ ! -e "$T/x.ko" ] && [ ! -e "$T/x.ko.tmp" ]' 'cat "$T/out"'
fi

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
