#!/usr/bin/env python3
"""Three small edits in /jci/gui/apps/system/js/systemApp.js (the optional "menus" item).

1. Hide entertainment sources whose services phase 1 turns off (or this car does not have):
   only _buildEntertainmentDataList changes; the master list (and the USB/CarPlay/AA index
   arithmetic built on it) is untouched.
2. Start-up disclaimer: its timer goes from 3500 ms to 0 when the screen first shows (it then
   leaves through its own "Timeout" path, as if the time had run out), and to 1000 ms for the
   retry the stock code arms when the screen did not go away (0 there would resend in a loop).
Fail-closed: every anchor must be found exactly once.
Usage: systemapp_hide_sources.py <in systemApp.js> <out systemApp.js>
"""
import sys

HIDDEN = ['aharadio', 'stitcher', 'pandora', 'satradio', 'xmaudio', 'dab', 'cd', 'dvd', 'tv']

FUNC = 'systemApp.prototype._buildEntertainmentDataList = function()'
LOOP = '    for (var i = 0; i < this._masterEntertainmentDataList.items.length; ++i)\n'
COND = '        if (this._masterEntertainmentDataList.items[i].appData.isVisible)\n'
DECL = '    var cmutuneHidden = { ' + ', '.join(f'{n}: true' for n in HIDDEN) + ' };  // cmu-tune\n'
NEW_COND = ('        if (this._masterEntertainmentDataList.items[i].appData.isVisible\n'
            '            && !cmutuneHidden[this._masterEntertainmentDataList.items[i].appData.appName])  // cmu-tune\n')


# 3. Meters: load the Applications entry hook (meters/gui/_cmumeters/js/cmumetersHook.js). A missing
#    file (Meters not installed) only fails that script load; the menu is unchanged then.
APPS_FUNC = 'systemApp.prototype._initApplicationsDataList = function()'
APPS_LINE = '    this._updateApplicationStructure(this._vehicleConfigurationType);\n'
APPS_HOOK = '    utility.loadScript("apps/_cmumeters/js/cmumetersHook.js");  // cmu-tune meters\n'


DISC_FIRST = 'systemApp.prototype._displayedDisclaimer = function()'
DISC_RETRY = 'systemApp.prototype._disclaimerTimedout = function()'
DISC_LINE = '        this._disclaimerTime.remaining = 3500;\n'


def set_disclaimer(text, func, ms):
    if text.count(func) != 1:
        raise SystemExit(f'expected exactly one {func!r}')
    start = text.index(func)
    end = text.index('\n};', start)
    body = text[start:end]
    if body.count(DISC_LINE) != 1:
        raise SystemExit(f'expected exactly one 3500 ms disclaimer timer in {func!r}')
    body = body.replace(DISC_LINE, f'        this._disclaimerTime.remaining = {ms};  // cmu-tune (was 3500)\n')
    return text[:start] + body + text[end:]


def patch(text):
    text = set_disclaimer(text, DISC_FIRST, 0)
    text = set_disclaimer(text, DISC_RETRY, 1000)
    if text.count(FUNC) != 1:
        raise SystemExit(f'expected exactly one {FUNC!r}')
    start = text.index(FUNC)
    end = text.index('\n};', start)
    body = text[start:end]
    for anchor in (LOOP, COND):
        if body.count(anchor) != 1:
            raise SystemExit(f'expected exactly one {anchor.strip()!r} in _buildEntertainmentDataList')
    body = body.replace(LOOP, DECL + LOOP).replace(COND, NEW_COND)
    text = text[:start] + body + text[end:]
    if text.count(APPS_FUNC) != 1:
        raise SystemExit(f'expected exactly one {APPS_FUNC!r}')
    start = text.index(APPS_FUNC)
    end = text.index('\n};', start)
    body = text[start:end]
    if body.count(APPS_LINE) != 1:
        raise SystemExit('expected exactly one _updateApplicationStructure call in _initApplicationsDataList')
    body = body.replace(APPS_LINE, APPS_LINE + APPS_HOOK)
    return text[:start] + body + text[end:]


if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    data = open(src, 'rb').read().decode('latin-1')  # byte-preserving round trip
    open(dst, 'wb').write(patch(data).encode('latin-1'))
    print('hid', len(HIDDEN), 'entertainment sources; disclaimer timer 0 ms (retry 1000 ms); meters hook loader')
