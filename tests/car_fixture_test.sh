#!/bin/sh
# Host fixture test for the cmu-tune USB menu (out/cmutune, built by tools/build_package.py).
# Usage: sh tests/car_fixture_test.sh <car sm dir> <stock rootfs>
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
PKG=$REPO/out/cmutune
CAR_SM=$1; ROOTFS=$2
VERSION_INI=$CAR_SM/../version.ini
SHELL_BIN=${TEST_SHELL:-sh}
pass=0; failn=0
ok() { pass=$((pass+1)); echo "ok   $*"; }
bad() { failn=$((failn+1)); echo "FAIL $*"; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
# checkv <name> <condition> <command>: as check; on a failure it also runs <command> (the state read)
checkv() { if eval "$2"; then ok "$1"; else bad "$1"; eval "$3" 2>&1 | sed 's/^/  | /'; fi; }

F=$(mktemp -d)
trap 'rm -rf "$F"' EXIT
# On the car /bin/fsync is a link to the stock BusyBox. With qemu-arm -L,
# ash can stat that guest link but an external exec searches the host.
# Route that applet through the same stock binary as radio_pick_test.sh.
if [ -n "${QEMU_ARM:-}" ]; then
    mkdir -p "$F/stock-tools"
    printf '#!/bin/sh\nexec "%s" -L "%s" "%s/bin/busybox" fsync "$@"\n' \
        "$QEMU_ARM" "$ROOTFS" "$ROOTFS" > "$F/stock-tools/fsync"
    chmod 0755 "$F/stock-tools/fsync"
    PATH=$F/stock-tools:$PATH; export PATH
fi
mkdir -p "$F/jci/sm" "$F/jci/gui/framework/js" "$F/jci/gui/apps/system/js" "$F/jci/opera/opera_home" "$F/jci/scripts" "$F/data/log" "$F/data_persist" "$F/tmp" \
         "$F/jci/gui/common/controls/List2/js" "$F/jci/gui/apps/system/controls/MainMenu/js" "$F/proc/sys/kernel/random"
cp "$VERSION_INI" "$F/jci/version.ini"
cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"
cp "$ROOTFS/jci/gui/framework/js/Websockets.js" "$F/jci/gui/framework/js/"
cp "$ROOTFS/jci/gui/common/controls/List2/js/List2Ctrl.js" "$F/jci/gui/common/controls/List2/js/"
cp "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" "$F/jci/gui/apps/system/controls/MainMenu/js/"   # G3-2: the knob wraps on both
cp "$ROOTFS/jci/gui/apps/system/js/systemApp.js" "$F/jci/gui/apps/system/js/"
cp "$ROOTFS/jci/opera/opera_home/opera.ini" "$F/jci/opera/opera_home/"
cp "$ROOTFS/jci/scripts/stage_1.sh" "$F/jci/scripts/"
cp -p "$ROOTFS/jci/scripts/start_wifi.sh" "$ROOTFS/jci/scripts/check-config.sh" "$F/jci/scripts/"   # item radio edits both
WLKO=lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko   # item radio makes its copy from it
mkdir -p "$F/$(dirname "$WLKO")"; cp -p "$ROOTFS/$WLKO" "$F/$WLKO"
WLFW=lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin   # the original must survive install and removal byte-for-byte
mkdir -p "$F/$(dirname "$WLFW")"; cp -p "$ROOTFS/$WLFW" "$F/$WLFW"
mkdir -p "$F/etc/syslog-ng/rules"   # the stock log pattern database (item logquiet adds rules)
cp -p "$ROOTFS/etc/syslog-ng/rules/rules.xml" "$F/etc/syslog-ng/rules/"
mkdir -p "$F/jci/gui/common/js"   # the GUI logger's levels (item logquiet: the maintenance app at warn)
cp -p "$ROOTFS/jci/gui/framework/js/Log.js" "$F/jci/gui/framework/js/"; cp -p "$ROOTFS/jci/gui/common/js/logDefaults.js" "$F/jci/gui/common/js/"
GUI_FILES='jci/gui/framework/js/GuiFramework.js jci/gui/common/transitions/js/Transitions.js jci/gui/common/transitions/js/TransitionsGen.js'
mkdir -p "$F/jci/gui/common/transitions/js"
for p in $GUI_FILES; do cp -p "$ROOTFS/$p" "$F/$p"; done
mkdir -p "$F/jci/carplay"   # the CarPlay service library (item cpidle edits two instructions)
cp -p "$ROOTFS/jci/carplay/blmjcicarplay.so" "$F/jci/carplay/"
mkdir -p "$F/jci/usbmgr"   # the USB manager library (item usbquiet: bounded root-hub recovery)
cp -p "$ROOTFS/jci/usbmgr/svcjciusbmgr.so" "$F/jci/usbmgr/"
CAM=/jci/nativegui/svcjcinativegui.so
mkdir -p "$F/jci/nativegui"; cp -p "$ROOTFS$CAM" "$F$CAM"
MARK=$F/usb/CMUTUNE-HIDE-CAMERA-WARNING
mkdir -p "$F/jci/mmui/uia"   # the MMUI system library (item noradio edits one instruction)
cp -p "$ROOTFS/jci/mmui/uia/libjciuiasystem.so" "$F/jci/mmui/uia/"
mkdir -p "$F/jci/vui/plugins"   # the two XM voice plugins (item xmvoice renames them)
cp "$ROOTFS/jci/vui/plugins/vui_plugin_satradio.so" "$ROOTFS/jci/vui/plugins/vui_plugin_xmaudio.so" "$F/jci/vui/plugins/"
mkdir -p "$F/jci/resources"   # the boot videos (item uiprobe Zoom)
cp -p "$ROOTFS/jci/resources/TranLogo.ivf" "$ROOTFS/jci/resources/newLoopLogo.ivf" "$ROOTFS/jci/resources/LoopLogo.ivf" "$F/jci/resources/"
cp "$ROOTFS/etc/syslog-ng.conf" "$F/data/log/syslog-ng.conf"
echo "123.45 100.00" > "$F/proc/uptime"
echo "0123456789abcdef" > "$F/proc/sys/kernel/random/boot_id"
echo "0.1 0.2 0.3 1/100 1" > "$F/proc/loadavg"
head -8 /proc/meminfo > "$F/proc/meminfo"
ORIG=$F.orig; mkdir -p "$ORIG"; trap 'rm -rf "$F" "$ORIG"' EXIT
# private copy of the package: failure tests break recipes, never the shared out/cmutune
mkdir -p "$F/usb"; cp -r "$PKG" "$F/usb/cmutune"; PKG=$F/usb/cmutune
for p in $GUI_FILES jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js jci/gui/common/controls/List2/js/List2Ctrl.js jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js jci/scripts/stage_1.sh data/log/syslog-ng.conf jci/gui/apps/system/js/systemApp.js jci/opera/opera_home/opera.ini jci/mmui/uia/libjciuiasystem.so jci/carplay/blmjcicarplay.so jci/usbmgr/svcjciusbmgr.so etc/syslog-ng/rules/rules.xml jci/gui/framework/js/Log.js jci/gui/common/js/logDefaults.js jci/scripts/start_wifi.sh jci/scripts/check-config.sh jci/resources/TranLogo.ivf jci/resources/newLoopLogo.ivf jci/resources/LoopLogo.ivf; do
    mkdir -p "$ORIG/$(dirname "$p")"; cp -p "$F/$p" "$ORIG/$p"
done
export CMUTUNE_ROOT=$F
menu() { printf '%s\n' "$@" 0 | "$SHELL_BIN" "$PKG/menu" 2>&1; }
same() { cmp -s "$F/$1" "$ORIG/$1"; }
m5() { md5sum "$1" | cut -d' ' -f1; }
# the satellite radio's two voice plugins (item xmvoice): under their stock names, or renamed
XP=$F/jci/vui/plugins; XR=$ROOTFS/jci/vui/plugins
xm_stock() { for n in satradio xmaudio; do cmp -s "$XP/vui_plugin_$n.so" "$XR/vui_plugin_$n.so" && [ ! -e "$XP/vui_plugin_$n.cmutune-off" ] || return 1; done; }
xm_hidden() { for n in satradio xmaudio; do cmp -s "$XP/vui_plugin_$n.cmutune-off" "$XR/vui_plugin_$n.so" && [ ! -e "$XP/vui_plugin_$n.so" ] || return 1; done; }
ORACLE=$REPO/out/cmutune-oracle   # host patcher results for this car (tools/build_package.py)
want() { awk -v t="$1" '$1==t {print $3}' "$ORACLE/expected.txt"; }

o=$(menu)
check 'initial: profiler off' 'echo "$o" | grep -q "^profiler  : off"'
check 'initial: phase1 off' 'echo "$o" | grep -q "^phase1    : off"'
check 'initial: console stock' 'echo "$o" | grep -q "^console   : off"'
check 'initial: firmware ok' 'echo "$o" | grep -q "^firmware  : ok"'

o=$(menu 1)
check 'profiler on: stage_1 swapped' '[ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'
check 'profiler on: profiler installed' '[ -x "$F/data_persist/cmu-tune/profiler.sh" ]'
check 'profiler on: backup kept' '[ -f "$F/data_persist/cmu-tune/backup/jci__scripts__stage_1.sh.orig" ]'
check 'profiler on: mode kept' '[ "$(stat -c %a "$F/jci/scripts/stage_1.sh")" = "$(stat -c %a "$ORIG/jci/scripts/stage_1.sh")" ]'

o=$(menu 3)
check 'phase1 on: sm.conf' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
check 'phase1 on: sm_WCP.conf' '[ "$(m5 "$F/jci/sm/sm_WCP.conf")" = "$(want /jci/sm/sm_WCP.conf)" ]'
check 'phase1 on: Websockets.js' '[ "$(m5 "$F/jci/gui/framework/js/Websockets.js")" = "$(want /jci/gui/framework/js/Websockets.js)" ]'
check 'phase1 on: console line replaced' '! grep -q "destination(d_console);" "$F/data/log/syslog-ng.conf" && grep -q "^[[:space:]]*destination(d_dummy);" "$F/data/log/syslog-ng.conf"'
check 'phase1 on: label' '[ "$(cat "$F/data_persist/cmu-tune/state")" = phase1 ]'
check 'phase1 on: version recorded' '[ "$(cat "$F/data_persist/cmu-tune/installed-version")" = "$(cat "$PKG/version.txt")" ]'
check 'phase1 on: cache raised too' '[ "$(m5 "$F/jci/opera/opera_home/opera.ini")" = "$(want /jci/opera/opera_home/opera.ini)" ] && menu | grep -q "^cache     : on"'
check 'phase1 on: menus hidden too' '[ "$(m5 "$F/jci/gui/apps/system/js/systemApp.js")" = "$(want /jci/gui/apps/system/js/systemApp.js)" ] && menu | grep -q "^menus     : on"'
L2=$F/jci/gui/common/controls/List2/js/List2Ctrl.js; MM=$F/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js
check 'phase1 on: the knob wraps on List2 lists and the main menu (G3-2, always on, originals kept)' \
    '[ "$(m5 "$L2")" = "$(want /jci/gui/common/controls/List2/js/List2Ctrl.js)" ] && [ "$(m5 "$MM")" = "$(want /jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js)" ] && cmp -s "$F/data_persist/cmu-tune/backup/jci__gui__common__controls__List2__js__List2Ctrl.js.orig" "$ORIG/jci/gui/common/controls/List2/js/List2Ctrl.js" && cmp -s "$F/data_persist/cmu-tune/backup/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.orig" "$ORIG/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js"'
check 'phase1 on: mx5dr reminder' 'echo "$o" | grep -q "mx5dr: run its menu 1"'
ML=$F/jci/gui/apps/_cmumeters; MT=/data_persist/cmu-tune/meters/gui/_cmumeters
check 'phase1 on: meters app copied' '[ -f "$F$MT/js/cmumetersHook.js" ] && [ -f "$F$MT/templates/CmuMeters/js/CmuMetersTmplt.js" ]'
check 'phase1 on: meters link in the GUI apps folder' '[ -L "$ML" ] && [ "$(readlink "$ML")" = "$MT" ] && menu | grep -q "^meters    : on"'
check 'phase1 on: menus hook loads the meters entry' 'grep -q "apps/_cmumeters/js/cmumetersHook.js" "$F/jci/gui/apps/system/js/systemApp.js"'
NR=$F/jci/mmui/uia/libjciuiasystem.so
check 'phase1 on: no-radio edit in the MMUI library (pinned result, one byte differs, mode kept, original kept)' '[ "$(m5 "$NR")" = "$(want /jci/mmui/uia/libjciuiasystem.so)" ] && [ "$(cmp -l "$ORIG/jci/mmui/uia/libjciuiasystem.so" "$NR" | wc -l)" = 1 ] && [ "$(stat -c %a "$NR")" = "$(stat -c %a "$ORIG/jci/mmui/uia/libjciuiasystem.so")" ] && cmp -s "$F/data_persist/cmu-tune/backup/jci__mmui__uia__libjciuiasystem.so.orig" "$ORIG/jci/mmui/uia/libjciuiasystem.so" && menu | grep -q "^noradio   : on"'
CPL=$F/jci/carplay/blmjcicarplay.so
check 'phase1 on: CarPlay idle-wait edit (pinned result, three bytes in two places differ, mode kept, original kept)' '[ "$(m5 "$CPL")" = "$(want /jci/carplay/blmjcicarplay.so)" ] && [ "$(cmp -l "$ORIG/jci/carplay/blmjcicarplay.so" "$CPL" | wc -l)" = 3 ] && [ "$(stat -c %a "$CPL")" = "$(stat -c %a "$ORIG/jci/carplay/blmjcicarplay.so")" ] && cmp -s "$F/data_persist/cmu-tune/backup/jci__carplay__blmjcicarplay.so.orig" "$ORIG/jci/carplay/blmjcicarplay.so" && menu | grep -q "^cpidle    : on"'
UM=$F/jci/usbmgr/svcjciusbmgr.so; UMO=$ORIG/jci/usbmgr/svcjciusbmgr.so
check 'camwarn: stock without owner opt-in' 'cmp -s "$F$CAM" "$ROOTFS$CAM" && menu | grep -q "^camwarn   : off"'
check 'phase1 on: bounded root-hub recovery in the USB manager (pinned result, 280 bytes differ, mode kept, original kept)' '[ "$(m5 "$UM")" = "$(want /jci/usbmgr/svcjciusbmgr.so)" ] && [ "$(cmp -l "$UMO" "$UM" | wc -l)" = 280 ] && [ "$(stat -c %a "$UM")" = "$(stat -c %a "$UMO")" ] && cmp -s "$F/data_persist/cmu-tune/backup/jci__usbmgr__svcjciusbmgr.so.orig" "$UMO" && menu | grep -q "^usbquiet  : on"'
for p in $GUI_FILES; do
    check "UI INSTALL edits $p and keeps its original" \
        '[ "$(m5 "$F/$p")" = "$(want "/$p")" ] && cmp -s "$F/data_persist/cmu-tune/backup/$(echo "$p" | sed "s@/@__@g").orig" "$ORIG/$p"'
done
check 'UI items on in the menu' 'echo "$o" | grep -q "^uiprobe   : on" && echo "$o" | grep -q "^aafade    : on"'
TR=$F/jci/resources/TranLogo.ivf; NL=$F/jci/resources/newLoopLogo.ivf; LP=$F/jci/resources/LoopLogo.ivf
check 'phase1 on: Zoom boot videos (1 s intro and plain logo, originals backed up, LoopLogo untouched)' '[ "$(m5 "$TR")" = "$(want /jci/resources/TranLogo.ivf)" ] && [ "$(m5 "$NL")" = "$(want /jci/resources/newLoopLogo.ivf)" ] && [ "$(($(wc -c < "$TR")))" = 193480 ] && cmp -s "$LP" "$ROOTFS/jci/resources/LoopLogo.ivf" && cmp -s "$F/data_persist/cmu-tune-video/jci__resources__TranLogo.ivf.orig" "$ORIG/jci/resources/TranLogo.ivf" && cmp -s "$F/data_persist/cmu-tune-video/jci__resources__newLoopLogo.ivf.orig" "$ORIG/jci/resources/newLoopLogo.ivf"'
RX=$F/etc/syslog-ng/rules/rules.xml
check 'phase1 on: CMU TUNE rules in the log pattern database (pinned result, mode kept, original kept)' '[ "$(m5 "$RX")" = "$(want /etc/syslog-ng/rules/rules.xml)" ] && grep -q "cmutune-useless-hub2" "$RX" && [ "$(stat -c %a "$RX")" = "$(stat -c %a "$ORIG/etc/syslog-ng/rules/rules.xml")" ] && cmp -s "$F/data_persist/cmu-tune/backup/etc__syslog-ng__rules__rules.xml.orig" "$ORIG/etc/syslog-ng/rules/rules.xml" && menu | grep -q "^logquiet  : on"'
check 'phase1 on: XM voice plugins renamed, same bytes, no ".so" name left for the loader' 'xm_hidden && ! ls "$XP" | grep -q "\.so" && menu | grep -q "^xmvoice   : on"'
check 'phase1 on: meters daemon copied executable (when built)' '[ ! -f "$PKG/meters/cmumetersd" ] || [ -x "$F/data_persist/cmu-tune/meters/cmumetersd" ]'
# the console line, and the RAM log through the stock user filter f_user with the CMU TUNE pattern
# rules' "cmutune_quiet" tag (item logquiet; tests/syslog_rules_test.py runs the result in the car's syslog-ng)
check 'phase1 on: three syslog lines differ (the console, the user filter, the RAM log path)' '[ "$(awk "NR==FNR {a[FNR]=\$0; next} a[FNR]!=\$0 {c++} END {print c+0}" "$ORIG/data/log/syslog-ng.conf" "$F/data/log/syslog-ng.conf")" = 3 ] && grep -qxF "        filter(f_user); destination(d_ram_log);   # cmu-tune" "$F/data/log/syslog-ng.conf" && grep -qF "        not tags(\"cmutune_quiet\")" "$F/data/log/syslog-ng.conf"'
check 'phase1 on: the GUI logger checks per-app levels on the car, the maintenance app at warn' '[ "$(m5 "$F/jci/gui/framework/js/Log.js")" = "$(want /jci/gui/framework/js/Log.js)" ] && [ "$(m5 "$F/jci/gui/common/js/logDefaults.js")" = "$(want /jci/gui/common/js/logDefaults.js)" ] && grep -q "\"schedmaint\" : \"warn\"" "$F/jci/gui/common/js/logDefaults.js"'

RD=$F/data_persist/cmu-tune/radio
check 'INSTALL publishes the verified executable native Wi-Fi worker' \
    '[ -x "$RD/pick-native" ] && cmp -s "$RD/pick-native" "$PKG/radio-native" && [ "$(m5 "$RD/pick-native")" = "$(cat "$PKG/radio-native.md5")" ]'
check 'package: the diagnostic module recipe is there (built with --arm-cc, as the release is)' '[ -f "$PKG/recipes/wl12xx-diag.grow" ] && [ -f "$PKG/recipes/wl12xx-diag.ours" ]'
RPIN=$(awk '$1 == "md5" {print $3}' "$PKG/recipes/wl12xx-diag.grow" 2>/dev/null)
check 'phase1 on: the diagnostic module made from the car'"'"'s stock module (pinned md5), the stock module untouched' '[ -n "$RPIN" ] && [ "$(m5 "$RD/wl12xx-diag.ko")" = "$RPIN" ] && cmp -s "$F/$WLKO" "$ROOTFS/$WLKO" && [ ! -e "$RD/wl12xx-diag.ko.new" ] && [ ! -e "$RD/wl12xx-diag.ko.new.tmp" ]'
check 'phase1 on: the admission record armed (out 0, not retired, both pins)' '[ "$(sed -n 3p "$RD/state")" = out=0 ] && [ "$(sed -n 4p "$RD/state")" = retired=- ] && [ "$(sed -n 5p "$RD/state")" = "stock=$(m5 "$F/$WLKO")" ] && [ "$(sed -n 6p "$RD/state")" = "cand=$RPIN" ]'
check 'stock firmware manifest and bytes match with no packaged or staged challenger' \
    '[ "$(cat "$PKG/recipes/fw-images.txt")" = "stock $(m5 "$F/$WLFW")" ] && [ ! -e "$PKG/recipes/fw-tim.bin" ] && [ ! -e "$PKG/recipes/fw-psi.bin" ] && [ ! -e "$REPO/out/cmutune-oracle/fw-tim.bin" ] && [ ! -e "$RD/images" ] && [ ! -L "$F/lib/firmware/3.0.35" ] && cmp -s "$F/$WLFW" "$ROOTFS/$WLFW"'
check 'fresh INSTALL leaves want absent' '[ ! -e "$RD/want" ]'
printf 'fw=tim gen=5 seq=7\n' > "$RD/want"
printf 'cmutune-radio 1\nboot=00000001-0000-4000-8000-000000000001\nout=2\nretired=two-unconfirmed\nstock=%s\ncand=%s\n' "$(m5 "$F/$WLKO")" "$RPIN" > "$RD/state"
printf 'sum=%s\n' "$(md5sum < "$RD/state" | cut -c1-32)" >> "$RD/state"; cp "$RD/state" "$F.rs"
o=$(menu 3)
check 'phase1 on again (an update): the record keeps its debts and its retirement' 'cmp -s "$RD/state" "$F.rs"'
check 'ordinary phase1 update: a record an earlier release retired pauses nothing' '! echo "$o" | grep -q "Wi-Fi changes paused"' 'echo "$o"'
cp "$F.rs" "$RD/initializing"
sed -n '/^boot=/p' "$F.rs" > "$F.confirm"; cp "$F.confirm" "$RD/confirm"
menu touch-phase1-off >/dev/null
check 'temporary AA TOUCH step supplies both original sm files' \
    'same jci/sm/sm.conf && same jci/sm/sm_WCP.conf'
o=$(menu 3)
check 'ordinary activation after AA TOUCH preserves admission, pending record (the next boot settles it, no notice) and confirmation and clears want' \
    'cmp -s "$F.rs" "$RD/state" && cmp -s "$F.rs" "$RD/initializing" && cmp -s "$F.confirm" "$RD/confirm" && [ ! -e "$RD/want" ] && ! echo "$o" | grep -q "Wi-Fi changes paused"'
printf 'fw=psi gen=0 seq=0\n' > "$RD/want"
o=$(CMUTUNE_RADIO_REARM=1 menu 3)
check 'REINSTALL phase 1 keeps the budget until all touch steps succeed' \
    'cmp -s "$RD/initializing" "$F.rs" && cmp -s "$RD/state" "$F.rs"'
check 'REINSTALL clears the old candidate request' '[ ! -e "$RD/want" ]'
rm -f "$F.rs" "$F.confirm"
check 'phase1 on: Wi-Fi start asks the radio selector (pinned results, modes kept, originals kept, selector installed)' '[ "$(m5 "$F/jci/scripts/start_wifi.sh")" = "$(want /jci/scripts/start_wifi.sh)" ] && [ "$(m5 "$F/jci/scripts/check-config.sh")" = "$(want /jci/scripts/check-config.sh)" ] && [ "$(stat -c %a "$F/jci/scripts/start_wifi.sh")" = "$(stat -c %a "$ORIG/jci/scripts/start_wifi.sh")" ] && cmp -s "$F/data_persist/cmu-tune/backup/jci__scripts__start_wifi.sh.orig" "$ORIG/jci/scripts/start_wifi.sh" && cmp -s "$RD/pick" "$PKG/radio-pick" && [ -x "$RD/pick" ] && menu | grep -q "^radio     : on"'
o=$(menu 3)
check 'phase1 on twice: idempotent' 'echo "$o" | grep -q "phase1: already on"'

o=$(menu 2)
check 'profiler off refused while phase1 on' 'echo "$o" | grep -q "turn phase1 off first" && [ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'

# Model the updates bind: both paths share the source inode and file view.
mkdir "$F/radio-tools"
cat > "$F/radio-tools/stat" <<'SH'
#!/bin/sh
if [ "$1 $2 $3" = "-c %d:%i $CMUTUNE_ROOT/lib/firmware/updates" ]; then
    set -- "$1" "$2" "$(cat "$CMUTUNE_ROOT/mount-source")"
fi
exec /usr/bin/stat "$@"
SH
cat > "$F/radio-tools/umount" <<'SH'
#!/bin/sh
echo "$*" >> "$CMUTUNE_ROOT/unmounts"
exit 1
SH
chmod +x "$F/radio-tools/stat" "$F/radio-tools/umount"
mount_view() {
    echo "$1" > "$F/mount-source"
    ln -s "$1/ti-connectivity" "$F/lib/firmware/updates/ti-connectivity"
    printf '/dev/x %s none rw,bind 0 0\n' "$F/lib/firmware/updates" > "$F/proc/mounts"
}
radio_menu() (
    export CMUTUNE_PATH=$F/radio-tools PATH=$F/radio-tools:$PATH
    menu "$@"
)
# v1.6.5-v1.6.8 wrote named images, digest links and a versioned lookup path.
fw_name=${WLFW#lib/firmware/}
for action in INSTALL REINSTALL; do
    legacy_state=$F/data_persist/waa
    mkdir -p "$legacy_state"
    for record in radio-arm radio-arm-retired .radio-arm.new .radio-arm-retired.new; do
        echo "old comparison" > "$legacy_state/$record"
    done
    for spec in psi:bb705395618f99b2496bc090a64c1f1a tim:fd45b29828aa190ec4f71f8b60a16c71; do
        name=${spec%:*}; pin=${spec#*:}
        mkdir -p "$RD/fw-$name/ti-connectivity" "$RD/images/$pin/ti-connectivity"
        printf 'legacy image\n' > "$RD/fw-$name/$fw_name"
        ln -f "$RD/fw-$name/$fw_name" "$RD/images/$pin/$fw_name"
        cp "$RD/fw-$name/$fw_name" "$RD/fw-$name.bin"
        echo "legacy recipe" > "$PKG/recipes/fw-$name.bin"
        cp "$RD/fw-$name.bin" "$PKG/fw-$name.bin"  # image left on a reused stick
    done
    mkdir -p "$F/var/run/cmutune-radio-fw"
    ln -snf "$RD/images/$pin" "$F/var/run/cmutune-radio-fw/active"
    ln -snf "$F/var/run/cmutune-radio-fw/active" "$F/lib/firmware/3.0.35"
    printf 'fw=tim gen=3 seq=0\n' > "$RD/want"
    mkdir -p "$RD/fwroot/ti-connectivity"
    echo "legacy bytes" > "$RD/fwroot/$fw_name"
    if [ "$action" = REINSTALL ]; then o=$(CMUTUNE_RADIO_REARM=1 radio_menu 3); else o=$(radio_menu 3); fi
    check "$action forgets the four old comparison files and the legacy bind tree" \
        '[ ! -e "$legacy_state/radio-arm" ] && [ ! -e "$legacy_state/radio-arm-retired" ] && [ ! -e "$legacy_state/.radio-arm.new" ] && [ ! -e "$legacy_state/.radio-arm-retired.new" ] && [ ! -e "$RD/fwroot" ]'
    check "$action on reused media removes both images, digest links, live override and request" \
        '[ ! -e "$RD/fw-psi.bin" ] && [ ! -e "$RD/fw-tim.bin" ] && [ ! -e "$RD/fw-tim/$fw_name" ] && [ ! -e "$RD/fw-psi/$fw_name" ] && [ ! -e "$RD/images" ] && [ ! -L "$F/lib/firmware/3.0.35" ] && [ ! -e "$RD/want" ] && cmp -s "$F/$WLFW" "$ROOTFS/$WLFW"'
done
# A missing selector on the stick must leave an older installed selector
# without a request or any bytes it could offer to the kernel.
mv "$PKG/radio-pick" "$PKG/radio-pick.saved"
mkdir -p "$RD/fw-tim/ti-connectivity"
echo "stale image" > "$RD/fw-tim/$fw_name"
echo 'fw=tim gen=3 seq=1' > "$RD/want"
o=$(radio_menu 3)
check 'selector copy failure leaves the old executable disarmed from challengers' \
    '[ ! -e "$RD/want" ] && [ ! -e "$RD/fw-tim/$fw_name" ] && cmp -s "$F/$WLFW" "$ROOTFS/$WLFW"'
mv "$PKG/radio-pick.saved" "$PKG/radio-pick"
cp "$PKG/radio-native" "$F/native-original"
printf x >> "$PKG/radio-native"
o=$(radio_menu 3)
check 'a damaged USB worker disables the old native binary and leaves shell admission installed' \
    '[ ! -e "$RD/pick-native" ] && [ ! -e "$RD/pick-native.new" ] && [ -x "$RD/pick" ] && [ -f "$RD/state" ]'
mv "$F/native-original" "$PKG/radio-native"
rm -f "$PKG/recipes/fw-psi.bin" "$PKG/recipes/fw-tim.bin" "$PKG/fw-tim.bin" "$PKG/fw-psi.bin"
mkdir -p "$F/lib/firmware/updates"
: > "$RD/updates-ours"
ln -s "$F/var/run/cmutune-radio-fw/active" "$F/lib/firmware/3.0.35"
# Also cover an older selector's bind still live during REMOVE.
mkdir -p "$RD/fwroot/ti-connectivity"; echo patched > "$RD/fwroot/ti-connectivity/wl128x-fw-4-sr.bin"
mount_view "$RD/fwroot"
cp "$RD/state" "$RD/prepared.new"; cp "$RD/state" "$RD/prepared"; cp "$RD/state" "$RD/initializing.new"
active=$F/var/run/cmutune-radio-fw/active
mkdir -p "$active/ti-connectivity"
echo leftover > "$active/$fw_name"
cp "$active/$fw_name" "$active/ti-connectivity/.bytes.123"
echo other > "$active/ti-connectivity/unrelated.bin"
o=$(radio_menu 4)
check 'REMOVE frees only its own current RAM files and preserves an unrelated file' \
    '[ ! -e "$active/$fw_name" ] && [ ! -e "$active/ti-connectivity/.bytes.123" ] && [ -s "$active/ti-connectivity/unrelated.bin" ]'
check 'interrupted REMOVE disarms the source of a delayed admission rename' \
    '[ ! -e "$RD/prepared.new" ] && [ ! -e "$RD/prepared" ] && [ ! -e "$RD/initializing.new" ] && [ ! -e "$RD/initializing" ] && [ ! -e "$RD/state" ]'
checkv 'phase1 off with a live bind that does not unmount: tried detaching ours, no patched byte reachable' \
    '[ -s "$F/unmounts" ] && [ ! -e "$F/lib/firmware/updates/ti-connectivity/wl128x-fw-4-sr.bin" ]' \
    'printf "%s\n" "$o"; ls -la "$RD" "$F/lib/firmware/updates"; cat "$F/proc/mounts"'
check 'R4 REMOVE reclaims the previous tmpfs image even when detach stays pending' \
    '[ ! -e "$F/tmp/cmutune-radio-fw/$fw_name" ] && [ ! -e "$F/tmp/cmutune-radio-fw.revoked/${fw_name##*/}" ]'
checkv 'live bind keeps updates ownership, disarms selection and leaves rollback pending' \
    '[ -f "$RD/updates-ours" ] && [ ! -e "$RD/state" ] && [ -s "$F/proc/mounts" ] && [ "$(cat "$F/data_persist/cmu-tune/probation")" = 3 ]' \
    'printf "%s\n" "$o"; ls -la "$RD"; cat "$F/data_persist/cmu-tune/probation"'
radio_boot() {
    (
        export CMUTUNE_PATH=$F/radio-tools PATH=$F/radio-tools:$PATH
        CMUTUNE_POLL_END=0 CMUTUNE_CONFIRM_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/boot.sh"
    ) >/dev/null 2>&1
}
radio_boot
checkv 'rollback with both radio scripts already stock counts the remaining mount' \
    'same jci/scripts/start_wifi.sh && same jci/scripts/check-config.sh && [ -f "$F/data_persist/cmu-tune/probation" ] && grep -q "optional_left=radio" "$F"/data_persist/cmu-tune/logs/rollback-*.txt' \
    'cat "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
# Reboot drops only the live view. It leaves the underlying updates directory on flash.
rm -f "$F/lib/firmware/updates/ti-connectivity" "$F/proc/mounts" "$F/mount-source"
radio_boot
checkv 'next boot finishes the pending cleanup and removes the underlying directory' \
    '[ ! -e "$RD" ] && [ ! -e "$F/lib/firmware/updates" ] && [ ! -f "$F/data_persist/cmu-tune/probation" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt' \
    'cat "$F"/data_persist/cmu-tune/logs/rollback-*.txt; ls -la "$F/lib/firmware"'
rm -f "$F/unmounts" "$F"/data_persist/cmu-tune/logs/rollback-*.txt
for p in $GUI_FILES jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf jci/gui/apps/system/js/systemApp.js jci/opera/opera_home/opera.ini jci/mmui/uia/libjciuiasystem.so jci/carplay/blmjcicarplay.so jci/usbmgr/svcjciusbmgr.so etc/syslog-ng/rules/rules.xml jci/gui/framework/js/Log.js jci/gui/common/js/logDefaults.js jci/scripts/start_wifi.sh jci/scripts/check-config.sh jci/resources/TranLogo.ivf jci/resources/newLoopLogo.ivf jci/resources/LoopLogo.ivf; do
    check "phase1 off: $p byte-identical" "same $p"
done
check 'phase1 off: the radio folder (selector, record) is gone with the item' '[ ! -e "$RD" ] && menu | grep -q "^radio     : off"'
check 'phase1 off: the images, want and the search folder gone; the stock image as it was' '[ ! -e "$F/lib/firmware/updates" ] && cmp -s "$F/$WLFW" "$ROOTFS/$WLFW" && [ "$(ls "$F/lib/firmware")" = ti-connectivity ]'
o=$(menu 3)
# An old failed detach could leave a .kept copy in the disk-backed bind.
mkdir -p "$RD/fw-tim/ti-connectivity" "$F/lib/firmware/updates"
: > "$RD/updates-ours"
echo leftover > "$RD/fw-tim/$fw_name.kept"
mount_view "$RD/fw-tim"
o=$(CMUTUNE_RADIO_REARM=1 radio_menu 3)
check 'REINSTALL erases hidden tim bytes even if an old bind cannot detach' \
    '[ ! -e "$RD/fw-tim/$fw_name.kept" ] && [ ! -e "$F/lib/firmware/updates/$fw_name" ] && [ -f "$RD/updates-ours" ]'
rm -f "$F/lib/firmware/updates/ti-connectivity" "$F/proc/mounts" "$F/mount-source" "$F/unmounts"
mkdir -p "$F/tmp/cmutune-radio-fw/ti-connectivity"
printf partial > "$F/tmp/cmutune-radio-fw/$fw_name"
echo foreign > "$F/lib/firmware/updates/other"
o=$(radio_menu 4)
check 'R4 REMOVE unlinks an unmounted partial image from the previous release' \
    '[ ! -e "$F/tmp/cmutune-radio-fw/$fw_name" ]'
checkv 'REMOVE relinquishes an updates directory with an unrelated file and finishes rollback' \
    '[ ! -e "$RD" ] && [ "$(cat "$F/lib/firmware/updates/other")" = foreign ] && menu | grep -q "^radio     : off" && [ ! -f "$F/data_persist/cmu-tune/probation" ]' \
    'printf "%s\n" "$o"; cat "$F/data_persist/cmu-tune/probation"; ls -la "$F/lib/firmware/updates"'
# Begin from a genuinely unowned directory even on the old candidate, whose failed
# REMOVE leaves its own payload behind.
rm -f "$F/lib/firmware/updates/other"; o=$(radio_menu 4)
mkdir -p "$F/lib/firmware/updates"
echo foreign > "$F/lib/firmware/updates/other"
o=$(radio_menu 3)
check 'INSTALL leaves an unowned nonempty updates directory alone' '[ ! -e "$RD/updates-ours" ] && [ "$(cat "$F/lib/firmware/updates/other")" = foreign ]'
o=$(radio_menu 4); rm "$F/lib/firmware/updates/other"
o=$(radio_menu 3)
check 'INSTALL leaves a pre-existing empty updates directory alone' '[ ! -e "$RD/updates-ours" ] && [ -d "$F/lib/firmware/updates" ]'
mkdir -p "$F/foreign/ti-connectivity"; printf 'foreign firmware\n' > "$F/foreign/ti-connectivity/wl128x-fw-4-sr.bin"
mount_view "$F/foreign"
o=$(radio_menu 4)
check 'phase1 off leaves a foreign firmware mount and its bytes alone, removes our payload' '[ ! -e "$F/unmounts" ] && [ ! -e "$RD" ] && grep -q "^foreign firmware$" "$F/lib/firmware/updates/ti-connectivity/wl128x-fw-4-sr.bin"'
rm -f "$F/lib/firmware/updates/ti-connectivity" "$F/proc/mounts" "$F/mount-source"
o=$(radio_menu 3)
check 'INSTALL after detach uses only stock' '[ ! -e "$RD/fw-tim/$fw_name" ]'
o=$(radio_menu 4)
check 'REMOVE preserves a borrowed updates directory' '[ -d "$F/lib/firmware/updates" ] && [ -z "$(ls -A "$F/lib/firmware/updates")" ] && [ ! -e "$RD" ]'
rm -rf "$F/radio-tools" "$F/foreign" "$F/lib/firmware/updates" "$F/proc/mounts" "$F/unmounts" "$F/mount-source"
mkdir -p "$F/lib/firmware/3.0.35"
echo owned-elsewhere > "$F/lib/firmware/3.0.35/foreign"
o=$(menu 3)
check 'INSTALL leaves a foreign version directory alone' '[ "$(cat "$F/lib/firmware/3.0.35/foreign")" = owned-elsewhere ]'
o=$(menu 4)
check 'REMOVE preserves the foreign versioned firmware directory' \
    '[ "$(cat "$F/lib/firmware/3.0.35/foreign")" = owned-elsewhere ]'
rm "$F/lib/firmware/3.0.35/foreign"; rmdir "$F/lib/firmware/3.0.35"
# a stock module that is not the pinned one (another firmware): no copy, no record, the item still on
echo x >> "$F/$WLKO"
o=$(menu 3)
check 'radio on another stock module: no copy made, no record (every boot stock), warned, scripts still edited' 'echo "$o" | grep -q "WARN: radio: diagnostic module not made (not the pinned stock file" && [ ! -e "$RD/wl12xx-diag.ko" ] && [ ! -e "$RD/state" ] && [ -x "$RD/pick" ] && menu | grep -q "^radio     : on"'
o=$(menu 4); cp -p "$ROOTFS/$WLKO" "$F/$WLKO"
check 'phase1 off: XM voice plugins back under their names' 'xm_stock && menu | grep -q "^xmvoice   : off"'
check 'phase1 off: meters link removed' '[ ! -e "$ML" ] && [ ! -L "$ML" ] && menu | grep -q "^meters    : off"'

# something else at the meters path (another tool): never touched, phase 1 still on, warned
mkdir "$ML"; : > "$ML/theirs"
o=$(menu 3)
check 'meters foreign: phase 1 on anyway, folder untouched, warned' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: meters skipped (foreign)" && [ -d "$ML" ] && [ ! -L "$ML" ] && [ -f "$ML/theirs" ]'
o=$(menu 4)
check 'meters foreign: phase 1 off, folder untouched' 'echo "$o" | grep -q "^Phase 1 off" && [ -f "$ML/theirs" ]'
rm -rf "$ML"
# a link to somewhere else is foreign too
ln -s /elsewhere "$ML"
o=$(menu 3)
check 'meters foreign link: left alone' 'echo "$o" | grep -q "WARN: meters skipped (foreign)" && [ "$(readlink "$ML")" = /elsewhere ]'
o=$(menu 4); rm -f "$ML"
# an MMUI library that is not the pinned stock file (another firmware or tool): not edited, phase 1 still on, warned
echo x >> "$NR"; cp -p "$NR" "$F.nr"
o=$(menu 3)
check 'noradio on another library: phase 1 on anyway, the file untouched, warned, no backup or record kept' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: noradio left as it was (off)" && cmp -s "$NR" "$F.nr" && [ ! -e "$F/data_persist/cmu-tune/backup/jci__mmui__uia__libjciuiasystem.so.orig" ] && [ ! -e "$F/data_persist/cmu-tune/applied/jci__mmui__uia__libjciuiasystem.so.rec" ] && ! ls "$F/jci/mmui/uia" | grep -q cmutune'
o=$(menu 4)
check 'noradio on another library: phase 1 off, the file untouched' 'echo "$o" | grep -q "^Phase 1 off" && cmp -s "$NR" "$F.nr"'
cp -p "$ORIG/jci/mmui/uia/libjciuiasystem.so" "$NR"; rm -f "$F.nr"
# the edited library changed by another tool afterwards: foreign, left alone, never blocks phase 1
o=$(menu 3); echo y >> "$NR"; cp -p "$NR" "$F.nr"
o=$(menu 4)
check 'noradio foreign after install: phase 1 off, that file untouched' 'echo "$o" | grep -q "^Phase 1 off" && cmp -s "$NR" "$F.nr" && menu | grep -q "^noradio   : foreign"'
cp -p "$ORIG/jci/mmui/uia/libjciuiasystem.so" "$NR"; rm -f "$F.nr" "$F/data_persist/cmu-tune/backup/jci__mmui__uia__libjciuiasystem.so.orig" "$F/data_persist/cmu-tune/applied/jci__mmui__uia__libjciuiasystem.so.rec"
# a CarPlay library whose second place does not hold the expected bytes (same size, other content): refused
# before anything is written, phase 1 still on
printf '\377' | dd of="$CPL" bs=1 seek=841628 count=1 conv=notrunc 2>/dev/null; cp -p "$CPL" "$F.cp"
o=$(menu 3)
check 'cpidle on another library: phase 1 on anyway, the file untouched, warned, nothing kept' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: cpidle left as it was (off)" && cmp -s "$CPL" "$F.cp" && [ ! -e "$F/data_persist/cmu-tune/backup/jci__carplay__blmjcicarplay.so.orig" ] && ! ls "$F/jci/carplay" | grep -q cmutune'
o=$(menu 4); cp -p "$ORIG/jci/carplay/blmjcicarplay.so" "$CPL"
# the edited CarPlay library without its record and backup: both places are reversed to rebuild the original
o=$(menu 3); mv "$F/data_persist/cmu-tune/backup/jci__carplay__blmjcicarplay.so.orig" "$F.cp.orig"; mv "$F/data_persist/cmu-tune/applied/jci__carplay__blmjcicarplay.so.rec" "$F.cp.rec"
o=$(menu 4)
check 'cpidle without a record: adopted (two places reversed), the stock library is back' 'echo "$o" | grep -q "^Phase 1 off" && cmp -s "$CPL" "$ORIG/jci/carplay/blmjcicarplay.so" && [ ! -e "$F/data_persist/cmu-tune/backup/jci__carplay__blmjcicarplay.so.orig" ]'
# a USB manager library of another firmware or tool (one byte inside the replaced function): refused before
# anything is written, phase 1 still on
printf '\377' | dd of="$UM" bs=1 seek=650376 count=1 conv=notrunc 2>/dev/null; cp -p "$UM" "$F.um"
o=$(menu 3)
check 'usbquiet on another library: phase 1 on anyway, the file untouched, warned, nothing kept' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: usbquiet left as it was (off)" && cmp -s "$UM" "$F.um" && [ ! -e "$F/data_persist/cmu-tune/backup/jci__usbmgr__svcjciusbmgr.so.orig" ] && ! ls "$F/jci/usbmgr" | grep -q cmutune'
o=$(menu 4); cp -p "$UMO" "$UM"; rm -f "$F.um"
# the edited USB manager without its record and backup (an older stick's REMOVE): all 46 rows reversed
o=$(menu 3); rm -f "$F/data_persist/cmu-tune/backup/jci__usbmgr__svcjciusbmgr.so.orig" "$F/data_persist/cmu-tune/applied/jci__usbmgr__svcjciusbmgr.so.rec"
o=$(menu 4)
check 'usbquiet without a record: adopted (46 rows reversed), the stock library is back, nothing kept' 'echo "$o" | grep -q "^Phase 1 off" && cmp -s "$UM" "$UMO" && [ ! -e "$F/data_persist/cmu-tune/backup/jci__usbmgr__svcjciusbmgr.so.orig" ] && [ ! -e "$F/data_persist/cmu-tune/applied/jci__usbmgr__svcjciusbmgr.so.rec" ]'
# an update from 1.2.10 or older (phase 1 on, the item unknown to it: the stock library, no record):
# off while phase 1 is on, turned on by the next install, and off again with phase 1
o=$(menu 3); cp -p "$UMO" "$UM"; rm -f "$F/data_persist/cmu-tune/backup/jci__usbmgr__svcjciusbmgr.so.orig" "$F/data_persist/cmu-tune/applied/jci__usbmgr__svcjciusbmgr.so.rec"
check 'usbquiet update: off while phase 1 is on' 'menu | grep -q "^usbquiet  : off" && menu | grep -q "^phase1    : on"'
o=$(menu 3)
check 'usbquiet update: turned on by the next install' '[ "$(m5 "$UM")" = "$(want /jci/usbmgr/svcjciusbmgr.so)" ] && menu | grep -q "^usbquiet  : on" && ! echo "$o" | grep -q "WARN: usbquiet"'
o=$(menu 4)
check 'usbquiet update: off with phase 1' 'cmp -s "$UM" "$UMO" && menu | grep -q "^usbquiet  : off"'
: > "$MARK"
printf x >> "$F$CAM"; cp "$F$CAM" "$F/badcam"
o=$(menu 3)
check 'camwarn: refuses foreign bytes without blocking phase 1' 'echo "$o" | grep -q "WARN: camwarn" && cmp -s "$F$CAM" "$F/badcam" && menu | grep -q "^phase1    : on"'
cp -p "$ROOTFS$CAM" "$F$CAM"
o=$(menu 3)
check 'camwarn: update applies one byte, retains mode and backup' \
    '[ "$(m5 "$F$CAM")" = c475542039598b5c0b9c598414577fe4 ] && [ "$(cmp -l "$F$CAM" "$ROOTFS$CAM" | wc -l)" = 1 ] && [ "$(stat -c %a "$F$CAM")" = "$(stat -c %a "$ROOTFS$CAM")" ] && cmp -s "$ROOTFS$CAM" "$F/data_persist/cmu-tune/backup/jci__nativegui__svcjcinativegui.so.orig" && menu | grep -q "^camwarn   : on"'
rm -f "$MARK"
o=$(menu 3)
check 'camwarn: reapply without marker restores banner' 'cmp -s "$F$CAM" "$ROOTFS$CAM"'
: > "$MARK"; o=$(menu 3); rm -f "$MARK"
camrec=$F/data_persist/cmu-tune/applied/jci__nativegui__svcjcinativegui.so.rec
rm -f "$camrec"
check 'camwarn: patch with only its backup left is still on' 'menu | grep -q "^camwarn   : on" && [ ! -e "$camrec" ]'
o=$(menu 3)
check 'camwarn: unmarked install with backup alone restores banner' 'cmp -s "$F$CAM" "$ROOTFS$CAM"'
: > "$MARK"; o=$(menu 3); rm -f "$MARK"
# A v1.6.18 REMOVE forgets the backup and record without restoring this target.
rm -f "$F/data_persist/cmu-tune/backup/jci__nativegui__svcjcinativegui.so.orig" \
      "$F/data_persist/cmu-tune/applied/jci__nativegui__svcjcinativegui.so.rec"
check 'camwarn: older REMOVE left the known patch' '[ "$(m5 "$F$CAM")" = c475542039598b5c0b9c598414577fe4 ]'
check 'camwarn: known patch with no backup is visible without writing' 'menu | grep -q "^camwarn   : on" && [ ! -e "$camrec" ]'
o=$(menu 3)
check 'camwarn: unmarked install restores unrecorded patch' 'cmp -s "$F$CAM" "$ROOTFS$CAM" && menu | grep -q "^camwarn   : off"'
o=$(menu 4)
# the edited library without its record and backup (an older stick's REMOVE deleted them and left the
# file): the original is rebuilt from the file, so off puts the stock library back
o=$(menu 3); rm -f "$F/data_persist/cmu-tune/backup/jci__mmui__uia__libjciuiasystem.so.orig" "$F/data_persist/cmu-tune/applied/jci__mmui__uia__libjciuiasystem.so.rec"
check 'noradio without a record: reads off although the file carries the edit' '[ "$(m5 "$NR")" = "$(want /jci/mmui/uia/libjciuiasystem.so)" ] && menu | grep -q "^noradio   : off"'
o=$(menu 4)
check 'noradio without a record: adopted, then the stock library is back and nothing is kept' 'echo "$o" | grep -q "^Phase 1 off" && cmp -s "$NR" "$ORIG/jci/mmui/uia/libjciuiasystem.so" && [ ! -e "$F/data_persist/cmu-tune/backup/jci__mmui__uia__libjciuiasystem.so.orig" ] && [ ! -e "$F/data_persist/cmu-tune/applied/jci__mmui__uia__libjciuiasystem.so.rec" ]'
# an XM voice plugin with other bytes (another firmware or tool): never renamed, phase 1 still on, warned
echo x >> "$XP/vui_plugin_xmaudio.so"
o=$(menu 3)
check 'xmvoice foreign: phase 1 on anyway, neither plugin renamed, warned' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: xmvoice skipped (foreign)" && [ -f "$XP/vui_plugin_satradio.so" ] && [ -f "$XP/vui_plugin_xmaudio.so" ] && [ ! -e "$XP/vui_plugin_satradio.cmutune-off" ]'
o=$(menu 4)
check 'xmvoice foreign: phase 1 off, files untouched' 'echo "$o" | grep -q "^Phase 1 off" && [ -f "$XP/vui_plugin_xmaudio.so" ] && [ ! -e "$XP/vui_plugin_xmaudio.cmutune-off" ]'
cp "$XR/vui_plugin_xmaudio.so" "$XP/vui_plugin_xmaudio.so"
# both names present (someone copied the plugin back): foreign, nothing is overwritten or removed
o=$(menu 3); cp "$XR/vui_plugin_satradio.so" "$XP/vui_plugin_satradio.so"
o=$(menu 4)
check 'xmvoice both names present: foreign, both files kept' 'echo "$o" | grep -q "^Phase 1 off" && [ -f "$XP/vui_plugin_satradio.so" ] && [ -f "$XP/vui_plugin_satradio.cmutune-off" ] && menu | grep -q "^xmvoice   : foreign"'
rm -f "$XP/vui_plugin_satradio.cmutune-off"
# one plugin renamed, the other not (as after a power cut between the two renames): mixed; the
# next install finishes it, off puts both back
check 'xmvoice half renamed: mixed' 'menu | grep -q "^xmvoice   : mixed"'
o=$(menu 3)
check 'xmvoice half renamed: the next install finishes it' 'xm_hidden && ! echo "$o" | grep -q "WARN: xmvoice"'
o=$(menu 4)
check 'xmvoice: off puts both back' 'xm_stock'
# an install from before the item existed (plugins under their stock names, phase 1 on): the next install renames them
o=$(menu 3); for n in satradio xmaudio; do mv "$XP/vui_plugin_$n.cmutune-off" "$XP/vui_plugin_$n.so"; done
check 'xmvoice update: off while phase 1 is on' 'menu | grep -q "^xmvoice   : off" && menu | grep -q "^phase1    : on"'
o=$(menu 3)
check 'xmvoice update: turned on by the next install' 'xm_hidden && menu | grep -q "^xmvoice   : on"'
o=$(menu 4)
# an update replaces the app folder in one piece; learned values stay
o=$(menu 3); echo 'k_rpm_per_kmh 25.0 brk_g_per_count 0.002' > "$F/data_persist/cmu-tune/meters-state.txt"
: > "$F$MT/js/stale-from-old-version.js"
o=$(menu 3)
check 'meters update: old files gone, state kept, link on' '[ ! -f "$F$MT/js/stale-from-old-version.js" ] && [ -f "$F$MT/js/cmumetersHook.js" ] && [ -f "$F/data_persist/cmu-tune/meters-state.txt" ] && [ ! -d "$F/data_persist/cmu-tune/meters.old" ] && [ "$(readlink "$ML")" = "$MT" ]'
# an update interrupted between its two renames: the next run (or boot) puts a folder back
mv "$F/data_persist/cmu-tune/meters" "$F/data_persist/cmu-tune/meters.old"; cp -r "$PKG/meters" "$F/data_persist/cmu-tune/meters.new"; : > "$F/data_persist/cmu-tune/meters.new/.complete"
o=$(menu 3)
check 'meters interrupted swap: recovered by the next install' '[ -f "$F$MT/js/cmumetersHook.js" ] && [ ! -d "$F/data_persist/cmu-tune/meters.new" ] && [ ! -d "$F/data_persist/cmu-tune/meters.old" ]'
mv "$F/data_persist/cmu-tune/meters" "$F/data_persist/cmu-tune/meters.old"
( . "$PKG/lib.sh"; meters_recover ) > /dev/null
check 'meters interrupted swap, incomplete new copy: old one put back' '[ -f "$F$MT/js/cmumetersHook.js" ] && [ ! -d "$F/data_persist/cmu-tune/meters.old" ]'
o=$(menu 4)
check 'meters: off again' '[ ! -L "$ML" ]'

# systemApp.js changed by another tool BEFORE install: edited on the car, the recipe goes on top
# of that version, and off brings exactly that version back
printf '// other tool\n' >> "$F/jci/gui/apps/system/js/systemApp.js"; cp -p "$F/jci/gui/apps/system/js/systemApp.js" "$F.sa"
o=$(menu 3)
check 'menus on a changed file: recipe applied on top' 'echo "$o" | grep -q "^Phase 1 on" && ! echo "$o" | grep -q "WARN: menus" && grep -q "cmutuneHidden" "$F/jci/gui/apps/system/js/systemApp.js" && tail -n 1 "$F/jci/gui/apps/system/js/systemApp.js" | grep -q "other tool"'
o=$(menu 4)
check 'menus on a changed file: off brings that version back' 'echo "$o" | grep -q "^Phase 1 off" && cmp -s "$F.sa" "$F/jci/gui/apps/system/js/systemApp.js" && same jci/sm/sm.conf'
cp -p "$ORIG/jci/gui/apps/system/js/systemApp.js" "$F/jci/gui/apps/system/js/systemApp.js"; rm -f "$F.sa"

# systemApp.js changed by another tool AFTER install: foreign, left alone, never blocks phase 1
o=$(menu 3); printf '// later tool\n' >> "$F/jci/gui/apps/system/js/systemApp.js"; cp -p "$F/jci/gui/apps/system/js/systemApp.js" "$F.sa"
o=$(menu 4)
check 'menus foreign: phase 1 off, that file untouched' 'echo "$o" | grep -q "^Phase 1 off" && cmp -s "$F.sa" "$F/jci/gui/apps/system/js/systemApp.js" && same jci/sm/sm.conf'
o=$(menu 3)
check 'menus foreign: phase 1 on anyway, file untouched, warned' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: menus skipped (foreign)" && cmp -s "$F.sa" "$F/jci/gui/apps/system/js/systemApp.js"'
check 'menus foreign: the other optional item still applied' '[ "$(m5 "$F/jci/opera/opera_home/opera.ini")" = "$(want /jci/opera/opera_home/opera.ini)" ]'
o=$(menu 4)
cp -p "$ORIG/jci/gui/apps/system/js/systemApp.js" "$F/jci/gui/apps/system/js/systemApp.js"; rm -f "$F.sa" "$F"/data_persist/cmu-tune/applied/jci__gui__apps__system__js__systemApp.js.rec

# Fail the second probe swap and the fade swap after successful prechecks.
chmod 555 "$F/jci/gui/common/transitions/js"
o=$(menu 3)
chmod 755 "$F/jci/gui/common/transitions/js"
check 'UI item write failure restores all three originals' 'same jci/gui/framework/js/GuiFramework.js && same jci/gui/common/transitions/js/Transitions.js && same jci/gui/common/transitions/js/TransitionsGen.js'
check 'UI item write failures reported individually' 'echo "$o" | grep -q "WARN: uiprobe" && echo "$o" | grep -q "WARN: aafade"'
o=$(menu 4)

# systemApp.js cannot be replaced (directory read-only): phase 1 on, menus put back, warned
chmod 555 "$F/jci/gui/apps/system/js"
o=$(menu 3)
chmod 755 "$F/jci/gui/apps/system/js"
check 'menus swap fails: phase 1 on anyway, file original, warned' 'echo "$o" | grep -q "^Phase 1 on" && echo "$o" | grep -q "WARN: menus left as it was (off)" && same jci/gui/apps/system/js/systemApp.js'
o=$(menu 4)
check 'phase1 off: label' '[ "$(cat "$F/data_persist/cmu-tune/state")" = stock ]'
check 'phase1 off: version record removed' '[ ! -f "$F/data_persist/cmu-tune/installed-version" ]'

# ---- failure paths: phase 1 is all or nothing, and the output says what happened ----
P1FILES='jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf'
all_orig() { for p in $P1FILES; do same "$p" || return 1; done; }
PROB=$F/data_persist/cmu-tune/probation

# broken last recipe: refused by the precheck before any file changes
cp -p "$PKG/recipes/websockets.txt" "$F.ws"; printf 'sub\t-\t-\tno such text\tx\n' >> "$PKG/recipes/websockets.txt"
o=$(menu 3)
check 'bad last recipe: refused, all original' 'echo "$o" | grep -q "recipe websockets.txt does not fit /jci/gui/framework/js/Websockets.js; nothing done" && all_orig && [ ! -f "$PROB" ]'
cp -p "$F.ws" "$PKG/recipes/websockets.txt"; rm -f "$F.ws"

# last file cannot be replaced (directory read-only): the first two are put back
chmod 555 "$F/jci/gui/framework/js"
o=$(menu 3)
chmod 755 "$F/jci/gui/framework/js"
check 'swap fails on file 3: earlier files put back' 'echo "$o" | grep -q "every file is original again" && all_orig && [ ! -f "$PROB" ]'
check 'swap fails on file 3: state off' '[ "$(menu | grep "^phase1")" = "phase1    : off" ]'
mkdir -p "$F/data_persist/cmu-tune/applied"; printf '%s\n' "$(m5 "$F/jci/sm/sm.conf")" "0123 4567" > "$F/data_persist/cmu-tune/applied/jci__sm__sm.conf.rec"
o=$(menu 4)
printf '%s\n' "$(m5 "$F/jci/opera/opera_home/opera.ini")" "0123 4567" > "$F/data_persist/cmu-tune/applied/jci__opera__opera_home__opera.ini.rec"
check 'stale optional record planted' '[ -f "$F/data_persist/cmu-tune/applied/jci__opera__opera_home__opera.ini.rec" ]'
o=$(menu 4)
check 'stale optional record: cleared by phase1 off too' '[ ! -f "$F/data_persist/cmu-tune/applied/jci__opera__opera_home__opera.ini.rec" ]'
check 'stale record from an interrupted run: cleared by phase1 off' '[ ! -f "$F/data_persist/cmu-tune/applied/jci__sm__sm.conf.rec" ] && echo "$o" | grep -q "phase1: already off"'
check 'swap fails on file 3: no record or backup left' '[ -z "$(ls "$F"/data_persist/cmu-tune/applied/jci__sm__* "$F"/data_persist/cmu-tune/backup/jci__sm__* 2>/dev/null)" ]'

# another tool edits sm_WCP.conf while it is staged (stub sync, first call only): not overwritten
mkdir -p "$F.cs"; cat > "$F.cs/sync" <<CS
#!/bin/sh
[ -f "$F.cs/done" ] && exit 0
case "\$(ls "$F/jci/sm/" 2>/dev/null)" in *sm_WCP.conf.cmutune-new*) echo '# other tool' >> "$F/jci/sm/sm_WCP.conf"; : > "$F.cs/done";; esac
exit 0
CS
chmod +x "$F.cs/sync"; cp -p "$F/jci/sm/sm_WCP.conf" "$F.wcp"
if [ "$(PATH=$F.cs:$PATH "$SHELL_BIN" -c 'command -v sync')" != "$F.cs/sync" ]; then
    # The host BusyBox runs sync inside the shell, where no PATH stub can see it; this case is
    # checked by the sh and car runs of this file (release.sh runs all three).
    echo "note concurrent edit: checked in the sh and car runs; $SHELL_BIN runs sync inside the shell"
else
o=$(PATH=$F.cs:$PATH menu 3)
check 'concurrent edit: kept, ours put back, not called original' 'echo "$o" | grep -q "concurrent edit: /jci/sm/sm_WCP.conf" && echo "$o" | grep -q "could not put every file back (state foreign)" && grep -q "^# other tool" "$F/jci/sm/sm_WCP.conf" && same jci/sm/sm.conf && same jci/gui/framework/js/Websockets.js && [ -f "$PROB" ]'
rm -f "$PROB"
fi
cp -p "$F.wcp" "$F/jci/sm/sm_WCP.conf"; rm -rf "$F.cs" "$F.wcp"

# retry from mixed (sm.conf already ours) and file 3 fails: the whole item ends original
BK=$F/data_persist/cmu-tune/backup; mkdir -p "$BK"
cp -p "$ORIG/jci/sm/sm.conf" "$BK/jci__sm__sm.conf.orig"; cp -p "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"
chmod 555 "$F/jci/gui/framework/js"; o=$(menu 3); chmod 755 "$F/jci/gui/framework/js"
check 'mixed retry fails: all original, probation cleared' 'echo "$o" | grep -q "every file is original again" && all_orig && [ ! -f "$PROB" ]'
# an old (0.1.x-0.3.0) install whose backup is gone: our old file cannot be proven, so it is
# foreign and nothing is touched (never treated as an original to edit on top of)
cp -p "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"; rm -f "$BK/jci__sm__sm.conf.orig"; cp -p "$ORIG/jci/sm/sm.conf" "$F.bk"
o=$(menu 3)
check 'old install, no backup: refused as changed by another tool' 'echo "$o" | grep -q "changed by another tool" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ] && [ ! -f "$PROB" ]'
mv "$F.bk" "$BK/jci__sm__sm.conf.orig"; o=$(menu 4)
check 'old install, backup back: phase1 off recovers' 'all_orig && [ ! -f "$PROB" ]'

# installed sm.conf edited by another tool afterwards: foreign, on and off both refused
o=$(menu 3); cp -p "$F/jci/sm/sm.conf" "$F.ours"; echo '# other' >> "$F/jci/sm/sm.conf"
o=$(menu 3)
check 'foreign after install: on refused' 'echo "$o" | grep -q "changed by another tool"'
o=$(menu 4)
check 'foreign after install: off refused, file kept' 'echo "$o" | grep -q "changed by another tool" && grep -q "^# other" "$F/jci/sm/sm.conf"'
cp -p "$F.ours" "$F/jci/sm/sm.conf"; rm -f "$F.ours"; o=$(menu 4)
check 'foreign after install: our file back, off works' 'all_orig'

# phase 1 on, console line restored by hand, retry fails at the console: label back to stock
o=$(menu 3); cp -p "$ORIG/data/log/syslog-ng.conf" "$F/data/log/syslog-ng.conf"
chmod 555 "$F/data/log"; o=$(menu 3); chmod 755 "$F/data/log"
check 'retry fails at console: services original, label stock' 'all_orig && [ ! -f "$PROB" ] && [ "$(cat "$F/data_persist/cmu-tune/state")" = stock ]'

# mixed retry with a broken later recipe -> refused before any change;
# whatever the path, probation is disarmed only when every file reads back original
cp -p "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"; cp -p "$ORIG/jci/sm/sm.conf" "$BK/jci__sm__sm.conf.orig"
cp -p "$PKG/recipes/websockets.txt" "$F.ws"; printf 'sub\t-\t-\tno such text\tx\n' >> "$PKG/recipes/websockets.txt"
echo 0 > "$PROB"; o=$(menu 3)
cp -p "$F.ws" "$PKG/recipes/websockets.txt"; rm -f "$F.ws"
check 'mixed + refused early: probation kept, label not reset' '[ -f "$PROB" ] && [ "$(menu | grep "^phase1")" = "phase1    : mixed" ]'
o=$(menu 4); rm -f "$PROB"
check 'mixed + refused early: phase1 off recovers' 'all_orig'

# syslog-ng.conf in an unexpected shape: refused before the service files change
cp -p "$F/data/log/syslog-ng.conf" "$F.sl"; echo '  destination(d_dummy);' >> "$F/data/log/syslog-ng.conf"
o=$(menu 3)
check 'syslog shape: refused, services untouched' 'echo "$o" | grep -q "unexpected shape; nothing done" && same jci/sm/sm.conf && same jci/sm/sm_WCP.conf && same jci/gui/framework/js/Websockets.js && [ ! -f "$PROB" ]'
cp -p "$F.sl" "$F/data/log/syslog-ng.conf"; rm -f "$F.sl"

# console edit fails after the services changed: services put back, told nothing changed
chmod 555 "$F/data/log"
o=$(menu 3)
chmod 755 "$F/data/log"
check 'console fails late: services put back' 'echo "$o" | grep -q "phase1 not turned on; every file is original again" && all_orig && [ ! -f "$PROB" ]'
check 'console fails late: no success line' '! echo "$o" | grep -q "^Phase 1 on"'

# mixed (left by an interrupted run): shown as mixed, phase1 off restores everything
cp -p "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"; mkdir -p "$F/data_persist/cmu-tune/backup"
cp -p "$ORIG/jci/sm/sm.conf" "$F/data_persist/cmu-tune/backup/jci__sm__sm.conf.orig"
check 'mixed: reported' '[ "$(menu | grep "^phase1")" = "phase1    : mixed" ]'
o=$(menu 4)
check 'mixed: phase1 off restores all' 'echo "$o" | grep -q "^Phase 1 off" && all_orig'

# phase1 off with the console line edited by someone else: services restored, warning only
o=$(menu 3)
echo '  destination(d_dummy);' >> "$F/data/log/syslog-ng.conf"
cp -p "$F/data/log/syslog-ng.conf" "$F.sl"
o=$(menu 4)
check 'off with foreign console: services original' 'same jci/sm/sm.conf && same jci/sm/sm_WCP.conf && same jci/gui/framework/js/Websockets.js && [ ! -f "$PROB" ]'
check 'off with foreign console: warned, line kept' 'echo "$o" | grep -q "WARN: syslog console line left quiet" && echo "$o" | grep -q "^Phase 1 off" && cmp -s "$F.sl" "$F/data/log/syslog-ng.conf"'
cp -p "$ORIG/data/log/syslog-ng.conf" "$F/data/log/syslog-ng.conf"; rm -f "$F.sl" "$F/data_persist/cmu-tune/backup/syslog-ng.conf.orig"

# sm.conf of a shape the editor does not accept (no final newline): nothing may change
printf ' ' >> "$F/jci/sm/sm.conf"
o=$(menu 3)
check 'unsupported shape: refused' 'echo "$o" | grep -q "recipe phase1.sm does not fit /jci/sm/sm.conf; nothing done"'
check 'unsupported shape: Websockets.js untouched' 'same jci/gui/framework/js/Websockets.js'
check 'unsupported shape: syslog untouched' 'same data/log/syslog-ng.conf'
cp -p "$ORIG/jci/sm/sm.conf" "$F/jci/sm/sm.conf"

# sm.conf already changed by another tool before install (e.g. a touch mod variant): the recipe
# is applied to that file on the car, and off returns exactly that file
sed 's#<service type="process" name="kapture"#<!-- other tool --><service type="process" name="kapture"#' "$ORIG/jci/sm/sm.conf" > "$F/jci/sm/sm.conf"
cp -p "$F/jci/sm/sm.conf" "$F.var"
o=$(menu 3)
check 'variant sm.conf: phase 1 on, edited on the car' 'echo "$o" | grep -q "^Phase 1 on" && grep -q "other tool --><service type=\"process\" name=\"kapture\" path=\"/jci/jci\" autorun=\"no\"" "$F/jci/sm/sm.conf"'
o=$(menu 4)
check 'variant sm.conf: off returns that file' 'cmp -s "$F.var" "$F/jci/sm/sm.conf"'
cp -p "$ORIG/jci/sm/sm.conf" "$F/jci/sm/sm.conf"; rm -f "$F.var"

# firmware mismatch
sed -i 's/74.00.324/74.00.331/' "$F/jci/version.ini"
o=$(menu 3)
check 'firmware mismatch: refused' 'echo "$o" | grep -q "firmware is not NA 74.00.324A"'
check 'firmware mismatch: sm.conf untouched' 'same jci/sm/sm.conf'
cp "$VERSION_INI" "$F/jci/version.ini"

# The large procfs fixture uses the packaged profiler and the same shell as this suite.
checkv 'profiler: batched process sweeps' 'TEST_SHELL=$SHELL_BIN sh "$REPO/tests/profiler_sweeps_test.sh" "$PKG/profiler.sh" > "$F/profiler-sweeps.log" 2>&1' 'cat "$F/profiler-sweeps.log"'

# profiler run (no waiting in the fixture); boot records of earlier boots are gzipped
L=$F/data_persist/cmu-tune/logs
echo 10 > "$F/data_persist/cmu-tune/bootcount"
# does not compress much (about 460 KB gzipped): bigger than the over-budget check's budget below,
# which counts three of this boot's records, and these hold the host's ps and top (86 KB under
# host BusyBox, whose ps lists every host process: with 150000 bytes the whole set was under that
# budget and nothing was deleted); below the profiler's default 1.5 MB budget of the first run
head -c 450000 /dev/urandom | base64 > "$L/boot-0003-aaaa0003.txt"
for n in 5 10; do i=0; while [ "$i" -lt 200 ]; do echo "boot $n line $i"; i=$((i + 1)); done > "$L/boot-00$(printf '%02d' $n)-aaaa00$(printf '%02d' $n).txt"; done
mkdir -p "$F/orig-boots"; cp "$L"/boot-*.txt "$F/orig-boots/"
CMUTUNE_POLL_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/profiler.sh"
log=$(ls "$F"/data_persist/cmu-tune/logs/boot-*.txt 2>/dev/null | head -1)
check 'profiler: wrote a boot log' '[ -n "$log" ] && grep -q "^schema=1" "$log" && grep -q "^state=stock" "$log" && grep -q "^snapshot_uptime=123.45" "$log"'
# the earlier lines keep their places and formats; the new ones only add lines
check 'profiler: header lines and sections as before' '[ "$(head -n 5 "$log" | tr "\n" " ")" = "schema=1 boot=11 boot_id=01234567 state=stock profiler_start=123.45 " ] && [ "$(grep "^--- " "$log" | tr "\n" "|")" = "--- meminfo|--- free|--- rss_kb pid name|--- cpu_ticks pid comm utime stime|--- interrupts|--- smp_affinity irq mask|--- smctl|--- smevents|" ] && [ "$(grep -n -e "^snapshot_uptime=" -e "^loadavg=" -e "^--- meminfo" "$log" | cut -d: -f2 | cut -c1-8 | tr "\n" " ")" = "snapshot loadavg= --- memi " ]'
check 'profiler: no polled milestones, one line says where they are' '! grep -q "^milestone " "$log" && [ "$(grep -c "^milestones=smevents$" "$log")" = 1 ]'
# no /proc/stat and no stock logs in this fixture: said so, nothing else breaks
check 'profiler: per-core CPU unavailable is said three times' '[ "$(grep -Ec "^cpu_stat (start|mid|snapshot) 123.45 unavailable$" "$log")" = 3 ]'
check 'profiler: own CPU at three points' '(for p in before_snapshot after_snapshot end; do grep -Eq "^self_cpu $p [0-9.]+ utime=[0-9]+ stime=[0-9]+ cutime=[0-9]+ cstime=[0-9]+$" "$log" || exit 1; done)'
check 'profiler: no stock running log: not found' 'grep -Eq "^oem_scan=0 archives clock_minus_uptime=-?[0-9]+$" "$log" && grep -qx "oem_acc_on=not_found" "$log" && grep -qx "oem_aa_connected=not_found" "$log"'
gz_same() { [ -f "$L/$1.gz" ] && [ ! -e "$L/$1" ] && gzip -dc "$L/$1.gz" | cmp -s - "$F/orig-boots/$1"; }
check 'profiler: earlier boot records gzipped (same bytes), this boot plain, no temp file' 'gz_same boot-0003-aaaa0003.txt && gz_same boot-0005-aaaa0005.txt && gz_same boot-0010-aaaa0010.txt && [ "$log" = "$L/boot-0011-01234567.txt" ] && ! ls "$L" | grep -q tmp'
# over the budget the oldest records go; this boot's stays even alone over it
sz() { wc -c < "$1" | tr -d ' '; }
budget=$(( $(sz "$L/boot-0005-aaaa0005.txt.gz") + $(sz "$L/boot-0010-aaaa0010.txt.gz") + 3 * $(sz "$log") ))
CMUTUNE_BOOT_BUDGET=$budget CMUTUNE_POLL_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/profiler.sh"
check 'profiler: over the budget the oldest record is deleted first' '[ ! -e "$L/boot-0003-aaaa0003.txt.gz" ] && [ -f "$L/boot-0005-aaaa0005.txt.gz" ] && [ -f "$L/boot-0010-aaaa0010.txt.gz" ] && [ -f "$L/boot-0011-01234567.txt.gz" ] && [ -f "$L/boot-0012-01234567.txt" ]'
CMUTUNE_BOOT_BUDGET=1 CMUTUNE_POLL_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/profiler.sh"
check 'profiler: this boot record stays even over the budget' '[ "$(ls "$L" | grep -c "^boot-")" = 1 ] && [ -f "$L/boot-0013-01234567.txt" ]'
# a mark at boot is left from a cut-off SAVE LOGS (it cannot run before the profiler): removed
: > "$L/.saving"; : > "$L/boot-0008-aaaa0008.txt.gz.tmp.4242"; printf 'boot 9\n' > "$L/boot-0009-aaaa0009.txt"
CMUTUNE_POLL_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/profiler.sh"
check 'profiler: a left-over SAVE LOGS mark and gzip temp file are removed at boot' '[ ! -e "$L/.saving" ] && [ ! -e "$L/boot-0008-aaaa0008.txt.gz.tmp.4242" ] && [ -f "$L/boot-0009-aaaa0009.txt.gz" ] && [ -f "$L/boot-0013-01234567.txt.gz" ] && [ -f "$L/boot-0014-01234567.txt" ]'
rm -f "$L/boot-0009-aaaa0009.txt.gz"
# SAVE LOGS asks for the snapshot now (touch.sh, a file in /tmp): taken at once instead of at
# SNAP_AT, marked so the boot can be left out of the 180 s comparisons, the request consumed.
# Its own root, so the boot count and records of this fixture stay as they are.
R=$F.req; mkdir -p "$R/proc/sys/kernel/random" "$R/data_persist/cmu-tune/logs" "$R/tmp"
cp "$F/proc/uptime" "$F/proc/loadavg" "$F/proc/meminfo" "$R/proc/"; cp "$F/proc/sys/kernel/random/boot_id" "$R/proc/sys/kernel/random/"
cp "$F/data_persist/cmu-tune/profiler.sh" "$R/data_persist/cmu-tune/"; : > "$R/tmp/cmutune-snap-now"
CMUTUNE_ROOT=$R CMUTUNE_POLL_END=0 CMUTUNE_CPU_AT=100000 CMUTUNE_SNAP_AT=100000 timeout 60 "$SHELL_BIN" "$R/data_persist/cmu-tune/profiler.sh"; rr=$?
check 'profiler: a SAVE LOGS request: the snapshot at once, marked save_logs, the request consumed' '[ "$rr" = 0 ] && grep -qx "snapshot_reason=save_logs" "$R"/data_persist/cmu-tune/logs/boot-0001-01234567.txt && [ ! -e "$R/tmp/cmutune-snap-now" ]'
l=$(ls "$L"/boot-*.txt | tail -n 1)   # this fixture's latest record (the first one is gzipped by now)
check 'profiler: a snapshot at SNAP_AT has no reason line' 'grep -q "^snapshot_uptime=" "$l" && ! grep -q "^snapshot_reason=" "$l"'
rm -rf "$R"
# SAVE LOGS starting while the profiler gzips (a stub nice makes its mark): that gzip finishes,
# nothing more is gzipped or deleted
mkdir -p "$F/stub"; printf '#!/bin/sh\n[ "$3" != gzip ] || : > "%s/.saving"\nPATH=%s exec nice "$@"\n' "$L" "$PATH" > "$F/stub/nice"; chmod +x "$F/stub/nice"
if [ "$(PATH=$F/stub:$PATH "$SHELL_BIN" -c 'command -v nice')" = "$F/stub/nice" ]; then
    printf 'boot 12\n' > "$L/boot-0012-aaaa0012.txt"
    PATH=$F/stub:$PATH CMUTUNE_BOOT_BUDGET=1 CMUTUNE_POLL_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/profiler.sh"
    check 'profiler: SAVE LOGS starting: the gzip under way ends, nothing more is gzipped or deleted' '[ -f "$L/boot-0012-aaaa0012.txt.gz" ] && [ -f "$L/boot-0013-01234567.txt.gz" ] && [ -f "$L/boot-0014-01234567.txt" ] && [ -f "$L/boot-0015-01234567.txt" ] && [ -e "$L/.saving" ] && ! ls "$L" | grep -q tmp'
    rm -f "$L/.saving" "$L/boot-0012-aaaa0012.txt.gz" "$L/boot-0015-01234567.txt"
else
    echo 'skip profiler-meets-SAVE-LOGS check (this shell has a built-in nice)'
fi
rm -rf "$F/stub"

# SAVE LOGS: a new folder per save; closed logs deleted from the CMU only once their copies match
USB_LOGS=$(dirname "$PKG")/cmutune-logs
printf 'old boot\n' | gzip > "$L/boot-0002-aaaa0002.txt.gz"
printf 'live meters\n' > "$L/meters.txt"; printf 'live slip\n' > "$L/meters.txt.slip"; printf 'live ds\n' > "$L/meters.txt.ds"
printf 'seg 1\n' | gzip > "$L/meters.txt.000001.gz"; printf 'seg 2\n' > "$L/meters.txt.000002"
printf 'ds 7\n' | gzip > "$L/meters.txt.ds.000007.gz"; printf 'old 0.7.6\n' > "$L/meters.txt.slip.1"; printf 'old 0.7.6\n' > "$L/meters.txt.1"; printf 'old 0.7.6 ds\n' > "$L/meters.txt.ds.1"
printf 'x' > "$L/meters.txt.000003.gz.tmp.999999"; : > "$L/meters.txt.000003.gz.busy.999999"   # a stopped gzip: not copied, not waited for
printf 'touch_confirmed\n' > "$L/ui-confirm.txt"
# a rollback record the touch screen moved to seen/ although its USB copy had failed (before
# v1.6.3 it moved them whatever the copy did: Codex survey 2026-11-22 item 3)
mkdir -p "$L/seen"; printf 'result=restored\n' > "$L/seen/rollback-9.txt"
cp -r "$L" "$F/orig-logs"
printf 'VEHICLE_TYPE=J03 GPS=LEGACY\n' > "$F/data_persist/vehicleType.txt"   # made-up content; lds_AntennaType.txt is left missing
# the stock vehicle database (SMDB layout of cmumetersd.c), made-up values; it also holds a position
mkdir -p "$F/dev/shm"
python3 -I - "$F/dev/shm/smdb_vdm_vdt_current_data" <<'EOF'
import struct, sys
ents = [('VehicleSpeed', 1, 5), ('LatitudeByGPS', 1, 4242), ('PAD_LVLCnt_FL', 3, b'\x01\x02\x03\x04'),
        ('Battery_StateOfCharge', 1, 254), ('Headlight_OutputControl', 1, -2), ('Fpadunit_F', 1, 7)]
base = 16 + 16 * len(ents); names = b''; noff = []
for k, t, v in ents: noff.append(base + len(names)); names += k.encode() + b'\0'
doff = (base + len(names) + 3) & ~3; data = b''; recs = b''
for (k, t, v), no in zip(ents, noff):
    raw = struct.pack('<i', v) if t == 1 else v
    if k == 'Fpadunit_F': recs += struct.pack('<4I', no, len(raw), t, 0); continue   # no data yet: offset 0
    recs += struct.pack('<4I', no, len(raw), t, doff + len(data)); data += raw
body = names + b'\0' * (doff - base - len(names)) + data
open(sys.argv[1], 'wb').write(struct.pack('<4I', 16 + len(recs) + len(body), len(ents), 0, 0) + recs + body)
EOF
o=$(menu 5)
S1=$USB_LOGS/save-001
check 'export: GPS receiver info saved (the vehicle-type file, a missing file noted, no bus tool in this fixture)' 'grep -q "^VEHICLE_TYPE=J03 GPS=LEGACY$" "$S1/gps-receiver.txt" && grep -A1 "^== /data_persist/lds_AntennaType.txt" "$S1/gps-receiver.txt" | grep -q "(not there)" && grep -q "^(no dbus-send)$" "$S1/gps-receiver.txt"'
SG=$S1/signals.txt
check 'export: signals.txt: both VBS methods noted (no bus tool here)' '[ "$(grep -A1 -e "^== com.jci.vbs.bcm GetIgnitionStatus$" -e "^== com.jci.vbs.navi GetHUDStatus$" "$SG" | grep -c "^(no dbus-send)$")" = 2 ]'
check 'export: signals.txt: only the asked database values (a binary as hex, a missing name and one without data yet said), not the position' '[ "$(sed -n "/^== smdb vdm_vdt_current_data$/,\$p" "$SG" | tr "\n" "|")" = "== smdb vdm_vdt_current_data|PAD_LVLCnt_FL hex 01020304|Battery_StateOfCharge 254|Headlight_OutputControl -2|PAD_LVLCnt_FR missing|PAD_LVLCnt_RL missing|PAD_LVLCnt_RR missing|Fpadunit_F missing|Fpadunit_R missing|FpadtotalFrnt missing|FpadtotalRear missing|BattTracSoc_Pc_Actl missing|Headlight_HiBeam_OutputStatus missing|RLS_Headlight_InputStatus missing|Oil_deteriorate_Level missing|" ] && ! grep -q -e Latitude -e VehicleSpeed -e 4242 "$SG"'
same_log() { cmp -s "$F/orig-logs/$1" "$S1/$1"; }
check 'export: every log copied to save-001 with status.txt' 'same_log meters.txt && same_log meters.txt.slip && same_log meters.txt.ds && same_log meters.txt.000001.gz && same_log meters.txt.000002 && same_log meters.txt.ds.000007.gz && same_log meters.txt.slip.1 && same_log boot-0002-aaaa0002.txt.gz && same_log boot-0014-01234567.txt && same_log ui-confirm.txt && [ -f "$S1/status.txt" ] && [ ! -e "$S1/meters.txt.000003.gz.tmp.999999" ] && [ ! -e "$S1/meters.txt.000003.gz.busy.999999" ]'
check 'export: a rollback record left in seen/ is saved too (seen/), then deleted from the CMU' 'same_log seen/rollback-9.txt && [ ! -e "$L/seen/rollback-9.txt" ]'
check 'export: verified closed logs deleted from the CMU' '[ ! -e "$L/meters.txt.000001.gz" ] && [ ! -e "$L/meters.txt.000002" ] && [ ! -e "$L/meters.txt.ds.000007.gz" ] && [ ! -e "$L/boot-0002-aaaa0002.txt.gz" ] && [ ! -e "$L/boot-0013-01234567.txt.gz" ]'
check 'export: live logs, the 0.7.6 .1 files (their writer may still run), this boot record and ui-confirm stay; the removed slip log (v1.6.13 and older) is deleted once copied; mark removed' '[ ! -e "$L/meters.txt.slip.1" ] && [ ! -e "$L/meters.txt.slip" ] && cmp -s "$L/meters.txt" "$F/orig-logs/meters.txt" && cmp -s "$L/meters.txt.ds" "$F/orig-logs/meters.txt.ds" && cmp -s "$L/meters.txt.1" "$F/orig-logs/meters.txt.1" && cmp -s "$L/meters.txt.ds.1" "$F/orig-logs/meters.txt.ds.1" && same_log meters.txt.1 && same_log meters.txt.ds.1 && [ -f "$L/boot-0014-01234567.txt" ] && [ -f "$L/ui-confirm.txt" ] && [ ! -e "$L/.saving" ]'
check 'export: says how many were copied and deleted' 'echo "$o" | grep -q "Copied 14 logs to USB.$" && echo "$o" | grep -q "Deleted 8 saved logs from the CMU.$"'
printf 'seg 4\n' | gzip > "$L/meters.txt.000004.gz"; printf 'more\n' >> "$L/meters.txt"
o=$(menu 5)
check 'export again: a new folder; the first save is not overwritten' '[ -f "$USB_LOGS/save-002/meters.txt.000004.gz" ] && [ ! -e "$L/meters.txt.000004.gz" ] && same_log meters.txt && [ ! -e "$S1/meters.txt.000004.gz" ] && cmp -s "$L/meters.txt" "$USB_LOGS/save-002/meters.txt"'
# another SAVE LOGS running (it holds the lock): refused, nothing deleted, its mark left alone
printf 'seg 8\n' | gzip > "$L/meters.txt.000008.gz"
exec 6> "$F/tmp/cmutune-save.lock"
flock -n 6 || { echo 'FAIL fixture cannot hold the SAVE LOGS lock'; exit 1; }
: > "$L/.saving"
o=$(menu 5 6>&-)
check 'export: a second SAVE LOGS at the same time is refused; nothing deleted, the mark stays' 'echo "$o" | grep -q "FAIL: another SAVE LOGS is running" && [ -f "$L/meters.txt.000008.gz" ] && [ -e "$L/.saving" ]'
exec 6>&-
rm -f "$L/.saving"
rm -f "$L/meters.txt.000008.gz"
# a gzip still running (its busy file names a live process): waited for, then given up; nothing deleted
printf 'seg 5\n' | gzip > "$L/meters.txt.000005.gz"
sleep 30 & busy=$!
: > "$L/meters.txt.000006.gz.busy.$busy"
o=$(CMUTUNE_SAVE_WAIT=1 menu 5)
kill "$busy" 2>/dev/null; wait "$busy" 2>/dev/null; rm -f "$L/meters.txt.000006.gz.busy.$busy"
check 'export: a gzip under way that does not end: FAIL, nothing deleted' 'echo "$o" | grep -q "FAIL: logs are being compressed" && ! echo "$o" | grep -q "Copied" && [ -f "$L/meters.txt.000005.gz" ] && [ ! -e "$L/.saving" ]'
# a copy that fails (as on a full USB): FAIL, nothing deleted, the save folder says it is incomplete
printf 'seg 6\n' > "$L/meters.txt.000006"; chmod 000 "$L/meters.txt.000006"
if [ -r "$L/meters.txt.000006" ]; then echo 'skip unreadable-log export check (running as root)'
else
    o=$(menu 5)
    last=$(ls -1d "$USB_LOGS"/save-* | tail -1)
    check 'export: a failed copy: FAIL, nothing deleted from the CMU' 'echo "$o" | grep -q "FAIL: copy failed: meters.txt.000006" && [ -f "$L/meters.txt.000005.gz" ] && [ -f "$L/meters.txt.000006" ] && [ -f "$last/INCOMPLETE.txt" ] && [ ! -e "$L/.saving" ]'
fi
chmod 644 "$L/meters.txt.000006"
# the stock methods at SAVE LOGS: an answer is kept; a service that never answers is given 5 s
mkdir -p "$F/usr/bin"
cat > "$F/usr/bin/dbus-send" <<EOF
#!/bin/sh
echo "\$*" >> "$F/ds.calls"
case "\$*" in *GetHUDStatus*) exec sleep 30;; esac
echo 'method return sender=:1.4 -> dest=:1.9 reply_serial=2'
echo '   byte 4'
EOF
chmod +x "$F/usr/bin/dbus-send"
t0=$(date +%s); o=$(menu 5); t1=$(date +%s)
SG=$(ls -1d "$USB_LOGS"/save-* | tail -1)/signals.txt
check 'export: VBS methods asked on the service bus, an answer kept' 'grep -qx -- "--address=unix:path=/tmp/dbus_service_socket --dest=com.jci.vbs.bcm --type=method_call --print-reply --reply-timeout=3000 /com/jci/vbs/bcm com.jci.vbs.bcm.GetIgnitionStatus" "$F/ds.calls" && grep -A2 "^== com.jci.vbs.bcm GetIgnitionStatus$" "$SG" | grep -qx "   byte 4"'
check 'export: a method that never answers is stopped after 5 s, the save goes on' 'grep -A1 "^== com.jci.vbs.navi GetHUDStatus$" "$SG" | tail -1 | grep -qx "== smdb vdm_vdt_current_data" && echo "$o" | grep -q "Copied [0-9]* logs to USB" && [ $((t1 - t0)) -ge 4 ] && [ $((t1 - t0)) -le 12 ]'
rm -f "$F/usr/bin/dbus-send" "$F/ds.calls"
rm -rf "$USB_LOGS" "$F/orig-logs" "$F/orig-boots"

o=$(menu 2)
check 'profiler off: stage_1 byte-identical' 'same jci/scripts/stage_1.sh'
check 'profiler off: logs kept' '[ -n "$(ls "$F"/data_persist/cmu-tune/logs/boot-*.txt 2>/dev/null)" ]'

# ---- installs by 0.1.x-0.3.0 (whole files, no records) and recipe updates ----
AP=$F/data_persist/cmu-tune/applied; BK=$F/data_persist/cmu-tune/backup; mkdir -p "$BK"
o=$(menu 1)   # profiler on (new engine), then make it look like an old install
legacy_install() {
    for p in jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js jci/scripts/stage_1.sh jci/gui/apps/system/js/systemApp.js jci/opera/opera_home/opera.ini; do
        cp -p "$ORIG/$p" "$BK/$(echo "$p" | sed 's#/#__#g').orig"
        cp -p "$ORACLE/$(basename "$p")" "$F/$p"
    done
    # what 0.1.x-0.3.0 wrote had no Meters hook line (v0.5.0 added it to the systemApp recipe) and
    # still the warning dialog (a later recipe put the logo in its place: a note line plus 7 copied lines)
    awk '/cmu-tune: the "IntroAnimation" logo screen instead of the warning dialog/ {print "            \"template\" : \"Dialog3Tmplt\","; skip = 7; next}
        skip {skip--; next} !/apps\/_cmumeters\/js\/cmumetersHook\.js|=== "hdtrafficimage"\) continue;  \/\/ cmu-tune/' "$ORACLE/systemApp.js" > "$F/jci/gui/apps/system/js/systemApp.js"
    rm -rf "$AP"
}
legacy_install
# 0.1.x-0.3.0 did not touch the wrap targets (List2Ctrl.js, MainMenuCtrl.js), so an old install
# leaves phase1 mixed: the old targets ours, those two still stock (recoverable: menu 1 installs them)
check 'old install: recognised (old targets on, the wrap targets still stock)' 'menu | grep -q "^phase1    : mixed" && menu | grep -q "^menus     : on" && menu | grep -q "^profiler  : on"'
o=$(menu 3)
check 'old install, phase1 on again: records written, files unchanged' '[ -f "$AP/jci__sm__sm.conf.rec" ] && [ -f "$AP/jci__gui__apps__system__js__systemApp.js.rec" ] && [ -f "$AP/jci__gui__common__controls__List2__js__List2Ctrl.js.rec" ] && [ -f "$AP/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ] && [ "$(m5 "$F/jci/gui/common/controls/List2/js/List2Ctrl.js")" = "$(want /jci/gui/common/controls/List2/js/List2Ctrl.js)" ] && [ "$(head -n 1 "$AP/jci__sm__sm.conf.rec")" = "$(m5 "$ORIG/jci/sm/sm.conf")" ]'
o=$(menu 4)
check 'old install: off restores the originals' 'all_orig && same jci/gui/apps/system/js/systemApp.js && same jci/opera/opera_home/opera.ini'
legacy_install; o=$(menu 4)
check 'old install: off straight away also restores' 'all_orig && same jci/opera/opera_home/opera.ini'
# an old install that another tool changed afterwards: foreign, never taken as an original
legacy_install; echo phase1 > "$F/data_persist/cmu-tune/state"; echo '<!-- other tool -->' >> "$F/jci/sm/sm.conf"
check 'old install changed later: foreign' 'menu | grep -q "^phase1    : foreign"'
o=$(menu 3)
check 'old install changed later: on refused, original backup kept' 'echo "$o" | grep -q "changed by another tool" && cmp -s "$BK/jci__sm__sm.conf.orig" "$ORIG/jci/sm/sm.conf"'
cp -p "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"; o=$(menu 4)
check 'old install changed later: our file back, off restores' 'all_orig'

# an old release built from another sm.conf (not in legacy.txt): recognised through the runtime
# manifest it left on the car, which install_runtime keeps as legacy-manifest.txt
o=$(menu 4)
sed 's#</services>#<!-- variant -->\n</services>#' "$ORIG/jci/sm/sm.conf" > "$F.vo"
python3 -I "$REPO/tools/sm_optimize.py" "$F.vo" "$REPO/profiles/phase1.json" "$F.vn" >/dev/null 2>&1
cp "$F.vo" "$BK/jci__sm__sm.conf.orig"; cp "$F.vn" "$F/jci/sm/sm.conf"; rm -rf "$AP" "$F/data_persist/cmu-tune/legacy-manifest.txt"
printf '# item target original_md5 new_md5 payload\nphase1 /jci/sm/sm.conf %s %s sm.conf\n' "$(m5 "$F.vo")" "$(m5 "$F.vn")" > "$F/data_persist/cmu-tune/manifest.txt"
echo phase1 > "$F/data_persist/cmu-tune/state"
o=$(menu 3)
check 'old release from another baseline: kept its manifest, taken over' '[ -f "$F/data_persist/cmu-tune/legacy-manifest.txt" ] && cmp -s "$F.vn" "$F/jci/sm/sm.conf" && [ "$(head -n 1 "$AP/jci__sm__sm.conf.rec")" = "$(m5 "$F.vo")" ]'
o=$(menu 4)
check 'old release from another baseline: off returns its original' 'cmp -s "$F.vo" "$F/jci/sm/sm.conf"'
cp -p "$ORIG/jci/sm/sm.conf" "$F/jci/sm/sm.conf"; rm -f "$F.vo" "$F.vn" "$F/data_persist/cmu-tune/legacy-manifest.txt"

# a new recipe (an update): applied to the original, not on top of the old result
o=$(menu 3); cp -p "$PKG/recipes/opera.txt" "$F.op"
sed 's/Figure=16000/Figure=24000/' "$F.op" > "$PKG/recipes/opera.txt"
check 'recipe changed: still on until updated' 'menu | grep -q "^cache     : on" && grep -q "^Figure=16000$" "$F/jci/opera/opera_home/opera.ini"'
o=$(menu 3)
check 'recipe changed: phase1 on applies the new one' 'grep -q "^Figure=24000$" "$F/jci/opera/opera_home/opera.ini" && ! grep -q "Figure=16000" "$F/jci/opera/opera_home/opera.ini" && [ "$(wc -l < "$AP/jci__opera__opera_home__opera.ini.rec")" = 2 ]'
o=$(menu 4)
check 'recipe changed: off restores the original' 'same jci/opera/opera_home/opera.ini && all_orig'
cp -p "$F.op" "$PKG/recipes/opera.txt"; rm -f "$F.op"
o=$(menu 2)

# confirmation: fake ps lists the main UI (per poll, from a script file); fake usleep advances
# the fixture clock by 1 s per poll. Opera's PID comes from $STUB/opera.pids, one line per
# second from uptime 120 (last line repeats); an empty line means the UI is not running then.
STUB=$F.stub; mkdir -p "$STUB"; trap 'rm -rf "$F" "$ORIG" "$STUB"' EXIT
cat > "$STUB/ps" <<PS
#!/bin/sh
echo x >> "$STUB/ps.calls"
n=\$((\$(cut -d' ' -f1 "$F/proc/uptime" | cut -d. -f1) - 119))
pid=\$(sed -n "\${n}p" "$STUB/opera.pids"); [ \$n -le \$(wc -l < "$STUB/opera.pids") ] || pid=\$(tail -n 1 "$STUB/opera.pids")
echo '  266 cmu  0:01 {[SM]MainThread} /jci/sm/sm -f /jci/sm/sm.conf -e /tmp/smevents.txt'
[ -n "\$pid" ] || exit 0
echo ' 1200 cmu  0:03 {L_jciMMUI} /jci/sm/sm_svclauncher -l jciMMUI /jci/mmui/svcjcimmui.so 0 -a'
echo " \$pid cmu  0:09 /jci/opera/opera -u /jci/gui/index.html"
PS
cat > "$STUB/usleep" <<'US'
#!/bin/sh
read -r u rest < "$CMUTUNE_ROOT/proc/uptime"; u=$((${u%%.*} + 1))
echo "$u.00 1.00" > "$CMUTUNE_ROOT/proc/uptime"
# process-log writes directly to the final archive name. The previous poll
# can see that name before either the archive or its count is complete.
if [ "${ROTATE:-0}" = 1 ] && [ "$((u + 1))" = "$READY_AT" ]; then
    : > "$CMUTUNE_ROOT/var/log/running_log/log_0000.tar.gz"
fi
[ "$u" = "${READY_AT:-}" ] || exit 0
cd "$CMUTUNE_ROOT/var/log/running_log" || exit 1
# BaseApp._templateDisplayed, NA 74.00.324A. All six retained boots have this
# framework Info message, with Opera's PID. The timestamp and PID here are synthetic.
printf '00:02:%02d.000 GUI_FRAMEWORK[%s] Info (BaseApp.js:320 ) * * * * * Sending InitializeGuiComplete event to MMUI_System. * * * * *\n' \
    "$((u - 120))" "${READY_PID:-1300}" >> log
if [ "${ROTATE:-0}" = 1 ]; then
    # Stock process-log finishes tar and advances count.bin before unlinking log.
    tar -czf log_0000.tar.gz log && printf '\001\000\000\000' > count.bin && rm log
    echo 'next segment' > log
fi
US
chmod +x "$STUB/ps" "$STUB/usleep"
uiboot() {  # $1: opera PID script (one per line)
    printf '%s\n' "$@" > "$STUB/opera.pids"
    echo "120.00 1.00" > "$F/proc/uptime"
    PATH=$STUB:$PATH CMUTUNE_POLL_END=125 CMUTUNE_CONFIRM_HOLD=5 CMUTUNE_CONFIRM_END=${WINDOW_END:-140} CMUTUNE_SNAP_AT=${SNAP:-0} \
        "$SHELL_BIN" "$F/data_persist/cmu-tune/boot.sh" >/dev/null 2>&1
    log=$(ls "$F"/data_persist/cmu-tune/logs/boot-*.txt | sort | tail -n 1)
}
RL=$F/var/log/running_log; mkdir -p "$RL"

# ---- probation and automatic rollback (boot.sh) ----
o=$(menu 3)
check 'phase1 needs profiler: refused while profiler off' 'echo "$o" | grep -q "turn the profiler on first"'
: > "$MARK"
o=$(menu 1 3)
rm -f "$MARK"
check 'camwarn: active on probation' '[ "$(m5 "$F$CAM")" = c475542039598b5c0b9c598414577fe4 ]'
rm -f "$camrec"   # boot must recover without the USB even when only the backup survives
check 'probation: armed at 0' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 0 ]'
check 'probation: runtime copied' '[ -x "$F/data_persist/cmu-tune/boot.sh" ] && [ -f "$F/data_persist/cmu-tune/manifest.txt" ]'
boot() { CMUTUNE_POLL_END=0 CMUTUNE_CONFIRM_END=0 CMUTUNE_SNAP_AT=0 "$SHELL_BIN" "$F/data_persist/cmu-tune/boot.sh" >/dev/null 2>&1; }
uiboot 1300
check 'stable PIDs without GUI completion: boot one stays on probation' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 1 ] && grep -q "^unconfirmed .* missing=gui$" "$log" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
uiboot 1300
check 'stable PIDs without GUI completion: boot two stays on probation' '[ "$(cat "$F/data_persist/cmu-tune/probation")" = 2 ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
check 'probation: meters link there before the rollback' '[ -L "$F/jci/gui/apps/_cmumeters" ]'
check 'probation: no-radio edit in place before the rollback' '[ "$(m5 "$NR")" = "$(want /jci/mmui/uia/libjciuiasystem.so)" ]'
check 'probation: XM voice plugins renamed before the rollback' 'xm_hidden'
printf 'x\n' > "$RD/state"   # an admission record (its content does not matter here)
check 'probation: radio selector asked by the Wi-Fi start before the rollback' '[ "$(m5 "$F/jci/scripts/start_wifi.sh")" = "$(want /jci/scripts/start_wifi.sh)" ] && [ -x "$RD/pick" ]'
check 'probation: bounded root-hub recovery in place before the rollback' '[ "$(m5 "$UM")" = "$(want /jci/usbmgr/svcjciusbmgr.so)" ]'
check 'probation: menus hidden before the rollback' '[ "$(m5 "$F/jci/gui/apps/system/js/systemApp.js")" = "$(want /jci/gui/apps/system/js/systemApp.js)" ]'
boot
for p in $GUI_FILES jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf jci/gui/apps/system/js/systemApp.js jci/opera/opera_home/opera.ini jci/mmui/uia/libjciuiasystem.so jci/carplay/blmjcicarplay.so jci/usbmgr/svcjciusbmgr.so jci/scripts/start_wifi.sh jci/scripts/check-config.sh jci/resources/TranLogo.ivf jci/resources/newLoopLogo.ivf; do
    check "rollback: $p byte-identical" "same $p"
done
check 'rollback: XM voice plugins back under their names' 'xm_stock'
check 'rollback: camera warning restored' 'cmp -s "$F$CAM" "$ROOTFS$CAM"'
check 'rollback: the radio record and folder gone (every later boot stock), the search folder too' '[ ! -e "$RD" ] && [ ! -e "$F/lib/firmware/updates" ]'
check 'rollback: label stock, probation cleared' '[ "$(cat "$F/data_persist/cmu-tune/state")" = stock ] && [ ! -f "$F/data_persist/cmu-tune/probation" ]'
check 'rollback: record written' '[ -n "$(ls "$F"/data_persist/cmu-tune/logs/rollback-*.txt 2>/dev/null)" ]'
check 'rollback: profiler hook kept' '[ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'
check 'rollback: meters link removed' '[ ! -L "$F/jci/gui/apps/_cmumeters" ] && [ ! -e "$F/jci/gui/apps/_cmumeters" ]'
o=$(menu)
check 'rollback: menu shows it' 'echo "$o" | grep -q "ROLLBACK happened"'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt
# Codex review B: another tool changes only check-config.sh; the radio item reads foreign, but start_wifi.sh
# is still ours and would keep asking the selector: phase 1 off and the rollback put ours back anyway
CC=$F/jci/scripts/check-config.sh
o=$(menu 3); echo '# another tool' >> "$CC"; cp -p "$CC" "$F.cc"
check 'radio, check-config.sh changed by another tool: the status says ours is still there (mixed)' 'menu | grep -q "^radio     : mixed"'
o=$(menu 4)
check 'radio foreign, phase 1 off: start_wifi.sh stock again, the payload and search folder gone, the other tool'"'"'s check-config.sh as it left it' 'same jci/scripts/start_wifi.sh && [ ! -e "$RD" ] && [ ! -e "$F/lib/firmware/updates" ] && cmp -s "$CC" "$F.cc" && echo "$o" | grep -q "^Phase 1 off" && menu | grep -q "^radio     : foreign"' 'echo "$o"; ls -la "$RD"'
cp -p "$ORIG/jci/scripts/check-config.sh" "$CC"; o=$(menu 4)
o=$(menu 3); echo '# another tool' >> "$CC"; cp -p "$CC" "$F.cc"
boot; boot; boot
check 'radio foreign, rollback: start_wifi.sh stock again, the payload and search folder gone, the rollback finished, the other file kept' 'same jci/scripts/start_wifi.sh && [ ! -e "$RD" ] && [ ! -e "$F/lib/firmware/updates" ] && cmp -s "$CC" "$F.cc" && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt' 'cat "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
cp -p "$ORIG/jci/scripts/check-config.sh" "$CC"; rm -f "$F.cc" "$F"/data_persist/cmu-tune/logs/rollback-*.txt; o=$(menu 4)

# One logo changed by another tool makes the whole uiprobe item read foreign. Its other files are
# still ours: phase 1 off and the rollback put them back and leave only that logo as it is.
UP='jci/gui/framework/js/GuiFramework.js jci/gui/common/transitions/js/Transitions.js jci/resources/TranLogo.ivf jci/resources/newLoopLogo.ivf'
up_rest() { for p in $UP; do [ "$p" = "$1" ] || same "$p" || return 1; done; }   # all but $1 original
for logo in jci/resources/TranLogo.ivf jci/resources/newLoopLogo.ivf; do
    for how in off rollback; do
        o=$(menu 3); echo 'another tool' >> "$F/$logo"; cp -p "$F/$logo" "$F.logo"
        checkv "foreign ${logo##*/}, before $how: the status says ours is still there (mixed)" 'menu | grep -q "^uiprobe   : mixed"' 'menu'
        if [ "$how" = off ]; then
            o=$(menu 4)
            checkv "foreign ${logo##*/}, phase 1 off: reported off, nothing pending" 'echo "$o" | grep -q "^Phase 1 off" && [ ! -f "$PROB" ]' 'echo "$o"'
        else
            boot; boot; boot
            checkv "foreign ${logo##*/}, rollback: finished" '[ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt' 'cat "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
        fi
        checkv "foreign ${logo##*/}, $how: the other three uiprobe files original" 'up_rest "$logo"' 'for p in $UP; do same "$p" || echo "not original: $p"; done'
        check "foreign ${logo##*/}, $how: that logo untouched, the item foreign" 'cmp -s "$F/$logo" "$F.logo" && menu | grep -q "^uiprobe   : foreign"'
        cp -p "$ORIG/$logo" "$F/$logo"; rm -f "$F.logo" "$F"/data_persist/cmu-tune/logs/rollback-*.txt; o=$(menu 4)
    done
done
# beside a foreign logo, a file of ours that cannot be put back (backup gone) keeps the rollback pending
logo=jci/resources/TranLogo.ivf; GB=$F/data_persist/cmu-tune/backup/jci__gui__framework__js__GuiFramework.js.orig
o=$(menu 3); echo 'another tool' >> "$F/$logo"; mv "$GB" "$F.gb"; boot; boot; boot
checkv 'foreign logo and a backup gone: the rest restored, rollback pending' \
    '[ -f "$PROB" ] && grep -q "^result=incomplete .*optional_left=uiprobe " "$F"/data_persist/cmu-tune/logs/rollback-*.txt && same jci/gui/common/transitions/js/Transitions.js && same jci/resources/newLoopLogo.ivf' 'cat "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
mv "$F.gb" "$GB"; rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt; boot
checkv 'foreign logo, the backup back: the next boot finishes it' 'up_rest "$logo" && [ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt' 'cat "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
cp -p "$ORIG/$logo" "$F/$logo"; rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt; o=$(menu 4)
# the same for logquiet's three files
o=$(menu 3); echo '// another tool' >> "$F/jci/gui/framework/js/Log.js"; cp -p "$F/jci/gui/framework/js/Log.js" "$F.log"; o=$(menu 4)
check 'foreign Log.js, phase 1 off: the other two logquiet files original, that file untouched' 'echo "$o" | grep -q "^Phase 1 off" && same etc/syslog-ng/rules/rules.xml && same jci/gui/common/js/logDefaults.js && cmp -s "$F/jci/gui/framework/js/Log.js" "$F.log"'
cp -p "$ORIG/jci/gui/framework/js/Log.js" "$F/jci/gui/framework/js/Log.js"; rm -f "$F.log"; o=$(menu 4)

# rollback where an optional file cannot be restored (directory read-only): services back,
# probation kept so the next boot retries the optional file
o=$(menu 3); boot; boot
chmod 555 "$F/jci/gui/apps/system/js"; boot; chmod 755 "$F/jci/gui/apps/system/js"
check 'rollback, optional stuck: services original, probation kept' 'same jci/sm/sm.conf && [ -f "$PROB" ] && grep -q "optional_left=menus" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt; boot
check 'rollback, optional stuck: next boot finishes it' 'same jci/gui/apps/system/js/systemApp.js && [ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

# A quiet syslog config is ours even after the service files have been restored.
# Reject the replacement while the rollback runs, then allow it on the next boot.
o=$(menu 3); echo 2 > "$PROB"
chmod 555 "$F/data/log"; boot; chmod 755 "$F/data/log"
check 'rollback, console write failed: quiet console leaves probation pending' \
    '[ -f "$PROB" ] && ! same data/log/syslog-ng.conf && grep -q "^result=incomplete " "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt; boot
check 'rollback, console writable again: next boot restores it' \
    'same data/log/syslog-ng.conf && [ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

# A foreign console configuration belongs to the other tool. Three boots
# complete one rollback without changing that tool's destination.
o=$(menu 3); echo 2 > "$PROB"
echo '  destination(d_dummy);' >> "$F/data/log/syslog-ng.conf"
cp "$F/data/log/syslog-ng.conf" "$F.foreign-console"
boot; boot; boot
check 'rollback, foreign console: restored once and probation cleared' \
    '[ ! -f "$PROB" ] && [ "$(cat "$F/data_persist/cmu-tune/state")" = stock ] && [ "$(grep -h "^result=" "$F"/data_persist/cmu-tune/logs/rollback-*.txt)" = result=restored ] && cmp -s "$F.foreign-console" "$F/data/log/syslog-ng.conf"'
cp "$ORIG/data/log/syslog-ng.conf" "$F/data/log/syslog-ng.conf"
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt "$F.foreign-console"

# phase1 off with an optional file stuck: refused as incomplete, rollback pending (3) so the
# next boot retries, and the profiler hook cannot be removed meanwhile
o=$(menu 3); chmod 555 "$F/jci/gui/apps/system/js"; o=$(menu 4)
check 'off, optional stuck: not reported off, rollback pending' 'echo "$o" | grep -q "optional files not all original (menus" && [ "$(cat "$PROB")" = 3 ] && same jci/sm/sm.conf'
o=$(menu 2)
check 'off, optional stuck: profiler kept' 'echo "$o" | grep -q "optional files not original yet" && [ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$(want /jci/scripts/stage_1.sh)" ]'
chmod 755 "$F/jci/gui/apps/system/js"; boot
check 'off, optional stuck: next boot restores it' 'same jci/gui/apps/system/js/systemApp.js && [ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

# rollback that cannot finish (backup gone): probation kept, record says so, retried next boot
o=$(menu 3)
echo 2 > "$PROB"; mv "$F/data_persist/cmu-tune/backup/jci__sm__sm.conf.orig" "$F.bk"
boot
check 'rollback incomplete: probation kept' '[ -f "$PROB" ] && grep -q "^result=incomplete" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
mv "$F.bk" "$F/data_persist/cmu-tune/backup/jci__sm__sm.conf.orig"
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt
boot
check 'rollback retried next boot: restored' 'all_orig && [ ! -f "$PROB" ] && grep -q "^result=restored" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$F"/data_persist/cmu-tune/logs/rollback-*.txt

o=$(menu 3)

# armed during this boot (probation 0): the running UI uses the old files, nothing confirmed
uiboot_nocount() { mv "$F/data_persist/cmu-tune/boot.sh" "$F.boot"; printf '#!/bin/sh\nexec "%s"\n' "$F/data_persist/cmu-tune/profiler.sh" > "$F/data_persist/cmu-tune/boot.sh"; chmod +x "$F/data_persist/cmu-tune/boot.sh"; uiboot "$@"; mv -f "$F.boot" "$F/data_persist/cmu-tune/boot.sh"; }
uiboot_nocount 1300
check 'armed this boot: not confirmed' '[ "$(cat "$PROB")" = 0 ] && ! grep -q "^confirmed" "$log" && ! grep -q "^unconfirmed" "$log"'

# UI comes up and then disappears: never confirmed, probation stays, the loss is logged;
# the snapshot still comes at SNAP_AT while the watch goes on
READY_AT=121 SNAP=130 uiboot 1300 1300 ''
check 'flapping UI: not confirmed' '[ -f "$PROB" ] && grep -q "^ui_lost 122" "$log" && grep -q "^unconfirmed .* missing=pids$" "$log" && ! grep -q "^confirmed" "$log"'
check 'flapping UI: snapshot on time' 'grep -q "^snapshot_uptime=130" "$log"'

# Opera restarts (new PID) once: the count starts again from the new PID
: > "$RL/log"; echo 0 > "$PROB"
READY_AT=124 READY_PID=1301 uiboot 1300 1300 1300 1301
check 'restarted UI: count restarts, then confirmed' 'grep -q "^ui_restart 123.00 was=1200 1300 now=1200 1301" "$log" && grep -q "^confirmed 128.00 hold=5 pids=1200 1301" "$log" && [ ! -f "$PROB" ]'
check 'confirm: phase 1 still on' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
check 'confirm: no polled milestones (SM events have them)' '! grep -q "^milestone " "$log" && grep -qx "milestones=smevents" "$log"'
check 'confirm: label phase1 in log' 'grep -q "^state=phase1" "$log"'

# stable UI: confirmed after HOLD seconds, past POLL_END if needed
# (a process, the interrupts and an IRQ mask in the fixture's /proc for the middle read and the snapshot)
mkdir -p "$F/proc/4242" "$F/proc/irq/62"; echo '4242 (L_jci VBS) S 1 1 1 0 -1 0 0 0 0 0 1004 37 0 0 20 0 1 0 900' > "$F/proc/4242/stat"
printf '           CPU0       CPU1\n 62:         10         20       GIC  uart\n' > "$F/proc/interrupts"; echo 2 > "$F/proc/irq/62/smp_affinity"
echo 0 > "$PROB"; : > "$STUB/ps.calls"; : > "$RL/log"
READY_AT=121 uiboot 1300
check 'stable UI: confirmed after the hold' 'grep -q "^confirmed 125.00 hold=5 pids=1200 1300" "$log" && [ ! -f "$PROB" ]'
check 'stable UI: polled once a second from uptime 120 through confirmation at 125' '[ "$(wc -l < "$STUB/ps.calls")" = 6 ]'
# the middle read: every process's CPU so far (one pass over /proc/*/stat), and in the snapshot the
# interrupts per CPU and each IRQ's allowed cores (shapes of the car's /proc: kernel 3.0 stat, interrupts)
checkv 'profiler: per-process ticks at the middle read' 'grep -qx "ticks_mid 4242 L_jci_VBS 1004 37" "$log" && [ "$(sed -n -e "s/^cpu_stat mid .*/mid/p" -e "s/^ticks_mid_at=.*/start/p" -e "s/^ticks_mid 4242 .*/row/p" -e "s/^ticks_mid_end=.*/end/p" "$log" | tr "\n" " ")" = "mid start row end " ]' 'grep -e "^cpu_stat" -e "^ticks_mid" "$log"'
checkv 'profiler: interrupts per CPU and the IRQ masks in the snapshot' 'grep -q "^ 62: *10 *20 *GIC *uart$" "$log" && grep -qx "62 2" "$log"' 'sed -n "/^--- interrupts/,/^--- smctl/p" "$log"'
# boot.sh moves itself (the profiler, the Meters daemon) off the stock service's core 0 to core 1
# (BusyBox 1.19.2 taskset -p, run under qemu: the child keeps nice 19 and gets core 1); the record
# says the profiler's niceness, last core and allowed cores
checkv 'boot.sh: the profiler runs on core 1, its niceness and cores in the record' \
    'grep -Eq "^profiler_sched nice=-?[0-9]+ cpu=1 cpus=1$" "$log"' 'grep "^profiler_sched" "$log"'

# The old Opera completed, then the replacement remained alive with a blank UI.
: > "$RL/log"; echo 0 > "$PROB"
READY_AT=121 uiboot 1300 1300 1300 1301
check 'restarted Opera needs its own completion' '[ -f "$PROB" ] && grep -q "^ui_restart " "$log" && grep -q "^unconfirmed .* missing=gui$" "$log"'

# The replacement completes, but its PID hold expires outside the window.
: > "$RL/log"; echo 0 > "$PROB"
WINDOW_END=126 READY_AT=124 READY_PID=1301 uiboot 1300 1300 1300 1301
check 'restart near deadline: GUI complete but PID hold too short' '[ -f "$PROB" ] && grep -q "^ui_restart 123" "$log" && grep -q "^unconfirmed .* missing=pids$" "$log"'

for rotate in 0 1; do
    : > "$RL/log"; echo 0 > "$PROB"
    READY_AT=139 ROTATE=$rotate uiboot 1300
    check "late GUI completion at last poll (rotated=$rotate): confirmed at 139" '[ ! -f "$PROB" ] && grep -q "^confirmed 139.00 hold=5 pids=1200 1300" "$log"'
done
# The OEM keeper retains earlier boots on flash. Even a matching PID in
# such a copy cannot confirm this boot.
keep=$F/data_persist/waa/oem; mkdir -p "$keep"
mv "$RL/log_0000.tar.gz" "$keep/000001.aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee.log_0000.tar.gz"
rm -f "$RL/log" "$RL/count.bin"
echo 0 > "$PROB"; uiboot 1300
check 'completion kept from an earlier boot is ignored' '[ -f "$PROB" ] && grep -q "^unconfirmed .* missing=gui$" "$log"'
echo 0 > "$PROB"; WINDOW_END=122 uiboot ''
check 'no processes or GUI evidence: both missing in the boot record' 'grep -q "^unconfirmed .* missing=pids+gui$" "$log"'

# A pre-UI-items install has stock transition scripts and only an integer probation
# counter. Exercise its second boot with the new profiler, after restoring those items.
( HERE=$PKG; . "$HERE/lib.sh"; item_off uiprobe && item_off aafade && finish_mounts ) > /dev/null
echo 1 > "$PROB"; READY_AT=121 uiboot 1300
check 'existing probation with stock UI scripts confirms on boot two' 'same jci/gui/framework/js/GuiFramework.js && same jci/gui/common/transitions/js/Transitions.js && same jci/gui/common/transitions/js/TransitionsGen.js && [ ! -f "$PROB" ] && grep -q "^confirmed 125.00 " "$log"'

# screen confirmed by a button press (menu 7, used by the touch screen)
echo 1 > "$PROB"; o=$(menu 7)
check 'touch confirm: probation cleared, recorded' '[ ! -f "$PROB" ] && grep -q "^touch_confirmed" "$F/data_persist/cmu-tune/logs/ui-confirm.txt"'
o=$(menu 7)
check 'touch confirm: nothing pending is harmless' 'echo "$o" | grep -q "No screen confirmation pending"'
echo 0 > "$PROB"; o=$(menu 7)
check 'touch confirm: armed this boot is not confirmed' '[ "$(cat "$PROB")" = 0 ] && echo "$o" | grep -q "Restart first"'
echo 3 > "$PROB"; o=$(menu 7)
check 'touch confirm: rollback pending is not confirmed' '[ "$(cat "$PROB")" = 3 ] && echo "$o" | grep -q "Rollback pending"'
echo 3 > "$PROB"; uiboot_nocount 1300
check 'profiler: rollback pending is not confirmed' '[ "$(cat "$PROB")" = 3 ] && ! grep -q "^confirmed" "$log"'
rm -f "$PROB"
# no probation (a normal boot): no UI polling at all; the profiler sleeps to its fixed reads
: > "$STUB/ps.calls"
uiboot 1300
check 'no probation: no ps calls or UI lines' '[ ! -s "$STUB/ps.calls" ] && ! grep -Eq "^(ui_|confirmed|unconfirmed|milestone )" "$log" && grep -q "^snapshot_uptime=120.00" "$log"'
printf 'cpu  100 0 50 900 5 0 1 0 0 0\ncpu0 60 0 30 400 3 0 1 0 0 0\ncpu1 40 0 20 500 2 0 0 0 0 0\nintr 12345\n' > "$F/proc/stat"
cat > "$STUB/sleep" <<'SL'
#!/bin/sh
echo "$1" >> "$CMUTUNE_ROOT/sleep.calls"
u=$(cut -d' ' -f1 "$CMUTUNE_ROOT/proc/uptime" | cut -d. -f1); echo "$((u + $1)).00 1.00" > "$CMUTUNE_ROOT/proc/uptime"
SL
chmod +x "$STUB/sleep"
if [ "$(PATH=$STUB:$PATH "$SHELL_BIN" -c 'command -v sleep')" = "$STUB/sleep" ]; then
    : > "$STUB/ps.calls"; rm -f "$F/sleep.calls"
    export CMUTUNE_CPU_AT=150; SNAP=180 uiboot 1300; unset CMUTUNE_CPU_AT
    # in 5 s steps, so a SAVE LOGS request is seen within 5 s (one sleep process each)
    check 'no probation: sleeps in 5 s steps to the middle CPU read and the snapshot, no polling' '[ "$(tr "\n" " " < "$F/sleep.calls")" = "5 5 5 5 5 5 5 5 5 5 5 5 " ] && [ ! -s "$STUB/ps.calls" ] && grep -q "^snapshot_uptime=180.00" "$log"'
    check 'no probation: per-core CPU at start, middle and snapshot' 'grep -qx "cpu_stat start 120.00 cpu0 60 0 30 400 3 0 1 0 0 0" "$log" && grep -q "^cpu_stat mid 150.00 cpu1 " "$log" && grep -q "^cpu_stat snapshot 180.00 cpu0 " "$log"'
else
    # As the concurrent edit above: the sh and car runs check the sleep steps.
    echo "note profiler sleep steps: checked in the sh and car runs; $SHELL_BIN runs sleep inside the shell"
fi
rm -f "$STUB/sleep" "$F/sleep.calls"

# the stock running log: archives (earliest first) and the live "log" (the car has no log.txt; that is the exported copy's name); only times and counts are written
RL=$F/var/log/running_log; mkdir -p "$RL/a"
printf '%s\n' '00:00:07.511 kernel[] Warn (: ) [    1.078993] boot' '00:00:28.110 SYSTEM[287] Error (hardware_signal_io.cpp:403 system_hsrm_AccPoller) <I> ACC ON' \
    '00:00:28.110 SYSTEM[287] Info (state_machine.cpp:2065 system_smm_TopStateHandler) Reporting ACC ON to clients...' \
    "00:00:46.268 Std[] Error (: ) (gst-plugin-scanner:4184): GStreamer-WARNING **: Failed to load plugin 'x.so'" \
    "00:00:46.381 Std[] Error (: ) (gst-plugin-scanner:4184): GStreamer-WARNING **: Failed to load plugin 'y.so'" > "$RL/a/log"
(cd "$RL/a" && tar -czf ../log_0000.tar.gz log)
printf '%s\n' '00:00:47.655 Std[] Error (: ) Starting link, car major=1 minor=5' \
    '00:00:48.001 BLM_AAPA[3412] Info (RaceAap.cpp:77 SessionStatusCb) eCurStatus=AAP_SESSION_STATE_CONNECTING, iStatus=0' \
    '00:00:59.271 Std[] Error (: ) Phone reported version 1.7' \
    '00:00:59.311 BLM_AAPA[3412] Info (RaceAap.cpp:77 SessionStatusCb) eCurStatus=AAP_SESSION_STATE_CONNECTED, iStatus=0' \
    '00:00:59.311 BLM_AAPA[3412] Info (RaceAap.cpp:81 SessionStatusCb) acDescription=Android, acDeviceName=Testphone X9' > "$RL/a/log"
(cd "$RL/a" && tar -czf ../log_0001.tar.gz log); rm -rf "$RL/a"
echo 'not a gzip' > "$RL/log_0002.tar.gz"
printf '%s\n' '00:01:11.431 SYSTEM[287] Error (hardware_signal_io.cpp:403 system_hsrm_AccPoller) <I> ACC ON' \
    '00:01:19.000 BLM_AAPA[3412] Info (RaceAap.cpp:77 SessionStatusCb) eCurStatus=AAP_SESSION_STATE_CONNECTING, iStatus=0' \
    '00:01:20.000 BLM_AAPA[3412] Info (RaceAap.cpp:77 SessionStatusCb) eCurStatus=AAP_SESSION_STATE_CONNECTED, iStatus=0' > "$RL/log"
# kernel log (stub dmesg): hub on 1-1, a device on 1-1.1 coming and going 8 times, another port
{
    echo '[    1.608042] usb 1-1: new high speed USB device number 2 using fsl-ehci'
    echo '<6>[   16.508659] usb 1-1: New USB device found, idVendor=0508, idProduct=b002'
    echo '[   16.908908] usb 1-1.1: New USB device found, idVendor=18d1, idProduct=4ee1'
    echo '[   16.909000] usb 1-1.1: SerialNumber: TESTSERIAL42'
    echo '[   16.909100] usb 1-1.1: Product: Testdongle'
    echo '[   17.389643] usb 1-1.1: USB disconnect, device number 5'
    echo '[   17.742000] usb 1-1.2: New USB device found, idVendor=0424, idProduct=2530'
    i=20; while [ "$i" -lt 27 ]; do
        echo "[   $i.100000] usb 1-1.1: New USB device found, idVendor=18d1, idProduct=2d00"
        echo "[   $i.500000] usb 1-1.1: USB disconnect, device number $i"; i=$((i + 1))
    done
} > "$STUB/dmesg.txt"
printf '#!/bin/sh\ncat "%s"\n' "$STUB/dmesg.txt" > "$STUB/dmesg"; chmod +x "$STUB/dmesg"
# GStreamer: passwd home, its registry file, carplayd and aap_service in /proc
mkdir -p "$F/etc" "$F/home/r/.gstreamer-0.10" "$F/proc/600" "$F/proc/601"
echo 'root:x:0:0:root:/home/r:/bin/sh' > "$F/etc/passwd"; head -c 1234 /dev/zero > "$F/home/r/.gstreamer-0.10/registry.arm.bin"
echo '600 (carplayd) S 1 2 3 4 5 6 7 8 9 10 11 4 13 77 20 0' > "$F/proc/600/stat"
echo '601 (aap_service) S 1 2 3 4 5 6 7 8 9 10 11 4 21 9 20 0' > "$F/proc/601/stat"
uiboot 1300
check 'stock log: first ACC ON and first AA CONNECTED (earliest archive first; a broken one skipped)' 'grep -qx "oem_acc_on=28.110" "$log" && grep -qx "oem_aa_connected=59.311" "$log" && grep -Eq "^oem_scan=3 archives log clock_minus_uptime=-?[0-9]+$" "$log"'
check 'stock log: AA timeline (first CONNECTING and counts, link, version, scanner lines)' 'grep -qx "oem_aa_connecting=48.001" "$log" && grep -qx "oem_aa_connecting_count=2" "$log" && grep -qx "oem_aa_connected_count=2" "$log" && grep -qx "oem_starting_link=47.655" "$log" && grep -qx "oem_phone_version=59.271" "$log" && grep -qx "oem_gst_scanner_lines=2" "$log"'
check 'stock log: only times, never the phone name or the log line' '! grep -q "Testphone" "$log" && ! grep -q "SessionStatusCb" "$log" && ! grep -q "AccPoller" "$log" && ! grep -q "GStreamer-WARNING" "$log"'
check 'kernel USB: hub up, first 12 events of 1-1.1 with vendor:product, total count' 'grep -qx "usb_hub_up=16.509" "$log" && [ "$(grep -c "^usb_dev " "$log")" = 12 ] && [ "$(grep "^usb_dev " "$log" | head -n 2 | tr "\n" "|")" = "usb_dev 16.909 found 18d1:4ee1|usb_dev 17.390 disconnect|" ] && grep -qx "usb_dev 20.100 found 18d1:2d00" "$log" && grep -qx "usb_dev_events=16" "$log"'
checkv 'kernel USB: no serial number' '! grep -q "TESTSERIAL42" "$log"' 'grep -n "TESTSERIAL42" "$log"'
checkv 'kernel USB: no product name' '! grep -q "Testdongle" "$log"' 'grep -n "Testdongle" "$log"'
# the other port's vendor id (0424): not in what the profiler wrote from the kernel log (usb_,
# kernel_log=), and no raw line of that port anywhere. The rest of the log carries host numbers
# (meminfo, free, top, the clock) that can hold the digits 0424 by chance.
checkv 'kernel USB: no other port' '! grep -E "^(usb_|kernel_log=)" "$log" | grep -q "0424" && ! grep -q -e "idVendor=0424" -e "usb 1-1\.2" "$log"' 'grep -n -e "0424" -e "usb 1-1\.2" "$log"'
check 'gstreamer: root home, registry size and mtime, children CPU of carplayd and aap_service' 'grep -qx "root_home=/home/r" "$log" && grep -Eq "^gst_registry=size=1234 mtime=[0-9]+$" "$log" && grep -qx "gst_child_cpu carplayd cutime=13 cstime=77" "$log" && grep -qx "gst_child_cpu aap_service cutime=21 cstime=9" "$log"'
check 'per-core CPU: only the cpu0 and cpu1 lines, three times' '[ "$(grep -Ec "^cpu_stat (start|mid|snapshot) 120.00 cpu[01] " "$log")" = 6 ] && [ "$(grep -c "^cpu_stat " "$log")" = 6 ]'
export CMUTUNE_OEM_MAX=200; uiboot 1300; unset CMUTUNE_OEM_MAX
check 'stock log: bounded (nothing read past the byte limit)' 'grep -qx "oem_acc_on=28.110" "$log" && grep -qx "oem_aa_connected=not_found" "$log"'
# unreadable or missing: said so, the record is complete anyway
printf '#!/bin/sh\nexit 1\n' > "$STUB/dmesg"; rm -f "$F/home/r/.gstreamer-0.10/registry.arm.bin" "$F/proc/600/stat" "$F/proc/601/stat"
uiboot 1300
check 'gstreamer: registry not found after checking a known home' 'grep -qx "root_home=/home/r" "$log" && grep -qx "gst_registry=not_found" "$log"'
chmod 000 "$F/proc/stat" "$RL"/log_000[01].tar.gz "$RL/log" "$F/etc/passwd"
if [ -r "$F/proc/stat" ]; then echo 'skip unreadable profiler inputs check (running as root)'
else
    export CMUTUNE_SELF_STAT=$F/no-such-stat; uiboot 1300; unset CMUTUNE_SELF_STAT
    check 'unreadable inputs: said unavailable / not found, record complete' '[ "$(grep -Ec "^cpu_stat (start|mid|snapshot) 120.00 unavailable$" "$log")" = 3 ] && [ "$(grep -Ec "^self_cpu (before_snapshot|after_snapshot|end) 120.00 unavailable$" "$log")" = 3 ] && grep -qx "oem_acc_on=not_found" "$log" && grep -qx "oem_aa_connected=not_found" "$log" && grep -qx "oem_aa_connecting_count=0" "$log" && grep -qx "oem_starting_link=not_found" "$log" && grep -qx "oem_phone_version=not_found" "$log" && grep -q "^--- smevents" "$log"'
    check 'unreadable inputs: kernel log and GStreamer process CPU unavailable' 'grep -qx "kernel_log=not_found" "$log" && ! grep -q "^usb_" "$log" && grep -qx "gst_child_cpu carplayd not_found" "$log" && grep -qx "gst_child_cpu aap_service not_found" "$log"'
fi
chmod 644 "$F/proc/stat" "$RL"/log_000[01].tar.gz "$RL/log"
rm -f "$F/etc/passwd"
uiboot 1300
# The 2026-11-27 profiler capture had no root home to check.
checkv 'gstreamer: unknown root home leaves registry unchecked' 'grep -qx "root_home=unknown" "$log" && grep -qx "gst_registry=not_checked" "$log"' 'grep -E "^(root_home|gst_registry)=" "$log"'
# This unit's UID-0 account is named cmu with home /root (glib uses the passwd home of the UID,
# not of the name root): the home must still be found and its registry checked.
mkdir -p "$F/root/.gstreamer-0.10"
echo 'cmu:x:0:0:root:/root:/bin/sh' > "$F/etc/passwd"
head -c 2345 /dev/zero > "$F/root/.gstreamer-0.10/registry.arm.bin"
uiboot 1300
check 'gstreamer: UID-0 home found when the account is not named root' 'grep -qx "root_home=/root" "$log" && grep -Eq "^gst_registry=size=2345 mtime=[0-9]+$" "$log"'
rm -rf "$F/var" "$F/proc/stat" "$F/etc/passwd" "$F/home" "$F/root" "$F/proc/600" "$F/proc/601" "$STUB/dmesg" "$STUB/dmesg.txt"

o=$(menu 4 2)
for p in $GUI_FILES jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js data/log/syslog-ng.conf jci/scripts/stage_1.sh jci/mmui/uia/libjciuiasystem.so jci/carplay/blmjcicarplay.so jci/usbmgr/svcjciusbmgr.so; do
    check "final off: $p byte-identical" "same $p"
done

# ---- restart: stock SafeReboot first, /sbin/reboot as the fallback (lib.sh safe_reboot) ----
# A fake dbus-send at $F/usr/bin/dbus-send answers as dbus.mode says; nothing ever restarts here.
RBL=$F/rb.log
# the detached restart watcher (lib.sh reboot_watch) that logs to $1 is gone: its lines are written
watch_done() { n=0; while pgrep -f "cmutune-reboot-watch [0-9]+ $1 " >/dev/null; do [ "$n" -lt 300 ] || return 1; sleep 0.1; n=$((n + 1)); done; }
sr() { : > "$RBL"; "$SHELL_BIN" -c '. "$1/lib.sh"; safe_reboot "$2"; echo "rc=$?"' sr "$PKG" "$RBL" 2>&1; }
o=$(sr)
check 'reboot: no dbus-send -> /sbin/reboot at once' 'echo "$o" | grep -q "^reboot: dbus-send missing; /sbin/reboot" && echo "$o" | grep -q "^fixture: reboot skipped" && echo "$o" | grep -q "^rc=0"'
mkdir -p "$F/usr/bin"
cat > "$F/usr/bin/dbus-send" <<EOF
#!/bin/sh
echo "\$*" >> "$F/dbus.calls"
case "\$(cat "$F/dbus.mode")" in
  err) echo 'Error org.freedesktop.DBus.Error.ServiceUnknown: no such name' >&2; exit 1;;
  hang) trap "" TERM; echo \$\$ > "$F/dbus.pid"; exec sleep 30;;
  junk) echo 'method return sender=:1.5 -> dest=:1.9 reply_serial=2'; exit 0;;
  *) echo 'method return sender=:1.5 -> dest=:1.9 reply_serial=2'; echo "   int32 \$(cat "$F/dbus.mode")";;
esac
EOF
chmod +x "$F/usr/bin/dbus-send"
echo 100 > "$F/dbus.mode"; rm -f "$F/dbus.calls"
o=$(CMUTUNE_REBOOT_WAIT=2 sr)
check 'reboot: SafeReboot on the service bus' 'grep -qx -- "--address=unix:path=/tmp/dbus_service_socket --dest=com.jci.blm.system --type=method_call --print-reply --reply-timeout=10000 /com/jci/blm/system com.jci.blmsystem.Interface.SafeReboot" "$F/dbus.calls"'
check 'reboot: 100 -> accepted, no immediate /sbin/reboot' 'echo "$o" | grep -q "^reboot: SafeReboot accepted; /sbin/reboot after 2 s" && ! echo "$o" | grep -q "fixture: reboot skipped" && echo "$o" | grep -q "^rc=0"'
wpid=$(pgrep -f "cmutune-reboot-watch 2 $RBL" | head -n 1)
check 'reboot: 100 -> watcher runs in its own session' '[ -n "$wpid" ] && [ "$(ps -o sid= -p "$wpid" | tr -d " ")" != "$(ps -o sid= -p $$ | tr -d " ")" ]'
check 'reboot: watcher holds neither lock fd' '[ -n "$wpid" ] && [ ! -e "/proc/$wpid/fd/8" ] && [ ! -e "/proc/$wpid/fd/9" ]'
n=0; while ! grep -q 'fixture: reboot skipped' "$RBL" 2>/dev/null && [ "$n" -lt 10 ]; do sleep 1; n=$((n + 1)); done
check 'reboot: still up after the wait -> watcher forces /sbin/reboot, logged' 'grep -q "^reboot: still up 2 s after SafeReboot; /sbin/reboot" "$RBL" && grep -q "^fixture: reboot skipped" "$RBL"'
echo 109 > "$F/dbus.mode"
o=$(CMUTUNE_REBOOT_WAIT=1 sr); watch_done "$RBL"
check 'reboot: 109 -> shutdown under way, nothing more' 'echo "$o" | grep -q "already under way (SafeReboot 109)" && ! echo "$o" | grep -q "fixture: reboot skipped" && [ ! -s "$RBL" ]'
echo 110 > "$F/dbus.mode"; o=$(sr)
check 'reboot: 110 -> /sbin/reboot at once' 'echo "$o" | grep -q "^reboot: SafeReboot refused (110); /sbin/reboot" && echo "$o" | grep -q "^fixture: reboot skipped"'
echo 7 > "$F/dbus.mode"; o=$(sr)
check 'reboot: other value -> /sbin/reboot at once' 'echo "$o" | grep -q "refused (7)" && echo "$o" | grep -q "^fixture: reboot skipped"'
echo err > "$F/dbus.mode"; o=$(sr)
check 'reboot: dbus error -> /sbin/reboot at once' 'echo "$o" | grep -q "^reboot: SafeReboot call failed (exit 1: Error org.freedesktop.DBus.Error.ServiceUnknown" && echo "$o" | grep -q "^fixture: reboot skipped"'
echo junk > "$F/dbus.mode"; o=$(sr)
check 'reboot: no int32 in the reply -> /sbin/reboot at once' 'echo "$o" | grep -q "call failed (exit 0" && echo "$o" | grep -q "^fixture: reboot skipped"'
echo hang > "$F/dbus.mode"; rm -f "$F/dbus.pid"; o=$(CMUTUNE_DBUS_WAIT=2 sr)
check 'reboot: no answer (TERM ignored) -> stopped after the wait, /sbin/reboot' 'echo "$o" | grep -q "^reboot: SafeReboot gave no answer in 2 s; /sbin/reboot" && echo "$o" | grep -q "^fixture: reboot skipped" && ! kill -0 "$(cat "$F/dbus.pid")" 2>/dev/null'
check 'reboot: no temporary files left' '! ls "$F"/tmp/cmutune.sr.* >/dev/null 2>&1'
echo 100 > "$F/dbus.mode"; mkdir -p "$F/usb"; : > "$F/usb/cmutune-touch-log.txt"
o=$(CMUTUNE_REBOOT_WAIT=1 menu 6); watch_done "$F/usb/cmutune-touch-log.txt"
check 'menu 6: SafeReboot, watcher logs to the touch log' 'echo "$o" | grep -q "reboot: SafeReboot accepted" && grep -q "^reboot: still up 1 s" "$F/usb/cmutune-touch-log.txt"'
rm -rf "$F/usr" "$F/dbus.mode" "$F/dbus.calls" "$F/dbus.pid"

# ---- read-only restore (lib.sh finish_mounts): one retry, then what keeps / writable ----
# A fake mount command (CMUTUNE_MOUNT) and $F/proc/mounts with / read-only; mount.fail = how
# many remount,ro calls fail next.
cat > "$F/fakemount" <<EOF
#!/bin/sh
echo "\$*" >> "$F/mount.calls"
[ "\$2" = remount,ro ] || exit 0
n=\$(cat "$F/mount.fail" 2>/dev/null || echo 0)
[ "\$n" -gt 0 ] || exit 0
echo \$((n - 1)) > "$F/mount.fail"; echo 'mount: / is busy' >&2; exit 1
EOF
chmod +x "$F/fakemount"
printf 'rootfs / rootfs ro 0 0\ntmpfs /tmp tmpfs rw 0 0\n' > "$F/proc/mounts"
mkdir -p "$F/proc/4242/fd" "$F/proc/4243/fd" "$F/proc/4244/fd"
echo opera > "$F/proc/4242/comm"; ln -s '/jci/lib/libx.so (deleted)' "$F/proc/4242/fd/7"
echo 'my tool' > "$F/proc/4243/comm"; ln -s '/tmp/scratch (deleted)' "$F/proc/4243/fd/3"
echo keeper > "$F/proc/4244/comm"; ln -s /jci/version.ini "$F/proc/4244/fd/1"
# a replaced library that a process only maps (no fd): listed too; a live mapping and one on /tmp are not
mkdir -p "$F/proc/4245/fd"; echo jciMMUI > "$F/proc/4245/comm"
printf '%s\n' '40b3b000-40bab000 r-xp 00000000 b3:01 1234       /jci/mmui/uia/libjciuiasystem.so (deleted)' \
    '40bab000-40bb3000 rw-p 00070000 b3:01 1234       /jci/mmui/uia/libjciuiasystem.so (deleted)' \
    '40c00000-40c10000 r-xp 00000000 b3:01 99         /jci/lib/libother.so' \
    '40d00000-40d10000 rw-p 00000000 00:0c 7          /tmp/shm (deleted)' \
    'bef00000-bef21000 rw-p 00000000 00:00 0          [stack]' > "$F/proc/4245/maps"
rm -f "$F/mount.calls"; echo 1 > "$F/mount.fail"
o=$(CMUTUNE_MOUNT=$F/fakemount menu 1)
check 'read-only: busy once, the retry restores it' '[ "$(grep -c "remount,ro /" "$F/mount.calls")" = 2 ] && grep -q "remount,rw /" "$F/mount.calls" && echo "$o" | grep -q "^Profiler on from the next boot" && ! echo "$o" | grep -q "READ-ONLY RESTORE FAILED"'
echo 2 > "$F/mount.fail"
o=$(CMUTUNE_MOUNT=$F/fakemount menu 2)
check 'read-only: still busy -> said, no success line' 'echo "$o" | grep -q "^READ-ONLY RESTORE FAILED: /" && echo "$o" | grep -q "^RO-FAIL: Profiler off. Logs are kept." && ! echo "$o" | grep -q "^Profiler off"'
check 'read-only: open deleted files on / listed with pid and comm' 'echo "$o" | grep -qx "  open deleted file: pid=4242 comm=opera /jci/lib/libx.so (deleted)" && echo "$o" | grep -qx "  open deleted file: pid=4245 comm=jciMMUI /jci/mmui/uia/libjciuiasystem.so (deleted)" && [ "$(echo "$o" | grep -c "open deleted file")" = 2 ]'
check 'read-only: nothing was signalled, the change itself done' '[ -L "$F/proc/4242/fd/7" ] && echo "$o" | grep -q "^profiler  : off"'
nmc=$(wc -l < "$F/mount.calls"); echo 2 > "$F/mount.fail"
o=$(menu 1 2)
check 'read-only: no fake mount -> nothing remounted on the host' '! echo "$o" | grep -q "READ-ONLY" && [ "$(wc -l < "$F/mount.calls")" = "$nmc" ] && echo "$o" | grep -q "^Profiler off"'
rm -rf "$F/proc/mounts" "$F/proc/4242" "$F/proc/4243" "$F/proc/4244" "$F/fakemount" "$F/mount.calls" "$F/mount.fail"

# ---- 8: delete everything CMU TUNE keeps on the CMU (the second half of REMOVE, car/touch.sh)
B=$F/data_persist/cmu-tune
all_same() { for p in $GUI_FILES jci/sm/sm.conf jci/sm/sm_WCP.conf jci/gui/framework/js/Websockets.js jci/scripts/stage_1.sh data/log/syslog-ng.conf jci/gui/apps/system/js/systemApp.js jci/opera/opera_home/opera.ini jci/mmui/uia/libjciuiasystem.so jci/carplay/blmjcicarplay.so jci/usbmgr/svcjciusbmgr.so jci/resources/TranLogo.ivf jci/resources/newLoopLogo.ivf; do same "$p" || return 1; done; xm_stock; }
o=$(menu 1 3)
o=$(menu 8)
check 'delete all: refused while installed, nothing deleted' 'echo "$o" | grep -q "FAIL: profiler is on; nothing deleted" && [ -f "$B/boot.sh" ] && [ -f "$B/installed-version" ]'
# a file another tool changed keeps its backup in the folder: refused
echo '// another tool' >> "$F/jci/gui/apps/system/js/systemApp.js"
o=$(menu 4); o=$(menu 2); o=$(menu 8)
check 'delete all: refused while a changed file still has its backup there' 'echo "$o" | grep -q "FAIL: .*nothing deleted" && [ -d "$B/backup" ] && [ -f "$B/boot.sh" ]'
cp -p "$ORIG/jci/gui/apps/system/js/systemApp.js" "$F/jci/gui/apps/system/js/systemApp.js"
o=$(menu 4 2)
check 'setup: every file original, the folder still holds logs and the runtime' 'all_same && [ -d "$B/logs" ] && [ -f "$B/boot.sh" ] && echo "$o" | grep -q "^profiler  : off"'
echo 'k_rpm_per_kmh 26.0000 brk_g_per_count 0' > "$B/meters-state.txt"
mkdir -p "$F/proc/77"; printf '/bin/sh\000/data_persist/cmu-tune/boot.sh\000' > "$F/proc/77/cmdline"
o=$(menu 8)
check 'delete all: refused while CMU TUNE of this boot still runs' 'echo "$o" | grep -q "FAIL: CMU TUNE still runs in this boot" && [ -f "$B/meters-state.txt" ]'
rm -rf "$F/proc/77"
echo 3 > "$B/probation"; o=$(menu 8)
check 'delete all: refused while a rollback is pending' 'echo "$o" | grep -q "FAIL: a rollback is pending; nothing deleted" && [ -f "$B/meters-state.txt" ]'
rm -f "$B/probation"
mkdir -p "$B/aatouch-backup/run-9"; echo o1 > "$B/aatouch-backup/run-9/jci__sm__sm.conf.orig"
chmod 555 "$F/usb"; o=$(menu 8); chmod 755 "$F/usb"
check 'delete all: AA TOUCH backups cannot reach the USB: nothing deleted' '[ "$(id -u)" = 0 ] || { echo "$o" | grep -q "FAIL: cannot copy the AA TOUCH backups to the USB; nothing deleted" && [ -f "$B/meters-state.txt" ] && [ -d "$B/aatouch-backup" ]; }'
[ -d "$B" ] || { mkdir -p "$B/aatouch-backup/run-9"; echo o1 > "$B/aatouch-backup/run-9/jci__sm__sm.conf.orig"; rm -rf "$F"/usb/aatouch-backup-*; }   # run as root
o=$(menu 8)
check 'delete all: the folder is gone (logs, settings, runtime, Meters copy), said so' 'echo "$o" | grep -q "Deleted everything CMU TUNE kept" && [ ! -e "$B" ]'
check 'delete all: the AA TOUCH backups were copied to the USB first' '[ "$(cat "$F/usb/aatouch-backup-1/run-9/jci__sm__sm.conf.orig")" = o1 ]'
check 'delete all: the original files are untouched' 'all_same'
o=$(menu 8)
check 'delete all again: nothing to delete, and the menu creates nothing' 'echo "$o" | grep -q "Nothing to delete" && echo "$o" | grep -q "^phase1    : off" && [ ! -e "$B" ]'
o=$(menu 1 3)
check 'after delete all: a new install works from nothing' 'echo "$o" | grep -q "^Phase 1 on" && [ -f "$B/boot.sh" ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(want /jci/sm/sm.conf)" ]'
# The two boot videos cannot be rebuilt from our result, so their originals are kept outside the
# folder a release before 1.6.19 deletes. Its real REMOVE (v1.6.18's menu and library), run on a car this
# release installed, leaves the videos and those originals; this USB then puts them back.
KV=$F/data_persist/cmu-tune-video; OLD=$F/usb/old
cp -r "$PKG" "$OLD"
for n in menu lib.sh; do git -C "$REPO" show "v1.6.18:car/$n" > "$OLD/$n" || bad "setup: v1.6.18 car/$n"; done
for n in manifest.txt stock-md5.txt; do grep -v -e '[.]ivf' -e '^btfast' "$PKG/$n" > "$OLD/$n"; done
old_remove() { printf '%s\n' 4 2 8 0 | "$SHELL_BIN" "$OLD/menu" 2>&1; }
videos_ours() { [ "$(m5 "$TR")" = "$(want /jci/resources/TranLogo.ivf)" ] && [ "$(m5 "$NL")" = "$(want /jci/resources/newLoopLogo.ivf)" ]; }
vid_seen='echo "$o" | grep -v "^[a-z0-9]* *: "; ls -l "$KV" "$B"'
o=$(old_remove)
checkv 'v1.6.18 REMOVE: its folder gone, our videos still there, both originals kept' \
    'echo "$o" | grep -q "Deleted everything" && [ ! -e "$B" ] && videos_ours && cmp -s "$KV/jci__resources__TranLogo.ivf.orig" "$ORIG/jci/resources/TranLogo.ivf" && cmp -s "$KV/jci__resources__newLoopLogo.ivf.orig" "$ORIG/jci/resources/newLoopLogo.ivf"' "$vid_seen"
check 'after v1.6.18 REMOVE: the status says ours is still there (mixed)' 'menu | grep -q "^uiprobe   : mixed"'
o=$(menu 4)
checkv 'after v1.6.18 REMOVE: phase 1 off from this USB brings both videos back, nothing kept' 'echo "$o" | grep -q "^Phase 1 off" && all_same && [ ! -e "$KV" ]' "$vid_seen"
o=$(menu 1 3; old_remove); rm -f "$KV"/*.rec; o=$(menu 4)
checkv 'after v1.6.18 REMOVE, records lost too: recognised by the pinned results, both videos back' 'all_same && [ ! -e "$KV" ]' "$vid_seen"
o=$(menu 1 3; old_remove; menu 1 3)
checkv 'after v1.6.18 REMOVE: INSTALL from this USB takes the videos over' 'videos_ours && menu | grep -q "^uiprobe   : on"' "$vid_seen"
o=$(old_remove); echo 'another tool' >> "$TR"; cp -p "$TR" "$F.logo"; rm -f "$KV"/*.rec; o=$(menu 4)
checkv 'after v1.6.18 REMOVE, a logo of another tool: untouched, its original kept, the other video back' \
    'cmp -s "$TR" "$F.logo" && same jci/resources/newLoopLogo.ivf && cmp -s "$KV/jci__resources__TranLogo.ivf.orig" "$ORIG/jci/resources/TranLogo.ivf"' "$vid_seen"
cp -p "$ORIG/jci/resources/TranLogo.ivf" "$TR"
o=$(menu 1 3; menu 4 2 8)
checkv 'REMOVE from this USB: both folders gone, every file original' 'echo "$o" | grep -q "Deleted everything" && all_same && [ ! -e "$B" ] && [ ! -e "$KV" ]' "$vid_seen"
# a boot logo that was never stock and that nothing of ours ever changed does not hold REMOVE back;
# one changed after our install does: its original is still kept
for p in jci/resources/TranLogo.ivf jci/resources/newLoopLogo.ivf; do
    echo 'custom' >> "$F/$p"; cp -p "$F/$p" "$F.logo"
    o=$(menu 1 3); o=$(menu 4 2 8)
    checkv "custom ${p##*/} from before the install: REMOVE finishes, that logo untouched" 'echo "$o" | grep -q "Deleted everything" && [ ! -e "$B" ] && [ ! -e "$KV" ] && cmp -s "$F/$p" "$F.logo"' "$vid_seen"
    cp -p "$ORIG/$p" "$F/$p"
    o=$(menu 1 3); echo 'later' >> "$F/$p"; o=$(menu 4 2 8)
    checkv "${p##*/} changed after the install: files and its original stay" 'echo "$o" | grep -q "FAIL: uiprobe is foreign; nothing deleted" && [ -d "$B" ] && [ -f "$KV/$(echo "$p" | sed "s@/@__@g").orig" ]' "$vid_seen"
    cp -p "$ORIG/$p" "$F/$p"; o=$(menu 4 2 8)
done
# records lost, a reinstall that writes no new ones, then no confirmed start: the rollback runs from the
# car's own copy, without the USB, and must still know both videos
o=$(menu 1 3); rm -f "$KV"/*.rec "$B"/logs/rollback-*.txt; o=$(menu 3)
check 'videos without records, REINSTALL: still ours' '[ -z "$(ls "$KV"/*.rec 2>/dev/null)" ] && videos_ours'
mv "$PKG" "$F/usb.away"; boot; boot; boot; mv "$F/usb.away" "$PKG"
checkv 'videos without records, automatic rollback without the USB: both original, finished' \
    'same jci/resources/TranLogo.ivf && same jci/resources/newLoopLogo.ivf && [ ! -f "$PROB" ] && grep -q "^result=restored" "$B"/logs/rollback-*.txt' 'cat "$B"/logs/rollback-*.txt; ls -l "$KV"'
rm -f "$B"/logs/rollback-*.txt
rm -rf "$OLD" "$F.logo"; o=$(menu 1 3)
# ---- item btfast (opt-in: the empty file CMUTUNE-BTFAST at the USB root). The tool here is a stand-in with the
# packaged one's interface, whose "settings service" is the file $F/setting (absent: no answer);
# tests/btfast_stock_test.sh runs the packaged tool against the stock server.
check 'btfast: packaged with its pinned md5; off after a normal install, nothing of it on the car' '[ "$(m5 "$PKG/btfast-set")" = "$(cat "$PKG/btfast-set.md5")" ] && menu | grep -q "^btfast    : off" && [ ! -e "$B/btfast-set" ]'
cat "$REPO/tests/btfast/standin.sh" > "$PKG/btfast-set" || exit 1
m5 "$PKG/btfast-set" > "$PKG/btfast-set.md5"
BT=$F/usb/CMUTUNE-BTFAST; val() { cat "$F/setting" 2>/dev/null; }
bt() { menu | sed -n 's/^btfast    : //p'; }
echo 5000 > "$F/setting"; o=$(menu 3)
check 'btfast: reinstall without the file asks nothing and changes nothing' '[ "$(val)" = 5000 ] && [ ! -e "$F/setting.calls" ] && [ "$(bt)" = off ]'
: > "$BT"; rm -rf "$F/jci/bca" "$F/jci/lib"; o=$(menu 3)
check 'btfast: other stock libraries: refused, phase 1 still on' 'echo "$o" | grep -q "not the pinned stock" && echo "$o" | grep -q "WARN: btfast left as it was (off)" && echo "$o" | grep -q "^Phase 1 on" && [ "$(val)" = 5000 ]'
mkdir -p "$F/jci/bca" "$F/jci/lib"; cp "$ROOTFS/jci/bca/svcjcibca.so" "$F/jci/bca/"; cp "$ROOTFS/jci/lib/libjcisettings.so" "$F/jci/lib/"
cp "$PKG/btfast-set.md5" "$F.btpin"; echo 0123456789abcdef0123456789abcdef > "$PKG/btfast-set.md5"; o=$(menu 3)
check 'btfast: a damaged tool is refused' '[ "$(bt)" = off ] && [ "$(val)" = 5000 ] && [ ! -e "$B/btfast-set" ]'
mv "$F.btpin" "$PKG/btfast-set.md5"
echo 3000 > "$F/setting"; o=$(menu 3)
check 'btfast: a foreign value is refused and kept, phase 1 still on' 'echo "$o" | grep -q "is 3000" && [ "$(val)" = 3000 ] && [ "$(bt)" = off ] && echo "$o" | grep -q "^Phase 1 on"'
echo 5000 > "$F/setting"; : > "$F/setting.failon"; o=$(menu 3); rm -f "$F/setting.failon"
check 'btfast: a failed write leaves it off without a record' '[ "$(bt)" = off ] && [ "$(val)" = 5000 ] && ! ls "$B/applied" | grep -q incomingConnTimeout'
o=$(menu 3)
check 'btfast: the file turns it on' '[ "$(val)" = 2000 ] && echo "$o" | grep -q "^on : com/jci" && [ "$(bt)" = on ]'
o=$(menu 3)
check 'btfast: reinstall keeps it on' '[ "$(val)" = 2000 ] && [ "$(bt)" = on ]'
btrec=$(ls "$B"/applied/*incomingConnTimeout*); cp "$btrec" "$F.btrec"
: > "$F/setting.failon"; rm -f "$F/setting.calls"; o=$(menu 3); rm -f "$F/setting.failon"
checkv 'btfast: a reinstall whose reapply fails keeps the setting and its record, and says so' '[ "$(val)" = 2000 ] && [ "$(bt)" = on ] && cmp -s "$btrec" "$F.btrec" && [ -x "$B/btfast-set" ] && ! grep -qx off "$F/setting.calls" && echo "$o" | grep -q "WARN: btfast left as it was (on)" && echo "$o" | grep -q "^Phase 1 on"' 'val; bt; cat "$F/setting.calls"; echo "$o" | grep -i -E "btfast|incomingConn|FAIL"'
# the same failure when the state did not read "on" before: the menu must not undo what setting_on decided
reapply_fails() { : > "$F/setting.failon"; rm -f "$F/setting.calls"; o=$(menu 3); rm -f "$F/setting.failon"; }
btshow() { val; bt; ls "$B/applied" | grep incomingConn; sort "$F/setting.calls" | uniq -c; echo "$o" | grep -i -E "btfast|incomingConn|FAIL"; }
kept() { [ "$(val)" = 2000 ] && [ "$(bt)" = on ] && cmp -s "$btrec" "$F.btrec" && [ -x "$B/btfast-set" ] && ! grep -qx off "$F/setting.calls" && echo "$o" | grep -q "WARN: btfast left as it was (on)"; }
chmod 0644 "$B/btfast-set"; st0=$(bt); reapply_fails
checkv 'btfast: mixed (tool not executable), then the reapply fails: tool repaired, setting and record kept' '[ "$st0" = mixed ] && kept' btshow
o=$(menu 3); rm -f "$btrec"; st0=$(bt); reapply_fails
checkv 'btfast: 2000 without a record, then the reapply fails: kept and recorded' '[ "$st0" = off ] && kept' btshow
# from the stock value setting_on itself goes back, once, also when a cut restore left the record
o=$(menu 3); echo 5000 > "$F/setting"; st0=$(bt); reapply_fails
checkv 'btfast: mixed with 5000 (cut restore), then on fails: stock value confirmed, no record' '[ "$st0" = mixed ] && [ "$(val)" = 5000 ] && [ "$(bt)" = off ] && [ ! -e "$btrec" ] && [ ! -e "$B/btfast-set" ] && [ "$(grep -cx off "$F/setting.calls")" = 1 ] && echo "$o" | grep -q "the stock value is in place"' btshow
# a tool that ends after its write: 5000 has become 2000, not confirmed
cp "$PKG/btfast-set" "$F.bttool"
awk '{print} /setting" \] \|\| exit 1$/ && !d {d=1; print "[ \"$1:$(cat \"$F/setting\")\" != on:5000 ] || { echo 2000 > \"$F/setting\"; exit 1; }"}' "$F.bttool" > "$PKG/btfast-set"
m5 "$PKG/btfast-set" > "$PKG/btfast-set.md5"
rm -f "$F/setting.calls"; o=$(menu 3)
checkv 'btfast: on from 5000 ends after its write: back to 5000, no record' '! cmp -s "$F.bttool" "$PKG/btfast-set" && [ "$(val)" = 5000 ] && [ "$(bt)" = off ] && [ ! -e "$btrec" ] && [ "$(grep -cx off "$F/setting.calls")" = 1 ] && echo "$o" | grep -q "the stock value is in place"' btshow
: > "$F/setting.failoff"; rm -f "$F/setting.calls"; o=$(menu 3); rm -f "$F/setting.failoff"
checkv 'btfast: the same and going back fails too: said so, the record stays for a later restore' '[ "$(val)" = 2000 ] && [ -e "$btrec" ] && [ -x "$B/btfast-set" ] && echo "$o" | grep -q "the stock value is not confirmed"' btshow
o=$(menu 4)
checkv 'btfast: that later restore works' '[ "$(val)" = 5000 ] && [ "$(bt)" = off ] && [ ! -e "$btrec" ]' btshow
cat "$F.bttool" > "$PKG/btfast-set"; m5 "$PKG/btfast-set" > "$PKG/btfast-set.md5"
rm -f "$F.btrec" "$F.bttool"; o=$(menu 3)
# the installed tool with its right bytes but no execute permission
chmod 0644 "$B/btfast-set"; rm -f "$F/setting.calls"; o=$(bt)
check 'btfast: tool not executable on the car: status mixed, not repaired by a status read' '[ "$o" = mixed ] && [ ! -x "$B/btfast-set" ] && [ ! -e "$F/setting.calls" ]'
o=$( (flock -n 8 && "$SHELL_BIN" -c 'HERE=$1; . "$HERE/lib.sh"; setting_off com/jci/blm/bca/incomingConnTimeout' sh "$PKG") 8<> "$F/tmp/.mx5dr-mount.lock" 2>&1); rc=$?
check 'btfast: tool not executable on the car: not repaired while another installer holds the lock' '[ "$rc" != 0 ] && echo "$o" | grep -q "another installer" && [ ! -x "$B/btfast-set" ]'
o=$(menu 3)
check 'btfast: tool not executable on the car: reinstall repairs it' '[ -x "$B/btfast-set" ] && [ "$(val)" = 2000 ] && [ "$(bt)" = on ]'
chmod 0644 "$B/btfast-set"; o=$(menu 4)
checkv 'btfast: tool not executable on the car: phase 1 off restores the stock value' '[ "$(val)" = 5000 ] && [ "$(bt)" = off ] && [ ! -e "$B/btfast-set" ]' 'val; bt; echo "$o" | grep -i -E "btfast|settings"'
rm -f "$B"/logs/rollback-*.txt; o=$(menu 3); echo 2 > "$PROB"; chmod 0644 "$B/btfast-set"
( CMUTUNE_SETTING_WAIT=1; export CMUTUNE_SETTING_WAIT; boot )
checkv 'btfast: tool not executable on the car: the rollback repairs it without the stick' '[ "$(val)" = 5000 ] && [ "$(bt)" = off ] && [ ! -f "$PROB" ] && grep -q "^result=restored" "$B"/logs/rollback-*.txt' 'val; bt; grep -E "btfast|settings|^result" "$B"/logs/rollback-*.txt'
rm -f "$B"/logs/rollback-*.txt; [ "$(bt)" = on ] || o=$(menu 3)
# a status read only reads, whatever is left of the tool on the car and whatever the firmware
blist() { find "$B" -printf '%p %y %m %s %T@\n' | sort; }
cp -p "$F/jci/version.ini" "$F.ver"; sed 's/74.00.324/74.00.331/' "$F.ver" > "$F/jci/version.ini"
for c in missing damaged; do
    if [ "$c" = missing ]; then rm -f "$B/btfast-set" "$B/btfast-set.md5"; else echo '# damaged' > "$B/btfast-set"; fi
    rm -f "$F/setting.calls"; blist > "$F.b1"; o=$(menu); blist > "$F.b2"
    checkv "btfast: tool $c on the car, other firmware: status mixed, nothing written or run" 'echo "$o" | grep -q MISMATCH && echo "$o" | grep -q "^btfast    : mixed" && cmp -s "$F.b1" "$F.b2" && [ ! -e "$F/setting.calls" ]' 'echo "$o" | grep -E "MISMATCH|^btfast"; diff "$F.b1" "$F.b2"'
done
mv "$F.ver" "$F/jci/version.ini"; rm -f "$F.b1" "$F.b2"
o=$( (flock -n 8 && "$SHELL_BIN" -c 'HERE=$1; . "$HERE/lib.sh"; setting_store' sh "$PKG") 8<> "$F/tmp/.mx5dr-mount.lock" 2>&1); rc=$?
check 'btfast: the tool is not put on the car while another installer holds the lock' '[ "$rc" != 0 ] && echo "$o" | grep -q "another installer" && grep -q damaged "$B/btfast-set"'
o=$(menu 4)
check 'btfast: phase 1 off with a damaged tool on the car: restored with the one on the stick' '[ "$(val)" = 5000 ] && [ "$(bt)" = off ] && [ ! -e "$B/btfast-set" ]'
o=$(menu 3)
check 'btfast: on again' '[ "$(val)" = 2000 ] && [ "$(bt)" = on ]'
rm -f "$BT"; o=$(menu 3)
check 'btfast: reinstall without the file turns it off again' '[ "$(val)" = 5000 ] && [ "$(bt)" = off ] && [ ! -e "$B/btfast-set" ]'
: > "$BT"; o=$(menu 3); mv "$F/setting" "$F/setting.away"
check 'btfast: no answer from the service reads mixed, never off' '[ "$(bt)" = mixed ]'
o=$(menu 4)
check 'btfast: phase 1 off without the service is not reported done, the boots retry' 'echo "$o" | grep -q "optional files not all original (btfast" && [ "$(cat "$PROB")" = 3 ]'
o=$(menu 8); check 'btfast: delete all refused while it is not restored' 'echo "$o" | grep -q "nothing deleted" && [ -x "$B/btfast-set" ]'
( CMUTUNE_SETTING_WAIT=1; export CMUTUNE_SETTING_WAIT; boot )
check 'btfast: the rollback without the service stays incomplete' '[ -f "$PROB" ] && grep -q "optional_left=btfast" "$F"/data_persist/cmu-tune/logs/rollback-*.txt'
rm -f "$B"/logs/rollback-*.txt; mv "$F/setting.away" "$F/setting"; boot
check 'btfast: the next boot restores it' '[ "$(val)" = 5000 ] && [ ! -f "$PROB" ] && grep -q "^result=restored" "$B"/logs/rollback-*.txt && [ ! -e "$B/btfast-set" ]'
rm -f "$B"/logs/rollback-*.txt; o=$(menu 3); echo 2 > "$PROB"; rm -f "$BT"; boot
check 'btfast: two unconfirmed boots roll it back too, without the stick' '[ "$(val)" = 5000 ] && [ ! -f "$PROB" ]'
rm -f "$B"/logs/rollback-*.txt; : > "$BT"; o=$(menu 3); echo 2 > "$PROB"; : > "$F/setting.cut"; boot; rm -f "$F/setting.cut"
checkv 'btfast: a rollback cut before its flush stays pending although 5000 is read back' '[ "$(val)" = 5000 ] && [ "$(bt)" = mixed ] && [ -f "$PROB" ] && grep -q "^result=incomplete.*optional_left=btfast" "$B"/logs/rollback-*.txt' 'bt; cat "$B"/logs/rollback-*.txt'
o=$(menu 8); check 'btfast: delete all refused after the cut' 'echo "$o" | grep -q "nothing deleted" && [ -x "$B/btfast-set" ]'
rm -f "$B"/logs/rollback-*.txt; echo 2000 > "$F/setting"; boot   # the restart lost the unflushed value
check 'btfast: the next boot restores what the cut lost' '[ "$(val)" = 5000 ] && [ "$(bt)" = off ] && [ ! -f "$PROB" ] && grep -q "^result=restored" "$B"/logs/rollback-*.txt'
rm -f "$B"/logs/rollback-*.txt; : > "$BT"; o=$(menu 3); echo 3000 > "$F/setting"; o=$(menu 4)
check 'btfast: changed by another tool after apply: foreign, left alone, phase 1 off goes on' '[ "$(bt)" = foreign ] && [ "$(val)" = 3000 ] && echo "$o" | grep -q "^Phase 1 off"'
echo 2000 > "$F/setting"; o=$(menu 4); rm -f "$BT" "$F/setting.calls"
check 'btfast: phase 1 off restores it' '[ "$(val)" = 5000 ] && [ "$(bt)" = off ]'
o=$(menu 1 3)
echo '# another tool through final REMOVE' >> "$CC"; cp -p "$CC" "$F.cc"
o=$(menu 4 2); o=$(menu 8)
checkv 'final REMOVE finishes while foreign check-config.sh stays, with its backup and record on USB' '[ ! -e "$B" ] && cmp -s "$CC" "$F.cc" && cmp -s "$F/usb/radio-backup-1/jci__scripts__check-config.sh.orig" "$ORIG/jci/scripts/check-config.sh" && [ -s "$F/usb/radio-backup-1/jci__scripts__check-config.sh.rec" ]' 'echo "$o"'
cp -p "$ORIG/jci/scripts/check-config.sh" "$CC"; rm -f "$F.cc"

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
