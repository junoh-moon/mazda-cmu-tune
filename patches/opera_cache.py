#!/usr/bin/env python3
"""G1-5: raise the GUI browser's memory caches in /jci/opera/opera_home/opera.ini.

[Cache] Figure 8000 -> 16000 KB (decoded images), Document 1000 -> 2000 KB. Nothing else.
Fail-closed: the [Cache] section must hold exactly the stock values.
Usage: opera_cache.py <in opera.ini> <out opera.ini>
"""
import re, sys

EDITS = [('Figure=8000', 'Figure=16000'), ('Document=1000', 'Document=2000')]


def patch(text):
    m = re.search(r'(?m)^\[Cache\]\r?\n(?:(?!\[).*\r?\n?)*', text)
    if not m or len(re.findall(r'(?m)^\[Cache\]', text)) != 1:
        raise SystemExit('expected exactly one [Cache] section')
    sec = m.group(0)
    for old, new in EDITS:
        if len(re.findall(r'(?m)^' + re.escape(old) + r'\r?$', sec)) != 1:
            raise SystemExit(f'expected exactly one {old!r} line in [Cache]')
        sec = re.sub(r'(?m)^' + re.escape(old) + r'(?=\r?$)', new, sec)
    return text[:m.start()] + sec + text[m.end():]


if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    data = open(src, 'rb').read().decode('latin-1')
    open(dst, 'wb').write(patch(data).encode('latin-1'))
    print('opera cache: Figure 16000 KB, Document 2000 KB')
