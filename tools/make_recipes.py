#!/usr/bin/env python3
"""Write the car-side edit recipes (no OEM bytes inside): what car/smedit.awk and car/textedit.awk
apply on the car. Built from the same definitions as the host patchers, which stay as the oracle
(tests/recipe_test.sh requires byte-identical results).
Usage: make_recipes.py <out dir>
"""
import hashlib, json, os, sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'patches'))
import websockets_isstack as ws     # noqa: E402
import systemapp_hide_sources as sa  # noqa: E402
import opera_cache as oc            # noqa: E402
import uiasystem_no_radio as nr     # noqa: E402
import carplay_idle_wait as cp      # noqa: E402
import usbmgr_bounded_recovery as ub  # noqa: E402
import syslog_rules as sr           # noqa: E402
import gui_log_quiet as gl          # noqa: E402
import ui_transitions as ui
import radio_select as rs           # noqa: E402
import wl128x_fw as wf              # noqa: E402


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
            + '# disclaimer shows the logo: these edits leave each IntroAnimation line as it is, proving the lines copied below\n'
            + ''.join(row('line', '=' + intro_start, '=' + intro_end, ln, ln) for ln in intro)
            + row('line', '=' + sa.DISC_START.rstrip('\n'), '=' + sa.DISC_END.rstrip('\n'), sa.DISC_TMPL.rstrip('\n'),
                  (sa.DISC_NOTE + sa.INTRO_LINES).rstrip('\n')))


def opera_recipe():
    return '# G1-5 opera.ini [Cache] (car/textedit.awk)\n' + ''.join(row('line', '=[Cache]', '^[', o, n) for o, n in oc.EDITS)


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


def fw_recipe(name):
    edits, result = wf.IMAGES[name]
    return lambda: bin_recipe(f'item radio: the Wi-Fi firmware image "{name}" from the stock wl128x-fw-4-sr.bin '
                              '(patches/wl128x_fw.py)', [(o, a, b) for o, a, b in edits], wf.STOCK_MD5, result)


FW_IMAGES = wf.release_images()
RECIPES = {'phase1.sm': sm_recipe, 'websockets.txt': websockets_recipe, 'systemapp.txt': systemapp_recipe,
           'opera.txt': opera_recipe, 'stage1.txt': stage1_recipe, 'noradio.bin': noradio_recipe,
           'cpidle.bin': cpidle_recipe, 'usbquiet.bin': usbquiet_recipe, 'rules.txt': rules_recipe,
           'guilog.txt': guilog_recipe('Log.js'), 'logdefaults.txt': guilog_recipe('logDefaults.js'),
           'uiprobe-fw.txt': ui_recipe('GuiFramework.js'), 'uiprobe-trans.txt': ui_recipe('Transitions.js'),
           'aafade.txt': ui_recipe('TransitionsGen.js'),
           'startwifi.txt': radio_recipe('start_wifi.sh asks the selector before the stock wl12xx insertion',
                                         rs.WIFI_OLD, rs.WIFI_NEW),
           'checkconfig.txt': radio_recipe("check-config.sh leaves the witness of the boot's first calibration check",
                                           rs.CFG_OLD, rs.CFG_NEW),
           **{f'fw-{n}.bin': fw_recipe(n) for n in FW_IMAGES}}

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
        for name in FW_IMAGES:
            with open(os.path.join(out, f'fw-{name}.bin'), 'rb') as recipe:
                manifest.write(f'{name} {hashlib.md5(recipe.read()).hexdigest()}\n')
