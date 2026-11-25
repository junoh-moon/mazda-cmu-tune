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
#   TEST_SHELL=sh: the host shell and tools instead (timeout then by a stand-in with the same options).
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
    chmod +x "$T/carsh"; SH_RUN=$T/carsh; TIMEOUT=/usr/bin/timeout
    # The record and the module run many applets: there the plain qemu-user shell (BusyBox runs its applets
    # in its own process, as tests/car_fixture_test.sh's carsh does). Measured 2026-11-25: under PRoot +
    # qemu-arm, od, tr or md5sum fail now and then with EFAULT ("Bad address"), 2 of 8 module builds;
    # plain qemu-user 10 of 10. PRoot stays where the stock root must be the root: start_wifi.sh runs
    # /usr/bin/timeout and the selector by its #!/bin/sh.
    printf '#!/bin/sh\nexec "%s" -L "%s" "%s/bin/busybox" sh "$@"\n' "$QEMU_ARM" "$ROOTFS" "$ROOTFS" > "$T/carsh-direct"
    chmod +x "$T/carsh-direct"; SH_DIRECT=$T/carsh-direct
    # under plain qemu-user the shell runs an applet it does not keep in its own process by PATH, and the host
    # has no fsync: the stock BusyBox's own fsync applet on PATH (on the car: /bin/fsync, the same applet)
    # (inside PRoot the stock root's own /bin/fsync)
    printf '#!/bin/sh\n[ ! -e /bin/fsync ] || exec /bin/fsync "$@"\nexec "%s" -L "%s" "%s/bin/busybox" fsync "$@"\n' "$QEMU_ARM" "$ROOTFS" "$ROOTFS" > "$M/fsync"
    chmod +x "$M/fsync"
    "$SH_RUN" -c 'grep -x a /dev/null' 2>&1 | grep -q 'invalid option' || { echo 'FAIL the shell does not use the stock grep'; exit 1; }
    echo 'ok   stock BusyBox 1.19.2 applets in use (grep has no -x)'
else
    SH_RUN=$TEST_SHELL; SH_DIRECT=$TEST_SHELL; TIMEOUT=$M/timeout
    # BusyBox's "timeout -t SECS -s SIG PROG ARGS" on the host's coreutils timeout
    printf '#!/bin/sh\n[ "$1" = -t ] && [ "$3" = -s ] || exit 99\ns=$2; g=$4; shift 4\nexec /usr/bin/timeout -s "$g" "$s" "$@"\n' > "$M/timeout"
    chmod +x "$M/timeout"
fi
cat > "$M/insmod" <<'SH'
#!/bin/sh
b=${1##*/}; n=${b%.ko}; [ "$n" != wl12xx-diag ] || n=wl12xx   # the copy is module wl12xx too
echo "insmod $b" >> "$CMUTUNE_ROOT/trace"
[ ! -f "$CMUTUNE_ROOT/fail-$b" ] || exit 1
[ ! -d "$CMUTUNE_ROOT/sys/module/$n" ] || exit 1
mkdir -p "$CMUTUNE_ROOT/sys/module/$n"
SH
printf '#!/bin/sh\necho "ifconfig $*" >> "$CMUTUNE_ROOT/trace"\n' > "$M/ifconfig"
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
map "$W" /usr/bin/timeout "$TIMEOUT" 1
map "$W" /sys/module/wl12xx "$F/sys/module/wl12xx" 1
map "$W" 'insmod /lib/modules/' "insmod $F/lib/modules/" 6   # five, and the stock comment's rfkill
map "$W" /proc/sys/net/ipv6/conf/wlan0/disable_ipv6 "$F/proc/sys/net/ipv6/conf/wlan0/disable_ipv6" 1
map "$W" /var/run/start_wifi_ready "$F/var/run/start_wifi_ready" 1
map "$W" /data_persist/testmode.conf "$F/data_persist/testmode.conf" 1
chmod +x "$W"
ST=$F/data_persist/cmu-tune/radio/state
fresh() {   # a car between boots: stock module, our copy, wireless on, calibrated, no record
    rm -rf "$F"; mkdir -p "$F/sys/module" "$F/tmp" "$F/var/run" "$F/proc/sys/kernel/random" \
        "$F/proc/sys/net/ipv6/conf/wlan0" "$F/config-mfg" "$F/data_persist/mx5-aa-dr/guard" \
        "$F/data_persist/cmu-tune/radio" "$F/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx"
    : > "$F/data_persist/mx5-aa-dr/guard/waa-on"; : > "$F/config-mfg/wl1271-nvs.bin"
    echo stock-module > "$F/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko"
    echo our-copy > "$F/data_persist/cmu-tune/radio/wl12xx-diag.ko"
    cp "$PKG/radio-pick" "$F/data_persist/cmu-tune/radio/pick"; chmod 0755 "$F/data_persist/cmu-tune/radio/pick"
    boot 1
}
SMD5=$(echo stock-module | md5sum | cut -c1-32); CMD5=$(echo our-copy | md5sum | cut -c1-32)
arm() { CMUTUNE_ROOT=$F "$SH_DIRECT" "$F/data_persist/cmu-tune/radio/pick" install "$SMD5" "$CMD5"; }
boot() {   # a new boot: new boot id, tmpfs and loaded modules gone
    rm -rf "$F/sys/module" "$F/tmp" "$F/var/run" "$F/trace"; mkdir -p "$F/sys/module" "$F/tmp" "$F/var/run"
    printf '%08d-0000-4000-8000-%012d\n' "$1" "$1" > "$F/proc/sys/kernel/random/boot_id"
    : > "$F/trace"
}
wifi() { PATH=$M:$PATH CMUTUNE_ROOT=$F "$SH_RUN" "$W" > "$T/out" 2>&1; echo $? > "$T/rc"; }
pick() { CMUTUNE_ROOT=$F CMUTUNE_PATH=$M CMUTUNE_RADIO_CUT=${CUT:-} "$SH_DIRECT" "$F/data_persist/cmu-tune/radio/pick" > "$T/out" 2>&1; }
trace() { awk '{n = $NF; sub(/^.*\//, "", n); print ($1 == "insmod" ? n : $0)}' "$F/trace" | tr '\n' ' '; }
said() { cat "$F/tmp/cmutune-radio" 2>/dev/null; }
rec() { sed -n "s/^$1=//p" "$ST"; }
STOCK_SEQ='compat.ko cfg80211.ko mac80211.ko wl12xx.ko wl12xx_sdio.ko ifconfig wlan0 up '
DIAG_SEQ='compat.ko cfg80211.ko mac80211.ko wl12xx-diag.ko wl12xx_sdio.ko ifconfig wlan0 up '
ready() { [ -f "$F/var/run/start_wifi_ready" ] && [ "$(cat "$T/rc")" = 0 ]; }
export CMUTUNE_PATH=$M   # the edited script runs the selector with the host environment

# ---- 1. start_wifi.sh
fresh; rm -f "$F/data_persist/cmu-tune/radio/pick"; wifi
check 'selector absent: the stock insertion, the rest as stock' '[ "$(trace)" = "$STOCK_SEQ" ] && ready' 'trace; cat "$T/out"'
fresh; arm; printf '#!/bin/sh\nexit 1\n' > "$F/data_persist/cmu-tune/radio/pick"; wifi
check 'selector failing: the stock insertion' '[ "$(trace)" = "$STOCK_SEQ" ] && ready' 'trace; cat "$T/out"'
fresh; printf '#!/bin/sh\nexit 0\n' > "$F/data_persist/cmu-tune/radio/pick"; wifi
check 'selector answering 0 without loading anything: the stock insertion still' '[ "$(trace)" = "$STOCK_SEQ" ] && ready' 'trace'
fresh; arm; wifi
check 'candidate chosen: our copy instead of the stock module, the rest as stock' '[ "$(trace)" = "$DIAG_SEQ" ] && ready && said | grep -q "^radio_pick driver=diag reason=armed out=1$"' 'trace; said; cat "$T/out"'
check 'candidate chosen: the attempt is recorded (boot, out=1) before the insertion' '[ "$(rec boot)" = "$(cat "$F/proc/sys/kernel/random/boot_id")" ] && [ "$(rec out)" = 1 ] && [ "$(rec retired)" = - ]' 'cat "$ST"'
fresh; arm; mkdir "$F/sys/module/wl12xx"; wifi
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
if [ -z "${TEST_SHELL:-}" ]; then
    fresh; arm; printf '#!/bin/sh\nexec sleep 60\n' > "$F/data_persist/cmu-tune/radio/pick"; s=$(date +%s); wifi; took=$(($(date +%s) - s))
    check "selector hanging: killed by the stock timeout after 20 s ($took s), then the stock insertion" '[ "$(trace)" = "$STOCK_SEQ" ] && ready && [ "$took" -ge 20 ] && [ "$took" -lt 45 ]' 'trace; cat "$T/out"'
fi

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
arm; check 'INSTALL does not overwrite an unreadable record (stock until REMOVE)' '[ "$(wc -c < "$ST")" = 40 ]'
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
    case $c in 1|2|3) want='diag,diag,retired-two-unconfirmed,retired-two-unconfirmed,';;
               *) want='diag,retired-two-unconfirmed,retired-two-unconfirmed,retired-two-unconfirmed,';; esac
    check "cut $c of the first attempt (exit $rc, no copy inserted): later boots $seq" '[ "$rc" = 70 ] && [ "$seq" = "$want" ]' 'echo "want=$want"; cat "$T/cutlog" "$ST"'
done

# ---- 4. the diagnostic module as INSTALL makes it: car/lib.sh grow_edit in this shell, from the stock module
# (the package copied under /tmp: the only host folder the stock shell sees besides /dev and /proc)
mkdir -p "$T/pkg"; cp "$PKG/lib.sh" "$T/pkg/"; cp "$PKG"/recipes/wl12xx-diag.* "$T/pkg/" 2>/dev/null
GR=$T/pkg/wl12xx-diag.grow; GO=$T/pkg/wl12xx-diag.ours
WLKO=$ROOTFS/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko
WLKO_IN=$WLKO
grow() { "$SH_DIRECT" -c '. "$1"; grow_edit "$2" "$3" "$4" "$5"' grow "$T/pkg/lib.sh" "$@" > "$T/out" 2>&1; }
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
