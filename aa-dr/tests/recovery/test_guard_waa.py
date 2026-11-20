#!/usr/bin/env python3
"""Guard: optional wireless Android Auto (waa) candidate and its single-use
authorization (installer unit 2 of the parked wireless trial; review round 1,
validation/WAA_INSTALLER_UNIT2_2026-11-18.md).

Host fixtures only; the same harness runs under ARM/QEMU through
GUARD_CXX/GUARD_RUNNER (the strace oracle and the errno interposer are
host-only and skip there with the reason). The canonical result is what the
guard publishes today (the normal template with the IMU argument removed while
bt-off holds). The candidate is that result with exactly two differences (the
shim first in jciAAPA's LD_PRELOAD, the waa XML on the stock bds arguments).
Only `waa-arm` creates guard/waa-arm. A recognised selection claims it right
after taking the guard lock, before anything else, and publishes the candidate
only when everything verifies; every other outcome is the canonical result.
"""
import hashlib, os, pathlib, re, shlex, shutil, signal, subprocess, sys, tempfile, time, unittest
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import test_guard  # noqa: E402
import test_guard_persistent  # noqa: E402
from test_guard_bt import ARG, with_bds, XML as BT_XML  # noqa: E402

HERE, BASE, TOKEN = test_guard.HERE, test_guard.BASE, test_guard.TOKEN
BOOTS = test_guard_persistent.BOOTS
# The Linux boot of the installation (menu 1), before BOOTS[0].
INSTALL_BOOT = '0fffffff-1234-4234-8234-0123456789ab'
WAA_TOKEN = '/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so'
WAA_XML = '/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml'
PAYLOAD = [('libwaa-jciaapa.so', b'author-fixture shim, not an ELF'), ('waa-daemon', b'author-fixture daemon'),
           ('ap/ap.sh', b'#!/bin/sh\n# author fixture\n'), ('ap/lib.sh', b'# author fixture lib\n')]
EXEC = ('waa-daemon', 'ap/ap.sh')
XML = b'<bdsConfig>author fixture waa</bdsConfig>\n'
# The guard as it was before this unit (last change of guard.cpp); env override.
REFERENCE = os.environ.get('MX5DR_GUARD_REFERENCE', 'd2f0de3f52e06e9d4cbbcd067c877885fa853e2d')
TRIAL_RE = re.compile(r'\S*/tmp/mx5dr-trial-[A-Za-z0-9]{6}/sm\.conf')
# The report fingerprint hashes inode numbers and mtimes of /data/*.out.
REPORTS_RE = re.compile(r'attempt_reports=[0-9a-f]{64}')
HOST_ONLY = bool(os.environ.get('GUARD_RUNNER'))
# Independent fault injection (not a guard seam): an LD_PRELOAD interposer
# that fails a matching create/rename/write with a given errno, `count` times.
FAULT_C = r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
static int used[16];
static int hit(const char *op, const char *name) {
  const char *f = getenv("WAA_FAULT"); char buf[1024], *save = 0; int i = 0;
  if (!f || !name) return 0;
  snprintf(buf, sizeof buf, "%s", f);
  for (char *t = strtok_r(buf, ";", &save); t && i < 16; t = strtok_r(0, ";", &save), i++) {
    char o[16], sub[256]; int e, c;
    if (sscanf(t, "%15[^:]:%255[^:]:%d:%d", o, sub, &e, &c) != 4) continue;
    if (strcmp(o, op) || !strstr(name, sub) || used[i] >= c) continue;
    used[i]++; return e;
  }
  return 0;
}
int openat(int d, const char *p, int fl, ...) {
  static int (*real)(int, const char *, int, ...);
  if (!real) real = dlsym(RTLD_NEXT, "openat");
  mode_t m = 0; if (fl & O_CREAT) { va_list a; va_start(a, fl); m = va_arg(a, int); va_end(a); }
  int e = (fl & O_CREAT) ? hit("create", p) : 0;
  if (e) { errno = e; return -1; }
  return real(d, p, fl, m);
}
int renameat(int a, const char *o, int b, const char *n) {
  static int (*real)(int, const char *, int, const char *);
  if (!real) real = dlsym(RTLD_NEXT, "renameat");
  char both[600]; snprintf(both, sizeof both, "%s->%s", o, n);
  int e = hit("rename", both);
  if (e) { errno = e; return -1; }
  return real(a, o, b, n);
}
int fstatat(int d, const char *p, struct stat *st, int fl) {
  static int (*real)(int, const char *, struct stat *, int);
  if (!real) real = dlsym(RTLD_NEXT, "fstatat");
  int e = hit("stat", p);
  if (e) { errno = e; return -1; }
  return real(d, p, st, fl);
}
ssize_t write(int fd, const void *buf, size_t n) {
  static ssize_t (*real)(int, const void *, size_t);
  if (!real) real = dlsym(RTLD_NEXT, "write");
  char link[64], path[512]; snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
  ssize_t l = readlink(link, path, sizeof path - 1);
  if (l > 0) { path[l] = 0; int e = hit("write", path); if (e) { errno = e; return -1; } }
  return real(fd, buf, n);
}
'''
EROFS, EIO, ENOSPC = 30, 5, 28


def sha(b):
    return hashlib.sha256(b).hexdigest()


def wireless_form(canonical):
    return (canonical.replace(' env_value="' + TOKEN, ' env_value="' + WAA_TOKEN + ':' + TOKEN)
            .replace(' args="-interface dbus"', ' args="-interface dbus -configFilePath ' + WAA_XML + '"'))


class Waa(test_guard_persistent.Fixture):
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.fault = None
        if not HOST_ONLY and shutil.which('cc'):
            src = pathlib.Path(cls.build.name) / 'fault.c'
            src.write_text(FAULT_C)
            cls.fault = pathlib.Path(cls.build.name) / 'fault.so'
            subprocess.run(['cc', '-shared', '-fPIC', '-O1', str(src), '-o', str(cls.fault), '-ldl'], check=True)

    def setUp(self):
        super().setUp()
        trial = (self.root / BASE / 'guard/normal.trial').read_text()
        # Menu 1 with the phone IMU option prepared but OFF (bt-off), as v1.0.
        self.normal = with_bds(trial, ARG)
        self.wcp = with_bds(trial, ' -wcp' + ARG)
        self.put(BASE + '/guard/normal.trial', self.normal.encode())
        self.put(BASE + '/guard/wcp.trial', self.wcp.encode())
        (self.root / BASE / 'bt').mkdir()
        (self.root / BASE / 'bt').chmod(0o755)
        self.put(BASE + '/bt/BdsConfiguration.xml', BT_XML, 0o644)
        self.put(BASE + '/bt/BdsConfiguration.xml.sha256', (sha(BT_XML) + '\n').encode(), 0o644)
        self.put(BASE + '/bt-off', b'off\n')
        self.canonical = self.normal.replace(ARG, '')
        self.wcp_canonical = self.wcp.replace(ARG, '')
        self.candidate = wireless_form(self.canonical)
        self.install_waa()
        # The daemon's private state directory, provisioned by menu 1 (0700).
        self.wstate = self.root / 'data_persist/waa'
        self.wstate.mkdir(mode=0o700)
        self.wstate.chmod(0o700)
        self.past_probation()

    def past_probation(self):
        """Menu 1 in an earlier Linux boot; boot 0 is the product's first boot
        after it, selected and confirmed (the autostart block's `confirm`
        90 s later) like on the car. waa-arm refuses until then (adv3 fix A1)."""
        self.put('proc/sys/kernel/random/boot_id', (INSTALL_BOOT + '\n').encode())
        self.enable()
        self.boot(0)
        r = self.select()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.sm_process(r.stdout.strip())
        c = self.call('confirm')
        self.assertEqual(c.returncode, 0, c.stderr)
        self.assertEqual((self.state()['probation'], self.state()['confirmed_boot']), ('yes', BOOTS[0]))
        shutil.rmtree(self.root / 'proc/266')

    def confirmed_boot(self, n):
        """Boot n selects and is confirmed 90 s later; probation ends for it."""
        self.boot(n)
        r = self.select()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.sm_process(r.stdout.strip())
        c = self.call('confirm')
        self.assertEqual(c.returncode, 0, c.stderr)
        shutil.rmtree(self.root / 'proc/266')
        return r

    def tree(self):
        """Every entry under the fixture root: type, mode and content."""
        out = {}
        for p in sorted(self.root.rglob('*')):
            st = p.lstat()
            out[str(p.relative_to(self.root))] = (st.st_mode, os.readlink(p) if p.is_symlink() else
                                                  p.read_bytes() if p.is_file() else None)
        return out

    def install_waa(self):
        for d in ('waa', 'waa/ap'):
            (self.root / BASE / d).mkdir(exist_ok=True)
            (self.root / BASE / d).chmod(0o700)
        for name, data in PAYLOAD:
            self.put(BASE + '/waa/' + name, data, 0o700 if name in EXEC else 0o600)
        self.put(BASE + '/waa/payload.sha256', ''.join('%s  %s\n' % (sha(d), n) for n, d in PAYLOAD).encode())
        self.put(BASE + '/waa/BdsConfiguration.xml', XML)
        self.put(BASE + '/waa/BdsConfiguration.xml.sha256', (sha(XML) + '\n').encode())
        self.put(BASE + '/guard/normal.waa.trial', self.candidate.encode())

    def g(self, name):
        return self.root / BASE / 'guard' / name

    def faulty(self, spec, **extra):
        if self.fault is None:
            self.skipTest('host-only: LD_PRELOAD errno interposer (no ARM runner, cc present)')
        return dict(self.env, LD_PRELOAD=str(self.fault), WAA_FAULT=spec, **extra)

    def waa_arm(self, expect='ok', env=None, rc=None, new=True):
        """`waa-arm new`: each test step is an explicit new decision (a plain
        `waa-arm` after an earlier claimed request is refused: previous_grant)."""
        r = self.call('waa-arm', *(['new'] if new else []), env=env)
        if expect is not None:
            self.assertEqual(r.stdout, 'waa_arm=%s\n' % expect, r.stderr)
        self.assertEqual(r.returncode, rc if rc is not None else (0 if expect == 'ok' else 2), r.stdout + r.stderr)
        if expect == 'ok':
            self.assertTrue(self.g('waa-arm').is_file())
        return r

    def last(self):
        lines = self.g('waa-last').read_text().splitlines()
        self.assertEqual(lines[0], 'mx5dr-waa-v1')
        return dict(line.split('=', 1) for line in lines[1:])

    def record(self, n, reason, committed='no', trial='none'):
        self.assertEqual(self.last(), dict(boot_id=BOOTS[n], requested='yes', committed=committed, reason=reason,
                                           trial=trial))

    def staged(self, n, name='sm.conf', env=None):
        self.boot(n)
        r = self.select(name, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertRegex(r.stdout, r'/tmp/mx5dr-trial-[A-Za-z0-9]{6}/sm\.conf\n$')
        return r, pathlib.Path(r.stdout.strip()).read_text()

    def expect_wireless(self, n):
        r, text = self.staged(n)
        self.assertEqual(text, self.candidate)
        self.assertEqual(text.count(WAA_TOKEN + ':' + TOKEN + ':'), 1)
        self.record(n, 'ok', 'yes', r.stdout.strip())
        self.assertFalse(self.g('waa-arm').exists())
        self.assertTrue(self.g('waa-consumed').is_file())
        self.assertEqual(self.state()['attempt_trial'], r.stdout.strip())
        self.assertRegex(self.g('bt-last').read_text(), 'use=no\nreason=(off|not_installed)\n$')
        return r

    def expect_canonical(self, n, reason, name='sm.conf', env=None):
        r, text = self.staged(n, name, env)
        self.assertEqual(text, self.wcp_canonical if name == 'sm_WCP.conf' else self.canonical)
        self.assertNotIn('/waa/', text)
        if reason is None:
            self.assertFalse(self.g('waa-last').exists() and self.last()['boot_id'] == BOOTS[n])
        else:
            self.record(n, reason)
            self.assertFalse(self.g('waa-arm').exists())
        return r

    def status(self):
        out = self.call('status').stdout
        return dict(line.split('=', 1) for line in out.splitlines() if line.startswith('waa_'))

    def ok_status(self, **kw):
        want = dict(waa_arm='absent', waa_inputs='ok', waa_state='ok', waa_this_boot='none')
        want.update(kw)
        self.assertEqual(self.status(), want)

    # ---- the authorized boot ------------------------------------------------
    def test_one_authorized_later_boot_is_wireless_exactly_once(self):
        self.ok_status()
        self.waa_arm()
        arm = self.g('waa-arm').read_text()
        self.assertEqual(arm, 'mx5dr-waa-arm-v1\nboot_id=%s\ncandidate=%s\nxml=%s\nmanifest=%s\n' % (
            BOOTS[0], sha(self.candidate.encode()), sha(XML),
            sha((self.root / BASE / 'waa/payload.sha256').read_bytes())))
        self.assertEqual(self.g('waa-arm').stat().st_mode & 0o777, 0o600)
        self.ok_status(waa_arm='pending')
        r = self.expect_wireless(1)
        self.assertEqual(self.g('waa-consumed').read_text(), arm)
        self.ok_status(waa_arm='consumed', waa_this_boot='yes:ok')
        # The usual aa-dr confirmation works on the wireless trial.
        self.sm_process(r.stdout.strip())
        self.assertEqual(self.call('confirm').returncode, 0)
        self.assertEqual(self.state()['confirmed_boot'], BOOTS[1])
        # Another authorization in the active wireless boot is refused.
        self.waa_arm('active_this_boot')
        for n in (2, 3):
            self.expect_canonical(n, None)
            self.assertEqual(self.status()['waa_this_boot'], 'none')
            self.sm_process(self.state()['attempt_trial'])
            self.assertEqual(self.call('confirm').returncode, 0)
        self.assertEqual(self.last()['boot_id'], BOOTS[1])  # nothing written without an authorization

    def test_same_boot_second_selection_declines_wireless(self):
        self.waa_arm()
        self.expect_wireless(1)
        record = self.g('waa-last').read_bytes()
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(r.stdout, '')
        self.assertEqual(self.g('waa-last').read_bytes(), record)
        # A forged second authorization in that boot is claimed by a same-boot
        # invocation; the boot's committed record (naming its trial) stays.
        self.put(BASE + '/guard/waa-arm', self.g('waa-consumed').read_bytes())
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        self.assertFalse(self.g('waa-arm').exists())
        self.assertEqual(self.g('waa-last').read_bytes(), record)
        self.expect_canonical(2, None)

    def test_installing_boot_is_ineligible_and_consumes(self):
        self.staged(1)
        self.boot(2)
        self.waa_arm()
        self.expect_canonical(2, 'installing_boot')
        self.expect_canonical(3, None)

    def test_selection_declined_by_aa_dr_consumes_the_authorization(self):
        self.waa_arm()
        r = self.select()                     # the enabling boot never selects
        self.assertNotEqual(r.returncode, 0)
        self.record(0, 'product_declined')
        self.assertFalse(self.g('waa-arm').exists())
        self.expect_canonical(1, None)
        self.waa_arm()
        self.put('jci/sm/sm.conf', (test_guard.CFG + '<!-- other tool -->').encode())
        self.boot(2)
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        self.record(2, 'product_declined')
        self.assertFalse(self.g('waa-arm').exists())

    def test_wcp_consumes_and_never_gets_a_candidate(self):
        self.waa_arm()
        self.expect_canonical(1, 'wcp', name='sm_WCP.conf')
        self.expect_canonical(2, None)

    # ---- U1: the claim comes first ------------------------------------------
    def test_claim_precedes_every_other_step(self):
        """A stall or kill anywhere after the guard lock leaves no request for
        a later boot: reset-report processing, after the IMU record, at the
        deadline. Only a cut before the claim rename leaves it (nothing else
        has run then: not even the stale-temporary cleanup)."""
        n = 1
        for stage in ('reports', 'bt-recorded', 'fsync'):
            with self.subTest(stage=stage):
                self.waa_arm()
                self.boot(n)
                r = self.select(env=dict(self.env, MX5DR_GUARD_HANG=stage, MX5DR_GUARD_ALARM='2'))
                self.assertEqual((r.returncode, r.stdout), (-signal.SIGALRM, ''))
                self.assertFalse(self.g('waa-arm').exists(), stage)
                if stage != 'fsync':   # the first fsync is the claim's own barrier
                    self.record(n, 'claimed')
                self.expect_canonical(n + 1, None)
                n += 2
        self.waa_arm()
        stale = self.g('.persist-state.4242')
        stale.write_text('x')
        stale.chmod(0o600)
        self.boot(n)
        r = self.select(env=dict(self.env, MX5DR_GUARD_HANG='waa-consume', MX5DR_GUARD_ALARM='2'))
        self.assertEqual((r.returncode, r.stdout), (-signal.SIGALRM, ''))
        self.assertTrue(self.g('waa-arm').is_file())     # documented residual: cut before the claim
        self.assertTrue(stale.exists())                 # nothing else ran before the claim
        self.assertNotEqual(self.last()['boot_id'], BOOTS[n])

    def test_claim_postconditions(self):
        n = 1
        # Directory at the claim destination: the pending name is revoked.
        self.g('waa-consumed').mkdir()
        self.waa_arm()
        self.expect_canonical(n, 'claim_failed_revoked')
        self.g('waa-consumed').rmdir()
        # Two names of one inode: a "successful" rename leaves both; refused.
        n += 1
        self.waa_arm()
        os.link(self.g('waa-arm'), self.g('waa-consumed'))
        self.expect_canonical(n, 'claim_failed_revoked')
        self.assertTrue(self.g('waa-consumed').exists())
        # A claimed entry with a second link elsewhere: not a usable request.
        n += 1
        self.g('waa-consumed').unlink()
        self.waa_arm()
        os.link(self.g('waa-arm'), self.g('spare-link'))
        self.expect_canonical(n, 'arm_invalid')
        # The rename itself fails (test seam): revoked, checked.
        n += 1
        self.waa_arm()
        self.expect_canonical(n, 'claim_failed_revoked', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-claim-rename'))
        # Even the revocation fails: recorded as unresolved, never wireless.
        n += 1
        self.waa_arm()
        r, text = self.staged(n, env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-claim-rename,waa-revoke'))
        self.assertEqual(text, self.canonical)
        self.assertEqual(self.last()['reason'], 'claim_unresolved')
        # The claim's directory fsync fails: the rename happened, durability is
        # unknown: never wireless in this invocation.
        n += 1
        self.waa_arm()
        self.expect_canonical(n, 'claim_unsynced', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-consume'))

    # ---- U2: arming acknowledgement and cancellation ------------------------
    def test_arming_acknowledgement_failure_revokes(self):
        devfull = open('/dev/full', 'w')
        r = subprocess.run(self.command + ['waa-arm'], env=self.env, stdout=devfull, stderr=subprocess.PIPE, text=True)
        devfull.close()
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertFalse(self.g('waa-arm').exists())
        rd, wr = os.pipe()
        os.close(rd)
        r = subprocess.run(self.command + ['waa-arm'], env=self.env, stdout=wr, stderr=subprocess.PIPE, text=True)
        os.close(wr)
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertFalse(self.g('waa-arm').exists())
        # The revocation after a lost acknowledgement is itself unconfirmed: rc 3.
        devfull = open('/dev/full', 'w')
        r = subprocess.run(self.command + ['waa-arm'], env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-arm-cancel'),
                           stdout=devfull, stderr=subprocess.PIPE, text=True)
        devfull.close()
        self.assertEqual(r.returncode, 3)
        self.assertIn('unable to confirm durable rollback', r.stderr)
        # A killed arming (after its rename): pending, visible to status.
        self.g('waa-arm').unlink(missing_ok=True)
        r = self.call('waa-arm', env=dict(self.env, MX5DR_GUARD_HANG='waa-armed', MX5DR_GUARD_ALARM='2'))
        self.assertEqual((r.returncode, r.stdout), (-signal.SIGALRM, ''))
        self.assertEqual(self.status()['waa_arm'], 'pending')

    def test_cancel(self):
        r = self.call('waa-cancel')
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_cancel=absent\n'))
        self.waa_arm()
        r = self.call('waa-cancel')
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_cancel=revoked\n'))
        self.assertFalse(self.g('waa-arm').exists())
        self.g('waa-arm').mkdir()                        # odd entry: removed too
        self.assertEqual(self.call('waa-cancel').stdout, 'waa_cancel=revoked\n')
        self.waa_arm()
        r = self.call('waa-cancel', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-cancel'))
        self.assertEqual((r.returncode, r.stdout), (3, 'waa_cancel=unconfirmed\n'))
        # It waits for a guard invocation holding the lock (bounded, 5 tries).
        self.waa_arm()
        self.boot(1)
        p = subprocess.Popen(self.command + ['select', '/jci/sm/sm.conf'], text=True, stdout=subprocess.PIPE,
                             env=dict(self.env, MX5DR_GUARD_HANG='bt-recorded', MX5DR_GUARD_ALARM='2'))
        time.sleep(0.5)
        r = self.call('waa-cancel')
        p.communicate()
        self.assertEqual(r.returncode, 0)
        self.assertIn(r.stdout, ('waa_cancel=absent\n',))   # the selection had claimed it

    # ---- U4: the daemon's own admission --------------------------------------
    def clear_state(self):
        s = self.wstate
        if s.is_symlink() or s.is_file():
            s.unlink()
        elif s.exists():
            s.chmod(0o700)
            for p in s.iterdir():
                if p.is_dir() and not p.is_symlink():
                    shutil.rmtree(p)
                else:
                    p.unlink()
            s.rmdir()
        s.mkdir(mode=0o700)
        s.chmod(0o700)

    def test_daemon_admission_state_directory(self):
        s = self.wstate
        cases = [('state_missing', lambda: s.rmdir()),
                 ('state_invalid', lambda: s.chmod(0o755)),
                 ('state_invalid', lambda: s.chmod(0o710)),
                 ('state_unreadable', lambda: (s.rmdir(), s.write_text('x'))),
                 ('state_unreadable', lambda: (s.rmdir(), s.symlink_to(self.root / 'tmp'))),
                 ('waa_bt_fail', lambda: (s / 'bt-fail').write_text('x')),
                 ('waa_bt_fail', lambda: (s / 'bt-fail').symlink_to('/nonexistent')),
                 ('waa_disabled', lambda: (s / 'disable-next-start').mkdir()),
                 ('daemon_stop', lambda: (s / 'daemon.stop').write_text(''))]
        if os.geteuid() != 0:
            cases.append(('state_unreadable', lambda: s.chmod(0)))
        n = 1
        for reason, make in cases:
            with self.subTest(case=n, reason=reason):
                if reason != 'daemon_stop':
                    make()
                    self.waa_arm(reason)
                    self.assertEqual(self.status()['waa_state'], reason)
                    self.clear_state()
                self.waa_arm()
                make()
                self.expect_canonical(n, reason)
                self.clear_state()
                n += 1
        # Only an explicit new authorization retires a cooperative stop request
        # (a file, a link or an empty directory), never the incident latches.
        for make in (lambda: (s / 'daemon.stop').write_text(''), lambda: (s / 'daemon.stop').mkdir(),
                     lambda: (s / 'daemon.stop').symlink_to('/nonexistent')):
            make()
            self.waa_arm()
            self.assertFalse(os.path.lexists(s / 'daemon.stop'))
            self.call('waa-cancel')
        (s / 'daemon.stop').mkdir()
        (s / 'daemon.stop/x').write_text('x')
        self.waa_arm('daemon_stop')
        shutil.rmtree(s / 'daemon.stop')
        (s / 'bt-fail').write_text('x')
        (s / 'daemon.stop').write_text('')
        self.waa_arm('waa_bt_fail')
        self.assertTrue((s / 'bt-fail').exists() and (s / 'daemon.stop').exists())
        self.clear_state()
        (s / 'credentials').write_text('other daemon files do not matter')
        self.waa_arm()
        self.expect_wireless(n)

    # ---- U6: IMU evidence ----------------------------------------------------
    def test_imu_states(self):
        bt_off = self.root / BASE / 'bt-off'
        bt_off.unlink()
        self.waa_arm('imu_on')
        bt_off.write_text('off\n')
        self.waa_arm()
        bt_off.unlink()
        r, text = self.staged(1)
        self.assertEqual(text, self.normal)
        self.assertEqual(self.last()['reason'], 'imu_on')
        self.assertIn('use=yes\nreason=ok\n', self.g('bt-last').read_text())
        bt_off.write_text('off\n')
        n = 2
        for record in (BASE + '/guard/bt-fail', BASE + '/logs/bt-fail'):
            with self.subTest(record=record):
                path = self.root / record
                path.write_text('mx5dr-bt-fail-v1\nboot_id=x\nreason=reset_after_bt\n')
                self.waa_arm('imu_failed')
                path.unlink()
                self.waa_arm()
                path.write_text('mx5dr-bt-fail-v1\nboot_id=x\nreason=reset_after_bt\n')
                self.expect_canonical(n, 'imu_failed')
                path.unlink()
                n += 1
        self.waa_arm()
        bt_off.unlink()
        (self.root / BASE / 'bt/BdsConfiguration.xml').write_bytes(BT_XML + b' ')
        self.expect_canonical(n, 'imu_not_off')
        bt_off.write_text('off\n')
        (self.root / BASE / 'bt/BdsConfiguration.xml').write_bytes(BT_XML)
        for p, text in (('normal.trial', self.canonical), ('wcp.trial', self.wcp_canonical)):
            self.put(BASE + '/guard/' + p, text.encode())
        bt_off.unlink()
        self.enable()                       # menu 1 again: probation again (adv3 fix A1)
        self.waa_arm('probation')
        self.confirmed_boot(n + 1)
        self.waa_arm()
        self.expect_wireless(n + 2)
        self.assertIn('use=no\nreason=not_installed\n', self.g('bt-last').read_text())

    def test_imu_off_needs_positive_evidence(self):
        """A bt-off lookup error counts as present for the IMU (unchanged) but
        is no proof of "off" for wireless."""
        env = self.faulty('stat:bt-off:%d:99' % EIO)
        self.waa_arm('imu_on', env=env)
        self.waa_arm()
        r, text = self.staged(1, env=env)
        self.assertEqual(text, self.canonical)               # the IMU argument still removed
        self.assertIn('use=no\nreason=off\n', self.g('bt-last').read_text())
        self.record(1, 'imu_not_off')

    def test_imu_reset_veto_survives_a_failed_record(self):
        """An IMU boot followed by an SM reset vetoes wireless in the judging
        invocation even when writing guard/bt-fail fails (errno interposer)."""
        bt_off = self.root / BASE / 'bt-off'
        bt_off.unlink()
        r, text = self.staged(1)
        self.assertEqual(text, self.normal)              # the IMU boot
        self.sm_process(r.stdout.strip())
        self.assertEqual(self.call('confirm').returncode, 0)
        bt_off.write_text('off\n')
        self.waa_arm()
        self.reset_during('IMU boot')
        self.expect_canonical(2, 'imu_failed', env=self.faulty('create:.bt-fail.:%d:9' % ENOSPC))
        self.assertFalse(self.g('bt-fail').exists())
        self.assertEqual(self.state()['previous'], 'failed_reset')

    # ---- round 3 -------------------------------------------------------------
    def test_cancel_is_a_checked_recovery_operation(self):
        """M1: the directory barrier is performed and checked also when the
        name is already gone, and a lost answer is not a success."""
        r = self.call('waa-cancel', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-cancel'))
        self.assertEqual((r.returncode, r.stdout), (3, 'waa_cancel=unconfirmed\n'))
        for kind in ('full', 'closed'):
            self.waa_arm()
            if kind == 'full':
                out = open('/dev/full', 'w')
            else:
                rd, wr = os.pipe()
                os.close(rd)
                out = wr
            r = subprocess.run(self.command + ['waa-cancel'], env=self.env, stdout=out, stderr=subprocess.PIPE)
            out.close() if kind == 'full' else os.close(out)
            self.assertEqual(r.returncode, 3, kind)
            self.assertFalse(self.g('waa-arm').exists())
        if not HOST_ONLY and shutil.which('strace'):
            r, lines, gd = self.strace(['waa-cancel'])
            self.assertEqual(r.stdout, 'waa_cancel=absent\n')
            self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd), self.first(lines, r'write\(1, "waa_cancel=absent'))

    def test_pending_is_reported_before_a_product_refusal(self):
        self.waa_arm()
        (self.root / BASE / 'logs/disable-next-start').write_text('x')
        self.waa_arm('pending')

    def test_a_repeated_press_never_arms_again(self):
        """M1: after an intervening (WCP) boot consumed the first request, the
        same action is refused; only `waa-arm new` (a new decision) arms."""
        self.waa_arm(new=False)
        self.expect_canonical(1, 'wcp', name='sm_WCP.conf')
        self.waa_arm('previous_grant', new=False)
        self.assertFalse(self.g('waa-arm').exists())
        self.waa_arm()

    def test_wireless_only_stalls_stay_in_the_budget(self):
        """M3: the IMU-file and state-directory lookups run in the worker."""
        for n, stage in enumerate(('waa', 'waa-state'), start=1):
            with self.subTest(stage=stage):
                self.waa_arm()
                started = time.monotonic()
                self.expect_canonical(n, 'inputs_timeout',
                                      env=dict(self.env, MX5DR_GUARD_HANG=stage, MX5DR_GUARD_WAA_BUDGET='1'))
                self.assertLess(time.monotonic() - started, 8)

    def test_worker_answer_must_be_complete(self):
        for n, (seam, reason) in enumerate((('waa-short-answer', 'inputs_failed'), ('waa-truncate', 'inputs_failed'),
                                            ('waa-fork', 'inputs_unavailable')), start=1):
            with self.subTest(seam=seam):
                self.waa_arm()
                self.expect_canonical(n, reason, env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC=seam))
        self.waa_arm()
        self.expect_wireless(4)

    def test_worker_holds_no_parent_descriptor(self):
        """M3: a worker that outlives a killed parent holds neither the guard
        lock nor the output pipe."""
        self.waa_arm()
        self.boot(1)
        p = subprocess.Popen(self.command + ['select', '/jci/sm/sm.conf'], stdout=subprocess.PIPE,
                             env=dict(self.env, MX5DR_GUARD_HANG='waa', MX5DR_GUARD_WAA_BUDGET='5'))
        time.sleep(1.0)
        p.kill()
        started = time.monotonic()
        p.stdout.read()                      # EOF at once: no worker keeps the pipe
        p.wait()
        self.assertLess(time.monotonic() - started, 1.0)
        r = self.call('waa-cancel')          # the lock is free at once
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_cancel=absent\n'))
        self.assertLess(time.monotonic() - started, 1.5)

    def test_daemon_storage_state_that_cannot_work(self):
        """M4: what storage_open would fail on, checked cheaply in the worker."""
        import fcntl
        s = self.wstate
        n = 1
        held = open(s / 'lock', 'w')
        fcntl.flock(held, fcntl.LOCK_EX)
        cases = [('daemon_lock_held', lambda: None),
                 ('state_unusable', lambda: (held.close(), (s / 'lock').unlink(), (s / 'lock').mkdir())),
                 ('state_unusable', lambda: ((s / 'lock').rmdir(), (s / 'state').mkdir())),
                 ('state_unusable', lambda: ((s / 'state').rmdir(), (s / 'state').symlink_to('/nonexistent')))]
        for reason, make in cases:
            with self.subTest(case=n):
                make()
                self.waa_arm(reason)
                self.assertEqual(self.status()['waa_state'], reason)
                n += 1
        (s / 'state').unlink()
        (s / 'state').write_text('ordinary daemon state\n')
        (s / 'lock').write_text('')
        s.chmod(0o2700)                      # the daemon masks 0777: accepted like it
        self.waa_arm()
        self.expect_wireless(1)

    def test_receipt_fields_are_exact(self):
        self.waa_arm()
        self.expect_wireless(1)
        good = self.g('waa-last').read_text()
        self.g('waa-last').write_text(good.replace('requested=yes', 'requested=yesX'))
        self.assertEqual(self.status()['waa_this_boot'], 'none')
        self.g('waa-last').write_text(good)
        self.assertEqual(self.status()['waa_this_boot'], 'yes:ok')

    # ---- U5: an optional stall costs only wireless ---------------------------
    def test_optional_stall_publishes_canonical(self):
        self.waa_arm()
        started = time.monotonic()
        self.expect_canonical(1, 'inputs_timeout',
                              env=dict(self.env, MX5DR_GUARD_HANG='waa', MX5DR_GUARD_WAA_BUDGET='1'))
        self.assertLess(time.monotonic() - started, 8)
        # Not enough time left for the optional work: canonical at once.
        self.waa_arm()
        self.expect_canonical(2, 'no_time', env=dict(self.env, MX5DR_GUARD_ALARM='3'))
        # A FIFO in place of an optional file is rejected by type, never waited on.
        self.waa_arm()
        xml = self.root / BASE / 'waa/BdsConfiguration.xml'
        xml.unlink()
        os.mkfifo(xml, 0o600)
        started = time.monotonic()
        self.expect_canonical(3, 'xml_unreadable')
        self.assertLess(time.monotonic() - started, 3)

    # ---- U7: status truthfulness ---------------------------------------------
    def test_status_is_validated(self):
        waa = self.root / BASE / 'waa'
        (waa / 'waa-daemon').chmod(0o600)                # lost execute bit
        self.assertEqual(self.status()['waa_inputs'], 'payload_invalid')
        self.waa_arm('payload_invalid')
        (waa / 'waa-daemon').chmod(0o700)
        (waa / 'ap/ap.sh').chmod(0o600)
        self.waa_arm('payload_invalid')
        (waa / 'ap/ap.sh').chmod(0o700)
        self.waa_arm()
        # A consistent reserialization after arming: pending, but not ok.
        (waa / 'BdsConfiguration.xml').write_bytes(XML + b'\n')
        (waa / 'BdsConfiguration.xml.sha256').write_text(sha(XML + b'\n') + '\n')
        self.assertEqual(self.status()['waa_inputs'], 'xml_changed')
        self.expect_canonical(1, 'xml_changed')
        # Only a fully valid record of this boot is reported.
        good = self.g('waa-last').read_text()
        for bad in (good.replace('trial=none', 'trial=/etc/passwd'),
                    good.replace('committed=no', 'committed=yes'),
                    good.replace('reason=xml_changed', 'reason=Bad'), good + 'x=1\n'):
            self.g('waa-last').write_text(bad)
            self.assertEqual(self.status()['waa_this_boot'], 'none', bad)

    # ---- each optional input -------------------------------------------------
    def test_each_input_changed_after_authorization_publishes_canonical(self):
        waa = self.root / BASE / 'waa'
        manifest = waa / 'payload.sha256'

        def payload_and_manifest():
            (waa / 'waa-daemon').write_bytes(b'other daemon')
            manifest.write_text(''.join('%s  %s\n' % (sha((waa / n).read_bytes()), n) for n, _ in PAYLOAD))

        cases = [
            ('candidate_changed', lambda: self.g('normal.waa.trial').write_text(self.candidate + ' ')),
            ('xml_invalid', lambda: (waa / 'BdsConfiguration.xml').write_bytes(XML + b' ')),
            ('xml_invalid', lambda: (waa / 'BdsConfiguration.xml.sha256').write_text(sha(XML).upper() + '\n')),
            ('xml_changed', lambda: ((waa / 'BdsConfiguration.xml').write_bytes(XML + b' '),
                                     (waa / 'BdsConfiguration.xml.sha256').write_text(sha(XML + b' ') + '\n'))),
            ('manifest_changed', payload_and_manifest),
            ('manifest_changed', lambda: manifest.write_text(manifest.read_text() + '\n')),
        ] + [('payload_invalid', (lambda name: lambda: (waa / name).write_bytes((waa / name).read_bytes() + b'x'))(n))
             for n, _ in PAYLOAD] + [
            ('payload_invalid', lambda: (waa / 'ap/lib.sh').write_bytes(b'')),  # truncated
        ]
        for n, (reason, mutate) in enumerate(cases, start=1):
            with self.subTest(case=n, reason=reason):
                saved = {p: (p.read_bytes(), p.stat().st_mode) for p in
                         [self.g('normal.waa.trial'), manifest] + list(waa.rglob('*')) if p.is_file()}
                self.waa_arm()
                mutate()
                self.assertEqual(self.status()['waa_inputs'], reason)    # checked against the pending arm
                self.expect_canonical(n, reason)
                for p, (b, m) in saved.items():
                    p.write_bytes(b)
                    p.chmod(m & 0o777)
                self.assertEqual(self.status()['waa_inputs'], 'ok')
        self.waa_arm()
        self.expect_wireless(len(cases) + 1)

    def test_candidate_must_be_canonical_plus_exactly_two_differences(self):
        cand = self.g('normal.waa.trial')
        bad = [self.canonical,
               self.candidate.replace(WAA_TOKEN + ':' + TOKEN, TOKEN + ':' + WAA_TOKEN),
               self.candidate.replace('-configFilePath ' + WAA_XML, '-configFilePath ' + WAA_XML.replace('waa/', 'bt/')),
               self.candidate.replace('</services>', '<!-- extra -->\n</services>'),
               self.candidate.replace(' -configFilePath ' + WAA_XML, ''),
               wireless_form(self.normal)]
        for n, text in enumerate(bad, start=1):
            with self.subTest(case=n):
                cand.write_text(text)
                self.waa_arm('candidate_mismatch')
                self.assertEqual(self.status()['waa_inputs'], 'candidate_mismatch')
                r = self.call('waa-check')
                self.assertEqual((r.returncode, r.stdout), (1, 'waa_inputs=candidate_mismatch\n'))
        cand.write_text(self.candidate)
        self.assertEqual(self.call('waa-check').stdout, 'waa_inputs=ok\n')
        for p in ('normal.trial', 'wcp.trial'):
            self.put(BASE + '/guard/' + p, self.normal.replace('</services>', '<!-- ' + WAA_TOKEN + ' -->\n</services>').encode())
        self.enable()
        self.waa_arm('candidate_mismatch')

    def test_permission_ownership_and_type_violations(self):
        waa = self.root / BASE / 'waa'
        cases = [
            ('payload_invalid', lambda: (waa / 'waa-daemon').chmod(0o720)),
            ('payload_invalid', lambda: (waa / 'ap/lib.sh').chmod(0o602)),
            ('payload_invalid', lambda: ((waa / 'ap/ap.sh').rename(waa / 'ap/ap.saved'),
                                         (waa / 'ap/ap.sh').symlink_to(waa / 'ap/ap.saved'))),
            ('payload_invalid', lambda: (waa / 'ap').chmod(0o770)),
            ('xml_unreadable', lambda: waa.chmod(0o770)),
            ('xml_unreadable', lambda: (waa / 'BdsConfiguration.xml').chmod(0o666)),
            ('manifest_unreadable', lambda: (waa / 'payload.sha256').chmod(0o622)),
            ('candidate_unreadable', lambda: self.g('normal.waa.trial').chmod(0o660)),
        ]
        for n, (reason, mutate) in enumerate(cases, start=1):
            with self.subTest(case=n, reason=reason):
                self.waa_arm()
                mutate()
                self.waa_arm(None)
                self.expect_canonical(n, reason)
                self.waa_arm(reason)
                for p in [waa, waa / 'ap']:
                    p.chmod(0o700)
                if (waa / 'ap/ap.saved').exists():
                    (waa / 'ap/ap.sh').unlink()
                    (waa / 'ap/ap.saved').rename(waa / 'ap/ap.sh')
                for name, _ in PAYLOAD:
                    (waa / name).chmod(0o700 if name in EXEC else 0o600)
                for p in (waa / 'payload.sha256', waa / 'BdsConfiguration.xml', self.g('normal.waa.trial')):
                    p.chmod(0o600)
        self.waa_arm()
        self.expect_wireless(len(cases) + 1)

    def test_oversized_and_absent_payload(self):
        waa = self.root / BASE / 'waa'
        big = b'x' * (2 * 1024 * 1024 + 1)
        (waa / 'libwaa-jciaapa.so').write_bytes(big)
        (waa / 'payload.sha256').write_text(''.join('%s  %s\n' % (sha((waa / n).read_bytes()), n) for n, _ in PAYLOAD))
        self.waa_arm('payload_invalid')
        (waa / 'libwaa-jciaapa.so').write_bytes(b'x' * (2 * 1024 * 1024))
        (waa / 'payload.sha256').write_text(''.join('%s  %s\n' % (sha((waa / n).read_bytes()), n) for n, _ in PAYLOAD))
        self.waa_arm()
        (waa / 'libwaa-jciaapa.so').write_bytes(big)
        self.expect_canonical(1, 'payload_invalid')
        good = ''.join('%s  %s\n' % (sha(d), n) for n, d in PAYLOAD)
        for name, data in PAYLOAD:
            (waa / name).write_bytes(data)
        lines = good.splitlines(True)
        for text in (''.join(lines[:3]), ''.join([lines[1], lines[0]] + lines[2:]), good + good.splitlines(True)[0],
                     good.replace('\n', '\r\n'), good.replace('  ', ' '), good + 'x' * 1100):
            (waa / 'payload.sha256').write_text(text)
            self.waa_arm('manifest_unreadable' if len(text) > 1024 else 'payload_invalid')
        (waa / 'payload.sha256').write_text(good)
        for p in sorted(waa.rglob('*'), reverse=True):
            p.rmdir() if p.is_dir() else p.unlink()
        waa.rmdir()
        self.g('normal.waa.trial').unlink()
        self.ok_status(waa_arm='consumed', waa_inputs='absent', waa_this_boot='no:payload_invalid')
        self.waa_arm('candidate_unreadable')
        forged = 'mx5dr-waa-arm-v1\nboot_id=%s\ncandidate=%s\nxml=%s\nmanifest=%s\n' % (BOOTS[0], 'a' * 64, 'b' * 64, 'c' * 64)
        self.put(BASE + '/guard/waa-arm', forged.encode())
        self.expect_canonical(2, 'candidate_unreadable')

    def test_malformed_authorization(self):
        self.waa_arm()
        good = self.g('waa-arm').read_text()
        self.g('waa-arm').unlink()
        bad = [good[:-1], good + '\n', good.replace('mx5dr-waa-arm-v1', 'mx5dr-waa-arm-v2'),
               good.replace('boot_id=', 'boot_id=x'), good.replace('candidate=', 'candidate=A'),
               good.upper(), 'garbage\n', '', good.replace('\nxml=', '\nmanifest=')]
        n = 1
        for text in bad:
            with self.subTest(case=n):
                self.put(BASE + '/guard/waa-arm', text.encode())
                self.assertEqual(self.status()['waa_arm'], 'invalid')
                self.expect_canonical(n, 'arm_invalid')
                n += 1
        self.waa_arm()
        self.g('waa-arm').chmod(0o620)
        self.expect_canonical(n, 'arm_invalid')
        self.waa_arm()
        self.g('waa-arm').rename(self.g('elsewhere'))
        self.g('waa-arm').symlink_to(self.g('elsewhere'))
        self.expect_canonical(n + 1, 'arm_invalid')
        self.assertTrue(self.g('waa-consumed').is_symlink())
        # A directory as the pending entry: renamed away like any entry.
        self.g('waa-consumed').unlink()
        self.g('waa-arm').mkdir()
        self.expect_canonical(n + 2, 'arm_invalid')
        self.assertEqual(self.status()['waa_arm'], 'consumed')

    # ---- durability, injected errors, cuts -----------------------------------
    def test_fsync_failures_never_publish_wireless(self):
        n = 1
        for stage, reason in (('waa-commit', 'record_failed'), ('persist-state', None), ('last-boot', None)):
            with self.subTest(stage=stage):
                self.waa_arm()
                self.boot(n)
                r = self.select(env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC=stage))
                self.assertFalse(self.g('waa-arm').exists())
                if reason:
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
                    self.record(n, reason)
                else:
                    self.assertNotEqual(r.returncode, 0)
                    self.assertEqual(r.stdout, '')
                    self.record(n, 'state_write_failed')
                self.assertFalse([p for p in (self.root / 'tmp').glob('mx5dr-trial-*/sm.conf')
                                  if p.read_text() == self.candidate])
                n += 1
        self.waa_arm()
        self.boot(n)
        r = self.select(env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-last'))
        self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
        self.assertFalse(self.g('waa-arm').exists())
        self.assertEqual(self.last()['committed'], 'no')
        self.expect_canonical(n + 1, None)

    def test_injected_errno_on_each_write_and_rename(self):
        """EROFS/EIO/ENOSPC from an LD_PRELOAD interposer (not a guard seam)."""
        self.faulty('')
        r = self.call('waa-arm', env=self.faulty('create:.waa-arm.:%d:1' % ENOSPC))
        self.assertEqual(r.returncode, 2)
        self.assertFalse(self.g('waa-arm').exists())
        r = self.call('waa-arm', env=self.faulty('rename:->waa-arm:%d:1' % EIO))
        self.assertEqual(r.returncode, 2)
        self.assertFalse(self.g('waa-arm').exists())
        cases = [('rename:waa-arm->waa-consumed:%d:1' % EROFS, 'claim_failed_revoked'),
                 ('write:/.waa-last.:%d:1' % EIO, 'record_failed'),
                 ('write:mx5dr-trial-:%d:1' % ENOSPC, 'trial_write_failed'),
                 ('rename:.waa-last.:%d:2' % EIO, None)]
        for n, (spec, reason) in enumerate(cases, start=1):
            with self.subTest(spec=spec):
                self.waa_arm()
                self.boot(n)
                r = self.select(env=self.faulty(spec))
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
                self.assertFalse(self.g('waa-arm').exists())
                if reason:
                    self.record(n, reason)
        for n, spec in enumerate(('rename:.persist-state.:%d:1' % EIO, 'rename:.last-boot.:%d:1' % ENOSPC), start=10):
            with self.subTest(spec=spec):
                self.waa_arm()
                self.boot(n)
                r = self.select(env=self.faulty(spec))
                self.assertEqual((r.returncode != 0, r.stdout), (True, ''))
                self.record(n, 'state_write_failed')

    def test_full_or_closed_stdout_on_select(self):
        for n, kind in ((1, 'full'), (2, 'closed')):
            with self.subTest(kind=kind):
                self.waa_arm()
                self.boot(n)
                if kind == 'full':
                    out = open('/dev/full', 'w')
                    r = subprocess.run(self.command + ['select', '/jci/sm/sm.conf'], env=self.env, stdout=out,
                                       stderr=subprocess.PIPE, text=True)
                    out.close()
                else:
                    rd, wr = os.pipe()
                    os.close(rd)
                    r = subprocess.run(self.command + ['select', '/jci/sm/sm.conf'], env=self.env, stdout=wr,
                                       stderr=subprocess.PIPE, text=True)
                    os.close(wr)
                self.assertEqual(r.returncode, 2, r.stderr)
                self.record(n, 'print_failed')

    def test_power_cut_after_the_claim(self):
        n = 1
        for stage, record in (('waa-consumed', None), ('waa-staged', ('yes', 'ok'))):
            with self.subTest(stage=stage):
                self.waa_arm()
                self.boot(n)
                # The optional work needs more than the 3 s reserve: alarm 5 s.
                r = self.select(env=dict(self.env, MX5DR_GUARD_HANG=stage, MX5DR_GUARD_ALARM='5'))
                self.assertEqual((r.returncode, r.stdout), (-signal.SIGALRM, ''))
                self.assertFalse(self.g('waa-arm').exists())
                if record:
                    last = self.last()
                    self.assertEqual((last['boot_id'], last['committed'], last['reason']), (BOOTS[n],) + record)
                self.expect_canonical(n + 1, None)
                n += 2

    def test_concurrent_selection_publishes_at_most_one_wireless(self):
        self.waa_arm()
        self.boot(1)
        procs = [subprocess.Popen(self.command + ['select', '/jci/sm/sm.conf'], env=self.env, text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(8)]
        outs = [p.communicate()[0] for p in procs]
        self.assertEqual(sum(p.returncode == 0 for p in procs), 1)
        texts = [pathlib.Path(o.strip()).read_text() for o in outs if o.strip()]
        self.assertEqual(texts, [self.candidate])

    # ---- the actual syscall order (independent oracle) -----------------------
    def strace(self, args, env=None):
        if HOST_ONLY or not shutil.which('strace'):
            self.skipTest('host-only: strace oracle (no ARM runner, strace present)')
        log = pathlib.Path(self.tmp.name) / 'trace'
        r = subprocess.run(['strace', '-f', '-qq', '-s', '256', '-o', str(log), '-e',
                            'trace=openat,renameat,renameat2,rename,unlinkat,fsync,write'] + self.command + args,
                           env=env or self.env, text=True, capture_output=True)
        lines = log.read_text().splitlines()
        self.trace_lines = lines
        gdir = [m.group(1) for l in lines for m in [re.search(r'openat\(\d+, "guard", [^)]*O_DIRECTORY[^)]*\) = (\d+)', l)] if m]
        self.assertTrue(gdir, 'guard directory fd not found')
        return r, lines, gdir[0]

    def first(self, lines, pattern, after=-1):
        for i, l in enumerate(lines):
            if i > after and re.search(pattern, l):
                return i
        self.fail('missing in trace: ' + pattern)

    def test_syscall_order_oracle(self):
        self.waa_arm()
        self.boot(1)
        r, lines, gd = self.strace(['select', '/jci/sm/sm.conf'])
        self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.candidate)
        claim = self.first(lines, r'renameat2?\(\d+, "waa-arm", \d+, "waa-consumed"\)\s*= 0')
        barrier = self.first(lines, r'fsync\(%s\)\s*= 0' % gd, claim)
        # Nothing else of the selection before the claim and its barrier.
        for pat in (r'"normal\.trial"', r'"persist"', r'"\.bt-last\.', r'"bt-last"', r'"\.waa-last\.'):
            self.assertGreater(self.first(lines, pat), barrier, pat)
        self.assertLess(claim, self.first(lines, r'openat\([^"]*"[^"]*/data"'))      # before the reports
        positive = self.first(lines, r'renameat2?\(\d+, "\.waa-last\.\d+", \d+, "waa-last"\) = 0',
                              self.first(lines, r'openat\(AT_FDCWD, "[^"]*/mx5dr-trial-'))
        attempt = self.first(lines, r'renameat2?\(\d+, "\.persist-state\.\d+", \d+, "persist-state"\) = 0', positive)
        self.first(lines, r'fsync\(%s\)\s*= 0' % gd, positive)
        self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd, positive), attempt)
        boot = self.first(lines, r'renameat2?\(\d+, "\.last-boot\.\d+", \d+, "last-boot"\) = 0', attempt)
        out = self.first(lines, r'write\(1, ".*mx5dr-trial-', boot)
        self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd, boot), out)
        # waa-arm: the authorization's directory barrier precedes its acknowledgement.
        self.boot(2)                       # not the active wireless boot
        r, lines, gd = self.strace(['waa-arm', 'new'])
        armed = self.first(lines, r'renameat2?\(\d+, "\.waa-arm\.\d+", \d+, "waa-arm"\)\s*= 0')
        self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd, armed), self.first(lines, r'write\(1, "waa_arm=ok', armed))
        # waa-cancel: unlink, directory barrier, then the answer.
        r, lines, gd = self.strace(['waa-cancel'])
        gone = self.first(lines, r'unlinkat\(\d+, "waa-arm", 0\)\s*= 0')
        self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd, gone), self.first(lines, r'write\(1, "waa_cancel=revoked', gone))

    # ---- creation and the existing rules -------------------------------------
    def test_authorization_refusals_and_publication(self):
        self.waa_arm()
        self.waa_arm('pending')
        self.g('waa-arm').unlink()
        (self.root / BASE / 'logs/disable-next-start').write_text('x')
        self.waa_arm('product:runtime_disabled_pending')
        (self.root / BASE / 'logs/disable-next-start').unlink()
        self.g('persist').rename(self.g('persist.saved'))
        self.waa_arm('product:persist_unreadable')
        self.g('persist.saved').rename(self.g('persist'))
        self.put(BASE + '/guard/arm', b'x')
        self.waa_arm('product:arm_present')
        self.g('arm').unlink()
        r = self.call('waa-arm', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-arm'))
        self.assertEqual(r.returncode, 2)
        self.assertFalse(self.g('waa-arm').exists())
        r = self.call('waa-arm', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-arm,waa-arm-cancel'))
        self.assertEqual(r.returncode, 3)
        self.assertIn('unable to confirm durable rollback', r.stderr)
        self.assertFalse(self.g('waa-arm').exists())
        # Boot 0 was confirmed (past probation): two failed resets trip the product.
        self.staged(1)
        self.reset_during('boot1')
        self.staged(2)
        self.reset_during('boot2')
        self.product_boot(3, expect=False)
        self.waa_arm('product:tripped:reset_reports')
        for args in (('enable',), ('check',), ('verify',), ('status',), ('confirm',), ('waa-check',), ('waa-cancel',)):
            self.call(*args)
            self.assertFalse(self.g('waa-arm').exists(), args)

    def test_reset_in_the_wireless_boot_latches_the_wireless_fence(self):
        """adv3 fix A2: the wireless candidate is the product plus wireless, so a
        reset there belongs to the new part: the wireless fence, not the
        product's counters. The next ordinary boot still counts by the old rules."""
        self.waa_arm()
        self.expect_wireless(1)
        before = self.state()
        self.reset_during('wireless boot')
        r, text = self.staged(2)
        self.assertEqual(text, self.canonical)
        after = self.state()
        self.assertEqual((after['tripped'], after['previous'], after['fail_count']),
                         ('no', 'failed_wireless', before['fail_count']))
        self.assertEqual(after['recent'].count('R'), before['recent'].count('R'))
        self.assertEqual((self.wstate / 'disable-next-start').read_text(),
                         'reason=reset-in-wireless-boot boot=%s\n' % BOOTS[1])
        self.assertFalse(self.g('bt-fail').exists())
        self.waa_arm('waa_disabled')
        self.reset_during('ordinary boot')
        self.staged(3)
        self.assertEqual((self.state()['previous'], self.state()['fail_count']), ('failed_reset', '1'))

    def test_arming_in_probation_writes_nothing(self):
        """adv3 fix A1: refused like every other pre-claim refusal: no
        authorization, no receipt, no changed file, whatever stdout does."""
        self.boot(1)
        self.enable()                       # menu 1 (again): probation, nothing confirmed
        before = self.tree()
        self.waa_arm('probation', new=False)
        self.waa_arm('probation')
        self.assertEqual(self.tree(), before)
        with open('/dev/full', 'w') as devfull:
            r = subprocess.run(self.command + ['waa-arm', 'new'], env=self.env, stdout=devfull,
                               stderr=subprocess.PIPE, text=True)
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertEqual(self.tree(), before)
        self.assertEqual(self.status()['waa_arm'], 'consumed' if self.g('waa-consumed').exists() else 'absent')

    def test_stale_temporaries_of_the_new_records_are_removed(self):
        for name in ('.waa-arm.123', '.waa-last.4567'):
            self.put(BASE + '/guard/' + name, b'x')
        self.staged(1)
        self.assertFalse(list((self.root / BASE / 'guard').glob('.waa-*')))


class NoAuthorizationIsUnchanged(test_guard_persistent.Fixture):
    """Without guard/waa-arm the guard's outcomes are those of the guard before
    this unit (built from git REFERENCE), with or without waa files present."""

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.ref_build = tempfile.TemporaryDirectory()
        src = pathlib.Path(cls.ref_build.name) / 'src'
        for rel in ('src/guard/guard.cpp', 'src/runtime/sha256.cpp', 'src/runtime/sha256.h'):
            data = subprocess.run(['git', '-C', str(HERE), 'show', '%s:./%s' % (REFERENCE, rel)],
                                  check=True, capture_output=True).stdout
            (src / rel[4:]).parent.mkdir(parents=True, exist_ok=True)
            (src / rel[4:]).write_bytes(data)
        exe = pathlib.Path(cls.ref_build.name) / 'guard'
        subprocess.run(shlex.split(os.environ.get('GUARD_CXX', 'g++')) + shlex.split(os.environ.get('GUARD_ARCH_FLAGS', '')) +
                       ['-std=c++11', '-Wall', '-Wextra', '-Werror', '-DMX5DR_GUARD_TESTING',
                        str(src / 'guard/guard.cpp'), str(src / 'runtime/sha256.cpp'), '-o', str(exe)], check=True)
        cls.ref_command = shlex.split(os.environ.get('GUARD_RUNNER', '')) + [str(exe)]

    @classmethod
    def tearDownClass(cls):
        cls.ref_build.cleanup()
        super().tearDownClass()

    def scenario(self, with_waa):
        """Returns everything observable: rc, staged bytes, guard files, status."""
        trial = (self.root / BASE / 'guard/normal.trial').read_text()
        for p, a in (('normal.trial', ARG), ('wcp.trial', ' -wcp' + ARG)):
            self.put(BASE + '/guard/' + p, with_bds(trial, a).encode())
        (self.root / BASE / 'bt').mkdir()
        (self.root / BASE / 'bt').chmod(0o755)
        self.put(BASE + '/bt/BdsConfiguration.xml', BT_XML, 0o644)
        self.put(BASE + '/bt/BdsConfiguration.xml.sha256', (sha(BT_XML) + '\n').encode(), 0o644)
        self.put(BASE + '/bt-off', b'off\n')
        if with_waa:
            w = Waa.__new__(Waa)
            w.root, w.put = self.root, self.put
            w.candidate = wireless_form(with_bds(trial, ARG).replace(ARG, ''))
            Waa.install_waa(w)
        seen = []

        def snap(tag, r=None):
            files = {}
            for p in sorted((self.root / BASE / 'guard').iterdir()):
                if p.name in ('lock', 'normal.waa.trial', 'waa-prepare') or not p.is_file():
                    continue
                files[p.name] = REPORTS_RE.sub('attempt_reports=R', TRIAL_RE.sub('TRIAL', p.read_text()))
            staged = None
            if r is not None:
                path = r.stdout.strip()
                staged = (r.returncode, pathlib.Path(path).read_text() if path else '', r.stderr)
            seen.append((tag, staged, files))

        snap('install')
        snap('enable', self.call('enable'))
        snap('enabling boot', self.select())
        for n, name in ((1, 'sm.conf'), (2, 'sm_WCP.conf'), (3, 'sm.conf')):
            self.boot(n)
            r = self.select(name)
            snap('boot%d' % n, r)
            snap('again%d' % n, self.select(name))
            if r.returncode == 0:
                self.sm_process(r.stdout.strip())
                snap('confirm%d' % n, self.call('confirm'))
        (self.root / BASE / 'bt-off').unlink()
        self.boot(4)
        snap('imu on', self.select())
        self.reset_during('boot4')
        self.boot(5)
        snap('after reset', self.select())
        self.put('jci/sm/sm.conf', (test_guard.CFG + '<!-- other tool -->').encode())
        self.boot(6)
        snap('baseline edited', self.select())
        status = [l for l in self.call('status').stdout.splitlines() if not l.startswith('waa_')]
        verify = self.call('verify')
        seen.append(('status', status, (verify.returncode, verify.stdout)))
        return seen

    def run_with(self, command, with_waa):
        self.setUp()
        self.command = command
        return self.scenario(with_waa)

    def test_outputs_equal_the_reference_guard(self):
        new = type(self).command
        reference = self.run_with(self.ref_command, False)
        for with_waa in (False, True):
            with self.subTest(with_waa=with_waa):
                got = self.run_with(new, with_waa)
                self.assertEqual(len(got), len(reference))
                for a, b in zip(got, reference):
                    self.assertEqual(a, b, a[0])
        self.assertIn('wcp', ''.join(str(x) for x in reference))  # the scenario really ran


if __name__ == '__main__':
    unittest.main()
