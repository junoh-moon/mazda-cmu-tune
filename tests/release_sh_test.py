#!/usr/bin/env python3
"""Exercise release.sh stage inputs and a stock gate skip.

The G11 gate (aa-dr/tests/gates/g11_replay.sh) reads G11_BASE_ARGS and
G11_CAND_ARGS from its environment; release.sh cleans the caller's environment
and exports only the variables it lists. 2026-11-25: G11_BASE_ARGS was not in
that list, so a real `./release.sh aadr` ran the baseline with the gate's
default (--g3-garage off) against a garage-on candidate. Checked with
RELEASE_DRY_RUN=1 (prints the stage environment, release.env and the summary
record instead of running anything heavy), against the values release.conf and
release.local.conf set in this tree.
"""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
fails = 0


def check(cond, what):
    global fails
    print(('ok   ' if cond else 'FAIL ') + what)
    if not cond:
        fails += 1


def conf(name):
    """The value the release settings give NAME (release.conf, then release.local.conf)."""
    return subprocess.run(['sh', '-c', '. ./release.conf; [ ! -f release.local.conf ] || . ./release.local.conf; '
                           'printf %%s "${%s:-}"' % name], cwd=ROOT, capture_output=True, text=True, check=True).stdout


def check_stock_inputs(env):
    local = dict(env, WAA_CAR_PROFILE='/caller-profile', WAA_LIBPATCH_CONF='/caller-config')
    run = subprocess.run(['./release.sh', 'aadr', '--stages', 'stock'], cwd=ROOT, env=local,
                         capture_output=True, text=True, timeout=300)
    lines = run.stdout.splitlines()
    check(run.returncode == 0 and sum('tools/release/stock.sh' in line for line in lines) == 1,
          'the dry run schedules the stock stage')
    for name in ('WAA_CAR_PROFILE', 'WAA_LIBPATCH_CONF'):
        value = conf(name)
        if value and not Path(value).is_absolute():
            value = str(ROOT / value)
        check(bool(value) and f'  export {name}={value}' in lines,
              f'the stock stage gets the configured {name}')
    check('/caller-profile' not in run.stdout and '/caller-config' not in run.stdout,
          'the stock stage ignores caller overrides of wireless inputs')
    run = subprocess.run(['./release.sh', 'check'], cwd=ROOT, env=local,
                         capture_output=True, text=True, timeout=300)
    for name in ('WAA_CAR_PROFILE', 'WAA_LIBPATCH_CONF'):
        check(any(line.startswith((f'ok: {name}', f'PROBLEM: {name}')) for line in run.stdout.splitlines()),
              f'check reports the wireless input {name}')


def check_stock_skip():
    # Only the gate programs are fixtures. Exercise the real stock stage's
    # exit status with an otherwise successful stock run.
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        src = work / 'mono/aa-dr'

        def fixture(root, name, contents, executable=False):
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents)
            if executable:
                path.chmod(0o755)

        (work / 'source').symlink_to(src)
        fixture(work, 'release.env', 'TAG=v1\nCOMMIT=fixture\nREPO=fixture\n')
        fixture(work, 'previous/mazda-aa-dr-v1.zip', 'fixture')
        for name in ('g7_cmu_emulation', 'g7_multiboot', 'g7_menus', 'g7_touch',
                     'g8_upgrade', 'g16_rollback', 'g9_powerloss'):
            code = 77 if name == 'g7_cmu_emulation' else 0
            fixture(src, f'tests/gates/{name}.py', f'raise SystemExit({code})\n')
        for name in ('aacfix/run.sh', 'receiver/run.sh', 'vwin/run.sh', 'ping/run.sh',
                     'vpudec/run.sh', 'blm/run.sh', 'e2e/run.sh', 'daemon/run_arm.sh'):
            fixture(src.parent, f'waa/tests/{name}', 'exit 0\n')
        fixture(src, 'tests/packaging/replica_clean_uninstall.py', 'raise SystemExit(0)\n')
        fixture(src.parent, 'waa/tests/e2e/boot_powercut.py', 'raise SystemExit(0)\n')
        fixture(src, 'tools/build_arm.py', 'raise SystemExit(0)\n')
        fixture(src, 'tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-gcc', 'exit 0\n', True)
        fixture(work, 'qemu-arm', '#!/bin/sh\nexit 0\n', True)
        env = dict(os.environ, QEMU_ARM=str(work / 'qemu-arm'), REL_MAX_LOAD='1000',
                   REL_ALLOW_SKIP='g7-cmu-emulation', MX5DR_STOCK_ROOT=tmp, MX5DR_PROOT=tmp,
                   MX5DR_VEHICLE_EXPORT=tmp, MX5DR_LIBPATCH=tmp, MX5DR_LIBPATCH_DIR=tmp,
                   WAA_CAR_PROFILE=tmp, WAA_LIBPATCH_CONF=tmp,
                   REL_PREVIOUS_TAG='v1', REL_PREVIOUS_SHA256=hashlib.sha256(b'fixture').hexdigest())
        run = subprocess.run(['sh', str(ROOT / 'aa-dr/tools/release/stock.sh'), tmp],
                             env=env, capture_output=True, text=True, timeout=30)
        summary = (work / 'evidence/stock-summary.txt').read_text().splitlines()
        skipped = [line for line in summary if 'exit=77' in line]
        check(any(line.startswith('waa-boot-powercut exit=0 ') for line in summary),
              'stock runs the wireless ACC-cut gate')
        check(run.returncode == 1 and len(summary) == 18 and len(skipped) == 1
              and skipped[0].startswith('g7-cmu-emulation exit=77')
              and sum(line.split()[1] == 'exit=0' for line in summary) == 17,
              f'a stock gate skip fails the stage even with REL_ALLOW_SKIP (rc {run.returncode})')


def check_tracked_g11():
    # Only the candidate needs the compatibility switch for the garage exit hold and confirmed park heading.
    tracked = subprocess.run(['sh', '-c', '. ./release.conf; printf "%s|%s|%s" "${G11_BASE_ARGS:-}" '
                              '"${G11_CAND_ARGS:-}" "$REL_PREVIOUS_TAG"'],
                             cwd=ROOT, capture_output=True, text=True, check=True).stdout
    check(tracked == '--g3-garage on|--g3-garage on|v1.0.24',
          'release.conf sets the candidate G11 arguments against v1.0.24 (%r)' % tracked)


def with_tunnel_db(fn, names=('tunnels-v1.bin', 'tunnels-v1.manifest.json')):
    """Run fn(env) with TUNNEL_DB_DIR pointing at a database (the settings' own when it exists,
    else a temporary one named by release.local.conf, removed after).

    The files only have to exist: preflight checks that, and the dry run copies nothing."""
    if names == ('tunnels-v1.bin', 'tunnels-v1.manifest.json') and \
            (ROOT / conf('TUNNEL_DB_DIR') / 'tunnels-v1.bin').exists():
        fn(dict(os.environ, RELEASE_DRY_RUN='1'))  # the settings as they are name a database
        return
    local = ROOT / 'release.local.conf'
    if local.exists():
        print('skip: release.local.conf exists and names no database; the order checks need to write one')
        return
    with tempfile.TemporaryDirectory() as tmp:
        for name in names:
            Path(tmp, name).write_text('{}')
        local.write_text('TUNNEL_DB_DIR=%s\n' % tmp)
        try:
            fn(dict(os.environ, RELEASE_DRY_RUN='1'))
        finally:
            local.unlink()


def check_tunnel_refresh():
    # The owner's rule: every release carries the latest OSM extract's tunnel database. The
    # refresh is scheduled after preflight (a release that fails preflight must not first spend
    # minutes on the download) and before the gate run copies TUNNEL_DB_DIR into the fresh clone,
    # and the explicit override must keep the existing database and say so in the summary.
    def with_db(env):
        run = subprocess.run(['./release.sh', 'aadr', '--stages', 'zip'], cwd=ROOT, env=env,
                             capture_output=True, text=True, timeout=300)
        lines = run.stdout.splitlines()
        pre = [i for i, l in enumerate(lines) if l.startswith('== tools')]
        refresh = [i for i, l in enumerate(lines) if 'refresh_tunnel_db.sh' in l]
        copy = [i for i, l in enumerate(lines) if 'cp' in l and 'tunnels-v1.bin' in l]
        check(bool(pre) and bool(refresh) and bool(copy) and pre[0] < refresh[0] < copy[0],
              'the dry run schedules the tunnel db refresh after preflight and before the database copy '
              '(%s, %s, %s)' % (pre, refresh, copy))
        check(not any('NOT REFRESHED' in l for l in lines), 'a scheduled refresh does not say NOT REFRESHED')
    with_tunnel_db(with_db)

    def bin_only(env):  # a .bin without its manifest counts as no database: the refresh repairs it first
        run = subprocess.run(['./release.sh', 'aadr', '--stages', 'zip'], cwd=ROOT, env=env,
                             capture_output=True, text=True, timeout=300)
        lines = run.stdout.splitlines()
        pre = [i for i, l in enumerate(lines) if l.startswith('== tools')]
        refresh = [i for i, l in enumerate(lines) if 'refresh_tunnel_db.sh' in l]
        check(bool(pre) and bool(refresh) and refresh[0] < pre[0],
              'a .bin without its manifest refreshes before preflight (%s vs %s)' % (refresh, pre))
    with_tunnel_db(bin_only, names=('tunnels-v1.bin',))
    env = dict(os.environ, RELEASE_DRY_RUN='1')
    run = subprocess.run(['./release.sh', 'aadr', '--stages', 'zip'], cwd=ROOT,
                         env=dict(env, REL_TUNNEL_REFRESH='keep'), capture_output=True, text=True, timeout=300)
    lines = run.stdout.splitlines()
    check(run.returncode == 0 and not any('refresh_tunnel_db.sh' in l for l in lines),
          'REL_TUNNEL_REFRESH=keep schedules no tunnel db refresh (rc %d)' % run.returncode)
    check(any('NOT REFRESHED' in l for l in lines),
          'the kept database says NOT REFRESHED with its osm_timestamp')
    # no database yet: the refresh makes it, so it runs before preflight's file check
    run = subprocess.run(['./release.sh', 'aadr', '--stages', 'zip'], cwd=ROOT, env=env,
                         capture_output=True, text=True, timeout=300)
    lines = run.stdout.splitlines()
    if not (ROOT / conf('TUNNEL_DB_DIR') / 'tunnels-v1.bin').exists():
        pre = [i for i, l in enumerate(lines) if l.startswith('== tools')]
        refresh = [i for i, l in enumerate(lines) if 'refresh_tunnel_db.sh' in l]
        check(bool(pre) and bool(refresh) and refresh[0] < pre[0],
              'without a database the refresh runs first, so preflight finds the files (%s vs %s)' % (refresh, pre))


def check_osmium_not_a_problem():
    # pyosmium is needed only where the refresh runs (refresh_tunnel_db.sh names it before any
    # download); a host without it must still pass check, and so release.sh unified and
    # aadr with REL_TUNNEL_REFRESH=keep.
    have = subprocess.run([sys.executable, '-c', 'import osmium'], capture_output=True).returncode == 0
    print('note: pyosmium is %s on this host' % ('present' if have else 'absent'))
    env = dict(os.environ, RELEASE_DRY_RUN='1')
    run = subprocess.run(['./release.sh', 'check'], cwd=ROOT, env=env, capture_output=True, text=True, timeout=300)
    check(not any('osmium' in l and l.startswith('PROBLEM') for l in run.stdout.splitlines()),
          'check does not count a missing pyosmium as a problem')
    for args, extra in ((['unified', '1.6.6'], {}), (['aadr', '--stages', 'zip'], {'REL_TUNNEL_REFRESH': 'keep'})):
        run = subprocess.run(['./release.sh'] + args, cwd=ROOT, env=dict(env, **extra),
                             capture_output=True, text=True, timeout=300)
        check(not any('osmium' in l and l.startswith('PROBLEM') for l in run.stdout.splitlines()),
              'dry run of %s has no pyosmium problem' % ' '.join(args))


def check_test_builds():
    # README.md "시험판": a test build is X.Y.Z.N, built by `test` only, never tagged or released;
    # the official commands keep three numbers
    env = dict(os.environ, RELEASE_DRY_RUN='1')

    def rs(*args):
        return subprocess.run(['./release.sh', *args], cwd=ROOT, env=env, capture_output=True, text=True, timeout=300)
    r = rs('test', '1.6.15.1')
    out = r.stdout + r.stderr
    check(r.returncode == 0 and any('tools/release_build.py --version 1.6.15.1 ' in l for l in out.splitlines()),
          'test 1.6.15.1: the dry run builds the test ZIP (rc %d)' % r.returncode)
    check(any('python3 tests/e2e_release_test.py' in l and 'mazda-cmu-tune-v1.6.15.1.zip' in l for l in out.splitlines()),
          'test 1.6.15.1: the dry run runs the upgrade test on the test ZIP')
    check(not any(w in out for w in ('gh release', 'git tag', 'git push', 'ntfy')),
          'test 1.6.15.1: no tag, GitHub release, push or notification')
    for args in (('test', '1.6.15'), ('test', '1.6.15.1.1'), ('unified', '1.6.15.1'),
                 ('draft', '1.6.15.1', '--notes', 'README.md')):
        r = rs(*args)
        check(r.returncode == 2, '%s: refused with the usage (rc %d)' % (' '.join(args), r.returncode))
    r = rs('check', '1.6.15.1')
    check(r.returncode != 2 and '== unified v1.6.15.1' in r.stdout,
          'check 1.6.15.1: a test build number is checked (rc %d)' % r.returncode)
    # official numbers never skip (tools/release_build.py version_rule): 9.0.1 follows no release
    r = rs('check', '9.0.1')
    check(any(l.startswith('PROBLEM: version numbers: official release 9.0.1 ') for l in r.stdout.splitlines()),
          'check 9.0.1: a skipped official number is a problem')


def main():
    env = dict(os.environ, RELEASE_DRY_RUN='1', G11_BASE_ARGS='--from-the-caller')
    base, cand = conf('G11_BASE_ARGS'), conf('G11_CAND_ARGS')
    check_tracked_g11()
    r = subprocess.run(['./release.sh', 'aadr', '--stages', 'replay'], cwd=ROOT, env=env,
                       capture_output=True, text=True, timeout=300)
    out = r.stdout + r.stderr
    check(r.returncode == 0, 'dry run of aadr --stages replay exits 0 (rc %d)' % r.returncode)
    lines = out.splitlines()
    exports = [l.strip() for l in lines if l.strip().startswith('export ')]
    want_base = [e for e in exports if e.startswith(("export G11_BASE_ARGS=", "export 'G11_BASE_ARGS="))]
    check(want_base in (["export 'G11_BASE_ARGS=%s'" % base], ['export G11_BASE_ARGS=%s' % base]),
          'the stage environment exports G11_BASE_ARGS from the settings (%r)' % want_base)
    check('--from-the-caller' not in out, "the caller's G11_BASE_ARGS is not used")
    check(any(l in ("G11_BASE_ARGS='%s'" % base,) for l in lines) and any(l == "G11_CAND_ARGS='%s'" % cand for l in lines),
          'release.env carries both argument sets')
    check(any("G11_BASE_ARGS='%s'" % base in l and "G11_CAND_ARGS='%s'" % cand in l for l in lines
              if 'G11_BASE_COMMIT=' in l and 'previous=' in l),
          'the summary record line names both argument sets')
    replay = [l for l in lines if 'tools/release/replay.sh' in l]
    check(len(replay) == 1, 'the replay stage is scheduled')
    r = subprocess.run(['./release.sh', 'check'], cwd=ROOT, env=env, capture_output=True, text=True, timeout=300)
    check("G11_BASE_ARGS='%s'" % base in r.stdout and "G11_CAND_ARGS='%s'" % cand in r.stdout,
          'check prints both G11 argument sets')
    check_stock_inputs(env)
    check_stock_skip()
    check_tunnel_refresh()
    check_osmium_not_a_problem()
    check_test_builds()
    r = subprocess.run(['./release.sh', 'unified', '1.6.6'], cwd=ROOT, env=env,
                       capture_output=True, text=True, timeout=300)
    meters = [line for line in r.stdout.splitlines() if 'python3 tests/meters_daemon_test.py' in line]
    check(r.returncode == 0 and len(meters) == 1,
          f'the unified release schedules the Meters daemon test once ({len(meters)} attempts)')
    print('%d failed' % fails)
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
