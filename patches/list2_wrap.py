#!/usr/bin/env python3
"""The knob wraps on the stock List2 list (part of the "wrap" item, G3-2).

One more step down from the last item goes to the first enabled item, one more
step up from the first goes to the last enabled one, and the list jumps with
the focus (to the top, or to the bottom row). Held tilt auto-scroll keeps the
stock behaviour: it stops at the end instead of cycling. The wrap is a new
`autoScroll` argument of _showFocus, false only while the held-tilt interval
calls _handleMCDown/_handleMCUp; every knob path (rotate cw/ccw, single tilt,
secondary handlers) leaves it undefined and wraps.

The disabled-item rule is the stock one: the wrap target is the first/last
item the stock skip loop would accept, so focus never lands on a disabled
item, and when every item is disabled the stock "nothing found" path keeps
the focus where it is. Letter index and list reorder are untouched.

Fail-closed: every anchor must be found exactly once.
Usage: list2_wrap.py <in List2Ctrl.js> <out List2Ctrl.js>
"""
import sys

SHOW_SIG = 'List2Ctrl.prototype._showFocus = function(item, allowOffscreen, simulationMode, abortMode)'
SHOW_SIG_NEW = SHOW_SIG[:-1] + ', autoScroll)'

DOWN_ANCHOR = '                var nextRealFocussedIndex = this.m.min(lastFocussedIndex+1, this.dataList.itemCount-1);\n'
DOWN_BLOCK = (
    '                // cmu-tune: one more step down from the last item goes to the first enabled'
    ' item (the knob wraps)\n'
    '                if (true !== autoScroll && this.dataList.itemCount > 1 && lastFocussedIndex+1 > this.dataList.itemCount-1)\n'
    '                {\n'
    '                    var cmutuneFirst = 0;\n'
    '                    while (this.dataList.items[cmutuneFirst].disabled)\n'
    '                    {\n'
    '                        if (cmutuneFirst >= this.dataList.itemCount-1) { cmutuneFirst = -1; break; }\n'
    '                        cmutuneFirst++;\n'
    '                    }\n'
    '                    if (cmutuneFirst >= 0)\n'
    '                    {\n'
    '                        nextRealFocussedIndex = cmutuneFirst;\n'
    '                        this._scrollTo(cmutuneFirst, 0);   // the item at the top of the screen\n'
    '                    }\n'
    '                }\n')

UP_ANCHOR = '                var nextRealFocussedIndex = this.m.max(lastFocussedIndex-1, 0);\n'
UP_BLOCK = (
    '                // cmu-tune: one more step up from the first item goes to the last enabled'
    ' item (the knob wraps)\n'
    '                if (true !== autoScroll && this.dataList.itemCount > 1 && lastFocussedIndex-1 < 0)\n'
    '                {\n'
    '                    var cmutuneLast = this.dataList.itemCount-1;\n'
    '                    while (this.dataList.items[cmutuneLast].disabled)\n'
    '                    {\n'
    '                        if (cmutuneLast <= 0) { cmutuneLast = -1; break; }\n'
    '                        cmutuneLast--;\n'
    '                    }\n'
    '                    if (cmutuneLast >= 0)\n'
    '                    {\n'
    '                        nextRealFocussedIndex = cmutuneLast;\n'
    '                        this._scrollTo(cmutuneLast + 1 - this.properties.visibleItems, 0);'
    '   // the item at the bottom of the screen\n'
    '                    }\n'
    '                }\n')

DOWN_SIG = 'List2Ctrl.prototype._handleMCDown = function()'
DOWN_SIG_NEW = 'List2Ctrl.prototype._handleMCDown = function(autoScroll)'
UP_SIG = 'List2Ctrl.prototype._handleMCUp = function()'
UP_SIG_NEW = 'List2Ctrl.prototype._handleMCUp = function(autoScroll)'

# the two knob _showFocus calls inside each tilt handler (16-space deeper than the rotate ones)
DOWN_CALLS = '                    this._showFocus(\'down\');\n'
DOWN_CALLS_NEW = '                    this._showFocus(\'down\', undefined, undefined, undefined, autoScroll);\n'
UP_CALLS = '                    this._showFocus(\'up\');\n'
UP_CALLS_NEW = '                    this._showFocus(\'up\', undefined, undefined, undefined, autoScroll);\n'

# the two knob calls of each tilt handler are identical lines; the recipe (car/textedit.awk) takes
# them one at a time, region-bounded by these unique comments around them (20 spaces; the rotate
# handlers and the letter-index branches use the same words at other indents). The patcher proves them.
DOWN_FIRST_FREE = '                    // we are free to move the focus down\n'
DOWN_AT_END = '                    // we are at the end -> move the focus to the last item\n'
UP_FIRST_FREE = '                    // we are free to move the focus up\n'
UP_AT_BEGIN = '                    // we are at the beginning -> move the focus to the first item\n'

# the held auto-scroll sites in the tilt-hold scheduling (the interval and its first step)
FIRST_DOWN = ('                            this._handleMCDown();'
              '                                                       // do the first scroll down\n')
FIRST_DOWN_NEW = ('                            this._handleMCDown(true);'
                  '                                                   // do the first scroll down\n')
INTERVAL_DOWN = ('                            this._tiltHoldIntervalId = setInterval(this._handleMCDown.bind(this),'
                 ' this.properties.autoscrollTier1Interval); // schedule auto scroll down for first tier\n')
INTERVAL_DOWN_NEW = ('                            this._tiltHoldIntervalId = setInterval(this._handleMCDown.bind(this, true),'
                     ' this.properties.autoscrollTier1Interval); // schedule auto scroll down for first tier\n')
FIRST_UP = ('                            this._handleMCUp();'
            '                                                       // do the first scroll up\n')
FIRST_UP_NEW = ('                            this._handleMCUp(true);'
                '                                                   // do the first scroll up\n')
INTERVAL_UP = ('                            this._tiltHoldIntervalId = setInterval(this._handleMCUp.bind(this),'
               ' this.properties.autoscrollTier1Interval); // schedule auto scroll up for first tier\n')
INTERVAL_UP_NEW = ('                            this._tiltHoldIntervalId = setInterval(this._handleMCUp.bind(this, true),'
                   ' this.properties.autoscrollTier1Interval); // schedule auto scroll up for first tier\n')


def once(text, anchor, where):
    n = text.count(anchor)
    if n != 1:
        raise SystemExit(f'expected exactly one {anchor.strip()[:60]!r} ({where}), found {n}')


def func_body(text, sig):
    start = text.index(sig)
    end = text.index('\n};', start)
    return start, end


def patch(text):
    # 0. the recipe's region bounds around the identical knob calls (fail closed as well)
    for c in (DOWN_FIRST_FREE, DOWN_AT_END, UP_FIRST_FREE, UP_AT_BEGIN):
        once(text, c, 'knob call comment anchor')

    # 1. the wrap in _showFocus ('down' and 'up' branches, real mode only)
    once(text, SHOW_SIG, '_showFocus signature')
    once(text, DOWN_ANCHOR, 'down next index')
    text = text.replace(SHOW_SIG, SHOW_SIG_NEW)
    text = text.replace(DOWN_ANCHOR, DOWN_ANCHOR + DOWN_BLOCK)
    once(text, UP_ANCHOR, 'up next index')
    text = text.replace(UP_ANCHOR, UP_ANCHOR + UP_BLOCK)

    # 2. _handleMCDown/_handleMCUp take the flag and pass it on; the held auto-scroll
    #    (its own first step and the interval that follows) always passes true
    once(text, DOWN_SIG, '_handleMCDown signature')
    s, e = func_body(text, DOWN_SIG)
    body = text[s:e]
    if body.count(DOWN_CALLS) != 2:
        raise SystemExit(f'expected exactly two knob down calls in _handleMCDown, found {body.count(DOWN_CALLS)}')
    body = body.replace(DOWN_CALLS, DOWN_CALLS_NEW)
    text = text[:s] + body + text[e:]
    text = text.replace(DOWN_SIG, DOWN_SIG_NEW)
    for a, n in ((FIRST_DOWN, FIRST_DOWN_NEW), (INTERVAL_DOWN, INTERVAL_DOWN_NEW)):
        once(text, a, 'held down call site')
        text = text.replace(a, n)

    once(text, UP_SIG, '_handleMCUp signature')
    s, e = func_body(text, UP_SIG)
    body = text[s:e]
    if body.count(UP_CALLS) != 2:
        raise SystemExit(f'expected exactly two knob up calls in _handleMCUp, found {body.count(UP_CALLS)}')
    body = body.replace(UP_CALLS, UP_CALLS_NEW)
    text = text[:s] + body + text[e:]
    text = text.replace(UP_SIG, UP_SIG_NEW)
    for a, n in ((FIRST_UP, FIRST_UP_NEW), (INTERVAL_UP, INTERVAL_UP_NEW)):
        once(text, a, 'held up call site')
        text = text.replace(a, n)
    return text


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    with open(sys.argv[1], encoding='latin1') as f:
        text = f.read()
    out = patch(text)
    with open(sys.argv[2], 'w', encoding='latin1') as f:
        f.write(out)


if __name__ == '__main__':
    main()
