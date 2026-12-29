#!/bin/sh
# Item btfast against the REAL stock settings server: the packaged car/lib.sh and the packaged ARM
# tool run in the CMU's own BusyBox (PRoot + qemu-arm over the stock root) next to the stock
# /jci/settings/settings, started with its sm.conf arguments on a copy of the stock configuration.
# Nothing is a stand-in except the folders bound over /data, /data_persist, /tmp and the settings
# configuration. The value is always read back by a separate client (tests/btfast/peek.c).
# Usage: sh tests/btfast_stock_test.sh <stock rootfs> <arm gcc>   (after build_package.py --arm-cc)
#   QEMU_ARM and MX5DR_PROOT name qemu-arm and proot. A missing input fails.
# The server listens on the fixed 127.0.0.1:5000 and PRoot does not separate the network, so runs
# take turns (BTFAST_LOCK, waited for BTFAST_LOCK_WAIT s) and stop when the server there is not ours.
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
RF=$1; CC=$2; PKG=$REPO/out/cmutune
: "${QEMU_ARM:?set QEMU_ARM}" "${MX5DR_PROOT:?set MX5DR_PROOT}"
pass=0; failn=0
check() { if eval "$2"; then pass=$((pass+1)); echo "ok   $1"; else failn=$((failn+1)); echo "FAIL $1"; printf '%s\n' "${o:-}" | tail -n 8 | sed 's/^/  | /'; fi; }
for f in "$PKG/btfast-set" "$PKG/btfast-set.md5" "$RF/jci/settings/settings" "$RF/jci/lib/libjcisettings.so"; do
    [ -f "$f" ] || { echo "FAIL missing $f (a skipped test counts as failed)"; exit 1; }
done
die() { echo "FAIL $*; stopped"; exit 1; }
LOCK=${BTFAST_LOCK:-/tmp/btfast-stock-test.lock}
exec 8<> "$LOCK" || die "cannot open the lock $LOCK"
flock -n 8 || { echo "waiting for the run that holds $LOCK"; flock -w "${BTFAST_LOCK_WAIT:-1800}" 8; } || die "the lock $LOCK stays held"
listeners() { cat /proc/net/tcp /proc/net/tcp6 2>/dev/null | awk '$4 == "0A" && $2 ~ /:1388$/ {print $10}'; }   # socket inodes, port 5000
vacant() { [ -r /proc/net/tcp ] || die 'cannot read /proc/net/tcp'
    [ -z "$(listeners)" ] || die '127.0.0.1:5000 is in use by another settings server'; }
vacant
# A nested probe must stop at the lock or the listener. Never let a failed
# guard turn the probe into a second writer or recursively start more probes.
[ "${3:-}" != --probe ] || exit 2
T=$(mktemp -d /tmp/btfast.XXXXXX); SRV="$T/data"
# Signal only our own server (up records its PID; PRoot has no PID namespace), never its PRoot: that one
# ends by itself after the server and removes its bind placeholders from the stock root. server.up lasts until then.
stop() { for sig in "$1" KILL; do
        [ -e "$T/server.up" ] || return 0
        kill "-$sig" "$(cat "$T/tmp/server.pid")" 2>/dev/null; n=0
        while [ -e "$T/server.up" ] && [ "$n" -lt 100 ]; do sleep 0.1; n=$((n+1)); done
    done
    [ ! -e "$T/server.up" ] || { failn=$((failn+1)); echo 'FAIL the PRoot of the settings server did not end'; }; }
# Another run's server, as far as its command line tells: it must outlive this test's stops
mkdir "$T/uri=server:"; : > "$T/uri=server:/other"; tail -f "$T/uri=server://other" 8>&- & decoy=$!
w=; trap 'kill "$decoy" $w 2>/dev/null; stop KILL; rm -rf "$T"' EXIT
trap 'exit 1' HUP INT TERM
# The shared stock root (PRoot puts bind placeholders of mode 0 there and removes them when it ends)
root_list() { find "$RF" -maxdepth 64 \( -type d -printf '%P d %m\n' -o -printf '%P %y %m %s %l\n' \) 2>&1 | sort; }
root_list > "$T/root.before"
mkdir -p "$T/data" "$T/dp/cmu-tune" "$T/tmp" "$T/cfg" "$T/usb"
cp -r "$RF/jci/settings/configurations/." "$T/cfg/"; cp "$RF/jci/settings/Configuration.xml" "$T/"; chmod -R u+w "$T"
cp -r "$PKG" "$T/usb/cmutune"
(cd "$RF/jci/lib" && "$CC" -o "$T/usb/peek" "$REPO/tests/btfast/peek.c" -Wl,--allow-shlib-undefined libjcisettings.so) || { echo 'FAIL peek.c'; exit 1; }
LIBS=$RF/jci/lib/libjcisettings.so VERI=$RF/jci/version.ini   # the refusal cases bind changed copies here
guest() { PROOT_NO_SECCOMP=1 "$MX5DR_PROOT" -q "$QEMU_ARM" -r "$RF" -b "$T/data:/data" -b "$T/dp:/data_persist" -b "$T/tmp:/tmp" \
    -b "$T/usb:/mnt" -b "$T/cfg:/jci/settings/configurations" -b "$T/Configuration.xml:/jci/settings/Configuration.xml" \
    -b "$LIBS:/jci/lib/libjcisettings.so" -b "$VERI:/jci/version.ini" -b /dev -b /proc -w / /usr/bin/env -i PATH=/bin:/usr/bin:/sbin:/usr/sbin "$@"; }
# the library functions, as car/menu and car/boot.sh call them (HERE = the stick, or $BASE at boot)
lib() { guest /bin/sh -c 'HERE=$1; . "$HERE/lib.sh"; shift; "$@"' sh "${HERE_AT:-/mnt/cmutune}" "$@" 2>&1; }
peek() { guest LD_LIBRARY_PATH=/jci/lib /mnt/peek "$@" 2>/dev/null | sed -n 's/^peek=//p'; }
# Started = it answers, and the one listener is a socket of our server's own process.
ours() { l=$(listeners); [ -n "$l" ] && ls -l "/proc/$(cat "$T/tmp/server.pid" 2>/dev/null)/fd" 2>/dev/null | grep -qF "socket:[$l]"; }
up() { vacant; rm -f "$T/tmp/server.pid"; : > "$T/server.up"
    { guest /bin/sh -c 'echo $$ > /tmp/server.pid; export LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib
        exec /jci/settings/settings --uri=server:// --proxy=tcpip://' </dev/null >"$T/srv.log" 2>&1; rm -f "$T/server.up"; } 8>&- &
    n=0; until ours && [ -n "$(peek)" ]; do
        n=$((n+1)); [ "$n" -le 40 ] || die 'our settings server does not answer on 127.0.0.1:5000'; sleep 1; done; }
REC=$T/dp/cmu-tune/applied/com__jci__blm__bca__incomingConnTimeout.rec
STORE=$SRV/com/jci/cpp/settings/F43AC577.bin

s=$(date +%s); o=$(lib item_on btfast); rc=$?; took=$(($(date +%s) - s))
check "no settings server: refused in bounded time (${took} s), nothing recorded" '[ "$rc" != 0 ] && [ "$took" -lt 60 ] && echo "$o" | grep -q "does not answer" && [ ! -e "$REC" ]'
up
check 'factory value 5000' '[ "$(peek)" = 5000 ]'
# this script again beside our server: it must stop before it writes (its own lock = a run that knows no lock)
o=$(BTFAST_LOCK=$T/lock timeout -k 20 25 sh "$0" "$RF" "$CC" --probe 2>&1); rc=$?
check 'endpoint in use: a second run stops at once, our value unchanged' '[ "$rc" = 1 ] && echo "$o" | grep -q "^FAIL .*127.0.0.1:5000 is in use" && [ "$(peek)" = 5000 ]'
o=$(BTFAST_LOCK_WAIT=1 timeout -k 20 25 sh "$0" "$RF" "$CC" --probe 2>&1); rc=$?
check 'lock held: a second run waits, then stops, our value unchanged' '[ "$rc" = 1 ] && echo "$o" | grep -q "^FAIL .*lock" && [ "$(peek)" = 5000 ]'
check 'state off without a record' '[ "$(lib item_state btfast)" = off ]'
o=$(lib item_on btfast); rc=$?
check 'apply: 5000 -> 2000, recorded, state on' '[ "$rc" = 0 ] && [ "$(peek)" = 2000 ] && [ -f "$REC" ] && [ "$(lib item_state btfast)" = on ]'
rm -f "$T/dp/cmu-tune/btfast-set"
check 'tool gone from the car: a status read says mixed and does not put it back' '[ "$(lib item_state btfast)" = mixed ] && [ ! -e "$T/dp/cmu-tune/btfast-set" ]'
o=$(lib item_on btfast); rc=$?
check 'tool gone from the car: apply puts it back' '[ "$rc" = 0 ] && [ "$(lib item_state btfast)" = on ]'
other=$(peek other)
stop KILL; up
check 'apply survives a killed server (power cut)' '[ "$(peek)" = 2000 ] && [ "$(lib item_state btfast)" = on ]'
o=$(lib item_on btfast); rc=$?
check 'apply again: nothing to do' '[ "$rc" = 0 ] && [ "$(peek)" = 2000 ]'
peek poke 5000 >/dev/null
check 'a restore cut before its flush: 5000 in memory only, state mixed, not off' '[ "$(peek)" = 5000 ] && [ "$(lib item_state btfast)" = mixed ]'
stop KILL; up
check 'the cut restore is lost with the server: 2000 again, state on' '[ "$(peek)" = 2000 ] && [ "$(lib item_state btfast)" = on ]'
peek poke 5000 >/dev/null; o=$(lib item_off btfast); rc=$?; stop KILL; up
check 'restoring again after the cut flushes: 5000 survives a killed server, record gone' '[ "$rc" = 0 ] && [ "$(peek)" = 5000 ] && [ ! -e "$REC" ]'
o=$(lib item_on btfast)
stop TERM; up
check 'apply survives an orderly restart, the other setting kept' '[ "$(peek)" = 2000 ] && [ -n "$other" ] && [ "$(peek other)" = "$other" ]'

# boot-time restore: only $BASE (no stick), and the server comes up later than the caller
cp "$PKG/lib.sh" "$PKG/manifest.txt" "$PKG/stock-md5.txt" "$T/dp/cmu-tune/"
stop TERM; vacant
check 'server away: state mixed (ours, not confirmed), never off' '[ "$(lib item_state btfast)" = mixed ]'
o=$(lib item_off btfast); rc=$?
check 'server away: restore refused, record kept' '[ "$rc" != 0 ] && [ -f "$REC" ]'
mv "$T/usb/cmutune" "$T/usb/away"
(sleep 5; up) & w=$!
o=$(HERE_AT=/data_persist/cmu-tune lib eval 'setting_wait 90; item_off btfast'); rc=$?; wait "$w" || exit 1; w=
mv "$T/usb/away" "$T/usb/cmutune"
check 'restore from the car alone, waiting for the server' '[ "$rc" = 0 ] && [ "$(peek)" = 5000 ] && [ ! -e "$REC" ] && [ ! -e "$T/dp/cmu-tune/btfast-set" ]'
stop KILL; up
check 'restore survives a killed server' '[ "$(peek)" = 5000 ]'
o=$(lib item_off btfast); rc=$?
check 'restore again: nothing to do' '[ "$rc" = 0 ] && [ "$(peek)" = 5000 ]'

# power cut between the record and the write
mkdir -p "${REC%/*}"; printf '5000\n2000 btfast\n' > "$REC"
check 'record without the write: reads mixed (a cut restore looks the same)' '[ -z "$(lib setting_store)" ] && [ "$(lib item_state btfast)" = mixed ]'
o=$(lib item_off btfast)
check 'record without the write: cleared' '[ ! -e "$REC" ] && [ "$(peek)" = 5000 ]'

peek set 3000 >/dev/null
o=$(lib item_on btfast); rc=$?
check 'foreign 3000: refused, unchanged, not recorded' '[ "$rc" != 0 ] && echo "$o" | grep -q "is 3000" && [ "$(peek)" = 3000 ] && [ ! -e "$REC" ]'
peek set 5000 >/dev/null; o=$(lib item_on btfast); peek set 3000 >/dev/null
check 'changed by another tool after apply: foreign' '[ "$(lib item_state btfast)" = foreign ]'
o=$(lib item_off btfast); rc=$?
check 'changed by another tool: restore refused, unchanged' '[ "$rc" != 0 ] && [ "$(peek)" = 3000 ]'
peek set 2000 >/dev/null; rm -f "$REC"
o=$(lib item_on btfast); rc=$?
check '2000 without a record (records deleted by an older release): taken over' '[ "$rc" = 0 ] && [ "$(lib item_state btfast)" = on ]'
o=$(lib item_off btfast)
check 'taken over: restores to 5000' '[ "$(peek)" = 5000 ]'

{ cat "$RF/jci/lib/libjcisettings.so"; echo x; } > "$T/other.so"; LIBS=$T/other.so
o=$(lib item_on btfast); rc=$?; LIBS=$RF/jci/lib/libjcisettings.so
check 'another libjcisettings.so: refused, unchanged' '[ "$rc" != 0 ] && echo "$o" | grep -q "not the pinned stock" && [ "$(peek)" = 5000 ] && [ ! -e "$REC" ]'
sed 's/74.00.324/74.00.331/' "$RF/jci/version.ini" > "$T/version.ini"; VERI=$T/version.ini
o=$(lib item_on btfast); rc=$?; VERI=$RF/jci/version.ini
check 'another firmware: refused, unchanged' '[ "$rc" != 0 ] && echo "$o" | grep -q "firmware is not" && [ "$(peek)" = 5000 ] && [ ! -e "$REC" ]'
check 'store file present, the stock root untouched' '[ -s "$STORE" ] && [ ! -e "$RF/data_persist/cmu-tune" ]'
stop TERM; root_list > "$T/root.after"; o=$(diff "$T/root.before" "$T/root.after")
check 'every PRoot has cleaned up: the stock root as before, all of it readable' '[ -z "$o" ] && [ -z "$(find "$RF" -maxdepth 64 ! -type l ! -readable)" ]'
check 'a process of another run with the same argument was left alone' 'kill -0 "$decoy" 2>/dev/null'
echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
