#!/usr/bin/env python3
"""release.sh carries the G11 replay arguments of the release to the replay stage.

The G11 gate (aa-dr/tests/gates/g11_replay.sh) reads G11_BASE_ARGS and
G11_CAND_ARGS from its environment; release.sh cleans the caller's environment
and exports only the variables it lists. 2026-11-25: G11_BASE_ARGS was not in
that list, so a real `./release.sh aadr` ran the baseline with the gate's
default (--g3-garage off) against a garage-on candidate. Checked with
RELEASE_DRY_RUN=1 (prints the stage environment, release.env and the summary
record instead of running anything heavy), against the values release.conf and
release.local.conf set in this tree.
"""
import os
from pathlib import Path
import subprocess
import sys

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


def main():
    env = dict(os.environ, RELEASE_DRY_RUN='1', G11_BASE_ARGS='--from-the-caller')
    base, cand = conf('G11_BASE_ARGS'), conf('G11_CAND_ARGS')
    # The tracked setting of this release (1.0.16 against 1.0.15): the garage carry on both sides.
    tracked = subprocess.run(['sh', '-c', '. ./release.conf; printf "%s|%s" "${G11_BASE_ARGS:-}" "${G11_CAND_ARGS:-}"'],
                             cwd=ROOT, capture_output=True, text=True, check=True).stdout
    check(tracked == '--g3-garage on|--g3-garage on --stale-speed off --summary-names old --t30-pre off',
          'release.conf sets the 1.0.16 G11 arguments (%r)' % tracked)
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
    r = subprocess.run(['./release.sh', 'unified', '1.6.5'], cwd=ROOT, env=env,
                       capture_output=True, text=True, timeout=300)
    meters = [line for line in r.stdout.splitlines() if 'python3 tests/meters_daemon_test.py' in line]
    check(r.returncode == 0 and len(meters) == 1,
          f'the unified release schedules the Meters daemon test once ({len(meters)} attempts)')
    print('%d failed' % fails)
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
