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
import io
import json
import os
import re
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'aa-dr/tools/release'))
import trips  # noqa: E402  the trips the host stage unpacks (its fixture makes them)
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


def stock_run(tmp, says=None):
    """Run the real stock stage (aa-dr/tools/release/stock.sh) in a release work folder under TMP. Only the
    gate programs are fixtures: each exits 0, unless SAYS maps its gate script name to (exit code, lines)."""
    work = Path(tmp)
    src = work / 'mono/aa-dr'
    says = says or {}

    def fixture(root, name, contents, executable=False):
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)
        if executable:
            path.chmod(0o755)

    def gate(name):
        code, lines = says.get(name, (0, ''))
        return 'print(%r)\nraise SystemExit(%d)\n' % (lines, code)

    (work / 'source').symlink_to(src)
    fixture(work, 'release.env', 'TAG=v1\nCOMMIT=fixture\nREPO=fixture\n')
    fixture(work, 'previous/mazda-aa-dr-v1.zip', 'fixture')
    for name in ('g7_cmu_emulation', 'g7_multiboot', 'g7_menus', 'g7_touch',
                 'g8_upgrade', 'g16_rollback', 'g9_powerloss'):
        fixture(src, f'tests/gates/{name}.py', gate(name))
    for name in ('aacfix/run.sh', 'receiver/run.sh', 'vwin/run.sh', 'ping/run.sh',
                 'vpudec/run.sh', 'blm/run.sh', 'e2e/run.sh', 'daemon/run_arm.sh'):
        fixture(src.parent, f'waa/tests/{name}', 'exit 0\n')
    fixture(src, 'tests/packaging/replica_clean_uninstall.py', gate('replica_clean_uninstall'))
    fixture(src.parent, 'waa/tests/e2e/boot_powercut.py', gate('boot_powercut'))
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
    return run, summary, work


def check_stock_skip():
    with tempfile.TemporaryDirectory() as tmp:
        run, summary, work = stock_run(tmp, {'g7_cmu_emulation': (77, 'SKIP: fixture')})
        skipped = [line for line in summary if 'exit=77' in line]
        check(any(line.startswith('waa-boot-powercut exit=0 ') for line in summary),
              'stock runs the wireless ACC-cut gate')
        check(run.returncode == 1 and len(summary) == 18 and len(skipped) == 1
              and skipped[0].startswith('g7-cmu-emulation exit=77')
              and sum(line.split()[1] == 'exit=0' for line in summary) == 17,
              f'a stock gate skip fails the stage even with REL_ALLOW_SKIP (rc {run.returncode})')
    # AGENTS.md rule 5: a gate that exits 0 with a skipped check inside fails the stage too, in the
    # shapes the gates print (G7's SKIP-CHECK, emu.py's CHECK SKIP); a gate's other lines are no skip
    clean = {'g7_cmu_emulation': (0, 'prune=skipped (capture finish or export incomplete; logs kept on the CMU)\n'
                                     'G7 cmu_emulation: PASS (main flow under PRoot, deviations D1-D5)'),
             'g8_upgrade': (0, 'SUMMARY G8: 31/31 checks passed, 0 skipped')}
    inside = {'g7_cmu_emulation': (0, 'SKIP-CHECK (not observable under PRoot): Collector failed service ownership\n'
                                      'G7 cmu_emulation: PASS (main flow under PRoot, deviations D1-D4)'),
              'g8_upgrade': (0, 'CHECK SKIP: owner switch bt-off cleared by menu 1 -- the previous ZIP could not set it\n'
                                'SUMMARY G8: 30/30 checks passed, 1 skipped')}
    for says, bad in ((clean, ()), (inside, ('g7-cmu-emulation', 'g8-upgrade'))):
        with tempfile.TemporaryDirectory() as tmp:
            run, summary, work = stock_run(tmp, says)
            flagged = [line.split()[0] for line in summary if 'skips=0' not in line.split()]
            named = not bad or all('FAIL skip: ' + says[g][1].splitlines()[0] in (work / f'evidence/stock-{n}.txt').read_text()
                                   for g, n in (('g7_cmu_emulation', 'g7-cmu-emulation'), ('g8_upgrade', 'g8-upgrade')))
            check(run.returncode == (1 if bad else 0) and len(summary) == 18 and flagged == list(bad) and named,
                  'the stock stage %s (rc %d, flagged %s)' % (
                      'fails on a skipped check inside a gate that exits 0, and names it' if bad
                      else 'passes gates whose lines only mention a skip', run.returncode, flagged))


def check_tracked_g11():
    tracked = subprocess.run(['sh', '-c', '. ./release.conf; printf "%s|%s|%s" "${G11_BASE_ARGS:-}" '
                              '"${G11_CAND_ARGS:-}" "$REL_PREVIOUS_TAG"'],
                             cwd=ROOT, capture_output=True, text=True, check=True).stdout
    # the previous ZIP is the newest pin below the candidate (release.sh check), so a test AA DR's
    # committed release.conf (README.md "시험판") passes as well as the release's
    sys.path.insert(0, str(ROOT / 'tools'))
    import release_build as rb
    bundle = (ROOT / 'aa-dr/packaging/bundle-version').read_text().strip()
    lower = [p for p in rb.aadr_pins(bundle)
             if rb.mrz.version_key(p) < rb.mrz.version_key(bundle)]
    prev = 'v' + lower[-1] if lower else '(none)'
    # AA DR 1.0.26 (f0fb3e31, replay_beta.cpp) enabled both corrections by default.
    # Disable them on the candidate only when the baseline predates them.
    candidate = '--g3-garage on'
    if lower and rb.mrz.version_key(lower[-1]) < rb.mrz.version_key('1.0.26'):
        candidate += ' --position-shift off --wheel-scale off'
    check(tracked == '--g3-garage on|' + candidate + '|' + prev,
          'release.conf sets the candidate G11 arguments against %s, the newest pin below %s (%r)'
          % (prev, bundle, tracked))


def check_aadr_numbers():
    # review 2026-12-10: a kept AA DR test pin must not block the next official release with an
    # unchanged AA DR, a test pin never stands for an official number, and a wrong AA DR test number
    # (1.0.26.1 after v1.6.14's 1.0.25) is refused by check, at the start of aadr and before pin writes it.
    # A test build's changed component is <its v1.6.14 number>.N with the test build's own N.
    # Each case runs release.sh in a clone of this tree with the release files as they are here, on a
    # fixed state of its own (whatever tags, pins and settings this tree has: a test build's, the next
    # release's): a v1.6.14 tag carrying CMU TUNE 1.2.16 and AA DR 1.0.25, the pins 1.0.24 and 1.0.25,
    # and release.conf naming the previous ZIP v1.0.24, present in out/ with its build commit.
    rel = ('release.sh', 'release.conf', 'tools/release_build.py', 'tools/make_release_zip.py',
           'tools/build_package.py')
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp, 'r')

        def g(*args):
            return subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@example.invalid', *args],
                                  cwd=work, check=True, capture_output=True, text=True).stdout.strip()
        subprocess.run(['git', 'clone', '-q', '--shared', str(ROOT), str(work)], check=True)
        for f in rel:
            (work / f).write_bytes((ROOT / f).read_bytes())
        for t in g('tag', '--list', 'v*').split():
            g('tag', '-d', t)  # in the throwaway clone only
        prev_commit = g('rev-parse', 'HEAD')
        buf = io.BytesIO()
        with zipfile.ZipFile(buf, 'w') as z:
            z.writestr(zipfile.ZipInfo('build-info.json', (2026, 1, 1, 0, 0, 0)),
                       json.dumps({'source_commit': prev_commit}))
        prev_zip = buf.getvalue()
        prev_sha = hashlib.sha256(prev_zip).hexdigest()
        text = (work / 'tools/release_build.py').read_text()
        i = text.index('\nAA_DR_PUBLISHED = {\n')
        j = text.index('\n}\n', i)
        published = (text[:i] + "\nAA_DR_PUBLISHED = {\n    '1.0.24': '%s',\n    '1.0.25': '%s',\n" %
                     (prev_sha, hashlib.sha256(b'1.0.25').hexdigest()) + text[j + 1:])
        build_package = (work / 'tools/build_package.py').read_text()
        conf_text = (work / 'release.conf').read_text()
        for k, v in (('REL_PREVIOUS_TAG', 'v1.0.24'), ('REL_PREVIOUS_SHA256', prev_sha), ('G11_BASE_COMMIT', prev_commit)):
            conf_text = re.sub(r'(?m)^%s=\S*' % k, '%s=%s' % (k, v), conf_text)
        (work / 'release.conf').write_text(conf_text)
        env = dict(os.environ, RELEASE_DRY_RUN='1', REL_TUNNEL_REFRESH='keep')

        def case(bundle, pins=(), cmu='1.2.16', touch=()):  # a commit on top: these numbers and pins
            (work / 'aa-dr/packaging/bundle-version').write_text(bundle + '\n')
            (work / 'tools/release_build.py').write_text(published.replace('\nAA_DR_PUBLISHED = {\n', '\nAA_DR_PUBLISHED = {\n' + ''.join(
                    "    '%s': '%s',\n" % (v, hashlib.sha256(v.encode()).hexdigest()) for v in pins), 1))
            (work / 'tools/build_package.py').write_text(re.sub(r"(?m)^VERSION = .*$", "VERSION = %s" % (cmu if cmu[0] in '"\'' else "'%s'" % cmu),
                                                                 build_package, 1))
            for f in touch:  # a shipped input changed since the tag
                (work / f).write_text('changed\n')
                g('add', f)
            g('commit', '-qam', 'case AA DR %s CMU TUNE %s' % (bundle, cmu), '--allow-empty')
            (work / 'out').mkdir(exist_ok=True)
            (work / 'out/mazda-aa-dr-v1.0.24.zip').write_bytes(prev_zip)

        case('1.0.25')
        g('tag', 'v1.6.14')

        def rs(*args):
            r = subprocess.run(['./release.sh', *args], cwd=work, env=env, capture_output=True, text=True, timeout=300)
            return r.returncode, r.stdout + r.stderr

        rc, out = rs('check')
        check('ok: previous ZIP ' in out and "ok: G11_BASE_COMMIT is the previous ZIP's commit" in out
              and 'ok: REL_PREVIOUS_SHA256 matches' in out,
              'the fixture: v1.6.14 with AA DR 1.0.25, previous ZIP v1.0.24 and its commit')
        case('1.0.25', ['1.0.25.1'])
        rc, out = rs('check')
        check('is older than the newest pin' not in out and ('ok: bundle-version 1.0.25 is pinned' in out
                                                             or 'cannot tell whether AA DR changed since 1.0.25:' in out),
              'official AA DR 1.0.25 after a kept 1.0.25.1 test pin: not older than a pin')
        check('ok: REL_PREVIOUS_TAG v1.0.24 ' in out,
              'official AA DR 1.0.25 after a kept 1.0.25.1 test pin: the previous ZIP is still v1.0.24')
        case('1.0.26', ['1.0.26.1'])
        rc, out = rs('check')
        check('AA DR needs gating: bundle-version 1.0.26 is newer than the newest pin 1.0.25' in out,
              'official AA DR 1.0.26 with only a 1.0.26.1 test pin: still needs its own gates and pin')
        # review 2026-12-10: two test numbers with different N fit no test build X.Y.Z.N; aadr and pin
        # pair the numbers of the commit they build or pinned, not uncommitted edits of the version
        # files (edit: CMU TUNE and AA DR numbers written after the commit, None keeps the committed one)
        for bundle, cmu, good, edit in (('1.0.25.1', '1.2.16', True, None), ('1.0.26', '1.2.16', True, None),
                                        ('1.0.26.1', '1.2.16', False, None), ('1.0.27', '1.2.16', False, None),
                                        ('1.0.25.1', '1.2.16.1', True, None), ('1.0.25.2', '1.2.16.1', False, None),
                                        ('1.0.25.1', '1.2.16.1', True, ('1.2.16.2', '1.0.25.2')),
                                        ('1.0.25.2', '1.2.16.1', False, ('1.2.16.2', None)),
                                        # review 2026-12-10: aadr's own preflight check pairs the build
                                        # commit's numbers too; a double-quoted committed number is read;
                                        # an unreadable one stops aadr and pin (edit None: no edit)
                                        ('1.0.25.1', '1.2.16.1', True, ('1.2.16.2', None)),
                                        ('1.0.25.2', '"1.2.16.1"', False, ('1.2.16.2', None)),
                                        ('1.0.25.1', "'1.2.16' + '.1'", False, (None, None))):
            case(bundle, cmu=cmu)
            what = 'AA DR %s, CMU TUNE %s%s' % (bundle, cmu, ' with uncommitted CMU TUNE %s, AA DR %s' % (edit[0] or cmu, edit[1] or bundle) if edit and edit[0] else '')
            if edit and edit[0]:  # check reads the working files: its own rows above cover that
                (work / 'tools/build_package.py').write_text(re.sub(r"(?m)^VERSION = .*$", "VERSION = '%s'" % edit[0],
                                                                     (work / 'tools/build_package.py').read_text(), 1))
                if edit[1]:
                    (work / 'aa-dr/packaging/bundle-version').write_text(edit[1] + '\n')
            elif not edit:
                rc, out = rs('check')
                bad = [l for l in out.splitlines() if l.startswith('PROBLEM: AA DR number')]
                check(not bad if good else bool(bad) and bundle in bad[0],
                      'check: %s after v1.6.14 %s' % (what, 'keeps the number rule' if good else 'is a problem'))
            rc, out = rs('aadr', '--stages', 'zip')
            check((rc == 0 and '== AA DR %s gates on' % bundle in out and 'PROBLEM: AA DR number' not in out) if good else
                  (rc != 0 and 'AA DR number' in out and 'gates on' not in out and 'refresh_tunnel_db' not in out),
                  'aadr: %s %s' % (what, 'starts' if good else 'stops before any gate'))
            # pin: a finished gate run of HEAD that built this number
            short = g('rev-parse', '--short', 'HEAD')
            w = work / 'out/aadr-gates' / ('%s-1' % short)
            (w / 'dist').mkdir(parents=True)
            (w / 'SUMMARY.txt').write_text('PASS  build 1\nPASS  zip 1\nresult: passed\n')
            (w / 'release.env').write_text("TAG='v%s'\nCOMMIT='%s'\nNAME='mazda-aa-dr-v%s'\n" % (bundle, g('rev-parse', 'HEAD'), bundle))
            z = w / 'dist' / ('mazda-aa-dr-v%s.zip' % bundle)
            z.write_bytes(b'fixture')
            Path(str(z) + '.sha256').write_text(hashlib.sha256(b'fixture').hexdigest() + '  ' + z.name + '\n')
            rc, out = rs('pin')
            check((rc == 0 and "    '%s': " % bundle in out) if good else
                  (rc != 0 and 'AA DR number' in out and "    '%s': " % bundle not in out),
                  'pin: %s %s' % (what, 'is written' if good else 'is refused before the pin is written'))
            subprocess.run(['rm', '-rf', str(work / 'out')], check=True)
        # a test build X.Y.Z.N: a component changed since the tag is <its number>.N, an unchanged one keeps it
        meters = 'meters/fixture-change.txt'
        for cmu, bundle, good in (('1.2.16.1', '1.0.25', False), ('1.2.16.2', '1.0.25', True),
                                  ('1.2.16', '1.0.25.1', False), ('1.2.16', '1.0.25.2', True)):
            case(bundle, pins=[bundle] if bundle != '1.0.25' else (), cmu=cmu, touch=[meters] if cmu != '1.2.16' else ())
            rc, out = rs('check', '1.6.14.2')
            bad = [l for l in out.splitlines() if l.startswith('PROBLEM: version numbers')]
            wrong = 'CMU TUNE %s' % cmu if cmu != '1.2.16' else 'AA DR %s' % bundle
            check(not bad if good else bool(bad) and wrong in bad[0],
                  'check 1.6.14.2 with CMU TUNE %s, AA DR %s: %s' % (cmu, bundle, 'ok' if good else wrong + ' refused'))
            if (work / meters).exists():
                g('rm', '-q', meters)
                g('commit', '-qm', 'undo the change')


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


def check_tunnel_db_matches_the_build():
    # review 2026-12-10: release.sh packages TUNNEL_DB_DIR/tunnels-v1.bin. With REL_TUNNEL_REFRESH=keep
    # (the gate pods' setting) and after any refresh, that file must be the one its manifest records
    # (bin.md5) and be cut at the device matcher's floor (params.bin_min_length_m = tunnel_map.h
    # TUNNEL_MAP_MIN_LENGTH_M); otherwise the release stops (a dry run says it would). The pod input
    # of 2026-12-10 was a 500 m .bin whose manifest records no floor and no .bin md5.
    header = subprocess.run(['git', 'show', 'HEAD:aa-dr/src/navigation/tunnel_map.h'], cwd=ROOT,
                            capture_output=True, text=True, check=True).stdout
    floor = float(re.search(r'TUNNEL_MAP_MIN_LENGTH_M=([0-9.]+);', header).group(1))
    binary = b'MX5TUN02 fixture'
    md5 = hashlib.md5(binary).hexdigest()
    src = {'osm_timestamp': '2026-12-08T21:21:32Z'}
    cases = (('the old 500 m pod input (no floor, no .bin md5)', {'source': src, 'params': {}}, 'keep', 'stop'),
             ('a 500 m .bin its manifest records', {'source': src, 'params': {'bin_min_length_m': 500.0},
                                                    'bin': {'md5': md5}}, 'keep', 'stop'),
             ('another .bin than the manifest records', {'source': src, 'params': {'bin_min_length_m': floor},
                                                         'bin': {'md5': '0' * 32}}, 'keep', 'stop'),
             ('the .bin the manifest records, cut at the floor', {'source': src, 'params': {'bin_min_length_m': floor},
                                                                   'bin': {'md5': md5}}, 'keep', 'ok'),
             ('the old pod input before a refresh', {'source': src, 'params': {}}, 'refresh', 'later'))
    local = ROOT / 'release.local.conf'
    saved = local.read_bytes() if local.exists() else None
    with tempfile.TemporaryDirectory() as tmp:
        try:
            local.write_bytes((saved or b'') + ('\nTUNNEL_DB_DIR=%s\n' % tmp).encode())
            for what, manifest, mode, want in cases:
                Path(tmp, 'tunnels-v1.bin').write_bytes(binary)
                Path(tmp, 'tunnels-v1.manifest.json').write_text(json.dumps(manifest))
                run = subprocess.run(['./release.sh', 'aadr', '--stages', 'zip'], cwd=ROOT,
                                     env=dict(os.environ, RELEASE_DRY_RUN='1', REL_TUNNEL_REFRESH=mode),
                                     capture_output=True, text=True, timeout=300)
                lines = run.stdout.splitlines()
                # re-review 2026-12-11: the check reads what is packaged, after the copy into the run
                # folder (RELEASE_WAIT=1 may wait for the lock while the shared file changes)
                copy = [i for i, l in enumerate(lines) if 'cp' in l and 'tunnels-v1.bin' in l]
                told = [i for i, l in enumerate(lines) if l.startswith(('would stop: tunnel db', 'ok: tunnel db'))]
                if mode == 'keep':
                    check(bool(copy) and bool(told) and copy[0] < told[0],
                          'REL_TUNNEL_REFRESH=keep with %s: checked after the copy into the run folder (%s, %s)'
                          % (what, copy, told))
                stop = [l for l in lines if l.startswith('would stop: tunnel db')]
                good = [l for l in lines if l.startswith('ok: tunnel db')]
                later = [l for l in lines if l.startswith('would check: tunnel db')]
                got = 'stop' if stop and not good else 'ok' if good and not stop else 'later' if later and not (stop or good) else '?'
                check(got == want, 'REL_TUNNEL_REFRESH=%s with %s: %s (%s)' % (
                    mode, what, {'stop': 'the release would stop', 'ok': 'the database is packaged',
                                 'later': 'checked after the refresh'}[want], (stop or good or later or [run.stdout[-300:]])[0]))
        finally:
            if saved is None:
                local.unlink()
            else:
                local.write_bytes(saved)


def check_osmium_not_a_problem():
    # pyosmium is needed only where the refresh runs (refresh_tunnel_db.sh names it before any
    # download); a host without it must still pass check, and so release.sh unified and
    # aadr with REL_TUNNEL_REFRESH=keep.
    have = subprocess.run([sys.executable, '-c', 'import osmium'], capture_output=True).returncode == 0
    print('note: pyosmium is %s on this host' % ('present' if have else 'absent'))
    env = dict(os.environ, RELEASE_DRY_RUN='1')
    # (the AA DR host tests' wheel, MX5DR_PYOSMIUM, is a named input: check_aadr_test_inputs)
    def refresh_problem(line):
        return 'osmium' in line and line.startswith('PROBLEM') and 'MX5DR_PYOSMIUM' not in line
    run = subprocess.run(['./release.sh', 'check'], cwd=ROOT, env=env, capture_output=True, text=True, timeout=300)
    check(not any(refresh_problem(l) for l in run.stdout.splitlines()),
          'check does not count a missing pyosmium as a problem')
    for args, extra in ((['unified', '1.6.6'], {}), (['aadr', '--stages', 'zip'], {'REL_TUNNEL_REFRESH': 'keep'})):
        run = subprocess.run(['./release.sh'] + args, cwd=ROOT, env=dict(env, **extra),
                             capture_output=True, text=True, timeout=300)
        check(not any(refresh_problem(l) for l in run.stdout.splitlines()),
              'dry run of %s has no pyosmium problem' % ' '.join(args))


def check_aadr_test_inputs():
    # The AA DR host tests' private inputs are named in release.conf: check reports each, and the
    # stages get them (host-lib.sh unpacks and passes them; without one a test skips and fails the stage)
    env = dict(os.environ, RELEASE_DRY_RUN='1', REL_TUNNEL_REFRESH='keep')
    names = ('MX5DR_PYOSMIUM', 'MX5DR_MAP_AID_UPLOADS', 'MX5DR_MAP_AID_DB', 'MX5DR_ND_CAN_CSV', 'LIVI_RIG_DRIVER')
    run = subprocess.run(['./release.sh', 'check'], cwd=ROOT, env=env, capture_output=True, text=True, timeout=300)
    lines = run.stdout.splitlines()
    for name in names:
        check(any(l.startswith(('ok: %s ' % name, 'PROBLEM: %s missing' % name)) for l in lines),
              'check reports the AA DR test input %s' % name)
    check(any(l.startswith(('ok: trip replay input ', 'PROBLEM: trip replay input missing')) for l in lines),
          'check reports the trip bundles the host stage unpacks')
    run = subprocess.run(['./release.sh', 'aadr', '--stages', 'host'], cwd=ROOT, env=env,
                         capture_output=True, text=True, timeout=300)
    for name in names:
        value = conf(name)
        value = value if Path(value).is_absolute() else str(ROOT / value)
        check('  export %s=%s' % (name, value) in run.stdout.splitlines(), 'the stages get %s' % name)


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


def host_run(tmp, waa=True, caller=None, says=''):
    """Run the real host stage (aa-dr/tools/release/host.sh) in a release work folder under TMP. Only make
    and the AP suite are fixtures: the AA DR `make test` prints SAYS and every make call records its
    arguments and the test inputs it got; the private inputs are small stand-ins where the settings name them."""
    work = Path(tmp)
    src = work / 'mono/aa-dr'
    (src / 'tools').mkdir(parents=True)
    (work / 'source').symlink_to(src)
    (work / 'release.env').write_text('TAG=v1\nCOMMIT=fixture\nREPO=fixture\n')
    (work / 'mono/waa/ap/tests').mkdir(parents=True)
    (work / 'mono/waa/ap/tests/run.sh').write_text('exit 0\n')
    (work / 'arm/waa' if waa else work / 'arm').mkdir(parents=True)

    def bundle():  # an exported log bundle with one trace journal
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode='w') as t:
            info = tarfile.TarInfo('tmp/mnt/data_persist/mx5-aa-dr/logs/trace.0.jsonl')
            info.size = 3
            t.addfile(info, io.BytesIO(b'{}\n'))
        return data.getvalue()
    logs = work / 'vehicle-logs'
    for rel in trips.TRIPS.values():
        (logs / rel).parent.mkdir(parents=True, exist_ok=True)
        (logs / rel).write_bytes(bundle())
    (logs / trips.TRIP6).parent.mkdir(parents=True)
    with zipfile.ZipFile(logs / trips.TRIP6, 'w') as z:
        z.writestr('mx5dr-logs-19700101T000000-1.tar', bundle())
    with zipfile.ZipFile(work / 'osmium-fixture.whl', 'w') as z:
        z.writestr('osmium/__init__.py', 'FIXTURE = True\n')
    (work / 'mapaid.txt').write_text('# the pinned uploads\ntrip2\ntrip3\n')
    log = work / 'make.log'
    (work / 'bin').mkdir()
    (work / 'bin/make').write_text(
        '#!/bin/sh\nosm=no; python3 -c "import osmium; osmium.FIXTURE" 2>/dev/null && osm=yes\n'
        'echo "$* | ${MX5DR_ARM_BUILD-unset} | trip=${MX5DR_TRIP_DIR-} g3=${MX5DR_G3_TRIPS-}'
        ' trip6=${MX5DR_TRIP6_TRACE-} yaw=${MX5DR_YAW_TRIP_DIR-} mapaid=${MX5DR_MAP_AID_LOGS-}'
        ' db=${MX5DR_MAP_AID_DB-} can=${MX5DR_ND_CAN_CSV-} livi=${LIVI_RIG_DRIVER-} osmium=$osm" >> %s\n'
        'case " $* " in *" -C "*) ;; *) printf "%%s\\n" "$FIXTURE_SAYS" ;; esac\n' % log)
    (work / 'bin/make').chmod(0o755)
    env = dict(os.environ, PATH='%s:%s' % (work / 'bin', os.environ['PATH']), REL_MAX_LOAD='1000',
               MX5DR_STOCK_ROOT=tmp, QEMU_ARM=tmp, MX5DR_PROOT=tmp,
               MX5DR_VEHICLE_EXPORT=str(logs / 'cmu-x/logs'), HOST_DBUS_FLAGS='-I/x', HOST_DBUS_LIBS='-lx',
               MX5DR_PYOSMIUM=str(work / 'osmium-fixture.whl'), MX5DR_MAP_AID_UPLOADS=str(work / 'mapaid.txt'),
               MX5DR_MAP_AID_DB='/db.json.gz', MX5DR_ND_CAN_CSV='/nd.csv', LIVI_RIG_DRIVER='/driver.mjs',
               FIXTURE_SAYS=says)
    for name in ('MX5DR_ARM_BUILD', 'PYTHONPATH', 'MX5DR_TRIP_DIR', 'MX5DR_G3_TRIPS', 'MX5DR_TRIP6_TRACE',
                 'MX5DR_YAW_TRIP_DIR', 'MX5DR_MAP_AID_LOGS'):
        env.pop(name, None)
    if caller:
        env['MX5DR_ARM_BUILD'] = caller
    run = subprocess.run(['sh', str(ROOT / 'aa-dr/tools/release/host.sh'), tmp], env=env,
                         capture_output=True, text=True, timeout=60)
    calls = [c.split(' | ') for c in (log.read_text().splitlines() if log.exists() else [])]
    aadr = [c for c in calls if 'test' in c[0].split() and '-C' not in c[0].split()]
    return run, aadr, work


def check_host_arm_build():
    # The host stage's packaging tests (big-stick SAVE, hand-off) run the candidate ARM build;
    # without it they skip. The build stage always makes arm/, and arm/waa/ only for a wireless build.
    for waa, caller in ((True, '/caller-build'), (True, None), (False, None)):
        with tempfile.TemporaryDirectory() as tmp:
            run, aadr, work = host_run(tmp, waa, caller)
            got = [c[1] for c in aadr]
            want = str(work / 'arm') if waa else 'unset'
            check(run.returncode == 0 and got == [want],
                  'the host stage gives AA DR `make test` %s (caller value %s; rc %d, got %s)'
                  % ('the wireless ARM build of this run' if waa else 'no ARM build without a wireless one',
                     caller or 'none', run.returncode, got))


def check_host_inputs():
    # AGENTS.md rule 5: the AA DR `make test` gets the merge gate's private inputs, so nothing skips: the
    # trips trip2/3/4/6 unpacked from the car uploads, pyosmium from the configured wheel, the pinned
    # map-aid uploads, and the database, ND CAN log and LIVI driver as configured
    with tempfile.TemporaryDirectory() as tmp:
        run, aadr, work = host_run(tmp)
        got = dict(kv.split('=', 1) for kv in aadr[0][2].split()) if len(aadr) == 1 else {}
        t = work / 'inputs/trips'
        check(run.returncode == 0 and got.get('trip') == str(t / 'trip2') and got.get('yaw') == str(t / 'trip2')
              and got.get('g3') == '%s:%s:%s' % (t / 'trip2', t / 'trip3', t / 'trip4')
              and got.get('trip6') == str(t / 'trip6/trace.0.jsonl')
              and all((t / n / 'trace.0.jsonl').is_file() for n in ('trip2', 'trip3', 'trip4', 'trip6')),
              'the host stage unpacks trips 2, 3, 4 and 6 for AA DR `make test` (rc %d, %s)' % (run.returncode, got))
        logs = work / 'vehicle-logs'
        check(got.get('osmium') == 'yes' and got.get('mapaid') == '%s:%s' % (logs / 'trip2', logs / 'trip3')
              and got.get('db') == '/db.json.gz' and got.get('can') == '/nd.csv' and got.get('livi') == '/driver.mjs',
              'AA DR `make test` gets pyosmium, the pinned map-aid uploads and the other inputs (%s)' % got)


def check_host_aadr_skips():
    # AGENTS.md rule 5: one AA DR skip fails the host stage, in each shape the merge gate counts
    # (k3s-job.sh skip_summary) and the Makefile's note; the evidence names it
    cases = (('', 0),
             ("test_x (test_m.C.test_x) ... skipped 'private input missing'\nOK (skipped=1)", 1),
             ('SKIP LDS cold installer: set MX5DR_LDS_STOCK', 1),
             ('replay_beta: MX5DR_TRIP_DIR unset; private trip replay skipped', 1),
             # tests/navigation/test_channel.cpp: exit 77, which the Makefile accepts
             ('motion codec/cursor passed; SKIP kernel socket integration: socket permission denied', 1),
             ('side channel socket: event, empty, fault, credentials, no receiver, full queue passed', 0))
    for says, skips in cases:
        with tempfile.TemporaryDirectory() as tmp:
            run, aadr, work = host_run(tmp, says=says)
            evidence = (work / 'evidence/host-tests.txt').read_text()
            stage = (work / 'jobs/host.log').read_text()
            named = says.splitlines()[0] if skips else ''
            check(run.returncode == (1 if skips else 0) and 'AA DR skips: %d' % skips in evidence
                  and (not named or (named in evidence and named in stage)),
                  'the host stage %s with %s (rc %d)' % ('fails and names the skip' if skips else 'passes',
                                                         repr(says.splitlines()[0] if says else 'no AA DR skip'), run.returncode))


def arm_run(tmp, says):
    """Run the real ARM stage (aa-dr/tools/release/arm.sh) in a release work folder under TMP. Only the
    ARM suite (tests/run_arm_all.sh, which prints SAYS and a clean timing line) and the AA install probe
    are fixtures."""
    work = Path(tmp)
    src = work / 'mono/aa-dr'
    for name, text in (('tests/run_arm_all.sh', 'printf "%s\\n" "$FIXTURE_SAYS"\n'
                        'echo ARM_TIMING_RETRIES=0\necho ARM_TIMING_FAILED=0\n'),
                       ('tests/adapter/run_aa_install_probe.sh', 'echo "AA install probe: PASS"\n'),
                       ('tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-g++', 'exit 0\n')):
        (src / name).parent.mkdir(parents=True, exist_ok=True)
        (src / name).write_text(text)
        (src / name).chmod(0o755)
    (work / 'source').symlink_to(src)
    (work / 'release.env').write_text('TAG=v1\nCOMMIT=fixture\nREPO=fixture\n')
    (work / 'qemu-arm').write_text('#!/bin/sh\nexit 0\n')
    (work / 'qemu-arm').chmod(0o755)
    env = dict(os.environ, QEMU_ARM=str(work / 'qemu-arm'), REL_MAX_LOAD='1000', MX5DR_STOCK_ROOT=tmp,
               MX5DR_PROOT=tmp, MX5DR_LIBPATCH=tmp, MX5DR_LIBPATCH_091=tmp, FIXTURE_SAYS=says)
    env.pop('MX5DR_ARM_SHARD', None)
    run = subprocess.run(['sh', str(ROOT / 'aa-dr/tools/release/arm.sh'), tmp], env=env,
                         capture_output=True, text=True, timeout=60)
    return run, work


def check_arm_skips():
    # AGENTS.md rule 5: the ARM stage counts skips as the host stage does (one rule, host-lib.sh), so
    # the ARM suite's own SKIP lines (tests/run_arm_all.sh) and the channel test's exit-77 line fail it
    cases = (('', 0),
             ('SKIP: AA install probe prerequisites are incomplete (see message above)', 1),
             ('SKIP: AA install probe needs private MX5DR_AA_STOCK and MX5DR_LIBPATCH', 1),
             ('motion codec/cursor passed; SKIP kernel socket integration: socket permission denied', 1),
             ('raw parser -> motion codec -> navigation -> preview/adapter: 819 checks, 7 exactly-once sends', 0))
    for says, skips in cases:
        with tempfile.TemporaryDirectory() as tmp:
            run, work = arm_run(tmp, says)
            evidence = (work / 'evidence/arm-tests.txt').read_text()
            stage = (work / 'jobs/arm.log').read_text()
            named = 'FAIL skip: ' + says if skips else ''
            check(run.returncode == (1 if skips else 0) and 'AA DR skips: %d' % skips in evidence
                  and (not named or (named in evidence and named in stage)),
                  'the ARM stage %s with %s (rc %d)' % ('fails and names the skip' if skips else 'passes',
                                                       repr(says or 'no skip'), run.returncode))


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
    check_host_arm_build()
    check_host_inputs()
    check_host_aadr_skips()
    check_arm_skips()
    check_tunnel_refresh()
    check_tunnel_db_matches_the_build()
    check_osmium_not_a_problem()
    check_aadr_test_inputs()
    check_test_builds()
    check_aadr_numbers()
    r = subprocess.run(['./release.sh', 'unified', '1.6.6'], cwd=ROOT, env=env,
                       capture_output=True, text=True, timeout=300)
    meters = [line for line in r.stdout.splitlines() if 'python3 tests/meters_daemon_test.py' in line]
    check(r.returncode == 0 and len(meters) == 1,
          f'the unified release schedules the Meters daemon test once ({len(meters)} attempts)')
    btfast = [line for line in r.stdout.splitlines() if 'sh tests/btfast_stock_test.sh' in line]
    check(len(btfast) == 1, f'the unified release runs item btfast against the stock settings server once ({len(btfast)})')
    # the upgrade test: the two cases and the short one for the half-set touch while driving; the
    # previous release is found among the published ones, never listed by hand
    e2e = [line.split(' > ')[0].split()[-3:-1] for line in r.stdout.splitlines() if 'python3 tests/e2e_release_test.py' in line]
    check([c[1:] for c in e2e] == [['stock'], ['previous'], ['partial']] and all(c[0].endswith('/mazda-cmu-tune-v1.6.6.zip') for c in e2e),
          f'the unified release runs the upgrade test three times on its ZIP: stock, previous, partial ({e2e})')
    check(not any('E2E_HISTORY' in (ROOT / f).read_text() for f in ('release.sh', 'release.conf')),
          'no hand-kept list of earlier releases in release.sh or release.conf')
    sys.path.insert(0, str(ROOT / 'tools'))
    import release_build
    check(release_build.RELEASES_URL == 'https://github.com/%s/releases/download' % conf('GITHUB_REPO'),
          'the previous release ZIP comes from the GitHub repository release.conf names')
    check(getattr(release_build, 'RELEASES_API', '') == 'https://api.github.com/repos/%s/releases' % conf('GITHUB_REPO'),
          'the previous release is chosen from the published releases of that repository')
    print('%d failed' % fails)
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
