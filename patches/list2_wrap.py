#!/usr/bin/env python3
"""The knob wraps on the stock List2 list (part of the "wrap" item, G3-2).

One more step down from the last enabled item goes to the first enabled one,
one more step up from the first goes to the last enabled one, and the list
jumps with the focus (to the top, or to the bottom row). Held tilt auto-scroll
keeps the stock behaviour: it stops at the end instead of cycling. The wrap is
a new `autoScroll` argument of _showFocus, true only while the held-tilt
interval calls _handleMCDown/_handleMCUp; every knob path (rotate cw/ccw,
single tilt, secondary handlers) leaves it undefined and wraps.

A tilt press at an end defers its wrap to the release (`_cmutuneWrapPending`,
performed by the stock release case): a hold is then told apart from a quick
release, and a held tilt keeps the end, as stock does. The press marks itself
in a new `pressMark` argument of _showFocus (a held step passes null), not in
a field: the stock loading early-return of _showFocus then simply loses the
mark, so a tilt pressed while a page is loading leaves nothing behind.

A wrap target that is in the list but not loaded yet is asked for its data
instead (`_requestMore`), and the focus stays until it arrives. A not-loaded
row is one whose text is still empty (the phone book's placeholder rows) or
whose itemStyle is 'empty' (the recent/missed calls rows, which have no text
at all and crash the app when selected). On a phone calls tab such a wrap
asks for the first unloaded page from row 0 (`_cmutuneRequestCallPage`, one
page per reply, driven from updateItems), because the calls app fills its
list from an accumulated count and a lone reply for the target row would
leave every row before it empty, and the chain belongs to the dataList it
started on: when the app replaces the list (the stock DbGreyOut refresh after
a DB change), the chain ends with it - a later reply of the app's own fresh
request does not continue it, and only a new rotation starts a fresh chain.
A page request that fails (the app's error reply) or times out is never asked
for again by the wrap: the wrap then simply does not reach the end until the
screen is entered again. The retry would have needed a loading-end hook that
also sees the late original reply of a re-issued page, and the double count
of that race raises stock phoneApp exceptions.

The disabled-item rule is the stock one: the wrap target is the first/last
item the stock skip loop would accept, so focus never lands on a disabled
item, and when every item is disabled the stock "nothing found" path keeps
the focus where it is. Letter index and list reorder are untouched.

Fail-closed: every anchor must be found exactly once.
Usage: list2_wrap.py <in List2Ctrl.js> <out List2Ctrl.js>
"""
import sys

SHOW_SIG = 'List2Ctrl.prototype._showFocus = function(item, allowOffscreen, simulationMode, abortMode)'
SHOW_SIG_NEW = SHOW_SIG[:-1] + ', autoScroll, pressMark)'

DOWN_ANCHOR = '                var nextRealFocussedIndex = this.m.min(lastFocussedIndex+1, this.dataList.itemCount-1);\n'
DOWN_BLOCK = (
    '                // cmu-tune: nothing enabled below -> the knob wraps to the first enabled'
    ' item (G3-2)\n'
    '                if (true !== autoScroll && this.dataList.itemCount > 1)\n'
    '                {\n'
    '                    var cmutunePress = pressMark;\n'
    '                    var cmutuneScan = -1;\n'
    '                    var cmutuneI;\n'
    '                    for (cmutuneI = lastFocussedIndex+1; cmutuneI < this.dataList.itemCount; cmutuneI++)\n'
    '                    {\n'
    '                        if (this.dataList.items[cmutuneI] && !this.dataList.items[cmutuneI].disabled) { cmutuneScan = cmutuneI; break; }\n'
    '                    }\n'
    '                    if (cmutuneScan < 0)\n'
    '                    {\n'
    '                        var cmutuneTarget = -1;\n'
    '                        for (cmutuneI = 0; cmutuneI < this.dataList.itemCount; cmutuneI++)\n'
    '                        {\n'
    '                            if (this.dataList.items[cmutuneI] && !this.dataList.items[cmutuneI].disabled) { cmutuneTarget = cmutuneI; break; }\n'
    '                        }\n'
    '                        if (cmutuneTarget >= 0 && cmutuneTarget !== lastFocussedIndex)\n'
    '                        {\n'
    '                            var cmutuneItem = this.dataList.items[cmutuneTarget];\n'
    '                            if (cmutuneItem.itemStyle === \'empty\' || (cmutuneItem.text1 == \'\' && this._displayWithoutText(cmutuneItem)))\n'
    '                            {\n'
    '                                // cmu-tune: not loaded yet: ask for its data and stay until it arrives\n'
    '                                this._requestMore(cmutuneTarget, \'down\');\n'
    '                            }\n'
    '                            else if (cmutunePress === \'down\')\n'
    '                            {\n'
    '                                // cmu-tune: the press waits for the release; a hold keeps the end\n'
    '                                this._cmutuneWrapPending = \'down\';\n'
    '                            }\n'
    '                            else\n'
    '                            {\n'
    '                                nextRealFocussedIndex = cmutuneTarget;\n'
    '                                this._scrollTo(this.m.max(cmutuneTarget - 1, 0), 0);   // the item at the top of the screen\n'
    '                            }\n'
    '                        }\n'
    '                    }\n'
    '                }\n')

UP_ANCHOR = '                var nextRealFocussedIndex = this.m.max(lastFocussedIndex-1, 0);\n'
UP_BLOCK = (
    '                // cmu-tune: nothing enabled above -> the knob wraps to the last enabled'
    ' item (G3-2)\n'
    '                if (true !== autoScroll && this.dataList.itemCount > 1)\n'
    '                {\n'
    '                    var cmutunePress = pressMark;\n'
    '                    var cmutuneScan = -1;\n'
    '                    var cmutuneI;\n'
    '                    for (cmutuneI = lastFocussedIndex-1; cmutuneI >= 0; cmutuneI--)\n'
    '                    {\n'
    '                        if (this.dataList.items[cmutuneI] && !this.dataList.items[cmutuneI].disabled) { cmutuneScan = cmutuneI; break; }\n'
    '                    }\n'
    '                    if (cmutuneScan < 0)\n'
    '                    {\n'
    '                        var cmutuneTarget = -1;\n'
    '                        for (cmutuneI = this.dataList.itemCount-1; cmutuneI >= 0; cmutuneI--)\n'
    '                        {\n'
    '                            if (this.dataList.items[cmutuneI] && !this.dataList.items[cmutuneI].disabled) { cmutuneTarget = cmutuneI; break; }\n'
    '                        }\n'
    '                        if (cmutuneTarget >= 0 && cmutuneTarget !== lastFocussedIndex)\n'
    '                        {\n'
    '                            var cmutuneItem = this.dataList.items[cmutuneTarget];\n'
    '                            if (cmutuneItem.itemStyle === \'empty\' || (cmutuneItem.text1 == \'\' && this._displayWithoutText(cmutuneItem)))\n'
    '                            {\n'
    '                                if (this.uiaId === \'phone\' && this.properties.tabsButtonConfig.tabsGroup === \'phone\' && cmutuneItem.itemStyle === \'empty\')\n'
    '                                {\n'
    '                                    // cmu-tune: the calls pages start at the first unloaded row, on this list\n'
    '                                    this._cmutuneCallPage = cmutuneTarget;\n'
    '                                    this._cmutuneCallPageList = this.dataList;\n'
    '                                    this._cmutuneRequestCallPage();\n'
    '                                }\n'
    '                                else\n'
    '                                {\n'
    '                                    // cmu-tune: not loaded yet: ask for its data and stay until it\n'
    '                                    // arrives. The phone app fills its lists from the requested\n'
    '                                    // offset on, so the page before the target row is asked for\n'
    '                                    // too (\'up\'); the other apps adjust the row themselves and\n'
    '                                    // keep the plain index (\'middle\')\n'
    '                                    if (this.uiaId === \'phone\')\n'
    '                                    {\n'
    '                                        this._requestMore(cmutuneTarget, \'up\');\n'
    '                                    }\n'
    '                                    else\n'
    '                                    {\n'
    '                                        this._requestMore(cmutuneTarget, \'middle\');\n'
    '                                    }\n'
    '                                }\n'
    '                            }\n'
    '                            else if (cmutunePress === \'up\')\n'
    '                            {\n'
    '                                // cmu-tune: the press waits for the release; a hold keeps the end\n'
    '                                this._cmutuneWrapPending = \'up\';\n'
    '                            }\n'
    '                            else\n'
    '                            {\n'
    '                                nextRealFocussedIndex = cmutuneTarget;\n'
    '                                this._scrollTo(this.m.min(cmutuneTarget + 1, this.dataList.itemCount - 1) + 1 - this.properties.visibleItems, 0);'
    '   // the item at the bottom of the screen\n'
    '                            }\n'
    '                        }\n'
    '                    }\n'
    '                }\n')

DOWN_SIG = 'List2Ctrl.prototype._handleMCDown = function()'
DOWN_SIG_NEW = 'List2Ctrl.prototype._handleMCDown = function(autoScroll)'
UP_SIG = 'List2Ctrl.prototype._handleMCUp = function()'
UP_SIG_NEW = 'List2Ctrl.prototype._handleMCUp = function(autoScroll)'

# a held auto-scroll step (the first one and the interval's) keeps the end: any wrap a press
# deferred is dropped (G3-2 review: the held tilt must not wrap)
DOWN_ENTRY = '    if (true === autoScroll) { this._cmutuneWrapPending = null; }   // cmu-tune: a held tilt keeps the end\n'
UP_ENTRY = DOWN_ENTRY
# the recipe (car/textedit.awk) bounds the entry insert the same way: the only `{` line between
# the signature and the handler's own letter-index comment (8 spaces down, 6 spaces up)
DOWN_ENTRY_END = '        // are we in letter index multicontroller mode?\n'
UP_ENTRY_END = '      // are we in letter index multicontroller mode?\n'

# the two knob _showFocus calls inside each tilt handler (16-space deeper than the rotate ones);
# a press passes its direction as the pressMark argument so _showFocus can defer its wrap to the
# release, a held step passes null (and the stock loading early-return then loses the mark, so a
# press while a page is loading leaves nothing behind)
DOWN_CALLS = '                    this._showFocus(\'down\');\n'
DOWN_CALLS_NEW = '                    this._showFocus(\'down\', undefined, undefined, undefined, autoScroll, (true === autoScroll) ? null : \'down\');\n'
UP_CALLS = '                    this._showFocus(\'up\');\n'
UP_CALLS_NEW = '                    this._showFocus(\'up\', undefined, undefined, undefined, autoScroll, (true === autoScroll) ? null : \'up\');\n'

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

# the stock release cases: a quick release performs the wrap its press deferred (G3-2 review)
REL_DOWN_START = "                if ('downStart' === this._lastControllerEvent)\n"
REL_UP_START = "                if ('upStart' === this._lastControllerEvent)\n"
REL_END = '                    // schedule letter index select\n'
REL_CLEAR = '                    this._tiltHoldIntervalId = null;\n'
REL_PERFORM_DOWN = (
    '                    this._tiltHoldIntervalId = null;\n'
    '\n'
    '                    // cmu-tune: a quick release performs the wrap its press deferred (G3-2)\n'
    '                    if (this._cmutuneWrapPending === \'down\')\n'
    '                    {\n'
    '                        this._cmutuneWrapPending = null;\n'
    '                        this._showFocus(\'down\');\n'
    '                    }\n')
REL_PERFORM_UP = (
    '                    this._tiltHoldIntervalId = null;\n'
    '\n'
    '                    // cmu-tune: a quick release performs the wrap its press deferred (G3-2)\n'
    '                    if (this._cmutuneWrapPending === \'up\')\n'
    '                    {\n'
    '                        this._cmutuneWrapPending = null;\n'
    '                        this._showFocus(\'up\');\n'
    '                    }\n')


# the calls pages: the phone recent/missed calls lists fill from an accumulated count, so a
# request for the wrap target's row alone would leave every row before it empty; the pages are
# asked for from the first unloaded row on, one per reply, driven from updateItems
CALLS_PAGE = (
    'List2Ctrl.prototype._cmutuneRequestCallPage = function()\n'
    '{\n'
    '    // cmu-tune: the calls app fills from an accumulated count, so the pages are asked for from\n'
    '    // the first unloaded row on, one per reply, until the wrap target itself is loaded. The\n'
    '    // chain belongs to the dataList it started on: when the app replaces the list (the stock\n'
    '    // DbGreyOut refresh), the chain ends here - no further page request without a new rotation.\n'
    '    var target = this._cmutuneCallPage;\n'
    '    if (typeof target !== \'number\') { return; }\n'
    '    if (this.dataList !== this._cmutuneCallPageList)\n'
    '    {\n'
    '        this._cmutuneCallPage = null;\n'
    '        this._cmutuneCallPageLast = null;\n'
    '        return;\n'
    '    }\n'
    '    var items = this.dataList.items;\n'
    '    if (!items[target] || items[target].itemStyle !== \'empty\')\n'
    '    {\n'
    '        this._cmutuneCallPage = null;\n'
    '        this._cmutuneCallPageLast = null;\n'
    '        return;\n'
    '    }\n'
    '    for (var cmutuneI = 0; cmutuneI <= target; cmutuneI++)\n'
    '    {\n'
    '        if (items[cmutuneI].itemStyle === \'empty\')\n'
    '        {\n'
    '            if (!this._inLoading && this._cmutuneCallPageLast !== cmutuneI)\n'
    '            {\n'
    '                this._cmutuneCallPageLast = cmutuneI;\n'
    '                this._requestMore(cmutuneI, \'middle\');\n'
    '            }\n'
    '            return;\n'
    '        }\n'
    '    }\n'
    '};\n'
    'List2Ctrl.prototype._cmutuneUpdateItems = List2Ctrl.prototype.updateItems;\n'
    'List2Ctrl.prototype.updateItems = function(first, last)\n'
    '{\n'
    '    this._cmutuneUpdateItems(first, last);\n'
    '    this._cmutuneRequestCallPage();\n'
    '};\n')


# the file's last line: the recipe (car/textedit.awk) grows the calls pages off it (it is unique)
REGISTER_LINE = "framework.registerCtrlLoaded('List2Ctrl');\n"


def once(text, anchor, where):
    n = text.count(anchor)
    if n != 1:
        raise SystemExit(f'expected exactly one {anchor.strip()[:60]!r} ({where}), found {n}')


def region_replace(text, start, end, old, new, where):
    """Replace the only `old` between `start` and `end` (both with the region rules of textedit.awk)."""
    a = text.index(start)
    b = text.index(end, a + len(start))
    seg = text[a:b]
    n = seg.count(old)
    if n != 1:
        raise SystemExit(f'expected exactly one {old.strip()[:60]!r} in the {where} region, found {n}')
    return text[:a] + seg.replace(old, new) + text[b:]


def func_body(text, sig):
    start = text.index(sig)
    end = text.index('\n};', start)
    return start, end


def patch(text):
    # 0. the recipe's region bounds around the identical knob calls (fail closed as well)
    for c in (DOWN_FIRST_FREE, DOWN_AT_END, UP_FIRST_FREE, UP_AT_BEGIN):
        once(text, c, 'knob call comment anchor')
    once(text, REL_DOWN_START, 'down release case')
    once(text, REL_UP_START, 'up release case')
    once(text, REGISTER_LINE, 'framework registration')

    # 1. the wrap in _showFocus ('down' and 'up' branches, real mode only)
    once(text, SHOW_SIG, '_showFocus signature')
    once(text, DOWN_ANCHOR, 'down next index')
    text = text.replace(SHOW_SIG, SHOW_SIG_NEW)
    text = text.replace(DOWN_ANCHOR, DOWN_ANCHOR + DOWN_BLOCK)
    once(text, UP_ANCHOR, 'up next index')
    text = text.replace(UP_ANCHOR, UP_ANCHOR + UP_BLOCK)

    # 2. _handleMCDown/_handleMCUp take the flag; a held step drops a wrap a press deferred; the
    #    knob calls mark the press (a held step clears it) and pass the flag on; the held
    #    auto-scroll (its own first step and the interval that follows) always passes true
    once(text, DOWN_SIG, '_handleMCDown signature')
    s, e = func_body(text, DOWN_SIG)
    body = text[s:e]
    if body.count(DOWN_CALLS) != 2:
        raise SystemExit(f'expected exactly two knob down calls in _handleMCDown, found {body.count(DOWN_CALLS)}')
    body = body.replace(DOWN_CALLS, DOWN_CALLS_NEW)
    text = text[:s] + body + text[e:]
    text = text.replace(DOWN_SIG, DOWN_SIG_NEW)
    # the entry: the stock `{` after the signature, before the first body line
    text = region_replace(text, DOWN_SIG_NEW + '\n', DOWN_ENTRY_END,
                          '{\n', '{\n' + DOWN_ENTRY, '_handleMCDown entry')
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
    # the entry: the stock `{` after the signature, before the first body line
    text = region_replace(text, UP_SIG_NEW + '\n', UP_ENTRY_END,
                          '{\n', '{\n' + UP_ENTRY, '_handleMCUp entry')
    for a, n in ((FIRST_UP, FIRST_UP_NEW), (INTERVAL_UP, INTERVAL_UP_NEW)):
        once(text, a, 'held up call site')
        text = text.replace(a, n)

    # 3. the release performs the wrap its press deferred
    text = region_replace(text, REL_DOWN_START, REL_END, REL_CLEAR, REL_PERFORM_DOWN, 'down release')
    text = region_replace(text, REL_UP_START, REL_END, REL_CLEAR, REL_PERFORM_UP, 'up release')

    # 4. the calls pages: the phone calls lists fill page by page from row 0 (finding 5)
    return text + CALLS_PAGE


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
