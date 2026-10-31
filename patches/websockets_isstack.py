#!/usr/bin/env python3
"""G1-6: attach _isStack/_delStack to Websockets.prototype in /jci/gui/framework/js/Websockets.js.

Exactly two line edits; fail-closed if the stock text is not found exactly once each.
Usage: websockets_isstack.py <in Websockets.js> <out Websockets.js>
"""
import sys

EDITS = [
    ('function _isStack( jsonStr1, jsonStr2 )', 'Websockets.prototype._isStack = function( jsonStr1, jsonStr2 )'),
    ('function _delStack( jsonStr1, jsonStr2 )', 'Websockets.prototype._delStack = function( jsonStr1, jsonStr2 )'),
]

def patch(text):
    for old, new in EDITS:
        n = text.count(old)
        if n != 1:
            raise SystemExit(f'expected exactly one occurrence of {old!r}, found {n}')
        text = text.replace(old, new)
    return text

if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    data = open(src, 'rb').read().decode('latin-1')  # byte-preserving round trip
    open(dst, 'wb').write(patch(data).encode('latin-1'))
    print('patched 2 lines')
