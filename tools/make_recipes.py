#!/usr/bin/env python3
"""Write the car-side edit recipes (no OEM bytes inside): what car/smedit.awk and car/textedit.awk
apply on the car. Built from the same definitions as the host patchers, which stay as the oracle
(tests/recipe_test.sh requires byte-identical results).
Usage: make_recipes.py <out dir>
"""
import json, os, sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'patches'))
import websockets_isstack as ws     # noqa: E402
import systemapp_hide_sources as sa  # noqa: E402
import opera_cache as oc            # noqa: E402
import uiasystem_no_radio as nr     # noqa: E402
import carplay_idle_wait as cp      # noqa: E402
import camwarn                     # noqa: E402
import usbmgr_bounded_recovery as ub  # noqa: E402
import syslog_rules as sr           # noqa: E402
import gui_log_quiet as gl          # noqa: E402
import ui_transitions as ui
import radio_select as rs           # noqa: E402
import wl128x_fw as wf              # noqa: E402
import list2_wrap as lw             # noqa: E402
import mainmenu_wrap as mw          # noqa: E402
import zoom_video as zv             # noqa: E402


def esc(s):
    return s.replace('\\', '\\\\').replace('\n', '\\n').replace('\t', '\\t')


def row(op, start, end, old, new):
    return '\t'.join([op, esc(start), end, esc(old), esc(new)]) + '\n'


def sm_recipe():
    p = json.load(open(os.path.join(REPO, 'profiles/phase1.json'), encoding='utf-8'))
    out = [f'# {p["name"]}: services phase 1 does not start (car/smedit.awk)\n']
    for g in p['groups']:
        out += [f'disable {s}\n' for s in g['disable']]
        out += [f'redirect {a} {b}\n' for a, b in g.get('redirect_dependents', {}).items()]
    return ''.join(out)


def websockets_recipe():
    return '# G1-6 Websockets.js (car/textedit.awk)\n' + ''.join(row('sub', '-', '-', o, n) for o, n in ws.EDITS)


def systemapp_recipe():
    first = sa.DISC_LINE.rstrip('\n')
    intro_start, intro_end = sa.INTRO_START.rstrip('\n'), sa.INTRO_END.rstrip('\n')
    intro = sa.INTRO_LINES.rstrip('\n').split('\n')
    return ('# hidden sources, disclaimer timer, the Meters hook loader and the disclaimer as logo screen in systemApp.js (car/textedit.awk)\n'
            + row('line', '=' + sa.DISC_FIRST, '^};', first, '        this._disclaimerTime.remaining = 0;  // cmu-tune (was 3500)')
            + row('line', '=' + sa.DISC_RETRY, '^};', first, '        this._disclaimerTime.remaining = 1000;  // cmu-tune (was 3500)')
            + row('line', '=' + sa.FUNC, '^};', sa.LOOP.rstrip('\n'), (sa.DECL + sa.LOOP).rstrip('\n'))
            + row('line', '=' + sa.FUNC, '^};', sa.COND.rstrip('\n'), sa.NEW_COND.rstrip('\n'))
            + row('line', '=' + sa.APPS_FUNC, '^};', sa.APPS_LINE.rstrip('\n'), (sa.APPS_LINE + sa.APPS_HOOK).rstrip('\n'))
            + row('line', '=' + sa.APPS_BUILD, '^};', sa.APPS_VISIBLE, sa.SKIP_TRAFFIC + '\n' + sa.APPS_VISIBLE)
            + '# disclaimer shows the logo: these edits leave each IntroAnimation line as it is, proving the lines copied below\n'
            + ''.join(row('line', '=' + intro_start, '=' + intro_end, ln, ln) for ln in intro)
            + row('line', '=' + sa.DISC_START.rstrip('\n'), '=' + sa.DISC_END.rstrip('\n'), sa.DISC_TMPL.rstrip('\n'),
                  (sa.DISC_NOTE + sa.INTRO_LINES).rstrip('\n')))


def opera_recipe():
    return '# G1-5 opera.ini [Cache] (car/textedit.awk)\n' + ''.join(row('line', '=[Cache]', '^[', o, n) for o, n in oc.EDITS)


def list2wrap_recipe():
    # the two knob calls of each tilt handler are identical lines: the first goes in a region
    # bounded by the unique comments around it, the second is then the only one left in the file.
    # The _handleMCDown/_handleMCUp entry rows are region-bounded because a bare `{` line is not
    # unique in the file; the down and up letter-index comments differ in indent, so each bounds
    # its own handler. The release rows replace the whole `this._tiltHoldIntervalId = null;`
    # line inside the release case (the same line also exists in the start case, hence the region).
    # The calls pages are grown off the file's last line, the framework registration (unique).
    return ('# G3-2 the knob wraps on List2 lists: one step past the first/last enabled item goes to\n'
            '# the other end and the list jumps with it; a tilt press defers its wrap to the release,\n'
            '# a hold past the stock threshold keeps the end, a wrap target that is not loaded yet\n'
            '# is asked for its data instead, and a phone calls tab loads its empty rows page by page\n'
            '# from the first unloaded one (car/textedit.awk)\n'
            + row('line', '-', '-', lw.SHOW_SIG, lw.SHOW_SIG_NEW)
            + row('line', '=' + lw.DOWN_ANCHOR.rstrip('\n'), '^};', lw.DOWN_ANCHOR.rstrip('\n'),
                  (lw.DOWN_ANCHOR + lw.DOWN_BLOCK).rstrip('\n'))
            + row('line', '=' + lw.UP_ANCHOR.rstrip('\n'), '^};', lw.UP_ANCHOR.rstrip('\n'),
                  (lw.UP_ANCHOR + lw.UP_BLOCK).rstrip('\n'))
            + row('line', '-', '-', lw.DOWN_SIG, lw.DOWN_SIG_NEW)
            + row('line', '=' + lw.DOWN_SIG_NEW, '=' + lw.DOWN_ENTRY_END.rstrip('\n'),
                  '{', ('{\n' + lw.DOWN_ENTRY).rstrip('\n'))
            + row('line', '=' + lw.DOWN_FIRST_FREE.rstrip('\n'), '=' + lw.DOWN_AT_END.rstrip('\n'),
                  lw.DOWN_CALLS.rstrip('\n'), lw.DOWN_CALLS_NEW.rstrip('\n'))
            + row('line', '-', '-', lw.DOWN_CALLS.rstrip('\n'), lw.DOWN_CALLS_NEW.rstrip('\n'))
            + row('line', '-', '-', lw.UP_SIG, lw.UP_SIG_NEW)
            + row('line', '=' + lw.UP_SIG_NEW, '=' + lw.UP_ENTRY_END.rstrip('\n'),
                  '{', ('{\n' + lw.UP_ENTRY).rstrip('\n'))
            + row('line', '=' + lw.UP_FIRST_FREE.rstrip('\n'), '=' + lw.UP_AT_BEGIN.rstrip('\n'),
                  lw.UP_CALLS.rstrip('\n'), lw.UP_CALLS_NEW.rstrip('\n'))
            + row('line', '-', '-', lw.UP_CALLS.rstrip('\n'), lw.UP_CALLS_NEW.rstrip('\n'))
            + row('line', '-', '-', lw.FIRST_DOWN.rstrip('\n'), lw.FIRST_DOWN_NEW.rstrip('\n'))
            + row('line', '-', '-', lw.INTERVAL_DOWN.rstrip('\n'), lw.INTERVAL_DOWN_NEW.rstrip('\n'))
            + row('line', '-', '-', lw.FIRST_UP.rstrip('\n'), lw.FIRST_UP_NEW.rstrip('\n'))
            + row('line', '-', '-', lw.INTERVAL_UP.rstrip('\n'), lw.INTERVAL_UP_NEW.rstrip('\n'))
            + row('line', '=' + lw.REL_DOWN_START.rstrip('\n'), '=' + lw.REL_END.rstrip('\n'),
                  lw.REL_CLEAR.rstrip('\n'), lw.REL_PERFORM_DOWN.rstrip('\n'))
            + row('line', '=' + lw.REL_UP_START.rstrip('\n'), '=' + lw.REL_END.rstrip('\n'),
                  lw.REL_CLEAR.rstrip('\n'), lw.REL_PERFORM_UP.rstrip('\n'))
            + row('line', '-', '-', lw.REGISTER_LINE.rstrip('\n'),
                  (lw.REGISTER_LINE + lw.CALLS_PAGE).rstrip('\n')))


def mainmenuwrap_recipe():
    # the clamps of _offsetFocus become the wrap (a tilt press defers it: _lastControllerStartEvent
    # is its direction only while a press is open). After the left clamp swaps 0 for 4 the right
    # row is still bounded by its own `if (index > 4)` (the swapped line is indented deeper).
    # The release rows replace the `this._cancelFastTilt();` line inside each release case (the
    # same line exists in _startTiltHoldTimer and in _cancelFastTilt, hence the region).
    return ('# G3-2 the knob wraps on the main menu coins: one turn past the first/last coin goes to\n'
            '# the other end; a tilt press at an end defers its wrap to the release, a hold past the\n'
            '# stock tiltHoldTime keeps the end, and held fast tilt still stops at the ends\n'
            '# (car/textedit.awk)\n'
            + row('line', '=' + mw.LEFT_IF.rstrip('\n'), '=' + mw.RIGHT_IF.rstrip('\n'),
                  mw.LEFT_OLD.rstrip('\n'), mw.LEFT_NEW.rstrip('\n'))
            + row('line', '=' + mw.RIGHT_IF.rstrip('\n'), '=' + mw.STEP_KEEP_LINE.rstrip('\n'),
                  mw.RIGHT_OLD.rstrip('\n'), mw.RIGHT_NEW.rstrip('\n'))
            + row('line', '=' + mw.STEP_SIG_LINE, '^};', mw.STEP_OFFSET_LINE,
                  (mw.STEP_GUARD_LINES + '\n' + mw.STEP_OFFSET_LINE).rstrip('\n'))
            + row('line', '=' + mw.LEFT_REL_CASE.rstrip('\n'), '^' + mw.REL_LAST_LINE.rstrip('\n'),
                  mw.REL_LINE.rstrip('\n'), mw.LEFT_REL_NEW.rstrip('\n'))
            + row('line', '=' + mw.RIGHT_REL_CASE.rstrip('\n'), '^' + mw.REL_LAST_LINE.rstrip('\n'),
                  mw.REL_LINE.rstrip('\n'), mw.RIGHT_REL_NEW.rstrip('\n')))


def trlogo_recipe():
    return ('# item uiprobe Zoom: 1 s intro video from the stock 5 s TranLogo.ivf (car/lib.sh trim_edit)\n'
            f'size {zv.TRAN_SIZE}\n'
            f'md5 {zv.TRAN_ORIG_MD5} {zv.TRAN_NEW_MD5}\n')


def looplogo_recipe():
    return ('# item uiprobe Zoom: plain logo from the stock LoopLogo.ivf (car/lib.sh copy_edit)\n'
            f'source {zv.LOOP_SRC}\n'
            f'md5 {zv.NEWLOOP_ORIG_MD5} {zv.LOOP_SRC_MD5}\n')


def stage1_recipe():
    ours = open(os.path.join(REPO, 'car/stage_1.sh'), encoding='utf-8').read()
    # stock stage_1.sh is exactly "#!/bin/sh" and one empty line; anything else is refused
    assert ours.startswith('#!/bin/sh\n') and ours.endswith('\n')
    return ('# profiler hook in /jci/scripts/stage_1.sh (car/textedit.awk)\n'
            + row('file', '-', '-', '#!/bin/sh\n', ours[:-1]))


def rules_recipe():
    return ('# item logquiet: CMU TUNE rules at the end of the stock log pattern database (car/textedit.awk)\n'
            + ''.join(row('line', '-', '-', o, n) for o, n in sr.EDITS))


def guilog_recipe(name):
    return lambda: (f'# item logquiet: {name}, the maintenance app\'s Info lines (car/textedit.awk)\n'
                    + ''.join(row('line', '-', '-', o, n) for o, n in gl.EDITS[name]))


def ui_recipe(name):
    return lambda: (f'# CMU TUNE UI: {name} (car/textedit.awk)\n' + ''.join(
        row('line', '=' + ui.ROUTE if old == ui.QUEUE else '-', '^}' if old == ui.QUEUE else '-', old, new)
        for old, new in ui.EDITS[name]))


def radio_recipe(name, old, new):
    return lambda: (f'# item radio: {name} (car/textedit.awk; patches/radio_select.py)\n' + row('line', '-', '-', old, new))


def bin_recipe(title, edits, stock_md5, new_md5):
    """car/lib.sh bin_edit: one "<offset> <old hex> <new hex>" line per place, then the two md5s."""
    return (f'# {title} (car/lib.sh bin_edit)\n# offset, old bytes, new bytes; then md5 of the stock file and of the result\n'
            + ''.join(f'{off} {old} {new}\n' for off, old, new in edits) + f'md5 {stock_md5} {new_md5}\n')


def noradio_recipe():
    return bin_recipe('no radio auto-play: one instruction of libjciuiasystem.so',
                      [(nr.OFFSET, nr.OLD, nr.NEW)], nr.STOCK_MD5, nr.NEW_MD5)


def cpidle_recipe():
    return bin_recipe('CarPlay idle wait: two instructions of blmjcicarplay.so', cp.EDITS, cp.STOCK_MD5, cp.NEW_MD5)


def usbquiet_recipe():
    return bin_recipe('bounded root-hub recovery: three tries, then one line, in svcjciusbmgr.so', ub.EDITS, ub.STOCK_MD5, ub.NEW_MD5)


def camwarn_recipe():
    return bin_recipe('rear camera caution banner', camwarn.EDITS, camwarn.STOCK_MD5, camwarn.NEW_MD5)


RECIPES = {'phase1.sm': sm_recipe, 'websockets.txt': websockets_recipe, 'systemapp.txt': systemapp_recipe,
           'opera.txt': opera_recipe, 'stage1.txt': stage1_recipe, 'noradio.bin': noradio_recipe,
           'cpidle.bin': cpidle_recipe, 'usbquiet.bin': usbquiet_recipe, 'rules.txt': rules_recipe,
           'camwarn.bin': camwarn_recipe,
           'guilog.txt': guilog_recipe('Log.js'), 'logdefaults.txt': guilog_recipe('logDefaults.js'),
           'uiprobe-fw.txt': ui_recipe('GuiFramework.js'), 'uiprobe-trans.txt': ui_recipe('Transitions.js'),
           'aafade.txt': ui_recipe('TransitionsGen.js'),
           'startwifi.txt': radio_recipe('start_wifi.sh asks the selector before the stock wl12xx insertion',
                                         rs.WIFI_OLD, rs.WIFI_NEW),
           'checkconfig.txt': radio_recipe("check-config.sh leaves the witness of the boot's first calibration check",
                                           rs.CFG_OLD, rs.CFG_NEW),
           'list2wrap.txt': list2wrap_recipe, 'mainmenuwrap.txt': mainmenuwrap_recipe,
           'tranlogo.trim': trlogo_recipe, 'looplogo.copy': looplogo_recipe}

if __name__ == '__main__':
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, fn in RECIPES.items():
        with open(os.path.join(out, name), 'w', encoding='utf-8', newline='') as f:
            f.write(fn())
        print('recipe', name)
    # The ZIP replaces this file even on a USB that still has older recipes.
    with open(os.path.join(out, 'fw-images.txt'), 'w', encoding='ascii', newline='') as manifest:
        manifest.write(f'stock {wf.STOCK_MD5}\n')
