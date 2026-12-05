#!/usr/bin/env python3
"""Guard: optional wireless Android Auto (waa) candidate and the owner's
standing setting (guard/waa-on; owner decision 2026-11-21: once turned on,
every later boot is wireless until TURN OFF or menu 4, like aa-dr itself).

Host fixtures only; the same harness runs under ARM/QEMU through
GUARD_CXX/GUARD_RUNNER (the strace oracle and the errno interposer are
host-only and skip there with the reason). The canonical result is what the
guard publishes today (the normal template with the IMU argument removed while
bt-off holds). The candidate is that result with exactly two differences (the
shim first in jciAAPA's LD_PRELOAD, the waa XML on the stock bds arguments).
Only `waa-on` (old name `waa-arm`) creates guard/waa-on. A recognised
selection records the boot first and publishes the candidate only when
everything verifies; every other outcome is the canonical result. The setting
is never consumed: the fallbacks are the latches, the probation and each
boot's own refusals.
"""
import hashlib, os, pathlib, re, shlex, shutil, signal, subprocess, sys, tempfile, time, unittest
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import test_guard  # noqa: E402
import test_guard_persistent  # noqa: E402
from test_guard_bt import ARG, XML as BT_XML  # noqa: E402
import test_guard_bt  # noqa: E402
WAA_AAC_TOKEN = '/data_persist/mx5-aa-dr/waa/libwaa-aacfix.so'
# aap_service as the owner's car has it: oem-aa-mod's preload (vehicle-logs/cmu-20261025 jci/sm/sm.conf).
AAP = ('<service type="process" name="aap_service" path="/usr/bin/aap_service" autorun="yes">'
       '<environ_var env_name="LD_PRELOAD" env_value="/data_persist/oem-aa-mod/libpatch-aap_service.so"/></service>')


def with_bds(text, arg):
    return test_guard_bt.with_bds(text, arg).replace('</services>', AAP + '</services>')

HERE, BASE, TOKEN = test_guard.HERE, test_guard.BASE, test_guard.TOKEN
BOOTS = test_guard_persistent.BOOTS
# The Linux boot of the installation (menu 1), before BOOTS[0].
INSTALL_BOOT = '0fffffff-1234-4234-8234-0123456789ab'
WAA_TOKEN = '/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so'
WAA_XML = '/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml'
PAYLOAD = [('libwaa-jciaapa.so', b'author-fixture shim, not an ELF'), ('waa-daemon', b'author-fixture daemon'),
           ('ap/ap.sh', b'#!/bin/sh\n# author fixture\n'), ('ap/lib.sh', b'# author fixture lib\n'),
           ('libwaa-aacfix.so', b'author-fixture AAC adapter, not an ELF'),
           ('aac-selftest.sh', b'#!/bin/sh\n# author fixture self-test\n'),
           ('aac-selftest.aac', b'author fixture AAC clip\n')]
EXEC = ('waa-daemon', 'ap/ap.sh')
XML = b'<bdsConfig>author fixture waa</bdsConfig>\n'
# The guard as it was before this unit (last change of guard.cpp); env override.
REFERENCE = os.environ.get('MX5DR_GUARD_REFERENCE', 'd2f0de3f52e06e9d4cbbcd067c877885fa853e2d')
TRIAL_RE = re.compile(r'\S*/tmp/mx5dr-trial-[A-Za-z0-9]{6}/sm\.conf')
# The report fingerprint hashes inode numbers and mtimes of /data/*.out.
REPORTS_RE = re.compile(r'attempt_reports=[0-9a-f]{64}')
HOST_ONLY = bool(os.environ.get('GUARD_RUNNER'))
# Independent fault injection (not a guard seam): an LD_PRELOAD interposer
# that fails a matching create/open(read)/rename/write/stat with a given errno, `count` times
# (a negative count -n: only the n-th matching call).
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
    if (strcmp(o, op) || !strstr(name, sub)) continue;
    if (c < 0) { if (++used[i] != -c) continue; return e; }   /* -n: only the n-th match */
    if (used[i] >= c) continue;
    used[i]++; return e;
  }
  return 0;
}
int openat(int d, const char *p, int fl, ...) {
  static int (*real)(int, const char *, int, ...);
  if (!real) real = dlsym(RTLD_NEXT, "openat");
  mode_t m = 0; if (fl & O_CREAT) { va_list a; va_start(a, fl); m = va_arg(a, int); va_end(a); }
  int e = (fl & O_CREAT) ? hit("create", p) : hit("open", p);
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
    assert canonical.count('env_value="/data_persist/oem-aa-mod/libpatch-aap_service.so"') == 1
    return (canonical.replace(' env_value="' + TOKEN, ' env_value="' + WAA_TOKEN + ':' + TOKEN)
            .replace(' args="-interface dbus"', ' args="-interface dbus -configFilePath ' + WAA_XML + '"')
            .replace('env_value="/data_persist/oem-aa-mod/libpatch-aap_service.so"',
                     'env_value="' + WAA_AAC_TOKEN + ':/data_persist/oem-aa-mod/libpatch-aap_service.so"'))


class Waa(test_guard_persistent.Fixture):
    RULE = [str(pathlib.Path(__file__).with_name('guard_worker_pause.cpp')), '-Wl,--wrap=pause']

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

    def turn_on(self, expect='ok', env=None, rc=None):
        """TURN ON (`waa-on`): it writes guard/waa-on. expect='already': it was
        on (answers ok, writes nothing); otherwise each call is a fresh TURN ON."""
        if expect not in (None, 'already') and self.g('waa-on').exists():
            self.assertEqual(self.call('waa-off').returncode, 0)
        r = self.call('waa-on', env=env)
        if expect is not None:
            self.assertEqual(r.stdout, 'waa_on=%s\n' % ('ok' if expect == 'already' else expect), r.stderr)
        if expect is not None or rc is not None:
            self.assertEqual(r.returncode, rc if rc is not None else (0 if expect in ('ok', 'already') else 2),
                             r.stdout + r.stderr)
        if expect in ('ok', 'already'):
            self.assertTrue(self.g('waa-on').is_file())
        return r

    def turned_on(self, n):
        """The setting as `waa-on` writes it in boot n."""
        return 'mx5dr-waa-on-v1\nboot_id=%s\n' % (BOOTS[n] if n >= 0 else INSTALL_BOOT)

    def last(self):
        lines = self.g('waa-last').read_text().splitlines()
        self.assertEqual(lines[0], 'mx5dr-waa-v1')
        return dict(line.split('=', 1) for line in lines[1:])

    def record(self, n, reason, committed='no', trial='none'):
        self.assertEqual(self.last(), dict(boot_id=BOOTS[n], requested='yes', committed=committed, reason=reason,
                                           trial=trial))

    def staged(self, n, name='sm.conf', env=None, up=True):
        """Boot n selects. `up`: it stays up to its confirmation (the
        autostart block's `confirm` 90 s later), as an ordinary drive does;
        False: it ends before (a short drive, a crash without an SM report)."""
        self.boot(n)
        r = self.select(name, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertRegex(r.stdout, r'/tmp/mx5dr-trial-[A-Za-z0-9]{6}/sm\.conf\n$')
        text = pathlib.Path(r.stdout.strip()).read_text()
        if up:
            self.stays_up(r)
        return r, text

    def stays_up(self, r):
        """The boot of selection `r` reaches its confirmation."""
        self.sm_process(r.stdout.strip())
        c = self.call('confirm')
        self.assertEqual(c.returncode, 0, c.stderr)
        shutil.rmtree(self.root / 'proc/266')

    def expect_wireless(self, n, up=True):
        r, text = self.staged(n, up=up)
        self.assertEqual(text, self.candidate)
        self.assertEqual(text.count(WAA_TOKEN + ':' + TOKEN + ':'), 1)
        self.record(n, 'ok', 'yes', r.stdout.strip())
        self.assertTrue(self.g('waa-on').is_file())     # the setting stays
        self.assertEqual(self.state()['attempt_trial'], r.stdout.strip())
        self.assertRegex(self.g('bt-last').read_text(), 'use=no\nreason=(off|not_installed)\n$')
        return r

    def expect_canonical(self, n, reason, name='sm.conf', env=None, up=True):
        r, text = self.staged(n, name, env, up)
        self.assertEqual(text, self.wcp_canonical if name == 'sm_WCP.conf' else self.canonical)
        self.assertNotIn('/waa/', text)
        if reason is None:
            self.assertFalse(self.g('waa-last').exists() and self.last()['boot_id'] == BOOTS[n])
        else:
            self.record(n, reason)
        return r

    def status(self):
        out = self.call('status').stdout
        return dict(line.split('=', 1) for line in out.splitlines() if line.startswith('waa_'))

    def ok_status(self, **kw):
        want = dict(waa_arm='absent', waa_inputs='ok', waa_state='ok', waa_this_boot='none', waa_on='no', waa_on_boot='none')
        if kw.get('waa_arm') == 'pending':
            want.update(waa_on='yes', waa_on_boot=self.g('waa-on').read_text().split('boot_id=')[1].strip())
        want.update(kw)
        self.assertEqual(self.status(), want)

    # ---- the authorized boot ------------------------------------------------
    def test_on_stays_on_for_every_later_boot(self):
        """The owner's TURN ON (2026-11-21): every later boot is wireless until
        TURN OFF, like aa-dr itself; nothing is consumed by a selection."""
        self.ok_status()
        self.turn_on()
        self.assertEqual(self.g('waa-on').read_text(), self.turned_on(0))
        self.assertEqual(self.g('waa-on').stat().st_mode & 0o777, 0o600)
        self.ok_status(waa_arm='pending')
        for n in (1, 2, 3):
            r = self.expect_wireless(n)
            self.ok_status(waa_arm='pending', waa_this_boot='yes:ok')
            # The usual aa-dr confirmation works on the wireless boot.
            self.sm_process(r.stdout.strip())
            self.assertEqual(self.call('confirm').returncode, 0)
            self.assertEqual(self.state()['confirmed_boot'], BOOTS[n])
            shutil.rmtree(self.root / 'proc/266')
        self.assertEqual(self.g('waa-on').read_text(), self.turned_on(0))   # never rewritten
        # A second TURN ON while on: "already" (the old command name says pending).
        self.turn_on('already')
        # TURN OFF: later boots are canonical and write no record.
        r = self.call('waa-off')
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_off=revoked\n'))
        for n in (4, 5):
            self.expect_canonical(n, None)
            self.assertEqual(self.status()['waa_this_boot'], 'none')
        self.assertEqual(self.last()['boot_id'], BOOTS[3])
    def test_same_boot_second_selection_declines_wireless(self):
        self.turn_on()
        self.expect_wireless(1)
        record = self.g('waa-last').read_bytes()
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(r.stdout, '')
        self.assertEqual(self.g('waa-last').read_bytes(), record)
        self.assertTrue(self.g('waa-on').is_file())
        self.expect_wireless(2)          # the next boot is wireless again
    def test_turned_on_in_this_boot_applies_from_the_next(self):
        self.staged(1)
        self.boot(2)
        self.turn_on()
        self.expect_canonical(2, 'turned_on_this_boot')
        self.expect_wireless(3)
    def test_selection_declined_by_aa_dr_keeps_the_setting(self):
        self.turn_on()
        r = self.select()                     # the enabling boot never selects
        self.assertNotEqual(r.returncode, 0)
        self.record(0, 'product_declined')
        self.assertTrue(self.g('waa-on').is_file())
        self.expect_wireless(1)
        self.put('jci/sm/sm.conf', (test_guard.CFG + '<!-- other tool -->').encode())
        self.boot(2)
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        # Boot 1 (wireless) is still the open attempt: its record stays.
        self.record(1, 'ok', 'yes', self.state()['attempt_trial'])
        self.assertTrue(self.g('waa-on').is_file())
    def test_wcp_never_gets_a_candidate_and_keeps_the_setting(self):
        self.turn_on()
        self.expect_canonical(1, 'wcp', name='sm_WCP.conf')
        self.expect_wireless(2)
    # ---- U1: the claim comes first ------------------------------------------
    def test_boot_record_precedes_every_other_step(self):
        """A stall or kill anywhere after the guard lock: the boot is recorded
        first ("claimed"), nothing wireless is published, and the setting stays
        for the next boot."""
        n = 1
        for stage in ('reports', 'bt-recorded', 'fsync'):
            with self.subTest(stage=stage):
                self.turn_on()
                self.boot(n)
                r = self.select(env=dict(self.env, MX5DR_GUARD_HANG=stage, MX5DR_GUARD_ALARM='2'))
                self.assertEqual((r.returncode, r.stdout), (-signal.SIGALRM, ''))
                self.assertTrue(self.g('waa-on').is_file(), stage)
                if n > 1:
                    # The boot before was wireless and is not judged yet: its
                    # record is the evidence a reset there needs; it stays.
                    self.record(n - 1, 'ok', 'yes', self.last()['trial'])
                elif stage != 'fsync':   # the first fsync is the record's own barrier
                    self.record(n, 'claimed')
                self.expect_wireless(n + 1)
                n += 2
    def test_the_setting_must_be_one_regular_well_formed_file(self):
        n = 1
        for make in (lambda: self.g('waa-on').mkdir(),
                     lambda: (self.put(BASE + '/guard/waa-on', self.turned_on(0).encode()),
                              os.link(self.g('waa-on'), self.g('spare-link'))),
                     lambda: self.put(BASE + '/guard/waa-on', self.turned_on(0).replace('v1', 'v2').encode()),
                     lambda: self.put(BASE + '/guard/waa-on', (self.turned_on(0) + 'x\n').encode()),
                     lambda: self.put(BASE + '/guard/waa-on', b'mx5dr-waa-on-v1\nboot_id=none\n')):
            with self.subTest(case=n):
                self.call('waa-off')
                self.g('spare-link').unlink(missing_ok=True)
                make()
                self.expect_canonical(n, 'on_invalid')
                self.assertEqual(self.status()['waa_on'], 'invalid')
                n += 1
        self.call('waa-off')
        self.assertFalse(os.path.lexists(self.g('waa-on')))
    # ---- U2: arming acknowledgement and cancellation ------------------------
    def test_arming_acknowledgement_failure_revokes(self):
        devfull = open('/dev/full', 'w')
        r = subprocess.run(self.command + ['waa-on'], env=self.env, stdout=devfull, stderr=subprocess.PIPE, text=True)
        devfull.close()
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertFalse(self.g('waa-on').exists())
        rd, wr = os.pipe()
        os.close(rd)
        r = subprocess.run(self.command + ['waa-on'], env=self.env, stdout=wr, stderr=subprocess.PIPE, text=True)
        os.close(wr)
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertFalse(self.g('waa-on').exists())
        # The revocation after a lost acknowledgement is itself unconfirmed: rc 3.
        devfull = open('/dev/full', 'w')
        r = subprocess.run(self.command + ['waa-on'], env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-on-cancel'),
                           stdout=devfull, stderr=subprocess.PIPE, text=True)
        devfull.close()
        self.assertEqual(r.returncode, 3)
        self.assertIn('unable to confirm durable rollback', r.stderr)
        # A killed arming (after its rename): pending, visible to status.
        self.g('waa-on').unlink(missing_ok=True)
        r = self.call('waa-on', env=dict(self.env, MX5DR_GUARD_HANG='waa-armed', MX5DR_GUARD_ALARM='2'))
        self.assertEqual((r.returncode, r.stdout), (-signal.SIGALRM, ''))
        self.assertEqual(self.status()['waa_arm'], 'pending')

    def test_off(self):
        r = self.call('waa-off')
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_off=absent\n'))
        self.turn_on()
        r = self.call('waa-off')
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_off=revoked\n'))
        self.assertFalse(self.g('waa-on').exists())
        self.g('waa-on').mkdir()                         # odd entry: removed too
        self.assertEqual(self.call('waa-off').stdout, 'waa_off=revoked\n')
        # The one-boot files of earlier versions (migration: wireless starts OFF).
        self.put(BASE + '/guard/waa-arm', b'mx5dr-waa-arm-v1\n')
        self.put(BASE + '/guard/waa-consumed', b'mx5dr-waa-arm-v1\n')
        self.ok_status()                                 # never read as on
        self.assertEqual(self.call('waa-off').stdout, 'waa_off=revoked\n')
        self.assertFalse(self.g('waa-arm').exists() or self.g('waa-consumed').exists())
        self.turn_on()
        r = self.call('waa-off', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-cancel'))
        self.assertEqual((r.returncode, r.stdout), (3, 'waa_off=unconfirmed\n'))
        # It waits for a guard invocation holding the lock (bounded, 5 tries).
        self.turn_on()
        self.boot(1)
        p = subprocess.Popen(self.command + ['select', '/jci/sm/sm.conf'], text=True, stdout=subprocess.PIPE,
                             env=dict(self.env, MX5DR_GUARD_HANG='bt-recorded', MX5DR_GUARD_ALARM='2'))
        time.sleep(0.5)
        r = self.call('waa-off')
        p.communicate()
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_off=revoked\n'))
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
                 ('waa_disabled', lambda: (s / 'disable-next-start').mkdir())]
        if os.geteuid() != 0:
            cases.append(('state_unreadable', lambda: s.chmod(0)))
        n = 1
        for reason, make in cases:
            with self.subTest(case=n, reason=reason):
                if True:
                    make()
                    self.turn_on(reason)
                    self.assertEqual(self.status()['waa_state'], reason)
                    self.clear_state()
                self.turn_on()
                make()
                self.expect_canonical(n, reason)
                self.clear_state()
                n += 1
        # SAVE LOGS' cooperative stop (stop_waa.sh: daemon.stop) ends wireless
        # for the rest of ITS boot only: TURN ON and the next selection retire
        # it (a file, a link or an empty directory), never the incident latches.
        for make in (lambda: (s / 'daemon.stop').write_text(''), lambda: (s / 'daemon.stop').mkdir(),
                     lambda: (s / 'daemon.stop').symlink_to('/nonexistent')):
            make()
            self.turn_on()
            self.assertFalse(os.path.lexists(s / 'daemon.stop'))
            make()
            self.confirmed_wireless(n)      # confirmed: three short ones in a row would latch (G2)
            self.assertFalse(os.path.lexists(s / 'daemon.stop'))
            n += 1
        (s / 'daemon.stop').mkdir()
        (s / 'daemon.stop/x').write_text('x')        # cannot be retired: that boot stays normal
        self.expect_canonical(n, 'daemon_stop')
        n += 1
        self.turn_on('daemon_stop')
        shutil.rmtree(s / 'daemon.stop')
        (s / 'bt-fail').write_text('x')
        (s / 'daemon.stop').write_text('')
        self.turn_on('waa_bt_fail')
        self.assertTrue((s / 'bt-fail').exists() and (s / 'daemon.stop').exists())
        self.clear_state()
        (s / 'credentials').write_text('other daemon files do not matter')
        self.turn_on()
        self.expect_wireless(n)

    # ---- U6: IMU evidence ----------------------------------------------------
    def test_imu_states(self):
        bt_off = self.root / BASE / 'bt-off'
        bt_off.unlink()
        self.turn_on('imu_on')
        bt_off.write_text('off\n')
        self.turn_on()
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
                self.turn_on('imu_failed')
                path.unlink()
                self.turn_on()
                path.write_text('mx5dr-bt-fail-v1\nboot_id=x\nreason=reset_after_bt\n')
                self.expect_canonical(n, 'imu_failed')
                path.unlink()
                n += 1
        self.turn_on()
        bt_off.unlink()
        (self.root / BASE / 'bt/BdsConfiguration.xml').write_bytes(BT_XML + b' ')
        self.expect_canonical(n, 'imu_not_off')
        bt_off.write_text('off\n')
        (self.root / BASE / 'bt/BdsConfiguration.xml').write_bytes(BT_XML)
        for p, text in (('normal.trial', self.canonical), ('wcp.trial', self.wcp_canonical)):
            self.put(BASE + '/guard/' + p, text.encode())
        bt_off.unlink()
        self.enable()                       # menu 1 again: probation again
        self.turn_on()                      # accepted; the probation start is wireless too
        self.expect_wireless(n + 1)
        self.expect_wireless(n + 2)
        self.assertIn('use=no\nreason=not_installed\n', self.g('bt-last').read_text())

    def test_imu_off_needs_positive_evidence(self):
        """A bt-off lookup error counts as present for the IMU (unchanged) but
        is no proof of "off" for wireless."""
        env = self.faulty('stat:bt-off:%d:99' % EIO)
        self.turn_on('imu_on', env=env)
        self.turn_on()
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
        self.turn_on()
        self.reset_during('IMU boot')
        self.expect_canonical(2, 'imu_failed', env=self.faulty('create:.bt-fail.:%d:9' % ENOSPC))
        self.assertFalse(self.g('bt-fail').exists())
        self.assertEqual(self.state()['previous'], 'failed_reset')

    # ---- round 3 -------------------------------------------------------------
    def test_cancel_is_a_checked_recovery_operation(self):
        """M1: the directory barrier is performed and checked also when the
        name is already gone, and a lost answer is not a success."""
        r = self.call('waa-off', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-cancel'))
        self.assertEqual((r.returncode, r.stdout), (3, 'waa_off=unconfirmed\n'))
        for kind in ('full', 'closed'):
            self.turn_on()
            if kind == 'full':
                out = open('/dev/full', 'w')
            else:
                rd, wr = os.pipe()
                os.close(rd)
                out = wr
            r = subprocess.run(self.command + ['waa-off'], env=self.env, stdout=out, stderr=subprocess.PIPE)
            out.close() if kind == 'full' else os.close(out)
            self.assertEqual(r.returncode, 3, kind)
            self.assertFalse(self.g('waa-on').exists())
        if not HOST_ONLY and shutil.which('strace'):
            r, lines, gd = self.strace(['waa-off'])
            self.assertEqual(r.stdout, 'waa_off=absent\n')
            self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd), self.first(lines, r'write\(1, "waa_off=absent'))

    def test_pending_is_reported_before_a_product_refusal(self):
        self.turn_on()
        (self.root / BASE / 'logs/disable-next-start').write_text('x')
        self.turn_on('already')

    def test_a_repeated_press_changes_nothing(self):
        """A retried TURN ON while on writes nothing (the setting keeps the boot
        it was turned on in)."""
        self.turn_on()
        self.expect_canonical(1, 'wcp', name='sm_WCP.conf')
        before = self.g('waa-on').read_bytes()
        self.turn_on('already')
        self.turn_on('already')
        self.assertEqual(self.g('waa-on').read_bytes(), before)
    def test_wireless_only_stalls_stay_in_the_budget(self):
        """M3: the IMU-file and state-directory lookups run in the worker."""
        for n, stage in enumerate(('waa', 'waa-state'), start=1):
            with self.subTest(stage=stage):
                self.turn_on()
                started = time.monotonic()
                self.expect_canonical(n, 'inputs_timeout',
                                      env=dict(self.env, MX5DR_GUARD_HANG=stage, MX5DR_GUARD_WAA_BUDGET='1'))
                self.assertLess(time.monotonic() - started, 8)

    def test_worker_answer_must_be_complete(self):
        for n, (seam, reason) in enumerate((('waa-short-answer', 'inputs_failed'), ('waa-truncate', 'inputs_failed'),
                                            ('waa-fork', 'inputs_unavailable')), start=1):
            with self.subTest(seam=seam):
                self.turn_on()
                self.expect_canonical(n, reason, env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC=seam))
        self.turn_on()
        self.expect_wireless(4)

    def test_worker_holds_no_parent_descriptor(self):
        """M3: a worker that outlives a killed parent holds neither the guard
        lock nor the output pipe."""
        self.turn_on()
        self.boot(1)
        import fcntl
        import select
        marker = self.root / 'worker-ready'
        p = subprocess.Popen(self.command + ['select', '/jci/sm/sm.conf'], stdout=subprocess.PIPE,
                             start_new_session=True, env=dict(self.env, MX5DR_GUARD_HANG='waa',
                                                             GUARD_TEST_WORKER_READY=str(marker)))
        # The worker marks its existing hang point and stops its own private
        # group there. The unreaped parent reserves the group ID until cleanup.
        try:
            status = os.waitid(os.P_PID, p.pid, os.WSTOPPED | os.WEXITED | os.WNOWAIT)
            self.assertTrue(marker.exists() and status.si_code == os.CLD_STOPPED,
                            'worker did not reach its descriptor probe')
            with self.g('lock').open('rb') as lock:
                with self.assertRaises(BlockingIOError):
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                os.kill(p.pid, signal.SIGKILL)
                os.waitid(os.P_PID, p.pid, os.WEXITED | os.WNOWAIT)
                self.assertTrue(select.select([p.stdout], [], [], 0)[0], 'worker retained stdout')
                self.assertEqual(os.read(p.stdout.fileno(), 1), b'')
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    self.fail('worker retained guard lock')
            r = self.call('waa-off')
            self.assertEqual((r.returncode, r.stdout), (0, 'waa_off=revoked\n'))
        finally:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
            p.stdout.close()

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
                self.turn_on(reason)
                self.assertEqual(self.status()['waa_state'], reason)
                n += 1
        (s / 'state').unlink()
        (s / 'state').write_text('ordinary daemon state\n')
        (s / 'lock').write_text('')
        s.chmod(0o2700)                      # the daemon masks 0777: accepted like it
        self.turn_on()
        self.expect_wireless(1)

    def test_receipt_fields_are_exact(self):
        self.turn_on()
        self.expect_wireless(1)
        good = self.g('waa-last').read_text()
        self.g('waa-last').write_text(good.replace('requested=yes', 'requested=yesX'))
        self.assertEqual(self.status()['waa_this_boot'], 'none')
        self.g('waa-last').write_text(good)
        self.assertEqual(self.status()['waa_this_boot'], 'yes:ok')

    # ---- U5: an optional stall costs only wireless ---------------------------
    def test_optional_stall_publishes_canonical(self):
        self.turn_on()
        started = time.monotonic()
        self.expect_canonical(1, 'inputs_timeout',
                              env=dict(self.env, MX5DR_GUARD_HANG='waa', MX5DR_GUARD_WAA_BUDGET='1'))
        self.assertLess(time.monotonic() - started, 8)
        # Not enough time left for the optional work: canonical at once.
        self.turn_on()
        self.expect_canonical(2, 'no_time', env=dict(self.env, MX5DR_GUARD_ALARM='3'))
        # A FIFO in place of an optional file is rejected by type, never waited on.
        self.turn_on()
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
        self.turn_on('payload_invalid')
        (waa / 'waa-daemon').chmod(0o700)
        (waa / 'ap/ap.sh').chmod(0o600)
        self.turn_on('payload_invalid')
        (waa / 'ap/ap.sh').chmod(0o700)
        self.turn_on()
        (waa / 'BdsConfiguration.xml').write_bytes(XML + b'\n')
        self.assertEqual(self.status()['waa_inputs'], 'xml_invalid')
        self.expect_canonical(1, 'xml_invalid')
        # Only a fully valid record of this boot is reported.
        good = self.g('waa-last').read_text()
        for bad in (good.replace('trial=none', 'trial=/etc/passwd'),
                    good.replace('committed=no', 'committed=yes'),
                    good.replace('reason=xml_invalid', 'reason=Bad'), good + 'x=1\n'):
            self.g('waa-last').write_text(bad)
            self.assertEqual(self.status()['waa_this_boot'], 'none', bad)
    # ---- each optional input -------------------------------------------------
    def test_each_inconsistent_input_publishes_canonical(self):
        """The setting binds no digests (an update must keep it): every
        selection checks the inputs against each other. Each inconsistency
        publishes the canonical result; a consistent replacement (what menu 1
        writes for a new version) is used."""
        waa = self.root / BASE / 'waa'
        manifest = waa / 'payload.sha256'

        def payload_and_manifest():
            (waa / 'waa-daemon').write_bytes(b'other daemon')
            manifest.write_text(''.join('%s  %s\n' % (sha((waa / n).read_bytes()), n) for n, _ in PAYLOAD))

        cases = [
            ('candidate_mismatch', lambda: self.g('normal.waa.trial').write_text(self.candidate + ' ')),
            ('xml_invalid', lambda: (waa / 'BdsConfiguration.xml').write_bytes(XML + b' ')),
            ('xml_invalid', lambda: (waa / 'BdsConfiguration.xml.sha256').write_text(sha(XML).upper() + '\n')),
            (None, lambda: ((waa / 'BdsConfiguration.xml').write_bytes(XML + b' '),
                            (waa / 'BdsConfiguration.xml.sha256').write_text(sha(XML + b' ') + '\n'))),
            (None, payload_and_manifest),
            ('payload_invalid', lambda: manifest.write_text(manifest.read_text() + '\n')),
        ] + [('payload_invalid', (lambda name: lambda: (waa / name).write_bytes((waa / name).read_bytes() + b'x'))(n))
             for n, _ in PAYLOAD] + [
            ('payload_invalid', lambda: (waa / 'ap/lib.sh').write_bytes(b'')),  # truncated
        ]
        for n, (reason, mutate) in enumerate(cases, start=1):
            with self.subTest(case=n, reason=reason):
                saved = {p: (p.read_bytes(), p.stat().st_mode) for p in
                         [self.g('normal.waa.trial'), manifest] + list(waa.rglob('*')) if p.is_file()}
                self.turn_on()
                mutate()
                self.assertEqual(self.status()['waa_inputs'], reason or 'ok')
                if reason is None:
                    self.boot(n)
                    r = self.select()
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.record(n, 'ok', 'yes', r.stdout.strip())
                else:
                    self.expect_canonical(n, reason)
                for p, (b, m) in saved.items():
                    p.write_bytes(b)
                    p.chmod(m & 0o777)
                self.assertEqual(self.status()['waa_inputs'], 'ok')
        self.turn_on()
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
                self.turn_on('candidate_mismatch')
                self.assertEqual(self.status()['waa_inputs'], 'candidate_mismatch')
                r = self.call('waa-check')
                self.assertEqual((r.returncode, r.stdout), (1, 'waa_inputs=candidate_mismatch\n'))
        cand.write_text(self.candidate)
        self.assertEqual(self.call('waa-check').stdout, 'waa_inputs=ok\n')
        for p in ('normal.trial', 'wcp.trial'):
            self.put(BASE + '/guard/' + p, self.normal.replace('</services>', '<!-- ' + WAA_TOKEN + ' -->\n</services>').encode())
        self.enable()
        self.turn_on('candidate_mismatch')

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
                self.turn_on()
                mutate()
                self.turn_on(None)
                self.expect_canonical(n, reason)
                self.turn_on(reason)
                for p in [waa, waa / 'ap']:
                    p.chmod(0o700)
                if (waa / 'ap/ap.saved').exists():
                    (waa / 'ap/ap.sh').unlink()
                    (waa / 'ap/ap.saved').rename(waa / 'ap/ap.sh')
                for name, _ in PAYLOAD:
                    (waa / name).chmod(0o700 if name in EXEC else 0o600)
                for p in (waa / 'payload.sha256', waa / 'BdsConfiguration.xml', self.g('normal.waa.trial')):
                    p.chmod(0o600)
        self.turn_on()
        self.expect_wireless(len(cases) + 1)

    def test_oversized_and_absent_payload(self):
        waa = self.root / BASE / 'waa'
        big = b'x' * (2 * 1024 * 1024 + 1)
        (waa / 'libwaa-jciaapa.so').write_bytes(big)
        (waa / 'payload.sha256').write_text(''.join('%s  %s\n' % (sha((waa / n).read_bytes()), n) for n, _ in PAYLOAD))
        self.turn_on('payload_invalid')
        (waa / 'libwaa-jciaapa.so').write_bytes(b'x' * (2 * 1024 * 1024))
        (waa / 'payload.sha256').write_text(''.join('%s  %s\n' % (sha((waa / n).read_bytes()), n) for n, _ in PAYLOAD))
        self.turn_on()
        (waa / 'libwaa-jciaapa.so').write_bytes(big)
        self.expect_canonical(1, 'payload_invalid')
        good = ''.join('%s  %s\n' % (sha(d), n) for n, d in PAYLOAD)
        for name, data in PAYLOAD:
            (waa / name).write_bytes(data)
        lines = good.splitlines(True)
        for text in (''.join(lines[:3]), ''.join([lines[1], lines[0]] + lines[2:]), good + good.splitlines(True)[0],
                     good.replace('\n', '\r\n'), good.replace('  ', ' '), good + 'x' * 1100):
            (waa / 'payload.sha256').write_text(text)
            self.turn_on('manifest_unreadable' if len(text) > 1024 else 'payload_invalid')
        (waa / 'payload.sha256').write_text(good)
        for p in sorted(waa.rglob('*'), reverse=True):
            p.rmdir() if p.is_dir() else p.unlink()
        waa.rmdir()
        self.g('normal.waa.trial').unlink()
        self.ok_status(waa_inputs='absent', waa_this_boot='no:payload_invalid')
        self.turn_on('candidate_unreadable')
        # A one-boot authorization of an earlier version is never read as on.
        forged = 'mx5dr-waa-arm-v1\nboot_id=%s\ncandidate=%s\nxml=%s\nmanifest=%s\n' % (BOOTS[0], 'a' * 64, 'b' * 64, 'c' * 64)
        self.put(BASE + '/guard/waa-arm', forged.encode())
        self.expect_canonical(2, None)

    def test_status_reports_a_damaged_setting(self):
        self.turn_on()
        good = self.g('waa-on').read_text()
        for text in (good[:-1], good + '\n', good.replace('v1', 'v2'), good.replace('boot_id=', 'boot_id=x'),
                     good.upper(), 'garbage\n', ''):
            with self.subTest(text=text):
                self.put(BASE + '/guard/waa-on', text.encode())
                self.assertEqual((self.status()['waa_arm'], self.status()['waa_on']), ('invalid', 'invalid'))
        self.put(BASE + '/guard/waa-on', good.encode())
        self.g('waa-on').chmod(0o620)
        self.assertEqual(self.status()['waa_on'], 'invalid')
        self.expect_canonical(1, 'on_invalid')
        self.g('waa-on').chmod(0o600)
        self.g('waa-on').rename(self.g('elsewhere'))
        self.g('waa-on').symlink_to(self.g('elsewhere'))
        self.expect_canonical(2, 'on_invalid')
        r = self.call('waa-on')                         # TURN ON never trusts a damaged entry
        self.assertEqual((r.returncode, r.stdout), (2, 'waa_on=on_invalid\n'))
        self.assertEqual(self.call('waa-off').stdout, 'waa_off=revoked\n')
        self.assertFalse(os.path.lexists(self.g('waa-on')))
    # ---- durability, injected errors, cuts -----------------------------------
    def test_fsync_failures_never_publish_wireless(self):
        n = 1
        for stage, reason in (('waa-commit', 'record_failed'), ('persist-state', None), ('last-boot', None)):
            with self.subTest(stage=stage):
                self.turn_on()
                self.boot(n)
                r = self.select(env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC=stage))
                self.assertTrue(self.g('waa-on').exists())
                if reason:
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
                    self.record(n, reason)
                    self.stays_up(r)
                else:
                    self.assertNotEqual(r.returncode, 0)
                    self.assertEqual(r.stdout, '')
                    self.record(n, 'state_write_failed')
                self.assertFalse([p for p in (self.root / 'tmp').glob('mx5dr-trial-*/sm.conf')
                                  if p.read_text() == self.candidate])
                n += 1
        self.turn_on()
        self.boot(n)
        r = self.select(env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-last'))
        self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
        self.assertEqual(self.last()['committed'], 'no')
        self.stays_up(r)
        self.expect_wireless(n + 1)        # the setting stays: the next boot tries again

    def test_injected_errno_on_each_write_and_rename(self):
        """EROFS/EIO/ENOSPC from an LD_PRELOAD interposer (not a guard seam)."""
        self.faulty('')
        r = self.call('waa-on', env=self.faulty('create:.waa-on.:%d:1' % ENOSPC))
        self.assertEqual(r.returncode, 2)
        self.assertFalse(self.g('waa-on').exists())
        r = self.call('waa-on', env=self.faulty('rename:->waa-on:%d:1' % EIO))
        self.assertEqual(r.returncode, 2)
        self.assertFalse(self.g('waa-on').exists())
        cases = [('write:/.waa-last.:%d:1' % EIO, 'record_failed'),
                 ('write:mx5dr-trial-:%d:1' % ENOSPC, 'trial_write_failed'),
                 ('rename:.waa-last.:%d:2' % EIO, None)]
        for n, (spec, reason) in enumerate(cases, start=1):
            with self.subTest(spec=spec):
                self.turn_on()
                self.boot(n)
                r = self.select(env=self.faulty(spec))
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
                self.assertTrue(self.g('waa-on').exists())
                if reason:
                    self.record(n, reason)
                self.stays_up(r)
        for n, spec in enumerate(('rename:.persist-state.:%d:1' % EIO, 'rename:.last-boot.:%d:1' % ENOSPC), start=10):
            with self.subTest(spec=spec):
                self.turn_on()
                self.boot(n)
                r = self.select(env=self.faulty(spec))
                self.assertEqual((r.returncode != 0, r.stdout), (True, ''))
                self.record(n, 'state_write_failed')

    def test_full_or_closed_stdout_on_select(self):
        for n, kind in ((1, 'full'), (2, 'closed')):
            with self.subTest(kind=kind):
                self.turn_on()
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

    def test_power_cut_after_the_wireless_record(self):
        """Killed after the boot's wireless record, before its path is
        published: that boot ran stock; the next one is wireless again."""
        self.turn_on()
        self.boot(1)
        # The optional work needs more than the 3 s reserve: alarm 5 s.
        r = self.select(env=dict(self.env, MX5DR_GUARD_HANG='waa-staged', MX5DR_GUARD_ALARM='5'))
        self.assertEqual((r.returncode, r.stdout), (-signal.SIGALRM, ''))
        last = self.last()
        self.assertEqual((last['boot_id'], last['committed'], last['reason']), (BOOTS[1], 'yes', 'ok'))
        self.assertTrue(self.g('waa-on').is_file())
        self.expect_wireless(2)
    def test_concurrent_selection_publishes_at_most_one_wireless(self):
        self.turn_on()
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
        self.turn_on()
        self.boot(1)
        r, lines, gd = self.strace(['select', '/jci/sm/sm.conf'])
        self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.candidate)
        # The setting is read, never renamed or removed by a selection.
        self.assertFalse([l for l in lines if re.search(r'(renameat2?|unlinkat)\(\d+, "waa-on"', l)])
        # The attempt record, then this boot's wireless record, then the boot
        # marker and the printed path, each behind a directory barrier.
        trial = self.first(lines, r'openat\(AT_FDCWD, "[^"]*/mx5dr-trial-')
        attempt = self.first(lines, r'renameat2?\(\d+, "\.persist-state\.\d+", \d+, "persist-state"\) = 0', trial)
        positive = self.first(lines, r'renameat2?\(\d+, "\.waa-last\.\d+", \d+, "waa-last"\) = 0', attempt)
        self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd, positive),
                        self.first(lines, r'renameat2?\(\d+, "\.last-boot\.\d+", \d+, "last-boot"\) = 0', positive))
        boot = self.first(lines, r'renameat2?\(\d+, "\.last-boot\.\d+", \d+, "last-boot"\) = 0', positive)
        out = self.first(lines, r'write\(1, ".*mx5dr-trial-', boot)
        self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd, boot), out)
        # TURN ON: the setting's directory barrier precedes its acknowledgement.
        self.call('waa-off')
        self.boot(2)
        r, lines, gd = self.strace(['waa-on'])
        on = self.first(lines, r'renameat2?\(\d+, "\.waa-on\.\d+", \d+, "waa-on"\)\s*= 0')
        self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd, on), self.first(lines, r'write\(1, "waa_on=ok', on))
        # TURN OFF: unlink, directory barrier, then the answer.
        r, lines, gd = self.strace(['waa-off'])
        gone = self.first(lines, r'unlinkat\(\d+, "waa-on", 0\)\s*= 0')
        self.assertLess(self.first(lines, r'fsync\(%s\)\s*= 0' % gd, gone), self.first(lines, r'write\(1, "waa_off=revoked', gone))
    # ---- creation and the existing rules -------------------------------------
    def test_authorization_refusals_and_publication(self):
        self.turn_on()
        self.turn_on('already')
        self.g('waa-on').unlink()
        (self.root / BASE / 'logs/disable-next-start').write_text('x')
        self.turn_on('product:runtime_disabled_pending')
        (self.root / BASE / 'logs/disable-next-start').unlink()
        self.g('persist').rename(self.g('persist.saved'))
        self.turn_on('product:persist_unreadable')
        self.g('persist.saved').rename(self.g('persist'))
        self.put(BASE + '/guard/arm', b'x')
        self.turn_on('product:arm_present')
        self.g('arm').unlink()
        r = self.call('waa-on', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-on'))
        self.assertEqual(r.returncode, 2)
        self.assertFalse(self.g('waa-on').exists())
        r = self.call('waa-on', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-on,waa-on-cancel'))
        self.assertEqual(r.returncode, 3)
        self.assertIn('unable to confirm durable rollback', r.stderr)
        self.assertFalse(self.g('waa-on').exists())
        # Boot 0 was confirmed (past probation): two failed resets trip the product.
        self.staged(1)
        self.reset_during('boot1')
        self.staged(2)
        self.reset_during('boot2')
        self.product_boot(3, expect=False)
        self.turn_on('product:tripped:reset_reports')
        for args in (('enable',), ('check',), ('verify',), ('status',), ('confirm',), ('waa-check',), ('waa-off',)):
            self.call(*args)
            self.assertFalse(self.g('waa-on').exists(), args)

    def test_an_update_keeps_the_setting_and_its_probation_start_is_wireless(self):
        """Menu 1 again with wireless on (an update): the setting stays and
        the product's probation start is already wireless (owner 2026-11-22:
        INSTALL, restart, wireless; no refusal in probation)."""
        self.turn_on()
        self.expect_wireless(1)
        self.boot(2)
        self.enable()                             # menu 1 in boot 2: probation again
        self.assertTrue(self.g('waa-on').is_file())
        self.expect_wireless(3)                   # probation start, confirmed
        self.expect_wireless(4)

    def test_install_turns_on_and_the_start_after_it_is_wireless(self):
        """The owner's sequence (2026-11-22): INSTALL (enable, then the
        installer's own waa-on in the same boot) and the automatic restart;
        that start, the product's probation start, is wireless with no
        further press, and its confirmation ends the probation."""
        self.boot(1)
        self.enable()                       # menu 1: probation, nothing confirmed
        self.turn_on()                      # INSTALL turns it on in the same boot
        self.assertEqual(self.g('waa-on').read_text(), self.turned_on(1))
        r = self.expect_wireless(2, up=False)
        self.assertEqual(self.state()['probation'], 'yes')
        self.stays_up(r)
        self.expect_wireless(3)
        self.assertEqual(self.state()['probation'], 'no')

    def test_resets_in_probation_wireless_starts_follow_aa_drs_rules(self):
        """A reset in a wireless probation start is the wireless part's (W):
        the probation neither ends nor fails; two W without a confirmed start
        latch wireless; the next start is then AA DR's own check (normal,
        still in probation) and its confirmation ends the probation."""
        self.boot(1)
        self.enable()
        self.turn_on()
        self.wireless_reset(2, up=False)
        self.wireless_reset(3, up=False)
        st = self.state()
        self.assertEqual((st['tripped'], st['probation'], st['previous'], st['recent'][-1]),
                         ('no', 'yes', 'failed_wireless', 'W'))
        r = self.expect_canonical(4, 'imu_failed', up=False)
        self.latched(3)
        st = self.state()
        self.assertEqual((st['tripped'], st['probation'], st['previous'], st['recent'][-2:]),
                         ('no', 'yes', 'failed_wireless', 'WW'))
        self.stays_up(r)
        self.expect_canonical(5, 'waa_disabled')
        self.assertEqual(self.state()['probation'], 'no')

    # ---- round 8: sticks of the one-start versions (v1.6.0, v1.6.1) ----------
    def test_an_old_sticks_one_start_request_is_refused(self):
        """G3a: an old stick's TURN ON (`waa-arm`, "for exactly one start")
        cannot be honoured by a guard that keeps the setting: refused with its
        own word, nothing written, whatever its stdout does."""
        before = self.tree()
        for args in (('waa-arm',), ('waa-arm', 'new')):
            r = self.call(*args)
            self.assertEqual((r.returncode, r.stdout), (2, 'waa_arm=old_stick\n'))
        with open('/dev/full', 'w') as devfull:
            r = subprocess.run(self.command + ['waa-arm', 'new'], env=self.env, stdout=devfull,
                               stderr=subprocess.PIPE, text=True)
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertEqual(self.tree(), before)
        self.turn_on()
        self.assertEqual(self.call('waa-arm').stdout, 'waa_arm=old_stick\n')   # on: unchanged
        self.assertEqual(self.g('waa-on').read_text(), self.turned_on(0))

    def test_an_old_sticks_cancel_removes_only_its_own_files(self):
        """G3b: `waa-cancel` is what an old stick's TURN OFF and SAVE LOGS
        (published stop_waa.sh) send: it removes the one-start files of those
        versions and never the setting, so a SAVE LOGS with a v1.6.1 stick
        does not turn wireless off."""
        self.turn_on()
        r = self.call('waa-cancel')
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_cancel=absent\n'))
        self.assertEqual(self.g('waa-on').read_text(), self.turned_on(0))
        self.put(BASE + '/guard/waa-arm', b'mx5dr-waa-arm-v1\n')
        self.put(BASE + '/guard/waa-consumed', b'mx5dr-waa-arm-v1\n')
        r = self.call('waa-cancel')
        self.assertEqual((r.returncode, r.stdout), (0, 'waa_cancel=revoked\n'))
        self.assertFalse(self.g('waa-arm').exists() or self.g('waa-consumed').exists())
        self.assertTrue(self.g('waa-on').is_file())
        r = self.call('waa-cancel', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-cancel'))
        self.assertEqual((r.returncode, r.stdout), (3, 'waa_cancel=unconfirmed\n'))
        self.expect_wireless(1)

    # ---- round 8: evidence that cannot be read; unconfirmed wireless starts --
    def test_unreadable_evidence_after_a_wireless_start_keeps_its_receipt(self):
        """G1 (codex-a 1): one read error on persist-state in the start after
        a wireless start whose SM reported a reset. The old positive receipt
        stays until the attempt is judged and durably advanced: the reset is
        still the wireless part's (latch, product counters unchanged) and this
        start is normal."""
        self.turn_on()
        self.expect_wireless(1)
        before = self.state()
        self.reset_during('wireless boot')
        r, text = self.staged(2, env=self.faulty('open:persist-state:%d:1' % EIO))
        self.assertEqual(text, self.canonical)
        after = self.state()
        self.assertEqual((after['previous'], after['fail_count'], after['recent'][-1]),
                         ('failed_wireless', before['fail_count'], 'W'))
        self.assertFalse(os.path.lexists(self.wstate / 'disable-next-start'))   # one W: below AA DR's rules
        self.record(2, 'evidence_unreadable')
        # Without a reset: the unreadable start is normal, the next one wireless.
        self.expect_wireless(3)
        r, text = self.staged(4, env=self.faulty('open:persist-state:%d:1' % EIO))
        self.assertEqual(text, self.canonical)
        self.record(4, 'evidence_unreadable')
        self.expect_wireless(5)
        # A receipt that cannot be read: never replaced before the attempt
        # moves on, no wireless in that start; the start after is wireless.
        r, text = self.staged(6, env=self.faulty('open:waa-last:%d:9' % EIO))
        self.assertEqual(text, self.canonical)
        self.record(6, 'evidence_unreadable')
        self.expect_wireless(7)

    def unconfirmed_wireless(self, n):
        """Boot n is wireless and ends before its confirmation (a short drive,
        or a crash that leaves no SM report)."""
        self.expect_wireless(n, up=False)

    def confirmed_wireless(self, n):
        self.expect_wireless(n)

    # ---- round 9 P2 (owner 2026-11-22): AA DR's own reset rules for wireless --
    def wireless_reset(self, n, up=True):
        """Boot n is wireless and the SM writes a reset report during it."""
        self.expect_wireless(n, up=up)
        self.reset_during('wireless boot %d' % n)

    def latched(self, n):
        self.assertEqual((self.wstate / 'disable-next-start').read_text(),
                         'reason=reset-in-wireless-boot boot=%s\n' % BOOTS[n])

    def test_one_wireless_reset_changes_nothing_for_the_next_start(self):
        """A reset in a wireless start is the wireless part's (mark W): no AA DR
        counter moves, and below AA DR's trip rules nothing is latched: the
        next start is wireless again. A later ordinary reset still counts as
        before."""
        self.turn_on()
        before = self.state()
        self.wireless_reset(1)
        self.expect_wireless(2)
        after = self.state()
        self.assertEqual((after['tripped'], after['previous'], after['fail_count'], after['recent'][-1]),
                         ('no', 'failed_wireless', before['fail_count'], 'W'))
        self.assertEqual(after['recent'].count('R'), before['recent'].count('R'))
        self.assertFalse(os.path.lexists(self.wstate / 'disable-next-start'))
        self.assertFalse(self.g('bt-fail').exists())
        self.assertIn('recent=' + after['recent'] + '\n', self.call('status').stdout)   # W is read, not refused
        self.call('waa-off')
        self.expect_canonical(3, None)                # boot 2 judged: wireless, no reset
        self.reset_during('ordinary boot')
        self.expect_canonical(4, None)
        self.assertEqual((self.state()['previous'], self.state()['fail_count']), ('failed_reset', '1'))

    def test_two_wireless_resets_latch_until_a_verified_save(self):
        """W W (TRIP_FAILURES without a confirmed start between): this start
        normal, the latch; a verified SAVE LOGS (prune_logs.sh) removes it and
        the setting applies again by itself. The marks stay in the window, so
        one more wireless reset latches again at once (intended)."""
        self.turn_on()
        self.wireless_reset(1)
        self.wireless_reset(2)
        self.expect_canonical(3, 'imu_failed')        # the judging start: the veto
        self.latched(2)
        st = self.state()
        self.assertEqual((st['tripped'], st['fail_count'], st['recent'][-2:]), ('no', '0', 'WW'))
        self.assertTrue(self.g('waa-on').is_file())
        self.expect_canonical(4, 'waa_disabled')      # the latch
        (self.wstate / 'disable-next-start').unlink()   # what a verified SAVE LOGS does
        self.wireless_reset(5)
        self.expect_canonical(6, 'imu_failed')
        self.latched(5)

    def test_reset_runs_follow_aa_drs_rules(self):
        """W C W: the confirmed start ends the run, no latch. W C W C W: three
        in the window, latch. W U W: an unconfirmed start does not end the run,
        latch. Round 10: three W in exactly ten marks latch; with the first
        one aged out and a confirmed start between the other two, no latch; a
        W in a full window is a state the guard still reads. (A W followed by
        nine unconfirmed starts and another W cannot happen: after three
        unconfirmed starts no start is wireless until a confirmed one, which
        ends the run.)"""
        for i, (seq, latches) in enumerate((('WCW', False), ('WCWCW', True), ('WUW', True),
                                            ('WCCCWCCCCW', True), ('WCCCCWCCCCW', False),
                                            ('CCCCCCCCCCW', False), ('WUUW', True))):
            with self.subTest(seq=seq):
                if i:
                    self.doCleanups(); self.setUp()       # a fresh car for each sequence
                self.turn_on()
                for k, mark in enumerate(seq):
                    n = 1 + k
                    if mark == 'W':
                        self.wireless_reset(n)
                    else:
                        self.expect_wireless(n, up=(mark == 'C'))
                n = 1 + len(seq)
                if latches:
                    self.expect_canonical(n, 'imu_failed')
                    self.latched(n - 1)
                else:
                    self.expect_wireless(n)
                    self.assertFalse(os.path.lexists(self.wstate / 'disable-next-start'))
                self.assertEqual(self.state()['fail_count'], '0')

    def test_an_aa_dr_reset_does_not_count_toward_the_wireless_pause(self):
        """Round 10 (fable-a F1): a reset in a start that was not wireless is
        AA DR's (mark R, its fail_count). With one wireless reset after it the
        wireless part has one, not two: no latch."""
        self.turn_on()
        self.expect_canonical(1, 'wcp', name='sm_WCP.conf')
        self.reset_during('the WCP start 1')      # judged at start 2: R
        self.wireless_reset(2)                    # judged at start 3: W
        self.expect_wireless(3)
        self.assertFalse(os.path.lexists(self.wstate / 'disable-next-start'))
        st = self.state()
        self.assertEqual((st['fail_count'], st['recent'][-2:]), ('1', 'RW'))

    def test_a_latch_that_cannot_be_written_turns_the_setting_off(self):
        """Fail closed: at the trip rules without the latch, the setting
        itself goes, so a lost latch never lets wireless go on."""
        self.turn_on()
        self.wireless_reset(1)
        self.wireless_reset(2)
        r, text = self.staged(3, env=self.faulty('create:.guard-latch:%d:1' % ENOSPC))
        self.assertEqual(text, self.canonical)
        self.assertEqual(self.state()['previous'], 'failed_wireless')
        self.assertFalse((self.wstate / 'disable-next-start').exists())
        self.assertFalse(self.g('waa-on').exists())
        self.expect_canonical(4, None)

    def test_a_run_of_unconfirmed_starts_changes_nothing(self):
        """Owner 2026-11-22: the short-start pause is gone (the radio's start
        is measured on the car now). Unconfirmed starts in a row never make a
        start normal, as for AA DR; no latch, the setting stays."""
        self.turn_on()
        for n in (1, 2, 3, 4):
            self.unconfirmed_wireless(n)
        self.assertEqual(self.state()['unconfirmed_count'], '3')
        self.assertFalse(os.path.lexists(self.wstate / 'disable-next-start'))
        self.expect_wireless(5)

    def test_a_confirmed_start_resets_the_run_of_unconfirmed_starts(self):
        """U, C, U, U: the run was reset by the confirmed start, so the next
        start is wireless."""
        self.turn_on()
        self.unconfirmed_wireless(1)
        self.confirmed_wireless(2)
        self.unconfirmed_wireless(3)
        self.unconfirmed_wireless(4)
        self.expect_wireless(5)

    def test_an_unreadable_record_at_the_judgement_is_the_wireless_part(self):
        """Round 9 A (codex-a 1, codex-b 1): a confirmed wireless start, an SM
        reset report, one read error on the waa-last read the judgement uses
        (the third open in that selection). The reset is the wireless part's
        (W, AA DR's fail_count unchanged), the start is normal, and AA DR's
        rules then apply to it: one more wireless reset latches. With the
        setting off an unreadable record changes nothing for AA DR."""
        self.turn_on()
        self.wireless_reset(1)
        r, text = self.staged(2, env=self.faulty('open:waa-last:%d:-3' % EIO), up=False)
        self.assertEqual(text, self.canonical)
        st = self.state()
        self.assertEqual((st['previous'], st['fail_count'], st['recent'][-1]), ('failed_wireless', '0', 'W'))
        self.assertFalse(os.path.lexists(self.wstate / 'disable-next-start'))
        self.record(2, 'evidence_unreadable')
        self.wireless_reset(3)
        self.expect_canonical(4, 'imu_failed')        # W (unreadable) U W: AA DR's two-reset rule
        self.latched(3)
        # AA DR only: the setting off, a record that cannot be read: an R as always.
        (self.wstate / 'disable-next-start').unlink()
        self.call('waa-off')
        self.expect_canonical(5, None)
        self.reset_during('ordinary boot')
        self.staged(6, env=self.faulty('open:waa-last:%d:9' % EIO))
        self.assertEqual((self.state()['previous'], self.state()['fail_count']), ('failed_reset', '1'))

    def test_a_later_record_is_not_replaced_by_the_held_back_one(self):
        """G5 (fable-a E): the start after a wireless start holds its
        "claimed" record back while the earlier receipt is evidence; when its
        own wireless record then fails, waa-last ends with that reason, not
        with the held-back "claimed"."""
        self.turn_on()
        self.expect_wireless(1)
        self.boot(2)
        r = self.select(env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-commit'))
        self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
        self.record(2, 'record_failed')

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
                # guard/timing (2026-11-25): the selection's own timing record,
                # new after the reference and different on every run.
                if p.name in ('lock', 'normal.waa.trial', 'waa-prepare', 'timing') or not p.is_file():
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
        # healthy_rule, attempts_since_healthy and healthy_previous left the
        # status output on 2026-12-06 with the unused healthy-marker rule.
        status = [l for l in self.call('status').stdout.splitlines() if not l.startswith(
            ('waa_', 'healthy_rule=', 'attempts_since_healthy=', 'healthy_previous='))]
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
