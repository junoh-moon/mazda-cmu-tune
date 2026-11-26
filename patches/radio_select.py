#!/usr/bin/env python3
"""Item "radio": the stock Wi-Fi start script asks CMU TUNE's selector which wl12xx module to load.

The diagnostic copy of the Wi-Fi driver (patches/wl12xx_diag.py) can only be chosen before the
first load of wl12xx in a boot, and the only synchronous place for that is the stock
/jci/scripts/start_wifi.sh (CMU TUNE's own boot hook in stage_1.sh runs in the background and
cannot order it). Two exact text edits, made on the car by car/textedit.awk from recipes
(tools/make_recipes.py); this module is the host oracle for them:

1. start_wifi.sh: replace the stock line that inserts wl12xx.ko. The replacement first runs
   the selector (car/radio-pick, installed as /data_persist/cmu-tune/radio/pick) when it is there,
   bounded by the stock BusyBox timeout; the second is the stock insertion, run whenever wl12xx is
   not loaded after it. If the selector started a bind, the stock path checks its source and hides our image
   before the literal stock insertion. A loaded module is never unloaded. compat, cfg80211 and mac80211 before
   it and wl12xx_sdio and "ifconfig wlan0 up" after it are untouched.
2. check-config.sh: before its calibration test, one line leaves a witness of the boot's FIRST
   check in tmpfs: the directory /tmp/cmutune-radio-cfg, with a file "nvs" in it when the
   manufacturing calibration file existed then. A boot whose first check found no calibration file
   (the stock calibration branch loads wl12xx itself) is left entirely to stock by the selector,
   even after calibration has created the file.

Fail-closed: both inputs must be the pinned stock scripts (NA 74.00.324A).
Usage: radio_select.py <start_wifi.sh in> <start_wifi.sh out> <check-config.sh in> <check-config.sh out>
"""
import hashlib, sys
from pathlib import Path

PICK = '/data_persist/cmu-tune/radio/pick'
MODULE = '/lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko'
BOUND = '/tmp/cmutune-radio-bind'
WIFI_OLD = 'insmod ' + MODULE
# Embed the same ownership check as the selector, so a missing or broken pick cannot
# stop stock Wi-Fi from recovering an image bind made earlier in this boot.
_PICK_SOURCE = (Path(__file__).resolve().parents[1] / 'car' / 'radio-pick').read_text()
_FW_UNBIND = _PICK_SOURCE.split('# begin firmware mount checks\n', 1)[1].split('# end firmware mount checks', 1)[0]
WIFI_NEW = (f'[ ! -x {PICK} ] || /usr/bin/timeout -t 20 -s TERM {PICK}   # cmu-tune: radio module choice\n'
            'if [ ! -d /sys/module/wl12xx ]; then\n'
            f'    if [ -f {BOUND} ]; then\n'
            '        (\n'
            'ROOT=${CMUTUNE_ROOT:-}\n'
            'D=$ROOT/data_persist/cmu-tune/radio\n'
            'UPDATES=$ROOT/lib/firmware/updates\n'
            'FW_FILE=ti-connectivity/wl128x-fw-4-sr.bin\n'
            f'BOUND=$ROOT{BOUND}\n'
            + _FW_UNBIND +
            'if ! fw_unbind; then\n'
            '    # If the owned source cannot be deleted, cover its image with the stock file.\n'
            '    fw_mounted && fw_source >/dev/null && [ -f "$UPDATES/$FW_FILE" ] &&\n'
            '        [ ! -L "$UPDATES/$FW_FILE" ] &&\n'
            '        mount -o bind "$ROOT/lib/firmware/$FW_FILE" "$UPDATES/$FW_FILE"\n'
            'fi\n'
            '        ) || { echo "radio: firmware bind still exposed"; exit 1; }\n'
            '    fi\n'
            f'    insmod {MODULE}\n'
            'fi')
WITNESS = '/tmp/cmutune-radio-cfg'
CFG_OLD = 'if [ ! -f "$WLAN_CAL" ]; then'
CFG_NEW = (f'mkdir {WITNESS} 2>/dev/null && {{ [ ! -f "$WLAN_CAL" ] || : > {WITNESS}/nvs; }}   '
           '# cmu-tune: first check of this boot\n' + CFG_OLD)
WIFI_MD5 = '1e48adb4f3e84dd9ceb6e691d5c09d70'   # stock start_wifi.sh
CFG_MD5 = 'bed3da84c4a8ba4d5761e5f3cfffdfb9'    # stock check-config.sh


def edit(data, stock_md5, old, new):
    if hashlib.md5(data).hexdigest() != stock_md5:
        raise SystemExit('not the pinned stock script')
    lines = data.decode().split('\n')
    if lines.count(old) != 1:
        raise SystemExit(f'expected exactly one line {old!r}')
    lines[lines.index(old)] = new
    return '\n'.join(lines).encode()


if __name__ == '__main__':
    wi, wo, ci, co = sys.argv[1:5]
    open(wo, 'wb').write(edit(open(wi, 'rb').read(), WIFI_MD5, WIFI_OLD, WIFI_NEW))
    open(co, 'wb').write(edit(open(ci, 'rb').read(), CFG_MD5, CFG_OLD, CFG_NEW))
    print('radio: start_wifi.sh asks the selector first; check-config.sh leaves its first-check witness')
