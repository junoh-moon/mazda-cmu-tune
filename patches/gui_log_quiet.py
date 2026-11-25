#!/usr/bin/env python3
"""Item logquiet, GUI side: the maintenance app's once-per-second Info lines stop, every other app logs as before.

On the car only "__global__" gates a GUI log line (/jci/gui/framework/js/Log.js checks the per-app level
only while guiConfig.pcLogging is set, which the car's GuiConfig.js leaves false). Two exact lines:
  Log.js          the per-app level is checked on the car too
  logDefaults.js  "schedmaint" (the maintenance reminder app, schedmaintApp.js) at warn
Every other app listed there is at info, and an app not listed defaults to info (Log.js), so their Info
lines (Meters' included) pass as before (tests/gui_log_quiet_test.js runs the real stock Log.js).
Usage: gui_log_quiet.py Log.js|logDefaults.js <in> <out>
"""
import sys

EDITS = {
    'Log.js': [('    if (guiConfig.pcLogging && permisLevel > level)',
                '    if (permisLevel > level)   // cmu-tune: the per-app level on the car too (was: guiConfig.pcLogging && ...)')],
    'logDefaults.js': [('    "common" : "info"',
                        '    "common" : "info",\n    "schedmaint" : "warn"   // cmu-tune: its once-per-second Info lines')],
}


def patch(name, text):
    for old, new in EDITS[name]:
        if text.split('\n').count(old) != 1:
            raise SystemExit(f'{name}: expected exactly one {old!r} line')
        text = text.replace('\n' + old + '\n', '\n' + new + '\n')
    return text


if __name__ == '__main__':
    name, src, dst = sys.argv[1:4]
    open(dst, 'wb').write(patch(name, open(src, 'rb').read().decode('latin-1')).encode('latin-1'))
    print(f'gui log: {name} edited')
