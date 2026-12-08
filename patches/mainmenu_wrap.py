#!/usr/bin/env python3
"""The knob wraps on the stock main menu coins (part of the "wrap" item, G3-2).

One more turn cw from the last coin goes to the first, one more turn ccw from
the first goes to the last: the stock clamps of _offsetFocus become the wrap.
Held fast tilt keeps the stock behaviour: _fastTiltStep stops at the ends
instead of cycling, so the interval never reaches a clamp.

A tilt press at an end defers its wrap to the release: while a tilt press is
open, _lastControllerStartEvent is its direction string, and _offsetFocus sees
that at the clamp and sets _cmutuneWrapPending instead of wrapping, with a
timer at the stock tiltHoldTime that cancels it (the threshold a hold must
pass; the stock hold timer never arms at an end). Rotate cw/ccw and everything
else see "" there and wrap at once. The release performs the deferred wrap
(and clears the state the step reads). A wrap the press deferred is dropped
when the hold passes the threshold, so a long hold keeps the end, as stock
does.

Fail-closed: every anchor must be found exactly once.
Usage: mainmenu_wrap.py <in MainMenuCtrl.js> <out MainMenuCtrl.js>
"""
import sys

# the stock clamp becomes the wrap. A tilt press defers it: only while a tilt
# press is open is _lastControllerStartEvent its direction string.
LEFT_IF = '    if (index < 0)\n'
LEFT_OLD = '        index = 0;\n'
LEFT_NEW = (
    '        // cmu-tune: one turn ccw from the first coin goes to the last (the knob wraps);\n'
    '        // a tilt press defers its wrap to the release, a hold past the threshold keeps it\n'
    '        if (this._lastControllerStartEvent === "leftStart")\n'
    '        {\n'
    '            this._cmutuneWrapPending = -1;\n'
    '            clearTimeout(this._cmutuneWrapTimerId);\n'
    '            this._cmutuneWrapTimerId = setTimeout(function() { this._cmutuneWrapPending = null; }.bind(this), this.properties.tiltHoldTime);\n'
    '            index = this._getFocus();   // the press stays; the release performs the wrap\n'
    '        }\n'
    '        else\n'
    '        {\n'
    '            index = 4;\n'
    '        }\n')
RIGHT_IF = '    if (index > 4)\n'
RIGHT_OLD = '        index = 4;\n'
RIGHT_NEW = (
    '        // cmu-tune: one turn cw from the last coin goes to the first (the knob wraps);\n'
    '        // a tilt press defers its wrap to the release, a hold past the threshold keeps it\n'
    '        if (this._lastControllerStartEvent === "rightStart")\n'
    '        {\n'
    '            this._cmutuneWrapPending = 1;\n'
    '            clearTimeout(this._cmutuneWrapTimerId);\n'
    '            this._cmutuneWrapTimerId = setTimeout(function() { this._cmutuneWrapPending = null; }.bind(this), this.properties.tiltHoldTime);\n'
    '            index = this._getFocus();   // the press stays; the release performs the wrap\n'
    '        }\n'
    '        else\n'
    '        {\n'
    '            index = 0;\n'
    '        }\n')

STEP_SIG_LINE = 'MainMenuCtrl.prototype._fastTiltStep = function()'
STEP_OFFSET_LINE = '    this._offsetFocus(this._fastTiltDirection);'
STEP_GUARD_LINES = ('    // cmu-tune: fast tilt stops at the ends instead of cycling\n'
                    '    if ((this._fastTiltDirection === -1 && this._getFocus() <= 0) ||\n'
                    '        (this._fastTiltDirection === 1 && this._getFocus() >= 4))\n'
                    '    {\n'
                    '        return;\n'
                    '    }').rstrip('\n')
STEP_BODY_OLD = STEP_SIG_LINE + '\n{\n' + STEP_OFFSET_LINE + '\n'
STEP_BODY_NEW = STEP_SIG_LINE + '\n{\n' + STEP_GUARD_LINES + '\n' + STEP_OFFSET_LINE + '\n'

# the release cases perform the wrap their press deferred (and stop its cancel
# timer); the step must not defer again, so the release closes the press first.
# The whole `this._cancelFastTilt();` line is replaced (the bare call also exists
# in _startTiltHoldTimer and in _cancelFastTilt, hence the region bounds).
LEFT_REL_CASE = '        case "left":\n'
RIGHT_REL_CASE = '        case "right":\n'
REL_LAST_LINE = '            this._lastControllerStartEvent = "";\n'
REL_LINE = '                this._cancelFastTilt();\n'
LEFT_REL_NEW = (
    '                this._cancelFastTilt();\n'
    '                // cmu-tune: the release performs the wrap a press at the end deferred (G3-2)\n'
    '                if (this._cmutuneWrapPending === -1)\n'
    '                {\n'
    '                    this._cmutuneWrapPending = null;\n'
    '                    clearTimeout(this._cmutuneWrapTimerId);\n'
    '                    this._cmutuneWrapTimerId = null;\n'
    '                    this._lastControllerStartEvent = "";   // the stock line below sets it as well\n'
    '                    this._offsetFocus(-1);\n'
    '                }\n')
RIGHT_REL_NEW = (
    '                this._cancelFastTilt();\n'
    '                // cmu-tune: the release performs the wrap a press at the end deferred (G3-2)\n'
    '                if (this._cmutuneWrapPending === 1)\n'
    '                {\n'
    '                    this._cmutuneWrapPending = null;\n'
    '                    clearTimeout(this._cmutuneWrapTimerId);\n'
    '                    this._cmutuneWrapTimerId = null;\n'
    '                    this._lastControllerStartEvent = "";   // the stock line below sets it as well\n'
    '                    this._offsetFocus(1);\n'
    '                }\n')

# the recipe bounds the right-clamp row with the stock line that follows it
STEP_KEEP_LINE = '    if (index !== this._getFocus())\n'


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


def patch(text):
    # 1. the clamps of _offsetFocus become the wrap (a tilt press defers it)
    once(text, LEFT_IF, 'index < 0 clamp')
    once(text, RIGHT_IF, 'index > 4 clamp')
    once(text, LEFT_IF + '    {\n' + LEFT_OLD, 'index < 0 clamp body')
    once(text, RIGHT_IF + '    {\n' + RIGHT_OLD, 'index > 4 clamp body')
    text = text.replace(LEFT_IF + '    {\n' + LEFT_OLD, LEFT_IF + '    {\n' + LEFT_NEW)
    text = text.replace(RIGHT_IF + '    {\n' + RIGHT_OLD, RIGHT_IF + '    {\n' + RIGHT_NEW)
    # 2. fast tilt stops at the ends instead of cycling
    once(text, STEP_SIG_LINE, '_fastTiltStep')
    once(text, STEP_BODY_OLD, '_fastTiltStep body')
    text = text.replace(STEP_BODY_OLD, STEP_BODY_NEW)
    # 3. the release performs the deferred wrap
    once(text, LEFT_REL_CASE, 'left release case')
    once(text, RIGHT_REL_CASE, 'right release case')
    text = region_replace(text, LEFT_REL_CASE, REL_LAST_LINE, REL_LINE, LEFT_REL_NEW, 'left release')
    text = region_replace(text, RIGHT_REL_CASE, REL_LAST_LINE, REL_LINE, RIGHT_REL_NEW, 'right release')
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
