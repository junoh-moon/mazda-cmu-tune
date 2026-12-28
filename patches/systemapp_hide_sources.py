#!/usr/bin/env python3
"""Edits in /jci/gui/apps/system/js/systemApp.js (the optional "menus" item).

1. Hide entertainment sources whose services phase 1 turns off (or this car does not have):
   only _buildEntertainmentDataList changes; the master list (and the USB/CarPlay/AA index
   arithmetic built on it) is untouched.
2. Start-up disclaimer: its timer goes from 3500 ms to 0 when the screen first shows (it then
   leaves through its own "Timeout" path, as if the time had run out), and to 1000 ms for the
   retry the stock code arms when the screen did not go away (0 there would resend in a loop).
3. Meters hook loader (below).
4. Start-up disclaimer, what it shows: the "Disclaimer" context gets the template and properties
   of the stock "IntroAnimation" logo context of the same file (NoCtrlTmplt, logo surfaces, no
   status bar), so the logo stays instead of the warning dialog. Its hooks (displayed, no longer
   displayed, context out), and with them every message to MMUI, stay as they are. Its dialog
   controlProperties stay too: NoCtrlTmplt never reads them.
5. Omit HD Traffic from the displayed Applications list. Phase 1 stops jcitraffic;
   keep the master list and its vehicle-status index intact.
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
APPS_BUILD = 'systemApp.prototype._buildApplicationsDataList = function()'
APPS_VISIBLE = '        if (this._masterApplicationDataList.items[i].appData.isVisible)'
SKIP_TRAFFIC = '        if (this._masterApplicationDataList.items[i].appData.appName === "hdtrafficimage") continue;  // cmu-tune'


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


# 4. The lines inside the stock IntroAnimation entry. The car recipe proves each of them in the
#    car's file before it copies them (tools/make_recipes.py), so they are spelled out here.
INTRO_START = '        "IntroAnimation" : {\n'
INTRO_END = '        },\n'
INTRO_LINES = ('            "hideHomeBtn" : true,\n'
               '            "template" : "NoCtrlTmplt",\n'
               '            "properties": {\n'
               '                "visibleSurfaces" : ["TRANLOGO_SURFACE", "TRANLOGOEND_SURFACE"], \n'
               '                "statusBarVisible" : false,\n'
               '                "customBgImage" : "common/images/FullTransparent.png",\n'
               '            },\n')
DISC_START = '        "Disclaimer" : {\n'
DISC_END = '        }, // end of Disclaimer\n'
DISC_TMPL = '            "template" : "Dialog3Tmplt",\n'
DISC_NOTE = ('            // cmu-tune: the "IntroAnimation" logo screen instead of the warning dialog'
             ' (NoCtrlTmplt does not read controlProperties)\n')


def block(lines, start, end):
    """(begin, finish) line indexes of the lines after the only line `start`, up to the next line `end`."""
    start, end = start.rstrip('\n'), end.rstrip('\n')
    hits = [i for i, ln in enumerate(lines) if ln == start]
    if len(hits) != 1:
        raise SystemExit(f'expected exactly one {start.strip()!r}, found {len(hits)}')
    for j in range(hits[0] + 1, len(lines)):
        if lines[j] == end:
            return hits[0] + 1, j
    raise SystemExit(f'no {end.strip()!r} after {start.strip()!r}')


def disclaimer_as_logo(text):
    lines = text.split('\n')
    b, e = block(lines, INTRO_START, INTRO_END)
    intro = lines[b:e]   # taken from the input; must be the stock entry the car recipe proves
    if intro != INTRO_LINES.rstrip('\n').split('\n'):
        raise SystemExit('IntroAnimation is not the expected stock logo entry')
    b, e = block(lines, DISC_START, DISC_END)
    at = [i for i in range(b, e) if lines[i] == DISC_TMPL.rstrip('\n')]
    if len(at) != 1:
        raise SystemExit(f'expected exactly one Dialog3Tmplt template line in Disclaimer, found {len(at)}')
    lines[at[0]:at[0] + 1] = [DISC_NOTE.rstrip('\n')] + intro
    return '\n'.join(lines)


def patch(text):
    lines = text.split('\n')
    b, e = block(lines, APPS_BUILD, '};')
    if lines[b:e].count(APPS_VISIBLE) != 1:
        raise SystemExit('expected one Applications visibility check')
    lines.insert(lines.index(APPS_VISIBLE, b, e), SKIP_TRAFFIC)
    text = '\n'.join(lines)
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
    text = text[:start] + body + text[end:]
    return disclaimer_as_logo(text)


if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    data = open(src, 'rb').read().decode('latin-1')  # byte-preserving round trip
    open(dst, 'wb').write(patch(data).encode('latin-1'))
    print('hid', len(HIDDEN), 'entertainment sources and HD Traffic; disclaimer timer 0 ms (retry 1000 ms) on the logo screen; meters hook loader')
