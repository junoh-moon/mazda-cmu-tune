#!/bin/sh
# Touch while driving (TouchTune), for the unified INSTALL (UNIFIED_RELEASE_KO.md section 5).
#   sh drivetouch.sh status    prints one line: "drivetouch: on | off | unknown <why>"
#   sh drivetouch.sh install   runs TouchTune's own installer from the stick (it verifies itself,
#                              changes Common.js and two NVRAM keys, and on success requests the
#                              SafeReboot; on failure it rolls back and does not restart)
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
ROOT=${CMUTUNE_ROOT:-}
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

case "${1:-}" in
    status) echo "drivetouch: $(dt_status)";;
    install)
        [ -f "$TT/install-patches.sh" ] || { echo 'FAIL: TouchTune is not on this stick'; exit 1; }
        case "$(dt_status)" in
            off) ;;
            *) echo "FAIL: drive touch is $(dt_status), not off"; exit 1;;
        esac
        rc=0; sh "$TT/install-patches.sh" touch-while-driving || rc=$?
        if [ "$rc" = 0 ] && [ "$(dt_status)" = on ]; then echo 'Drive touch on'
        else echo "FAIL: TouchTune exit $rc, state $(dt_status) (see third_party/touchtune/touchtune.log)"; exit 1; fi;;
    *) echo 'usage: drivetouch.sh status | install' >&2; exit 2;;
esac
