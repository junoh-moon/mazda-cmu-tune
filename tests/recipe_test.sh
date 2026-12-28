#!/bin/sh
# Car-side editors (car/smedit.awk, car/textedit.awk) against the host oracle (tools/sm_optimize.py
# and patches/*.py, whose output tools/build_package.py puts in out/cmutune-oracle): every recipe
# must give byte-identical files, with each awk given. Plus fail-closed cases.
# Usage: sh tests/recipe_test.sh <car sm dir> <stock rootfs>   (after tools/build_package.py)
#   AWKS="awk|busybox awk|/path/carbb awk"  awk commands to try ('|' separated; default: awk)
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
CAR_SM=$1; ROOTFS=$2
PAY=$REPO/out/cmutune-oracle
AWKS=${AWKS:-awk}
pass=0; failn=0
ok() { pass=$((pass+1)); echo "ok   $*"; }
bad() { failn=$((failn+1)); echo "FAIL $*"; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
python3 -I "$REPO/tools/make_recipes.py" "$T/rec" >/dev/null || { echo 'FAIL recipes'; exit 1; }

sm() {   # awk-cmd recipe in out
    $1 -v RECIPE="$2" -f "$REPO/car/smedit.awk" "$3" "$3" > "$4" 2> "$T/err" &&
        $1 -v MODE=check -v RECIPE="$2" -f "$REPO/car/smedit.awk" "$4" 2>> "$T/err"
}
te() { $1 -v RECIPE="$2" -f "$REPO/car/textedit.awk" "$3" > "$4" 2> "$T/err"; }
same() { if cmp -s "$1" "$2"; then ok "$3"; else bad "$3 ($(head -c 200 "$T/err"))"; fi; }
refused() { if [ "$1" != 0 ] && grep -q "$2" "$T/err"; then ok "$3"; else bad "$3 (rc=$1: $(head -c 200 "$T/err"))"; fi; }

OLDIFS=$IFS; IFS='|'; set -- $AWKS; IFS=$OLDIFS
for A in "$@"; do
    tag=$(echo "$A" | sed 's#^.*/##')
    for f in sm.conf sm_WCP.conf; do
        if sm "$A" "$T/rec/phase1.sm" "$CAR_SM/$f" "$T/out"; then same "$T/out" "$PAY/$f" "[$tag] $f identical to the oracle, check passed"
        else bad "[$tag] $f edit or check failed: $(head -c 200 "$T/err")"; fi
    done
    te "$A" "$T/rec/websockets.txt" "$ROOTFS/jci/gui/framework/js/Websockets.js" "$T/out" || bad "[$tag] websockets rc"; same "$T/out" "$PAY/Websockets.js" "[$tag] Websockets.js identical"
    te "$A" "$T/rec/systemapp.txt" "$ROOTFS/jci/gui/apps/system/js/systemApp.js" "$T/out" || bad "[$tag] systemapp rc"; same "$T/out" "$PAY/systemApp.js" "[$tag] systemApp.js identical"
    sed '/^systemApp.prototype._buildApplicationsDataList =/,/^};/s/if (this\._masterApplicationDataList/if ( this._masterApplicationDataList/' "$ROOTFS/jci/gui/apps/system/js/systemApp.js" > "$T/apps.js"
    te "$A" "$T/rec/systemapp.txt" "$T/apps.js" "$T/out"; refused $? 'found 0 times' "[$tag] changed Applications visibility check refused"
    te "$A" "$T/rec/list2wrap.txt" "$ROOTFS/jci/gui/common/controls/List2/js/List2Ctrl.js" "$T/out" || bad "[$tag] list2wrap rc"; same "$T/out" "$PAY/List2Ctrl.js" "[$tag] List2Ctrl.js identical"
    te "$A" "$T/rec/mainmenuwrap.txt" "$ROOTFS/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js" "$T/out" || bad "[$tag] mainmenuwrap rc"; same "$T/out" "$PAY/MainMenuCtrl.js" "[$tag] MainMenuCtrl.js identical"
    te "$A" "$T/rec/opera.txt" "$ROOTFS/jci/opera/opera_home/opera.ini" "$T/out" || bad "[$tag] opera rc"; same "$T/out" "$PAY/opera.ini" "[$tag] opera.ini identical"
    te "$A" "$T/rec/stage1.txt" "$ROOTFS/jci/scripts/stage_1.sh" "$T/out" || bad "[$tag] stage1 rc"; same "$T/out" "$PAY/stage_1.sh" "[$tag] stage_1.sh identical"
    te "$A" "$T/rec/rules.txt" "$ROOTFS/etc/syslog-ng/rules/rules.xml" "$T/out" || bad "[$tag] rules rc"; same "$T/out" "$PAY/rules.xml" "[$tag] rules.xml identical"
    sed 's#^        </rules>#        </rules><!-- -->#' "$ROOTFS/etc/syslog-ng/rules/rules.xml" > "$T/r.xml"
    te "$A" "$T/rec/rules.txt" "$T/r.xml" "$T/out"; refused $? 'found 0 times' "[$tag] rules.xml of another shape refused"
    te "$A" "$T/rec/guilog.txt" "$ROOTFS/jci/gui/framework/js/Log.js" "$T/out" || bad "[$tag] guilog rc"; same "$T/out" "$PAY/Log.js" "[$tag] Log.js identical"
    te "$A" "$T/rec/logdefaults.txt" "$ROOTFS/jci/gui/common/js/logDefaults.js" "$T/out" || bad "[$tag] logdefaults rc"; same "$T/out" "$PAY/logDefaults.js" "[$tag] logDefaults.js identical"
    for spec in uiprobe-fw:framework/js/GuiFramework.js uiprobe-trans:common/transitions/js/Transitions.js aafade:common/transitions/js/TransitionsGen.js; do
        r=$T/rec/${spec%%:*}.txt
        path=${spec#*:}; name=${path##*/}
        te "$A" "$r" "$ROOTFS/jci/gui/$path" "$T/out" || bad "[$tag] $name edit failed"
        same "$T/out" "$PAY/$name" "[$tag] $name identical"
        printf 'synthetic file without recipe anchors\n' > "$T/foreign"
        te "$A" "$r" "$T/foreign" "$T/out"; refused $? 'found 0 times' "[$tag] unsupported $name refused"
    done
    te "$A" "$T/rec/startwifi.txt" "$ROOTFS/jci/scripts/start_wifi.sh" "$T/out" || bad "[$tag] startwifi rc"; same "$T/out" "$PAY/start_wifi.sh" "[$tag] start_wifi.sh identical"
    te "$A" "$T/rec/checkconfig.txt" "$ROOTFS/jci/scripts/check-config.sh" "$T/out" || bad "[$tag] checkconfig rc"; same "$T/out" "$PAY/check-config.sh" "[$tag] check-config.sh identical"
    te "$A" "$T/rec/startwifi.txt" "$PAY/start_wifi.sh" "$T/out"; refused $? 'found 0 times' "[$tag] start_wifi.sh already edited refused"
    awk '{print} /^insmod .*\/wl12xx\.ko$/ {print}' "$ROOTFS/jci/scripts/start_wifi.sh" > "$T/w2.sh"
    te "$A" "$T/rec/startwifi.txt" "$T/w2.sh" "$T/out"; refused $? 'found 2 times' "[$tag] start_wifi.sh with two wl12xx insertions refused"

    # another baseline: the stock rootfs sm.conf (no touch mod) against sm_optimize.py on it
    python3 -I "$REPO/tools/sm_optimize.py" "$ROOTFS/jci/sm/sm.conf" "$REPO/profiles/phase1.json" "$T/oracle" >/dev/null 2>&1
    if sm "$A" "$T/rec/phase1.sm" "$ROOTFS/jci/sm/sm.conf" "$T/out"; then same "$T/out" "$T/oracle" "[$tag] stock rootfs sm.conf identical to its oracle, check passed"
    else bad "[$tag] stock rootfs sm.conf edit or check failed: $(head -c 200 "$T/err")"; fi

    # fail closed
    printf 'disable no_such_service\n' > "$T/bad.sm"
    sm "$A" "$T/bad.sm" "$CAR_SM/sm.conf" "$T/out"; refused $? 'not found in config' "[$tag] unknown service refused"
    sed 's/name="jcitv"/name="jcitv" x="1"><service name="y"/' "$CAR_SM/sm.conf" > "$T/two.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/two.conf" "$T/out"; refused $? 'two service tags' "[$tag] two tags on a line refused"
    awk '{print} /name="jcitv"/ && !d {print; d=1}' "$CAR_SM/sm.conf" > "$T/dup.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/dup.conf" "$T/out"; refused $? 'duplicate service' "[$tag] duplicate service refused"
    sed 's/autorun="no"/autorun="yes"/' "$PAY/sm.conf" > /dev/null
    awk '/name="jcitv"/ {sub(/autorun="no"/, "autorun=\"yes\"")} {print}' "$PAY/sm.conf" > "$T/half.conf"
    $A -v MODE=check -v RECIPE="$T/rec/phase1.sm" -f "$REPO/car/smedit.awk" "$T/half.conf" 2> "$T/err"; refused $? 'jcitv is not autorun=no' "[$tag] check catches a service left on"
    sed 's#</service>#    <dependency type="service" value="jciCD"/>\n        </service>#' "$PAY/sm.conf" > "$T/dep.conf"
    $A -v MODE=check -v RECIPE="$T/rec/phase1.sm" -f "$REPO/car/smedit.awk" "$T/dep.conf" 2> "$T/err"; refused $? 'dependency on disabled jciCD' "[$tag] check catches a dependency left"
    sed 's/Figure=8000/Figure=9000/' "$ROOTFS/jci/opera/opera_home/opera.ini" > "$T/o.ini"
    te "$A" "$T/rec/opera.txt" "$T/o.ini" "$T/out"; refused $? 'found 0 times' "[$tag] changed opera.ini refused"
    cat "$ROOTFS/jci/gui/framework/js/Websockets.js" "$ROOTFS/jci/gui/framework/js/Websockets.js" > "$T/w2.js"
    te "$A" "$T/rec/websockets.txt" "$T/w2.js" "$T/out"; refused $? 'found 2 times' "[$tag] doubled anchor refused"
    printf '#!/bin/sh\nexit 0\n\n' > "$T/s.sh"
    te "$A" "$T/rec/stage1.txt" "$T/s.sh" "$T/out"; refused $? 'not the expected shape' "[$tag] stage_1.sh of another shape refused"
    sed 's/name="stage_ir"\(.*\)autorun="yes"/name="stage_ir"\1autorun="no"/' "$CAR_SM/sm.conf" > "$T/irno.conf"
    grep -q 'name="stage_ir".*autorun="no"' "$T/irno.conf" || awk '/name="stage_ir"/ {sub(/name="stage_ir"/, "name=\"stage_ir\" autorun=\"no\"")} {print}' "$CAR_SM/sm.conf" > "$T/irno.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/irno.conf" "$T/out"; refused $? 'redirect target does not start' "[$tag] redirect to a service that does not start refused"
    awk '/name="stage_wifi"/ && !d {print "        </service> <service type=\"process\" name=\"zz_extra\">"; d=1} {print}' "$CAR_SM/sm.conf" > "$T/close.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/close.conf" "$T/out"; refused $? 'start and end tags on one line' "[$tag] start and end tags on one line refused"
    awk '/name="stage_ir"/ {sub(/ autorun="[^"]*"/, "")} /<services / {sub(/autorun="yes"/, "autorun=\"no\"")} {print}' "$CAR_SM/sm.conf" > "$T/inh.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/inh.conf" "$T/out"; refused $? 'redirect target does not start' "[$tag] redirect to a service off by the inherited default refused"
    sed 's/name="jcitv" path="\/jci\/tv\/blmjcitv.so" autorun=/name="jcitv" path="\/jci\/tv\/blmjcitv.so" autorun =/' "$CAR_SM/sm.conf" > "$T/sp.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/sp.conf" "$T/out"; refused $? 'unsupported attribute syntax' "[$tag] spaced attribute refused"
    sed "s/name=\"jcitv\"/name='jcitv'/" "$CAR_SM/sm.conf" > "$T/sq.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/sq.conf" "$T/out"; refused $? 'unsupported attribute syntax' "[$tag] single-quoted attribute refused"
    awk '/<dependency type="service" value="jciCD"\/>/ && !d {print "            <!-- note"; sub(/<dependency/, "--> <dependency"); d=1} {print}' "$CAR_SM/sm.conf" > "$T/cb.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/cb.conf" "$T/out"; refused $? 'comment boundary on an edited line' "[$tag] edited line closing a comment refused"
    awk '/<services / && !d {sub(/ autorun=/, "\n    autorun="); d=1} {print}' "$CAR_SM/sm.conf" > "$T/ms.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/ms.conf" "$T/out"; refused $? 'services tag not on one line' "[$tag] services tag over two lines refused"
    awk '/<dependency type="service" value="jciCD"\/>/ && !d {sub(/\/>/, "/><dependency type=\"service\" value=\"jciRM\"/>"); d=1} {print}' "$CAR_SM/sm.conf" > "$T/two.dep"
    sm "$A" "$T/rec/phase1.sm" "$T/two.dep" "$T/out"; refused $? 'more than one dependency' "[$tag] two dependencies on a line refused"
    awk '/value="jciCD"\/>/ && !d {sub(/value="jciCD"\/>/, ""); print; print "                value=\"jciCD\"/>"; d=1; next} {print}' "$CAR_SM/sm.conf" > "$T/split.conf"
    sm "$A" "$T/rec/phase1.sm" "$T/split.conf" "$T/out"; refused $? 'not on one line' "[$tag] dependency split over lines refused"
    printf 'disable jcitv\ndisable blm_ira_aha\nredirect blm_ira_aha no_such_target\n' > "$T/red.sm"
    sm "$A" "$T/red.sm" "$CAR_SM/sm.conf" "$T/out"; refused $? 'redirect target not defined' "[$tag] redirect to an undefined service refused"
    sed 's/value="stage_ir"/value="no_such_target"/' "$PAY/sm.conf" > "$T/undef.conf"
    $A -v MODE=check -v RECIPE="$T/rec/phase1.sm" -f "$REPO/car/smedit.awk" "$T/undef.conf" 2> "$T/err"; refused $? 'dependency on undefined' "[$tag] check catches an undefined dependency"
    sed 's/^\[Cache\]$/; [Cache]/' "$ROOTFS/jci/opera/opera_home/opera.ini" > "$T/c.ini"
    te "$A" "$T/rec/opera.txt" "$T/c.ini" "$T/out"; refused $? 'region start found 0 times' "[$tag] commented [Cache] header refused"
done

# byte edits of stock libraries (recipe kind bin) through the installer's own car/lib.sh: bin_edit gives
# the oracle's result; bin_adopt (an edited file without its record) rebuilds the stock file from it by
# reversing every row; a wrong input is refused with its reason and writes nothing
for b in noradio.bin:jci/mmui/uia/libjciuiasystem.so:libjciuiasystem.so cpidle.bin:jci/carplay/blmjcicarplay.so:blmjcicarplay.so \
         camwarn.bin:jci/nativegui/svcjcinativegui.so:svcjcinativegui.so \
         usbquiet.bin:jci/usbmgr/svcjciusbmgr.so:svcjciusbmgr.so; do
    r=${b%%:*}; t=${b#*:}; o=${t#*:}; t=${t%:*}
    rm -rf "$T/bin"; mkdir -p "$T/bin"
    # a tracked recipe carries no stock byte it does not change (bin_adopt reverses only changed bytes).
    # noradio and cpidle (published 1.2.4) keep whole instruction words: 3 and 5 unchanged bytes
    same_b=$(awk '/^[0-9]/ {for (i = 1; i < length($2); i += 2) if (substr($2, i, 2) == substr($3, i, 2)) n++} END {print n + 0}' "$T/rec/$r")
    case "$r" in noradio.bin) want_b=3;; cpidle.bin) want_b=5;; *) want_b=0;; esac
    if [ "$same_b" = "$want_b" ]; then ok "[bin] $r: carries $want_b old bytes it does not change"; else bad "[bin] $r: carries $same_b old bytes it does not change (want $want_b)"; fi
    be() { sh -c '. "$1" && bin_edit "$2" "$3" "$4"' sh "$REPO/car/lib.sh" "$@" > "$T/err" 2>&1; }
    if be "$T/rec/$r" "$ROOTFS/$t" "$T/bin/out"; then same "$T/bin/out" "$PAY/$o" "[bin] $r: bin_edit gives the oracle's $o"
    else bad "[bin] $r: bin_edit failed ($(head -c 200 "$T/err"))"; fi
    # bin_adopt on a fixture root that holds the edited file and no record
    mkdir -p "$T/bin/root/$(dirname "$t")" "$T/bin/root/tmp" "$T/bin/root/data_persist/cmu-tune"; cp "$T/bin/out" "$T/bin/root/$t"
    CMUTUNE_ROOT=$T/bin/root sh -c '. "$1" && bin_adopt "$2" "$3"' sh "$REPO/car/lib.sh" "/$t" "$T/rec/$r" > "$T/err" 2>&1
    bk=$T/bin/root/data_persist/cmu-tune/backup/$(echo "$t" | sed 's#/#__#g').orig
    if [ -f "$bk" ]; then same "$bk" "$ROOTFS/$t" "[bin] $r: reversed by bin_adopt, the stock file again"; else bad "[bin] $r: bin_adopt kept no original ($(head -c 200 "$T/err"))"; fi
    # wrong inputs: another file, an old byte that differs (with the stock md5 pinned), a result that differs
    cp "$ROOTFS/$t" "$T/bin/other"; echo x >> "$T/bin/other"
    be "$T/rec/$r" "$T/bin/other" "$T/bin/o1"; refused $? 'not the pinned stock file' "[bin] $r: another library refused"
    awk '!d && /^[0-9]/ {$2 = substr($2, 1, length($2) - 2) (substr($2, length($2) - 1) == "00" ? "01" : "00"); d = 1} {print}' "$T/rec/$r" > "$T/bin/r2"
    be "$T/bin/r2" "$ROOTFS/$t" "$T/bin/o2"; refused $? 'bytes at .* are' "[bin] $r: a place without its old bytes refused"
    awk '!d && /^[0-9]/ {$3 = substr($3, 1, length($3) - 2) (substr($3, length($3) - 1) == "00" ? "01" : "00"); d = 1} {print}' "$T/rec/$r" > "$T/bin/r3"
    be "$T/bin/r3" "$ROOTFS/$t" "$T/bin/o3"; refused $? 'result differs from the pinned md5' "[bin] $r: a result other than the pinned one refused"
    if [ -e "$T/bin/o1" ] || [ -e "$T/bin/o2" ] || [ -e "$T/bin/o3" ]; then bad "[bin] $r: a refused edit left a file"; else ok "[bin] $r: refused edits write nothing"; fi
done
# trim/copy edits of stock files (item uiprobe Zoom): the car functions give the oracle's result,
# wrong sizes or wrong source/input files are refused and leave nothing.
rm -rf "$T/vid"; mkdir -p "$T/vid"
if sh -c '. "$1" && trim_edit "$2" "$3" "$4"' sh "$REPO/car/lib.sh" "$T/rec/tranlogo.trim" \
        "$ROOTFS/jci/resources/TranLogo.ivf" "$T/vid/TranLogo.ivf" > "$T/err" 2>&1; then
    same "$T/vid/TranLogo.ivf" "$PAY/TranLogo.ivf" "[trim] TranLogo.ivf gives the oracle's 1 s intro"
    [ "$(($(wc -c < "$T/vid/TranLogo.ivf")))" = 193480 ] && ok "[trim] TranLogo.ivf is 193480 bytes" || bad "[trim] TranLogo.ivf size"
else bad "[trim] TranLogo.ivf failed ($(head -c 200 "$T/err"))"; fi
sh -c '. "$1" && trim_edit "$2" "$3" "$4"' sh "$REPO/car/lib.sh" "$T/rec/tranlogo.trim" \
    "$ROOTFS/jci/resources/LoopLogo.ivf" "$T/vid/bad1" > "$T/err" 2>&1; refused $? 'not the pinned stock file' "[trim] another stock file refused"
awk '$1 == "size" {$2 = $2 + 1} {print}' "$T/rec/tranlogo.trim" > "$T/vid/bad.trim"
sh -c '. "$1" && trim_edit "$2" "$3" "$4"' sh "$REPO/car/lib.sh" "$T/vid/bad.trim" \
    "$ROOTFS/jci/resources/TranLogo.ivf" "$T/vid/bad2" > "$T/err" 2>&1; refused $? 'result differs from the pinned md5' "[trim] wrong size refused"
[ ! -e "$T/vid/bad1" ] && [ ! -e "$T/vid/bad2" ] && ok "[trim] refused edits write nothing" || bad "[trim] refused edit wrote a file"
if sh -c '. "$1" && copy_edit "$2" "$3" "$4" "$5"' sh "$REPO/car/lib.sh" "$T/rec/looplogo.copy" \
        "$ROOTFS/jci/resources/newLoopLogo.ivf" "$T/vid/newLoopLogo.ivf" "$ROOTFS" > "$T/err" 2>&1; then
    same "$T/vid/newLoopLogo.ivf" "$PAY/newLoopLogo.ivf" "[copy] newLoopLogo.ivf gives the oracle's plain logo"
else bad "[copy] newLoopLogo.ivf failed ($(head -c 200 "$T/err"))"; fi
sh -c '. "$1" && copy_edit "$2" "$3" "$4" "$5"' sh "$REPO/car/lib.sh" "$T/rec/looplogo.copy" \
    "$ROOTFS/jci/resources/LoopLogo.ivf" "$T/vid/bad3" "$ROOTFS" > "$T/err" 2>&1; refused $? 'not the pinned stock file' "[copy] another target file refused"
mkdir -p "$T/vid/root/jci/resources"; cp "$ROOTFS/jci/resources/TranLogo.ivf" "$T/vid/root/jci/resources/LoopLogo.ivf"
sh -c '. "$1" && copy_edit "$2" "$3" "$4" "$5"' sh "$REPO/car/lib.sh" "$T/rec/looplogo.copy" \
    "$ROOTFS/jci/resources/newLoopLogo.ivf" "$T/vid/bad4" "$T/vid/root" > "$T/err" 2>&1; refused $? 'source differs from the pinned md5' "[copy] wrong LoopLogo source refused"
[ ! -e "$T/vid/bad3" ] && [ ! -e "$T/vid/bad4" ] && ok "[copy] refused edits write nothing" || bad "[copy] refused edit wrote a file"

# probation needle (car/profiler.sh ui_complete) pins BaseApp.js:<line> of the stock file. Read it from the script.
needle=$(grep -a 'needle="GUI_FRAMEWORK' "$REPO/car/profiler.sh" | head -n 1)
nfile=$(printf '%s\n' "$needle" | sed -n 's/.*(\([A-Za-z_]*\.js\):\([0-9][0-9]*\) ).*/\1/p')
nline=$(printf '%s\n' "$needle" | sed -n 's/.*(\([A-Za-z_]*\.js\):\([0-9][0-9]*\) ).*/\2/p')
if [ -z "$nfile" ] || [ -z "$nline" ]; then bad "[needle] no file:line found in the car/profiler.sh needle"
elif [ -z "${MX5DR_STOCK_ROOT:-}" ]; then echo "skip [needle] MX5DR_STOCK_ROOT not set"
else
    sf=$MX5DR_STOCK_ROOT/jci/gui/framework/js/$nfile
    got=$(sed -n "${nline}p" "$sf" 2>/dev/null)
    case "$got" in
        *log.info*'Sending InitializeGuiComplete event to MMUI_System'*) ok "[needle] stock $nfile:$nline is the log.info InitializeGuiComplete call" ;;
        *) bad "[needle] stock $nfile:$nline is not the log.info 'Sending InitializeGuiComplete event to MMUI_System' call (the probation needle in car/profiler.sh names it): $(printf '%s' "$got" | head -c 120)" ;;
    esac
fi
# no item may edit the file the needle pins (its log.info call would move)
hit=$(python3 -I -c '
import ast, sys
src = open(sys.argv[1], encoding="utf-8").read()
tree = ast.parse(src)
for n in tree.body:
    if isinstance(n, ast.Assign) and any(getattr(t, "id", "") == "TARGETS" for t in n.targets):
        for row in ast.literal_eval(n.value):
            if row[1].endswith("/jci/gui/framework/js/" + sys.argv[2]): print(row[0], row[1])
' "$REPO/tools/build_package.py" "${nfile:-BaseApp.js}")
if [ -z "$hit" ]; then ok "[needle] no item recipe targets ${nfile:-BaseApp.js}"
else bad "[needle] item recipe targets ${nfile:-BaseApp.js} ($hit): the probation needle in car/profiler.sh pins a line of that file, so if an item must edit it the needle has to follow"; fi
echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
