#!/usr/bin/env python3
"""Item "radio": the stock Wi-Fi start script asks CMU TUNE's selector which wl12xx module to load.

The diagnostic copy of the Wi-Fi driver (patches/wl12xx_diag.py) can only be chosen before the
first load of wl12xx in a boot, and the only synchronous place for that is the stock
/jci/scripts/start_wifi.sh (CMU TUNE's own boot hook in stage_1.sh runs in the background and
cannot order it). Two exact text edits, made on the car by car/textedit.awk from recipes
(tools/make_recipes.py); this module is the host oracle for them:

1. start_wifi.sh: replace the stock wl12xx.ko insertion line. Poll the selector in the
   background against a /proc/uptime deadline. If wl12xx is still absent, revoke the
   tmpfs firmware entry and run the stock insertion. Nobody waits on optional I/O.
   A loaded module is never unloaded. The surrounding module and interface setup stays.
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
SLOT = '/tmp/cmutune-radio-fw'
REPORT = '/tmp/cmutune-radio'
WIFI_OLD = 'insmod ' + MODULE
# The launcher must be able to revoke the entry on its own, even if pick was killed.
_PICK_SOURCE = (Path(__file__).resolve().parents[1] / 'car' / 'radio-pick').read_text()
_FW_REVOKE = _PICK_SOURCE.split('# begin tmpfs firmware revocation\n', 1)[1].split('# end tmpfs firmware revocation', 1)[0]
WIFI_NEW = (f'(\nFW_SLOT={SLOT}\nradio_pick={PICK}\nradio_module=/sys/module/wl12xx\nradio_report={REPORT}\n'
            + _FW_REVOKE +
            '''radio_clock() {
    radio_uptime=
    read -r radio_uptime _ < /proc/uptime
    radio_uptime=${radio_uptime%%.*}
    case "$radio_uptime" in ''|*[!0-9]*) return 1;; esac
}
if [ -d "$radio_module" ]; then
    if [ ! -s "$radio_report" ]; then
        printf '%s\\n' 'radio_pick driver=existing reason=loaded out=- fw=unknown' > "$radio_report"
    fi
else
    # This directory is allocated once per boot. Leave it in place after revoking
    # its child so restarting this script cannot authorize a late publisher again.
    if radio_clock && (umask 077; mkdir "$FW_SLOT" && mkdir "$FW_SLOT/ti-connectivity") 2>/dev/null; then
        radio_deadline=$((radio_uptime + 18))
        ([ -x "$radio_pick" ] && exec "$radio_pick") >/dev/null 2>&1 &
        radio_pid=$!
        while kill -0 "$radio_pid" 2>/dev/null; do
            # Leave time for the tmpfs rename and stock insertion. Never wait on
            # the selector or a helper, even after sending a signal.
            if ! radio_clock || [ "$radio_uptime" -ge "$radio_deadline" ] || ! sleep 0.2; then
                kill -KILL "$radio_pid" 2>/dev/null || :
                break
            fi
        done
    fi
    if [ ! -d "$radio_module" ]; then
        fw_revoke
''' + f'        {WIFI_OLD}\n    fi\nfi\n)')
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
