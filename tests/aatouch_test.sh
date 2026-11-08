#!/bin/sh
# Host fixture test for car/aatouch.sh (AA touch from the oem-aa-mod package).
# The expected sm files are the car's own export: stock firmware plus the three LD_PRELOAD lines
# that oem-aa-mod's installer put there.
# Usage: sh tests/aatouch_test.sh <car sm dir> <stock rootfs> <third_party/oem-aa-mod dir>
set -u
REPO=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd -P)
CAR_SM=$1; ROOTFS=$2; PKG=$3
SHELL_BIN=${TEST_SHELL:-sh}
pass=0; failn=0
ok() { pass=$((pass+1)); echo "ok   $*"; }
bad() { failn=$((failn+1)); echo "FAIL $*"; }
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }
m5() { md5sum "$1" | cut -d' ' -f1; }

F=$(mktemp -d); trap 'chmod -R u+w "$F" 2>/dev/null; rm -rf "$F"' EXIT
fresh() {
    chmod -R u+w "$F" 2>/dev/null; rm -rf "$F"/*
    mkdir -p "$F/jci/sm" "$F/etc" "$F/tmp" "$F/data_persist" "$F/car"
    cp "$CAR_SM/../version.ini" "$F/jci/version.ini"
    cp "$ROOTFS/jci/sm/sm.conf" "$ROOTFS/jci/sm/sm_WCP.conf" "$F/jci/sm/"
    cp "$ROOTFS/etc/aap_system_attributes.xml" "$ROOTFS/etc/aap_system_attributes_UCP.xml" "$F/etc/"
    cp "$REPO/car/aatouch.sh" "$REPO/car/lib.sh" "$F/car/"
}
run() { CMUTUNE_ROOT=$F CMUTUNE_AATOUCH_PKG=$PKG $SHELL_BIN "$F/car/aatouch.sh" "$@" 2>&1; }
STOCK_SM=$(m5 "$ROOTFS/jci/sm/sm.conf"); STOCK_WCP=$(m5 "$ROOTFS/jci/sm/sm_WCP.conf")
STOCK_XML=$(m5 "$ROOTFS/etc/aap_system_attributes.xml")
D=$F/data_persist/oem-aa-mod; BK=$F/data_persist/cmu-tune/aatouch-backup

fresh
check 'stock car: off' '[ "$(run status)" = "aatouch: off" ]'
out=$(run install)
check 'install: reports on' 'echo "$out" | grep -q "^AA touch on$" && [ "$(run status)" = "aatouch: on" ]'
check 'install: sm.conf equals the car export (stock + 3 lines)' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$(m5 "$CAR_SM/sm.conf")" ]'
check 'install: sm_WCP.conf equals the car export' '[ "$(m5 "$F/jci/sm/sm_WCP.conf")" = "$(m5 "$CAR_SM/sm_WCP.conf")" ]'
check 'install: DSOs and libpatch.conf copied byte for byte' \
    'for f in libpatch-blmjciaapa.so libpatch-svcjcinavi.so libpatch-aap_service.so; do [ "$(m5 "$D/$f")" = "$(m5 "$PKG/$f")" ] || exit 1; done; [ "$(m5 "$D/libpatch.conf")" = "$(m5 "$PKG/resources/libpatch.conf")" ]'
check 'install: attribute XMLs replaced' '[ "$(m5 "$F/etc/aap_system_attributes.xml")" = "$(m5 "$PKG/resources/aap_system_attributes.xml")" ] && [ "$(m5 "$F/etc/aap_system_attributes_UCP.xml")" = "$(m5 "$PKG/resources/aap_system_attributes_UCP.xml")" ]'
R=$(ls -d "$BK"/run-* | tail -n 1)
check 'install: originals backed up in this run'"'"'s folder, with what it wrote' '[ "$(m5 "$R/jci__sm__sm.conf.orig")" = "$STOCK_SM" ] && [ "$(m5 "$R/jci__sm__sm_WCP.conf.orig")" = "$STOCK_WCP" ] && [ "$(m5 "$R/etc__aap_system_attributes.xml.orig")" = "$STOCK_XML" ] && grep -q " /jci/sm/sm.conf$" "$R/written.md5"'
check 'install: no scratch or staging left' '! ls "$F"/tmp/cmutune-aatouch.* "$F"/jci/sm/*.cmutune-new "$F"/etc/*.cmutune-new >/dev/null 2>&1'
out=$(run check)
check 'check when on: refused' 'echo "$out" | grep -q "FAIL: AA touch is on"'
out=$(run install)
check 'already on: install refused, nothing changed' 'echo "$out" | grep -q "FAIL: AA touch is on" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$(m5 "$CAR_SM/sm.conf")" ]'

out=$(run remove)
check 'remove: back to stock files, libraries gone, off' 'echo "$out" | grep -q "^AA touch off$" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$STOCK_SM" ] && [ "$(m5 "$F/etc/aap_system_attributes.xml")" = "$STOCK_XML" ] && [ ! -e "$D" ] && [ "$(run status)" = "aatouch: off" ]'
out=$(run check)
check 'check when off: can be added, nothing changed' 'echo "$out" | grep -q "^AA touch can be added$" && [ ! -e "$D" ] && [ "$(m5 "$F/jci/sm/sm.conf")" = "$STOCK_SM" ]'
run install >/dev/null; echo "<!-- later -->" >> "$F/jci/sm/sm.conf"
out=$(run remove)
check 'remove after another change: refused, nothing taken back' 'echo "$out" | grep -q "changed since AA touch was added" && [ -f "$D/libpatch-blmjciaapa.so" ]'

# remove takes back the install it recorded, even when another run folder sorts after it (clock reset)
fresh; run install >/dev/null
mkdir -p "$BK/run-99999999999999-1"; echo "0 /jci/sm/sm.conf" > "$BK/run-99999999999999-1/written.md5"
out=$(run remove)
check 'remove follows the recorded install, not the newest name' 'echo "$out" | grep -q "^AA touch off$" && [ "$(m5 "$F/jci/sm/sm.conf")" = "$STOCK_SM" ]'

# a retry after another tool changed the files: a failure puts back what this run saw, not an older backup
fresh; run install >/dev/null; run remove >/dev/null
echo "<!-- other tool -->" >> "$F/etc/aap_system_attributes.xml"; OTHER_XML=$(m5 "$F/etc/aap_system_attributes.xml")
chmod 555 "$F/jci/sm"; out=$(run install); chmod 755 "$F/jci/sm"
check 'retry fails half way: the XML goes back to what this run found' 'echo "$out" | grep -q "^FAIL:" && [ "$(m5 "$F/etc/aap_system_attributes.xml")" = "$OTHER_XML" ] && ! echo "$out" | grep -q "UNDO FAILED"'

fresh; cp "$CAR_SM/sm.conf" "$CAR_SM/sm_WCP.conf" "$F/jci/sm/"
check 'sm lines without libraries: partial' '[ "$(run status)" = "aatouch: partial" ]'
out=$(run install)
check 'partial: install refused, nothing changed' 'echo "$out" | grep -q "FAIL: AA touch is partial" && [ ! -d "$D" ]'

fresh; mkdir -p "$D"; : > "$D/libpatch.conf"
check 'leftover libpatch.conf only: partial' '[ "$(run status)" = "aatouch: partial" ]'

# a write that fails half way (sm_WCP.conf cannot be replaced): everything this run did goes back
fresh; chmod 555 "$F/jci/sm"
out=$(run install)
chmod 755 "$F/jci/sm"
check 'failed write: reported' 'echo "$out" | grep -q "^FAIL:"'
check 'failed write: sm files and XMLs back to stock, libraries removed, status off' \
    '[ "$(m5 "$F/jci/sm/sm.conf")" = "$STOCK_SM" ] && [ "$(m5 "$F/jci/sm/sm_WCP.conf")" = "$STOCK_WCP" ] && [ "$(m5 "$F/etc/aap_system_attributes.xml")" = "$STOCK_XML" ] && [ ! -e "$D" ] && [ "$(run status)" = "aatouch: off" ]'
check 'failed write: no undo failure' '! echo "$out" | grep -q "UNDO FAILED"'

fresh; sed -i 's/name="jcinavi"/name="jcinavi2"/' "$F/jci/sm/sm.conf"
out=$(run install)
check 'unexpected service lines: refused before any change' 'echo "$out" | grep -q "service lines not as expected" && [ ! -d "$D" ] && [ "$(m5 "$F/etc/aap_system_attributes.xml")" = "$STOCK_XML" ]'

fresh; sed -i 's/^JCI_SW_VER_PATCH=.*/JCI_SW_VER_PATCH="B"/' "$F/jci/version.ini"
out=$(run install)
check 'other firmware: refused' 'echo "$out" | grep -q "firmware is not" && [ ! -d "$D" ]'

# an earlier oem-aa-mod release installed (its libraries known by md5): UPDATE replaces only them
DSOS='libpatch-blmjciaapa.so libpatch-svcjcinavi.so libpatch-aap_service.so'
make_old() {   # the installed libraries made "0.9.1" (other bytes, listed in a known-releases file)
    : > "$F/known"
    for f in $DSOS; do echo "old $f" > "$D/$f"; echo "0.9.1 $(m5 "$D/$f") $f" >> "$F/known"; done
}
runk() { CMUTUNE_AATOUCH_KNOWN=$F/known run "$@"; }
fresh; run install >/dev/null; make_old
SM1=$(m5 "$F/jci/sm/sm.conf"); CONF1=$(m5 "$D/libpatch.conf"); XML1=$(m5 "$F/etc/aap_system_attributes.xml")
check 'earlier release installed: status old 0.9.1' '[ "$(runk status)" = "aatouch: old 0.9.1" ]'
out=$(runk update)
check 'update: reported with both versions' 'echo "$out" | grep -q "^AA touch updated (0.9.1 -> [0-9]"'
check 'update: libraries are the package'"'"'s, status on' \
    'for f in $DSOS; do [ "$(m5 "$D/$f")" = "$(m5 "$PKG/$f")" ] || exit 1; done; [ "$(runk status)" = "aatouch: on" ]'
check 'update: sm files, XMLs and libpatch.conf untouched' '[ "$(m5 "$F/jci/sm/sm.conf")" = "$SM1" ] && [ "$(m5 "$D/libpatch.conf")" = "$CONF1" ] && [ "$(m5 "$F/etc/aap_system_attributes.xml")" = "$XML1" ]'
check 'update: originals kept in its run folder, no temp left' 'ls "$BK"/run-*-update/libpatch-blmjciaapa.so.orig >/dev/null 2>&1 && ! ls "$D"/*.tmp >/dev/null 2>&1'
out=$(runk update)
check 'update when already current: refused' 'echo "$out" | grep -q "FAIL: AA touch is on"'
fresh; run install >/dev/null; make_old; echo "hand edit" >> "$D/libpatch-svcjcinavi.so"
check 'a library changed by hand: not an earlier release, left alone' '[ "$(runk status)" = "aatouch: on" ]'
fresh; run install >/dev/null; make_old; cp "$PKG/libpatch-blmjciaapa.so" "$D/libpatch-blmjciaapa.so"
check 'update cut off by power loss (one library already new): still old 0.9.1' '[ "$(runk status)" = "aatouch: old 0.9.1" ]'
out=$(runk update)
check 'update after the cut finishes it: status on' \
    'echo "$out" | grep -q "^AA touch updated" && for f in $DSOS; do [ "$(m5 "$D/$f")" = "$(m5 "$PKG/$f")" ] || exit 1; done; [ "$(runk status)" = "aatouch: on" ]'
fresh; run install >/dev/null; make_old
P2=$F/pkg2; mkdir -p "$P2"; cp -R "$PKG"/. "$P2"/; rm -f "$P2/libpatch-svcjcinavi.so"
OLD1=$(m5 "$D/libpatch-blmjciaapa.so")
out=$(CMUTUNE_AATOUCH_KNOWN=$F/known CMUTUNE_ROOT=$F CMUTUNE_AATOUCH_PKG=$P2 $SHELL_BIN "$F/car/aatouch.sh" update 2>&1)
check 'update fails half way: reported, the replaced library put back, still old' \
    'echo "$out" | grep -q "^FAIL:" && [ "$(m5 "$D/libpatch-blmjciaapa.so")" = "$OLD1" ] && [ "$(runk status)" = "aatouch: old 0.9.1" ] && ! echo "$out" | grep -q "UNDO FAILED"'

echo "$pass passed, $failn failed"
[ "$failn" = 0 ]
