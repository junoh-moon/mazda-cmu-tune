#!/bin/sh
# Host fixture test for the unified touch installer (car/touch.sh, car/README.md "통합 설치기")
# and the USB entry name.
# A stub jci-dialog answers from a script; stub mazda-aa-dr parts (USB trial and touch.sh, the
# car's tools/rebaseline.sh) record calls.
# Usage: sh tests/touch_fixture_test.sh <car sm dir> <stock rootfs>   (after build_package.py --arm-cc)
set -u
REPO=${TOUCH_REPO:-$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)}
PKG=$REPO/out/cmutune
CAR_SM=$1; ROOTFS=$2
SHELL_BIN=${TEST_SHELL:-sh}
pass=0; failn=0
ok() { pass=$((pass+1)); echo "ok   $*"; }
bad() { failn=$((failn+1)); echo "FAIL $*"; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
# checkv <name> <condition> <command>: as check; on a failure it also runs <command> (the state read)
checkv() { if eval "$2"; then ok "$1"; else bad "$1"; eval "$3" 2>&1 | sed 's/^/  | /'; fi; }
tails() { for t; do echo "--- $t"; tail -n 12 "$t"; done; }
# The fixture runs the built package (out/cmutune), not car/: a package built before the last
# change of car/ would test old code. Every car/ file the package carries must be the same bytes.
for f in "$REPO"/car/*; do
    n=${f##*/}; [ -f "$PKG/$n" ] || continue
    cmp -s "$f" "$PKG/$n" || { echo "FAIL out/cmutune/$n is older than car/$n: run tools/build_package.py first"; exit 1; }
done

F=$(mktemp -d); trap 'rm -rf "$F"' EXIT
# On the car /bin/fsync is a link to the stock BusyBox. With qemu-arm -L,
# ash can stat that guest link but an external exec searches the host.
# Route that applet through the stock binary, as car_fixture_test.sh does.
if [ -n "${QEMU_ARM:-}" ]; then
    mkdir -p "$F/stock-tools"
    printf '#!/bin/sh\nexec "%s" -L "%s" "%s/bin/busybox" fsync "$@"\n' \
        "$QEMU_ARM" "$ROOTFS" "$ROOTFS" > "$F/stock-tools/fsync"
    chmod 0755 "$F/stock-tools/fsync"
    PATH=$F/stock-tools:$PATH; export PATH
fi
U=$F/tmp/mnt/sda1
mkdir -p "$F/jci/sm" "$F/jci/gui/framework/js" "$F/jci/gui/apps/system/js" "$F/jci/opera/opera_home" "$F/jci/scripts" "$F/jci/tools" "$F/data/log" \
         "$F/data_persist/mx5-aa-dr" "$F/proc/sys/kernel/random" "$U"
cp "$CAR_SM/../version.ini" "$F/jci/version.ini"
cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"
cp "$ROOTFS/jci/gui/framework/js/Websockets.js" "$F/jci/gui/framework/js/"
cp "$ROOTFS/jci/gui/apps/system/js/systemApp.js" "$F/jci/gui/apps/system/js/"
mkdir -p "$F/jci/gui/common/controls/List2/js" "$F/jci/gui/apps/system/controls/MainMenu/js"
cp "$ROOTFS/jci/gui/common/controls/List2/js/List2Ctrl.js" "$F/jci/gui/common/controls/List2/js/"
cp "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" "$F/jci/gui/apps/system/controls/MainMenu/js/"
cp "$ROOTFS/jci/opera/opera_home/opera.ini" "$F/jci/opera/opera_home/"
cp "$ROOTFS/jci/scripts/stage_1.sh" "$F/jci/scripts/"
mkdir -p "$F/etc/syslog-ng/rules"   # the stock log pattern database (item logquiet adds rules)
cp -p "$ROOTFS/etc/syslog-ng/rules/rules.xml" "$F/etc/syslog-ng/rules/"
mkdir -p "$F/jci/gui/common/js"   # the GUI logger's levels (item logquiet)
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
cp -r "$PKG" "$U/cmutune"
echo cmutune-touch-v1 > "$U/CMUTUNE.ID"
ORIG_SM=$(md5sum "$F/jci/sm/sm.conf" | cut -d' ' -f1)
ORIG_WS=$ROOTFS/jci/gui/framework/js/Websockets.js

# stub dialog: --info returns 0; --confirm / --3-button-dialog return the next scripted answer.
# Its own process name per run (touch.sh dismisses dialogs by name), so two fixtures never meet.
# dpress: kind|left|middle-or-right|third|answer of each answered dialog (button positions).
# dialog.linger: a progress window (--info) stays open until touch.sh dismisses it (killall), as
# touch.sh's own show_progress/dismiss treat the car's jci-dialog --info; a dismissal is logged
# "killed|<text>". The trap comes first, so a window killed before it could log leaves no line.
ANS=$F/answers; DLOG=$F/dialogs; DLG=$F/jci/tools/jd$$
export CMUTUNE_DIALOG=$DLG
cat > "$DLG" <<EOF
#!/bin/sh
[ "\$1" = --info ] && [ -f "$F/dialog.linger" ] && trap 'echo "killed|\$text" >> "$DLOG"; exit 0' TERM
kind=\$1; text=''; l1=''; l2=''; l3=''
for a in "\$@"; do case "\$a" in --text=*) text=\${a#--text=};; --ok-label=*) l1=\${a#--ok-label=};;
    --cancel-label=*) l2=\${a#--cancel-label=};; --button3-label=*) l3=\${a#--button3-label=};; esac; done
if [ "\$text" = FOREIGN ]; then
    echo ready > "$F/dialog.foreign-ready"
    read -r release <&5
    exit 0
fi
echo "\$kind|\$text" >> "$DLOG"; echo "\$kind|\$text" >> "$F/alldialogs"
# dialog.infofail: a progress window that cannot show and ends at once with an error
[ "\$kind" = --info ] && [ -f "$F/dialog.infofail" ] && exit 3
if [ "\$kind" = --info ]; then
    if [ -p "$F/dialog.foreign-ready" ]; then read -r release <&5
    elif [ -f "$F/dialog.linger" ]; then sleep 5 & wait \$!; fi
    exit 0
fi
# dialog.hook: something changes on the car while this screen is open (runs once)
if [ -f "$F/dialog.hook" ] && { [ ! -f "$F/dialog.hook.button" ] ||
    [ "\$l2" = "\$(cat "$F/dialog.hook.button")" ]; }; then
    sh "$F/dialog.hook"
    rm -f "$F/dialog.hook" "$F/dialog.hook.button"
fi
if [ -f "$F/dialog.slow" ]; then u=\$(cut -d' ' -f1 "$F/proc/uptime" | cut -d. -f1); echo "\$((u + 3)).00 1.00" > "$F/proc/uptime"; fi
a=\$(head -n 1 "$ANS" 2>/dev/null); sed -i 1d "$ANS" 2>/dev/null
[ -n "\$a" ] || { echo NO_ANSWER >> "$DLOG"; echo "\$kind|\$l1|\$l2|\$l3|9" >> "$F/dpress"; exit 9; }
echo "\$kind|\$l1|\$l2|\$l3|\$a" >> "$F/dpress"
exit "\$a"
EOF
# stub mazda-aa-dr: trial at the USB root (menu 1 installs the rebaseline stub and pins the
# current files); the car's tools/rebaseline.sh compares a pin file with the current sm files.
# reb.mode: tripped | runtime | policy | "<rc> <result>" (register only); reb.fail1: one partial.
cat > "$F/reb.stub" <<EOF
#!/bin/sh
sum() { cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1; }
mode=\$(cat "$F/reb.mode" 2>/dev/null)
if [ "\${1:-}" = --check ]; then
  echo C >> "$F/reb.calls"
  [ ! -f "$F/reb.hook" ] || sh "$F/reb.hook"   # something changes on the car during this check
  # as the real rebaseline.sh: a pending transaction is reported before any stop state
  [ -e "$F/data_persist/mx5-aa-dr/pending" ] && { echo result=unknown:pending; exit 1; }
  # reb.tripct: AA DR stops itself once the sm files differ from its pins (during this INSTALL)
  [ -f "$F/reb.tripct" ] && [ "\$(sum)" != "\$(cat "$F/pin")" ] && { echo result=tripped:reset_reports; exit 2; }
  # reb.guardct: the guard turns unreadable once the sm files differ from its pins
  [ -f "$F/reb.guardct" ] && [ "\$(sum)" != "\$(cat "$F/pin")" ] && { echo result=unknown:guard; exit 1; }
  case "\$mode" in
    tripped) echo result=tripped:reset_reports; exit 2;;
    runtime) echo result=unknown:runtime_disabled; exit 1;;
    policy) echo result=unknown:unsupported_policy; exit 1;;
    pending) echo result=unknown:pending; exit 1;;
    notenabled) echo result=unknown:not_enabled; exit 1;;
    rdpending) echo result=unknown:runtime_disabled_pending; exit 1;;
    guard) echo result=unknown:guard; exit 1;;
    broken) exit 2;;   # a truncated rebaseline.sh: sh exits 2 with no output
  esac
  [ "\$(sum)" = "\$(cat "$F/pin")" ] && { echo result=match; exit 0; }
  echo result=mismatch:baseline_edited:sm.conf; exit 4
fi
echo R >> "$F/reb.calls"
if [ -f "$F/reb.fail1" ]; then rm -f "$F/reb.fail1"
  # reb.movepin: the partial run had already published pins for the current files
  if [ -f "$F/reb.movepin" ]; then rm -f "$F/reb.movepin"; sum > "$F/pin"; chmod 555 "$F/jci/gui/framework/js"; fi
  echo 'mx5dr: enable failed' >&2; echo result=partial:enable; exit 3; fi
case "\$mode" in
  tripped) echo result=tripped:reset_reports; exit 2;;
  runtime) echo result=precheck_failed:runtime_disabled; exit 1;;
  policy) echo result=precheck_failed:unsupported_policy; exit 1;;
  [0-9]*) echo "result=\${mode#* }"; exit "\${mode%% *}";;
esac
sum > "$F/pin"; echo 'Re-registered'; echo result=done
EOF
MX=$F/data_persist/mx5-aa-dr
install_mx5dr() {   # what trial menu 1 leaves behind: rebaseline.sh, version=, pins on the current files
    mkdir -p "$MX/tools"; cp "$F/reb.stub" "$MX/tools/rebaseline.sh"
    printf 'mode=BETA\npolicy=persistent\nversion=%s\n' "${1:-1.0.4}" > "$MX/installed.txt"
    cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1 > "$F/pin"
}
legacy_mx5dr() { rm -rf "$MX/tools"; printf 'mode=BETA\npolicy=persistent\n' > "$MX/installed.txt"; }
cat > "$U/trial" <<EOF
#!/bin/sh
args=\$(cat | tr '\n' ' ')
echo "\$args" >> "$F/trial.calls"
case "\$args" in
  '1 0 '|'1 ') if [ -f "$F/trial.fail" ]; then echo 'FAIL: install'; exit 1; fi
               if [ -e "$MX/pending" ]; then echo 'FAIL: an interrupted transaction is pending'; exit 1; fi
               rm -f "$F/reb.mode"   # a reinstall clears a trip or a stop request
               mkdir -p "$MX/tools"; cp "$F/reb.stub" "$MX/tools/rebaseline.sh"
               # as install.sh: a fresh backup=<time>-<pid> line, so each install rewrites the file differently
               printf 'mode=BETA\npolicy=persistent\nbackup=%s\nversion=%s\n' "\$\$" "\$(cat "$U/bundle-version")" > "$MX/installed.txt"
               # trial.failenable: files published, then the guard enable fails (pins not bound)
               if [ -f "$F/trial.failenable" ]; then echo 'FAIL: Enable command failed'; exit 1; fi
               cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1 > "$F/pin"
               if [ -f "$F/trial1.hook" ]; then sh "$F/trial1.hook"; fi
               echo 'Installation finished';;
  '3 ') n=\$(ls "$U"/mx5dr-logs-*.sha256 2>/dev/null | wc -l)
       if [ -f "$F/trial.savefail" ]; then : > "$U/mx5dr-logs-x\$n.tar.gz.partial"; echo 'FAIL: export'; exit 0; fi
       : > "$U/mx5dr-logs-x\$n.tar.gz"; echo x > "$U/mx5dr-logs-x\$n.tar.gz.sha256"; echo 'Saved'
       # trial 3's result fields: as every real run prints them (aa-dr/packaging/trial,
       # finish_and_export), or a test's own (wireless, failures)
       if [ -f "$F/trial3.extra" ]; then cat "$F/trial3.extra"; else printf 'finish_exit=0\nexport_exit=0\nprune_exit=0\n'; fi;;
  '4 ') [ -f "$F/trial.rmfail" ] || rm -f "$MX/installed.txt" "$MX/pending"; [ -f "$F/trial4.hook" ] && sh "$F/trial4.hook"; echo 'Removed';;
  '6 6 ') if [ ! -e "$MX" ] && [ ! -e "$F/data_persist/waa" ]; then echo 'Nothing to delete: the package'; exit 0; fi
          if [ -f "$F/purge.noreport" ]; then rm -rf "$F/data_persist/waa" "$MX"; echo 'Cannot write the final purge-result.txt'; exit 1; fi
          if [ -f "$F/purge.ok" ]; then rm -rf "$F/data_persist/waa" "$MX"
              printf 'purge_schema=1\nstatus=finished\nboot_id=%s\nresult=finished\n' "\$(cat "$F/proc/sys/kernel/random/boot_id")" > "$U/purge-result.txt"
              echo 'Package directory absent'; exit 0; fi
          if [ -f "$F/trial.purgefail" ]; then echo 'Refused, nothing deleted: process 1 uses a package file (maps); reboot with 5 first'
          elif [ -f "$MX/installed.txt" ]; then echo 'Refused, nothing deleted: guard/persist present; run 4, then 5, first'
          else rm -rf "$MX"; echo 'Package directory absent'; fi;;
  *) echo "unexpected trial input"; exit 1;;
esac
EOF
echo "echo mx5dr-touch >> '$F/trial.calls'" > "$U/touch.sh"
echo 1.0.4 > "$U/bundle-version"
chmod +x "$DLG"
install_mx5dr

# AA touch package (oem-aa-mod layout; contents are placeholders) and the car's AA touch files
AP=$U/third_party/oem-aa-mod; mkdir -p "$AP/resources" "$F/etc"
for f in libpatch-blmjciaapa.so libpatch-svcjcinavi.so libpatch-aap_service.so; do echo "$f" > "$AP/$f"; done
printf 'touch = true\nuse_protocol_v1_6 = true\n' > "$AP/resources/libpatch.conf"
printf 'oem-aa-mod 0.10.0 (AGPL-3.0)\n' > "$AP/SOURCE.txt"
for f in aap_system_attributes.xml aap_system_attributes_UCP.xml; do echo "pkg $f" > "$AP/resources/$f"; cp "$ROOTFS/etc/$f" "$F/etc/$f"; done
OA=$F/data_persist/oem-aa-mod
aa_on() { mkdir -p "$OA"; for f in libpatch-blmjciaapa.so libpatch-svcjcinavi.so libpatch-aap_service.so libpatch.conf; do echo x > "$OA/$f"; done; }
aa_on   # the car export's sm files already carry the oem-aa-mod lines
# Common.js and the two speed-restriction keys; TouchTune stub (its real installer is GPL, tested upstream)
mkdir -p "$F/jci/gui/common/js" "$F/sys/class/nvram/nv-config/keys"
cp "$ROOTFS/jci/gui/common/js/Common.js" "$F/jci/gui/common/js/Common.js"
awk '$0 == "        \"Global.AtSpeed\" : this._AtSpeedMsgHandler.bind(this)," { print "        // MZD_TOUCH_WHILE_DRIVING \"Global.AtSpeed\" : this._AtSpeedMsgHandler.bind(this),"; next } { print }' \
    "$ROOTFS/jci/gui/common/js/Common.js" > "$F/Common.patched.js"
echo disable > "$F/sys/class/nvram/nv-config/keys/lvds_speed_restriction"   # as the owner's car: LVDS only
TTD=$U/third_party/touchtune; mkdir -p "$TTD/lib" "$TTD/patches"
TT_UP='$(S=${HOME%root};echo touchtune-entry).up'
echo "$TT_UP" > "$TTD/LAUNCHER.NAME"; echo entry > "$TTD/LAUNCHER.bin"
for f in PAYLOAD.SHA256 TOUCHTUNE.ID VERSION lib/touchtune-helpers.sh patches/touch-while-driving.sh; do echo "$f" > "$TTD/$f"; done
: > "$TTD/jci-autoupdate"
cat > "$TTD/install-patches.sh" <<EOF
#!/bin/sh
echo "\$*" >> "$F/tt.calls"
here=\$(dirname "\$0"); [ -f "\$here/\$(cat "\$here/LAUNCHER.NAME")" ] && echo staged-entry >> "$F/tt.calls"
[ -f "$F/tt.hook" ] && sh "$F/tt.hook"
[ -f "$F/tt.fail" ] && exit 1
[ -f "$F/tt.failkey" ] && { echo disable > "$F/sys/class/nvram/nv-config/keys/bus_bcm_speed_restriction"; exit 1; }
cp "$F/Common.patched.js" "$F/jci/gui/common/js/Common.js"
echo disable > "$F/sys/class/nvram/nv-config/keys/lvds_speed_restriction"
echo disable > "$F/sys/class/nvram/nv-config/keys/bus_bcm_speed_restriction"
[ -f "$F/tt.norestart" ] && exit 1
echo safereboot >> "$F/tt.calls"
EOF
dt_on() { cp "$F/Common.patched.js" "$F/jci/gui/common/js/Common.js"; echo disable > "$F/sys/class/nvram/nv-config/keys/bus_bcm_speed_restriction"; echo disable > "$F/sys/class/nvram/nv-config/keys/lvds_speed_restriction"; }
dt_off() { cp "$ROOTFS/jci/gui/common/js/Common.js" "$F/jci/gui/common/js/Common.js"; rm -f "$F/sys/class/nvram/nv-config/keys/bus_bcm_speed_restriction"; }
mkdir -p "$F/usr/bin"; printf '#!/bin/sh\necho "   int32 100"\n' > "$F/usr/bin/dbus-send"; chmod +x "$F/usr/bin/dbus-send"

export CMUTUNE_ROOT=$F CMUTUNE_WAIT_MAX=0 CMUTUNE_REBOOT_WAIT=1 CMUTUNE_TT_SETTLE=0 CMUTUNE_OPENSSL=${TEST_OPENSSL:-$(command -v openssl)}
LOG_U=$U/cmutune-touch-log.txt
TOUCH_SCRIPT=$U/cmutune/touch.sh
# The background dialogs and detached reboot watcher inherit fd 6 from this
# invocation. Wait for EOF before reading or truncating their logs. The pipe
# also tracks children that have forked and have yet to exec.
run_touch() {
    : > "$DLOG"; : > "$LOG_U"; : > "$F/dpress"; printf '%s\n' "$@" > "$ANS"
    : "$( $SHELL_BIN "$TOUCH_SCRIPT" 6>&1 >/dev/null 2>&1 )"
}
touch_run() { run_touch "$@"; }
m5() { md5sum "$1" | cut -d' ' -f1; }
ORACLE=$REPO/out/cmutune-oracle   # host patcher results for this car (tools/build_package.py)
want() { awk -v t="$1" '$1==t {print $3}' "$ORACLE/expected.txt"; }
calls() { cat "$F/trial.calls" 2>/dev/null | tr '\n' '|'; }
regs() { n=$(grep -c "^R" "$F/reb.calls" 2>/dev/null); echo "${n:-0}"; }
pin_ok() { [ "$(cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1)" = "$(cat "$F/pin")" ]; }
repin() { cat "$F/jci/sm/sm.conf" "$F/jci/sm/sm_WCP.conf" | md5sum | cut -d' ' -f1 > "$F/pin"; }
reset() { rm -f "$F/trial.calls" "$F/trial.calls.kind" "$F/reb.calls" "$F/reb.mode" "$F/reb.fail1" "$F/tt.calls" "$F/tt.fail" "$F/tt.norestart" "$F/tt.failkey" "$F/reb.tripct" "$F/reb.guardct" "$F/trial.fail" "$F/trial.rmfail" "$F/trial.savefail" "$F/trial.purgefail"; }
sm_is() { [ "$(m5 "$F/jci/sm/sm.conf")" = "$1" ]; }
P1_SM=$(want /jci/sm/sm.conf)
left() { [ ! -s "$ANS" ]; }

PROF_ON=$(want /jci/scripts/stage_1.sh)
prof_on() { [ "$(m5 "$F/jci/scripts/stage_1.sh")" = "$PROF_ON" ]; }
restarted() { grep -q "^restart: requested" "$LOG_U"; }
PRB=$F/data_persist/cmu-tune/probation
RB=$F/data_persist/cmu-tune/logs; BK=$F/data_persist/cmu-tune/backup

car_v() { sed -n "s/^version=//p" "$MX/installed.txt" 2>/dev/null; }
ct_on() { sm_is "$P1_SM" && prof_on; }
# the satellite radio's two voice plugins (CMU TUNE item xmvoice): under their stock names, or renamed
XP=$F/jci/vui/plugins; XR=$ROOTFS/jci/vui/plugins
xm_stock() { for n in satradio xmaudio; do cmp -s "$XP/vui_plugin_$n.so" "$XR/vui_plugin_$n.so" && [ ! -e "$XP/vui_plugin_$n.cmutune-off" ] || return 1; done; }
NR=$F/jci/mmui/uia/libjciuiasystem.so; NR0=$ROOTFS/jci/mmui/uia/libjciuiasystem.so
CPL=$F/jci/carplay/blmjcicarplay.so   # CMU TUNE item cpidle
UM=$F/jci/usbmgr/svcjciusbmgr.so   # CMU TUNE item usbquiet
nr_stock() { cmp -s "$NR" "$NR0" && cmp -s "$CPL" "$ROOTFS/jci/carplay/blmjcicarplay.so" && cmp -s "$UM" "$ROOTFS/jci/usbmgr/svcjciusbmgr.so"; }
nr_on() { [ "$(m5 "$NR")" = "$(want /jci/mmui/uia/libjciuiasystem.so)" ] && [ "$(m5 "$CPL")" = "$(want /jci/carplay/blmjcicarplay.so)" ] && [ "$(m5 "$UM")" = "$(want /jci/usbmgr/svcjciusbmgr.so)" ]; }
xm_hidden() { for n in satradio xmaudio; do cmp -s "$XP/vui_plugin_$n.cmutune-off" "$XR/vui_plugin_$n.so" && [ ! -e "$XP/vui_plugin_$n.so" ] || return 1; done; }
dt_is_on() { cmp -s "$F/jci/gui/common/js/Common.js" "$F/Common.patched.js"; }
tt_ran() { grep -q '^touch-while-driving$' "$F/tt.calls" 2>/dev/null; }
kinds() { cat "$F/trial.calls" 2>/dev/null | tr '\n' '|'; }
STOCK_SM=$ROOTFS/jci/sm; CAR_SUM=$(m5 "$CAR_SM/sm.conf")

# one function of the package's touch.sh, as it is (for the checks that call it directly)
tfn() { awk -v n="$1() {" 'index($0, n) == 1 { p = 1; print; if ($0 !~ /\{ *(#.*)?$/) exit; next } p { print; if ($0 == "}") exit }' "$U/cmutune/touch.sh"; }

# rebaseline.sh reports partial:cleanup even after guard verify succeeded. The
# first screen reads registration again for both this and an earlier failure.
for stage in cleanup enable; do
    msg=$( { tfn reg_msg; echo "REG_WHY=partial:$stage; reg_msg"; } | "$SHELL_BIN")
    check "partial registration ($stage): first screen checks AA DR, no forced reinstall" \
        'echo "$msg" | grep -q "first screen" && ! echo "$msg" | grep -Ei "stays off|REINSTALL"'
done

# version order (README.md "시험판"): a test build is <last official>.<n>, between that release and
# the next; X.Y.Z-tag.N stays below X.Y.Z; anything else is no version (exit 2)
{ tfn ver_lt; cat <<'VL'
for p in 1.2.16-rc.1:1.2.16 1.2.16:1.2.16.1 1.2.16.1:1.2.16.2 1.2.16.2:1.2.17 1.2.16.9:1.2.16.10 \
         1.2.16.1-dev.5:1.2.16.1 1.2.16-dev.9:1.2.16.1 1.0.25:1.0.25.1 1.2.9.3:1.2.10; do
    a=${p%:*}; b=${p#*:}; ver_lt "$a" "$b"; r1=$?; ver_lt "$b" "$a"; r2=$?
    echo "lt $a $b $r1 $r2"
done
for p in 1.2.16.1:1.2.16.1 1.2.16:1.2.16; do ver_lt "${p%:*}" "${p#*:}"; echo "eq $p $?"; done
for v in 1.2 1.2.16.1.1 v1.2.16 1.2.16. 1.2.16.x; do ver_lt "$v" 1.2.16; echo "bad $v $?"; done
VL
} > "$F/verlt.sh"
VL_OUT=$($SHELL_BIN "$F/verlt.sh" 2>&1)
checkv 'version order: X.Y.Z-tag.N < X.Y.Z < X.Y.Z.1 < X.Y.Z.2 < X.Y.(Z+1); equal is not older; others exit 2' \
    '[ "$(echo "$VL_OUT" | grep -c "^lt .* 0 1$")" = 9 ] && [ "$(echo "$VL_OUT" | grep -c "^eq .* 1$")" = 2 ] && [ "$(echo "$VL_OUT" | grep -c "^bad .* 2$")" = 5 ]' \
    'echo "$VL_OUT"'

# 1. first screen A (the car as it is: AA touch on, LVDS only, CMU TUNE off, AA DR current)
# The wireless-only stock fixture takes the setup above without the radio-trial cases.
if [ ! -s "$PKG/recipes/wl12xx-diag.grow" ] || [ ! -s "$PKG/recipes/wl12xx-diag.ours" ]; then
    echo 'FAIL touch fixture requires the diagnostic Wi-Fi recipe: rebuild with tools/build_package.py --arm-cc'
    exit 1
fi
XDG_RUNTIME_DIR=/tmp/s183-private-display touch_run 0 0
check 'screen A: one row per part with what INSTALL does' 'grep -qE "CMU TUNE +not installed +ADD" "$DLOG" && grep -qE "AA DR +1\.0\.4 +OK" "$DLOG" && grep -qE "AA TOUCH +installed +OK" "$DLOG" && grep -qE "DRIVE TOUCH +not set +ADD" "$DLOG" && grep -q "INSTALL: marked items" "$DLOG"'
check 'screen A: MORE, CLOSE changes nothing' 'sm_is "$CAR_SUM" && ! prof_on && [ ! -f "$F/tt.calls" ] && ! restarted && left'
# every dialog is one touch-log row: its first text line, uptime shown and answered, the button
checkv 'touch log: one row per screen with the button pressed' '[ "$(grep -c "^screen: " "$LOG_U")" = 2 ] && grep -q "^screen: CMU TUNE .* | shown=123 answered=123 button=MORE$" "$LOG_U" && grep -q "^screen: More | shown=123 answered=123 button=CLOSE$" "$LOG_U"' 'grep "^screen" "$LOG_U"'
# step times on the menu's blocks; once per start, the environment the dialog runs in
checkv 'touch log: menu blocks carry their uptime span' 'grep -q "^== menu  exit=0 uptime=123-123$" "$LOG_U"' 'grep "^== menu" "$LOG_U"'
check 'touch log: launcher reports environment presence only' 'grep -q "^touch: env .*XDG_RUNTIME_DIR=set" "$LOG_U" && ! grep -q "s183-private-display" "$LOG_U"'
# every first-screen row fits the screen's 36 columns (adv14 D1: CHECK took a row to 37, UPDATE
# and REPAIR to 38): every text plan() and waa_plan() can put in a row (versions as long as
# 1.0.14; "<old> > <new>" also with the test build 1.2.16.10), with every name and every action
# word, INSTALL included, through the real row()
rw_texts() { awk '/^plan\(\) \{/ {p = 1} /^# AA DR.s state, classified/ {p = 0} !p {next}
    { l = $0; while (match(l, /(ct|dr|at|dt|wt)=("[^"]*"|\047[^\047]*\047)/)) {
        t = substr(l, RSTART, RLENGTH); l = substr(l, RSTART + RLENGTH); sub(/^[a-z]+=/, "", t); t = substr(t, 2, length(t) - 2)
        u = t; gsub(/\$\([^)]*\)|\$\{[^}]*\}|\$[a-z_]+/, "1.0.14", t); print t
        gsub(/\$\([^)]*\)|\$\{[^}]*\}|\$[a-z_]+/, "1.2.16.10", u); if (u ~ / > /) print u } }' "$U/cmutune/touch.sh" | sort -u; }
rw_names() { awk '{ l = $0; while (match(l, /"[A-Z][A-Z ]*\|\$|row "[A-Z][A-Z ]*"/)) { t = substr(l, RSTART, RLENGTH); l = substr(l, RSTART + RLENGTH)
    gsub(/^row "|"$|^"|\|\$$/, "", t); print t } }' "$U/cmutune/touch.sh" | sort -u; }
rw_words() { { sed -n 's/.*w=\([A-Z][A-Z]*\).*/\1/p' "$U/cmutune/touch.sh"; grep -o 'w=[A-Z][A-Z]*;' "$U/cmutune/touch.sh" | tr -d 'w=;'; echo INSTALL; } | sort -u; }
{ tfn row; rw_names | while IFS= read -r n; do rw_texts | while IFS= read -r t; do rw_words | while IFS= read -r w; do
    printf 'row "%s" "%s" "%s"\n' "$n" "$t" "$w"; done; done; done; } > "$F/rows.sh"
$SHELL_BIN "$F/rows.sh" > "$F/rows.out" 2>&1
checkv 'first screen: every row variant fits 36 columns (all names, texts and action words)' '[ "$(wc -l < "$F/rows.out")" -ge 300 ] && awk "length(\$0) > 36 {bad = 1} END {exit bad}" "$F/rows.out" && grep -q "^DRIVE TOUCH  changed by tool CHECK$" "$F/rows.out" && grep -q "^AA DR        failed > 1.0.14 INSTALL$" "$F/rows.out"' 'echo "$(wc -l < "$F/rows.out") rows"; awk "length(\$0) > 36" "$F/rows.out" | sort -u | head -n 20; rw_words | tr "\n" " "; echo; rw_names | tr "\n" "|"'
# a test build (README.md "시험판") makes "<old> > <new>" too long for the row: only the new
# number is shown; a row that fits keeps the old number
{ tfn row; for n in "CMU TUNE" "AA DR"; do printf 'row "%s" "%s" UPDATE\n' "$n" "1.2.16 > 1.2.16.1" "$n" "1.2.16.1 > 1.2.16.2" "$n" "1.2.15 > 1.2.16"; done
  # the other texts with a long version, each with the word plan() gives it
  printf 'row "%s" "%s" %s\n' "CMU TUNE" "1.2.16.10 (newer)" OK "AA DR" "1.2.16.10 (newer)" OK "AA DR" "1.2.16.10, no copy" OK "AA DR" "1.2.16.10 stopped" CHECK; } > "$F/rowt.sh"
$SHELL_BIN "$F/rowt.sh" > "$F/rowt.out" 2>&1
checkv 'first screen: a test build row fits 36 columns and shows the new number' 'awk "length(\$0) > 36 {bad = 1} END {exit bad}" "$F/rowt.out" && [ "$(grep -c "^CMU TUNE     1\.2\.16\.1  *UPDATE$" "$F/rowt.out")" = 1 ] && [ "$(grep -c "^AA DR        1\.2\.16\.2  *UPDATE$" "$F/rowt.out")" = 1 ] && grep -q "^AA DR        1\.2\.15 > 1\.2\.16 UPDATE$" "$F/rowt.out" && grep -q "^AA DR        1\.2\.16\.10 stopped CHECK$" "$F/rowt.out" && [ "$(wc -l < "$F/rowt.out")" = 10 ]' 'cat "$F/rowt.out"'
# every line of every screen text fits 36 columns (adv14c E6): tests/touch_screen_width.py reads
# the texts from touch.sh itself; the list of changed parts of a failure screen comes from the real
# compare_to_start with all five parts changed (its longest value)
printf 'CMU_TUNE|a\nAA_DR|a\nAA_TOUCH|a\nDRIVE_TOUCH|a\nWIRELESS_AA|a\nsm|a\n' > "$F/cw.snap0"
{ printf 'OUT=%s/cw\n' "$F"; tfn compare_to_start
  echo 'snap() { printf "CMU_TUNE|b\nAA_DR|b\nAA_TOUCH|b\nDRIVE_TOUCH|b\nWIRELESS_AA|b\nsm|b\n"; }; compare_to_start; printf "%s" "$PARTS"'; } > "$F/cw.sh"
CW_PARTS=$($SHELL_BIN "$F/cw.sh" 2>&1)
checkv 'every screen text: each line within 36 columns (all dialog texts, longest values)' 'python3 -I "$REPO/tests/touch_screen_width.py" "$U/cmutune/touch.sh" "PARTS=$CW_PARTS" > "$F/cw.out" 2>&1' 'echo "PARTS=$CW_PARTS"; cat "$F/cw.out"'
touch_run
check 'dialog closed: nothing changed' 'sm_is "$CAR_SUM" && grep -q NO_ANSWER "$DLOG"'
check 'touch log: a dialog without an answer says so' 'grep -q "^screen: CMU TUNE .* button=none(9)$" "$LOG_U"'
# the first screen reads the car once: one status run of the menu (each took 2-7 s at boot on the
# car, five of them took the first screen from about 34 s to about 83 s after power-on: touch log of
# upload cmu-20261122-slhx, boots 67 and 68)
status_runs() { grep -c '^== menu  exit=' "$LOG_U"; }
checkv 'first screen: one status run of the menu before it' '[ "$(status_runs)" = 1 ]' 'grep "^== menu" "$LOG_U"'
# a window at once, before the readings of the first screen (10-21 s at boot on the car, touch log
# of upload cmu-20261124-EQA7); it says nothing changes before a press
checkv 'first screen: a progress window comes first, before the readings' 'head -n 1 "$DLOG" | grep -q "^--info|Checking the car\.\.\." && awk "{gsub(/\\\\n/, \" \"); printf \"%s \", \$0}" "$DLOG" | grep -q "^--info|Checking the car\.\.\.  Nothing changes until you press a button\. --"' 'head -n 3 "$DLOG"'
# the stock update scanner starts the script on core 0 only: it and its children may use both cores
checkv 'touch: runs on both cores (core 0 alone is busy at boot)' 'grep -q "^touch: env .* cpus=0-1$" "$LOG_U"' 'grep "^touch: env" "$LOG_U"'
reset

# 2. INSTALL: CMU TUNE on, AA DR registered, TouchTune last; its SafeReboot is the only restart
for radio_file in jci/scripts/start_wifi.sh jci/scripts/check-config.sh \
    lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko \
    lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin; do
    mkdir -p "$F/${radio_file%/*}"; cp -p "$ROOTFS/$radio_file" "$F/$radio_file"
done
mkdir -p "$F/data_persist/cmu-tune/radio"; : > "$F/data_persist/cmu-tune/radio/initializing"
mkdir -p "$F/lib/firmware/updates"; : > "$F/lib/firmware/updates/foreign"
# radio_clean_images (car/lib.sh) removes this older image. A diagnostic
# marker must not mask it when an earlier removal left both stages off.
: > "$F/data_persist/cmu-tune/radio/fw-tim.bin"
touch_run 0
checkv 'radio image beside initializing: offer FIX, LATER keeps the image' \
    'grep -q "FIX puts the original files back" "$DLOG" && [ -f "$F/data_persist/cmu-tune/radio/fw-tim.bin" ] && ! restarted' 'tails "$DLOG"'
rm -f "$F/data_persist/cmu-tune/radio/fw-tim.bin"
: > "$F/dialog.linger"; touch_run 1; rm -f "$F/dialog.linger"
checkv 'radio initializing alone: INSTALL is offered without FIX' \
    'grep -q "^plan: " "$LOG_U" && ! grep -q "FIX puts the original files back" "$DLOG"' 'tails "$DLOG"'
checkv 'foreign search folder: no challenger setup notice' \
    '! grep -q "Wi-Fi firmware setup skipped" "$DLOG" && left' 'tails "$DLOG"'
checkv 'an interrupted diagnostic init adds no notice: the next start settles it by itself' \
    'grep -q "^--info|Done. Restarting" "$DLOG" && ! grep -q "Wi-Fi changes paused" "$DLOG" && left' 'tails "$DLOG"'
# Other cases start with the original fixture, which has no radio target scripts.
rm -f "$F/jci/scripts/start_wifi.sh" "$F/jci/scripts/check-config.sh" "$F/lib/firmware/updates/foreign"
# the INSTALL press plans again from the car (the car can change while the first screen is open)
# with one status run, and the start snapshot right after it uses that same reading
press_runs() { awk '/^plan: / {p++} p >= 1 && /^== menu  exit=/ {n++} /^== install: start/ {exit} END {print n + 0}' "$LOG_U"; }
checkv 'install: one status run before the first screen, one for the INSTALL press' '[ "$(awk '"'"'/^plan: / {exit} /^== menu  exit=/ {n++} END {print n + 0}'"'"' "$LOG_U")" = 1 ] && [ "$(press_runs)" = 1 ] && [ "$(grep -c "^plan: " "$LOG_U")" = 2 ]' 'grep -e "^== menu" -e "^plan: " -e "^== install" "$LOG_U"'
# a menu choice (turn on, export, ...) runs that choice only: no status page around it
checkv 'install: menu choices print no status page (one per status run only)' '[ "$(grep -c "^firmware  :" "$LOG_U")" = "$(status_runs)" ] && grep -q "^== menu 3 " "$LOG_U"' 'grep -e "^== menu" -e "^firmware  :" "$LOG_U"'
check 'install: no question after INSTALL, progress shown' 'grep -q "Installing 1 of 3" "$DLOG" && grep -q "Installing 3 of 3" "$DLOG" && left'
# a window at the press itself, before the wireless check and the plan (19 s without one on the car)
checkv 'install: a progress window at once on the press, before the plan' '[ "$(grep -n -e "^--info|Checking the car before" -e "^--info|Installing 1 of" -e "^--3-button-dialog|" -e "^--confirm|" "$DLOG" | cut -d"|" -f1 | cut -d: -f2 | tr "\n" " ")" = "--confirm --info --info " ]' 'cat "$DLOG"'
# the plan's reading of AA DR (rebaseline.sh --check) serves the start snapshot: nothing changed
checkv 'install: AA DR read once at the press (the start snapshot reuses the plan'"'"'s reading)' '[ "$(grep -c "^press: AA DR reading reused (match)$" "$LOG_U")" = 1 ] && [ "$(awk "/^plan: / {p++} p >= 1 && /^== mx5dr rebaseline --check exit/ {n++} /^== install: start/ {exit} END {print n + 0}" "$LOG_U")" = 1 ]' 'grep -e "^plan" -e "^== mx5dr rebaseline" -e "^== install" "$LOG_U"'
check 'install: CMU TUNE on, AA DR follows the new files' 'ct_on && [ "$(regs)" -ge 1 ] && pin_ok'
check 'install: the two XM voice plugins are renamed' 'xm_hidden'
for p in $GUI_FILES; do
    check "touch INSTALL edits $p" '[ "$(m5 "$F/$p")" = "$(want "/$p")" ]'
done
check 'install: the no-radio, CarPlay idle-wait and bounded root-hub recovery edits are in their libraries' 'nr_on'
check 'install: TouchTune ran last from a /tmp copy with its entry restored, and set drive touch' 'tt_ran && grep -q "^staged-entry$" "$F/tt.calls" && dt_is_on'
checkv 'install: no second restart after TouchTune' '! restarted' 'tails "$LOG_U"'
checkv 'install: the progress window says it restarts, and stays until the restart' 'grep -q "^--info|Done. Restarting" "$DLOG" && ! grep -q "^killed|Done. Restarting" "$DLOG"' 'tails "$DLOG"'
checkv 'install: TouchTune'"'"'s restart is watched' 'grep -q "^touchtune: it requested the restart; watcher armed" "$LOG_U"' 'tails "$LOG_U"'
check 'install: watcher fires if the unit is still up' 'grep -q "still up 1 s after SafeReboot" "$LOG_U"'
reset

# 2b. AA DR changes while the press is planned (a file of its guard, during the plan's check): the
# start snapshot reads it again
printf '4\n2\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1; cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"; aa_on; dt_on; repin
rm -f "$F/reb.calls"
printf 'n=$(grep -c C "%s/reb.calls"); [ "$n" != 2 ] || { mkdir -p "%s/guard"; echo x >> "%s/guard/changed"; }\n' "$F" "$MX" "$MX" > "$F/reb.hook"
: > "$F/dialog.linger"; touch_run 1; rm -f "$F/dialog.linger" "$F/reb.hook" "$MX/guard/changed"
checkv 'install, AA DR changed during the plan: the start snapshot reads it again' '! grep -q "^press: AA DR reading reused" "$LOG_U" && [ "$(awk "/^plan: / {p++} p >= 1 && /^== mx5dr rebaseline --check exit/ {n++} /^== install: start/ {exit} END {print n + 0}" "$LOG_U")" = 2 ]' 'grep -e "^plan" -e "^== mx5dr rebaseline" -e "^== install" "$LOG_U"'
reset

# 3. screen B: everything current; SAVE LOGS puts both tools' logs in one folder, LATER keeps running
# (8 MB kept by AA DR: about 72 s at 9 s per MB, said as about 2 min)
mkdir -p "$MX/logs"; dd if=/dev/zero of="$MX/logs/journal.test" bs=1024 count=8192 2>/dev/null
touch_run 1 0
rm -f "$MX/logs/journal.test"
dflat() { awk '{gsub(/\\n/, " "); printf "%s ", $0}' "$DLOG"; }
checkv 'save: the window names each step and the time from what AA DR keeps (8 MB: about 2 min)' 'dflat | grep -q "Saving logs. About 2 min. Keep the USB in.  CMU TUNE  saving AA DR     waiting" && dflat | grep -q "Saving logs. About 2 min. Keep the USB in.  CMU TUNE  saved AA DR     saving"' 'dflat'
check 'screen B: up to date, SAVE LOGS offered' 'grep -q "Everything is up to date" "$DLOG" && grep -qE "DRIVE TOUCH +set +OK" "$DLOG"'
LD=$(ls -d "$U"/logs-* 2>/dev/null | tail -n 1)
check 'save: one folder with cmu-tune and aa-dr' '[ -n "$LD" ] && [ -d "$LD/cmu-tune" ] && [ -f "$LD/aa-dr/mx5dr-logs-x0.tar.gz" ] && [ -f "$LD/aa-dr/mx5dr-logs-x0.tar.gz.sha256" ]'
check 'save: AA DR stop told, LATER does not restart' 'grep -q "AA DR paused until a restart" "$DLOG" && ! restarted && left'
check 'save: folder named by boot number and boot id (the 1970 clock repeats)' 'case "${LD##*/}" in logs-b[0-9][0-9][0-9][0-9]-01234567) true;; *) false;; esac'
touch_run 1 1
check 'save: RESTART restarts' 'restarted && [ "$(ls -d "$U"/logs-* | wc -l)" = 2 ]'
check 'save: a second save in the same boot gets -1, the first is kept' '[ -d "$LD" ] && [ -d "$LD-1" ]'
rm -rf "$U"/logs-*; reset
# 3a. F9 mock clock (q-1206-032227-1953216): a press at 60 s waited until
# 210 s for an older profiler, or until 400 s for a record that never appeared.
# Advance only the touch entry's clock on sleep. Menu 5 logs its actual start.
PROFILER_TOUCH=$U/cmutune/touch-profiler.sh
{
    cat <<'EOF'
sleep() {
    read -r mock_up mock_rest < "$ROOT/proc/uptime"
    mock_up=$((${mock_up%%.*} + $1))
    printf '%s.00 1.00\n' "$mock_up" > "$ROOT/proc/uptime"
    if [ "$PUBLISH_AT" != never ] && [ "$mock_up" -ge "$PUBLISH_AT" ] && [ -f "$ROOT/tmp/cmutune-profile.4242" ]; then
        mv "$ROOT/tmp/cmutune-profile.4242" "$BASE/logs/boot-0001-01234567.txt"
    fi
}
EOF
    cat "$TOUCH_SCRIPT"
} > "$PROFILER_TOUCH"
for publish_at in 210 never; do
    echo '60.00 1.00' > "$F/proc/uptime"
    printf 'schema=1\nprofiler_start=3.10\n' > "$F/tmp/cmutune-profile.4242"
    TOUCH_SCRIPT=$PROFILER_TOUCH PUBLISH_AT=$publish_at touch_run 1 0
    LD=$(ls -d "$U"/logs-* 2>/dev/null | tail -n 1)
    copy_at=$(sed -n 's/^== menu 5 exit=0 uptime=\([0-9]*\)-.*/\1/p' "$LOG_U")
    check "save at 60 s (profiler publication: $publish_at): copy starts at 60 s (actual: $copy_at s)" '[ "$copy_at" = 60 ]'
    checkv "save at 60 s (profiler publication: $publish_at): snapshot requested and partial copy reported" \
        '[ -f "$F/tmp/cmutune-snap-now" ] && cmp -s "$F/tmp/cmutune-profile.4242" "$LD/cmu-tune/partial-cmutune-profile.4242.txt" &&
         grep -q "^save: .* cmu-tune=partial aa-dr=saved$" "$LOG_U" && grep -q "CMU TUNE  partial" "$DLOG" &&
         grep -q "AA DR paused until a restart" "$DLOG"' 'ls "$LD/cmu-tune"; grep "^save:" "$LOG_U"'
    rm -rf "$U"/logs-* "$RB/boot-0001-01234567.txt" "$F/tmp/cmutune-profile.4242" "$F/tmp/cmutune-snap-now"; reset
done
rm -f "$PROFILER_TOUCH"; echo "123.45 100.00" > "$F/proc/uptime"
# 3d. this start's record must be on the USB before the screen says saved (adv14c E2): the real
# SAVE LOGS functions with menu 5 replaced by a copy helper that copies what it listed (an earlier
# boot's record) while the profiler publishes this start's record before the copy returns (the
# review's reproduction); and a partial copy that cannot be written is not called partial
D2=$F/d02
d02() {   # $1 = race | partfail; prints the screens, then the files on the USB
    rm -rf "$D2"; mkdir -p "$D2/proc/sys/kernel/random" "$D2/base/logs" "$D2/tmp" "$D2/usb"
    echo 0123456789abcdef > "$D2/proc/sys/kernel/random/boot_id"; echo 7 > "$D2/base/bootcount"
    printf 'schema=1\nprofiler_start=3.10\n' > "$D2/tmp/cmutune-profile.4242"
    printf 'schema=1\nboot=6\n' > "$D2/base/logs/boot-0006-89abcdef.txt"
    { printf 'ROOT=%s; BASE=%s/base; USB=%s/usb; OUT=%s/out; LOG=%s/log; MODE=%s\n' "$D2" "$D2" "$D2" "$D2" "$D2" "$1"
      echo 'log_line() { printf "%s\n" "$1" >> "$LOG"; }; show_progress() { echo "progress: $1"; }; note() { echo "note: $1"; }'
      echo 'waa_evidence() { return 1; }; mx5dr_installed() { return 1; }; mx5dr_present() { return 1; }'
      echo 'run_menu() { d=$USB/cmutune-logs/save-001; mkdir -p "$d"; cp "$BASE/logs/boot-0006-89abcdef.txt" "$d/"'
      echo '    if [ "$MODE" = race ] && [ -f "$ROOT/tmp/cmutune-snap-now" ]; then echo snapshot_reason=save_logs >> "$ROOT/tmp/cmutune-profile.4242"; mv "$ROOT/tmp/cmutune-profile.4242" "$BASE/logs/boot-0007-01234567.txt"; fi'
      echo '    echo "Copied 1 logs to USB." > "$OUT"; }'
      for f in boot_logged boot_log_pending not_in logs_dir this_record same_start freeze_waa_save do_save_all; do tfn "$f"; done
      echo 'do_save_all; echo "--"; cd "$USB" && find . -type f | sort'
    } > "$D2/t.sh"
    [ "$1" != partfail ] || chmod 000 "$D2/tmp/cmutune-profile.4242"
    $SHELL_BIN "$D2/t.sh" 2>&1
}
checkv 'save: this start record published while menu 5 copied: copied after it, then saved' \
    'o=$(d02 race); echo "$o" | grep -q "CMU TUNE  saved" && echo "$o" | grep -q "^./logs-b0007-01234567/cmu-tune/boot-0007-01234567.txt$" && cmp -s "$D2/base/logs/boot-0007-01234567.txt" "$D2/usb/logs-b0007-01234567/cmu-tune/boot-0007-01234567.txt" && ! echo "$o" | grep -q "not found"' 'd02 race'
checkv 'save: a partial copy that cannot be made: not saved, never "partial"' \
    'o=$(d02 partfail); echo "$o" | grep -q "CMU TUNE  failed" && ! echo "$o" | grep -q "partial" && ! echo "$o" | grep -q "not found"' 'd02 partfail'
chmod 644 "$D2/tmp/cmutune-profile.4242" 2>/dev/null; rm -rf "$D2"

# 4. AA DR update from the stick (USB newer): trial 1, no TouchTune (already set), our restart
echo 1.0.6 > "$U/bundle-version"
mkdir -p "$F/data_persist/cmu-tune/radio"; : > "$F/data_persist/cmu-tune/radio/initializing"
touch_run 0 0
check 'update: AA DR row says UPDATE' 'grep -qE "AA DR +1\.0\.4 > 1\.0\.6 +UPDATE" "$DLOG"'
touch_run 1
check 'AA DR-only update adds no notice for an interrupted diagnostic init' \
    'grep -q "^--info|Done. Restarting" "$DLOG" && ! grep -q "Wi-Fi changes paused" "$DLOG"'
check 'update: trial 1 ran, car records 1.0.6, files match, restarted' '[ "$(kinds)" = "1 0 |" ] && [ "$(car_v)" = 1.0.6 ] && pin_ok && restarted && [ ! -f "$F/tt.calls" ]'
reset

# 5. TOOLS, REINSTALL: CMU TUNE and AA DR again although current
for radio_file in jci/scripts/start_wifi.sh jci/scripts/check-config.sh; do
    cp -p "$ROOTFS/$radio_file" "$F/$radio_file"
done
mkdir -p "$F/data_persist/cmu-tune/radio"; : > "$F/data_persist/cmu-tune/radio/initializing"
touch_run 0 2 1 1
checkv 'TOOLS REINSTALL resumes the Wi-Fi trial and says so at restart' \
    '[ ! -e "$F/data_persist/cmu-tune/radio/initializing" ] && grep -A4 "^--info|Done. Restarting" "$DLOG" | grep -q "Wi-Fi changes resume next start"' 'tails "$DLOG" "$LOG_U"'
check 'REINSTALL confirmation gives the possible two-start wireless AA interruption' \
    'grep -A4 "^--confirm|Reinstall CMU TUNE and AA DR?" "$DLOG" | tr "\n" " " | grep -q "Wireless AA may be unavailable.*for up to two starts"'
check 'reinstall: AA DR installed again, CMU TUNE on, restarted' '[ "$(kinds)" = "1 0 |" ] && ct_on && pin_ok && restarted'
reset

# Review 2026-12-09 round 2 helpers. The healthy car here: CMU TUNE on over the car's sm export,
# every target applied and recorded, the car's manifest and installed-version the stick's own.
CTB=$F/data_persist/cmu-tune
UV=$(head -n 1 "$U/cmutune/version.txt")
# upd_re NAME OLD NEW: the first-screen UPDATE row as an ERE. The row is 36 columns at most
# (car/touch.sh row()): "OLD > NEW" when it fits, only NEW when a test build makes it longer
# (README.md "시험판"); name, number and UPDATE always on one line (the first row follows the
# dialog's "--confirm|").
upd_re() {
    t="$2 > $3"; [ $((14 + ${#t} + 6)) -le 36 ] || t=$3
    printf '(^|[|])%s +%s +UPDATE' "$1" "$(printf '%s' "$t" | sed 's/[.]/\\./g')"
}
upd=$(upd_re 'CMU TUNE' 1.2.15 "$UV")
ct_healthy() {   # profiler and phase1 on again over whatever the previous test left; use after
                 # restoring the files a test changed
    printf '1\n3\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1; reset; repin
}
ct_wrap_stock() {   # the two wrap targets stock and unrecorded, as an old release left them
    cp -p "$ROOTFS/jci/gui/common/controls/List2/js/List2Ctrl.js" "$F/jci/gui/common/controls/List2/js/"
    cp -p "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" "$F/jci/gui/apps/system/controls/MainMenu/js/"
    rm -f "$CTB/applied/jci__gui__common__controls__List2__js__List2Ctrl.js.rec" \
          "$CTB/backup/jci__gui__common__controls__List2__js__List2Ctrl.js.orig" \
          "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" \
          "$CTB/backup/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.orig"
}
ct_oldrelease() {   # the car runs 1.2.15: its manifest has no wrap rows, the wraps stock, unrecorded
    echo 1.2.15 > "$CTB/installed-version"
    grep -vE 'list2wrap|mainmenuwrap|camwarn' "$PKG/manifest.txt" > "$CTB/manifest.txt.new" &&
        mv -f "$CTB/manifest.txt.new" "$CTB/manifest.txt"
    ct_wrap_stock
}
ct_sm_reset() {   # the sm records back to what a fresh install over the car's export leaves
    rm -f "$CTB/applied/jci__sm__sm.conf.rec" "$CTB/applied/jci__sm__sm_WCP.conf.rec" \
          "$CTB/backup/jci__sm__sm.conf.orig" "$CTB/backup/jci__sm__sm_WCP.conf.orig"
    cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"
}

# 5b. an upgrade on a real 1.2.15 car (review 2026-12-09 F1): its own manifest has no wrap rows and
# neither wrap target has a record or backup, so phase1 reads mixed on the newer stick; the normal
# update path must take it (FIX is for an install or removal that did not finish)
ct_oldrelease
touch_run 0 0
check 'upgrade on a partly updated car: the first screen offers UPDATE, no FIX' \
    "grep -qE \"$upd\" \"\$DLOG\" && ! grep -q 'did not' \"\$DLOG\""
check 'upgrade on a partly updated car: phase1 reads mixed' \
    'grep -q "^phase1    : mixed" "$LOG_U"'
: > "$U/CMUTUNE-HIDE-CAMERA-WARNING"
touch_run 1
check 'camwarn: opted-in upgrade hides warning' '[ "$(m5 "$F$CAM")" = c475542039598b5c0b9c598414577fe4 ]'
rm -f "$U/CMUTUNE-HIDE-CAMERA-WARNING"
checkv 'upgrade on a partly updated car: INSTALL updates, the wrap targets patched and recorded, restarted' \
    'ct_on && [ "$(m5 "$F/jci/gui/common/controls/List2/js/List2Ctrl.js")" = "$(want /jci/gui/common/controls/List2/js/List2Ctrl.js)" ] && [ "$(m5 "$F/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js")" = "$(want /jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js)" ] && [ -f "$CTB/applied/jci__gui__common__controls__List2__js__List2Ctrl.js.rec" ] && [ -f "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" ] && [ "$(cat "$CTB/installed-version")" = "$UV" ] && restarted' \
    'tails "$LOG_U"'
reset
# 5c. the same mixed with a record on the off target (an install that did not finish): FIX, even
# with a newer stick
echo 1.2.15 > "$CTB/installed-version"
cp -p "$ROOTFS/jci/gui/framework/js/Websockets.js" "$F/jci/gui/framework/js/"
touch_run 0 0
check 'mixed with a record: FIX, never the update path' \
    'grep -q "did not" "$DLOG" && ! grep -qE "CMU TUNE +1\.2\.15 >" "$DLOG"'
printf '3\n' | $SHELL_BIN "$U/cmutune/menu" >/dev/null 2>&1; reset; repin

# Review 2026-12-09 round 2, F2: the update path is only for a car whose own manifest (the
# installed release's) has every target still on, with the two new wrap files stock and unrecorded.
# 5d. an update interrupted right after the List2 swap (MainMenu still stock, unrecorded): FIX,
# never UPDATE
ct_healthy
echo 1.2.15 > "$CTB/installed-version"
cp -p "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" "$F/jci/gui/apps/system/controls/MainMenu/js/"
rm -f "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" \
      "$CTB/backup/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.orig"
touch_run 0 0
check 'interrupted update (MainMenu unswapped): FIX, never the update path' \
    'grep -q "did not" "$DLOG" && ! grep -qE "CMU TUNE +1\.2\.15 >" "$DLOG"'
ct_healthy

# 5e. an old-release removal interrupted after the first sm.conf went back (record and backup
# gone, the file its original): a core file of the car's manifest is off; FIX, never UPDATE
ct_oldrelease
cp -p "$CTB/backup/jci__sm__sm.conf.orig" "$F/jci/sm/sm.conf"
rm -f "$CTB/applied/jci__sm__sm.conf.rec" "$CTB/backup/jci__sm__sm.conf.orig"
touch_run 0 0
check 'interrupted removal (a core file back, its record gone): FIX, never the update path' \
    'grep -q "did not" "$DLOG" && ! grep -qE "CMU TUNE +1\.2\.15 >" "$DLOG"'
ct_sm_reset; ct_healthy

# 5f. a healthy v1.6.14 (CMU TUNE 1.2.16, its manifest has no wrap rows, the two wrap files stock
# and unrecorded) with the same-version development stick: everything is up to date, never FIX
ct_healthy
echo "$UV" > "$CTB/installed-version"
grep -vE 'list2wrap|mainmenuwrap' "$PKG/manifest.txt" > "$CTB/manifest.txt.new" &&
    mv -f "$CTB/manifest.txt.new" "$CTB/manifest.txt"
ct_wrap_stock
touch_run 0 0
check 'healthy same-version install with a wrap-less manifest: no FIX' \
    "grep -qE \"CMU TUNE +$UV +OK\" \"\$DLOG\" && ! grep -q 'did not' \"\$DLOG\""
# 5f2. the same car (the test build v1.6.15 of 2026-12-09 had the next release's numbers without the
# wrap rows): TOOLS, REINSTALL is its way to this stick's files; it patched nothing and showed nothing
# before, as phase1 reads mixed
reset
touch_run 0 2 1 1
checkv 'same-version car with a wrap-less manifest: TOOLS REINSTALL patches and records the wrap targets, restarted' \
    'left && ct_on && [ "$(m5 "$F/jci/gui/common/controls/List2/js/List2Ctrl.js")" = "$(want /jci/gui/common/controls/List2/js/List2Ctrl.js)" ] && [ "$(m5 "$F/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js")" = "$(want /jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js)" ] && [ -f "$CTB/applied/jci__gui__common__controls__List2__js__List2Ctrl.js.rec" ] && [ -f "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" ] && [ "$(cat "$CTB/installed-version")" = "$UV" ] && [ "$(kinds)" = "1 0 |" ] && restarted' \
    'tails "$DLOG" "$LOG_U"; echo "answers left: $(tr "\n" " " < "$ANS")"; echo "trial: $(calls)"'
reset
ct_healthy

# 5g. an AA DR-only failure after a successful update must leave CMU TUNE as it was (running),
# not turned off with the profiler: the re-apply after a step failure ran only when the plan had
# read plain "on", not when the strict update test passed a mixed reading
ct_healthy
ct_oldrelease
echo 9.9.9 > "$U/bundle-version"; : > "$F/trial.fail"
touch_run 1 0
checkv 'update fails at AA DR: CMU TUNE stays on, the wraps and the version stay' \
    'grep -q "Stopped: AA DR" "$DLOG" && ! restarted && ct_on && [ "$(cat "$CTB/installed-version")" = "$UV" ] && [ "$(m5 "$F/jci/gui/common/controls/List2/js/List2Ctrl.js")" = "$(want /jci/gui/common/controls/List2/js/List2Ctrl.js)" ] && [ "$(m5 "$F/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js")" = "$(want /jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js)" ] && pin_ok' \
    'tails "$DLOG" "$LOG_U"'
echo "$(car_v)" > "$U/bundle-version"; reset

# 5h. adding AA TOUCH while an old release's CMU TUNE updates: the temporary phase1 off must
# happen (the strict update test passed, so the car was running), or CMU TUNE refuses the sm
# files AA TOUCH just edited
printf '4\n2\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1
cp -p "$ROOTFS/jci/scripts/start_wifi.sh" "$ROOTFS/jci/scripts/check-config.sh" "$F/jci/scripts/"
cp "$STOCK_SM/sm.conf" "$STOCK_SM/sm_WCP.conf" "$F/jci/sm/"; rm -rf "$OA"; rm -rf "$CTB/aatouch-backup"
cp "$ROOTFS/etc/aap_system_attributes.xml" "$ROOTFS/etc/aap_system_attributes_UCP.xml" "$F/etc/"
printf '1\n3\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1; repin
# 5h0. the same car, but running a later CMU TUNE than this stick (a test build of it, README.md
# "시험판") under a wrap-less manifest, so phase1 reads mixed: adding AA TOUCH would turn CMU TUNE
# off and on again from this older stick, so it needs a newer USB, as with phase1 on (17d)
case "$UV" in *.*.*.*) CARV=${UV%.*}.$((${UV##*.} + 1));; *) CARV=$UV.1;; esac
ct_oldrelease; echo "$CARV" > "$CTB/installed-version"
touch_run 0 0
checkv 'mixed car with a newer CMU TUNE test build, AA TOUCH missing: needs a newer USB, nothing planned' \
    "grep -qE \"(^|[|])AA TOUCH +needs newer USB +CHECK\" \"\$DLOG\" && grep -qE \"CMU TUNE +$CARV \\(newer\\) +OK\" \"\$DLOG\" && grep -q '^phase1    : mixed' \"\$LOG_U\" && grep -q '^plan: CT=none DR=none AT=check ' \"\$LOG_U\"" \
    'cat "$DLOG"; grep "^plan" "$LOG_U"'
ct_oldrelease
touch_run 0 0
check 'old release plus an AA TOUCH add: the first screen offers both' \
    "grep -qE \"$upd\" \"\$DLOG\" && grep -qE 'AA TOUCH +not installed +ADD' \"\$DLOG\""
touch_run 1 0
checkv 'AA TOUCH added during an update: CMU TUNE ends on over the car export, restarted' \
    'ct_on && [ -f "$OA/libpatch-blmjciaapa.so" ] && restarted' \
    'tails "$DLOG" "$LOG_U"'
ct_sm_reset; ct_healthy

# 5i. a precheck failure before anything is written must leave the running CMU TUNE exactly as it
# was (the old code put every file back and retried). A 1.2.15 car whose sm record's last recipe
# md5 no longer matches (the recipe changed since) and whose sm backup is corrupt: the precheck
# refuses the backup, nothing is written
ct_healthy
echo 1.2.15 > "$CTB/installed-version"
SMREC=$CTB/applied/jci__sm__sm.conf.rec
SMBKG=$CTB/backup/jci__sm__sm.conf.orig
mmrec=$(m5 "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec")
awk '{l[NR]=$0} END {for (i = 1; i < NR; i++) print l[i]; sub(/ [0-9a-f]+$/, " 0000000000000000000000000000000e", l[NR]); print l[NR]}' "$SMREC" > "$SMREC.new" &&
    mv -f "$SMREC.new" "$SMREC"
echo corrupt > "$SMBKG"
touch_run 1 0
checkv 'precheck fails before a write: the running CMU TUNE is untouched' \
    'grep -q "Nothing was changed." "$DLOG" && grep -q "Stopped: CMU TUNE" "$DLOG" && ! restarted && ct_on && pin_ok && [ "$(m5 "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec")" = "$mmrec" ]' \
    'tails "$DLOG" "$LOG_U"'
ct_sm_reset; ct_healthy

# 5j. a MainMenu another tool changed (tilt hold 1500 -> 700), never recorded: it is foreign at
# the first screen, never adopted as an original and replaced
ct_healthy
sed -e 's/"tiltHoldTime" : 1500/"tiltHoldTime" : 700/' \
    "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" \
    > "$F/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js"
rm -f "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" \
      "$CTB/backup/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.orig"
touch_run 0 0
check 'unrecorded foreign MainMenu: screen C, nothing adopted' \
    'grep -q "Another tool changed" "$DLOG" && ! grep -q "did not" "$DLOG"'
cp -p "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" "$F/jci/gui/apps/system/controls/MainMenu/js/"
rm -f "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" \
      "$CTB/backup/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.orig"
ct_healthy

# 5k. F4 at the write boundary: file_state_set and item_on on an unrecorded MainMenu, stock
# versus a foreign one. The stock file is original (off); the foreign one is refused, and item_on
# writes nothing.
cat > "$F/fs4.sh" <<EOF
HERE=$PKG
ROOT=$F
BASE=$CTB
. "\$HERE/lib.sh"
case "\$1" in
    fs) file_state_set /jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js; echo "fs=\$fs";;
    on) item_on phase1 > "\$ROOT/fs4.out" 2>&1; echo "rc=\$?";;
esac
EOF
fs4() { $SHELL_BIN "$F/fs4.sh" "$1"; }
cp -p "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" "$F/jci/gui/apps/system/controls/MainMenu/js/"
rm -f "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" \
      "$CTB/backup/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.orig"
o4=$(fs4 fs)
check 'file_state_set: an unrecorded stock MainMenu is off' '[ "$o4" = fs=off ]'
sed -e 's/"tiltHoldTime" : 1500/"tiltHoldTime" : 700/' \
    "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" \
    > "$F/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js"
o4=$(fs4 fs)
check 'file_state_set: an unrecorded foreign MainMenu is foreign' '[ "$o4" = fs=foreign ]'
MMSUM=$(m5 "$F/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js")
o4=$(fs4 on)
checkv 'item_on refuses a foreign MainMenu: rc 1, byte-for-byte, no record or backup' \
    '[ "$o4" = rc=1 ] && grep -q "changed by another tool" "$F/fs4.out" && [ "$(m5 "$F/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js")" = "$MMSUM" ] && [ ! -f "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" ] && [ ! -f "$CTB/backup/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.orig" ]' \
    'cat "$F/fs4.out"; fs4 fs'
rm -f "$CTB/applied/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.rec" \
      "$CTB/backup/jci__gui__apps__system__controls__MainMenu__js__MainMenuCtrl.js.orig"
cp -p "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" "$F/jci/gui/apps/system/controls/MainMenu/js/"
: > "$U/CMUTUNE-HIDE-CAMERA-WARNING"
ct_healthy

# 6. TOOLS, REMOVE: CMU TUNE and AA DR go; AA TOUCH and DRIVE TOUCH stay
rm -f "$U/CMUTUNE-HIDE-CAMERA-WARNING"
check 'camwarn: active before REMOVE' '[ "$(m5 "$F$CAM")" = c475542039598b5c0b9c598414577fe4 ]'
rd=$F/data_persist/cmu-tune/radio
cp "$rd/state" "$rd/initializing"; cp "$rd/state" "$rd/prepared"
mkdir -p "$rd-before-touch"; cp "$rd/state" "$rd-before-touch/state"
touch_run 0 2 2 0
check 'remove: confirmation covers a deferred restart' 'grep -Fq "Keep the USB in until restart." "$DLOG"'
check 'remove: CANCEL changes nothing' 'ct_on && [ -f "$MX/installed.txt" ] && ! restarted'
touch_run 0 2 2 1
check 'remove: CMU TUNE off, AA DR removed, AA TOUCH and DRIVE TOUCH stay, restarted' 'sm_is "$CAR_SUM" && ! prof_on && [ ! -f "$MX/installed.txt" ] && [ -f "$OA/libpatch-blmjciaapa.so" ] && dt_is_on && restarted'
check 'explicit REMOVE clears live, prepared and saved radio history' \
    '[ ! -e "$rd" ] && [ ! -e "$rd-before-touch" ]'
check 'remove: the two XM voice plugins are back under their names' 'xm_stock'
check 'camwarn: REMOVE restores camera warning' 'cmp -s "$F$CAM" "$ROOTFS$CAM"'
for p in $GUI_FILES; do
    check "touch REMOVE restores $p byte-for-byte" 'cmp -s "$F/$p" "$ROOTFS/$p"'
done
check 'remove: the MMUI, CarPlay and USB manager libraries are the stock files again' 'nr_stock'
# 6a. the first half: AA DR uninstalled, a mark left; logs and files wait for the restart
CT=$F/data_persist/cmu-tune; MARK=$U/cmutune-remove-pending.txt
check 'remove: a mark with this boot is left on the USB; the files on the car wait for the restart' '[ "$(kinds)" = "4 |" ] && [ "$(cat "$MARK")" = "$(cat "$F/proc/sys/kernel/random/boot_id")" ] && [ -d "$CT/logs" ] && [ -d "$MX" ]'
reset
# 6b. the screen starts again in the same boot (no restart happened): nothing is deleted, usual screen
touch_run 0 0
check 'remove, same boot: nothing deleted yet, mark kept, usual screen' '[ -f "$MARK" ] && [ -d "$CT" ] && [ -d "$MX" ] && [ ! -f "$F/trial.calls" ] && grep -q "INSTALL: marked items" "$DLOG"'
# 6c. after the restart (the stick still in): everything both kept on the car is deleted, no restart
mkdir -p "$CT/aatouch-backup/run-1"; echo orig > "$CT/aatouch-backup/run-1/jci__sm__sm.conf.orig"
mkdir -p "$CT/logs/seen"; echo 'result=restored' > "$CT/logs/seen/rollback-3.txt"   # a rollback record shown earlier
echo "fedcba9876543210" > "$F/proc/sys/kernel/random/boot_id"
touch_run 0
LD=$(ls -d "$U"/logs-* 2>/dev/null | tail -n 1)
check 'remove, after the restart: the logs of both are saved to the USB first (one folder)' '[ "$(kinds)" = "3 |6 6 |" ] && [ -d "$LD/cmu-tune" ] && ls "$LD"/aa-dr/mx5dr-logs-*.sha256 >/dev/null 2>&1'
check 'remove, after the restart: earlier rollback records are saved too' '[ "$(cat "$LD/cmu-tune/seen/rollback-3.txt")" = "result=restored" ]'
check 'remove, after the restart: nothing of CMU TUNE or AA DR left on the car' '[ ! -e "$CT" ] && [ ! -e "$MX" ]'
check 'remove, after the restart: said so once, mark gone, no restart, no install screen' 'grep -q "Removal finished" "$DLOG" && grep -q "CMU TUNE: nothing left on the car" "$DLOG" && grep -q "AA DR: nothing left on the car" "$DLOG" && [ ! -f "$MARK" ] && ! restarted && ! grep -q "INSTALL: marked items" "$DLOG" && left'
check 'remove: the AA TOUCH backups (AA TOUCH stays) are on the USB' '[ "$(cat "$U/aatouch-backup-1/run-1/jci__sm__sm.conf.orig")" = orig ]'
check 'remove: AA TOUCH and DRIVE TOUCH still as they were' '[ -f "$OA/libpatch-blmjciaapa.so" ] && dt_is_on && sm_is "$CAR_SUM"'
# 6d. a car with nothing of ours: the screens and a REMOVE press leave nothing behind
touch_run 0 2 2 1 0
check 'clean car: REMOVE has nothing to do, and no file appears on the car' 'grep -q "Nothing was changed" "$DLOG" && [ ! -e "$CT" ] && [ ! -e "$MX" ] && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-* "$U"/aatouch-backup-*; echo "0123456789abcdef" > "$F/proc/sys/kernel/random/boot_id"; reset

# 7. AA TOUCH missing, CMU TUNE off: AA TOUCH first, then CMU TUNE, then AA DR
install_mx5dr 1.0.6; cp "$STOCK_SM/sm.conf" "$STOCK_SM/sm_WCP.conf" "$F/jci/sm/"; rm -rf "$OA"; repin
touch_run 0 0
check 'screen A: AA TOUCH not installed, ADD' 'grep -qE "AA TOUCH +not installed +ADD" "$DLOG"'
touch_run 1
check 'aa touch: installed (stock + its lines = the car export), then CMU TUNE on top' 'ct_on && [ -f "$OA/libpatch-blmjciaapa.so" ] && [ "$(m5 "$F/etc/aap_system_attributes.xml")" = "$(m5 "$AP/resources/aap_system_attributes.xml")" ]'
check 'aa touch: AA DR registered after the last sm change, restarted' 'pin_ok && restarted'
reset

# 8. AA TOUCH missing while CMU TUNE is on: CMU TUNE off first, AA TOUCH, CMU TUNE on again
ct_stock_on() {   # CMU TUNE applied to stock sm files (no AA touch lines)
    printf '4\n2\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1
    cp -p "$ROOTFS/jci/scripts/start_wifi.sh" "$ROOTFS/jci/scripts/check-config.sh" "$F/jci/scripts/"
    cp "$STOCK_SM/sm.conf" "$STOCK_SM/sm_WCP.conf" "$F/jci/sm/"; rm -rf "$OA"; rm -rf "$F/data_persist/cmu-tune/aatouch-backup"
    cp "$ROOTFS/etc/aap_system_attributes.xml" "$ROOTFS/etc/aap_system_attributes_UCP.xml" "$F/etc/"
    printf '1\n3\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1; repin
}
ct_stock_on; CT_STOCK=$(m5 "$F/jci/sm/sm.conf")
check 'setup: CMU TUNE on over stock files' 'prof_on && ! sm_is "$CAR_SUM" && [ ! -d "$OA" ]'
rd=$F/data_persist/cmu-tune/radio
sed -e '/^sum=/d' -e 's/^out=.*/out=2/' -e 's/^retired=.*/retired=two-unconfirmed/' "$rd/state" > "$F/retired"
printf 'sum=%s\n' "$(md5sum < "$F/retired" | cut -c1-32)" >> "$F/retired"
cp "$F/retired" "$rd/state"
touch_run 1
check 'AA TOUCH added by INSTALL preserves a record an earlier release retired, with no paused notice' \
    'cmp -s "$F/retired" "$rd/state" && grep -q "^--info|Done. Restarting" "$DLOG" && ! { grep -A4 "^--info|Done. Restarting" "$DLOG" | grep -q "Wi-Fi changes paused"; }'
check 'aa touch with CMU TUNE on: ends as CMU TUNE over the car export, AA DR follows, restarted' 'ct_on && [ -f "$OA/libpatch-blmjciaapa.so" ] && pin_ok && restarted'
reset

# Force the later AA DR update to fail after AA TOUCH and CMU TUNE succeeded.
# The rollback must take sm.conf back to its stock form for AA TOUCH removal.
ct_stock_on
cp "$rd/state" "$F/before-touch"
cp "$F/retired" "$rd/initializing"
echo 9.9.9 > "$U/bundle-version"; : > "$F/trial.fail"
touch_run 1 0
check 'AA TOUCH rollback preserves the pending insertion and its previous admission' \
    'cmp -s "$rd/initializing" "$F/retired" && cmp -s "$rd/state" "$F/before-touch" && grep -q "Stopped: AA DR" "$DLOG" && ! restarted && [ ! -d "$OA" ] && sm_is "$CT_STOCK" && prof_on'
echo "$(car_v)" > "$U/bundle-version"; reset

# Resume from the real temporary off step. An unused preparation is disposable,
# while the admission, interrupted attempt, confirmation and request belong together.
ct_stock_on
cp "$F/retired" "$rd/state"; cp "$F/retired" "$rd/initializing"
cp "$F/before-touch" "$rd/prepared"
sed -n '/^boot=/p' "$rd/state" > "$F/radio-confirm"; cp "$F/radio-confirm" "$rd/confirm"
echo 'fw=tim gen=3 seq=7' > "$F/radio-want"; cp "$F/radio-want" "$rd/want"
history_matches() {
    cmp -s "$1/state" "$F/retired" && cmp -s "$1/initializing" "$F/retired" &&
        cmp -s "$1/confirm" "$F/radio-confirm" && [ ! -e "$1/prepared" ]
}
sh "$U/cmutune/menu" touch-phase1-off 2 >/dev/null; repin
check 'interrupted INSTALL has saved history and original services' \
    'history_matches "$rd-before-touch" && cmp -s "$rd-before-touch/want" "$F/radio-want" && sm_is "$(m5 "$STOCK_SM/sm.conf")" && ! prof_on'
echo 9.9.9 > "$U/bundle-version"; : > "$F/trial.fail"
touch_run 1 0
check 'resumed INSTALL rollback retains saved admission history and clears want' \
    'history_matches "$rd-before-touch" && [ ! -e "$rd-before-touch/want" ] && grep -q "Stopped: AA DR" "$DLOG" && ! prof_on && ! restarted'
reset
prior_bundle=$(car_v)
echo 9.9.9 > "$U/bundle-version"
printf 'printf "fw=tim gen=3 seq=7\\n" > "%s/want"\n' "$rd" > "$F/trial1.hook"
touch_run 1
rm -f "$F/trial1.hook"
check 'next ordinary INSTALL restores the saved history and clears the request published by the AA DR update' \
    'history_matches "$rd" && [ ! -e "$rd/want" ] && ct_on && restarted && ! grep -q "Wi-Fi changes paused" "$DLOG"'
echo "$prior_bundle" > "$U/bundle-version"
install_mx5dr "$prior_bundle"
reset

# Fail REINSTALL before and after AA DR, then retry through the same touch entry.
cp "$F/retired" "$rd/state"; cp "$F/retired" "$rd/initializing"
cp "$F/radio-confirm" "$rd/confirm"; cp "$F/radio-want" "$rd/want"
: > "$F/trial.fail"; touch_run 0 2 1 1 0
check 'failed AA DR in REINSTALL leaves the reported unchanged radio history' \
    'history_matches "$rd" && grep -q "Stopped: AA DR" "$DLOG" && grep -q "Nothing was changed" "$DLOG" && ! restarted'
reset; dt_off; : > "$F/tt.fail"; touch_run 0 2 1 1 0
check 'failed DRIVE TOUCH in REINSTALL still preserves retirement' \
    'history_matches "$rd" && grep -q "Stopped: DRIVE TOUCH" "$DLOG" && ! restarted'
cp "$rd/state" "$rd/prepared"; cp "$rd/state" "$rd/initializing.new"
reset; touch_run 0 2 1 1
check 'successful DRIVE TOUCH in REINSTALL grants one fresh budget' \
    'grep -q "^out=0$" "$rd/state" && grep -q "^retired=-$" "$rd/state" && [ ! -e "$rd/initializing" ] && [ ! -e "$rd/initializing.new" ] && [ ! -e "$rd/prepared" ] && [ ! -e "$rd/want" ] && dt_is_on && grep -q "Wi-Fi changes resume next start" "$DLOG"'
reset

# A foreign radio script is preserved by both halves of the AA TOUCH install.
# The radio item cannot be reapplied, so the interrupted insertion is still in saved history.
ct_stock_on; cp "$F/retired" "$rd/state"; cp "$F/retired" "$rd/initializing"; echo '# changed by another tool' >> "$F/jci/scripts/check-config.sh"
touch_run 1
awk '/^--/ {done_screen = /^--info\|Done. Restarting/} done_screen' "$DLOG" > "$F/radio-result"
check 'AA TOUCH with a foreign radio script keeps the saved interrupted insertion, no notice' \
    'ct_on && restarted && cmp -s "$F/retired" "$rd-before-touch/state" && cmp -s "$F/retired" "$rd-before-touch/initializing" && grep -q . "$F/radio-result" && ! grep -q "Wi-Fi changes paused" "$F/radio-result" && ! grep -q REINSTALL "$F/radio-result"'
cp -p "$ROOTFS/jci/scripts/check-config.sh" "$F/jci/scripts/check-config.sh"; reset

# 9. AA TOUCH fails (package incomplete): CMU TUNE put back on, failure screen, no restart
ct_stock_on; mv "$AP/libpatch-svcjcinavi.so" "$F/svcjcinavi.away"
touch_run 1 0
mv "$F/svcjcinavi.away" "$AP/libpatch-svcjcinavi.so"
check 'incomplete aa touch package: planned as cannot be added, not a failure' 'grep -qE "AA TOUCH +cannot be added +CHECK" "$DLOG" && ! grep -q "Stopped: " "$DLOG" && ! restarted'
check 'aa touch fails: CMU TUNE back on over the same files, AA DR follows' 'sm_is "$CT_STOCK" && prof_on && [ ! -d "$OA" ] && pin_ok'
reset

# 10. CMU TUNE fails half way: removed again, failure screen, no restart
printf '4\n2\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1; cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"; aa_on; repin
chmod 555 "$F/jci/gui/framework/js"
touch_run 1 0
chmod 755 "$F/jci/gui/framework/js"
check 'cmu tune fails: told, original files, not restarted' 'grep -q "Stopped: CMU TUNE. Not restarted." "$DLOG" && sm_is "$CAR_SUM" && ! prof_on && ! restarted && pin_ok'
reset

# 11. DRIVE TOUCH fails (TouchTune refuses): CMU TUNE and AA DR stay done, no restart
dt_off; : > "$F/tt.fail"
touch_run 1 0
check 'drive touch fails: told, earlier parts done, not restarted' 'grep -q "Stopped: DRIVE TOUCH. Not restarted." "$DLOG" && ct_on && pin_ok && tt_ran && ! dt_is_on && ! restarted'
reset; dt_on

# 12. cannot install: firmware or files changed by another tool -> screen C, nothing changes
sed -i 's/74.00.324/74.00.331/' "$F/jci/version.ini"
touch_run 0 0
check 'other firmware: screen C, nothing changed' 'grep -q "Cannot install" "$DLOG" && grep -q "not supported" "$DLOG" && ct_on && [ ! -f "$F/trial.calls" ]'
cp "$CAR_SM/../version.ini" "$F/jci/version.ini"
echo '<!-- other tool -->' >> "$F/jci/sm/sm.conf"; SX=$(m5 "$F/jci/sm/sm.conf")
touch_run 0 0
check 'foreign sm.conf: screen C, untouched' 'grep -q "Another tool changed" "$DLOG" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$SX" ] && [ ! -f "$F/trial.calls" ]'
cp "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"; repin; reset

# 16. findings of the v1.1.0 review (code-review and codex)
ct_off_car() { printf '4\n2\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1; cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"; aa_on; dt_on; repin; }
# 16a. AA DR cannot follow and this stick cannot update it: screen C before anything changes
ct_off_car; legacy_mx5dr; mv "$U/bundle-version" "$F/bv.away"
touch_run 0 0
check 'aa dr too old, no update on the stick: screen C, nothing changed' 'grep -q "Cannot install" "$DLOG" && grep -q "not running normally" "$DLOG" && grep -q "(too-old)" "$DLOG" && sm_is "$CAR_SUM" && ! prof_on && [ ! -f "$F/trial.calls" ]'
mv "$F/bv.away" "$U/bundle-version"; install_mx5dr "$(cat "$U/bundle-version")"; reset
# 16b. AA DR stopped itself: INSTALL refuses (contract 1: records first); REINSTALL saves them, then installs
echo tripped > "$F/reb.mode"
touch_run 0 0
check 'aa dr stopped: screen C, nothing changed' 'grep -q "not running normally" "$DLOG" && sm_is "$CAR_SUM" && [ ! -f "$F/trial.calls" ]'
echo tripped > "$F/reb.mode"
touch_run 0 2 1 1
check 'aa dr stopped, REINSTALL: its logs saved first, then installed, CMU TUNE on, restarted' '[ "$(kinds)" = "3 |1 0 |" ] && ct_on && pin_ok && restarted'
reset
# 16c. registration lost earlier (pins on other files), everything else current: REPAIR, not "up to date"
echo stale > "$F/pin"
touch_run 0 0
check 'lost registration: AA DR row says REPAIR' 'grep -qE "AA DR +[0-9.]+ off +REPAIR" "$DLOG" && ! grep -q "up to date" "$DLOG"'
echo stale > "$F/pin"; touch_run 1
check 'lost registration: INSTALL registers again and restarts' 'pin_ok && [ "$(regs)" -ge 1 ] && restarted'
reset
# 16d. AA DR cannot register after CMU TUNE went on: CMU TUNE taken back, AA DR matches again
ct_off_car; echo '1 precheck_failed:locked' > "$F/reb.mode"
touch_run 1 0
check 'aa dr fails after cmu tune: stopped, CMU TUNE back to original, AA DR matches, no restart' 'grep -q "Stopped: AA DR. Not restarted." "$DLOG" && grep -q "Nothing was changed" "$DLOG" && sm_is "$CAR_SUM" && ! prof_on && pin_ok && ! restarted'
reset
# 16e. same after AA TOUCH and CMU TUNE (CMU TUNE was on): everything back as before INSTALL
ct_stock_on; CT_STOCK=$(m5 "$F/jci/sm/sm.conf"); echo '1 precheck_failed:locked' > "$F/reb.mode"
touch_run 1 0
check 'aa dr fails after aa touch: AA TOUCH out, CMU TUNE on as before, AA DR matches' 'grep -q "Nothing was changed" "$DLOG" && sm_is "$CT_STOCK" && prof_on && [ ! -f "$OA/libpatch-blmjciaapa.so" ] && pin_ok && ! restarted'
reset
# 16f. AA TOUCH would be refused: CMU TUNE is not turned off for nothing
CT_STOCK=$(m5 "$F/jci/sm/sm.conf"); mv "$AP/libpatch-svcjcinavi.so" "$F/svcjcinavi.away"
touch_run 1 0
mv "$F/svcjcinavi.away" "$AP/libpatch-svcjcinavi.so"
check 'aa touch refused up front: CMU TUNE never turned off' 'grep -qE "AA TOUCH +cannot be added +CHECK" "$DLOG" && sm_is "$CT_STOCK" && prof_on && ! grep -q "^== menu 4" "$LOG_U"'
reset
# 16g. REMOVE: AA DR's uninstall leaves it installed (its menu still exits 0): said so
ct_off_car; touch_run 1; reset
: > "$F/trial.rmfail"; touch_run 0 2 2 1
check 'remove, aa dr uninstall fails: told, not called removed' 'grep -q "AA DR could not be removed" "$DLOG" && [ -f "$MX/installed.txt" ] && restarted'
reset; install_mx5dr "$(cat "$U/bundle-version")"
# 16h. SAVE LOGS takes exactly what this save made: an older save-002 stays; a partial AA DR archive is not "saved"
touch_run 1; reset
mkdir -p "$U/cmutune-logs/save-002"; : > "$U/cmutune-logs/save-002/OLD"; : > "$U/trial.savefail.dummy"
: > "$F/trial.savefail"; touch_run 1 0
LD=$(ls -d "$U"/logs-* 2>/dev/null | tail -n 1)
check 'save: the new cmu-tune folder moved, the old save-002 left' '[ -d "$LD/cmu-tune" ] && [ ! -f "$LD/cmu-tune/OLD" ] && [ -f "$U/cmutune-logs/save-002/OLD" ]'
check 'save: a failed AA DR export is not filed or called saved' '! ls "$LD"/aa-dr/* >/dev/null 2>&1 && grep -qE "AA DR +failed" "$DLOG"'
# (codex 2026-11-25: the screen said "Saved to" and "AA DR paused" after this)
checkv 'save, AA DR export failed: "Incomplete", and its pause not claimed' 'dflat | grep -q "Incomplete: logs-" && ! grep -q "Saved to" "$DLOG" && dflat | grep -q "AA DR pause not confirmed. Restart now to be sure." && ! grep -q "AA DR paused until" "$DLOG"' 'dflat'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-* "$U/cmutune-logs/save-002" "$U/trial.savefail.dummy"; reset
# 16h2. each outcome of AA DR's export on the screen: an archive whose capture stop failed (finish_exit=1)
printf 'finish_exit=1\nexport_exit=0\nprune_exit=skipped\n' > "$F/trial3.extra"; touch_run 1 0
checkv 'save, archive saved but the capture stop failed: saved, the pause not claimed, RESTART offered' 'dflat | grep -q "Saved to logs-.* AA DR     saved AA DR pause not confirmed." && ! grep -q "AA DR paused until" "$DLOG" && grep -q "^--confirm|LATER|RESTART|" "$F/dpress" && grep -q "^save: aa-dr finish=1 export=0 prune=skipped$" "$LOG_U"' 'dflat; grep "^save" "$LOG_U"'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
# an archive came, but the export did not say it finished
printf 'finish_exit=0\nexport_exit=1\nprune_exit=skipped\n' > "$F/trial3.extra"; touch_run 1 0
checkv 'save, archive without a finished export: unchecked, "Incomplete"' 'dflat | grep -q "Incomplete: logs-.* AA DR     unchecked AA DR paused until a restart" && ! grep -q "Saved to" "$DLOG"' 'dflat'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-* "$F/trial3.extra"; reset
# 16h3. the progress window is closed by its own PID: another dialog of the same name stays (the
# window before was closed by name); a window that ends by itself with an error is logged
mkfifo "$F/dialog.foreign-ready" "$F/dialog.foreign-release"
exec 5<> "$F/dialog.foreign-release"
: > "$F/dialog.linger"; "$DLG" --info --text=FOREIGN >/dev/null 2>&1 & FPID=$!
read -r ready < "$F/dialog.foreign-ready"
touch_run 1 0
check 'progress window: closed by its PID, another dialog of the same name left open' 'grep -q "^killed|Saving logs" "$DLOG" && ! grep -q "^killed|FOREIGN" "$DLOG"'
echo release >&5; exec 5>&-
wait "$FPID" 2>/dev/null
rm -f "$F/dialog.linger" "$F/dialog.foreign-ready" "$F/dialog.foreign-release"
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
: > "$F/dialog.infofail"; touch_run 0 0; rm -f "$F/dialog.infofail"
checkv 'progress window that ends by itself with an error: logged' 'grep -q "^progress: window ended by itself (exit 3): Checking the car..." "$LOG_U"' 'grep "^progress" "$LOG_U"'
reset
# 16i. REINSTALL never installs an older CMU TUNE than the car has
echo 9.9.9 > "$F/data_persist/cmu-tune/installed-version"
touch_run 0 2 1 1
check 'reinstall with an older stick: CMU TUNE row says so, the car keeps its version' 'grep -qE "CMU TUNE +9\.9\.9 \(newer\) +OK" "$DLOG" && [ "$(cat "$F/data_persist/cmu-tune/installed-version")" = 9.9.9 ]'
cat "$U/cmutune/version.txt" > "$F/data_persist/cmu-tune/installed-version"; reset
# 16i2. test builds on the car (README.md "시험판"): the stick's later release updates a test build
# of an earlier one, and a test build above the stick's version is newer than the stick
echo 1.2.15.1 > "$F/data_persist/cmu-tune/installed-version"; touch_run 0 0
check 'test build 1.2.15.1 on the car: the first screen updates it to the stick'"'"'s CMU TUNE' 'grep -qE "$(upd_re "CMU TUNE" 1.2.15.1 "$UV")" "$DLOG"'
reset; echo 9.9.9.1 > "$F/data_persist/cmu-tune/installed-version"; touch_run 0 0
check 'test build 9.9.9.1 on the car: the first screen keeps it (newer)' 'grep -qE "CMU TUNE +9\.9\.9\.1 \(newer\) +OK" "$DLOG"'
cat "$U/cmutune/version.txt" > "$F/data_persist/cmu-tune/installed-version"; reset
# 16j. a stick without the third-party packages never plans to add them
mv "$U/third_party" "$F/tp.away"; dt_off
touch_run 0 0
check 'no packages on the stick: DRIVE TOUCH not on this USB, OK' 'grep -qE "DRIVE TOUCH +not on this USB +OK" "$DLOG" && grep -q "up to date" "$DLOG"'
mv "$F/tp.away" "$U/third_party"; reset
# 16k. TouchTune patched but could not request the restart: done, and we restart
: > "$F/tt.norestart"; touch_run 1
check 'touchtune without its restart: drive touch on, our restart' 'dt_is_on && restarted && ! grep -q "Stopped: " "$DLOG"'
reset

# 17. findings of review round 2 (codex)
# 17a. a stopped AA DR is not armed again by a newer AA DR on the stick either
echo 1.0.9 > "$U/bundle-version"; echo tripped > "$F/reb.mode"
touch_run 0 0
check 'stopped aa dr, newer on the stick: screen C, not updated' 'grep -q "not running normally" "$DLOG" && [ ! -f "$F/trial.calls" ] && [ "$(car_v)" != 1.0.9 ]'
reset
# 17b. REINSTALL of a stopped AA DR when its logs cannot be saved: nothing changes
echo tripped > "$F/reb.mode"; : > "$F/trial.savefail"; SM17=$(m5 "$F/jci/sm/sm.conf")
touch_run 0 2 1 1
check 'stopped aa dr, logs not saved: not installed again, nothing changed' 'grep -q "logs_not_saved" "$DLOG" && grep -q "Nothing was changed" "$DLOG" && [ "$(kinds)" = "3 |" ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$SM17" ] && [ "$(car_v)" != 1.0.9 ] && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; echo "$(car_v)" > "$U/bundle-version"; reset
# export_logs.sh publishes the final archive and checksum before writing the receipt.
echo tripped > "$F/reb.mode"; printf 'finish_exit=0\nexport_exit=1\nprune_exit=skipped\n' > "$F/trial3.extra"
touch_run 0 2 1 1
check 'stopped AA DR, archive published but export failed: evidence kept, no reinstall' \
    '[ "$(kinds)" = "3 |" ] && ls "$U"/logs-*/aa-dr/mx5dr-logs-*.sha256 >/dev/null && grep -q "logs_not_saved" "$DLOG" && ! restarted'
rm -f "$F/trial3.extra"; rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
# 17c. an installed AA DR whose check says "pending" (marker or not): treated as stopped, since a stop
#      cannot be ruled out: INSTALL refuses; REINSTALL saves its logs, then recovers (4) and installs (1)
echo pending > "$F/reb.mode"
touch_run 0 0
check 'pending aa dr: screen C "cut off while updating", nothing ran' 'grep -q "not running normally" "$DLOG" && grep -q "(interrupted)" "$DLOG" && [ ! -f "$F/trial.calls" ]'
echo pending > "$F/reb.mode"; touch_run 0 2 1 1
check 'pending aa dr, REINSTALL: logs, then 4 and 1, restarted' '[ "$(kinds)" = "3 |4 |1 0 |" ] && pin_ok && restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; install_mx5dr "$(cat "$U/bundle-version")"; reset
# 17c2. AA DR not ready otherwise (not_enabled): INSTALL refuses and points to REINSTALL, which repairs it
echo notenabled > "$F/reb.mode"
touch_run 0 0
check 'not-ready aa dr: screen C points to REINSTALL' 'grep -q "not running normally" "$DLOG" && grep -q "TOOLS," "$DLOG" && [ ! -f "$F/trial.calls" ]'
echo notenabled > "$F/reb.mode"; touch_run 0 2 1 1
check 'not-ready aa dr, REINSTALL: logs saved first, installed again, restarted' '[ "$(kinds)" = "3 |1 0 |" ] && pin_ok && restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*
reset
# 17d. AA TOUCH missing while the car has a newer CMU TUNE than the stick: not added (no downgrade)
ct_stock_on; echo 9.9.9 > "$F/data_persist/cmu-tune/installed-version"; CT_STOCK=$(m5 "$F/jci/sm/sm.conf")
touch_run 0 0
check 'newer cmu tune on the car: AA TOUCH needs a newer USB, CMU TUNE untouched' 'grep -qE "AA TOUCH +needs newer USB +CHECK" "$DLOG" && sm_is "$CT_STOCK" && [ "$(cat "$F/data_persist/cmu-tune/installed-version")" = 9.9.9 ] && ! grep -q "^== menu 4" "$LOG_U"'
cat "$U/cmutune/version.txt" > "$F/data_persist/cmu-tune/installed-version"; reset
touch_run 1; reset   # AA TOUCH added for the next checks
# 17e. TouchTune changes a key and cannot put it back: not called undone
dt_off; : > "$F/tt.failkey"
touch_run 1 0
check 'touchtune leaves a key changed: the screen shows the changed key' 'grep -q "Stopped: DRIVE TOUCH. Not restarted." "$DLOG" && grep -q "Changed: DRIVE TOUCH" "$DLOG" && grep -q "DRIVE TOUCH: off Common.js=stock bus=enable" "$LOG_U"'
reset; dt_on

# 18. findings of review round 2 (code-review)
# 18a. a lost registration is repaired whatever the stick carries (older AA DR, or none)
echo stale > "$F/pin"; echo 0.0.1 > "$U/bundle-version"
touch_run 0 0
check 'lost registration, older stick: REPAIR, not up to date' 'grep -qE "AA DR +[0-9.]+ off +REPAIR" "$DLOG"'
mv "$U/trial" "$F/trial.away"; touch_run 1
check 'lost registration, no AA DR on the stick: registered with the car'"'"'s own tool' 'pin_ok && restarted'
mv "$F/trial.away" "$U/trial"; echo "$(car_v)" > "$U/bundle-version"; reset
# 18b. AA DR not on the car, its install fails after CMU TUNE went on: all back, said so truthfully
ct_off_car; rm -f "$MX/installed.txt"; rm -rf "$MX/tools"; : > "$F/trial.fail"
touch_run 1 0
check 'aa dr install fails, none on the car: CMU TUNE back to original, nothing changed' 'grep -q "Stopped: AA DR. Not restarted." "$DLOG" && grep -q "Nothing was changed" "$DLOG" && sm_is "$CAR_SUM" && ! prof_on && ! restarted'
install_mx5dr "$(cat "$U/bundle-version")"; reset
# 18c. AA DR update fails after AA TOUCH + CMU TUNE: files back as before, said so (not "could not")
ct_stock_on; CT_STOCK=$(m5 "$F/jci/sm/sm.conf"); echo 9.9.9 > "$U/bundle-version"; : > "$F/trial.fail"
touch_run 1 0
check 'aa dr update fails after aa touch: everything back, nothing changed' 'grep -q "Nothing was changed" "$DLOG" && sm_is "$CT_STOCK" && prof_on && [ ! -f "$OA/libpatch-blmjciaapa.so" ] && pin_ok'
echo "$(car_v)" > "$U/bundle-version"; reset
touch_run 1; reset   # AA TOUCH and CMU TUNE on for the next checks
# 18d. AA TOUCH went in (sm changed), then CMU TUNE fails and AA DR cannot follow: the screen says so
printf '4\n2\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1
cp "$STOCK_SM/sm.conf" "$STOCK_SM/sm_WCP.conf" "$F/jci/sm/"; rm -rf "$OA" "$F/data_persist/cmu-tune/aatouch-backup"
cp "$ROOTFS/etc/aap_system_attributes.xml" "$ROOTFS/etc/aap_system_attributes_UCP.xml" "$F/etc/"; repin
chmod 555 "$F/jci/gui/framework/js"; echo '1 precheck_failed:locked' > "$F/reb.mode"
touch_run 1 0
chmod 755 "$F/jci/gui/framework/js"
check 'aa touch in, cmu tune fails, aa dr locked: AA TOUCH and CMU TUNE taken back, AA DR still matches, nothing changed' 'grep -q "Stopped: CMU TUNE. Not restarted." "$DLOG" && grep -q "Nothing was changed" "$DLOG" && [ ! -f "$OA/libpatch-blmjciaapa.so" ] && pin_ok && ! restarted'
rm -f "$F/reb.mode"; repin; reset

# 18e. REMOVE with no AA DR on the stick: CMU TUNE removed, AA DR said to stay
touch_run 1; reset
mv "$U/trial" "$F/trial.away"
touch_run 0 2 2 1
check 'remove, no AA DR on the stick: told AA DR stays' 'grep -q "AA DR stays (not on this USB)" "$DLOG" && [ -f "$MX/installed.txt" ] && ! prof_on && restarted'
mv "$F/trial.away" "$U/trial"; reset

# 19. review round 3 (codex): AA DR not ready (e.g. pending) with a newer AA DR on the stick: blocked
echo 1.0.9 > "$U/bundle-version"; echo pending > "$F/reb.mode"; ct_off_car
touch_run 0 0
check 'aa dr pending, newer on the stick: refused, not a blind update' 'grep -q "not running normally" "$DLOG" && grep -q "(interrupted)" "$DLOG" && [ ! -f "$F/trial.calls" ] && sm_is "$CAR_SUM" && ! prof_on'
echo "$(car_v)" > "$U/bundle-version"; reset

# 20. live paths kept from v0.7.7 (review round 3): first-boot press, read-only warning, rollback, FIX
ct_off_car; touch_run 1; reset; repin
echo 1 > "$PRB"; touch_run 0 0
check 'quick left press (error-like): not a first-boot confirmation' '[ -f "$PRB" ]'
: > "$F/dialog.slow"; touch_run 0 0; rm -f "$F/dialog.slow"; echo "123.45 100.00" > "$F/proc/uptime"
check 'left press held 2 s: first boot confirmed' '[ ! -f "$PRB" ]'
echo 1 > "$PRB"; touch_run 0 1; rm -rf "$U"/logs-* "$U"/mx5dr-logs-*   # middle = SAVE LOGS
check 'middle press (SAVE LOGS in More): first boot confirmed' '[ ! -f "$PRB" ]'
# D01 (adv14 review): a dialog that dies at once with the safe-left code, then a slow append to the
# USB log (2.1 s in the review's run of the car's ash): the time after the dialog returned is not
# time on screen. The real dialog functions of touch.sh; a log sink that moves the clock 3 s per
# screen row; a recorder in place of the menu (menu 7 removes the probation mark).
D1=$F/d01; rm -rf "$D1"; mkdir -p "$D1/proc" "$D1/base"
d01() {   # $1 = seconds the dialog stays up, $2 = asker; prints the log row, "confirmed=" and the menu calls
    echo "100.00 1.00" > "$D1/proc/uptime"; : > "$D1/base/probation"; rm -f "$D1/menu.calls" "$D1/log"
    printf '#!/bin/sh\nread -r u x < "%s/proc/uptime"; u=${u%%%%.*}; echo "$((u + %s)).00 1.00" > "%s/proc/uptime"\nexit 0\n' "$D1" "$1" "$D1" > "$D1/dlg"
    chmod +x "$D1/dlg"
    { printf 'ROOT=%s; BASE=%s/base; DIALOG=%s/dlg; TITLE=t; NO_DIALOG=0; ST_KEEP=no; confirmed=no; answer=0\n' "$D1" "$D1" "$D1"
      echo 'log_line() { case "$1" in screen:*) read -r u x < "$ROOT/proc/uptime"; u=${u%%.*}; echo "$((u + 3)).00 1.00" > "$ROOT/proc/uptime";; esac; printf "%s\n" "$1" >> "$ROOT/log"; }'
      # $3 = slow: closing the screen before it takes 3 s too (killall on a busy CMU)
      if [ -n "${3:-}" ]; then echo 'dismiss() { read -r u x < "$ROOT/proc/uptime"; u=${u%%.*}; echo "$((u + 3)).00 1.00" > "$ROOT/proc/uptime"; }'
      else echo 'dismiss() { :; }'; fi
      echo 'run_menu() { echo "menu $*" >> "$ROOT/menu.calls"; }'
      for f in uptime_s no_screen ask_two ask_three waa_ask screen_row screen_ok; do tfn "$f"; done
      case "$2" in
          two) echo 'ask_two "Body" LEFT RIGHT || :';;
          three) echo 'ask_three "Body" LEFT MID RIGHT || :';;
          waa) echo 'waa_ask "Body" BACK REFRESH "TURN OFF"';;
      esac
      echo 'cat "$ROOT/log"; echo "confirmed=$confirmed"; cat "$ROOT/menu.calls" 2>/dev/null; :'
    } > "$D1/t.sh"
    $SHELL_BIN "$D1/t.sh" 2>&1
}
for k in two three waa; do
    checkv "a dialog that returns at once, then a slow log write ($k): not a first-boot confirmation" \
        'o=$(d01 0 "$k"); echo "$o" | grep -q "^confirmed=no$" && ! echo "$o" | grep -q "^menu 7" && echo "$o" | grep -q "shown=100 answered=100 button="' 'd01 0 "$k"'
    checkv "a dialog that returns at once after a slow close of the screen before ($k): not a confirmation" \
        'o=$(d01 0 "$k" slow); echo "$o" | grep -q "^confirmed=no$" && ! echo "$o" | grep -q "^menu 7"' 'd01 0 "$k" slow'
done
checkv 'a dialog answered after 2 s, then a slow log write: first boot confirmed' \
    'o=$(d01 2 two); echo "$o" | grep -q "^confirmed=yes$" && echo "$o" | grep -q "^menu 7$" && echo "$o" | grep -q "shown=100 answered=102 button=LEFT"' 'd01 2 two'
# adv14c E4: a two-button dialog has no answer 2 (it is not a press: never a confirmation), and the
# first-boot confirmation counts only once menu 7 removed the probation mark (a removal that did
# not happen is tried again at the next press). The real dialog functions; the dialog answers from
# $D1/codes (one per screen, each kept on screen 3 s); menu 7 fails to remove the mark once with
# $D1/fail7.
d04() {   # $1 = answer codes, $2 = fail7 or empty; prints the log rows, "confirmed=", the menu calls and the mark
    echo "100.00 1.00" > "$D1/proc/uptime"; echo 1 > "$D1/base/probation"; rm -f "$D1/menu.calls" "$D1/log" "$D1/fail7"
    printf '%s\n' $1 > "$D1/codes"; [ -z "${2:-}" ] || : > "$D1/fail7"
    printf '#!/bin/sh\nread -r u x < "%s/proc/uptime"; u=${u%%%%.*}; echo "$((u + 3)).00 1.00" > "%s/proc/uptime"\nc=$(head -n 1 "%s/codes"); sed -i 1d "%s/codes"; exit "$c"\n' "$D1" "$D1" "$D1" "$D1" > "$D1/dlg"
    chmod +x "$D1/dlg"
    { printf 'ROOT=%s; BASE=%s/base; DIALOG=%s/dlg; TITLE=t; NO_DIALOG=0; ST_KEEP=no; confirmed=no; answer=0\n' "$D1" "$D1" "$D1"
      echo 'log_line() { printf "%s\n" "$1" >> "$ROOT/log"; }; dismiss() { :; }'
      echo 'run_menu() { echo "menu $*" >> "$ROOT/menu.calls"; [ "$1" = 7 ] || return 0; if [ -f "$ROOT/fail7" ]; then rm -f "$ROOT/fail7"; else rm -f "$BASE/probation"; fi; }'
      for f in uptime_s no_screen ask_two ask_three screen_row screen_ok; do tfn "$f"; done
      for c in $1; do echo 'ask_two "Body" LEFT RIGHT || :'; done
      echo 'cat "$ROOT/log"; echo "confirmed=$confirmed"; cat "$ROOT/menu.calls" 2>/dev/null; [ -f "$BASE/probation" ] && echo mark=kept || echo mark=gone'
    } > "$D1/t.sh"
    $SHELL_BIN "$D1/t.sh" 2>&1
}
checkv 'a two-button dialog that returns 2: no press, not a first-boot confirmation' \
    'o=$(d04 2); echo "$o" | grep -q "^confirmed=no$" && ! echo "$o" | grep -q "^menu 7" && echo "$o" | grep -q "^mark=kept$" && echo "$o" | grep -q "button=none("' 'd04 2'
checkv 'menu 7 did not remove the probation mark: the next press tries again and confirms' \
    'o=$(d04 "1 1" fail7); [ "$(echo "$o" | grep -c "^menu 7$")" = 2 ] && echo "$o" | grep -q "^confirmed=yes$" && echo "$o" | grep -q "^mark=gone$"' 'd04 "1 1" fail7'
reset
# The 2026-11-27 install log reports EBUSY with svcjciusbmgr.so mapped
# deleted by L_jciUSBMGR. usbms's SYSV mappings are anonymous shared memory.
cat > "$F/fakemount" <<'SH'
#!/bin/sh
[ "$1" = -o ] && [ "$3" = / ] || exit 98
case "$2" in
    remount,rw)
        echo '/dev/ffx01p1 / relfs rw 0 0' > "$CMUTUNE_ROOT/proc/mounts";;
    remount,ro)
        if cmp -s "$CMUTUNE_ROOT/jci/usbmgr/svcjciusbmgr.so" "$CMUTUNE_ROOT/usbmgr-stock"; then
            echo '/dev/ffx01p1 / relfs ro 0 0' > "$CMUTUNE_ROOT/proc/mounts"
            exit 0
        fi
        echo 'mount: mounting /dev/ffx01p1 on / failed: Device or resource busy' >&2
        exit 1;;
    *) exit 98;;
esac
SH
chmod +x "$F/fakemount"
mkdir -p "$F/proc/4201" "$F/proc/4202"
printf 'L_jciUSBMGR\n' > "$F/proc/4201/comm"
printf 'usbms\n' > "$F/proc/4202/comm"
printf '40b3b000-40bab000 r-xp 00000000 b3:01 1234 /jci/usbmgr/svcjciusbmgr.so (deleted)\n' > "$F/proc/4201/maps"
printf '40d00000-40d10000 rw-s 00000000 00:01 7 /SYSV00000001 (deleted)\n' > "$F/proc/4202/maps"
printf '/dev/ffx01p1 / relfs ro 0 0\n' > "$F/proc/mounts"
ct_off_car
cp "$F/jci/usbmgr/svcjciusbmgr.so" "$F/usbmgr-stock"
CMUTUNE_MOUNT=$F/fakemount touch_run 1
checkv 'INSTALL defers the remount held by the replaced USB library to its restart' \
    'restarted && grep -q "^READ-ONLY RESTORE DEFERRED: /" "$LOG_U" && grep -q "comm=L_jciUSBMGR /jci/usbmgr/svcjciusbmgr.so (deleted)" "$LOG_U" && ! grep -q "READ-ONLY RESTORE FAILED\|RO-FAIL" "$LOG_U" && ! grep -q "One last step did not finish" "$DLOG"' \
    'grep -E "RESTORE|RO-FAIL|open deleted|restart:" "$LOG_U"; tail -15 "$DLOG"'
reset; ct_off_car
printf '/dev/ffx01p1 / relfs ro 0 0\n' > "$F/proc/mounts"
printf '40e00000-40e10000 r-xp 00000000 b3:01 42 /jci/lib/foreign.so (deleted)\n' >> "$F/proc/4201/maps"
CMUTUNE_MOUNT=$F/fakemount touch_run 1
checkv 'INSTALL with an unrelated holder still reports the failed restore on the restart screen' \
    'restarted && grep -q "^READ-ONLY RESTORE FAILED: /" "$LOG_U" && grep -q "comm=L_jciUSBMGR /jci/lib/foreign.so (deleted)" "$LOG_U" && grep -q "Read-only restore failed" "$DLOG"' \
    'grep -E "RESTORE|RO-FAIL|open deleted|restart:" "$LOG_U"; tail -15 "$DLOG"'
reset; ct_off_car
printf '/dev/ffx01p1 / relfs ro 0 0\n' > "$F/proc/mounts"
sed -i '/foreign[.]so/d' "$F/proc/4201/maps"
echo '1 precheck_failed:locked' > "$F/reb.mode"
CMUTUNE_MOUNT=$F/fakemount touch_run 1 0 0
checkv 'the replaced USB library is a restore failure when INSTALL stops without restarting' \
    '! restarted && grep -q "^READ-ONLY RESTORE FAILED: /" "$LOG_U" && grep -q "One last step did not finish" "$DLOG" && ! grep -q "^READ-ONLY RESTORE DEFERRED:" "$LOG_U"' \
    'grep -E "RESTORE|RO-FAIL|open deleted|restart:" "$LOG_U"; tail -15 "$DLOG"'
rm -rf "$F/proc/4201" "$F/proc/4202"
rm -f "$F/fakemount" "$F/proc/mounts" "$F/usbmgr-stock"
reset
# read-only not restored and no restart follows: told at the end (helper wording, then real mount state)
printf '#!/bin/sh\n[ "$2" != remount,ro ]\n' > "$F/fakemount"; chmod +x "$F/fakemount"
printf 'rootfs / rootfs ro 0 0\n' > "$F/proc/mounts"
ct_off_car; echo '1 precheck_failed:locked' > "$F/reb.mode"
CMUTUNE_MOUNT=$F/fakemount touch_run 1 0 0
# only a restart finishes it (an engine off and on does not restart the CMU): LATER | RESTART
check 'read-only not restored (menu said so): told at the end, LATER | RESTART, LATER does not restart' '! restarted && grep -q "One last step did not finish" "$DLOG" && grep -q "^readonly: root stays writable" "$LOG_U" && grep -q "^--confirm|LATER|RESTART||0$" "$F/dpress" && ! grep -q "Turn the car off" "$DLOG" && left'
rm -f "$F/fakemount"; reset; repin
rm -f "$F/proc/mounts"; touch_run 1; reset   # CMU TUNE on again
printf 'rootfs / rootfs ro 0 0\n' > "$F/proc/mounts"
echo "printf 'rootfs / rootfs rw 0 0\\n' > '$F/proc/mounts'" > "$F/tt.hook"   # TouchTune leaves / rw, says so only in its log
dt_off; : > "$F/tt.fail"
touch_run 1 0 1
check 'root still rw after a failure (no helper said so): told at the end, RESTART restarts' 'grep -q "Stopped: DRIVE TOUCH. Not restarted." "$DLOG" && grep -q "One last step did not finish" "$DLOG" && grep -q "^--confirm|LATER|RESTART||1$" "$F/dpress" && restarted'
rm -f "$F/proc/mounts" "$F/tt.hook"; reset; dt_on
# finished automatic rollback: tidied up behind one notice
printf '4\n0\n' | $SHELL_BIN "$U/cmutune/menu" >/dev/null 2>&1; echo reason=test > "$RB/rollback-6.txt"
# the USB cannot be written (a file where its save folder goes): the record stays where it is, and
# the notice says so (it was moved to logs/seen whatever the copy did: Codex survey 2026-11-22 item 3)
rm -rf "$U/cmutune-logs"; : > "$U/cmutune-logs"
touch_run 0 0 0
check 'automatic rollback, USB not written: the record stays on the car, said so' 'grep -q "CMU TUNE removed itself" "$DLOG" && grep -q "not start twice); logs stay on car\." "$DLOG" && [ -f "$RB/rollback-6.txt" ] && [ ! -e "$RB/seen/rollback-6.txt" ] && grep -q "^rollback: records not saved to the USB" "$LOG_U" && ! restarted'
# (adv14 D05: the notice ended every entry with this USB, so MORE and TOOLS were out of reach)
checkv 'automatic rollback, USB not written: CLOSE goes on to the first screen and MORE' 'grep -q "^screen: CMU TUNE removed itself .* button=CLOSE$" "$LOG_U" && grep -q "^screen: CMU TUNE .* button=MORE$" "$LOG_U" && grep -q "^screen: More .* button=CLOSE$" "$LOG_U" && left' 'grep "^screen" "$LOG_U"'
rm -f "$U/cmutune-logs"; reset
# the copy reached the USB but the record cannot be moved aside on the car (a file where seen/
# goes): not called archived; it stays, and the notice comes again next time
mkdir -p "$RB"; rm -rf "$RB/seen"; : > "$RB/seen"
touch_run 0 0 0
checkv 'automatic rollback, record not moved aside on the car: said to stay, first screen follows' 'grep -q "not start twice); logs stay on car\." "$DLOG" && [ -f "$RB/rollback-6.txt" ] && grep -q "^rollback: saved to the USB, but not moved aside on the car" "$LOG_U" && grep -q "^screen: More .* button=CLOSE$" "$LOG_U"' 'grep -e "^screen" -e "^rollback" "$LOG_U"'
rm -f "$RB/seen"; rm -rf "$U/cmutune-logs"; reset
touch_run
check 'automatic rollback: one notice, record archived, profiler off, AA DR follows, no restart' 'grep -q "CMU TUNE removed itself" "$DLOG" && [ ! -f "$RB/rollback-6.txt" ] && ! prof_on && pin_ok && ! restarted'
rm -rf "$U/cmutune-logs"; reset
# rollback record while still installed (unfinished rollback): FIX puts originals back and restarts
touch_run 1; reset; echo result=incomplete > "$RB/rollback-7.txt"
touch_run 1
check 'unfinished rollback: FIX restores, AA DR follows, restarted' 'sm_is "$ORIG_SM" && ! prof_on && pin_ok && grep -q "Fixed. Restarting" "$DLOG" && restarted && [ ! -f "$RB/rollback-7.txt" ]'
rm -rf "$U/cmutune-logs"; reset
# 20b. a finished rollback (its record says result=restored, car/boot.sh) whose record could not be
# saved, then a successful INSTALL (adv14c E1): the next entry is the usual first screen, never FIX
# (FIX would undo the working install), and SAVE LOGS still takes the record to the USB
printf '4\n0\n' | $SHELL_BIN "$U/cmutune/menu" >/dev/null 2>&1   # what the rollback leaves: phase 1 off, profiler on
printf 'result=restored\nreason=two boots without UI confirmation\n' > "$RB/rollback-8.txt"
rm -rf "$U/cmutune-logs"; : > "$U/cmutune-logs"   # the USB cannot take the save
touch_run 0 1   # the notice: CLOSE; the first screen: INSTALL
checkv 'finished rollback, record not saved, INSTALL: CMU TUNE on again, restarted' 'grep -q "not start twice); logs stay on car\." "$DLOG" && ct_on && restarted' 'grep -e "^screen" -e "^rollback" -e "^restart" "$LOG_U"'
touch_run 0 0   # the next entry after the restart: MORE, CLOSE
checkv 'finished rollback, then a working install: the next entry is the usual first screen, no FIX' '! grep -q "did not" "$DLOG" && grep -q "^screen: CMU TUNE .* button=MORE$" "$LOG_U" && grep -q "Everything is up to date" "$DLOG" && ct_on && ! restarted && left' 'grep "^screen" "$LOG_U"'
rm -f "$U/cmutune-logs"; touch_run 1 0   # a USB that can be written: SAVE LOGS, LATER
checkv 'finished rollback, then a working install: SAVE LOGS takes the record to the USB' 'ls "$U"/logs-*/cmu-tune/rollback-8.txt "$U"/logs-*/cmu-tune/seen/rollback-8.txt 2>/dev/null | grep -q . && grep -q "CMU TUNE  saved" "$DLOG" && ct_on' 'ls -R "$U"/logs-* | head -n 20; grep "^screen" "$LOG_U"'
# the same record left in place by the install of an earlier version: it waits for SAVE LOGS in seen/
printf 'result=restored\nreason=two boots without UI confirmation\n' > "$RB/rollback-9.txt"; touch_run 0 0
check 'a finished rollback record an earlier install left: usual first screen, the record waits in seen/' '! grep -q "did not" "$DLOG" && [ -f "$RB/seen/rollback-9.txt" ] && [ ! -f "$RB/rollback-9.txt" ] && ct_on && ! restarted'
printf '4\n2\n0\n' | $SHELL_BIN "$U/cmutune/menu" >/dev/null 2>&1; rm -rf "$U/cmutune-logs" "$U"/logs-* "$U"/mx5dr-logs-* "$RB/seen"; reset; repin
# half-finished files: LATER changes nothing; FIX restores and restarts
mkdir -p "$BK"; cp -p "$F/jci/sm/sm.conf" "$BK/jci__sm__sm.conf.orig"
cp -p "$ORACLE/sm.conf" "$F/jci/sm/sm.conf"; echo stale > "$F/pin"
touch_run 0
check 'half-finished, LATER: nothing changed' 'grep -q "did not" "$DLOG" && sm_is "$P1_SM" && [ "$(regs)" = 0 ]'
touch_run 1
check 'half-finished, FIX: originals, AA DR follows, restarted' 'sm_is "$ORIG_SM" && pin_ok && grep -q "Fixed. Restarting" "$DLOG" && restarted'
reset; repin

# 21. truthful rollback messages (review round 3)
# 21a. AA DR was the only step and failed: nothing else changed, no retried registration
touch_run 1; reset   # everything current first, so AA DR is the only step
echo stale > "$F/pin"; echo '1 precheck_failed:locked' > "$F/reb.mode"
touch_run 1 0
check 'only AA DR, fails: nothing changed, the reason on the screen, one registration try' 'grep -q "Stopped: AA DR. Not restarted." "$DLOG" && grep -q "Why: precheck_failed:locked" "$DLOG" && grep -q "Nothing was changed" "$DLOG" && [ "$(regs)" = 1 ] && ! restarted'
reset; repin
# 21b. AA DR fails after a CMU TUNE UPDATE: CMU TUNE comes back at the stick's version, said so
echo 0.0.1 > "$F/data_persist/cmu-tune/installed-version"; echo 9.9.9 > "$U/bundle-version"; : > "$F/trial.fail"
touch_run 1 0
check 'aa dr fails after a cmu tune update: the screen shows CMU TUNE at the new version' 'grep -q "Changed: CMU TUNE" "$DLOG" && grep -q "CMU TUNE: on 0.0.1, profiler on > on $(cat "$U/cmutune/version.txt"), profiler on" "$LOG_U" && pin_ok && ! restarted'
echo "$(car_v)" > "$U/bundle-version"; reset

# 22. review round 3 (codex): an AA DR install cut off before installed.txt (pending marker left)
rm -f "$MX/installed.txt"; : > "$MX/pending"
touch_run 0 0
check 'interrupted aa dr install: shown as failed, REPAIR' 'grep -qE "AA DR +failed > [0-9.]+ +REPAIR" "$DLOG"'
touch_run 1
check 'interrupted aa dr install: INSTALL recovers it (menu 4) then installs, restarted' '[ "$(kinds)" = "4 |1 0 |" ] && [ -f "$MX/installed.txt" ] && [ ! -e "$MX/pending" ] && pin_ok && restarted'
reset
rm -f "$MX/installed.txt"; : > "$MX/pending"
touch_run 0 2 2 1
check 'interrupted aa dr install: REMOVE recovers it, not called removed before that' '[ "$(kinds)" = "4 |" ] && [ ! -e "$MX/pending" ] && ! grep -q "could not be removed" "$DLOG" && restarted'
install_mx5dr "$(cat "$U/bundle-version")"; reset

# 23. review round 4 (code-review)
# 23a. an installed AA DR whose update was cut off (pending marker): INSTALL refuses; REINSTALL
#      saves its logs, then recovers (menu 4) and installs again (menu 1)
: > "$MX/pending"
touch_run 0 0
check 'installed aa dr cut off mid-update: screen C points to REINSTALL' 'grep -q "not running normally" "$DLOG" && grep -q "(interrupted)" "$DLOG" && [ ! -f "$F/trial.calls" ]'
: > "$MX/pending"; touch_run 0 2 1 1
check 'installed aa dr cut off mid-update, REINSTALL: logs, 4, 1, installed, restarted' '[ "$(kinds)" = "3 |4 |1 0 |" ] && [ -f "$MX/installed.txt" ] && [ ! -e "$MX/pending" ] && pin_ok && restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
# 23b. a leftover install lock with AA DR installed is handled the same way (REINSTALL: logs, 4, 1)
mkdir -p "$F/data_persist/.mx5dr-install-lock"
cat > "$F/trial4.hook" <<EOF
rmdir "$F/data_persist/.mx5dr-install-lock" 2>/dev/null
EOF
touch_run 0 2 1 1
rmdir "$F/data_persist/.mx5dr-install-lock" 2>/dev/null
check 'leftover install lock: REINSTALL saves logs, recovers via menu 4, installs' '[ "$(kinds)" = "3 |4 |1 0 |" ]'
rm -rf "$F/trial4.hook" "$U"/logs-* "$U"/mx5dr-logs-*; reset; repin
# 23c. REMOVE from a stick whose AA DR is older than the car's: AA DR is left alone, said so
echo 0.0.1 > "$U/bundle-version"
touch_run 0 2 2 1
check 'remove, older AA DR on the stick: not uninstalled, told' 'grep -q "AA DR stays (car has" "$DLOG" && [ -f "$MX/installed.txt" ] && [ ! -f "$F/trial.calls" ] && restarted'
echo "$(car_v)" > "$U/bundle-version"; reset; touch_run 1; reset
# 23d. AA DR not ready and this stick cannot repair it: the screen says what is needed (no loop)
echo notenabled > "$F/reb.mode"; echo 0.0.1 > "$U/bundle-version"
touch_run 0 0
check 'not ready, older stick: screen C names the USB it needs' 'grep -q "This USB has no AA DR" "$DLOG" && [ ! -f "$F/trial.calls" ]'
echo "$(car_v)" > "$U/bundle-version"; reset

# 24. review round 4 (codex): TouchTune leaves Common.js patched but both keys as before
dt_off; cat > "$F/tt.hook" <<EOF
cp "$F/Common.patched.js" "$F/jci/gui/common/js/Common.js"
EOF
: > "$F/tt.fail"
touch_run 1 0
check 'touchtune leaves Common.js patched, keys restored: the screen shows Common.js changed' 'grep -q "Stopped: DRIVE TOUCH. Not restarted." "$DLOG" && grep -q "Changed: DRIVE TOUCH" "$DLOG" && grep "changed from the start" "$LOG_U" | grep -q "Common.js=stock.*Common.js=patched"'
rm -f "$F/tt.hook"; reset; dt_on

# 25. review round 5 (codex)
# 25a. AA DR stops itself while the first screen is open: INSTALL plans again and refuses
echo 1.0.9 > "$U/bundle-version"
echo "echo tripped > '$F/reb.mode'" > "$F/dialog.hook"
touch_run 1 0 0
check 'aa dr stopped while the screen was open: INSTALL refuses, nothing ran' 'grep -q "not running normally" "$DLOG" && [ ! -f "$F/trial.calls" ] && [ "$(car_v)" != 1.0.9 ] && ! restarted'
echo "$(car_v)" > "$U/bundle-version"; reset
# 25a2. what the first screen offered was done while it was open (DRIVE TOUCH set meanwhile): the
#       plan at the press is empty: no AA DR step, no restart, said so (adv14 D1)
dt_off; echo "cp '$F/Common.patched.js' '$F/jci/gui/common/js/Common.js'; echo disable > '$F/sys/class/nvram/nv-config/keys/bus_bcm_speed_restriction'; echo disable > '$F/sys/class/nvram/nv-config/keys/lvds_speed_restriction'" > "$F/dialog.hook"
touch_run 1 0
checkv 'nothing left to install at the press: no step runs, no restart, said so' 'grep -qE "DRIVE TOUCH +not set +ADD" "$DLOG" && grep -q "Nothing to install" "$DLOG" && ! grep -q "Installing" "$DLOG" && [ "$(regs)" = 0 ] && [ ! -f "$F/trial.calls" ] && ! tt_ran && ! restarted && dt_is_on' 'cat "$DLOG"; grep -e "^plan" -e "^install" "$LOG_U"'
reset
# 25a3. another tool changed the files while the first screen was open: REINSTALL decides on the car
#       as it is at the press, not on the reading the first screen was drawn from (adv14 D1); (at
#       the end the safety net registers AA DR for the files now in place, as before)
cp -p "$F/jci/sm/sm.conf" "$F/sm.keep"; echo "echo '<!-- other tool -->' >> '$F/jci/sm/sm.conf'" > "$F/dialog.hook"
touch_run 0 2 1 1
check 'files changed by another tool while the screen was open: REINSTALL does not run, no restart' '[ ! -f "$F/trial.calls" ] && ! grep -q "Reinstall CMU TUNE and AA DR?" "$DLOG" && ! restarted'
cp -p "$F/sm.keep" "$F/jci/sm/sm.conf"; rm -f "$F/sm.keep"; reset
# 25b. SAVE LOGS while AA DR is not running for good (not_enabled): no promise that a restart fixes it
echo notenabled > "$F/reb.mode"
touch_run 1
check 'save logs, aa dr not running: paused/REINSTALL note, LATER does not restart' 'grep -q "had stopped needs REINSTALL" "$DLOG" && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset

# 26. review round 5 (code-review)
# 26a. REINSTALL asks first; CANCEL changes nothing
touch_run 0 2 1 0
check 'reinstall: asks first, CANCEL changes nothing' 'grep -q "Reinstall CMU TUNE and AA DR?" "$DLOG" && grep -q "options go back" "$DLOG" && [ ! -f "$F/trial.calls" ] && ! restarted'
reset
# 26b. AA TOUCH that cannot be added does not hold back the other parts
ct_off_car; rm -rf "$OA"; cp "$STOCK_SM/sm.conf" "$STOCK_SM/sm_WCP.conf" "$F/jci/sm/"
sed -i 's/name="jcinavi"/name="jcinavi2"/' "$F/jci/sm/sm.conf"; repin
touch_run 0 0
check 'aa touch cannot be added: CHECK, not ADD, INSTALL still offered' 'grep -qE "AA TOUCH +cannot be added +CHECK" "$DLOG" && grep -q "INSTALL: marked items" "$DLOG"'
ct_off_car; reset
# 26b2. an earlier oem-aa-mod release on the car: UPDATE replaces its libraries, nothing else of AA TOUCH
: > "$F/aaknown"   # ct_off_car above: the car export sm files, AA touch on
for f in libpatch-blmjciaapa.so libpatch-svcjcinavi.so libpatch-aap_service.so; do
    echo "old $f" > "$OA/$f"; echo "0.9.1 $(md5sum "$OA/$f" | cut -d' ' -f1) $f" >> "$F/aaknown"
done
AACONF=$(md5sum "$OA/libpatch.conf" | cut -d' ' -f1)
export CMUTUNE_AATOUCH_KNOWN=$F/aaknown
touch_run 0 0
check 'aa touch of an earlier release: UPDATE offered with both versions' 'grep -qE "AA TOUCH +0\.9\.1 > 0\.10\.0 +UPDATE" "$DLOG"'
touch_run 1
check 'aa touch update: libraries replaced, libpatch.conf kept, one restart' 'grep -q "AA touch updated (0.9.1 -> 0.10.0)" "$LOG_U" && [ "$(cat "$OA/libpatch-blmjciaapa.so")" = libpatch-blmjciaapa.so ] && [ "$(md5sum "$OA/libpatch.conf" | cut -d" " -f1)" = "$AACONF" ] && restarted && ! grep -q "Stopped: " "$DLOG"'
unset CMUTUNE_AATOUCH_KNOWN; ct_off_car; reset
# 26c. installed AA DR stopped and cut off mid-update (its check says "pending" first, as the real one):
#      INSTALL refuses; REINSTALL saves its logs first, then recovers (menu 4) and installs (menu 1)
echo tripped > "$F/reb.mode"; : > "$MX/pending"
touch_run 0 0
check 'stopped and interrupted: INSTALL refuses, nothing ran' 'grep -q "not running normally" "$DLOG" && grep -q "(interrupted)" "$DLOG" && [ ! -f "$F/trial.calls" ]'
echo tripped > "$F/reb.mode"; : > "$MX/pending"
touch_run 0 2 1 1
check 'stopped and interrupted, REINSTALL: logs first, then 4 and 1' '[ "$(kinds)" = "3 |4 |1 0 |" ] && [ ! -e "$MX/pending" ] && restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; install_mx5dr "$(cat "$U/bundle-version")"; reset

# 26d. a root that was already writable before the stick went in is not reported as our failure
printf 'rootfs / rootfs rw 0 0\n' > "$F/proc/mounts"
touch_run 0 0
check 'root rw from before: no "one last step" notice' '! grep -q "One last step did not finish" "$DLOG"'
rm -f "$F/proc/mounts"; reset
# 27. SAVE LOGS from MORE while parts still need INSTALL (review round 6)
dt_off; touch_run 0 1 1
check 'save logs from MORE with work pending: saved, both tools' 'grep -q "DRIVE TOUCH +not set +ADD\|INSTALL: marked items" "$DLOG" && ls -d "$U"/logs-*/cmu-tune >/dev/null 2>&1'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; dt_on; reset

# 28. review round 7 (codex): AA DR stops itself during INSTALL, after the re-plan, before its step
ct_off_car; echo 1.0.9 > "$U/bundle-version"; : > "$F/reb.tripct"
touch_run 1 0
check 'aa dr stops during INSTALL: its logs saved before it is armed again, restarted' '[ "$(kinds)" = "3 |1 0 |" ] && restarted'
echo "$(car_v)" > "$U/bundle-version"; reset; repin

# 29. review round 7 (code-review): one AA DR classifier
# 29a. runtime_disabled_pending is a stop request, not an interrupted install: INSTALL refuses
echo rdpending > "$F/reb.mode"
touch_run 0 0
check 'runtime_disabled_pending: screen C stopped, not "interrupted", nothing ran' 'grep -q "not running normally" "$DLOG" && grep -q "(runtime_disabled_pending)" "$DLOG" && ! grep -q "interrupted" "$DLOG" && [ ! -f "$F/trial.calls" ]'
reset
# 29b. SAVE LOGS with a running pre-rebaseline AA DR: RESTART offered (a restart does bring it back)
legacy_mx5dr
touch_run 0 1 0
check 'save logs, legacy aa dr (state unknown): LATER/RESTART offered, not "not running"' 'grep -q "AA DR paused until a restart" "$DLOG"'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; install_mx5dr "$(cat "$U/bundle-version")"; reset; repin
# 29c. REMOVE with neither installed but their files still on the car (an earlier removal whose
#      second half did not run): the files are deleted, no restart. A part that cannot be deleted
#      (still running in this boot, refused by AA DR) is said so, and REMOVE again finishes it.
printf '4\n2\n0\n' | $SHELL_BIN "$U/cmutune/menu" >/dev/null 2>&1; rm -f "$MX/installed.txt"; repin
mkdir -p "$F/proc/77"; printf '/bin/sh\000/data_persist/cmu-tune/profiler.sh\000' > "$F/proc/77/cmdline"; : > "$F/trial.purgefail"
touch_run 0 2 2 1 0
check 'remove, nothing installed, files in use: nothing deleted, told to restart and remove again' '[ -d "$CT" ] && [ -d "$MX" ] && grep -q "CMU TUNE: files NOT deleted" "$DLOG" && grep -q "AA DR: files NOT deleted" "$DLOG" && grep -q "Try TOOLS, REMOVE again after a" "$DLOG" && ! restarted'
check 'remove, files in use: the reasons are in the log, and no CMU TUNE log was exported while it runs' 'grep -q "CMU TUNE of this boot still runs" "$LOG_U" && grep -q "Refused, nothing deleted" "$LOG_U" && ! ls -d "$U"/logs-*/cmu-tune >/dev/null 2>&1'
rm -rf "$F/proc/77" "$U"/logs-* "$U"/mx5dr-logs-*; reset
touch_run 0 2 2 1 0
LD=$(ls -d "$U"/logs-* 2>/dev/null | tail -n 1)
check 'remove with nothing installed: the files an earlier removal left are saved to the USB, then deleted, no restart' '[ "$(kinds)" = "3 |6 6 |" ] && [ -d "$LD/cmu-tune" ] && ls "$LD"/aa-dr/mx5dr-logs-*.sha256 >/dev/null 2>&1 && [ ! -e "$CT" ] && [ ! -e "$MX" ] && grep -q "Removal finished" "$DLOG" && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*
install_mx5dr "$(cat "$U/bundle-version")"; reset; touch_run 1; reset
# 29d. after REMOVE both parts were installed again before the stick saw a new boot: the mark is
#      dropped, nothing is deleted, the usual screen follows
touch_run 0 2 2 1; reset; touch_run 1; reset
echo "fedcba9876543210" > "$F/proc/sys/kernel/random/boot_id"
touch_run 0 0
check 'mark from an earlier boot, both installed again: nothing deleted, mark dropped, usual screen' 'ct_on && [ -f "$MX/installed.txt" ] && [ -d "$CT/logs" ] && [ ! -f "$MARK" ] && [ ! -f "$F/trial.calls" ] && grep -q "Everything is up to date" "$DLOG"'
# 29e. only AA DR was installed again: the CMU TUNE files go, AA DR keeps its own
printf '4\n2\n0\n' | $SHELL_BIN "$U/cmutune/menu" >/dev/null 2>&1; repin
echo "an-earlier-boot" > "$MARK"
touch_run 0
check 'mark from an earlier boot, AA DR installed: only the CMU TUNE files are deleted' '[ ! -e "$CT" ] && [ -f "$MX/installed.txt" ] && grep -q "CMU TUNE: nothing left on the car" "$DLOG" && grep -q "AA DR is installed: files stay" "$DLOG" && [ ! -f "$MARK" ] && [ ! -f "$F/trial.calls" ] && ! restarted'
echo "0123456789abcdef" > "$F/proc/sys/kernel/random/boot_id"; reset; touch_run 1; reset
# 29f. after the restart the logs cannot be saved (USB not writable there, AA DR's export fails):
#      a part whose logs did not reach the USB keeps every file; REMOVE again saves and deletes
touch_run 0 2 2 1; reset
echo "fedcba9876543210" > "$F/proc/sys/kernel/random/boot_id"
rm -rf "$U/cmutune-logs"; : > "$U/cmutune-logs"; : > "$F/trial.savefail"
touch_run 0
# (a full USB: no restart helps, the mark on this USB stays and its next entry finishes: Codex
# survey 2026-11-22 item 7; the mark was dropped and REMOVE had to be found again)
check 'after the restart, logs not saved: nothing is deleted, said so, no restart asked, mark kept' '[ -d "$CT/logs" ] && [ -d "$MX" ] && [ "$(kinds)" = "3 |" ] && grep -q "CMU TUNE: kept, logs not saved." "$DLOG" && grep -q "AA DR: kept, logs not saved." "$DLOG" && grep -q "It finishes when this USB is in" "$DLOG" && ! { grep -i "restart" "$DLOG" | grep -qv "INSTALL: marked items, one restart."; } && ! restarted && [ -f "$MARK" ]'
check 'after the restart, logs not saved: the log says why' 'grep -q "CMU TUNE logs not saved to the USB" "$LOG_U" && grep -q "AA DR logs not saved to the USB" "$LOG_U"'
rm -f "$U/cmutune-logs" "$F/trial.savefail"; rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
touch_run 0
check 'the next entry with the USB writable: finishes by itself (logs saved, files deleted, mark gone)' '[ "$(kinds)" = "3 |6 6 |" ] && ls -d "$U"/logs-*/cmu-tune >/dev/null 2>&1 && [ ! -e "$CT" ] && [ ! -e "$MX" ] && grep -q "Removal finished" "$DLOG" && [ ! -f "$MARK" ] && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; echo "0123456789abcdef" > "$F/proc/sys/kernel/random/boot_id"
install_mx5dr "$(cat "$U/bundle-version")"; reset; touch_run 1; reset
# 29f2. owner car 2026-12-13: the finish after the restart failed at every entry and the session
#       ended there, so INSTALL was out of reach. The first screen now follows the failure note.
touch_run 0 2 2 1; reset
echo "fedcba9876543210" > "$F/proc/sys/kernel/random/boot_id"
: > "$F/trial.savefail"
touch_run 0 1
checkv 'finish fails after the restart: the first screen follows the note, INSTALL installs both' \
    'grep -q "Saving the logs failed" "$DLOG" && grep -q "INSTALL: marked items" "$DLOG" && ct_on && [ -f "$MX/installed.txt" ] && restarted && left' 'cat "$DLOG"; tails "$LOG_U"'
rm -f "$F/trial.savefail"; rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
touch_run 0 0
checkv 'installed again over the kept files: the next entry drops the mark, usual screen' \
    '[ ! -f "$MARK" ] && grep -q "Everything is up to date" "$DLOG"' 'cat "$DLOG"'
echo "0123456789abcdef" > "$F/proc/sys/kernel/random/boot_id"; reset
# 29g. REMOVE with neither installed: CMU TUNE's logs cannot be written to the USB, AA DR's files
#      are in use (kept): the USB is named, no restart is recommended for it (adv14 D1)
printf '4\n2\n0\n' | $SHELL_BIN "$U/cmutune/menu" >/dev/null 2>&1; rm -f "$MX/installed.txt"; repin
rm -rf "$U/cmutune-logs"; : > "$U/cmutune-logs"; : > "$F/trial.purgefail"
touch_run 0 2 2 1 0
checkv 'remove, CMU TUNE logs not written to the USB, AA DR in use: the USB named, no restart advice' '[ -d "$CT/logs" ] && [ -d "$MX" ] && grep -q "CMU TUNE: kept, logs not saved." "$DLOG" && grep -q "AA DR: files NOT deleted." "$DLOG" && grep -q "once the USB can be written" "$DLOG" && ! awk "/CMU TUNE: kept, logs not saved/ {p = 1} p" "$DLOG" | grep -qi "restart" && ! restarted' 'cat "$DLOG"'
rm -f "$U/cmutune-logs" "$F/trial.purgefail"; rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
# 29h. only AA DR's files left and its export fails on the car (not the USB): no USB advice
rm -rf "$CT"; printf 'finish_exit=0\nexport_exit=1\nprune_exit=skipped\n' > "$F/trial3.extra"
touch_run 0 2 2 1 0
checkv 'remove, AA DR export fails on the car: said the save failed, no USB advice, files kept' '[ -d "$MX" ] && grep -q "AA DR: kept, logs not saved." "$DLOG" && grep -q "Saving the logs failed" "$DLOG" && ! grep -q "USB can be written" "$DLOG" && ! restarted' 'cat "$DLOG"'
rm -f "$F/trial3.extra"; rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
touch_run 0 2 2 1 0; rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset   # AA DR's files go
install_mx5dr "$(cat "$U/bundle-version")"; reset; touch_run 1; reset

# 30. review round 8 (codex): a pre-rebaseline AA DR cannot report a stop: INSTALL refuses,
#     REINSTALL saves its logs first, then updates it
legacy_mx5dr
touch_run 0 0
check 'legacy aa dr: INSTALL refuses (state unreadable), nothing ran' 'grep -q "not running normally" "$DLOG" && grep -q "(too-old)" "$DLOG" && [ ! -f "$F/trial.calls" ]'
legacy_mx5dr; touch_run 0 2 1 1
check 'legacy aa dr, REINSTALL: logs first, then trial 1, restarted' '[ "$(kinds)" = "3 |1 0 |" ] && [ -f "$MX/tools/rebaseline.sh" ] && restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset

# 31. review round 8 (code-review)
# 31a. "not ready" may hide a stop: REINSTALL saves the logs first, then installs
echo guard > "$F/reb.mode"; touch_run 0 2 1 1
check 'not ready (guard): REINSTALL saves logs first, then trial 1' '[ "$(kinds)" = "3 |1 0 |" ] && restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset; repin
# 31b. a broken rebaseline.sh: "not ready", REINSTALL logs then trial 1 (which puts the tool back)
echo broken > "$F/reb.mode"; touch_run 0 0
check 'broken rebaseline: screen says not ready, not "stopped itself"' 'grep -q "not running normally" "$DLOG" && grep -q "(no-result" "$DLOG"'
echo broken > "$F/reb.mode"; touch_run 0 2 1 1
check 'broken rebaseline, REINSTALL: logs, trial 1, no stopped_meanwhile' '[ "$(kinds)" = "3 |1 0 |" ] && ! grep -q stopped_meanwhile "$DLOG" && restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset; repin
# 31c. REMOVE with CMU TUNE off and AA DR not on this stick: nothing changes, no restart
CC=$F/jci/scripts/check-config.sh
cp -p "$ROOTFS/jci/scripts/start_wifi.sh" "$ROOTFS/jci/scripts/check-config.sh" "$F/jci/scripts/"
r31c=$(printf '3\n0\n' | "$SHELL_BIN" "$U/cmutune/menu" 2>&1)
checkv 'remove setup: radio edits installed and tracked' '[ -s "$CT/applied/jci__scripts__check-config.sh.rec" ]' 'echo "$r31c"'
echo '# other tool during removal' >> "$CC"; cp -p "$CC" "$F/check-config.foreign"
printf '4\n2\n0\n' | $SHELL_BIN "$U/cmutune/menu" >/dev/null 2>&1; repin; mv "$U/bundle-version" "$F/bv.away"
touch_run 0 2 2 1 0
check 'remove, CMU TUNE off, AA DR not on stick: the CMU TUNE files go, foreign radio script and AA DR untouched, no restart' 'grep -q "CMU TUNE: nothing left on the car" "$DLOG" && grep -q "AA DR is installed: files stay" "$DLOG" && [ ! -e "$CT" ] && cmp -s "$CC" "$F/check-config.foreign" && cmp -s "$U/radio-backup-1/jci__scripts__check-config.sh.orig" "$ROOTFS/jci/scripts/check-config.sh" && [ -f "$MX/installed.txt" ] && [ ! -f "$F/trial.calls" ] && ! restarted'
rm -f "$CC" "$F/jci/scripts/start_wifi.sh" "$F/check-config.foreign"
mv "$F/bv.away" "$U/bundle-version"; reset
# 31d. REMOVE of a stopped AA DR saves its logs first; a failed save removes nothing
echo tripped > "$F/reb.mode"; printf 'finish_exit=0\nexport_exit=1\nprune_exit=skipped\n' > "$F/trial3.extra"
touch_run 0 2 2 1
check 'remove stopped aa dr, save fails: nothing removed, no restart' '[ "$(kinds)" = "3 |" ] && [ -f "$MX/installed.txt" ] && ! restarted'
rm -f "$F/trial3.extra" "$F/trial.calls" "$U"/mx5dr-logs-*; echo tripped > "$F/reb.mode"; touch_run 0 2 2 1
[ "$(kinds)" = "3 |4 |" ] || echo "  (31d trial calls: $(kinds); dialog: $(tr '\n' ' ' < "$DLOG" | tail -c 300))"
check 'remove stopped aa dr: logs saved, then removed' '[ "$(kinds)" = "3 |4 |" ] && [ ! -f "$MX/installed.txt" ] && ls "$U"/logs-*/aa-dr/mx5dr-logs-*.sha256 >/dev/null 2>&1'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset; touch_run 1; reset; repin
# 31e. same-version REINSTALL whose trial 1 fails before writing: reported as failed, not done
: > "$F/trial.fail"; touch_run 0 2 1 1
check 'same-version reinstall, trial 1 fails: Stopped: AA DR, not Done' 'grep -q "Stopped: AA DR. Not restarted." "$DLOG" && ! grep -q "^Done" "$DLOG"'
reset; touch_run 1; reset; repin
# 31f. REINSTALL with nothing on the stick to reinstall (car has newer CMU TUNE and AA DR): told, no restart
v_car=$(car_v); sed -i "s/^version=.*/version=9.9.9/" "$MX/installed.txt"; echo 9.9.9 > "$F/data_persist/cmu-tune/installed-version"
touch_run 0 2 1 1
check 'reinstall, car newer on both: "Nothing on this USB", nothing ran, no restart' 'grep -q "Nothing on this USB can be" "$DLOG" && [ ! -f "$F/trial.calls" ] && ! restarted'
sed -i "s/^version=.*/version=$v_car/" "$MX/installed.txt"; cat "$U/cmutune/version.txt" > "$F/data_persist/cmu-tune/installed-version"; reset
# 31g. an interrupted first install is recovered before anything changes; a failed recovery changes nothing
rm -f "$MX/installed.txt"; : > "$MX/pending"; : > "$F/trial.rmfail"; CT0=$(m5 "$F/jci/sm/sm.conf")
touch_run 1 0
check 'interrupted first install, recovery fails: trial 4 first, sm untouched' '[ "$(kinds)" = "4 |" ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$CT0" ] && ! restarted'
rm -f "$MX/pending" "$F/trial.rmfail"; install_mx5dr "$(cat "$U/bundle-version")"; reset; repin

# 33. review round 9 (code-review)
# 33b. the export before REMOVE fails: says AA DR may be paused, RESTART offered and honoured
echo tripped > "$F/reb.mode"; : > "$F/trial.savefail"; touch_run 0 2 2 1 1
check 'remove, export fails: said so, nothing removed, no restart' 'grep -q "could not be saved" "$DLOG" && [ -f "$MX/installed.txt" ] && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset; repin

# 34. review round 10: REINSTALL saved the logs, then trial 1 failed
# 34a. a stopped (tripped) AA DR stays off after a restart: told to use REINSTALL, no restart offered
echo tripped > "$F/reb.mode"; : > "$F/trial.fail"; touch_run 0 2 1 1 0 1
check 'reinstall stopped, export ok, trial 1 fails: "stays off", no restart offered' '[ "$(kinds)" = "3 |1 0 |" ] && grep -q "AA DR paused until a restart" "$DLOG" && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset; touch_run 1; reset; repin
# 34c. REMOVE of a one-boot AA DR saves its logs first
echo policy > "$F/reb.mode"; touch_run 0 2 2 1
check 'remove one-boot aa dr: logs saved, then removed' '[ "$(kinds)" = "3 |4 |" ] && [ ! -f "$MX/installed.txt" ]'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset; install_mx5dr "$(cat "$U/bundle-version")"; touch_run 1; reset; repin

# 13. a second start while one runs leaves quietly; a left-over lock file does not block
exec 7> "$F/tmp/cmutune-touch.lock"
flock -n 7 || exit 1
touch_run 1
check 'second start: ignored while the first runs' '[ ! -s "$DLOG" ] && grep -q "second start ignored" "$LOG_U"'
flock -u 7
exec 7>&-
touch_run 0 0
check 'left-over lock file: runs normally' 'grep -qE "CMU TUNE +[a-z0-9]" "$DLOG"'
reset

# 40. wireless Android Auto screens (installer/SCREENS_V4.md; logic: TRIAL_ENTRY_DESIGN.md). A stub installed guard
# answers `status` from the car files (gs: overrides); a stub waa_arm.sh on the stick records every
# run and behaves like the wrapper (waa.hook: another answer).
G=$MX/guard; WD=$F/data_persist/waa; BOOT=$(cat "$F/proc/sys/kernel/random/boot_id")
mkdir -p "$G"
cat > "$G/mx5dr-guard" <<EOF
#!/bin/sh
[ "\$1" = status ] || exit 2
[ ! -f "$F/gs.fail" ] || exit 2
[ ! -f "$F/gs.hook" ] || . "$F/gs.hook"
# as the real guard reports its standing setting guard/waa-on (aa-dr/src/guard print_status,
# tests/recovery/test_guard_waa.py): waa_on=yes and, for the menus, waa_arm=pending
arm=absent; on=no; [ ! -e "$G/waa-on" ] || { arm=pending; on=yes; }
VERIFY=ok PERSIST=enabled INPUTS=ok WSTATE=ok THIS=none ARM= ON= SEL=no OLDGEN= PHONE_GUARD=
[ ! -f "$F/gs" ] || . "$F/gs"
printf 'status_schema=1\nverify=%s\npersist=%s\nselected_this_boot=%s\nwaa_arm=%s\nwaa_inputs=%s\nwaa_state=%s\nwaa_this_boot=%s\n' "\$VERIFY" "\$PERSIST" "\$SEL" "\${ARM:-\$arm}" "\$INPUTS" "\$WSTATE" "\$THIS"
# v1.6.13 and earlier also reported the phone service's guard fence.
case "\$PHONE_GUARD:\$WSTATE:\$THIS" in
    1:*|*:waa_disabled:*|*:waa_bt_fail:*|*:*:no:imu_not_off)
        bt=absent; [ ! -e "$G/bt-fail" ] || bt=present; printf 'bt_fail_guard=%s\n' "\$bt";;
esac
# the guard of v1.6.0/v1.6.1 (OLDGEN=1) has no standing setting: no waa_on= line
[ -n "\$OLDGEN" ] || printf 'waa_on=%s\n' "\${ON:-\$on}"
EOF
chmod +x "$G/mx5dr-guard"
waa_stick() {
    mkdir -p "$U/waa"
    cat > "$U/waa_arm.sh" <<EOF
#!/bin/sh
echo "\${1:-arm}" >> "$F/waa.calls"
[ ! -f "$F/waa.hook" ] || . "$F/waa.hook"
case "\${1:-arm}" in
  --cancel) : > "$G/waa-owner-off"
            if [ -e "$G/waa-on" ]; then rm -f "$G/waa-on"; echo withdrawn; echo waa_arm_result=canceled; exit 0; fi
            echo 'waa_arm_result=off reason=nothing_pending'; exit 1;;
  *) if [ -e "$G/waa-on" ]; then rm -f "$G/waa-owner-off"; echo waa_arm_result=already_pending; exit 0; fi
     : > "$G/waa-on"; rm -f "$G/waa-consumed" "$G/waa-owner-off"; echo waa_arm_result=armed;;
esac
EOF
}
base_stick() { rm -rf "$U/waa" "$U/waa_arm.sh"; }
# prepared: what INSTALL left with the wireless parts, and wireless off by the owner's TURN OFF
# (guard/waa-owner-off): since INSTALL turns it on (owner 2026-11-22), that is how a car is off.
# no_choice: off without that record (a car of v1.6.0-v1.6.2, or a refused turn-on).
prepared() { printf 'mx5dr-waa-prepare-v1\nprepared=%s\nreason=%s\n' "${1:-yes}" "${2:-ok}" > "$G/waa-prepare"
              mkdir -p "$MX/waa"; : > "$MX/waa/waa-daemon"; : > "$G/waa-owner-off"; }
no_choice() { rm -f "$G/waa-owner-off"; }
wreset() {
    rm -f "$G/waa-on" "$G/waa-owner-off" "$G/waa-consumed" "$G/waa-last" "$G/waa-startup" "$G/waa-prepare" "$MX/bt-off" "$G/normal.trial" "$F/gs" "$F/gs.fail" \
          "$F/gs.hook" "$F/waa.calls" "$F/waa.hook" "$F/dialog.slow" "$F/trial3.extra" "$MX/pending" "$G/bt-fail" "$MX/logs/bt-fail"
    rm -rf "$WD" "$F/tmp/mx5dr-waa-once" "$F/tmp/waa" "$F/tmp/waa-aac" "$F/proc/4242" "$F/proc/4243" "$F/var/run/waa-ap" "$U"/logs-* "$U"/mx5dr-logs-*
    echo "123.45 100.00" > "$F/proc/uptime"; echo "$BOOT" > "$F/proc/sys/kernel/random/boot_id"; reset
}
wcalls() { cat "$F/waa.calls" 2>/dev/null | tr '\n' '|'; }
seen() { grep -q -- "$1" "$DLOG"; }
# the stub dialog log holds each screen as its kind|text; a shell whose echo expands \n (dash) spreads
# the text over several lines, BusyBox ash keeps the two characters: both read as one spaced line
# (the window shown at once before the first screen and on an INSTALL press is not counted: the
# screens keep their numbers)
screen() { awk -v n="$1" '/^--[a-z0-9-]*\|/ {skip = index($0, "--info|Checking the car") == 1; if (!skip) k++} !skip && k == n {gsub(/\\n/, " "); printf "%s ", $0}' "$DLOG"; }
flat() { awk '{gsub(/\\n/, " "); printf "%s ", $0}' "$DLOG"; }
lines_with() {   # the line count of this run's dialog whose text contains $1
    awk -v t="$1" 'function done() { if (hit) print n } /^--[a-z0-9-]*\|/ { done(); n = 0; hit = 0 }
        /^NO_ANSWER$/ { next } { n += split($0, part, /\\n/); if (index($0, t)) hit = 1 } END { done() }' "$DLOG" | head -n 1; }
wlog() { grep -q -- "$1" "$LOG_U"; }
hold_lock() {
    mkdir -p "$WD"
    exec 7>> "$WD/lock"
    flock -n 7 || exit 1
    LOCK_HELD=yes
}
drop_lock() { flock -u 7; exec 7>&-; LOCK_HELD=; }
# The CMU's storage layout: /data_persist -> /mnt/data_persist and /mnt -> /tmp/mnt (relative here),
# so the kernel names the installed daemon /tmp/mnt/data_persist/... in /proc/<pid>/exe.
mkdir -p "$F/tmp/mnt"; mv "$F/data_persist" "$F/tmp/mnt/data_persist"; ln -s tmp/mnt "$F/mnt"; ln -s mnt/data_persist "$F/data_persist"
# The owner's rules (installer/SCREENS_V4.md): LEFT is always a safe one; on the wireless screens
# the buttons keep fixed places: status BACK | REFRESH [| TURN ON or TURN OFF or RESTART] (each acts
# at once, owner 2026-11-22: no confirm question), restart LATER | RESTART; a state only a restart
# makes take effect offers RESTART on the right (owner 2026-11-22), and "on from the next start",
# which no re-read can change, is BACK | TURN OFF | RESTART (BACK | RESTART without the wrapper);
# the first screen keeps MORE left and gets WIRELESS AA in the middle.
left_safe() {
    awk -F'|' '$2 !~ /^(BACK|LATER|CLOSE|CANCEL|MORE)$/ { print "  left not safe: " $2 " (" $3 "|" $4 ")"; bad = 1 }
        END { exit bad }' "$F/dpress"; }
same_places() {
    awk -F'|' 'function no() { print "  out of place: " $1 " " $2 "|" $3 "|" $4; bad = 1 }
        $0 ~ /\|REFRESH\|/ && !($2 == "BACK" && $3 == "REFRESH" && ($4 == "" || $4 == "TURN ON" || $4 == "TURN OFF" || $4 == "RESTART")) { no() }
        $0 ~ /TURN ON|TURN OFF/ && $3 != "REFRESH" && !($2 == "BACK" && $3 == "TURN OFF" && $4 == "RESTART") { no() }
        $0 ~ /\|RESTART\|/ && $3 == "RESTART" && $2 != "LATER" && !($1 == "--confirm" && $2 == "BACK") { no() }
        $0 ~ /\|RESTART\|/ && $4 == "RESTART" && $2 != "BACK" { no() }
        $0 ~ /WIRELESS AA/ && !($2 == "MORE" && $3 == "WIRELESS AA" && ($4 == "INSTALL" || $4 == "SAVE LOGS")) { no() }
        END { exit bad }' "$F/dpress"; }
# every run of this section is checked for both
touch_run() { run_touch "$@"
              left_safe >> "$F/hitbad" || :; same_places >> "$F/hitbad" || :; }
: > "$F/hitbad"; W40=$(($(wc -l < "$F/alldialogs") + 1))   # this section's dialogs start here
# AA DR's stopped export on the stick (only the wireless sibling left after REMOVE): export.ok = verified
printf '%s\n' '#!/bin/sh' "echo export >> '$F/trial.calls'" \
    "[ -f '$F/export.ok' ] || { echo 'mx5dr: Incomplete wireless capture'; exit 1; }" \
    "n=\$(ls '$U'/mx5dr-logs-*.sha256 2>/dev/null | wc -l); : > '$U'/mx5dr-logs-e\$n.tar; echo x > '$U'/mx5dr-logs-e\$n.tar.sha256" \
    'echo wireless_export=verified' > "$U/export_logs.sh"

# 40a. no wireless shown: dialogs and log lines byte-identical to the touch.sh before unit 3b, apart
# from the menu's status pages (the first screen reads the car once now, five times then)
REF=${TOUCH_REF:-96f9a54}
git -C "$REPO" show "$REF:car/touch.sh" > "$F/touch.ref" 2>/dev/null || : > "$F/touch.ref"
# (the first screen's columns since adv14 D1: 15 for the text, every row within 36 characters)
sed -i "s/%-12s %-18s %s/%-12s %-15s %s/" "$F/touch.ref"
cp "$U/cmutune/touch.sh" "$F/touch.new"
# (a status page: from the dashed line to "choice: "; a menu choice's own lines follow that prompt
# in the old flow, and stand alone in the new one)
# (also without the rows that came later: the screen rows, the environment row, step times)
no_status() { awk '/^== menu  exit=/ || /^screen: / || /^touch: env / || /^save: aa-dr / {next} $0 == "----------------------------------------" {skip = 1; next}
    skip && /^choice: / {skip = 0; sub(/^choice: /, ""); if ($0 == "") next} /^== / {sub(/ uptime=[0-9]*-[0-9]*$/, "")} !skip'; }
ab_run() {   # $1 = touch.sh to use, the rest = answers; prints dialogs and log (start line dropped)
    t=$1; shift; cp "$t" "$U/cmutune/touch.sh"; rm -rf "$U"/logs-* "$U"/mx5dr-logs-* "$U"/cmutune-logs; reset
    # (without the progress windows: the ones at once before the first screen and the renewed SAVE
    # LOGS windows came later, as wireless had nothing to do with them)
    touch_run "$@"; awk '/^--[a-z0-9-]*\|/ {skip = index($0, "--info|") == 1} !skip' "$DLOG"; grep -v '^touch: started' "$LOG_U" | no_status
}
# (a first run settles one-time state, e.g. the first press confirming an install, before comparing)
# The old logger added an empty stderr heading on each rebaseline check.
# Remove only that heading from the reference. A new one must still fail the comparison.
same_flow() { [ -s "$F/touch.ref" ] && ab_run "$F/touch.ref" "$@" > /dev/null &&
              { ab_run "$F/touch.new" "$@" > "$F/ab.new"
                ab_run "$F/touch.ref" "$@" | sed '/^== mx5dr rebaseline --check stderr$/d' > "$F/ab.ref"
                cmp -s "$F/ab.ref" "$F/ab.new" || { diff "$F/ab.ref" "$F/ab.new" | head -n 20 | sed 's/^/  /'; false; }; }; }
for setup in 'wreset; base_stick' 'wreset; base_stick; prepared'; do
    eval "$setup"
    check "unchanged without wireless ($setup): MORE, CLOSE" 'same_flow 0 0'
    check "unchanged without wireless ($setup): MORE, TOOLS, BACK, CLOSE" 'same_flow 0 2 0 0'
    check "unchanged without wireless ($setup): SAVE LOGS from MORE" 'same_flow 0 1 0'
done
cp "$F/touch.new" "$U/cmutune/touch.sh"
wreset; base_stick; prepared; touch_run 0 0
check 'unchanged without wireless: no wireless line in the log' '! grep -q "^wireless:" "$LOG_U" && ! grep -qi "wireless" "$DLOG"'
# a stick with the wireless parts: the first screen has a WIRELESS AA row of its own, five rows,
# no info line (owner 2026-11-22); nothing of AA DR on the car yet: INSTALL brings it, turned on
wreset; waa_stick; mv "$MX" "$F/mx.held"; touch_run 1 0 0; rm -rf "$MX"; mv "$F/mx.held" "$MX"
check 'wireless stick, AA DR not on the car: row WIRELESS AA off > on ADD, INSTALL, five lines' 'screen 1 | grep -q "WIRELESS AA  off > on  *ADD" && grep -q "^--3-button-dialog|MORE|WIRELESS AA|INSTALL|1$" "$F/dpress" && [ "$(lines_with "WIRELESS AA  off")" = 5 ] && ! screen 1 | grep -q "INSTALL: marked items"'
check 'wireless stick, AA DR not on the car: WIRELESS AA says INSTALL turns it on' 'screen 2 | grep -q "Wireless Android Auto is off. INSTALL on the first screen turns it on." && grep -q "^--confirm|BACK|REFRESH||0$" "$F/dpress"'

# 40b. off: the first screen gets WIRELESS AA in the middle; screen 2; BACK returns to the first screen
wreset; waa_stick; prepared
touch_run 1 0
check 'first screen: the usual rows and WIRELESS AA off OFF (turned off by the owner), MORE | WIRELESS AA | SAVE LOGS' 'screen 1 | grep -q "^--3-button-dialog|CMU TUNE .*WIRELESS AA  off  *OFF *$" && ! screen 1 | grep -q "Everything is up to date" && grep -q "^--3-button-dialog|MORE|WIRELESS AA|SAVE LOGS|1$" "$F/dpress"'
check 'off: BACK | REFRESH | TURN ON with the owner text' 'screen 2 | grep -q "Wireless Android Auto is off. Turn it on to use it from the next start on." && grep -q "^--3-button-dialog|BACK|REFRESH|TURN ON|0$" "$F/dpress"'
check 'off: BACK returns to the first screen, nothing turned on' 'screen 3 | grep -q "WIRELESS AA  off  *OFF" && [ ! -f "$F/waa.calls" ]'
check 'off: the wireless screen and its press are in the touch log' 'wlog "^screen: Wireless Android Auto is off. | shown=[0-9]* answered=[0-9]* button=BACK$" && wlog "^screen: CMU TUNE .* button=WIRELESS AA$"'
check 'off: one log line with the fields' 'wlog "^wireless: boot=01234567 fw=ok prep=yes:ok product=ok guard=ok verify=ok persist=enabled arm=absent .* owner=off -> ready normal normal"'
# whether the daemon is alive (a readlink per process) is asked only with the lifetime lock held
check 'off, no lock: the processes are not searched for the daemon' 'wlog " lock=absent .* alive=- "'
# off without the owner's record (a v1.6.2 car with it off): INSTALL turns it on, so the row says so
wreset; waa_stick; prepared; no_choice; touch_run 0 0
check 'off, never turned off by the owner: WIRELESS AA off > on ADD, and INSTALL in place of SAVE LOGS' 'screen 1 | grep -q "WIRELESS AA  off > on  *ADD" && grep -q "^--3-button-dialog|MORE|WIRELESS AA|INSTALL|0$" "$F/dpress"'
# INSTALL with AA DR as it is: the wireless part is one TURN ON, then the usual restart
wreset; waa_stick; prepared; no_choice; touch_run 2
check 'INSTALL of the wireless row alone: one TURN ON, then the restart, no question' '[ "$(wcalls)" = "arm|" ] && [ -e "$G/waa-on" ] && restarted && ! seen "Restart now"'
rm -f "$U"/logs-* "$U"/mx5dr-logs-*; reset; repin
wreset; waa_stick; prepared; no_choice; echo '[ "${1:-arm}" = --cancel ] || { echo "waa_arm_result=off reason=state_unusable"; exit 1; }' > "$F/waa.hook"; touch_run 2 0 0
check 'INSTALL of the wireless row alone, refused: says so, no restart' 'flat | grep -q "Couldn.t turn on wireless Android Auto. WIRELESS AA on the first screen says why." && ! restarted'
rm -f "$F/waa.hook"; reset; repin
# The switch is already on when final Wi-Fi request cleanup encounters a write error.
wreset; waa_stick; prepared; no_choice
mkdir -p "$WD"; printf ': > "%s/radio-arm"; chmod 555 "%s"\n' "$WD" "$WD" > "$F/waa.hook"
touch_run 2 0
chmod 755 "$WD"; rm -f "$F/waa.hook"
check 'wireless-only INSTALL, request cleanup fails: changed wireless setting reported' \
    '[ -e "$G/waa-on" ] && grep -q "Changed: WIRELESS AA" "$DLOG" && grep -q "WIRELESS AA: off > on" "$LOG_U" && ! restarted'
reset; repin
# the first screen stays up however often the owner comes back to it (it closed itself at the fifth
# return: survey 2026-11-22), and MORE likewise after TOOLS, BACK
wreset; waa_stick; prepared; touch_run 1 0 1 0 1 0 1 0 1 0 1 0
check 'six times WIRELESS AA, BACK: the first screen comes back each time (seven)' '[ "$(grep -c "^--3-button-dialog|MORE|WIRELESS AA|" "$F/dpress")" = 7 ] && left'
wreset; waa_stick; prepared; touch_run 0 2 0 2 0 2 0 2 0 2 0 2 0 0
check 'MORE, six times TOOLS, BACK, then CLOSE: More comes back each time (seven)' '[ "$(grep -c "^--3-button-dialog|CLOSE|SAVE LOGS|TOOLS|" "$F/dpress")" = 7 ] && left'
wreset; waa_stick; prepared; touch_run 1 1 0
check 'REFRESH reads again, nothing asked' '[ "$(grep -c "^wireless: boot=" "$LOG_U")" -ge 3 ] && [ ! -f "$F/waa.calls" ]'

# 40c. TURN ON acts at once (owner 2026-11-22: no CANCEL | TURN ON question): one run, read back,
# LATER | RESTART every time
wreset; waa_stick; prepared
echo 'echo s183-private-helper >&2' > "$F/waa.hook"
touch_run 1 2 0 0
check 'turn on: fixed result survives without helper stderr' 'wlog "exit=0 result=armed" && ! wlog "s183-private-helper"'
check 'turn on: one press, one run of the wrapper, no question' '[ "$(wcalls)" = "arm|" ] && ! seen "Turn wireless Android Auto on?" && ! grep -q "^--confirm|CANCEL|" "$F/dpress"'
check 'turn on: restart question LATER | RESTART; LATER keeps running' 'flat | grep -q "Wireless Android Auto is on. It starts with the next start. Restart now to use it?" && grep -q "^--confirm|LATER|RESTART||0$" "$F/dpress" && ! restarted'
check 'turn on, LATER: on, starts with the next start, BACK | TURN OFF | RESTART' 'flat | grep -q "Wireless Android Auto is on. It starts with the next start." && grep -q "^--3-button-dialog|BACK|TURN OFF|RESTART|0$" "$F/dpress"'
check 'turn on clears the owner record' '[ ! -e "$G/waa-owner-off" ]'
touch_run 0 0
check 'first screen then says: WIRELESS AA on OK' 'screen 1 | grep -q "WIRELESS AA  on  *OK"'
wreset; waa_stick; prepared
touch_run 1 2 1
check 'turn on, RESTART: read again at the press, then the restart' '[ "$(wcalls)" = "arm|" ] && restarted && [ "$(grep -c "^wireless: boot=" "$LOG_U")" -ge 4 ]'
# LATER, then a change of mind in the same start (Codex survey item 6): RESTART on the status screen
wreset; waa_stick; prepared
touch_run 1 2 0 2
check 'turn on, LATER, then RESTART on the status screen: read again at the press, one restart' '[ "$(wcalls)" = "arm|" ] && restarted && [ "$(grep -c "^restart: requested" "$LOG_U")" = 1 ] && grep -q "^--3-button-dialog|BACK|TURN OFF|RESTART|2$" "$F/dpress" && [ "$(grep -c "^wireless: boot=" "$LOG_U")" -ge 4 ]'
wreset; waa_stick; prepared; : > "$G/waa-on"
# the guard stops answering from its third reading (first screen, status screen, the press)
rm -f "$F/gs.n"; echo "n=\$((\$(cat '$F/gs.n' 2>/dev/null || echo 0) + 1)); echo \$n > '$F/gs.n'; [ \$n -lt 3 ] || exit 2" > "$F/gs.hook"
touch_run 1 2 0 0
check 'on from the next start, the car changes before RESTART: no restart, said so, the new screen' '! restarted && seen "The car changed meanwhile, so" && wlog "at RESTART the car reads unknown" && flat | grep -q "Can.t tell if wireless Android Auto is on."'
rm -f "$F/gs.hook" "$F/gs.n"
wreset; waa_stick; prepared; : > "$G/waa-on"
touch_run 1 1 0 0
check 'on from the next start: TURN OFF in the middle turns it off at once' '[ "$(wcalls)" = "--cancel|" ] && [ ! -e "$G/waa-on" ] && screen 4 | grep -q "Wireless Android Auto is off. Turn it on to use it from the next start on." && ! restarted'
wreset; waa_stick; prepared
printf '[ "${1:-arm}" = --cancel ] || { : > "%s/waa-on"; echo waa_arm_result=already_pending; exit 0; }\n' "$G" > "$F/waa.hook"
touch_run 1 2 0 0
check 'TURN ON when it is already on (a second press elsewhere): the restart question, no second run' '[ "$(wcalls)" = "arm|" ] && seen "Restart now to use it?"'
wreset; waa_stick; prepared
echo "[ \"\${1:-arm}\" = --cancel ] || echo \": > '$F/gs.fail'\" > '$F/dialog.hook'" > "$F/waa.hook"
touch_run 1 2 1 0
check 'guard changed during the restart question: no restart, cannot-tell note' 'flat | grep -q "Can.t tell if wireless Android Auto is on. Nothing was restarted." && ! restarted && wlog "at RESTART the car reads unknown"'
wreset; waa_stick; prepared
touch_run 1 2
check 'restart question lost after TURN ON: stays on for the next start' '[ "$(wcalls)" = "arm|" ] && [ -f "$G/waa-on" ] && [ ! -e "$G/waa-owner-off" ] && ! restarted'
# probation is confirmed only after a usable answer; an answer 2 counts only where three buttons show
wreset; waa_stick; prepared
printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\ncommitted=yes\nreason=ok\ntrial=/tmp/mx5dr-trial-abc123/sm.conf\n' "$BOOT" > "$G/waa-last"
echo 'THIS=yes:ok' > "$F/gs"; : > "$PRB"
touch_run 1 2
check 'two-button status screen answering 2: nothing happens, no first-boot confirmation from it' '! seen "Turn on wireless" && [ "$(grep -c "^== menu 7 " "$LOG_U")" -le 1 ]'
rm -f "$PRB"

# 40d. a missing or garbled answer to TURN ON: one checked turn-off at once; still unclear: screen 7
for hook in 'echo nothing; exit 0' 'echo waa_arm_result=armed; echo waa_arm_result=armed; exit 0' \
            'echo waa_arm_result=armed; exit 1' 'echo waa_arm_result=armed; echo trailing; exit 0' \
            'echo waa_arm_result=uncertain; exit 3' 'exit 0' "printf 'waa_arm_result=armed'; exit 0" \
            "printf 'waa_arm_result=ar\\000med\\n'; exit 0"; do
    wreset; waa_stick; prepared
    printf '[ "${1:-arm}" = --cancel ] || { : > "%s/waa-on"; %s; }\n' "$G" "$hook" > "$F/waa.hook"
    touch_run 1 2 0
    check "unclear answer ($hook): turned off at once, no restart" \
        '[ "$(wcalls)" = "arm|--cancel|" ] && seen "Wireless Android Auto is off." && ! seen "Restart now" && ! restarted && [ ! -e "$G/waa-on" ]'
done
wreset; waa_stick; prepared
printf '[ "${1:-arm}" = --cancel ] && exit 3; : > "%s/waa-on"; exit 0\n' "$G" > "$F/waa.hook"
touch_run 1 2 0 0
check 'turning off unclear too: screen 7 (cannot tell, TURN OFF), no restart' 'flat | grep -q "Can.t tell if wireless Android Auto is on. Stay parked and press TURN OFF." && ! restarted && [ -e "$G/waa-on" ]'
rm -f "$G/waa-on" "$F/waa.calls"
touch_run 1 2
check 'screen 7 fails while unresolved: one more checked turn-off (bounded), no restart' 'wcalls | grep -q "^arm|--cancel|--cancel|" && wlog "status screen failed while unresolved" && ! restarted'
rm -f "$F/waa.hook"
wreset; waa_stick; prepared
echo '[ "${1:-arm}" = --cancel ] || { echo waa_arm_result=armed; exit 0; }' > "$F/waa.hook"
touch_run 1 2 0
check 'says on but does not read back as on: cannot-tell note, no restart question' '! seen "Restart now" && seen "Nothing was restarted." && wlog "after turning on the car reads ready"'
wreset; waa_stick; prepared
echo '[ "${1:-arm}" = --cancel ] || { echo "waa_arm_result=off reason=imu_on"; exit 1; }' > "$F/waa.hook"
touch_run 1 2 0 0
check 'refused: the owner reason, it stays off' 'flat | grep -q "Couldn.t turn on wireless Android Auto: the phone motion option is on. It stays off." && [ "$(wcalls)" = "arm|" ]'

# 40e. on (every start until TURN OFF, owner 2026-11-21): TURN OFF; base stick: what turns it off;
# before session-ending screens
wreset; waa_stick; prepared; no_choice; : > "$G/waa-on"
touch_run 1 1 0 0
check 'on, a start that is not wireless: TURN OFF turns it off at once, the status screen reads off, no question, no note' '[ "$(wcalls)" = "--cancel|" ] && screen 4 | grep -q "Wireless Android Auto is off. Turn it on to use it from the next start on." && [ ! -e "$G/waa-on" ] && [ -e "$G/waa-owner-off" ] && ! seen "Turn wireless Android Auto off?" && ! seen "Every start is as before"'
check 'after TURN OFF the first screen says WIRELESS AA off OFF (an update keeps it off)' 'screen 5 | grep -q "WIRELESS AA  off  *OFF"'
wreset; base_stick; prepared; : > "$G/waa-on"
touch_run 1 0
check 'base stick, on: no TURN OFF; says what turns it off' 'flat | grep -q "Wireless Android Auto is on. It starts with the next start. TURN OFF needs the wireless stick." && grep -q "^--confirm|BACK|RESTART||0$" "$F/dpress" && [ ! -f "$F/waa.calls" ] && ! seen "SAVE LOGS turns it off"'
wreset; base_stick; prepared; : > "$G/waa-on"; echo 'WSTATE=waa_disabled' > "$F/gs"
touch_run 1 0
check 'base stick, on but latched: paused, and what turns it off' 'flat | grep -q "Wireless Android Auto is paused: it stopped itself. BACK, SAVE LOGS keeps the details. TURN OFF needs the wireless stick."'
wreset; waa_stick; prepared; echo 'PHONE_GUARD=1' > "$F/gs"; : > "$G/waa-on"; : > "$G/bt-fail"; touch_run 1 0; rm -f "$G/bt-fail"
check 'v1.6.13 guard with a product Bluetooth fence: cannot start, says why, TURN OFF stays' 'flat | grep -q "Wireless Android Auto is on, but it can.t start: Bluetooth problem last time." && grep -q "^--3-button-dialog|BACK|REFRESH|TURN OFF|0$" "$F/dpress" && ! flat | grep -q "It starts with the next start"'
wreset; waa_stick; prepared; : > "$G/waa-on"; cp "$F/jci/version.ini" "$F/version.ini.held"; : > "$F/jci/version.ini"
touch_run 2 0
check 'unsupported version record with it on: the wireless screen comes first, TURN OFF works' '[ "$(wcalls)" = "--cancel|" ] && seen "not supported" && flat | grep -q "Wireless Android Auto can.t be turned on: this CMU version is not supported."'
touch_run 0
check 'unsupported version record, off: the usual cannot-install screen only' 'screen 1 | grep -q "not supported" && ! seen "Wireless Android Auto"'
cp "$F/version.ini.held" "$F/jci/version.ini"

# T5: the first screen never says only "on" while wireless cannot start: the WIRELESS AA row
wreset; waa_stick; prepared; : > "$G/waa-on"; mkdir -p "$WD"; echo 'reason=reset-in-wireless-boot boot=x' > "$WD/disable-next-start"
echo 'WSTATE=waa_disabled' > "$F/gs"; touch_run 0 0
check 'first screen, on but latched: WIRELESS AA on, paused CHECK (T5)' 'screen 1 | grep -q "WIRELESS AA  on, paused  *CHECK" && grep -q "^--3-button-dialog|MORE|WIRELESS AA|SAVE LOGS|0$" "$F/dpress"'
wreset; waa_stick; prepared; : > "$G/waa-on"; echo 'VERIFY=bad' > "$F/gs"; touch_run 0 0
check 'first screen, on but AA DR not running: WIRELESS AA on, paused CHECK' 'screen 1 | grep -q "WIRELESS AA  on, paused  *CHECK"'
wreset; waa_stick; prepared; : > "$G/waa-on"; touch_run 0 0
check 'first screen, on: WIRELESS AA on OK' 'screen 1 | grep -q "WIRELESS AA  on  *OK" && ! screen 1 | grep -q "paused"'
wreset; waa_stick; prepared no no_space; no_choice; touch_run 0 0
check 'first screen, never turned off but not prepared (no space): WIRELESS AA not possible CHECK, no INSTALL for it' 'screen 1 | grep -q "WIRELESS AA  not possible  *CHECK" && grep -q "^--3-button-dialog|MORE|WIRELESS AA|SAVE LOGS|0$" "$F/dpress"'
wreset; waa_stick; prepared; : > "$F/gs.fail"; touch_run 0 0
check 'first screen, an unclear reading: WIRELESS AA can.t tell CHECK' 'screen 1 | grep -q "WIRELESS AA  can.t tell  *CHECK"'
# G3 (codex-a 2): the stick's wrapper answers that the installed guard keeps no setting
wreset; waa_stick; prepared; echo 'echo waa_arm_result=needs_install; exit 1' > "$F/waa.hook"; touch_run 1 2 0 0
check 'TURN ON on a one-start guard: INSTALL first, nothing turned on, nothing withdrawn (G3)' 'flat | grep -q "Wireless Android Auto needs this version installed first. Press INSTALL on the first screen." && [ "$(wcalls)" = "arm|" ]'

# 40f. this start (wireless is on: a start runs wireless only with the setting on)
wreset; waa_stick; prepared; : > "$G/waa-on"
printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\ncommitted=yes\nreason=ok\ntrial=/tmp/mx5dr-trial-abc123/sm.conf\n' "$BOOT" > "$G/waa-last"
echo 'THIS=yes:ok' > "$F/gs"
touch_run 1 0
check 'this start, early: starting, BACK | REFRESH | TURN OFF' 'screen 2 | grep -q "Wireless Android Auto is on and starting. Press REFRESH to see the newest state." && grep -q "^--3-button-dialog|BACK|REFRESH|TURN OFF|0$" "$F/dpress"'
echo "400.00 1.00" > "$F/proc/uptime"; touch_run 1 0
check 'this start, after the wait without dated failure: cannot tell if it started' 'screen 2 | grep -q "Can.t tell if wireless Android Auto started."'
printf 'boot=%s launching\nfailed=storage_open errno=21\n' "$BOOT" > "$G/waa-startup"; touch_run 1 0
check 'this start, storage failure of this boot: did not start' 'screen 2 | grep -q "did not start this time: a storage problem. BACK, SAVE LOGS keeps the details."'
# car boot 109: the launcher refused the daemon; the daemon record is the earlier boot's
mkdir -p "$WD"; printf 'boot=%s refused\nfailed=launch_sm_argv\n' "$BOOT" > "$G/waa-startup"
echo "0ther000-0000-4000-8000-000000000000 0 0 4242 77 boot 0 0" > "$WD/state"; echo "40.00 1.00" > "$F/proc/uptime"; touch_run 1 0
check 'this start, the launcher refused the daemon: did not start; an earlier boot record is not shown as this one (car boot 109)' 'screen 2 | grep -q "Wireless Android Auto did not start this time; it tries again at the next start. BACK, SAVE LOGS keeps the details." && wlog "daemon=none failures=none ap=no dial=none .* startup=failed=launch_sm_argv .* -> this failed:launch on" && ! wlog "0ther000"'
# the same refusal in launch.log, this boot's: shown as this start's (the launcher appends the bare
# message with no boot id; only the startup record names the boot)
printf 'wireless configuration selected but the daemon was not started: sm_argv\n' > "$WD/launch.log"; touch_run 1 0
check 'this start, the launcher refused the daemon: launch.log shown as this start' 'wlog "wireless: launch.log wireless configuration selected but the daemon was not started: sm_argv"'
rm -f "$WD/state" "$WD/launch.log"
# and the stale copy of the same line once this boot's daemon launched (car boots 110 and 111 showed
# boot 109's sm_argv line while their daemon ran; it stayed byte for byte from the 12-05 upload to
# the 12-19 one and was logged at every reading, cmu-20261219-_OXH cmutune-touch-log.txt 73, 87,
# 117, 357, beside decision-startup.txt "launching"): not this start's, and not logged again at
# every reading. The file itself stays for SAVE LOGS (aa-dr/packaging/waa_export.sh); the guard's
# spare file is read the same way.
wreset; waa_stick; prepared; : > "$G/waa-on"
printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\ncommitted=yes\nreason=ok\ntrial=/tmp/mx5dr-trial-abc123/sm.conf\n' "$BOOT" > "$G/waa-last"
echo 'THIS=yes:ok' > "$F/gs"; printf 'boot=%s launching\n' "$BOOT" > "$G/waa-startup"
mkdir -p "$WD"; printf 'wireless configuration selected but the daemon was not started: sm_argv\n' > "$WD/launch.log"
printf 'wireless configuration selected but the daemon was not started: state_directory\n' > "$G/waa-launch-refusal"
touch_run 1 0
checkv 'stale launch.log refusal, this boot started the daemon: not logged as a status, the file kept (car boot 109 on 110/111 to 12-19)' \
    '! wlog "wireless: launch.log" && ! wlog "wireless: refusal" && grep -q "not started: sm_argv" "$WD/launch.log" && grep -q "not started: state_directory" "$G/waa-launch-refusal"' \
    'grep -e "wireless: launch" -e "wireless: refusal" "$LOG_U"'
rm -f "$WD/launch.log" "$G/waa-launch-refusal"
# each record file is read against this boot's startup record with its own reason (review of
# 12cf9bff). A boot the guard declined (committed=no) runs the launcher for nothing (start_waa.sh
# current_receipt exits before it writes anything), so its retained line is an earlier boot's;
# without a record of this boot the boot cannot be told; after a daemon-side failure
# (failed=storage_open, failed=snapshot_start, waa/daemon) a retained launch reason cannot be this
# boot's; and the record's own startup_record refusal is this boot's, never dated earlier
# (start_waa.sh leaves `boot=<this> launching` standing when its fsync fails)
wreset; waa_stick; prepared; : > "$G/waa-on"
printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\ncommitted=no\nreason=claimed\ntrial=none\n' "$BOOT" > "$G/waa-last"
echo 'THIS=no:claimed' > "$F/gs"
printf 'boot=0ther000-0000-4000-8000-000000000000 refused\nfailed=launch_sm_argv\n' > "$G/waa-startup"
mkdir -p "$WD"; printf 'wireless configuration selected but the daemon was not started: sm_argv\n' > "$WD/launch.log"
touch_run 1 0
checkv 'declined boot makes the provenance of retained sm_argv clear' \
    'wlog "wireless: launch.log (an earlier boot) wireless configuration selected but the daemon was not started: sm_argv" && ! wlog "wireless: launch.log wireless configuration"' \
    'grep "wireless: launch" "$LOG_U"'
rm -f "$G/waa-startup"; printf 'wireless configuration selected but the daemon was not started: sm_argv\n' > "$WD/launch.log"
touch_run 1 0
checkv 'missing startup file does not present a known old sm_argv as current' \
    'wlog "wireless: launch.log (an earlier boot) wireless configuration selected but the daemon was not started: sm_argv" && ! wlog "wireless: launch.log wireless configuration"' \
    'grep "wireless: launch" "$LOG_U"'
rm -f "$WD/launch.log"
# a current launch refusal beside an older one in the guard's spare file: each file's reason
# against the record on its own
printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\ncommitted=yes\nreason=ok\ntrial=/tmp/mx5dr-trial-abc123/sm.conf\n' "$BOOT" > "$G/waa-last"
echo 'THIS=yes:ok' > "$F/gs"
printf 'boot=%s refused\nfailed=launch_bds_stock\n' "$BOOT" > "$G/waa-startup"
printf 'wireless configuration selected but the daemon was not started: bds_stock\n' > "$WD/launch.log"
printf 'wireless configuration selected but the daemon was not started: state_directory\n' > "$G/waa-launch-refusal"
touch_run 1 0
checkv 'older fallback is distinguished from the current refusal' \
    'wlog "wireless: launch.log wireless configuration selected but the daemon was not started: bds_stock" && wlog "wireless: refusal (an earlier boot) wireless configuration selected but the daemon was not started: state_directory" && ! wlog "wireless: refusal wireless configuration" && ! wlog "wireless: launch.log (an earlier boot)"' \
    'grep -e "wireless: launch" -e "wireless: refusal" "$LOG_U"'
rm -f "$G/waa-launch-refusal" "$WD/launch.log"
# after a daemon-side failure of this boot (the record keeps `launching` and says failed=) a
# retained launch reason is an earlier boot's: this boot launched its daemon, so it is not logged
for f in storage_open 'snapshot_start errno=2'; do
    printf 'boot=%s launching\nfailed=%s\n' "$BOOT" "$f" > "$G/waa-startup"
    printf 'wireless configuration selected but the daemon was not started: sm_argv\n' > "$WD/launch.log"
    touch_run 1 0
    checkv "post-exec ${f%% *} does not log a stale sm_argv" \
        '! wlog "wireless: launch.log"' \
        'grep "wireless: launch" "$LOG_U"'
done
rm -f "$WD/launch.log"
# and this boot's own startup_record refusal (the record stays `boot=<this> launching` when its
# fsync fails, start_waa.sh): shown as this start
printf 'boot=%s launching\n' "$BOOT" > "$G/waa-startup"
printf 'wireless configuration selected but the daemon was not started: startup_record\n' > "$WD/launch.log"
touch_run 1 0
checkv 'current startup_record refusal is never dated earlier' \
    'wlog "wireless: launch.log wireless configuration selected but the daemon was not started: startup_record" && ! wlog "an earlier boot"' \
    'grep "wireless: launch" "$LOG_U"'
rm -f "$WD/launch.log" "$G/waa-startup"
# the reviewer's two-boot case (touch-review2, pod q-1209-080149-3241): a boot's record fsync failed
# (start_waa.sh:224), so the record kept `boot=<A> launching` beside its startup_record refusal in
# launch.log; the next ignition rewrote the record and ran the daemon. What decides is the daemon's
# own state record of this boot (storage_open saves it before any startup row, waa/daemon/storage.c:805;
# only the daemon writes it): present, no startup_record line can be this boot's, because the launcher
# refuses before it execs the daemon and runs once per boot. The committed receipt is not that
# evidence (the guard writes it at selection, before the launcher runs, guard.cpp waa_record: a
# committed=yes boot can still refuse startup_record), and a daemon.log startup row can be rotated or
# lost while the daemon ran.
wreset; waa_stick; prepared; : > "$G/waa-on"
printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\ncommitted=yes\nreason=ok\ntrial=/tmp/mx5dr-trial-abc123/sm.conf\n' "$BOOT" > "$G/waa-last"
echo 'THIS=yes:ok' > "$F/gs"
printf 'boot=%s launching\n' "$BOOT" > "$G/waa-startup"
mkdir -p "$WD"; printf 'wireless configuration selected but the daemon was not started: startup_record\n' > "$WD/launch.log"
touch_run 1 0
checkv 'fsync-failed start keeps its own startup_record refusal current' \
    'wlog "wireless: launch.log wireless configuration selected but the daemon was not started: startup_record" && ! wlog "an earlier boot"' \
    'grep "wireless: launch" "$LOG_U"'
rm -f "$WD/launch.log"
# next ignition: a new boot id, the launcher rewrote the record, the daemon runs
echo 72d60002-1234-4234-8234-0123456789ab > "$F/proc/sys/kernel/random/boot_id"
BOOT2=$(cat "$F/proc/sys/kernel/random/boot_id")
printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\ncommitted=yes\nreason=ok\ntrial=/tmp/mx5dr-trial-abc123/sm.conf\n' "$BOOT2" > "$G/waa-last"
printf 'boot=%s launching\n' "$BOOT2" > "$G/waa-startup"
echo "$BOOT2 0 0 4242 77 boot 0 0" > "$WD/state"
printf 'wireless configuration selected but the daemon was not started: startup_record\n' > "$WD/launch.log"
touch_run 1 0
checkv 'next boot with the daemon running does not log the retained startup_record' \
    '! wlog "wireless: launch.log"' \
    'grep "wireless: launch" "$LOG_U"'
rm -f "$WD/launch.log" "$G/waa-startup" "$WD/state"
echo "$BOOT" > "$F/proc/sys/kernel/random/boot_id"
# without a record of this boot (the state directory stayed unusable, so the launcher could write
# neither the record nor launch.log, only the guard's spare file) the boot cannot be told
printf 'wireless configuration selected but the daemon was not started: state_directory\n' > "$G/waa-launch-refusal"
touch_run 1 0
checkv 'no record of this boot: the retained fallback is not claimed for either boot' \
    'wlog "wireless: refusal (boot unknown) wireless configuration selected but the daemon was not started: state_directory" && ! wlog "wireless: refusal wireless configuration" && ! wlog "an earlier boot"' \
    'grep "wireless: refusal" "$LOG_U"'
rm -f "$G/waa-launch-refusal"
rm -f "$G/waa-startup"; echo "100.00 1.00" > "$F/proc/uptime"; mkdir -p "$WD"
printf 'waa-snapshot-v1 boot=%s\nevent=exit\n[end]\n' "$BOOT" > "$WD/volatile.snap"; touch_run 1 0
check 'this start, an exit snapshot without SAVE LOGS stop marker: stopped itself this time (T1)' 'screen 2 | grep -q "Wireless Android Auto stopped itself this time; it tries again at the next start. BACK, SAVE LOGS keeps the details." && ! screen 2 | grep -q "SAVE LOGS stopped it"'
printf 'THIS=yes:ok\nWSTATE=daemon_stop\n' > "$F/gs"; touch_run 1 0
check 'this start, exit snapshot and the SAVE LOGS stop marker: paused until the next start' 'screen 2 | grep -q "Wireless Android Auto is paused until the next start: SAVE LOGS stopped it."'
echo 'THIS=yes:ok' > "$F/gs"; rm -f "$WD/volatile.snap"
mkdir -p "$F/proc/4243" "$F/proc/4242"; ln -sfn /tmp/mnt/data_persist/mx5-aa-dr/waa/waa-daemon "$F/proc/4243/exe"; echo waa-daemon > "$F/proc/4243/comm"
echo BdsMainThread > "$F/proc/4242/comm"; ln -sfn /jci/bds/bds "$F/proc/4242/exe"
echo "$BOOT 0 0 4242 77 boot 0 0" > "$WD/state"
# car, v1.6.0: the daemon ran but the car's Wi-Fi never came up, and the screen said "on"
hold_lock; touch_run 1 0; drop_lock
check 'this start running, Wi-Fi not up yet, first try open: starting' 'screen 2 | grep -q "Wireless Android Auto is on and starting. Press REFRESH to see the newest state." && wlog "daemon=$BOOT 4242 offering failures=0 why=boot radio=0 ap=no .* -> this starting on"'
echo "300.00 1.00" > "$F/proc/uptime"; hold_lock; touch_run 1 0; drop_lock
check 'this start running, Wi-Fi still not up at 300 s: not ready (no verdict), BACK | REFRESH | TURN OFF' 'screen 2 | grep -q "^--3-button-dialog|Wireless Android Auto is on, but its Wi-Fi is not ready. Press REFRESH to check again. BACK, SAVE LOGS keeps the details. " && grep -q "^--3-button-dialog|BACK|REFRESH|TURN OFF|0$" "$F/dpress"'
echo "100.00 1.00" > "$F/proc/uptime"; echo "$BOOT 1 0 4242 77 ap-stock-owner 0 1" > "$WD/state"
# the daemon's own rows of a failed Wi-Fi start, as the shipped daemon writes them with the real ap.sh
# (adv7 opus-b tail_probe: "<ms> ap <reason>" first, then evidence, exit and cleanup rows)
cat > "$WD/daemon.log" <<ROWS
24701 startup boot=$BOOT failures=0 stopped=0 signal_seen=0 build=x
24715 listen_ready gen=x
24905 ap_start bds=4242 start=77
85133 ap wireless adapter unavailable (WIFI_GetMode -9997, 0) after 60 s
85135 ap preflight blm owner=:1.22 reply=method return int32 -9997 int32 0
85223 ap iw dev wlan0 info rc=0: Interface wlan0 type managed
85225 ap uptime 85.22
85228 ap session resources released
85228 ap_worker_exit status=256
85228 ap-unavailable offers=suspended
85237 ap_retry requires=eligible-dial remaining=1
85240 oem_keep why=first-failure kept=2 bytes=84000
ROWS
# and what buries the reason on a real start: one keeper row a minute, whatever the Wi-Fi does
i=0; while [ "$i" -lt 30 ]; do echo "$((145000 + i * 60000)) oem_keep why=tick kept=1 bytes=42000" >> "$WD/daemon.log"; i=$((i + 1)); done
hold_lock; touch_run 1 0; drop_lock
check 'first Wi-Fi try failed, still offering: retries now, REFRESH' 'screen 2 | grep -q "Wi-Fi is retrying now. Press REFRESH to check again." && ! screen 2 | grep -Eq "next start|SAVE LOGS" && wlog "offering failures=1 why=ap-stock-owner radio=1 ap=no dial=0 .* -> this no_wifi on"'
check 'Wi-Fi not up: the reason row and what follows it are on the stick (listen_ rows too, round 9 C); periodic rows are not' 'wlog "^wireless: daemon.log 85133 ap wireless adapter unavailable (WIFI_GetMode -9997, 0) after 60 s$" && wlog "^wireless: daemon.log 85135 ap preflight blm owner=" && wlog "^wireless: daemon.log 85237 ap_retry requires=eligible-dial remaining=1$" && wlog "^wireless: daemon.log 24701 startup " && wlog "daemon.log 24715 listen_ready" && ! wlog "oem_keep"'
# the retry failed too and the daemon stopped offering: the stick still gets the reason
{ echo '190001 ap_start bds=4242 start=77'; echo '190500 ap could not start hostapd, inspect /var/run/waa-ap/hostapd.log'; echo '190700 ap_worker_exit status=256'; echo '190701 offers_stopped reason=ap-retry-exhausted'; } >> "$WD/daemon.log"
echo "$BOOT 1 1 4242 77 ap-retry-exhausted 1 2" > "$WD/state"   # field 7: the phone dialed
hold_lock; touch_run 1 0; drop_lock
check 'offers stopped after the Wi-Fi retry: stopped itself this time, and its reason rows are on the stick' 'screen 2 | grep -q "stopped itself this time; it tries again at the next start" && wlog "^wireless: daemon.log 190500 ap could not start hostapd" && wlog "daemon.log 190701 offers_stopped reason=ap-retry-exhausted" && wlog "radio=2 ap=no dial=1 " && wlog "daemon.log 85133 ap wireless adapter unavailable"'
# T3 (codex-a, fable-b): the rows of THIS start only, every Wi-Fi row and the last 14 others. Row
# formats of the shipped daemon (waa/daemon note() calls, ap.sh log()): an earlier start's rows,
# then this start: a failed first try, the phone's dial, a failed retry, 20 periodic bca rows.
waa_rows() {   # $1 = the boot of the second startup row
    t=20000; r() { t=$((t + 137)); echo "$t $*"; }
    r "startup boot=0ther000-0000-4000-8000-000000000000 failures=0 stopped=0 signal_seen=0 build=x"
    r "ap could not start hostapd OLD-START"
    r "startup boot=$1 failures=0 stopped=0 signal_seen=0 build=x"
    r "bca_ready owner=:1.20"; r "ap_start bds=2112 start=1234"
    burst() { r "ap starting radio at uptime 5$1.20"; r "oem_keep why=tick kept=0003 skipped=none kept_bytes=1 total_bytes=1 files=1"
              r "ap readiness failed: enabled=no bssid=unknown ip=192.168.53.1 channel=unknown freq=unknown dhcp=up (check firewall/NMS if all ready) TRY$1"
              r "ap hostapd raw_state=none status_rc=1"; k=1; while [ "$k" -le 5 ]; do r "ap kernel [  11$1.0$k] wl12xx: line $k"; k=$((k + 1)); done
              r "ap hostapd exited status=1"; r "ap session resources released"; r "ap_worker_exit status=256"; r "ap-unavailable offers=suspended"; }
    burst 1; r "ap_retry requires=eligible-dial remaining=1"
    r "bca service=16 status=3 device=1 result=0 source=signal"; r "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1"
    r "ap_retry remaining=0"; r "ap_start bds=2112 start=1234"; burst 2
    r "offers_stopped reason=ap-retry-exhausted"
    k=0; while [ "$k" -lt 20 ]; do r "bca service=$((k % 6 + 1)) status=1 device=1 result=0 source=signal ROW$k"; k=$((k + 1)); done
}
cp "$WD/daemon.log" "$WD/daemon.log.keep"; waa_rows "$BOOT" > "$WD/daemon.log"
hold_lock; touch_run 1 0; drop_lock
# (the first screen's and the status screen's readings: each row once, the second adds nothing)
check 'daemon rows of this start: both tries reason rows and every Wi-Fi row, the dial, the last 8 bca rows, not an earlier start (T3, round 9 C)' '[ "$(grep -c "^wireless: boot=" "$LOG_U")" -ge 2 ] && wlog "readiness failed: .* TRY1$" && wlog "readiness failed: .* TRY2$" && wlog "daemon.log .* ap_retry remaining=0" && [ "$(grep -c "daemon.log .* ap kernel" "$LOG_U")" = 10 ] && [ "$(grep -c "daemon.log .* ROW[0-9]*$" "$LOG_U")" = 8 ] && wlog "ROW19$" && wlog "ROW12$" && ! wlog "ROW11$" && wlog "daemon.log .* rfcomm source=signal" && wlog "daemon.log .* offers_stopped reason=ap-retry-exhausted" && ! wlog "OLD-START" && ! wlog "oem_keep" && ! grep -q "daemon.log .*\(psk\|passphrase\|pin=\)" "$LOG_U"'
# round 9 C (codex-b replay of the owner's b0064 log): the stop helper's reconcile run writes a
# second startup of the same boot; the rows before it stay. The start split over the rotated
# segment (daemon.log.1) and the active one; a failed handover followed by 20 bca rows.
{ waa_rows "$BOOT"; echo "30001 startup boot=$BOOT failures=1 stopped=1 signal_seen=1 build=x"; echo "30002 exit reason=stop-marker"; } > "$WD/daemon.log"
hold_lock; touch_run 1 0; drop_lock
check 'a second startup of this boot (the stop helper) keeps the rows before it (round 9 C)' 'wlog "readiness failed: .* TRY1$" && wlog "daemon.log 30002 exit reason=stop-marker$"'
waa_rows "$BOOT" > "$WD/daemon.log.1"
{ echo "40001 lapse reason=activation-timeout attempts=1 x"; echo "40002 listen_reply gen=g1 reply=refused listen_boot=1 elapsed_ms=812"
  echo "40003 hmi_unavailable attempt=1"; echo "40004 shim-retired reason=lapse gen=g1 releasing_ap=1"; echo "40005 exit reason=shim-lost"
  k=0; while [ "$k" -lt 20 ]; do echo "$((40100 + k)) bca service=1 status=3 device=1 result=0 source=signal HROW$k"; k=$((k + 1)); done; } > "$WD/daemon.log"
hold_lock; touch_run 1 0; drop_lock
check 'a start over daemon.log.1 and daemon.log; a failed handover then 20 bca rows: every handover row and the first try stay (round 9 C)' 'wlog "readiness failed: .* TRY1$" && wlog "daemon.log 40001 lapse reason=activation-timeout" && wlog "daemon.log 40002 listen_reply gen=g1" && wlog "daemon.log 40003 hmi_unavailable" && wlog "daemon.log 40004 shim-retired" && wlog "daemon.log 40005 exit reason=shim-lost" && wlog "HROW19$" && ! wlog "HROW11$" && ! wlog "daemon.log no rows"'
rm -f "$WD/daemon.log.1"
waa_rows "0ther111-0000-4000-8000-000000000000" > "$WD/daemon.log"
hold_lock; touch_run 1 0; drop_lock
check 'daemon.log ends with an earlier start (capacity): one line says so, none of its rows (T3)' 'wlog "^wireless: daemon.log no rows of this start$" && ! wlog "TRY1" && ! wlog "OLD-START"'
mv "$WD/daemon.log.keep" "$WD/daemon.log"
echo "$BOOT 0 0 4242 77 Not/A-Word 0 7" > "$WD/state"
hold_lock; touch_run 1 0; drop_lock
check 'this start running, record words that are not words: logged as ?, Wi-Fi not ready' 'screen 2 | grep -q "its Wi-Fi is not ready" && wlog "failures=0 why=? radio=? ap=no"'
echo "$BOOT 0 0 4242 77 boot 0 0" > "$WD/state"
mkdir -p "$F/var/run/waa-ap"; echo "owner 1 1" > "$F/var/run/waa-ap/ready"
echo "190800 rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1" >> "$WD/daemon.log"
# the receiver has the phone's session and the car activated it (its state file; "running" follows it)
mkdir -p "$F/tmp/waa"; echo "gen=12345678-77-9000 seq=5 ready=0 why=busy state=active teardown=0 cleanup=confirmed pin=ok retired=0 overflow=0 wired_busy=0 serial=- ended=0 last_end=none last_detail=0 cmd_seq=3 last_cmd=arm drain=ok aap_session=1 activated=1 pairreq=0 btstart=0" > "$F/tmp/waa/state"
hold_lock; touch_run 1 0; drop_lock
check 'this start running (lock, daemon by the CMU exe spelling, record), Wi-Fi up, the phone dialed: on and running, TURN OFF' 'screen 2 | grep -q "Wireless Android Auto is on and running." && grep -q "^--3-button-dialog|BACK|REFRESH|TURN OFF|0$" "$F/dpress" && wlog "radio=0 ap=up dial=0 alive=yes .* -> this running on" && wlog "^wireless: daemon.log 24905 ap_start bds=4242 start=77$"'
# round 4 S2: the daemon stopped offering for this start (its record's stopped field, e.g. after
# three charged failures): it says so; a damaged stopped field keeps the running text
echo "$BOOT 3 1 4242 77 activation-timeout 0 0" > "$WD/state"
hold_lock; touch_run 1 0; drop_lock
check 'this start, the daemon stopped offering (record stopped=1): stopped itself this time, tries again' 'screen 2 | grep -q "^--3-button-dialog|Wireless Android Auto stopped itself this time; it tries again at the next start. BACK, SAVE LOGS keeps the details. " && grep -q "^--3-button-dialog|BACK|REFRESH|TURN OFF|0$" "$F/dpress"'
echo "$BOOT 3 x 4242 77 activation-timeout 0 0" > "$WD/state"
hold_lock; touch_run 1 0; drop_lock
check 'this start, an unreadable stopped field: the running text as before' 'screen 2 | grep -q "Wireless Android Auto is on and running."'
# TURN OFF in a start that runs wireless: asked first (it stops now), then the stick's stop helper
# (stop_waa.sh, as SAVE LOGS stops it; the real one is tested in aa-dr test_waa_install and the
# replica e2e), then a restart for wired Android Auto is offered
echo "$BOOT 0 0 4242 77 boot 0 0" > "$WD/state"
printf '#!/bin/sh\necho stop >> "%s/stop.calls"\n[ ! -f "%s/stop.fail" ] || exit 1\necho waa_stop=stopped\n' "$F" "$F" > "$U/stop_waa.sh"
echo "123.45 1.00" > "$F/proc/uptime"
hold_lock; touch_run 1 2 0 0; drop_lock
check 'TURN OFF writes the earliest stop time' '[ "$(cat "$F/tmp/waa-aac/radio-stop")" = 123450 ]'
check 'TURN OFF in a wireless start: at once (no question), off, stopped now, restart offered (LATER)' '! seen "Turn wireless Android Auto off?" && [ "$(wcalls)" = "--cancel|" ] && [ "$(cat "$F/stop.calls")" = stop ] && flat | grep -q "Wireless Android Auto is off. Restart now for wired Android Auto?" && grep -q "^--confirm|LATER|RESTART||0$" "$F/dpress" && ! restarted && [ ! -e "$G/waa-on" ]'
check 'TURN OFF in a wireless start, LATER: the off screen keeps RESTART (BACK | REFRESH | RESTART)' 'flat | grep -q "To turn it on again, restart first." && grep -q "^--3-button-dialog|BACK|REFRESH|RESTART|0$" "$F/dpress"'
: > "$G/waa-on"; rm -f "$F/waa.calls" "$F/stop.calls"
echo "124.56 1.00" > "$F/proc/uptime"
hold_lock; touch_run 1 2 0 2; drop_lock
check 'a later TURN OFF or RESTART keeps the first cutoff' '[ "$(cat "$F/tmp/waa-aac/radio-stop")" = 123450 ]'
check 'TURN OFF in a wireless start, LATER, then RESTART on the off screen: one restart' 'restarted && [ "$(grep -c "^restart: requested" "$LOG_U")" = 1 ] && grep -q "^--3-button-dialog|BACK|REFRESH|RESTART|2$" "$F/dpress"'
: > "$G/waa-on"; rm -f "$F/waa.calls" "$F/stop.calls"; : > "$F/stop.fail"
hold_lock; touch_run 1 2 1; drop_lock
check 'TURN OFF in a wireless start, the stop fails: off, stops at the restart, RESTART restarts' 'flat | grep -q "Wireless Android Auto is off. It stops at the next restart. Restart now?" && restarted && [ ! -e "$G/waa-on" ]'
rm -f "$F/stop.fail" "$F/stop.calls" "$U/stop_waa.sh"; : > "$G/waa-on"; reset
echo "$BOOT 0 0 4242 77 boot 0 0" > "$WD/state"
ln -sfn '/tmp/mnt/data_persist/mx5-aa-dr/waa/waa-daemon (deleted)' "$F/proc/4243/exe"
hold_lock; touch_run 1 0; drop_lock
check 'this start, daemon executable replaced: cannot tell' 'screen 2 | grep -q "Can.t tell if wireless Android Auto is on"'
ln -sfn /tmp/mnt/data_persist/mx5-aa-dr/waa/waa-daemon "$F/proc/4243/exe"; echo "0ther-boot 0 0 4242 77 boot 0 0" > "$WD/state"
hold_lock; touch_run 1 0; drop_lock
check 'this start, stale record: cannot tell, TURN OFF' 'screen 2 | grep -q "^--3-button-dialog|Can.t tell if wireless Android"'
# T2 (codex-a 4): the reading is unclear, but this start's committed receipt and the installed daemon
# holding its lock say wireless runs: TURN OFF asks, stops it (joined), offers the restart, never "as before"
printf '#!/bin/sh\necho stop >> "%s/stop.calls"\necho waa_stop=stopped\n' "$F" > "$U/stop_waa.sh"
hold_lock; touch_run 1 2 0 0; drop_lock
check 'unclear reading with positive evidence of this start: TURN OFF stops it at once, offers the restart (T2)' '! seen "Turn wireless Android Auto off?" && [ "$(cat "$F/stop.calls")" = stop ] && flat | grep -q "Wireless Android Auto is off. Restart now for wired Android Auto?" && ! seen "Every start is as before" && [ ! -e "$G/waa-on" ]'
rm -f "$U/stop_waa.sh" "$F/stop.calls" "$F/waa.calls"; : > "$G/waa-on"
echo "$BOOT 0 0 4242 77 boot 0 0" > "$WD/state"; ln -sfn /bin/sh "$F/proc/4243/exe"
hold_lock; touch_run 1 0; drop_lock
check 'this start, a process only named like the daemon: cannot tell' 'screen 2 | grep -q "Can.t tell"'

# 40f2. Current and older installed guards: state -> status text (round 5 S4, opus-a (a)2): every combination that reaches a
# different text, by the latch's reason, in the start that wrote it and in the starts after it,
# with wireless off and on (owner decision 2026-11-21: on until TURN OFF or REMOVE).
# Fields: name ~ setup (after wreset; waa_stick; prepared) ~ text screen 2 must carry ~ text it must not
latch() { mkdir -p "$WD"; echo "reason=$1 boot=x" > "$WD/disable-next-start"; }
gs() { printf '%s\n' "$@" > "$F/gs"; }
this_start() {   # a wireless start past its starting wait: the setting, its receipt, the guard's yes:ok
    : > "$G/waa-on"
    printf 'mx5dr-waa-v1\nboot_id=%s\nrequested=yes\ncommitted=yes\nreason=ok\ntrial=/tmp/mx5dr-trial-abc123/sm.conf\n' "$BOOT" > "$G/waa-last"
    echo "400.00 1.00" > "$F/proc/uptime"; gs THIS=yes:ok "$@"; }
phone_log() {    # this boot's daemon.log: its startup row, then the rows given
    mkdir -p "$WD"; { echo "24701 startup boot=$BOOT failures=0 stopped=0 signal_seen=0 build=x"
        for row in "$@"; do echo "24800 $row"; done; } > "$WD/daemon.log"; }
receiver_state() {   # the receiver's state line (the shim's format) with a wireless attempt in state $1,
                     # activated=$2 (default 0), no cable session; an attempt in progress is not "ready"
    mkdir -p "$F/tmp/waa"
    case "$1" in idle) rw='ready=1 why=-';; *) rw='ready=0 why=busy';; esac
    act=${2:-0}
    echo "gen=12345678-77-9000 seq=5 $rw state=$1 teardown=0 cleanup=confirmed pin=ok retired=0 overflow=0 wired_busy=0 serial=- ended=0 last_end=none last_detail=0 cmd_seq=3 last_cmd=arm drain=ok aap_session=1 activated=$act pairreq=0 btstart=0" > "$F/tmp/waa/state"; }
receiver_wired() {   # the receiver's state line of a start with a cable or dongle session
    mkdir -p "$F/tmp/waa"
    echo "gen=12345678-77-9000 seq=3 ready=0 why=wired-session state=idle teardown=0 cleanup=confirmed pin=ok retired=0 overflow=0 wired_busy=1 serial=- ended=0 last_end=none last_detail=0 cmd_seq=3 last_cmd=arm drain=ok aap_session=1 activated=0 pairreq=0 btstart=0" > "$F/tmp/waa/state"; }
daemon_up() {    # the installed daemon alive with this start's record ($1 = stopped field), lock held;
                 # its Wi-Fi up, or with $2 (the record's radio field) not up
    mkdir -p "$F/proc/4243" "$F/proc/4242" "$WD"; ln -sfn /tmp/mnt/data_persist/mx5-aa-dr/waa/waa-daemon "$F/proc/4243/exe"
    echo waa-daemon > "$F/proc/4243/comm"; echo BdsMainThread > "$F/proc/4242/comm"; ln -sfn /jci/bds/bds "$F/proc/4242/exe"
    echo "$BOOT 0 ${1:-0} 4242 77 boot 0 ${2:-0}" > "$WD/state"; hold_lock
    [ -n "${2:-}" ] || { mkdir -p "$F/var/run/waa-ap"; echo "owner 1 1" > "$F/var/run/waa-ap/ready"; }; }
NO="Wireless Android Auto can.t be turned on: "
ON="Wireless Android Auto is on, but it can.t start: "
RESET="an earlier version paused it. Use MORE, TOOLS, REINSTALL."
BT="Bluetooth problem last time. BACK, SAVE LOGS keeps the details. To try again: REMOVE, then INSTALL."
SETUP="a setup check failed last time. BACK, SAVE LOGS keeps the details. To try again: REMOVE, then INSTALL."
P_RESET="An earlier version paused wireless Android Auto after a CMU restart. Use MORE, TOOLS, REINSTALL."
P_BT="Wireless Android Auto is paused: Bluetooth problem. BACK, SAVE LOGS keeps the details. To try again: REMOVE, then INSTALL."
P_SETUP="Wireless Android Auto is paused: a setup check failed. BACK, SAVE LOGS keeps the details. To try again: REMOVE, then INSTALL."
SELF="Wireless Android Auto stopped itself this time; it tries again at the next start. BACK, SAVE LOGS keeps the details."
while IFS='~' read -r name setup want never; do
    [ -n "$name" ] || continue
    wreset; waa_stick; prepared; LOCK_HELD=; eval "$setup"; touch_run 1 0; [ -z "$LOCK_HELD" ] || drop_lock
    check "state table: $name" 'screen 2 | grep -q -- "$want" && { [ -z "$never" ] || ! screen 2 | grep -q -- "$never"; }'
done <<ROWS
off, nothing latched (also after TURN OFF)~:~Wireless Android Auto is off. Turn it on to use it from the next start on.~
off after an earlier explicit stop~gs WSTATE=daemon_stop~Wireless Android Auto is off.~
on, a start that is not wireless~: > "\$G/waa-on"~Wireless Android Auto is on. It starts with the next start.~next start is normal
on, after SAVE LOGS stopped the start before (daemon.stop left)~: > "\$G/waa-on"; gs WSTATE=daemon_stop~Wireless Android Auto is on. It starts with the next start.~
on, a reset latch of an earlier start~: > "\$G/waa-on"; gs WSTATE=waa_disabled; latch reset-in-wireless-boot~$P_RESET~can be turned on
on, a Bluetooth latch~: > "\$G/waa-on"; gs WSTATE=waa_disabled; latch bt-fail-write-failed~$P_BT~starts again
on, a setup latch~: > "\$G/waa-on"; gs WSTATE=waa_disabled; latch pin-failed~$P_SETUP~starts again
on, the daemon's bt-fail~: > "\$G/waa-on"; gs WSTATE=waa_bt_fail~$P_BT~
on, AA DR not running~: > "\$G/waa-on"; gs VERIFY=bad~${ON}AA DR is not running. Fix it with MORE, TOOLS, REINSTALL.~starts with the next
on plus the product's Bluetooth fence, a stick without the wireless parts: five lines (T6)~gs PHONE_GUARD=1; : > "\$G/waa-on"; : > "\$G/bt-fail"; base_stick~${ON}$BT~needs the wireless stick
an old-generation guard (v1.6.1), off: INSTALL first, no TURN ON (G3)~gs OLDGEN=1~Wireless Android Auto needs this version installed first. Press INSTALL on the first screen.~Turn it on
an old-generation guard with its one-start grant pending: on for one start (G3)~gs OLDGEN=1 ARM=pending~Wireless Android Auto is on for the next start only. For every start, press INSTALL first.~until
this start, exit snapshot, no stop marker: stopped itself (T1)~this_start; mkdir -p "\$WD"; printf 'waa-snapshot-v1 boot=%s\nevent=exit\n[end]\n' "\$BOOT" > "\$WD/volatile.snap"~$SELF~SAVE LOGS stopped it
this start, exit snapshot and a setup latch: the latch first (T1)~this_start WSTATE=waa_disabled; latch pin-failed; mkdir -p "\$WD"; printf 'waa-snapshot-v1 boot=%s\nevent=exit\n[end]\n' "\$BOOT" > "\$WD/volatile.snap"~$P_SETUP~SAVE LOGS stopped it
on, the start right after INSTALL: on as in any start (owner 2026-11-22)~: > "\$G/waa-on"; gs SEL=yes~Wireless Android Auto is on. It starts with the next start.~checks
off, the start right after INSTALL: the plain off text~gs SEL=yes~Wireless Android Auto is off. Turn it on to use it from the next start on.~checks
on, a run of unconfirmed starts: no pause any more~: > "\$G/waa-on"; gs THIS=no:unconfirmed_starts~It starts with the next start.~2 minutes
on, this start refused because it was turned on in it: the next start (adv14 D06)~: > "\$G/waa-on"; gs THIS=no:turned_on_this_boot~Wireless Android Auto is on. It starts with the next start.~can.t start
on, this start refused: a wireless CarPlay unit, which a restart does not change (adv14 D06)~: > "\$G/waa-on"; gs THIS=no:wcp~${ON}this CMU model is not supported (wireless CarPlay unit).~next start
on, the standing setting damaged (the guard reads waa_on=invalid): the damaged-setting screen (adv14c E3)~: > "\$G/waa-on"; gs ON=invalid ARM=invalid~${ON}its setting is damaged. Press TURN OFF, then TURN ON.~Can.t tell
on, this start refused a damaged setting that is valid now: it starts with the next start (adv14c E3)~: > "\$G/waa-on"; gs THIS=no:on_invalid~Wireless Android Auto is on. It starts with the next start.~damaged
off in the start a wireless CarPlay unit refused: the refusal stays, no TURN ON (adv14c E3)~gs THIS=no:wcp~${NO}this CMU model is not supported (wireless CarPlay unit).~Turn it on
off, a later start: the guard's last record is a wireless CarPlay unit's refusal (adv14c E3)~printf 'mx5dr-waa-v1\nboot_id=earlier-boot\nrequested=yes\ncommitted=no\nreason=wcp\ntrial=none\n' > "\$G/waa-last"~${NO}this CMU model is not supported (wireless CarPlay unit).~Turn it on
on, this start refused: a Bluetooth file check (adv14 D06)~: > "\$G/waa-on"; gs THIS=no:imu_not_off~${ON}a Bluetooth file check failed. Use MORE, TOOLS, REINSTALL.~next start
this start, the phone not on Bluetooth, the owner's car 2026-11-22 (Hands-free status 6, no dial)~this_start; daemon_up 0; phone_log "bca service=1 status=3 device=1 result=100 source=signal" "bca service=1 status=6 device=1 result=103 source=signal" "bca service=1 status=6 device=0 result=103 source=signal" "no_dial_archives after_ms=120001 bca16_tried=0 last16=6 handsfree=6/0 wired=0"~Wireless Android Auto is on, but the phone is not connected by Bluetooth. Turn Bluetooth on, or pair the phone with the car again.~waiting
this start, not on Bluetooth at the no-dial row, Hands-free connected since: the dial hint~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120001 bca16_tried=0 last16=6 handsfree=6/0 wired=0" "bca service=1 status=3 device=1 result=100 source=signal"~Wireless Android Auto is on, but the phone has not connected.~not connected by
this start, not on Bluetooth but a cable session: no advice~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120001 bca16_tried=0 last16=6 handsfree=6/0 wired=1"~Wireless Android Auto is on and waiting for the phone.~Bluetooth
this start, Hands-free down before the no-dial row: waiting until that row~this_start; daemon_up 0; phone_log "bca service=1 status=6 device=0 result=103 source=signal"~Wireless Android Auto is on and waiting for the phone.~Bluetooth
this start, not on Bluetooth, then the phone dialed: no hint~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120001 bca16_tried=0 last16=6 handsfree=6/0 wired=0" "rfcomm source=query device=1 status=100 redial_interval_ms=-1 dial=1"~Wireless Android Auto is on and waiting for the phone.~Bluetooth
on, a stick without the wireless parts: says what turns it off~: > "\$G/waa-on"; base_stick~Wireless Android Auto is on. It starts with the next start. TURN OFF needs the wireless stick.~SAVE LOGS turns it off
off, latch reset-in-wireless-boot~gs WSTATE=waa_disabled; latch reset-in-wireless-boot~$NO$RESET~
off, latch bt-fail-write-failed (L1)~gs WSTATE=waa_disabled; latch bt-fail-write-failed~$NO$BT~can be turned on
off, latch pin-failed~gs WSTATE=waa_disabled; latch pin-failed~$NO$SETUP~can be turned on
off, latch credentials-unavailable~gs WSTATE=waa_disabled; latch credentials-unavailable~$NO$SETUP~can be turned on
off, latch of an unknown reason: no promise~gs WSTATE=waa_disabled; latch other~${NO}it stopped itself last time. BACK, SAVE LOGS keeps the details.~can be turned on
off, the daemon's bt-fail~gs WSTATE=waa_bt_fail~$NO$BT~
v1.6.13 product Bluetooth fence~gs PHONE_GUARD=1; : > "\$G/bt-fail"~$NO$BT~
this start latched reset-in-wireless-boot (L2)~this_start WSTATE=waa_disabled; latch reset-in-wireless-boot~$P_RESET~last time
this start latched bt-fail-write-failed (L2)~this_start WSTATE=waa_disabled; latch bt-fail-write-failed~$P_BT~last time
this start latched pin-failed (L2)~this_start WSTATE=waa_disabled; latch pin-failed~$P_SETUP~last time
this start latched credentials-unavailable (L2)~this_start WSTATE=waa_disabled; latch credentials-unavailable~$P_SETUP~last time
this start, the daemon's bt-fail~this_start WSTATE=waa_bt_fail~$P_BT~last time
this start running, the receiver has the phone's session (state=active)~this_start; daemon_up 0; receiver_state active 1; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1"~Wireless Android Auto is on and running.~waiting
this start, a session and no dial row left in the log: running (round 12)~this_start; daemon_up 0; receiver_state active 1; phone_log~Wireless Android Auto is on and running.~waiting
this start, the receiver only accepted the phone's connection (state=starting): waiting (round 12)~this_start; daemon_up 0; receiver_state starting; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1"~Wireless Android Auto is on and waiting for the phone.~and running
this start, the receiver connected but the car has not activated the session: waiting (round 12)~this_start; daemon_up 0; receiver_state active 0; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1"~Wireless Android Auto is on and waiting for the phone.~and running
this start, an ended session's activated flag with an idle receiver: waiting (round 12)~this_start; daemon_up 0; receiver_state idle 1; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1"~Wireless Android Auto is on and waiting for the phone.~and running
this start, a dial but no session at the receiver: waiting, not running (round 11)~this_start; daemon_up 0; receiver_state idle; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1"~Wireless Android Auto is on and waiting for the phone.~and running
this start, a dial and the receiver only armed: waiting (round 11)~this_start; daemon_up 0; receiver_state armed; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1"~Wireless Android Auto is on and waiting for the phone.~and running
this start, the phone connected on Bluetooth but never dialed (T10, round 9 D)~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120000 bca16_tried=0 last16=6 handsfree=3/1 wired=0"~Wireless Android Auto is on, but the phone has not connected. On the phone: Android Auto, forget this car; Bluetooth off and on. If still nothing: pair it again.~and running
this start, no dial with a wired session: waiting for the phone (round 9 D)~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120000 bca16_tried=0 last16=6 handsfree=3/1 wired=1"~Wireless Android Auto is on and waiting for the phone.~has not connected
this start, no dial, Hands-free unknown: waiting for the phone (round 9 D)~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120000 bca16_tried=0 last16=none handsfree=unknown wired=0"~Wireless Android Auto is on and waiting for the phone.~has not connected
this start, Wi-Fi up, nothing from the phone yet: waiting for the phone (round 9 D)~this_start; daemon_up 0; phone_log~Wireless Android Auto is on and waiting for the phone.~and running
this start, a dial after the no-dial row: no hint any more (round 9 D)~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120000 bca16_tried=0 last16=6 handsfree=3/1 wired=0" "rfcomm source=query device=1 status=3 redial_interval_ms=0 dial=1"~Wireless Android Auto is on and waiting for the phone.~has not connected
this start, a session after the no-dial row: on and running (round 9 D)~this_start; daemon_up 0; receiver_state active 1; phone_log "no_dial_archives after_ms=120000 bca16_tried=0 last16=6 handsfree=3/1 wired=0" "rfcomm source=query device=1 status=3 redial_interval_ms=0 dial=1"~Wireless Android Auto is on and running.~has not connected
this start, the session ended: waiting again, never the hint (round 10)~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120000 bca16_tried=0 last16=6 handsfree=3/1 wired=0" "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1" "projection_activated connected_ms=900" "finish reason=pty-drop failures=0 stopped=0 suppressed=0 signals=2 signal_seen=1 pre=0 dial=1 credentials_written=1 connect_status_seen=1"~Wireless Android Auto is on and waiting for the phone.~and running
this start, a dial whose try failed before the offer: waiting (round 10)~this_start; daemon_up 0; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1" "lapse reason=arm-timeout attempts=1 pre=0"~Wireless Android Auto is on and waiting for the phone.~and running
this start, a second dial after an ended try, no session: waiting (round 11)~this_start; daemon_up 0; receiver_state idle; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1" "finish reason=probe failures=0 stopped=0 suppressed=0 signals=1 signal_seen=1 pre=0 dial=1" "rfcomm source=signal device=1 status=3 redial_interval_ms=4000 dial=2"~Wireless Android Auto is on and waiting for the phone.~and running
this start, tries that keep failing (the daemon writes a lapse row only every 30 s): waiting (round 11)~this_start; daemon_up 0; receiver_state idle; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1" "lapse reason=arm-timeout attempts=1 pre=0" "rfcomm source=signal device=1 status=3 redial_interval_ms=4000 dial=2"~Wireless Android Auto is on and waiting for the phone.~and running
this start, a session on a dial that had a lapse row before (a deferred try): running (round 11)~this_start; daemon_up 0; receiver_state active 1; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1" "lapse reason=arm-timeout attempts=1 pre=0" "tcp_accepted source=active starting_to_active_ms=2100" "projection_activated connected_ms=900"~Wireless Android Auto is on and running.~waiting
this start, a session on a held redial, the first try's finish row last: running (round 11)~this_start; daemon_up 0; receiver_state active 1; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1" "rfcomm source=signal device=1 status=3 redial_interval_ms=4000 dial=2" "finish reason=tcp-timeout failures=0 stopped=0 suppressed=0 signals=1 signal_seen=1 pre=0 dial=1 credentials_written=1 connect_status_seen=0"~Wireless Android Auto is on and running.~waiting
this start, a dial during a cable session: waiting, not running (round 11)~this_start; daemon_up 0; receiver_wired; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1" "admission_wait reason=wired-session"~Wireless Android Auto is on and waiting for the phone.~and running
this start, no dial, then a cable session in the daemon's rows: no advice (round 10)~this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120000 bca16_tried=0 last16=6 handsfree=3/1 wired=0" "resources transport=wired sample=start load=1.0,1.0,1.0 free_buf_cache_kib=400000 hz=100"~Wireless Android Auto is on and waiting for the phone.~has not connected
this start, no dial, the receiver says a cable session now: no advice (round 10)~this_start; daemon_up 0; receiver_wired; phone_log "no_dial_archives after_ms=120000 bca16_tried=0 last16=6 handsfree=3/1 wired=0"~Wireless Android Auto is on and waiting for the phone.~has not connected
this start running, its Wi-Fi retry spent and still offering~this_start; daemon_up 0 2~Wi-Fi is retrying now. Press REFRESH to check again.~next start\|SAVE LOGS
this start running, its Wi-Fi never tried by 400 s~this_start; daemon_up 0 0~Wireless Android Auto is on, but its Wi-Fi is not ready. Press REFRESH to check again.~and running
this start, offers stopped~this_start; daemon_up 1~$SELF~
this start, offers stopped after both Wi-Fi tries~this_start; daemon_up 1 2~$SELF~not ready
this start running, daemon latched itself~this_start WSTATE=waa_disabled; latch pin-failed; daemon_up 0~$P_SETUP~and running
this start after SAVE LOGS (exit snapshot)~this_start WSTATE=daemon_stop; mkdir -p "\$WD"; printf 'waa-snapshot-v1 boot=%s\nevent=exit\n[end]\n' "\$BOOT" > "\$WD/volatile.snap"~Wireless Android Auto is paused until the next start: SAVE LOGS stopped it.~next start is normal
this start turned off, still running until the restart (T7)~this_start; daemon_up 0; rm -f "\$G/waa-on"~Wireless Android Auto is off. It stops at the next restart. To turn it on again, restart first.~TURN OFF
this start turned off and stopped (T7)~this_start; rm -f "\$G/waa-on"; mkdir -p "\$WD"; printf 'waa-snapshot-v1 boot=%s\nevent=exit\n[end]\n' "\$BOOT" > "\$WD/volatile.snap"~Wireless Android Auto is off. Every start is as before. To turn it on again, restart first.~TURN ON
reset latch, AA DR not running (round 6 F1)~gs WSTATE=waa_disabled VERIFY=bad; latch reset-in-wireless-boot~${NO}AA DR is not running. Fix it with MORE, TOOLS, REINSTALL.~can be turned on
reset latch, car files changed~gs WSTATE=waa_disabled INPUTS=bad; latch reset-in-wireless-boot~${NO}car files changed. Use MORE, TOOLS, REINSTALL.~can be turned on
reset latch, the product's Bluetooth fence~gs WSTATE=waa_disabled; latch reset-in-wireless-boot; : > "\$G/bt-fail"~$NO$BT~can be turned on
reset latch, not enough space~gs WSTATE=waa_disabled; latch reset-in-wireless-boot; prepared no no_space~${NO}not enough space on the CMU.~can be turned on
reset latch, not prepared~gs WSTATE=waa_disabled; latch reset-in-wireless-boot; prepared no other~${NO}it is not prepared. Use MORE, TOOLS, REINSTALL.~can be turned on
setup latch, AA DR not running~gs WSTATE=waa_disabled VERIFY=bad; latch pin-failed~${NO}AA DR is not running.~setup check
the daemon's bt-fail, AA DR not running~gs WSTATE=waa_bt_fail VERIFY=bad~${NO}AA DR is not running.~Bluetooth
ROWS
# adv14 D06: RESTART only where a restart can finish the change; a refusal that stays is BACK |
# REFRESH | TURN OFF, and its RESTART never comes back by REFRESH
wreset; waa_stick; prepared; : > "$G/waa-on"; gs THIS=no:wcp; touch_run 1 1 0
check 'on, refused for a reason a restart does not change: BACK | REFRESH | TURN OFF, no RESTART' '[ "$(grep -c "^--3-button-dialog|BACK|REFRESH|TURN OFF|" "$F/dpress")" = 2 ] && ! grep -q "RESTART" "$F/dpress" && ! restarted'
wreset; waa_stick; prepared; : > "$G/waa-on"; gs THIS=no:turned_on_this_boot; touch_run 1 0
check 'on, refused only because it was turned on in this start: BACK | TURN OFF | RESTART' 'grep -q "^--3-button-dialog|BACK|TURN OFF|RESTART|0$" "$F/dpress"'
# adv14c E3: after TURN ON, and again at the RESTART press, the restart is offered and done only
# where the status screen would offer it (on, nothing that keeps the next start from being wireless)
wreset; waa_stick; prepared; echo "printf 'INPUTS=bad\\n' > '$F/gs'" > "$F/waa.hook"; touch_run 1 2 0 0 0
checkv 'TURN ON, then the car reads on but unable to start: no restart question, the status screen says why' '[ "$(wcalls)" = "arm|" ] && ! seen "Restart now to use it?" && flat | grep -q "Wireless Android Auto is on, but it can.t start: car files changed." && ! grep -q "|RESTART|" "$F/dpress" && ! restarted' 'cat "$F/dpress"; flat'
wreset; waa_stick; prepared; echo "printf 'INPUTS=bad\\n' > '$F/gs'" > "$F/dialog.hook.next"
echo "mv '$F/dialog.hook.next' '$F/dialog.hook'" > "$F/waa.hook"; touch_run 1 2 1 0 0 0
checkv 'TURN ON, RESTART pressed while the car came to read unable to start: no restart' '[ "$(wcalls)" = "arm|" ] && seen "Restart now to use it?" && ! restarted && seen "nothing was restarted"' 'cat "$F/dpress"; flat; grep "^wireless: at RESTART" "$LOG_U"'
rm -f "$F/dialog.hook.next" "$F/dialog.hook"
# a RESTART that the CMU refused (the reboot itself failed) is not a restart: the failure is said
# and the status screen comes back (the real functions; the reboot and the car reading are stubs)
D6=$F/d06; rm -rf "$D6"; mkdir -p "$D6"
d06() {   # $1 = waa_restart | waa_turn_off | waa_turn_on; prints the notes, the return code and RESTARTED
    { printf 'ROOT=%s; USB=%s; LOG=%s/log; OUT=%s/out; RESTARTED=0; RO_FAILED=0; W_LIVE=yes; W_FW=ok; W_ARM=pending; W_TEXT=same\n' "$D6" "$D6" "$D6" "$D6"
      echo 'log_line() { :; }; log_block() { :; }; note_ro() { :; }; show_progress() { :; }; ensure_registered() { :; }'
      echo 'note() { echo "note: $1"; }; waa_ask() { answer=1; }; safe_reboot() { return 1; }'
      echo 'waa_status_text() { W_TEXT=same; }; waa_withdraw() { W_RES=canceled; }; waa_call() { W_RES=armed; }'
      for f in uptime_s do_restart waa_restart_ok waa_restart waa_turn_off waa_turn_on; do tfn "$f"; done
      # waa_turn_on reads the car three times: ready before, then on (twice)
      echo 'n=0; waa_read() { n=$((n + 1)); if [ "$n" = 1 ]; then WS=ready; else WS=on; fi; WN=on; }'
      echo "$1; echo \"rc=\$? RESTARTED=\$RESTARTED\""
    } > "$D6/t.sh"
    printf '#!/bin/sh\nexit 0\n' > "$D6/stop_waa.sh"
    $SHELL_BIN "$D6/t.sh" 2>&1
}
for w in waa_restart waa_turn_off waa_turn_on; do
    checkv "a restart the CMU refused ($w): the failure is said, not reported as restarted" \
        'o=$(d06 "$w"); echo "$o" | grep -q "^note: The CMU did not restart" && echo "$o" | grep -q "^rc=0 RESTARTED=0$"' 'd06 "$w"'
done

# the first screen row by this start's state (owner 2026-11-22: on OK, on CHECK, on, paused CHECK)
wreset; waa_stick; prepared; LOCK_HELD=; this_start; daemon_up 0 1; touch_run 0 0; [ -z "$LOCK_HELD" ] || drop_lock
check 'first screen, on, Wi-Fi not ready in this start: WIRELESS AA on, paused CHECK' 'screen 1 | grep -q "WIRELESS AA  on, paused  *CHECK"'
wreset; waa_stick; prepared; LOCK_HELD=; this_start; daemon_up 0; phone_log "no_dial_archives after_ms=120001 bca16_tried=0 last16=6 handsfree=6/0 wired=0"; touch_run 0 0; [ -z "$LOCK_HELD" ] || drop_lock
check 'first screen, on, the phone not on Bluetooth: WIRELESS AA on CHECK' 'screen 1 | grep -q "WIRELESS AA  on  *CHECK"'
wreset; waa_stick; prepared; LOCK_HELD=; this_start; daemon_up 0; receiver_state active 1; phone_log "rfcomm source=signal device=1 status=3 redial_interval_ms=0 dial=1"; touch_run 0 0; [ -z "$LOCK_HELD" ] || drop_lock
check 'first screen, on and running: WIRELESS AA on OK' 'screen 1 | grep -q "WIRELESS AA  on  *OK"'
# round 10 (opus-a F3): 30 other rows do not push this start's own startup row (its failures=) off
# the stick: startup rows have their own window
wreset; waa_stick; prepared; LOCK_HELD=; this_start; daemon_up 0
{ echo "24701 startup boot=$BOOT failures=2 stopped=0 signal_seen=0 build=x"
  i=0; while [ "$i" -lt 30 ]; do echo "248$i lapse reason=arm-timeout attempts=1 pre=0"; i=$((i+1)); done; } > "$WD/daemon.log"
touch_run 1 0; [ -z "$LOCK_HELD" ] || drop_lock
check 'daemon rows: 30 other rows leave this start startup row on the stick (round 10)' 'wlog "daemon.log 24701 startup boot=$BOOT failures=2" && wlog "daemon.log 24829 lapse reason=arm-timeout" && ! wlog "daemon.log 2480 lapse"'
# each daemon row reaches the stick once: a reading logs only the rows newer than the last logged
# (the upload cmu-20261122-slhx held 262 such lines, 56 of them distinct); a row written while a
# screen is open comes with the next reading
wreset; waa_stick; prepared; LOCK_HELD=; this_start; daemon_up 0
{ echo "24701 startup boot=$BOOT failures=0 stopped=0 signal_seen=0 build=x"; echo "24702 lapse reason=arm-timeout attempts=1 pre=0"; } > "$WD/daemon.log"
echo "echo '24703 lapse reason=arm-timeout attempts=2 pre=0' >> '$WD/daemon.log'" > "$F/dialog.hook"
touch_run 1 1 1 0; [ -z "$LOCK_HELD" ] || drop_lock
checkv 'daemon rows: four readings, each row logged once, the new row once after it came' '[ "$(grep -c "^wireless: boot=" "$LOG_U")" -ge 4 ] && [ "$(grep -c "daemon.log 24701 startup" "$LOG_U")" = 1 ] && [ "$(grep -c "daemon.log 24702 lapse" "$LOG_U")" = 1 ] && [ "$(grep -c "daemon.log 24703 lapse" "$LOG_U")" = 1 ]' 'grep -e "daemon.log" -e "^wireless: boot" "$LOG_U"'

# round 5 S7 (opus-a L5): an owner pressing REFRESH through "wait 2 minutes" stays on the screen
wreset; waa_stick; prepared; this_start; echo "123.45 100.00" > "$F/proc/uptime"; touch_run 1 1 1 1 1 1 1 1 1 1 1 1 0
check 'eleven REFRESH presses: the status screen each time (12), then BACK leaves' '[ "$(grep -c "^--3-button-dialog|BACK|REFRESH|TURN OFF|" "$F/dpress")" = 12 ] && grep -q "^--3-button-dialog|BACK|REFRESH|TURN OFF|0$" "$F/dpress" && screen 2 | grep -q "on and starting"'

# 40g. cannot tell, cannot be turned on
wreset; waa_stick; prepared; hold_lock; touch_run 1 0; drop_lock
check 'held daemon lock without a wireless start: cannot tell' 'screen 2 | grep -q "Can.t tell" && wlog "lock_holder"'
wreset; waa_stick; prepared; : > "$F/gs.fail"; touch_run 1 0
check 'guard status unusable: cannot tell' 'screen 2 | grep -q "Can.t tell"'
wreset; waa_stick; prepared; echo "echo changed-\$\$ > '$F/proc/sys/kernel/random/boot_id'" > "$F/gs.hook"; touch_run 1 0
check 'boot changed while reading: cannot tell' 'flat | grep -q "Can.t tell" && wlog "boot_changed"'
wreset; waa_stick; prepared; mkdir -p "$F/tmp/mx5dr-waa-once"; touch_run 1 0
check 'launcher attempt of this boot but the guard reports none: cannot tell, never off' 'screen 2 | grep -q "Can.t tell" && wlog "attempt_mismatch" && ! seen "TURN ON"'
wreset; waa_stick; prepared; echo 'WSTATE=daemon_lock_held' > "$F/gs"; touch_run 1 0
check 'guard saw the daemon lock held, the probe finds it free: cannot tell' 'screen 2 | grep -q "Can.t tell" && wlog "lock_changed"'
for c in 'WSTATE=waa_bt_fail|Bluetooth problem last time. BACK, SAVE LOGS keeps the details. To try again: REMOVE, then INSTALL.' \
         'WSTATE=waa_disabled|an earlier version paused it. Use MORE, TOOLS, REINSTALL.'; do
    wreset; waa_stick; prepared; echo "${c%%|*}" > "$F/gs"
    [ "${c%%|*}" != WSTATE=waa_disabled ] || { mkdir -p "$WD"; echo 'reason=reset-in-wireless-boot boot=x' > "$WD/disable-next-start"; }
    touch_run 1 0
    check "cannot be turned on (${c%%|*}): what, why, what to do; no TURN ON" 'screen 2 | grep -q "^--confirm|Wireless Android Auto can.t be turned on: ${c#*|}"'
done
wreset; waa_stick; prepared; echo 'WSTATE=daemon_stop' > "$F/gs"; touch_run 1 0
check 'an earlier stop: off, TURN ON still offered' 'screen 2 | grep -q "Wireless Android Auto is off."'
wreset; waa_stick; prepared no no_space; touch_run 1 0
check 'cannot be turned on: not enough space' 'screen 2 | grep -q "turned on: not enough space on the CMU."'
wreset; waa_stick; prepared; gs PHONE_GUARD=1
echo '<service args="-interface dbus -configFilePath /data_persist/mx5-aa-dr/bt/BdsConfiguration.xml"/>' > "$G/normal.trial"
touch_run 1 0
check 'v1.6.13 with the phone service enabled: TURN ON unavailable' 'screen 2 | grep -q "turned on: the phone motion option is on."'
wreset; waa_stick; prepared; mkdir -p "$WD" "$MX/logs"
echo 'reason=reset-in-wireless-boot boot=old' > "$WD/disable-next-start"
touch "$WD/bt-fail" "$G/bt-fail" "$MX/logs/bt-fail"
touch_run 1 2 0 0
check 'current guard with old failure records: TURN ON reaches the restart dialog' \
    '[ "$(wcalls)" = "arm|" ] && seen "Restart now to use it?" && [ -e "$G/waa-on" ]'
# owner 2026-11-22: the start right after an install holds nothing back: the plain off text,
# TURN ON at once, and the restart question as in any start
wreset; waa_stick; prepared; printf 'SEL=yes\n' > "$F/gs"; touch_run 1 2 0 0
check 'start after INSTALL: off, TURN ON at once, the restart question, no install-check words' '[ "$(wcalls)" = "arm|" ] && screen 2 | grep -q "^--3-button-dialog|Wireless Android Auto is off. Turn it on to use it from the next start on." && seen "Restart now to use it?" && ! seen "checks its install" && ! seen "still checking"'
wreset; waa_stick; prepared; echo 'VERIFY=bad' > "$F/gs"; touch_run 1 0
check 'cannot be turned on: AA DR is not running, with its remedy' 'screen 2 | grep -q "turned on: AA DR is not running. Fix it with MORE, TOOLS, REINSTALL."'
# an unfinished install (pending marker or abandoned lock) ends at the cannot-install screen: TURN ON
# is never offered; with wireless on for the next start, the wireless screen (TURN OFF) comes first
wreset; waa_stick; prepared; : > "$MX/pending"; touch_run 1 0; rm -f "$MX/pending"
check 'an install did not finish, off: cannot-install screen, no TURN ON' 'screen 1 | grep -q "Cannot install" && ! grep -q "TURN ON" "$F/dpress"'
wreset; waa_stick; prepared; mkdir "$F/data_persist/.mx5dr-install-lock"; : > "$G/waa-on"; touch_run 0 0; rmdir "$F/data_persist/.mx5dr-install-lock"
check 'abandoned install lock with it on: the wireless screen first, cannot start, TURN OFF' 'screen 1 | grep -q "Wireless Android Auto is on, but it can.t start: an install did not finish." && grep -q "^--3-button-dialog|BACK|REFRESH|TURN OFF|0$" "$F/dpress" && screen 2 | grep -q "Cannot install"'
for fence in "$G/bt-fail" "$MX/logs/bt-fail"; do
    wreset; waa_stick; prepared; gs PHONE_GUARD=1; mkdir -p "$(dirname "$fence")"; : > "$fence"; touch_run 1 0; rm -f "$fence"
    check "v1.6.13 guard refuses the product Bluetooth fence (${fence#"$MX"/})" 'flat | grep -q "turned on: Bluetooth problem last time. BACK, SAVE LOGS keeps the details. To try again: REMOVE, then INSTALL." && ! seen "TURN ON"'
done

# 40h. SAVE LOGS with wireless: the warning, then the result in the same words
wreset; waa_stick; prepared; mkdir -p "$WD"
touch_run 2 0
check 'save logs: the warning, CANCEL saves nothing' 'seen "SAVE LOGS stops wireless Android" && [ -z "$(kinds)" ] && [ ! -e "$F/tmp/waa-aac/radio-stop" ]'
printf 'finish_exit=0\nexport_exit=0\nwireless_export=verified\n' > "$F/trial3.extra"
touch_run 2 1 0
check 'save logs: confirmation writes the 10 ms cutoff' '[ "$(cat "$F/tmp/waa-aac/radio-stop")" = 123450 ]'
check 'save logs, verified: Wireless logs saved, RESTART offered (LATER)' 'seen "Wireless logs saved." && [ "$(kinds)" = "3 |" ] && ! restarted'
# kJUs 2026-12-09: the owner pressed LATER on "Saved to", switched the car off and pulled the USB at
# once; the save's last log lines and the screen row were lost (written after the save's sync).
# A stub sync notes how many log lines were on the USB at that moment.
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset; mkdir -p "$F.ss"
printf '#!/bin/sh\necho "SYNC $(wc -l < "%s")" >> "%s"\n' "$LOG_U" "$DLOG" > "$F.ss/sync"; chmod +x "$F.ss/sync"
# the end of a run sums sm.conf (seconds on the car) before its last sync: a marker shows that order
printf '#!/bin/sh\necho MD5 >> "%s"\nexec "%s" "$@"\n' "$DLOG" "$(command -v md5sum)" > "$F.ss/md5sum"; chmod +x "$F.ss/md5sum"
if [ "$(PATH=$F.ss:$PATH "$SHELL_BIN" -c 'command -v sync')" != "$F.ss/sync" ]; then
    # The host BusyBox runs sync inside the shell, where no PATH stub can see it; this order is
    # checked by the sh and car runs of this file (release.sh runs all three).
    echo "note save sync order: checked in the sh and car runs; $SHELL_BIN runs sync inside the shell"
else
    PATH=$F.ss:$PATH touch_run 2 1 0
    ss_at=$(grep -n '^save: wireless=complete$' "$LOG_U" | cut -d: -f1)
    ss_before=$(grep -B1 '^--confirm|Saved to logs-' "$DLOG" | head -n 1)
    checkv 'save logs: the save result lines are on the USB before "Saved to" shows' \
        '[ -n "$ss_at" ] && [ "${ss_before#SYNC }" != "$ss_before" ] && [ "${ss_before#SYNC }" -ge "$ss_at" ]' \
        'echo "line=$ss_at before=$ss_before"; cat "$DLOG"'
    # the owner pressed LATER and switched the car off at once: the press is on the USB before the
    # run's slower end steps (the sm.conf sum) start
    ss_row=$(grep -n '^screen: Saved to logs-.*button=LATER$' "$LOG_U" | cut -d: -f1)
    ss_after=$(awk '/^--confirm\|Saved to logs-/ {f = 1; next} f && /^(SYNC|MD5)/ {print; exit}' "$DLOG")
    checkv 'save logs: the LATER press is on the USB before the run ends' \
        '[ -n "$ss_row" ] && [ "$ss_after" = "SYNC $ss_row" ] && sed -n "/^--confirm|Saved to logs-/,\$p" "$DLOG" | grep -q "^MD5"' \
        'echo "row=$ss_row after=$ss_after"; grep "^SYNC\|^MD5" "$DLOG" | tr "\n" " "'
fi
rm -rf "$F.ss"
# An older release left a reset marker. The current guard ignores it.
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset; echo 'reason=reset-in-wireless-boot boot=x' > "$WD/disable-next-start"
touch_run 2 1 0
check 'verified save with an old reset record: wireless logs saved, evidence retained' \
    'seen "Wireless logs saved." && ! restarted && [ -s "$WD/disable-next-start" ]'
rm -f "$WD/disable-next-start"
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
printf 'finish_exit=0\nfinish_exit=1\nexport_exit=0\nwireless_export=verified\n' > "$F/trial3.extra"
touch_run 2 1 1
check 'save logs, a contradictory second finish_exit: not complete, no restart' 'flat | grep -q "Wireless logs not complete: stay parked and press SAVE LOGS again." && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
printf 'finish_exit=1\nexport_exit=0\n' > "$F/trial3.extra"
touch_run 2 1 1
check 'save logs, the stop timed out: not complete, no restart' 'seen "Wireless logs not complete: stay" && ! restarted'
# an incomplete wireless save goes back to the first screen: SAVE LOGS again on the same insertion,
# from the right button and from MORE (adv6c codex-screens rank 1: never pull the USB)
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
printf 'finish_exit=1\nexport_exit=0\n' > "$F/trial3.extra"
touch_run 2 1 1 2 1 1
check 'save logs not complete (right button): back to the first screen, SAVE LOGS again, a second save runs' '[ "$(kinds)" = "3 |3 |" ] && [ "$(flat | grep -o "Wireless logs not complete" | wc -l)" = 2 ] && [ "$(grep -c "^--3-button-dialog|MORE|WIRELESS AA|SAVE LOGS|" "$F/dpress")" = 3 ] && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; reset
touch_run 0 1 1 1 0 1 1 1
check 'save logs not complete (MORE, SAVE LOGS): back to the first screen, MORE, SAVE LOGS again, a second save runs' '[ "$(kinds)" = "3 |3 |" ] && [ "$(flat | grep -o "Wireless logs not complete" | wc -l)" = 2 ] && [ "$(grep -c "^--3-button-dialog|MORE|WIRELESS AA|SAVE LOGS|" "$F/dpress")" = 3 ] && ! restarted'
rm -rf "$U"/logs-* "$U"/mx5dr-logs-*; wreset; waa_stick; prepared; rm -rf "$WD"; mkdir -p "$F/tmp/mx5dr-waa-once"; : > "$F/gs.fail"
touch_run 2 1 1
check 'save logs with only an attempt marker and an unusable guard: warning, not complete, no restart' 'seen "SAVE LOGS stops wireless Android" && seen "Wireless logs not complete" && ! restarted'

# Run the real trial and its helpers. Publish samples while the confirmation
# dialog is open, then again at the start of CMU TUNE log collection.
# state.c publishes by rename when a newer episode or video sample lands.
wreset; waa_stick; prepared
(
    PACK=$REPO/aa-dr/packaging
    saved=$F/snapshot-fixture
    mkdir -p "$saved" "$F/proc/self" "$MX/logs"
    cp "$U/trial" "$U/export_logs.sh" "$saved/"
    for f in trial common.sh startup_diagnostics.sh trial_status.sh finish_capture.sh stop_collector.sh \
             export_logs.sh prune_logs.sh waa_export.sh stop_waa.sh waa-recovery.sha256 waa_save_snapshots.sh; do
        cp "$PACK/$f" "$U/$f"
    done
    (cd "$U" && sha256sum waa_save_snapshots.sh > SHA256SUMS)
    touch "$F/.mx5dr-fixture"
    printf '/dev/sda1 %s vfat rw 0 0\n' "$U" > "$F/proc/self/mounts"
    ln -s self/mounts "$F/proc/mounts"
    printf '%s\n' '12345678-1234-1234-1234-123456789abc' > "$F/proc/sys/kernel/random/boot_id"
    cp "$F/proc/sys/kernel/random/boot_id" "$MX/logs/capture.done"
    mkdir -m 700 "$WD" "$F/tmp/waa-aac"
    printf 'wireless evidence\n' > "$WD/daemon.log"
    printf 'vidmon=1 pid=19 frames=30 bytes=3210\n' > "$saved/video"
    printf 'before confirmation\n' > "$F/tmp/waa-aac/inputs"
    printf 'before confirmation\n' > "$F/tmp/waa-aac/video"
    cat > "$saved/publish" <<EOF
set -e
for member in inputs video; do
    cp "$saved/\$member" "$F/tmp/waa-aac/\$member.new"
    mv "$F/tmp/waa-aac/\$member.new" "$F/tmp/waa-aac/\$member"
done
: > "$saved/dialog-published"
EOF
    # Execute the real trial in the stock shell for either front-end shell.
    # The native bbsh prefers its own sh and tar applets regardless of PATH.
    trial_qemu=${QEMU_ARM:-$(command -v qemu-arm-static || command -v qemu-arm)}
    [ -x "$trial_qemu" ] || { echo 'stock trial fixture requires QEMU_ARM'; exit 1; }
    mv "$U/trial" "$U/trial.real"
    cat > "$U/trial" <<EOF
#!/bin/sh
exec "$trial_qemu" -L "$ROOTFS" "$ROOTFS/bin/busybox" sh "$U/trial.real" "\$@"
EOF
    mv "$U/cmutune/menu" "$U/cmutune/menu.real"
    cat > "$U/cmutune/menu" <<EOF
#!/bin/sh
if [ "\$1" = 5 ]; then
    for marker in "$F/tmp"/mx5dr-waa-save.*/boot-id; do
        [ ! -f "\$marker" ] || : > "$saved/frozen"
    done
    for member in inputs video; do
        printf 'new sample\n' > "$F/tmp/waa-aac/\$member.new"
        mv "$F/tmp/waa-aac/\$member.new" "$F/tmp/waa-aac/\$member"
    done
fi
exec /bin/sh "$U/cmutune/menu.real" "\$@"
EOF
    export MX5DR_FIXTURE_ROOT="$F" MX5DR_FIXTURE_FINISH_WAIT=0
    fail_snapshot() { tail -n 25 "$LOG_U"; exit 1; }
    # touch_run is called with SHELL_BIN=timed-shell, and a preceding assignment
    # to a function is exported to its children: keep the real shell under test.
    real_shell=$SHELL_BIN
    cat > "$saved/timed-shell" <<EOF
#!/bin/sh
timeout -k 5 120 $real_shell "\$@"
rc=\$?
echo "\$rc" > "$saved/touch-exit"
exit "\$rc"
EOF
    chmod +x "$saved/timed-shell"
    : > "$saved/archives"
    save_snapshot() {
        printf 'input1 19 0\n%s 32 64 30 30 66 66\n' "$1" > "$saved/inputs"
        rm -f "$saved/dialog-published" "$saved/frozen" "$saved/touch-exit"
        cp "$saved/publish" "$F/dialog.hook"
        printf '%s\n' 'SAVE LOGS' > "$F/dialog.hook.button"
        SHELL_BIN=$saved/timed-shell touch_run 2 1 0
        [ "$(cat "$saved/touch-exit")" = 0 ] || {
            echo "touch SAVE ($1) exit=$(cat "$saved/touch-exit"); expected saved screen and verified archive"
            fail_snapshot
        }
        [ -f "$saved/dialog-published" ] || { echo 'confirmation hook did not publish'; fail_snapshot; }
        seen 'Wireless logs saved.' && ! restarted || {
            echo "save_snapshot $1: no saved screen or a restart was requested"
            grep -a 'logs saved\|logs not complete' "$DLOG" | tail -n 4
            fail_snapshot
        }
        # The saved screen alone does not prove that the restart offer was
        # shown: pressing the left button of a CLOSE / OK dialog would also
        # leave the run going. The dialog record names both buttons.
        grep -Fqx -- '--confirm|LATER|RESTART||0' "$F/dpress" || {
            echo "save_snapshot $1: LATER / RESTART was not offered"
            cat "$F/dpress"
            fail_snapshot
        }
        archive=
        for arc in "$U"/logs-*/aa-dr/mx5dr-logs-*.tar; do
            [ -f "$arc" ] || continue
            grep -Fqx -- "$arc" "$saved/archives" && continue
            [ -z "$archive" ] || { echo "save_snapshot $1: more than one new archive"; fail_snapshot; }
            archive=$arc
        done
        [ -n "$archive" ] || { echo "save_snapshot $1: no new archive"; fail_snapshot; }
        (cd "${archive%/*}" && sha256sum -c "${archive##*/}.sha256") || {
            echo "save_snapshot $1: archive checksum failed"; fail_snapshot; }
        entry=$(tar -tf "$archive" | grep '/wireless/daemon.log$') &&
            tar -xOf "$archive" "$entry" | cmp -s - "$WD/daemon.log" || {
            echo "save_snapshot $1: daemon.log is not the original"; fail_snapshot; }
        echo "save_snapshot $1: saved screen, verified archive, original daemon.log"
        printf '%s\n' "$archive" >> "$saved/archives"
    }
    for episode in 10001 90001; do
        save_snapshot "$episode"
        for member in inputs video; do
            grep -q '^new sample$' "$F/tmp/waa-aac/$member" || fail_snapshot
            entry=$(tar -tf "$archive" | grep "/wireless/$member\$") &&
                tar -xOf "$archive" "$entry" | cmp -s - "$saved/$member" || {
                    echo "wireless/$member differs from its confirmation sample, episode $episode"
                    fail_snapshot
                }
        done
    done
    # Stock carsh reproduced a read error changing the X case bit in this
    # assignment. Keep the original digest, as on the damaged stick.
    sed 's/^        prefix=/        prefiX=/' "$U/waa_save_snapshots.sh" > "$saved/damaged"
    mv "$saved/damaged" "$U/waa_save_snapshots.sh"
    # A harmless write at source time. The digest no longer matches, so this
    # line must never run. Moving the checksum below the source line runs it,
    # while boot-id (which the freeze check used to look for) is still later.
    printf ': > "%s"\n' "$saved/loaded-damaged-helper" >> "$U/waa_save_snapshots.sh"
    if (cd "$U" && sha256sum -c SHA256SUMS); then fail_snapshot; fi
    save_snapshot 17001
    [ ! -e "$saved/loaded-damaged-helper" ] || {
        echo 'changed helper was loaded before the checksum'; fail_snapshot
    }
    [ ! -e "$saved/frozen" ] || { echo 'damaged helper was sourced during freeze'; fail_snapshot; }
    if tar -tf "$archive" | grep -Eq '/wireless/(inputs|video)$'; then
        echo 'damaged helper: the archive still carried a monitor member'; fail_snapshot
    fi
) > "$F/snapshot-result" 2>&1
snapshot_rc=$?
checkv 'save logs: two real saves verify their own samples; a damaged helper still verifies daemon.log and offers restart' \
    '[ "$snapshot_rc" = 0 ]' 'grep -a -E "save_snapshot|damaged|touch SAVE|no saved screen|confirmation hook|no new archive|checksum failed|daemon.log is" "$F/snapshot-result"; tail -n 8 "$F/snapshot-result"'
for f in trial export_logs.sh; do cp "$F/snapshot-fixture/$f" "$U/$f"; done
mv "$U/cmutune/menu.real" "$U/cmutune/menu"
rm -f "$U/trial.real" "$U/common.sh" "$U/startup_diagnostics.sh" "$U/trial_status.sh" "$U/finish_capture.sh" \
      "$U/stop_collector.sh" "$U/prune_logs.sh" "$U/waa_export.sh" "$U/stop_waa.sh" "$U/waa-recovery.sha256" \
      "$U/waa_save_snapshots.sh" "$U/SHA256SUMS" "$U/trial-result.txt" "$F/proc/mounts" "$F/proc/self/mounts" \
      "$F/.mx5dr-fixture" "$MX/logs/capture.done"
rmdir "$F/proc/self"
rmdir "$MX/logs/capture.stop" "$MX/logs/collector.stop" 2>/dev/null

# 40i. INSTALL / REINSTALL / FIX wait (hold note) only while the reading is unsure; with wireless
# simply on they go ahead (owner 2026-11-21: the update stops wireless for the rest of the start);
# REMOVE stays parked
wreset; waa_stick; prepared; : > "$G/waa-on"
touch_run 0 2 1 1 0 0
check 'on, then MORE, TOOLS, REINSTALL: no hold, the reinstall runs' '! seen "Turn it off first" && kinds | grep -q "^1 "'
rm -f "$U"/logs-* "$U"/mx5dr-logs-*; reset; repin
wreset; waa_stick; prepared
printf '[ "${1:-arm}" = --cancel ] && exit 3; : > "%s/waa-on"; exit 0\n' "$G" > "$F/waa.hook"
touch_run 1 2 0 0 2 1 1 0
check 'unsure, then BACK, MORE, TOOLS, REINSTALL: the hold note, nothing installed' 'flat | grep -q "Can.t tell if wireless Android Auto is on. Turn it off first: WIRELESS AA, then TURN OFF." && ! kinds | grep -q "^1 " && ! restarted'
rm -f "$F/waa.hook"
wreset; waa_stick; prepared; : > "$G/waa-on"; echo 'WSTATE=daemon_lock_held' > "$F/gs"
touch_run 0 2 1 1 0 0
check 'an unclear reading (no answer of this session pending): REINSTALL holds, read at the press (T2)' 'flat | grep -q "Turn it off first: WIRELESS AA, then TURN OFF." && ! kinds | grep -q "^1 " && ! restarted'
wreset; waa_stick; prepared; : > "$G/waa-on"; : > "$F/gs.fail"
touch_run 0 2 1 1 0 0
check 'a guard that cannot answer and nothing wireless running: no hold, REINSTALL repairs (T2)' '! seen "Turn it off first" && kinds | grep -q "^1 "'
rm -f "$U"/logs-* "$U"/mx5dr-logs-*; reset; repin
# (the direct FIX entry with an unclear reading: tests/touch_wireless_units.sh section 8)
wreset; base_stick; prepared; : > "$G/waa-on"
touch_run 0 2 1 1 0 0
check 'base stick, on: no hold either, nothing names SAVE LOGS as the way off' '! seen "Turn it off first" && kinds | grep -q "^1 "'
rm -f "$U"/logs-* "$U"/mx5dr-logs-*; reset; repin
wreset; waa_stick; prepared; : > "$G/waa-on"; : > "$F/trial.rmfail"
touch_run 0 2 2 1 0 0
check 'remove refused with it on: says so, restarts like without wireless (T8)' 'seen "AA DR could not be removed" && ! seen "Stay parked" && restarted'
rm -f "$F/trial.rmfail"; wreset; base_stick; install_mx5dr "$(cat "$U/bundle-version")"; touch_run 1; reset; repin
wreset; waa_stick; prepared; : > "$G/waa-on"
touch_run 0 2 2 1 0 0
check 'remove with it on: removed, then a separate restart question (LATER)' 'seen "CMU TUNE and AA DR were removed" && ! restarted'
rm -f "$U/cmutune-remove-pending.txt"; wreset; base_stick; install_mx5dr "$(cat "$U/bundle-version")"; touch_run 1; reset; repin
wreset; waa_stick; prepared; : > "$G/waa-on"; install_mx5dr 9.9.9; echo runtime > "$F/reb.mode"
touch_run 0 0 2 2 1 0 0
check 'remove, AA DR stays (newer, not following) with it on: no stay-parked line, restarts (T8)' '! seen "Stay parked" && seen "AA DR stays" && restarted'
rm -f "$U/cmutune-remove-pending.txt"; wreset; base_stick; install_mx5dr "$(cat "$U/bundle-version")"; touch_run 1; reset; repin

# 40j. off-boot remainder: only the wireless sibling left keeps the mark until trial 6 reports finished
wreset; mv "$MX" "$F/mx.held"; mkdir -p "$WD"; echo earlier-boot > "$U/cmutune-remove-pending.txt"; : > "$F/export.ok"
touch_run 0 0 0
check 'only the wireless sibling left: stopped export (not menu 3), trial 6, mark stays without a finished report' 'kinds | grep -q "^export|6 6 |$" && [ -f "$U/cmutune-remove-pending.txt" ]'
reset; : > "$F/purge.ok"; touch_run 0 0 0; rm -f "$F/purge.ok"
check 'only the wireless sibling left: finished report of this boot, sibling gone, mark dropped' 'kinds | grep -q "6 6" && [ ! -e "$WD" ] && [ ! -f "$U/cmutune-remove-pending.txt" ]'
# trial 6 deletes both but its final report is lost: no "files kept", the mark stays; the next
# insertion has trial 6 confirm that nothing is left, then the mark goes
reset; rm -f "$U/purge-result.txt"; mkdir -p "$WD"; echo earlier-boot > "$U/cmutune-remove-pending.txt"; : > "$F/purge.noreport"
touch_run 0 0 0; rm -f "$F/purge.noreport"
check 'final purge report lost: deleted-but-unconfirmed, not "files kept", mark kept' 'seen "deleted; the final report" && ! seen "files NOT deleted" && [ -f "$U/cmutune-remove-pending.txt" ] && [ ! -e "$WD" ]'
reset; touch_run 0 0 0
check 'next insertion: trial 6 confirms nothing is left, mark dropped' 'kinds | grep -q "6 6" && [ ! -f "$U/cmutune-remove-pending.txt" ]'
rm -f "$F/export.ok" "$U/export_logs.sh"; rm -rf "$MX" "$U/purge-result.txt" "$U"/logs-* "$U"/mx5dr-logs-*; mv "$F/mx.held" "$MX"; reset; repin
wcheck_width() {   # every wireless screen: at most five lines of at most 36 characters
    awk 'function done() { if (w && (n > 5 || long)) { print "  " n " lines" (long ? ", too wide: " long : "") ": " first; bad = 1 } }
         /^--[a-z0-9-]*\|/ { done(); first = $0; sub(/^[^|]*\|/, ""); n = 0; long = ""; w = 0 }
         { c = split($0, part, /\\n/); for (i = 1; i <= c; i++) { n++; if (length(part[i]) > 36) long = part[i] }
           if ($0 ~ /ireless|SAVE LOGS also/) w = 1 }
         END { done(); exit !bad }' "$F/alldialogs"; }
wcheck_width
check 'wireless screens: every line at most 36 characters' '! wcheck_width >/dev/null'
# the owner's words: one vocabulary (on / off), none of the old ones, never "pull / insert the USB"
wwords() {
    tail -n +"$W40" "$F/alldialogs" | awk 'function done() { if (w && t ~ /(^|[^a-z])(test|trial|request|withdraw|allow|continue|main menu|try once|not now|restart options)([^a-z]|$)/) { print "  banned word: " first; bad = 1 }
              if (t ~ /insert|pull |usb again/) { print "  USB instruction: " first; bad = 1 } }
         /^--[a-z0-9-]*\|/ { done(); first = $0; t = ""; w = 0 }
         { l = tolower($0); t = t " " l; if (l ~ /wireless|turn it off first|save logs also/) w = 1 }
         END { done(); exit !bad }'; }
wwords
check 'wireless screens: no banned word, no screen asks to pull or insert the USB' '! wwords >/dev/null'
check 'every run of this section: LEFT always safe, wireless buttons always in the same places' '[ ! -s "$F/hitbad" ]'
[ ! -s "$F/hitbad" ] || cat "$F/hitbad"
wreset; base_stick
rm "$F/data_persist" "$F/mnt"; mv "$F/tmp/mnt/data_persist" "$F/data_persist"

check 'no internal terms on any screen' '! grep -qiE "phase|measur|probation|rebaseline|boot log|uptime|trial|LD_PRELOAD" "$F/alldialogs"'
# The CMU shows five lines of a dialog body and does not scroll (v1.1.0 on the car): every screen
# that appeared in this whole run fits. Offenders are printed.
# (a dialog's text is one record: two-character \n with BusyBox echo, real lines with dash)
too_long() { awk 'function done() { if (n > 5) { print "  " n " lines: " substr(first, 1, 150); bad = 1 } }
                  /^--[a-z0-9-]*\|/ { done(); first = $0; n = 0 }
                  { n += split($0, part, /\\n/) } END { done(); exit !bad }' "$F/alldialogs"; }
too_long
check 'every screen fits the five visible lines' '! too_long >/dev/null'

# 14. CMUTUNE-RESTORE at the USB root: back to the original files with no dialog at all
RT=$U/CMUTUNE-RESTORE
orig_all() { sm_is "$ORIG_SM" && ! prof_on && cmp -s "$F/jci/gui/framework/js/Websockets.js" "$ORIG_WS" && cmp -s "$F/jci/gui/apps/system/js/systemApp.js" "$ROOTFS/jci/gui/apps/system/js/systemApp.js" && xm_stock && nr_stock; }
printf '4\n2\n0\n' | sh "$U/cmutune/menu" >/dev/null 2>&1; reset; repin
: > "$RT"; touch_run
check 'restore, not installed: no dialog, nothing changed, no restart' '[ ! -s "$DLOG" ] && orig_all && ! restarted && grep -q "^restore: nothing changed" "$LOG_U"'
check 'restore: trigger renamed first' '[ ! -e "$RT" ] && [ -f "$RT.done" ]'
touch_run 0 0
check 'restore: .done only -> the normal first screen' 'grep -qE "CMU TUNE +[a-z0-9]" "$DLOG"'
: > "$U/CMUTUNE-HIDE-CAMERA-WARNING"
touch_run 1; reset
check 'camwarn: fresh touch install with marker' '[ "$(m5 "$F$CAM")" = c475542039598b5c0b9c598414577fe4 ]'
check 'restore: installed for the next checks' 'sm_is "$P1_SM" && prof_on && xm_hidden && nr_on'
: > "$RT"; touch_run
check 'camwarn: unattended restore wins over marker' 'cmp -s "$F$CAM" "$ROOTFS$CAM"'
rm -f "$U/CMUTUNE-HIDE-CAMERA-WARNING"
check 'restore, installed: originals back, no dialog, restarted' 'orig_all && [ ! -s "$DLOG" ] && restarted && grep -q "^restore: CMUTUNE-RESTORE found" "$LOG_U" && pin_ok'
: > "$RT"; touch_run
check 'restore again: nothing changed, no restart (idempotent)' 'orig_all && [ ! -s "$DLOG" ] && ! restarted && grep -q "^restore: nothing changed" "$LOG_U"'
touch_run 1; reset; mv "$DLG" "$F/jci-dialog.away"
: > "$RT"; touch_run
mv "$F/jci-dialog.away" "$DLG"
check 'restore without jci-dialog: originals back, restarted' 'orig_all && restarted'
# opt-in item btfast (CMUTUNE-BTFAST at the USB root), with a stand-in tool whose service is $F/setting
mkdir -p "$F/jci/bca" "$F/jci/lib"; cp "$ROOTFS/jci/bca/svcjcibca.so" "$F/jci/bca/"; cp "$ROOTFS/jci/lib/libjcisettings.so" "$F/jci/lib/"
cp -p "$U/cmutune/btfast-set" "$F/bt.tool"; cp -p "$U/cmutune/btfast-set.md5" "$F/bt.md5"
cat "$REPO/tests/btfast/standin.sh" > "$U/cmutune/btfast-set" || exit 1
m5 "$U/cmutune/btfast-set" > "$U/cmutune/btfast-set.md5"
# as car/btfast-set.c answers: 2 for another command, 3 for a value of another tool, which it tells and keeps
bt_sim() { echo "$1" > "$F/setting"; shift; bs_o=$(sh "$U/cmutune/btfast-set" "$@"); bs_rc=$?; echo "$bs_o $bs_rc $(cat "$F/setting")"; }
BT_SIM=$(for c in '5000 get' '5000 on' '2000 get' '2000 off' '5000 state' 5000 '5000 get on' '3000 get' '3000 on' '3000 off'; do bt_sim $c; done | tr '\n' ',')
checkv 'btfast stand-in: only get, on and off; a foreign value is told and kept' \
    '[ "$BT_SIM" = "btfast=stock 0 5000,btfast=ours 0 2000,btfast=ours 0 2000,btfast=stock 0 5000, 2 5000, 2 5000, 2 5000,btfast=other:3000 3 3000,btfast=other:3000 3 3000,btfast=other:3000 3 3000," ]' 'echo "$BT_SIM"'
echo 5000 > "$F/setting"; : > "$U/CMUTUNE-BTFAST"; touch_run 1; reset
check 'btfast: INSTALL with the file on the stick turns it on' 'sm_is "$P1_SM" && [ "$(cat "$F/setting")" = 2000 ]'
# A failed (re)install puts the two opt-in items back as they were at the press, whatever the
# stick's marker files ask for now; what could not be put back is on the screen as a change.
optins() {   # camwarn btfast (on | off): the marker files
    rm -f "$U/CMUTUNE-HIDE-CAMERA-WARNING" "$U/CMUTUNE-BTFAST"
    [ "$1" = off ] || : > "$U/CMUTUNE-HIDE-CAMERA-WARNING"
    [ "$2" = off ] || : > "$U/CMUTUNE-BTFAST"
}
opts_are() {   # camwarn btfast: what the car has
    case "$(m5 "$F$CAM")" in "$(m5 "$ROOTFS$CAM")") oa_c=off;; "$(want "$CAM")") oa_c=on;; *) oa_c=other;; esac
    case "$(cat "$F/setting")" in 5000) oa_b=off;; 2000) oa_b=on;; *) oa_b=other;; esac
    [ "$oa_c $oa_b" = "$1 $2" ]
}
opt_start() { optins "$1" "$2"; sh "$U/cmutune/menu" 1 3 >/dev/null 2>&1; reset; repin; opts_are "$1" "$2" || bad "setup: opt-ins $1 $2"; }
opt_reinstall_fails() { : > "$F/trial.fail"; touch_run 0 2 1 1 0; }
stopped_at() { grep -q "Stopped: $1. Not restarted." "$DLOG" && ! restarted && ct_on; }
opt_seen='opts_are x x; echo "camwarn=$oa_c btfast=$oa_b"; tails "$DLOG"; grep "changed from the start" "$LOG_U"'
dt_on
for c in 'off off on on' 'on on off off' 'on off off on'; do
    was=${c% * *}; opt_start $was; optins ${c#* * }; opt_reinstall_fails   # before, then the markers
    checkv "opt-ins: AA DR fails in REINSTALL, camwarn and btfast $was, markers ${c#* * }: as before, nothing changed" \
        'stopped_at "AA DR" && opts_are $was && pin_ok && grep -q "Nothing was changed" "$DLOG"' "$opt_seen"
done
opt_start on on; echo 3000 > "$F/setting"; optins off off; opt_reinstall_fails
checkv 'opt-ins: a Bluetooth value another tool set stays through a failed REINSTALL' \
    'stopped_at "AA DR" && opts_are on other && [ "$(cat "$F/setting")" = 3000 ] && grep -q "Nothing was changed" "$DLOG"' "$opt_seen"
echo 2000 > "$F/setting"
opt_start on on; optins off off; : > "$F/setting.failon"; opt_reinstall_fails; rm -f "$F/setting.failon"
checkv 'opt-ins: btfast that cannot be put back is told as a change' \
    'stopped_at "AA DR" && opts_are on off && grep -q "Changed: CMU TUNE" "$DLOG" && ! grep -q "Nothing was changed" "$DLOG"' "$opt_seen"
opt_start off off; optins on on; dt_off; : > "$F/tt.fail"; touch_run 0 2 1 1 0
checkv 'opt-ins: DRIVE TOUCH fails, the finished steps stay: the opt-ins now on are told' \
    'stopped_at "DRIVE TOUCH" && opts_are on on && grep -q "Changed: CMU TUNE" "$DLOG"' "$opt_seen"
reset; dt_on
# With the tool gone from the car the Bluetooth value reads mixed: the verified tool of the stick reads
# it before anything changes. 2000 is the owner's choice and comes back; 5000 with a record is an off
# whose flush nobody confirmed: the install confirms it (record gone), and that is told as a change.
bt_rec() { ls "$CTB/applied" | grep -q incomingConnTimeout; }
bt_lost() { opt_start off on; rm -f "$CTB/btfast-set" "$CTB/btfast-set.md5" "$F/setting.calls"; optins off "$1"; }
bt_seen="$opt_seen"'; ls "$CTB" "$CTB/applied" | grep -e btfast -e incoming; cat "$F/setting.calls"; true'
bt_lost off; opt_reinstall_fails
checkv 'btfast tool lost, value 2000: the same after a failed REINSTALL, nothing changed' \
    'stopped_at "AA DR" && opts_are off on && bt_rec && grep -q "Nothing was changed" "$DLOG"' "$bt_seen"
bt_lost off; echo 5000 > "$F/setting"; opt_reinstall_fails
checkv 'btfast tool lost, value 5000 never confirmed: off confirmed, its record cleared, told as a change' \
    'stopped_at "AA DR" && opts_are off off && ! bt_rec && grep -q "Changed: CMU TUNE" "$DLOG" && ! grep -q "Nothing was changed" "$DLOG"' "$bt_seen"
# the tool is not even copied where this change is not allowed or not planned
bt_untouched() { opts_are off on && bt_rec && [ ! -e "$CTB/btfast-set" ] && [ ! -e "$F/setting.calls" ]; }
bt_lost off; sed -i 's/74.00.324/74.00.331/' "$F/jci/version.ini"; touch_run 0 2 1 1 0; cp "$CAR_SM/../version.ini" "$F/jci/version.ini"
checkv 'btfast tool lost, REINSTALL on another firmware: nothing copied or run' 'bt_untouched && ct_on && ! restarted' "$bt_seen"
bt_lost off; echo x >> "$F/jci/lib/libjcisettings.so"; touch_run 0 2 1 1 0; cp "$ROOTFS/jci/lib/libjcisettings.so" "$F/jci/lib/"
checkv 'btfast tool lost, another settings library: stopped before any change, nothing copied or run' \
    'bt_untouched && ct_on && ! restarted && [ -z "$(calls)" ] && grep -q "Bluetooth setting could not" "$DLOG"' "$bt_seen"
bt_lost off; dt_off; touch_run 1
checkv 'btfast tool lost, INSTALL for DRIVE TOUCH only: nothing copied or run' 'bt_untouched && dt_is_on' "$bt_seen"
reset
# A settings service that does not answer: the value to go back to is unknown, so nothing starts
for m in on off; do
    opt_start off on; optins off $m; mv "$F/setting" "$F/setting.away"; opt_reinstall_fails; mv "$F/setting.away" "$F/setting"
    checkv "opt-ins: Bluetooth value unknown at the press, marker $m: stopped before any change" \
        'opts_are off on && bt_rec && ct_on && ! restarted && [ -z "$(calls)" ] && ! grep -q "Installing 1 of" "$DLOG" && grep -q "Bluetooth setting could not" "$DLOG"' "$bt_seen"
done
# it answers again after the plan read it as unknown
opt_start off on; mv "$F/setting" "$F/setting.away"
echo "grep -q 'Checking the car before' '$DLOG' && [ -f '$F/setting.away' ] && mv '$F/setting.away' '$F/setting'" > "$F/reb.hook"
opt_reinstall_fails; rm -f "$F/reb.hook"
checkv 'opt-ins: the settings service recovers during the press: 2000 kept after a failed REINSTALL' \
    '[ ! -e "$F/setting.away" ] && stopped_at "AA DR" && opts_are off on && grep -q "Nothing was changed" "$DLOG"' "$bt_seen"
# The service stops answering when AA DR is looked at, after a CMU TUNE step that wrote nothing: a value
# that cannot be read is no write, and CMU TUNE stays on (marker off: the opt-out was refused before)
for m in on off; do
    opt_start off on; optins off $m; [ "$m" = on ] || : > "$F/setting.failoff"
    echo "grep -q '^== menu 3 exit=0' '$LOG_U' && ! grep -q '^install: stopped' '$LOG_U' && [ -f '$F/setting' ] && mv '$F/setting' '$F/setting.away'" > "$F/reb.hook"
    opt_reinstall_fails; rm -f "$F/reb.hook" "$F/setting.failoff"
    checkv "opt-ins: Bluetooth unreadable when AA DR fails, nothing written, marker $m: CMU TUNE stays on" \
        '[ -f "$F/setting.away" ] && stopped_at "AA DR" && pin_ok && bt_rec && [ "$(cat "$PRB")" = 0 ] && ! grep -q "use FIX\|did not" "$DLOG"' 'cat "$PRB"; tails "$DLOG" "$LOG_U"'
    mv "$F/setting.away" "$F/setting"
done
# an opt-out cut before its flush did write: the value reads 5000 now and goes back to 2000
opt_start off on; optins off off; : > "$F/setting.cut"; opt_reinstall_fails; rm -f "$F/setting.cut"
checkv 'opt-ins: AA DR fails after an opt-out cut before its flush: 2000 again, nothing changed' \
    'grep -q "^WARN: btfast not all original (mixed)" "$LOG_U" && stopped_at "AA DR" && opts_are off on && bt_rec && grep -q "Nothing was changed" "$DLOG"' "$bt_seen"
# The reverse transition: the first compensation fails too, but the service recovers before rollback.
opt_start off off; optins off on; : > "$F/setting.cuton"; : > "$F/setting.failoff"
echo "grep -q '^== menu 3 exit=0' '$LOG_U' && ! grep -q '^install: stopped' '$LOG_U' && rm -f '$F/setting.failoff'" > "$F/reb.hook"
opt_reinstall_fails; rm -f "$F/reb.hook" "$F/setting.cuton"
checkv 'opt-ins: interrupted opt-in and failed compensation: AA DR failure restores 5000' \
    '[ ! -e "$F/setting.failoff" ] && grep -q "stock value is not confirmed" "$LOG_U" && stopped_at "AA DR" && opts_are off off && ! bt_rec && pin_ok' "$bt_seen"
rm -f "$F/setting.failoff"
# A successful write must be undone even when the next read fails once.
opt_start off off; optins off on; rm -f "$F/setting.calls"
echo "grep -q '^== menu 3 exit=0' '$LOG_U' && ! grep -q '^install: stopped' '$LOG_U' && touch '$F/refuse_next_read'" > "$F/reb.hook"
opt_reinstall_fails; rm -f "$F/reb.hook" "$F/refuse_next_read"
checkv 'opt-ins: one missed read after confirmed enable still restores stock' \
    'grep -qx "missed off" "$F/setting.calls" && [ "$(grep -cx off "$F/setting.calls")" = 2 ] && grep -q "retrying off once" "$LOG_U" && stopped_at "AA DR" && opts_are off off && ! bt_rec && pin_ok' "$bt_seen"
# Losing the USB manifest during AA DR must never send a setting through the file editor.
opt_start off on; optins off off
cat > "$F/btmount" <<'EOF'
#!/bin/sh
echo "$2" >> "$CMUTUNE_ROOT/btmount.log"
echo "/dev/ffx01p1 / relfs ${2#remount,} 0 0" > "$CMUTUNE_ROOT/proc/mounts"
EOF
chmod +x "$F/btmount"; mkdir -p "$F/proc"
cat > "$F/reb.hook" <<EOF
if grep -q '^== menu 3 exit=0' '$LOG_U' && [ -f '$U/cmutune/manifest.txt' ]; then
    mv '$U/cmutune/manifest.txt' '$F/manifest.away'
    echo '/dev/ffx01p1 / relfs ro 0 0' > '$F/proc/mounts'
    : > '$F/btmount.log'
fi
EOF
CMUTUNE_MOUNT="$F/btmount" opt_reinstall_fails; rm -f "$F/reb.hook"
checkv 'opt-ins: USB manifest lost after opt-out, rollback never remounts root' \
    '[ -f "$F/manifest.away" ] && [ ! -s "$F/btmount.log" ] && grep -q " relfs ro " "$F/proc/mounts" && ! restarted' 'cat "$F/btmount.log" "$F/proc/mounts"'
mv "$F/manifest.away" "$U/cmutune/manifest.txt"; rm -f "$F/proc/mounts" "$F/btmount" "$F/btmount.log"
# A persistent refusal must not bring down an otherwise unchanged installation.
for applied in interrupted confirmed; do
    opt_start off off; optins off on; : > "$F/setting.failoff"
    [ "$applied" = confirmed ] || : > "$F/setting.cuton"
    rm -f "$F/setting.calls"; opt_reinstall_fails
    rm -f "$F/setting.failoff" "$F/setting.cuton"
    checkv "opt-ins: $applied Bluetooth enable, restore refused: keep CMU TUNE and report the change" \
        'stopped_at "AA DR" && opts_are off on && bt_rec && pin_ok && prof_on && [ "$(cat "$PRB")" = 0 ] && grep -q "Changed: CMU TUNE" "$DLOG" && ! grep -q "use FIX" "$DLOG" && grep -qx off "$F/setting.calls"' "$bt_seen"
done
opt_start off off; CMUTUNE_OPT_BACK='camwarn=off btfast=mixed ' sh "$U/cmutune/menu" 3 >/dev/null 2>&1
check 'opt-ins: a state still unknown is never put back as on' 'opts_are off off'
# An opt-out that did not work is no finished install: told, not restarted, and REINSTALL tries it again
opt_start off on; optins off off; dt_off; : > "$F/setting.failoff"; touch_run 0 2 1 1 0; rm -f "$F/setting.failoff"
checkv 'opt-ins: Bluetooth opt-out refused by the settings service: told, nothing torn down, TouchTune not started' \
    'stopped_at "CMU TUNE" && ! tt_ran && pin_ok && grep -q "Why: Bluetooth option not turned off" "$DLOG" && grep -q "Try TOOLS, REINSTALL again" "$DLOG" && ! grep -q "Done\. Restarting" "$DLOG"' "$opt_seen"
reset; dt_on; touch_run 0 2 1 1
checkv 'opt-ins: REINSTALL again turns Bluetooth off, restarted' 'opts_are off off && restarted' "$opt_seen"
opt_start on off; optins off off; cam_b=$BK/jci__nativegui__svcjcinativegui.so.orig; mv "$cam_b" "$F/cam.orig"; echo damaged > "$cam_b"
touch_run 0 2 1 1 0; mv "$F/cam.orig" "$cam_b"
checkv 'opt-ins: camera opt-out with a damaged backup: told, not restarted' \
    'stopped_at "CMU TUNE" && opts_are on off && grep -q "Why: camera warning still hidden" "$DLOG" && ! grep -q "Done\. Restarting" "$DLOG"' "$opt_seen"
reset; touch_run 0 2 1 1
checkv 'opt-ins: REINSTALL again shows the camera warning, restarted' 'opts_are off off && restarted' "$opt_seen"
reset
# AA TOUCH needs a temporary removal. Block just the first sm.conf backup on reapply.
optins on off; ct_stock_on; CT_STOCK=$(m5 "$F/jci/sm/sm.conf")
mv "$U/cmutune/menu" "$U/cmutune/menu.real"
cat > "$U/cmutune/menu" <<EOF
if [ "\$1" = 3 ] && mkdir "$F/first-reapply" 2>/dev/null; then
    tmp="$BK/jci__sm__sm.conf.orig.tmp"
    mkdir -p "\$tmp"
    sh "$U/cmutune/menu.real" "\$@"; rc=\$?
    rm -rf "\$tmp"; exit \$rc
fi
exec sh "$U/cmutune/menu.real" "\$@"
EOF
touch_run 1 0; mv "$U/cmutune/menu.real" "$U/cmutune/menu"
checkv 'opt-ins: first backup fails after AA TOUCH: temporary removal undone' \
    'grep -q "backup failed: /jci/sm/sm.conf" "$LOG_U" && ! restarted && [ ! -f "$OA/libpatch-blmjciaapa.so" ] && sm_is "$CT_STOCK" && prof_on && opts_are on off && pin_ok' "$opt_seen"
reset
# Exercise both a transient refusal and one lasting through rollback.
for refusal in transient persistent; do
optins off on; ct_stock_on; CT_STOCK=$(m5 "$F/jci/sm/sm.conf"); optins off off; : > "$F/setting.failoff"
echo 9.9.9 > "$U/bundle-version"; : > "$F/trial.fail"
[ "$refusal" = persistent ] || echo "[ ! -f '$OA/libpatch-blmjciaapa.so' ] || rm -f '$F/setting.failoff'" > "$F/reb.hook"
touch_run 1 0; rm -f "$F/reb.hook"
checkv "opt-ins: AA DR fails after $refusal opt-out failure: AA TOUCH out, CMU TUNE, Bluetooth and AA DR as before" \
    '{ [ "$refusal" = persistent ] || [ ! -e "$F/setting.failoff" ]; } && grep -q "^WARN: btfast not all original" "$LOG_U" && grep -q "Stopped: AA DR. Not restarted." "$DLOG" && ! restarted && [ ! -f "$OA/libpatch-blmjciaapa.so" ] && sm_is "$CT_STOCK" && prof_on && pin_ok && opts_are off on && [ "$(cat "$CTB/probation")" = 0 ] && grep -q "Nothing was changed" "$DLOG"' "$bt_seen"
rm -f "$F/setting.failoff"; echo "$(car_v)" > "$U/bundle-version"; reset
done
optins on on; ct_stock_on; CT_STOCK=$(m5 "$F/jci/sm/sm.conf"); optins off off; echo '1 precheck_failed:locked' > "$F/reb.mode"
touch_run 1 0
checkv 'opt-ins: AA DR fails after AA TOUCH turned CMU TUNE off and on: as before, nothing changed' \
    'grep -q "Stopped: AA DR. Not restarted." "$DLOG" && ! restarted && sm_is "$CT_STOCK" && prof_on && [ ! -f "$OA/libpatch-blmjciaapa.so" ] && opts_are on on && grep -q "Nothing was changed" "$DLOG"' "$opt_seen"
reset; optins off on; ct_off_car; touch_run 1; reset
check 'opt-ins: installed with btfast for the next checks' 'sm_is "$P1_SM" && opts_are off on'
mv "$F/setting" "$F/setting.away"; : > "$RT"; touch_run
check 'restore, settings service silent: not done, no restart' 'sm_is "$ORIG_SM" && ! restarted && grep -q "^restore: result=1" "$LOG_U"'
# one status page before, one after the original files, one for the comparison: each asks the silent service once
checkv 'restore, settings service silent: every optional item read from one status page' '[ "$(status_runs)" -le 3 ]' 'echo "status pages: $(status_runs)"'
mv "$F/setting.away" "$F/setting"; : > "$RT"; touch_run
check 'restore again: btfast back to 5000 counts as a change, restarted' 'orig_all && [ "$(cat "$F/setting")" = 5000 ] && restarted'
rm -f "$U/CMUTUNE-BTFAST"; mv "$F/bt.tool" "$U/cmutune/btfast-set"; mv "$F/bt.md5" "$U/cmutune/btfast-set.md5"
# v1.6.18's REMOVE does not know the two boot videos: it leaves them and deletes its folder.
# CMUTUNE-RESTORE from this USB still puts them back, as its only change.
OLD=$U/old; cp -r "$U/cmutune" "$OLD"
for n in menu lib.sh; do git -C "$REPO" show "v1.6.18:car/$n" > "$OLD/$n" || bad "setup: v1.6.18 car/$n"; done
for n in manifest.txt stock-md5.txt; do grep -v -e '[.]ivf' -e '^btfast' -e 'svcjcinativegui.so' "$U/cmutune/$n" > "$OLD/$n"; done
vids_stock() { for n in TranLogo newLoopLogo; do cmp -s "$F/jci/resources/$n.ivf" "$ROOTFS/jci/resources/$n.ivf" || return 1; done; }
touch_run 1; reset; o=$(sh "$OLD/menu" 4 2 8 2>&1)
checkv 'v1.6.18 REMOVE after this install: its folder gone, both boot videos still ours' 'orig_all && [ ! -e "$F/data_persist/cmu-tune" ] && [ "$(m5 "$F/jci/resources/TranLogo.ivf")" = "$(want /jci/resources/TranLogo.ivf)" ] && [ "$(m5 "$F/jci/resources/newLoopLogo.ivf")" = "$(want /jci/resources/newLoopLogo.ivf)" ]' 'echo "$o" | tail -n 5'
repin; : > "$RT"; touch_run
checkv 'restore after v1.6.18 REMOVE: both boot videos original, no dialog, restarted' 'vids_stock && orig_all && [ ! -s "$DLOG" ] && restarted && [ ! -e "$F/data_persist/cmu-tune-video" ]' 'tails "$LOG_U"'
reset; repin; : > "$U/CMUTUNE-HIDE-CAMERA-WARNING"; touch_run 1; reset
rm -f "$U/CMUTUNE-HIDE-CAMERA-WARNING"; o=$(sh "$OLD/menu" 4 2 8 2>&1); repin
checkv 'old REMOVE leaves only optional edits, including the hidden camera warning' 'orig_all && [ ! -e "$F/data_persist/cmu-tune" ] && ! vids_stock && [ "$(m5 "$F$CAM")" = c475542039598b5c0b9c598414577fe4 ]' 'echo "$o" | tail -5'
touch_run 0
checkv 'old REMOVE: LATER leaves the remaining edits alone' 'grep -q "FIX puts" "$DLOG" && ! restarted && ! vids_stock && [ "$(m5 "$F$CAM")" = c475542039598b5c0b9c598414577fe4 ]' 'tails "$DLOG"'
touch_run 1
checkv 'old REMOVE: FIX restores videos and camera warning without reinstalling' 'grep -q "Fixed. Restarting" "$DLOG" && restarted && orig_all && vids_stock && cmp -s "$F$CAM" "$ROOTFS$CAM" && pin_ok' 'tails "$DLOG" "$LOG_U"'
rm -rf "$OLD"
rm -f "$RT" "$RT.done"; reset; repin

# 15. USB entry: the .up name expression starts touch.sh only when exactly one CMUTUNE.ID exists
NAME=$(python3 -c "import sys; sys.path.insert(0,'$REPO/tools'); import make_entry; print(make_entry.ENTRY_NAME)")
cat > "$U/cmutune/touch.sh.real" < "$U/cmutune/touch.sh"
echo "echo entry-ran >> '$F/entry.calls'" > "$U/cmutune/touch.sh"
HOME=/root CT_ROOT=$F $SHELL_BIN -c ": $NAME" 2>/dev/null
check 'entry: one stick starts touch.sh' '[ "$(cat "$F/entry.calls" 2>/dev/null)" = entry-ran ]'
rm -f "$F/entry.calls"; mkdir -p "$F/tmp/mnt/sdb1"; cp "$U/CMUTUNE.ID" "$F/tmp/mnt/sdb1/"
HOME=/root CT_ROOT=$F $SHELL_BIN -c ": $NAME" 2>/dev/null
check 'entry: two sticks start nothing' '[ ! -f "$F/entry.calls" ]'
rm -f "$F/tmp/mnt/sdb1/CMUTUNE.ID" "$U/CMUTUNE.ID"
HOME=/root CT_ROOT=$F $SHELL_BIN -c ": $NAME" 2>/dev/null
check 'entry: no ID starts nothing' '[ ! -f "$F/entry.calls" ]'

# (a read from a file, its input redirected on the same command, is not the terminal: uptime, a
# parent's name, the last daemon row)
check 'touch.sh never reads the terminal' '! grep -v "^ *#" "$PKG/touch.sh" | grep -E "(^|[^_])read " | grep -vE "read -r [A-Za-z_ ]+< \"" | grep -q . && ! grep -q /dev/tty "$PKG/touch.sh"'

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
