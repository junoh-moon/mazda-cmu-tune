#!/usr/bin/env python3
"""The knob wraps on the stock main menu coins (part of the "wrap" item, G3-2).

One more turn cw from the last coin goes to the first, one more turn ccw from
the first goes to the last. Held fast tilt keeps the stock behaviour: it stops
at the end instead of cycling, so _fastTiltStep returns without moving when the
next step would leave the 0..4 range. The tilt press (leftStart/rightStart)
still makes its single stock step, which now wraps once, and the hold timer
then starts from the other end only when the stock start condition allows it.

Fail-closed: every anchor must be found exactly once.
Usage: mainmenu_wrap.py <in MainMenuCtrl.js> <out MainMenuCtrl.js>
"""
import sys

LEFT_IF = '    if (index < 0)\n'
LEFT_NOTE = '        // cmu-tune: one turn ccw from the first coin goes to the last (the knob wraps)\n'
LEFT_OLD = '        index = 0;\n'
LEFT_NEW = '        index = 4;\n'
RIGHT_IF = '    if (index > 4)\n'
RIGHT_NOTE = '        // cmu-tune: one turn cw from the last coin goes to the first (the knob wraps)\n'
RIGHT_OLD = '        index = 4;\n'
RIGHT_NEW = '        index = 0;\n'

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


def patch(text):
    once(text, LEFT_IF, 'index < 0 clamp')
    once(text, RIGHT_IF, 'index > 4 clamp')
    text = text.replace(LEFT_IF, LEFT_NOTE + LEFT_IF)
    text = text.replace(RIGHT_IF, RIGHT_NOTE + RIGHT_IF)
    # the clamped values swap: 0 below the first coin becomes 4, 4 above the last becomes 0.
    # Each happens once after the notes are in, so anchor the whole clamp to be safe.
    once(text, LEFT_IF + '    {\n' + LEFT_OLD, 'index < 0 clamp body')
    once(text, RIGHT_IF + '    {\n' + RIGHT_OLD, 'index > 4 clamp body')
    text = text.replace(LEFT_IF + '    {\n' + LEFT_OLD, LEFT_IF + '    {\n' + LEFT_NEW)
    text = text.replace(RIGHT_IF + '    {\n' + RIGHT_OLD, RIGHT_IF + '    {\n' + RIGHT_NEW)
    once(text, STEP_SIG_LINE, '_fastTiltStep')
    once(text, STEP_BODY_OLD, '_fastTiltStep body')
    # the guard goes in front of the stock call; the opening and closing braces stay as they are
    text = text.replace(STEP_BODY_OLD, STEP_BODY_NEW)
    return text


def once(text, anchor, where):
    n = text.count(anchor)
    if n != 1:
        raise SystemExit(f'expected exactly one {anchor.strip()[:60]!r} ({where}), found {n}')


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
