#!/bin/sh
# Item radio at boot, as the car runs it: the stock /jci/scripts/start_wifi.sh with the item's recipe
# (car/textedit.awk), the selector car/radio-pick and its admission record, under the CMU's own
# BusyBox 1.19.2 (PRoot + qemu-arm over the stock root, guest-only PATH, as tests/touch_wireless_stock.sh).
#   1. start_wifi.sh: selector absent, failing, lying, killed by its bound, module already loaded,
#      calibration boot, wireless off, candidate chosen, candidate insertion failing;
#   2. the first-check witness line of check-config.sh (the recipe's own line);
#   3. the record: duplicate runs, confirmation (same boot only), two unconfirmed -> retired,
#      corruption, hash mismatches, the shared mount lock, INSTALL keeping debts, and a process cut at
#      every write boundary of the first attempt followed by later boots.
# Kernel and hardware endpoints are the only stand-ins: insmod (records, and "loads" by creating
# sys/module/<name>), ifconfig, and the absolute paths of the edited script mapped into the fixture
# root (each mapping must hit the expected number of places, so a changed stock script fails here).
# Usage: sh tests/radio_pick_test.sh <stock rootfs>   (after tools/build_package.py)
#   QEMU_ARM and MX5DR_PROOT name qemu-arm and proot (release.conf has both).
#   TEST_SHELL=sh: the host shell and tools instead.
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
    # plain qemu-user 10 of 10. PRoot stays only for the first sentinel below.
    printf '#!/bin/sh\nexec "%s" -L "%s" "%s/bin/busybox" sh "$@"\n' "$QEMU_ARM" "$ROOTFS" "$ROOTFS" > "$T/carsh-direct"
    chmod +x "$T/carsh-direct"; SH_DIRECT=$T/carsh-direct
    # Under plain qemu-user the shell runs every applet it does not keep in its own process by PATH (the host's
    # md5sum, grep, fsync...): so each applet of the stock BusyBox stands on PATH as itself (qemu-user), the
    # kernel stand-ins below (insmod, ifconfig, mount and umount) replace theirs. (Inside PRoot, used for the
    # first sentinel only, the stock root's own /bin/fsync.)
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
    /bin/date +%s%N > "$CMUTUNE_ROOT/stock-ns"
    sample_image "$CMUTUNE_ROOT/stock-image"
fi
if [ "$b" = wl12xx-diag.ko ]; then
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
    case "${1:-}" in
        */wl12xx.ko) printf '101.03 0.00\n' > "$CMUTUNE_ROOT/proc/uptime";;
        */wl12xx-diag.ko) printf '101.08 0.00\n' > "$CMUTUNE_ROOT/proc/uptime";;
    esac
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
awk -v RECIPE="$PKG/recipes/startwifi.txt" -f "$REPO/car/textedit.awk" "$STOCKW" > "$T/start_wifi.sh" || { echo 'FAIL start_wifi recipe'; exit 1; }
awk -v RECIPE="$PKG/recipes/checkconfig.txt" -f "$REPO/car/textedit.awk" "$STOCKC" > "$T/check-config.sh" || { echo 'FAIL check-config recipe'; exit 1; }
cmp -s "$T/start_wifi.sh" "$REPO/out/cmutune-oracle/start_wifi.sh" || bad 'start_wifi.sh recipe result is not the oracle'
map() {   # file from to expected-count
    n=$(grep -cF -- "$2" "$1")
    [ "$n" = "$4" ] || { bad "map $2: $n lines, expected $4 (the stock script changed?)"; return; }
    sed "s#$2#$3#g" "$1" > "$1.m" && mv "$1.m" "$1"
}
W=$T/start_wifi.sh
map "$W" /data_persist/cmu-tune/radio/pick "$F/data_persist/cmu-tune/radio/pick" 1
map "$W" '< /proc/modules' "< $F/proc/modules" 1
map "$W" /sys/module/wl12xx "$F/sys/module/wl12xx" 1
map "$W" 'FW_RAM=/var/run/cmutune-radio-fw' "FW_RAM=$F/var/run/cmutune-radio-fw" 1
map "$W" 'radio_lock=/tmp/.mx5dr-mount.lock' "radio_lock=$F/tmp/.mx5dr-mount.lock" 1
map "$W" 'radio_report=/tmp/cmutune-radio' "radio_report=$F/tmp/cmutune-radio" 1
map "$W" 'insmod /lib/modules/' "insmod $F/lib/modules/" 6   # five, and the stock comment's rfkill
map "$W" /proc/sys/net/ipv6/conf/wlan0/disable_ipv6 "$F/proc/sys/net/ipv6/conf/wlan0/disable_ipv6" 1
map "$W" /var/run/start_wifi_ready "$F/var/run/start_wifi_ready" 1
map "$W" /data_persist/testmode.conf "$F/data_persist/testmode.conf" 1
chmod +x "$W"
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
trace() { awk '{n = $NF; sub(/^.*\//, "", n); print ($1 == "insmod" ? n : $0)}' "$F/trace" | tr '\n' ' '; }
said() { cat "$F/tmp/cmutune-radio" 2>/dev/null; }
rec() { sed -n "s/^$1=//p" "$ST"; }
STOCK_SEQ='compat.ko cfg80211.ko mac80211.ko wl12xx.ko wl12xx_sdio.ko ifconfig wlan0 up '
DIAG_SEQ='compat.ko cfg80211.ko mac80211.ko wl12xx-diag.ko wl12xx_sdio.ko ifconfig wlan0 up '
ready() { [ -f "$F/var/run/start_wifi_ready" ] && [ "$(cat "$T/rc")" = 0 ]; }
export CMUTUNE_PATH=$M   # the edited script runs the selector with the host environment

matrix() {
    fresh; arm || return 1
    printf '#!/bin/sh\nexec "%s" -L "%s" "%s/bin/busybox" "$@"\n' "$QEMU_ARM" "$ROOTFS" "$ROOTFS" > "$T/fault-bb"
    chmod +x "$T/fault-bb"
    python3 -I "$REPO/tests/radio_fault_matrix.py" "$F" "$SH_DIRECT" "$M" "$T/fault-bb" "$@"
}
if [ -n "${RADIO_HISTORY:-}" ]; then matrix --history "$RADIO_HISTORY"; exit $?; fi
if [ "${RADIO_MATRIX_ONLY:-0}" = 1 ]; then matrix; exit $?; fi

# /proc/uptime uses two decimals on the car (boot 78's diagnostics/proc/uptime.txt).
# Step completions advance that clock across a second boundary without sleeps.
timed_pick() {
    fresh; arm
    printf '100.96 0.00\n' > "$F/proc/uptime"
    : > "$F/timed-pick"
    wifi
    check 'radio_pick times each module hash, firmware step, journal step and insmod in ms' \
        'ready && [ "$(trace)" = "$DIAG_SEQ" ] && [ "$(said)" = "radio_pick driver=diag reason=armed out=1 fw=stock ms=70/50/0/150/110/170/-/150" ]' \
        'trace; said; cat "$T/out"'
}
timed_pick
if [ "${RADIO_TIMING_ONLY:-0}" = 1 ]; then echo "$pass passed, $failn failed"; exit "$failn"; fi

# The shipped kernel publishes sysfs at 0x800b0364 before calling init at
# 0x800b0910. A failed init removes the object. Model each later outcome.
for late in coming fail live; do
    fresh; arm
    cat > "$PICK" <<'SH'
#!/bin/sh
dir=$CMUTUNE_ROOT/sys/module/wl12xx
/bin/mkdir "$dir" && echo coming > "$dir/initstate"
SH
    sed "s@/proc/uptime@$F/uptime@g" "$W" > "$T/late-start"
    echo '100.00 0' > "$F/uptime"
    [ ! -f "$M/sleep" ] || mv "$M/sleep" "$M/sleep.saved"
    cat > "$M/sleep" <<SH
#!/bin/sh
case "\$1" in
    1)
        case $late in
            live) echo live > "$F/sys/module/wl12xx/initstate";;
            fail) /bin/rm -rf "$F/sys/module/wl12xx";;
        esac
        echo '135.00 0' > "$F/uptime";;
    *) /bin/sleep "\$1";;
esac
SH
    chmod +x "$M/sleep"
    CMUTUNE_ROOT=$F PATH=$M:$PATH "$SH_RUN" "$T/late-start" > "$T/out" 2>&1; echo $? > "$T/rc"
    rm "$M/sleep"; [ ! -e "$M/sleep.saved" ] || mv "$M/sleep.saved" "$M/sleep"
    case $late in
        coming) expect='! ready && ! grep -q wl12xx_sdio "$F/trace"';;
        fail) expect='ready && [ "$(cat "$F/module-choice")" = wl12xx.ko ]';;
        live) expect='ready && said | grep -q "reason=late .*fw=unknown"';;
    esac
    check "late init $late: stock continuation or bounded stop" "$expect" 'trace; said'

done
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
    'grep -q "R1.*18초" "$REPO/PHASE1_KO.md" && grep -q "radio.*18초" "$REPO/RELEASE_KO.md" && ! grep -Eq "Wi-Fi 시작 지연 상한 20초|순정 삽입이 20초" "$REPO/PHASE1_KO.md" "$REPO/RELEASE_KO.md"'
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
fresh; arm; echo 'fw=tim gen=1 seq=1' > "$F/data_persist/cmu-tune/radio/want"
if [ -x "$M/dd" ]; then mv "$M/dd" "$M/dd.real"; else ln -s /bin/dd "$M/dd.real"; fi
cat > "$M/dd" <<'SH'
#!/bin/sh
case "$1" in if=*/images/*)
    echo hit > "$CMUTUNE_ROOT/full-hit"
    printf partial; exit 1;;
esac
exec "$0.real" "$@"
SH
chmod +x "$M/dd"; wifi; mv "$M/dd.real" "$M/dd"
check 'ENOSPC halfway through RAM staging leaves stock bytes and no partial' \
    '[ -f "$F/full-hit" ] && [ "$(cat "$F/sdio-image")" = image-stock ] && ! grep -rlx partial "$F/var/run"' 'trace'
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
mv "$M/insmod" "$M/insmod.ready"
cat > "$M/insmod" <<'SH'
#!/bin/sh
case "$1" in */wl12xx-diag.ko)
    /bin/mkdir "$CMUTUNE_ROOT/sys/module/wl12xx"
    echo coming > "$CMUTUNE_ROOT/sys/module/wl12xx/initstate"
    /bin/kill -KILL "$(/bin/cat "$CMUTUNE_ROOT/selector-pid")"
    exit 1;;
esac
exec "$0.ready" "$@"
SH
chmod +x "$M/insmod"; bounded_wifi; mv "$M/insmod.ready" "$M/insmod"
check 'R3 interrupted init leaves a durable pending admission before any publication' \
    '[ -f "$F/data_persist/cmu-tune/radio/initializing" ] && ! ready' 'trace; said'
for b in 2 3; do
    boot "$b"; wifi
    check "R3 following boot $b uses the stock driver immediately" \
        'ready && [ "$(cat "$F/module-choice")" = wl12xx.ko ] && ! grep -q wl12xx-diag "$F/trace"' 'trace; said'
done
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
for b in 2 3 4; do
    boot "$b"; wifi
    grep -q '^insmod wl12xx-diag.ko$' "$F/trace" && attempts=$((attempts + 1))
done
check 'power cut at diagnostic insertion preserves the attempt cap' \
    '[ "$attempts" -ge 1 ] && [ "$attempts" -le 2 ] && ready' 'echo "diagnostic inserts=$attempts"'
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
fresh; arm; echo 'fw=tim gen=1 seq=1' > "$F/data_persist/cmu-tune/radio/want"
wifi
rm -rf "$F/data_persist/cmu-tune/radio/images" "$F/data_persist/cmu-tune/radio/fw-tim"
check 'accepted helper bytes survive loss of the flash source' \
    '[ "$(cat "$F/lib/firmware/3.0.35/ti-connectivity/wl128x-fw-4-sr.bin")" = image-tim ]' 'trace; said'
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
fresh; rm -f "$F/data_persist/cmu-tune/radio/pick"; wifi
check 'selector absent: the stock insertion, the rest as stock' '[ "$(trace)" = "$STOCK_SEQ" ] && ready' 'trace; cat "$T/out"'
fresh; arm; printf '#!/bin/sh\nexit 1\n' > "$F/data_persist/cmu-tune/radio/pick"; wifi
check 'selector failing: the stock insertion' '[ "$(trace)" = "$STOCK_SEQ" ] && ready' 'trace; cat "$T/out"'
fresh; printf '#!/bin/sh\nexit 0\n' > "$F/data_persist/cmu-tune/radio/pick"; wifi
check 'selector answering 0 without loading anything: the stock insertion still' '[ "$(trace)" = "$STOCK_SEQ" ] && ready' 'trace'
fresh; arm; wifi
check 'candidate chosen: our copy instead of the stock module, the rest as stock' '[ "$(trace)" = "$DIAG_SEQ" ] && ready && said | grep -q "^radio_pick driver=diag reason=armed out=1 fw=stock$"' 'trace; said; cat "$T/out"'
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
pick; rm -rf "$F/sys/module/wl12xx"; pick
check 'a second run in the same boot (module meanwhile gone): stock, no second debit' 'grep -q "reason=repeat" "$T/out" && [ "$(rec out)" = 1 ]' 'cat "$T/out" "$ST"'
boot 4; pick
check 'second boot unconfirmed: second attempt (out 2)' 'grep -q "driver=diag" "$T/out" && [ "$(rec out)" = 2 ]' 'cat "$T/out" "$ST"'
boot 5; pick
check 'third boot after two unconfirmed attempts: stock, retired with its reason' 'grep -q "reason=retired-two-unconfirmed" "$T/out" && [ "$(rec retired)" = two-unconfirmed ] && [ ! -d "$F/sys/module/wl12xx" ]' 'cat "$T/out" "$ST"'
echo "boot=$(cat "$F/proc/sys/kernel/random/boot_id")" > "$F/data_persist/cmu-tune/radio/confirm"
boot 6; pick
check 'retired stays retired (also with a confirmation)' 'grep -q "reason=retired-two-unconfirmed" "$T/out"' 'cat "$T/out"'
arm; check 'INSTALL (update) keeps the retirement and the debts' '[ "$(rec retired)" = two-unconfirmed ] && [ "$(rec out)" = 2 ]' 'cat "$ST"'
fresh; arm; pick; echo "boot=$(cat "$F/proc/sys/kernel/random/boot_id")" > "$F/data_persist/cmu-tune/radio/confirm"
boot 7; pick
check 'confirmed in the boot of the attempt: the debt is cleared (this attempt is the only one out)' 'grep -q "driver=diag" "$T/out" && [ "$(rec out)" = 1 ]' 'cat "$T/out" "$ST"'
echo 'boot=00000001-0000-4000-8000-000000000001' > "$F/data_persist/cmu-tune/radio/confirm"
boot 8; pick; boot 9; pick
check 'a confirmation of another boot clears nothing: retired after two' 'grep -q "reason=retired-two-unconfirmed" "$T/out"' 'cat "$T/out" "$ST"'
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

# process cut at each write boundary of the first attempt, then four ordinary boots: never more
# than two insertions of the copy without a confirmation, and the record always readable
for c in 1 2 3 4 5 6; do
    fresh; arm; CUT=$c; pick; rc=$?; CUT=
    [ ! -d "$F/sys/module/wl12xx" ] || rc=inserted
    seq=''; n=0; : > "$T/cutlog"
    for b in 11 12 13 14; do
        boot "$b"; pick; cat "$T/out" >> "$T/cutlog"
        if grep -q 'driver=diag' "$T/out"; then seq="${seq}diag,"; n=$((n + 1)); else seq="$seq$(sed -n 's/.*reason=\([^ ]*\).*/\1/p' "$T/out"),"; fi
    done
    want='diag,diag,retired-two-unconfirmed,retired-two-unconfirmed,'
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
for w in psi tim; do
    fresh; arm; echo "fw=$w gen=3 seq=7" > "$WANT"; pick
    check "want $w: the image visible to the helper, recorded before the insertion, reported fw=$w" '[ "$(fwline)" = '"$w"' ] && [ "$(loaded)" = image-'"$w"' ] && [ "$(rec fw)" = '"$w"' ] && [ -d "$F/sys/module/wl12xx" ]' 'cat "$T/out" "$F/trace" "$ST"'
    check "want $w: publishes through the volatile link without a mount" '[ ! -e "$F/mount-source" ] && [ -d "$F/var/run/cmutune-radio-fw/active" ] && [ ! -e "$F/data_persist/cmu-tune/radio/fwroot" ]' 'cat "$F/trace"'
    check "want $w: installer lock held during the diagnostic insertion" '[ ! -e "$F/lock-free" ]' 'cat "$F/lock-free"'
    boot 2; rm -f "$WANT"; echo "boot=$(cat "$F/data_persist/cmu-tune/radio/../radio/state" | sed -n 2p | cut -d= -f2)" > "$F/data_persist/cmu-tune/radio/confirm"; pick
    check "want $w, confirmed, then a boot without want: the stock image again (the link did not outlive its boot)" 'grep -q "fw=stock$" "$T/out" && [ -z "$(loaded)" ] && [ "$(rec out)" = 1 ]' 'cat "$T/out" "$ST"'
done
fresh; arm; echo 'fw=psi gen=1 seq=1' > "$WANT"; wifi; wifi
check 'rerunning Wi-Fi start keeps the loaded diagnostic image and its admission witness' '[ "$(loaded)" = image-psi ] && said | grep -q "driver=diag reason=armed out=1 fw=psi$" && [ "$(rec out)" = 1 ]' 'trace; said'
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
fresh; arm; echo 'fw=psi gen=1 seq=1' > "$WANT"; pick
rm "$F/tmp/cmutune-radio"; wifi
check 'existing module without a report, with psi still published: firmware unknown' \
    '[ "$(loaded)" = image-psi ] && said | grep -q "driver=existing reason=loaded out=- fw=unknown$"' 'trace; said'
fresh; arm
mkdir -p "$F/foreign/ti-connectivity"; echo foreign > "$F/foreign/ti-connectivity/wl128x-fw-4-sr.bin"
CMUTUNE_ROOT=$F "$M/mount" -o bind "$F/foreign" "$F/lib/firmware/updates"
: > "$F/tmp/cmutune-radio-bind"; rm -f "$F/data_persist/mx5-aa-dr/guard/waa-on"
wifi
check 'stale selector marker: stock fallback leaves the foreign mount alone'     'ready && [ "$(loaded)" = foreign ] && ! grep -q "^umount" "$F/trace"' 'trace; cat "$T/out"'
fresh; arm; chmod 000 "$WANT" 2>/dev/null; echo x > "$WANT"; chmod 000 "$WANT"; pick; chmod 644 "$WANT"
check 'want unreadable: the stock image' 'grep -q "fw=stock fwwhy=want-unreadable$" "$T/out" && [ -z "$(loaded)" ]' 'cat "$T/out"'
for w in 'fw=psi fw=stock gen=1 seq=2' 'fw=psi gen= seq=2' 'fw=tim gen=1 seq=' 'fw=psi gen=1 seq=2 extra=x' 'fw=fast gen=1 seq=1' 'fw=psi' 'fw=psi gen=x seq=1' 'garbage'; do
    fresh; arm; echo "$w" > "$WANT"; pick
    check "want \"$w\": an unknown line: the stock image" 'grep -q "fw=stock fwwhy=want-unknown$" "$T/out" && [ -z "$(loaded)" ]' 'cat "$T/out"'
done
for second in 'fw=stock gen=1 seq=2' '' 'unfinished'; do
    fresh; arm; printf 'fw=psi gen=1 seq=1\n%s' "$second" > "$WANT"
    [ -n "$second" ] || printf '\n' >> "$WANT"
    pick
    check "want with a second line (${second:-empty}): stock" 'grep -q "fw=stock fwwhy=want-unknown$" "$T/out" && [ -z "$(loaded)" ]' 'cat "$T/out"'
done
fresh; arm; printf 'fw=p\000si gen=1 seq=1\n' > "$WANT"; pick
check 'want containing a NUL byte: stock' '[ "$(rec fw)" = stock ] && [ -z "$(loaded)" ]' 'cat "$T/out"'
fresh; arm; pick
check 'missing want on the first start selects stock' '[ "$(rec fw)" = stock ] && [ -z "$(loaded)" ]' 'cat "$T/out"'
fresh; arm
# The v1.6.5 package left both the old-format pin and the actual psi bytes.
sed -i 's/^psi-enabled /psi /' "${WANT%/*}/fw.pins"
printf 'fw=psi gen=0 seq=0\n' > "$WANT"
pick
check 'old psi want and pin select stock with the named unshipped-image reason' \
    'grep -q "fw=stock fwwhy=not-shipped$" "$T/out" && [ "$(rec fw)" = stock ] && [ -z "$(loaded)" ]' 'cat "$T/out"'
fresh; arm; printf 'fw=psi gen=1 seq=1\n' > "$WANT"; pick
check 'explicit psi opt-in accepts the daemon request' '[ "$(rec fw)" = psi ] && [ "$(loaded)" = image-psi ]' 'cat "$T/out"'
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
CMUTUNE_ROOT=$F "$SH_DIRECT" "$PICK_SCRIPT" invalid > "$T/out"; rc=$?
check 'usage advertises unbind-remove' '[ "$rc" = 2 ] && grep -q " | unbind-remove]" "$T/out"' 'cat "$T/out"'
fresh; arm; echo 'fw=stock gen=1 seq=1' > "$WANT"; pick
check 'want stock: the stock image' 'grep -q "fw=stock$" "$T/out" && [ -z "$(loaded)" ]' 'cat "$T/out"'
fresh; arm; rm "$F/data_persist/cmu-tune/radio/fw-tim/ti-connectivity/wl128x-fw-4-sr.bin"; echo 'fw=tim gen=1 seq=1' > "$WANT"; pick
check 'want tim, the image missing: the stock image, the copy still' 'grep -q "driver=diag.*fw=stock fwwhy=tim-missing$" "$T/out" && [ -z "$(loaded)" ]' 'cat "$T/out"'
fresh; arm; echo other >> "$F/data_persist/cmu-tune/radio/fw-tim/ti-connectivity/wl128x-fw-4-sr.bin"; echo 'fw=tim gen=1 seq=1' > "$WANT"; pick
check 'want tim, the image not its pinned md5: the stock image' 'grep -q "fw=stock fwwhy=tim-md5$" "$T/out" && [ -z "$(loaded)" ]' 'cat "$T/out"'
fresh; arm; rm "$F/data_persist/cmu-tune/radio/updates-ours"; echo 'fw=psi gen=1 seq=1' > "$WANT"; pick
check 'want psi, the search folder not made by us: the stock image' 'grep -q "fw=stock fwwhy=updates-not-ours$" "$T/out"' 'cat "$T/out"'
fresh; arm; echo x > "$F/lib/firmware/updates/other"; echo 'fw=psi gen=1 seq=1' > "$WANT"; pick
check 'want psi, something else in the search folder: the stock image' 'grep -q "fw=stock fwwhy=updates-not-ours$" "$T/out"' 'cat "$T/out"'
fresh; arm; : > "$F/fail-wl12xx-diag.ko"; echo 'fw=tim gen=1 seq=1' > "$WANT"; wifi
check 'failed diagnostic insert before publication: stock helper bytes and debit retained without charging tim' \
    'ready && [ "$(cat "$F/stock-image")" = image-stock ] && [ -z "$(loaded)" ] && [ "$(rec fw)" = stock ] && [ "$(rec out)" = 1 ]' \
    'cat "$T/out" "$F/trace" "$ST"'
boot 2; rm "$F/fail-wl12xx-diag.ko"; pick
check 'tim remains eligible at the next attempt after a clean insert failure' \
    '[ "$(loaded)" = image-tim ] && [ "$(rec out)" = 2 ] && [ "$(rec bad)" = - ]' 'cat "$T/out" "$ST"'
fresh; arm; : > "$F/fail-wl12xx-diag.ko"; : > "$F/fail-correction"; echo 'fw=tim gen=1 seq=1' > "$WANT"; wifi
check 'failed insertion and failed record correction: stock insertion and one row reporting the write failure' \
    'ready && [ "$(cat "$F/stock-image")" = image-stock ] && said | grep -q "reason=insert-failed out=1 fw=stock fwwhy=state-unwritable$" && [ "$(rec fw)" = tim ]' \
    'cat "$T/out" "$ST"'
fresh; arm; : > "$F/fail-wl12xx-diag.ko"; : > "$F/fail-umount"; echo 'fw=tim gen=1 seq=1' > "$WANT"; pick
check 'want tim, the copy failing to insert and the unmount failing too: the image out of reach all the same (the stock module loads the stock image), said fw=stock' 'grep -q "driver=stock reason=insert-failed out=1 fw=stock$" "$T/out" && [ ! -e "$UPD" ]' 'cat "$T/out" "$F/trace"; ls -lR "$F/lib/firmware"'
fresh; arm; : > "$F/fail-mount"; : > "$F/fail-umount"; echo 'fw=psi gen=1 seq=1' > "$WANT"; wifi
check 'the launcher can publish a pinned image with both mount syscalls disabled' \
    '[ "$(loaded)" = image-psi ] && ! grep -Eq "^(u?mount) " "$F/trace" && ready' 'trace; said'
fresh; arm
mkdir -p "$F/foreign"
CMUTUNE_ROOT=$F "$M/mount" -o bind "$F/foreign" "$F/lib/firmware/updates"
: > "$F/trace"; echo 'fw=psi gen=1 seq=1' > "$WANT"; pick
check 'empty foreign mount: selector leaves it alone' 'grep -q "fwwhy=updates-not-ours" "$T/out" && ! grep -q "^mount" "$F/trace"' 'trace; cat "$T/out"'
# an image that did not come up once is not tried again (its debt): one Wi-Fi start, not two
fresh; arm; echo 'fw=psi gen=1 seq=1' > "$WANT"; pick
boot 2; pick
check 'psi unconfirmed once: the next boot the copy with the stock image, psi marked, the second attempt' 'grep -q "driver=diag.*out=2 fw=stock fwwhy=psi-failed-once$" "$T/out" && [ "$(rec bad)" = psi ] && [ -z "$(loaded)" ]' 'cat "$T/out" "$ST"'
echo 'fw=tim gen=1 seq=2' > "$WANT"; echo "boot=$(rec boot)" > "$F/data_persist/cmu-tune/radio/confirm"
boot 3; pick
check 'psi failed once, then a confirmed boot: tim may still be tried (psi stays marked)' 'grep -q "fw=tim$" "$T/out" && [ "$(rec bad)" = psi ]' 'cat "$T/out" "$ST"'
boot 4; echo 'fw=psi gen=1 seq=3' > "$WANT"; pick
check 'tim unconfirmed too: the stock image, both marked' 'grep -q "out=2 fw=stock fwwhy=psi-failed-once$" "$T/out" && [ "$(rec bad)" = psi,tim ]' 'cat "$T/out" "$ST"'
boot 5; pick
check 'two unconfirmed: retired: the stock module and the stock image for good' 'grep -q "driver=stock reason=retired-two-unconfirmed out=2 fw=stock$" "$T/out" && [ -z "$(loaded)" ] && [ "$(rec retired)" = two-unconfirmed ]' 'cat "$T/out" "$ST"'
# A full tmpfs can also refuse the directory entry for the helper lookup.
fresh; arm; echo 'fw=tim gen=1 seq=1' > "$WANT"
if [ -x "$M/ln" ]; then mv "$M/ln" "$M/ln.real"; else ln -s /bin/ln "$M/ln.real"; fi
cat > "$M/ln" <<'SH'
#!/bin/sh
case "$*" in *"/proc/"*"/fd/"*) exit 1;; esac
exec "$0.real" "$@"
SH
chmod +x "$M/ln"
wifi
check 'failed RAM link keeps stock helper bytes and a consistent row at SDIO' \
    'ready && [ "$(helper_image)" = image-stock ] && said | grep -Eq "fw=stock|fw=unknown" && [ "$(rec out)" = 1 ]' 'trace; said'
mv "$M/ln.real" "$M/ln"
# a version 1 record (before the images) still reads
fresh; printf 'cmutune-radio 1\nboot=-\nout=0\nretired=-\nstock=%s\ncand=%s\n' "$SMD5" "$CMD5" > "$ST"
printf 'sum=%s\n' "$(md5sum < "$ST" | cut -c1-32)" >> "$ST"; echo 'fw=tim gen=1 seq=1' > "$WANT"; pick
check 'a version 1 record: read (fw=stock, nothing failed), written back as version 2 with the attempt' 'grep -q "driver=diag.*fw=tim$" "$T/out" && [ "$(sed -n 1p "$ST")" = "cmutune-radio 2" ]' 'cat "$T/out" "$ST"'
# a power cut at every write boundary of an image attempt, then ordinary boots without the image wanted
for c in 1 2 3 4 5 6 7; do
    fresh; arm; echo 'fw=tim gen=1 seq=1' > "$WANT"; CUT=$c; pick; rc=$?; CUT=
    published=$(loaded); rm -f "$WANT"; seq=''
    for b in 21 22 23; do boot "$b"; pick; seq="$seq$(fwline)/$(sed -n 's/.*reason=\([^ ]*\).*/\1/p' "$T/out"),"; done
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

# ---- 5. the two firmware images as INSTALL makes them: car/lib.sh bin_edit in this shell, from the stock image
FWS=$ROOTFS/lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin
bedit() { PATH=$M:$PATH "$SH_DIRECT" -c '. "$1"; bin_edit "$2" "$3" "$4"' b "$T/pkg/lib.sh" "$@" > "$T/out" 2>&1; }
ARM_WITH_PSI=1 python3 -I "$REPO/tools/make_recipes.py" "$T/pkg" >/dev/null
check 'the default package carries tim and the explicit option generates psi' \
    '[ -f "$PKG/recipes/fw-tim.bin" ] && [ ! -e "$PKG/recipes/fw-psi.bin" ] && [ -f "$T/pkg/fw-psi.bin" ]'
for n in tim psi; do
    R=$T/pkg/fw-$n.bin
    if [ ! -f "$R" ]; then bad "package without the fw-$n recipe"; continue; fi
    rm -f "$T/img"; bedit "$R" "$FWS" "$T/img"
    check "fw-$n: made from the stock image with the pinned md5, the oracle's bytes" '[ "$(md5sum < "$T/img" | cut -c1-32)" = "$(awk '"'"'$1 == "md5" {print $3}'"'"' "$R")" ] && { [ "$n" = psi ] || cmp -s "$T/img" "$REPO/out/cmutune-oracle/fw-tim.bin"; }' 'cat "$T/out"'
    awk '/^#/ || NF == 0 {next} $1 == "md5" {print "md5", $3, $2; next} {print $1, $3, $2}' "$R" > "$T/rev"
    rm -f "$T/back"; bedit "$T/rev" "$T/img" "$T/back"
    check "fw-$n: the reverse edit gives the stock image back (adopt)" 'cmp -s "$T/back" "$FWS"' 'cat "$T/out"'
    rm -f "$T/x"; bedit "$R" "$T/img" "$T/x"
    check "fw-$n: not from an image that is not the stock one (its own result) " 'grep -q "not the pinned stock file" "$T/out" && [ ! -e "$T/x" ]' 'cat "$T/out"'
    awk '$1 != "md5" && $1 !~ /^#/ && NF == 3 && !d {o = $2; gsub(/./, "f", o); $2 = o; d = 1} {print}' "$R" > "$T/bad.rec"
    rm -f "$T/x"; bedit "$T/bad.rec" "$FWS" "$T/x"
    check "fw-$n: a place without its old bytes refused, nothing written" 'grep -q "bytes at .* are" "$T/out" && [ ! -e "$T/x" ]' 'cat "$T/out"'
done

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
