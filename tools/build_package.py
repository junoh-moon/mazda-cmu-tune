#!/usr/bin/env python3
"""Build the cmu-tune USB folder: scripts, the car-side editors and their recipes. Nothing
OEM-derived goes into it; the car edits its own files (car/smedit.awk, car/textedit.awk).

Inputs (used only to prove the recipes; their results stay in <out>-oracle for the tests):
  --car-sm DIR     directory with the car's current sm.conf and sm_WCP.conf (vehicle export)
  --rootfs DIR     stock NA 74.00.324A root filesystem (Websockets.js, systemApp.js, opera.ini, stage_1.sh)
  --out DIR        output folder; becomes <USB root>/cmutune
  --arm-cc CC      ARM cross compiler for the Meters daemon (the pinned m3 toolchain's gcc, see
                   mazda-aa-dr docs/toolchain.md). Without it the package has no daemon binary and
                   tools/make_release_zip.py refuses it; host tests do not need it.
"""
import argparse, hashlib, json, os, re, shutil, subprocess, sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VERSION = '1.2.21'
sys.path.insert(0, os.path.join(REPO, 'patches'))
import zoom_video as zv
# Meters: the app folder is linked into the GUI apps directory (manifest kind "link")
METERS_LINK = ('meters', '/jci/gui/apps/_cmumeters', 'link', '/data_persist/cmu-tune/meters/gui/_cmumeters')

# xmvoice: the satellite radio's two voice plugins are renamed in place (manifest kind "hide",
# recipe column "<new name>:<md5 of the stock file>"). With the SiriusXM services off
# (profiles/phase1.json) each one asks the XM manager 20 times, 1 s apart, inside the voice
# service's start: about 40 s of its 45 s start limit, after which the unit would restart. The
# plugin loader takes every name that contains "vui_plugin_" and ".so", so the new name has no ".so".
HIDE = [('xmvoice', '/jci/vui/plugins/vui_plugin_satradio.so', 'vui_plugin_satradio.cmutune-off'),
        ('xmvoice', '/jci/vui/plugins/vui_plugin_xmaudio.so', 'vui_plugin_xmaudio.cmutune-off')]

# btfast (opt-in): one value of the stock settings service, changed by car/btfast-set.c (manifest kind
# "setting", recipe column "<stock value>:<our value>"). How long jciBCA waits for the phone's own
# Bluetooth connection before it connects itself, in ms. The two libraries are pinned in
# stock-md5.txt and checked on the car: the API the tool calls and the reader of the value.
SETTING = ('btfast', 'com/jci/blm/bca/incomingConnTimeout', 5000, 2000)
SETTING_PINS = {'/jci/lib/libjcisettings.so': '3913afb7286bec68cbee5cd2a67422e0',
                '/jci/bca/svcjcibca.so': 'bda99366c5d34290bbfae2d39831ccc0'}


def md5(path):
    return hashlib.md5(open(path, 'rb').read()).hexdigest()


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    if r.returncode:
        sys.stderr.write(r.stderr)
        raise SystemExit(f'failed: {" ".join(cmd)}')


TARGETS = [  # item, target, recipe kind, recipe, oracle (host patcher) output name
    ('phase1', '/jci/sm/sm.conf', 'sm', 'phase1.sm', 'sm.conf'),
    ('phase1', '/jci/sm/sm_WCP.conf', 'sm', 'phase1.sm', 'sm_WCP.conf'),
    ('phase1', '/jci/gui/framework/js/Websockets.js', 'text', 'websockets.txt', 'Websockets.js'),
    # G3-2: the knob wraps one step past the first/last item or coin, always on (patches/list2_wrap.py,
    # patches/mainmenu_wrap.py); held tilt still stops at the end
    ('phase1', '/jci/gui/common/controls/List2/js/List2Ctrl.js', 'text', 'list2wrap.txt', 'List2Ctrl.js'),
    ('phase1', '/jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js', 'text', 'mainmenuwrap.txt', 'MainMenuCtrl.js'),
    ('menus', '/jci/gui/apps/system/js/systemApp.js', 'text', 'systemapp.txt', 'systemApp.js'),
    ('cache', '/jci/opera/opera_home/opera.ini', 'text', 'opera.txt', 'opera.ini'),
    ('profiler', '/jci/scripts/stage_1.sh', 'text', 'stage1.txt', 'stage_1.sh'),
    # one instruction of a stock library (car/lib.sh bin_edit; patches/uiasystem_no_radio.py)
    ('noradio', '/jci/mmui/uia/libjciuiasystem.so', 'bin', 'noradio.bin', 'libjciuiasystem.so'),
    ('cpidle', '/jci/carplay/blmjcicarplay.so', 'bin', 'cpidle.bin', 'blmjcicarplay.so'),
    ('camwarn', '/jci/nativegui/svcjcinativegui.so', 'bin', 'camwarn.bin', 'svcjcinativegui.so'),
    # bounded root-hub recovery in the USB manager (patches/usbmgr_bounded_recovery.py)
    ('usbquiet', '/jci/usbmgr/svcjciusbmgr.so', 'bin', 'usbquiet.bin', 'svcjciusbmgr.so'),
    # rules at the end of the stock log pattern database (patches/syslog_rules.py)
    ('logquiet', '/etc/syslog-ng/rules/rules.xml', 'text', 'rules.txt', 'rules.xml'),
    # the GUI logger: per-app levels on the car too, the maintenance app at warn (patches/gui_log_quiet.py)
    ('logquiet', '/jci/gui/framework/js/Log.js', 'text', 'guilog.txt', 'Log.js'),
    ('logquiet', '/jci/gui/common/js/logDefaults.js', 'text', 'logdefaults.txt', 'logDefaults.js'),
    ('uiprobe', '/jci/gui/framework/js/GuiFramework.js', 'text', 'uiprobe-fw.txt', 'GuiFramework.js'),
    ('uiprobe', '/jci/gui/common/transitions/js/Transitions.js', 'text', 'uiprobe-trans.txt', 'Transitions.js'),
    ('uiprobe', '/jci/resources/TranLogo.ivf', 'trim', 'tranlogo.trim', 'TranLogo.ivf'),
    ('uiprobe', '/jci/resources/newLoopLogo.ivf', 'copy', 'looplogo.copy', 'newLoopLogo.ivf'),
    ('aafade', '/jci/gui/common/transitions/js/TransitionsGen.js', 'text', 'aafade.txt', 'TransitionsGen.js'),
    # the Wi-Fi start asks CMU TUNE's selector which wl12xx module to load (patches/radio_select.py)
    ('radio', '/jci/scripts/start_wifi.sh', 'text', 'startwifi.txt', 'start_wifi.sh'),
    ('radio', '/jci/scripts/check-config.sh', 'text', 'checkconfig.txt', 'check-config.sh'),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--car-sm', required=True)
    ap.add_argument('--rootfs', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--arm-cc')
    a = ap.parse_args()

    out = os.path.abspath(a.out)
    oracle = out + '-oracle'   # OEM-derived reference results for tests; never shipped
    for d in (out, oracle):
        if os.path.exists(d):
            shutil.rmtree(d)
    os.makedirs(oracle)
    py = [sys.executable, '-I']
    run(py + [os.path.join(REPO, 'tools/make_recipes.py'), os.path.join(out, 'recipes')])

    # oracle: the host patchers on this car's sm files and the stock rootfs
    src = {'sm.conf': os.path.join(a.car_sm, 'sm.conf'), 'sm_WCP.conf': os.path.join(a.car_sm, 'sm_WCP.conf'),
           'Websockets.js': os.path.join(a.rootfs, 'jci/gui/framework/js/Websockets.js'),
           'List2Ctrl.js': os.path.join(a.rootfs, 'jci/gui/common/controls/List2/js/List2Ctrl.js'),
           'MainMenuCtrl.js': os.path.join(a.rootfs, 'jci/gui/apps/system/controls/MainMenu/js/MainMenuCtrl.js'),
           'systemApp.js': os.path.join(a.rootfs, 'jci/gui/apps/system/js/systemApp.js'),
           'opera.ini': os.path.join(a.rootfs, 'jci/opera/opera_home/opera.ini'),
           'stage_1.sh': os.path.join(a.rootfs, 'jci/scripts/stage_1.sh'),
           'libjciuiasystem.so': os.path.join(a.rootfs, 'jci/mmui/uia/libjciuiasystem.so'),
           'blmjcicarplay.so': os.path.join(a.rootfs, 'jci/carplay/blmjcicarplay.so'),
           'svcjcinativegui.so': os.path.join(a.rootfs, 'jci/nativegui/svcjcinativegui.so'),
           'svcjciusbmgr.so': os.path.join(a.rootfs, 'jci/usbmgr/svcjciusbmgr.so'),
           'rules.xml': os.path.join(a.rootfs, 'etc/syslog-ng/rules/rules.xml'),
           'Log.js': os.path.join(a.rootfs, 'jci/gui/framework/js/Log.js'),
           'logDefaults.js': os.path.join(a.rootfs, 'jci/gui/common/js/logDefaults.js'),
           'start_wifi.sh': os.path.join(a.rootfs, 'jci/scripts/start_wifi.sh'),
           'check-config.sh': os.path.join(a.rootfs, 'jci/scripts/check-config.sh'),
           'TranLogo.ivf': os.path.join(a.rootfs, 'jci/resources/TranLogo.ivf'),
           'newLoopLogo.ivf': os.path.join(a.rootfs, 'jci/resources/newLoopLogo.ivf')}
    for name in ('sm.conf', 'sm_WCP.conf'):
        run(py + [os.path.join(REPO, 'tools/sm_optimize.py'), src[name], os.path.join(REPO, 'profiles/phase1.json'),
                  os.path.join(oracle, name)])
    run(py + [os.path.join(REPO, 'patches/websockets_isstack.py'), src['Websockets.js'], os.path.join(oracle, 'Websockets.js')])
    run(['node', os.path.join(REPO, 'tests/websockets_isstack_test.js'), src['Websockets.js'], os.path.join(oracle, 'Websockets.js')])
    run(py + [os.path.join(REPO, 'patches/systemapp_hide_sources.py'), src['systemApp.js'], os.path.join(oracle, 'systemApp.js')])
    run(['node', os.path.join(REPO, 'tests/systemapp_hide_sources_test.js'), src['systemApp.js'], os.path.join(oracle, 'systemApp.js')])
    run(py + [os.path.join(REPO, 'patches/list2_wrap.py'), src['List2Ctrl.js'], os.path.join(oracle, 'List2Ctrl.js')])
    run(['node', os.path.join(REPO, 'tests/list2_wrap_test.js'), src['List2Ctrl.js'], os.path.join(oracle, 'List2Ctrl.js'), a.rootfs])
    run(py + [os.path.join(REPO, 'patches/mainmenu_wrap.py'), src['MainMenuCtrl.js'], os.path.join(oracle, 'MainMenuCtrl.js')])
    run(['node', os.path.join(REPO, 'tests/mainmenu_wrap_test.js'), src['MainMenuCtrl.js'], os.path.join(oracle, 'MainMenuCtrl.js')])
    run(py + [os.path.join(REPO, 'patches/opera_cache.py'), src['opera.ini'], os.path.join(oracle, 'opera.ini')])
    shutil.copyfile(os.path.join(REPO, 'car/stage_1.sh'), os.path.join(oracle, 'stage_1.sh'))
    run(py + [os.path.join(REPO, 'patches/uiasystem_no_radio.py'), src['libjciuiasystem.so'], os.path.join(oracle, 'libjciuiasystem.so')])
    run(py + [os.path.join(REPO, 'patches/carplay_idle_wait.py'), src['blmjcicarplay.so'], os.path.join(oracle, 'blmjcicarplay.so')])
    run(py + [os.path.join(REPO, 'tests/camwarn_test.py'), src['svcjcinativegui.so']])
    run(py + [os.path.join(REPO, 'patches/camwarn.py'), src['svcjcinativegui.so'], os.path.join(oracle, 'svcjcinativegui.so')])
    run(py + [os.path.join(REPO, 'patches/usbmgr_bounded_recovery.py'), src['svcjciusbmgr.so'], os.path.join(oracle, 'svcjciusbmgr.so')])
    run(py + [os.path.join(REPO, 'patches/syslog_rules.py'), src['rules.xml'], os.path.join(oracle, 'rules.xml')])
    for name in ('Log.js', 'logDefaults.js'):
        run(py + [os.path.join(REPO, 'patches/gui_log_quiet.py'), name, src[name], os.path.join(oracle, name)])
    for item, target, kind, _, name in TARGETS:
        if item in ('uiprobe', 'aafade') and kind == 'text':
            src[name] = os.path.join(a.rootfs, target.lstrip('/'))
            run(py + [os.path.join(REPO, 'patches/ui_transitions.py'), src[name], os.path.join(oracle, name)])
    run(['node', os.path.join(REPO, 'tests/ui_transitions_test.js'), a.rootfs, oracle])
    run(['node', os.path.join(REPO, 'tests/zoom_hold_test.js'), os.path.join(oracle, 'GuiFramework.js')])
    # a real ES5 parse of the five generated GUI files (acorn inside node, hence --expose-internals)
    run(['node', '--expose-internals', os.path.join(REPO, 'tests/ui_es5_test.js'), a.rootfs, oracle])
    run(py + [os.path.join(REPO, 'patches/radio_select.py'), src['start_wifi.sh'], os.path.join(oracle, 'start_wifi.sh'),
              src['check-config.sh'], os.path.join(oracle, 'check-config.sh')])
    run(['node', os.path.join(REPO, 'tests/gui_log_quiet_test.js'), src['Log.js'], src['logDefaults.js'],
         os.path.join(oracle, 'Log.js'), os.path.join(oracle, 'logDefaults.js')])
    if md5(src['TranLogo.ivf']) != zv.TRAN_ORIG_MD5 or md5(src['newLoopLogo.ivf']) != zv.NEWLOOP_ORIG_MD5 or \
            md5(os.path.join(a.rootfs, 'jci/resources/LoopLogo.ivf')) != zv.LOOP_SRC_MD5:
        raise SystemExit('Zoom: the stock boot videos are not the pinned NA 74.00.324A files')
    with open(os.path.join(oracle, 'TranLogo.ivf'), 'wb') as f:
        f.write(open(src['TranLogo.ivf'], 'rb').read()[:zv.TRAN_SIZE])
    shutil.copyfile(os.path.join(a.rootfs, 'jci/resources/LoopLogo.ivf'), os.path.join(oracle, 'newLoopLogo.ivf'))
    if md5(os.path.join(oracle, 'TranLogo.ivf')) != zv.TRAN_NEW_MD5 or md5(os.path.join(oracle, 'newLoopLogo.ivf')) != zv.LOOP_SRC_MD5:
        raise SystemExit('Zoom: generated boot videos differ from the pinned results')

    # the car-side editors must reproduce the oracle byte for byte (also: tests/recipe_test.sh)
    for f in ('menu', 'lib.sh', 'profiler.sh', 'boot.sh', 'touch.sh', 'aatouch.sh', 'drivetouch.sh', 'radio-pick', 'smedit.awk', 'textedit.awk', 'legacy.txt'):
        shutil.copyfile(os.path.join(REPO, 'car', f), os.path.join(out, f))
        if not f.endswith(('.awk', '.txt')):
            run(['sh', '-n', os.path.join(out, f)])
    expected = []
    for item, target, kind, recipe, name in TARGETS:
        res = os.path.join(oracle, name + '.recipe-result')
        rec = os.path.join(out, 'recipes', recipe)
        if kind == 'bin':   # the car's own function, sourced from the packaged lib.sh
            r = subprocess.run(['sh', '-c', '. "$1" && bin_edit "$2" "$3" "$4" >&2', 'bin_edit', os.path.join(out, 'lib.sh'),
                                rec, src[name], res], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        elif kind == 'trim':
            r = subprocess.run(['sh', '-c', '. "$1" && trim_edit "$2" "$3" "$4" >&2', 'trim_edit', os.path.join(out, 'lib.sh'),
                                rec, src[name], res], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        elif kind == 'copy':
            r = subprocess.run(['sh', '-c', '. "$1" && copy_edit "$2" "$3" "$4" "$5" >&2', 'copy_edit', os.path.join(out, 'lib.sh'),
                                rec, src[name], res, a.rootfs], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        else:
            editor = os.path.join(out, 'smedit.awk' if kind == 'sm' else 'textedit.awk')
            args = [src[name], src[name]] if kind == 'sm' else [src[name]]
            with open(res, 'wb') as fh:
                r = subprocess.run(['awk', '-v', 'RECIPE=' + rec, '-f', editor] + args, stdout=fh, stderr=subprocess.PIPE)
        if r.returncode or not os.path.exists(res) or md5(res) != md5(os.path.join(oracle, name)):
            raise SystemExit(f'recipe {recipe} does not reproduce {name}: {r.stderr.decode()[:300]}')
        os.unlink(res)
        expected.append(f'{target} {md5(src[name])} {md5(os.path.join(oracle, name))} {name}')
    with open(os.path.join(oracle, 'expected.txt'), 'w') as e:
        e.write('# target original_md5 result_md5 oracle_file (this car / stock rootfs)\n' + '\n'.join(expected) + '\n')

    # the stock md5 of the two G3-2 wrap targets, shipped for the car-side state check (lib.sh
    # stock_hash): an unrecorded file that is not the stock original is another tool's and refused
    with open(os.path.join(out, 'stock-md5.txt'), 'w') as s:
        s.write('# target stock_md5 (this car / stock rootfs)\n')
        for item, target, kind, recipe, name in TARGETS:
            if recipe in ('list2wrap.txt', 'mainmenuwrap.txt') or kind in ('trim', 'copy'):
                s.write(f'{target} {md5(src[name])}\n')
        for target, pin in SETTING_PINS.items():
            if md5(os.path.join(a.rootfs, target.lstrip('/'))) != pin:
                raise SystemExit(f'{target} is not the pinned stock file (item btfast)')
            s.write(f'{target} {pin}\n')

    with open(os.path.join(out, 'manifest.txt'), 'w') as m:
        m.write('# item target recipe_kind recipe (edited on the car; nothing OEM-derived is shipped)\n')
        for item, target, kind, recipe, _ in TARGETS:
            m.write(f'{item} {target} {kind} {recipe}\n')
        m.write(' '.join(METERS_LINK) + '\n')
        m.write('{} {} setting {}:{}\n'.format(*SETTING))
        off = [s for g in json.load(open(os.path.join(REPO, 'profiles/phase1.json')))['groups'] for s in g['disable']]
        if 'jciXMMGR' not in off:
            raise SystemExit('xmvoice hides the XM voice plugins, but the profile keeps jciXMMGR on')
        for item, target, new in HIDE:
            if '.so' in new or '/' in new or ':' in new:
                raise SystemExit(f'bad hidden name {new!r}: the plugin loader would still take it')
            m.write(f'{item} {target} hide {new}:{md5(os.path.join(a.rootfs, target.lstrip("/")))}\n')

    # item radio: the diagnostic wl12xx.ko as a recipe the car runs on its own stock module
    # (patches/wl12xx_diag.py); our code assembled with the pinned toolchain. The copy itself goes
    # only to the oracle (tests); the car-side grow_edit must make the same bytes.
    if a.arm_cc:
        sys.path.insert(0, os.path.join(REPO, 'patches'))
        import wl12xx_diag
        obj = os.path.join(oracle, 'wl12xx_diag.o')
        run([a.arm_cc, '-c', os.path.join(REPO, 'patches/wl12xx_diag.s'), '-o', obj])
        mod = os.path.join(a.rootfs, 'lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko')
        ops, blob, result = wl12xx_diag.build(open(mod, 'rb').read(), open(obj, 'rb').read())
        stock = open(mod, 'rb').read()
        with open(os.path.join(out, 'recipes/wl12xx-diag.grow'), 'w') as f:
            f.write(wl12xx_diag.recipe(ops, stock, blob, result))
        with open(os.path.join(out, 'recipes/wl12xx-diag.ours'), 'wb') as f:
            f.write(blob)
        with open(os.path.join(oracle, 'wl12xx-diag.ko'), 'wb') as f:
            f.write(result)
        res = os.path.join(oracle, 'wl12xx-diag.recipe-result')
        r = subprocess.run(['sh', '-c', '. "$1" && grow_edit "$2" "$3" "$4" "$5" >&2', 'grow_edit', os.path.join(out, 'lib.sh'),
                            os.path.join(out, 'recipes/wl12xx-diag.grow'), os.path.join(out, 'recipes/wl12xx-diag.ours'),
                            mod, res], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if r.returncode or md5(res) != hashlib.md5(result).hexdigest():
            raise SystemExit(f'grow_edit does not reproduce the diagnostic module: {r.stderr.decode()[:300]}')
        os.unlink(res)
    else:
        print('WARNING: no --arm-cc: package without the diagnostic Wi-Fi module recipe (not releasable)')

    fwsrc = os.path.join(a.rootfs, 'lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin')
    with open(os.path.join(out, 'recipes/fw-images.txt')) as manifest:
        if manifest.read() != f'stock {md5(fwsrc)}\n':
            raise SystemExit('the stock Wi-Fi firmware is not the pinned one')

    # Meters: GUI files as they are, the daemon built for the CMU (glibc 2.11, ARMv7 softfp)
    shutil.copytree(os.path.join(REPO, 'meters/gui'), os.path.join(out, 'meters/gui'))
    if a.arm_cc:
        native = os.path.join(out, 'radio-native')
        run([a.arm_cc, '-std=gnu99', '-O2', '-Wall', '-Wextra', '-Werror', '-s', '-o', native,
             *[os.path.join(REPO, 'car/radio', name) for name in ('pick.c', 'operation.c', 'md5.c')]])
        with open(native + '.md5', 'w') as f:
            f.write(md5(native) + '\n')
        exe = os.path.join(out, 'meters/cmumetersd')
        run([a.arm_cc, '-std=gnu99', '-O2', '-Wall', '-Wextra', '-Werror', '-o', exe,
             os.path.join(REPO, 'meters/daemon/cmumetersd.c'), '-lm', '-lrt'])
        setter = os.path.join(out, 'btfast-set')
        run([a.arm_cc, '-std=gnu99', '-O2', '-Wall', '-Wextra', '-Werror', '-s', f'-DKEY="{SETTING[1]}"', f'-DSTOCK={SETTING[2]}u',
             f'-DOURS={SETTING[3]}u', '-o', setter, os.path.join(REPO, 'car/btfast-set.c'),
             # the stock library it opens uses threads: libpthread from the start
             '-Wl,--no-as-needed', '-ldl', '-lpthread'])
        with open(setter + '.md5', 'w') as f:
            f.write(md5(setter) + '\n')
        for program in (native, exe, setter):
            info = subprocess.run(['readelf', '-hAlWd', program], capture_output=True, text=True, check=True).stdout
            if 'Machine:' not in info or not re.search(r'Machine:\s+ARM\b', info) or '/lib/ld-linux.so.3' not in info:
                raise SystemExit(f'incompatible ARM executable: {program}')
            if program == native and set(re.findall(r'NEEDED.*?\[(.*?)\]', info)) != {'libc.so.6'}:
                raise SystemExit('native radio worker requires a library outside the stock libc')
            if program == setter and set(re.findall(r'NEEDED.*?\[(.*?)\]', info)) != {'libdl.so.2', 'libpthread.so.0', 'libc.so.6'}:
                raise SystemExit('btfast-set requires an unexpected library')
            syms = subprocess.run(['readelf', '-sW', '--dyn-syms', program], capture_output=True, text=True, check=True).stdout
            newest = max((tuple(int(x) for x in v.split('.')) for v in re.findall(r'@GLIBC_([0-9.]+)', syms)), default=(0,))
            if newest > (2, 11):
                raise SystemExit(f'{program} needs GLIBC {newest}; the CMU has 2.11')
        os.chmod(exe, 0o755)
    else:
        print('WARNING: no --arm-cc: package without the Meters daemon (not releasable)')
    # release_build.py sets CMUTUNE_BUILD_VERSION=<VERSION>-dev.1 for a build from a dirty tree:
    # the car records it, and car/touch.sh ver_lt ranks it below <VERSION>, so the release replaces it
    built = os.environ.get('CMUTUNE_BUILD_VERSION', VERSION)
    if built != VERSION and not re.fullmatch(re.escape(VERSION) + r'-dev\.[0-9]{1,9}', built):
        raise SystemExit(f'CMUTUNE_BUILD_VERSION {built!r} is not {VERSION}-dev.N')
    with open(os.path.join(out, 'version.txt'), 'w') as v:
        v.write(built + '\n')
    for line in expected:
        print(line)
    print('built', out, '(oracle:', oracle + ')')


if __name__ == '__main__':
    main()
