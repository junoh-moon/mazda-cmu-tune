#!/bin/sh
# Touch while driving (TouchTune), for the unified INSTALL (UNIFIED_RELEASE_KO.md section 5).
#   sh drivetouch.sh status    prints one line: "drivetouch: on | off | unknown <why>"
#   sh drivetouch.sh common    prints Common.js as TouchTune knows it: stock | patched | other
#   sh drivetouch.sh install   runs TouchTune's own installer; exit status:
#     0  drive touch on and TouchTune's SafeReboot requested (the caller must not restart again,
#        but watches that the restart happens)
#     3  drive touch on, but TouchTune could not request the restart (the caller restarts)
#     1  failed before or while changing; TouchTune rolled back, drive touch off
#     4  failed and the state is not off (the caller must not call it undone)
#
# TouchTune verifies its own payload (PAYLOAD.SHA256), including its scanner entry whose name is
# 253 characters. On a stick that name lives deep in a folder, which Windows cannot copy (path
# limit 260), so the release keeps the entry's bytes as LAUNCHER.bin and this script rebuilds the
# payload under /tmp (name from LAUNCHER.NAME) and runs it there. Its log is copied back to the
# stick as third_party/touchtune/touchtune.log. The shared mount lock is held for the whole call,
# so no other installer menu changes files while TouchTune runs (TouchTune itself does not know it).
#
# The state follows TouchTune 1.2.1's own rules (lib/touchtune-helpers.sh): on = Common.js is the
# TouchTune file and both speed-restriction keys read "disable" (a key not created yet is the
# factory "enable"). off = stock Common.js, or the TouchTune file with a key still enabled (its
# install repairs that). Any other Common.js is unknown: TouchTune refuses it, so nothing runs.
# The digests are TouchTune 1.2.1's NA 74.00.324 profile; BusyBox has no sha256sum, so openssl
# (as TouchTune uses) computes them.
set -u
HERE=$(CDPATH= cd -P -- "$(dirname -- "$0")" && pwd -P) || exit 1
USB=$(dirname "$HERE")
. "$HERE/lib.sh"   # ROOT, lock_mounts / finish_mounts
TT=${CMUTUNE_TOUCHTUNE_DIR:-$USB/third_party/touchtune}
COMMON=$ROOT/jci/gui/common/js/Common.js
KEYS=$ROOT/sys/class/nvram/nv-config/keys
STOCK_SHA=376b30a46366a543122956d7feb1b44f147425015837a4d83fedf12a67943351
PATCHED_SHA=019eba18e8d629ddb1d55563aab138ce1eb3329fab67b71d9b4178377cf9d9ce
OPENSSL=${CMUTUNE_OPENSSL:-$ROOT/usr/bin/openssl}
[ -x "$OPENSSL" ] || OPENSSL=$(command -v openssl 2>/dev/null || :)

sha() { [ -n "$OPENSSL" ] && "$OPENSSL" dgst -sha256 "$1" 2>/dev/null | awk '{print $NF}'; }
key() {   # enable | disable; a key not created yet is the factory "enable"
    k=$KEYS/$1
    if [ -f "$k" ]; then tr -d '\r\n' < "$k"; else echo enable; fi
}

dt_status() {
    [ -f "$COMMON" ] || { echo 'unknown no Common.js'; return; }
    s=$(sha "$COMMON")
    [ -n "$s" ] || { echo 'unknown no openssl'; return; }
    case "$s" in
        "$PATCHED_SHA")
            if [ "$(key bus_bcm_speed_restriction)" = disable ] && [ "$(key lvds_speed_restriction)" = disable ]; then
                echo on
            else echo off; fi;;
        "$STOCK_SHA") echo off;;
        *) echo 'unknown Common.js changed by another tool';;
    esac
}

# The payload as TouchTune expects it, under /tmp: every file, and the entry named as declared.
stage() {
    for f in install-patches.sh LAUNCHER.NAME LAUNCHER.bin PAYLOAD.SHA256 TOUCHTUNE.ID VERSION jci-autoupdate \
             lib/touchtune-helpers.sh patches/touch-while-driving.sh; do
        [ -f "$TT/$f" ] || { echo "FAIL: TouchTune on this stick has no $f"; return 1; }
    done
    name=$(head -n 1 "$TT/LAUNCHER.NAME" | tr -d '\r')
    case "$name" in *.up) ;; *) echo 'FAIL: TouchTune LAUNCHER.NAME is not an .up name'; return 1;; esac
    W=$ROOT/tmp/cmutune-touchtune
    rm -rf "$W" && mkdir -p "$W/lib" "$W/patches" || { echo 'FAIL: no scratch for TouchTune'; return 1; }
    for f in install-patches.sh LAUNCHER.NAME PAYLOAD.SHA256 TOUCHTUNE.ID VERSION jci-autoupdate \
             lib/touchtune-helpers.sh patches/touch-while-driving.sh LICENSE NOTICE SOURCE.txt; do
        [ ! -f "$TT/$f" ] || cp "$TT/$f" "$W/$f" || { echo "FAIL: cannot stage $f"; return 1; }
    done
    cp "$TT/LAUNCHER.bin" "$W/$name" || { echo 'FAIL: cannot stage the TouchTune entry'; return 1; }
    # TouchTune logs next to itself; its own restart can come before we copy anything back, so
    # the staged log is a link to the stick's (written as it goes)
    ln -sf "$TT/touchtune.log" "$W/touchtune.log" || { echo 'FAIL: cannot link the TouchTune log'; return 1; }
}

case "${1:-}" in
    status) echo "drivetouch: $(dt_status)";;
    common) case "$(sha "$COMMON")" in "$STOCK_SHA") echo stock;; "$PATCHED_SHA") echo patched;; *) echo other;; esac;;
    install)
        case "$(dt_status)" in
            off) ;;
            *) echo "FAIL: drive touch is $(dt_status), not off"; exit 1;;
        esac
        stage || exit 1
        # what TouchTune starts from: "undone" later means all three are back to exactly this
        entry_sha=$(sha "$COMMON"); entry_bus=$(key bus_bcm_speed_restriction); entry_lvds=$(key lvds_speed_restriction)
        lock_mounts
        tt_rc=0; sh "$W/install-patches.sh" touch-while-driving || tt_rc=$?   # not rc: finish_mounts sets rc
        finish_mounts || :
        st=$(dt_status)
        echo "TouchTune exit $tt_rc, drive touch $st (log: third_party/touchtune/touchtune.log)"
        if [ "$st" = on ] && [ "$tt_rc" = 0 ]; then echo 'Drive touch on'; exit 0; fi
        if [ "$st" = on ]; then echo 'Drive touch on; restart not requested'; exit 3; fi
        if [ "$(sha "$COMMON")" = "$entry_sha" ] && [ "$(key bus_bcm_speed_restriction)" = "$entry_bus" ] &&
           [ "$(key lvds_speed_restriction)" = "$entry_lvds" ]; then
            echo 'FAIL: TouchTune did not finish; Common.js and both keys are as before'; exit 1
        fi
        echo "FAIL: TouchTune did not finish; drive touch $st"; exit 4;;
    *) echo 'usage: drivetouch.sh status | common | install' >&2; exit 2;;
esac
