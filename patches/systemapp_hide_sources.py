#!/usr/bin/env python3
"""Hide entertainment sources whose services phase 1 turns off (or this car does not have).

Edits only _buildEntertainmentDataList in /jci/gui/apps/system/js/systemApp.js: the list shown
on screen skips these appNames; the master list (and the USB/CarPlay/AA index arithmetic built on
it) is untouched. Fail-closed: every anchor must be found exactly once.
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


def patch(text):
    if text.count(FUNC) != 1:
        raise SystemExit(f'expected exactly one {FUNC!r}')
    start = text.index(FUNC)
    end = text.index('\n};', start)
    body = text[start:end]
    for anchor in (LOOP, COND):
        if body.count(anchor) != 1:
            raise SystemExit(f'expected exactly one {anchor.strip()!r} in _buildEntertainmentDataList')
    body = body.replace(LOOP, DECL + LOOP).replace(COND, NEW_COND)
    return text[:start] + body + text[end:]


if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    data = open(src, 'rb').read().decode('latin-1')  # byte-preserving round trip
    open(dst, 'wb').write(patch(data).encode('latin-1'))
    print('hid', len(HIDDEN), 'entertainment sources')
