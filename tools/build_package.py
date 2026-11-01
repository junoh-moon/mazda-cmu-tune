#!/usr/bin/env python3
"""Build the cmu-tune USB folder (private: payloads are OEM-derived, never publish).

Inputs:
  --car-sm DIR     directory with the car's current sm.conf and sm_WCP.conf (vehicle export)
  --rootfs DIR     stock NA 74.00.324A root filesystem (Websockets.js, systemApp.js, opera.ini, stage_1.sh)
  --out DIR        output folder; becomes <USB root>/cmutune
Every payload is regenerated and validated here; the car only compares md5 values and swaps files.
"""
import argparse, hashlib, os, shutil, subprocess, sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VERSION = '0.3.0'


def md5(path):
    return hashlib.md5(open(path, 'rb').read()).hexdigest()


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    if r.returncode:
        sys.stderr.write(r.stderr)
        raise SystemExit(f'failed: {" ".join(cmd)}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--car-sm', required=True)
    ap.add_argument('--rootfs', required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()

    out = os.path.abspath(a.out)
    if os.path.exists(out):
        shutil.rmtree(out)
    pay = os.path.join(out, 'payload')
    os.makedirs(pay)

    rows = []  # item, target, orig md5, new md5, payload name
    py = [sys.executable, '-I']
    for name in ('sm.conf', 'sm_WCP.conf'):
        src = os.path.join(a.car_sm, name)
        dst = os.path.join(pay, name)
        run(py + [os.path.join(REPO, 'tools/sm_optimize.py'), src, os.path.join(REPO, 'profiles/phase1.json'), dst])
        rows.append(('phase1', f'/jci/sm/{name}', md5(src), md5(dst), name))

    ws_src = os.path.join(a.rootfs, 'jci/gui/framework/js/Websockets.js')
    ws_dst = os.path.join(pay, 'Websockets.js')
    run(py + [os.path.join(REPO, 'patches/websockets_isstack.py'), ws_src, ws_dst])
    run(['node', os.path.join(REPO, 'tests/websockets_isstack_test.js'), ws_src, ws_dst])
    rows.append(('phase1', '/jci/gui/framework/js/Websockets.js', md5(ws_src), md5(ws_dst), 'Websockets.js'))

    # optional item: hidden entertainment entries (never blocks phase 1, see car/menu menus_on)
    sa_src = os.path.join(a.rootfs, 'jci/gui/apps/system/js/systemApp.js')
    sa_dst = os.path.join(pay, 'systemApp.js')
    run(py + [os.path.join(REPO, 'patches/systemapp_hide_sources.py'), sa_src, sa_dst])
    run(['node', os.path.join(REPO, 'tests/systemapp_hide_sources_test.js'), sa_src, sa_dst])
    rows.append(('menus', '/jci/gui/apps/system/js/systemApp.js', md5(sa_src), md5(sa_dst), 'systemApp.js'))

    # optional item: larger Opera memory caches (G1-5)
    oc_src = os.path.join(a.rootfs, 'jci/opera/opera_home/opera.ini')
    oc_dst = os.path.join(pay, 'opera.ini')
    run(py + [os.path.join(REPO, 'patches/opera_cache.py'), oc_src, oc_dst])
    rows.append(('cache', '/jci/opera/opera_home/opera.ini', md5(oc_src), md5(oc_dst), 'opera.ini'))

    st_src = os.path.join(a.rootfs, 'jci/scripts/stage_1.sh')
    st_dst = os.path.join(pay, 'stage_1.sh')
    shutil.copyfile(os.path.join(REPO, 'car/stage_1.sh'), st_dst)
    run(['sh', '-n', st_dst])
    rows.append(('profiler', '/jci/scripts/stage_1.sh', md5(st_src), md5(st_dst), 'stage_1.sh'))

    for f in ('menu', 'lib.sh', 'profiler.sh', 'boot.sh', 'touch.sh'):
        shutil.copyfile(os.path.join(REPO, 'car', f), os.path.join(out, f))
        run(['sh', '-n', os.path.join(out, f)])
    with open(os.path.join(out, 'manifest.txt'), 'w') as m:
        m.write('# item target original_md5 new_md5 payload\n')
        for r in rows:
            m.write(' '.join(r) + '\n')
    with open(os.path.join(out, 'version.txt'), 'w') as v:
        v.write(VERSION + '\n')
    with open(os.path.join(out, 'PRIVATE_DO_NOT_SHARE.txt'), 'w') as v:
        v.write('payload/ contains files derived from Mazda/JCI firmware. Personal use on the owner\'s car only.\n')
    for r in rows:
        print(' '.join(r))
    print('built', out)


if __name__ == '__main__':
    main()
