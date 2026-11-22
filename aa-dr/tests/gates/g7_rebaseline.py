#!/usr/bin/env python3
"""G7 rebaseline on the stock-BusyBox replica (see emu.py), with an EMPTY
fixture prefix: the installed tools/rebaseline.sh runs exactly as on the CMU
(real mount-path resolution and the remount lock; host fixtures skip both).

  python3 tests/gates/g7_rebaseline.py --bundle ZIP|DIR [--bt-stock]

Menu 1, a product boot, then: --check (read-only), a no-op register, another
tool's edit of /jci/sm/sm.conf, a changed register (result=done, the next boot
is a complete product with the new file), --check again. With a bundle that
carries waa_arm.sh and --bt-stock (the pinned stock Bluetooth pair copied into
the replica so menu 1 prepares the optional wireless candidate): menu 1 turns
wireless on (owner 2026-11-22); the no-op and the changed register keep it on
(owner decision 2026-11-21: on until TURN OFF or menu 4); the changed one
rebuilds the candidate from the edited template; the probation start after it
and the one after that are wireless with the edited file. Before the rebaseline.sh fix (validation/WAA_INSTALLER_UNIT2_2026-11-18.md)
the changed register failed here with 'Cannot resolve directory: enabled'.
Exit 0 pass, 1 fail, 77 skip."""
import argparse
import os
from pathlib import Path
import shutil
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import emu  # noqa: E402

TOOL = '/data_persist/mx5-aa-dr/tools/rebaseline.sh'
WAA_TOKEN = '/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so'


def last_line(screen):
    lines = [x for x in screen.splitlines() if x.strip()]
    return lines[-1] if lines else ''


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--bundle', default=os.environ.get('MX5DR_GATE_CANDIDATE'))
    ap.add_argument('--libpatch', default=os.environ.get('MX5DR_LIBPATCH_DIR'))
    ap.add_argument('--bt-stock', action='store_true', help='copy the pinned stock Bluetooth pair into the replica')
    a = ap.parse_args()
    if not a.bundle:
        emu.skip('--bundle (or MX5DR_GATE_CANDIDATE) is required')
    stock, proot, qemu, work = emu.environment()
    bundle = emu.unpack(a.bundle, work / 'g7rb-bundle')
    r = emu.Replica(work, 'g7-rebaseline', stock, proot, qemu)
    r.build(bundle, a.libpatch)
    if a.bt_stock:
        for name in ('jci/bds/BdsConfiguration.xml', 'jci/bds/bds'):
            (r.root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(stock / name, r.root / name)
    waa = a.bt_stock and (bundle / 'waa_arm.sh').is_file()
    g = r.base / 'guard'

    def arm(tag):
        rc, screen = r.guest(['/bin/sh', '/tmp/mnt/sda1/waa_arm.sh'], label=f'waa_arm.sh ({tag})')
        r.check(f'{tag}: wireless turned on', rc == 0 and (g / 'waa-on').is_file(), last_line(screen))

    r.emit('\n#### 1. Install and one product boot')
    rc, screen = r.menu('1\n0\n', 'menu 1 install')
    r.check('install rc 0', rc == 0, f'rc={rc}')
    if waa:
        r.check('wireless candidate prepared and turned on by menu 1', (g / 'normal.waa.trial').is_file() and
                'Wireless AA (optional) prepared and turned on' in screen and (g / 'waa-on').is_file())
    chosen = r.autostart_boot('product boot')
    r.check('product boot selected', r.trial_complete(chosen), chosen)

    r.emit('\n#### 2. --check and a no-op register')
    if waa:
        arm('before --check')
    rc, screen = r.guest(['/bin/sh', TOOL, '--check'], label='rebaseline --check')
    r.check('--check: result=match rc 0', rc == 0 and last_line(screen) == 'result=match', last_line(screen))
    if waa:
        r.check('--check is read-only: wireless still on', (g / 'waa-on').is_file())
    rc, screen = r.guest(['/bin/sh', TOOL], label='rebaseline (no-op register)')
    r.check('no-op register: result=done rc 0', rc == 0 and last_line(screen) == 'result=done', last_line(screen))
    if waa:
        r.check('no-op register kept wireless on and the candidate',
                (g / 'waa-on').is_file() and (g / 'normal.waa.trial').is_file())

    r.emit("\n#### 3. Another tool edits /jci/sm/sm.conf; register again")
    sm = r.root / 'jci/sm/sm.conf'
    sm.write_bytes(sm.read_bytes() + b'<!-- another tool: service trimmed -->\n')
    rc, screen = r.guest(['/bin/sh', TOOL, '--check'], label='rebaseline --check after the edit')
    r.check('--check sees the edit', rc == 4 and last_line(screen).startswith('result=mismatch:baseline_edited'),
            last_line(screen))
    rc, screen = r.guest(['/bin/sh', TOOL], label='rebaseline (changed register)')
    r.check('changed register on the stock shell: result=done rc 0', rc == 0 and last_line(screen) == 'result=done',
            last_line(screen))
    r.check('no mount-path error', 'Cannot resolve directory' not in screen)
    if waa:
        cand = (g / 'normal.waa.trial').read_text(errors='replace') if (g / 'normal.waa.trial').is_file() else ''
        r.check('changed register kept wireless on and rebuilt the candidate from the edited template',
                (g / 'waa-on').is_file() and 'another tool: service trimmed' in cand and WAA_TOKEN in cand)
    rc, screen = r.guest(['/bin/sh', TOOL, '--check'], label='rebaseline --check after register')
    r.check('--check: match after register', rc == 0 and last_line(screen) == 'result=match', last_line(screen))
    for n in (1, 2):
        chosen = r.autostart_boot(f'boot {n} after register')
        text = (r.root / chosen.lstrip('/')).read_text(errors='replace') if r.selected(chosen) else ''
        wireless = waa                # the probation start is wireless too (owner 2026-11-22)
        r.check(f'boot {n}: complete product with the edited file, ' + ('wireless' if wireless else 'not wireless'),
                r.trial_complete(chosen) and 'another tool: service trimmed' in text and
                (WAA_TOKEN in text) == wireless, chosen)
    return r.summary('G7 rebaseline')


if __name__ == '__main__':
    sys.exit(main())
