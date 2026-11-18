#!/usr/bin/env python3
"""Guard: optional wireless Android Auto (waa) candidate and its single-use
authorization (installer unit 2 of the parked wireless trial).

Host fixtures only; the same harness runs under ARM/QEMU through
GUARD_CXX/GUARD_RUNNER. The canonical result is what the guard publishes
today (the normal template with the IMU argument removed while bt-off holds).
The candidate is that result with exactly two differences (the shim first in
jciAAPA's LD_PRELOAD, the waa XML on the stock bds arguments). Only `waa-arm`
creates guard/waa-arm; the first persistent selection of a later boot
consumes it durably before any optional read and publishes the candidate
only when everything verifies; every other outcome is the canonical result.
"""
import hashlib, os, pathlib, re, shlex, signal, subprocess, sys, tempfile, time, unittest
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import test_guard  # noqa: E402
import test_guard_persistent  # noqa: E402
from test_guard_bt import ARG, with_bds, XML as BT_XML  # noqa: E402

HERE, BASE, TOKEN = test_guard.HERE, test_guard.BASE, test_guard.TOKEN
BOOTS = test_guard_persistent.BOOTS
WAA_TOKEN = '/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so'
WAA_XML = '/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml'
PAYLOAD = [('libwaa-jciaapa.so', b'author-fixture shim, not an ELF'), ('waa-daemon', b'author-fixture daemon'),
           ('ap/ap.sh', b'#!/bin/sh\n# author fixture\n'), ('ap/lib.sh', b'# author fixture lib\n')]
XML = b'<bdsConfig>author fixture waa</bdsConfig>\n'
# The guard as it was before this unit (last change of guard.cpp); env override.
REFERENCE = os.environ.get('MX5DR_GUARD_REFERENCE', 'd2f0de3f52e06e9d4cbbcd067c877885fa853e2d')
TRIAL_RE = re.compile(r'\S*/tmp/mx5dr-trial-[A-Za-z0-9]{6}/sm\.conf')
# The report fingerprint hashes inode numbers and mtimes of /data/*.out.
REPORTS_RE = re.compile(r'attempt_reports=[0-9a-f]{64}')


def sha(b):
    return hashlib.sha256(b).hexdigest()


def wireless_form(canonical):
    return (canonical.replace(' env_value="' + TOKEN, ' env_value="' + WAA_TOKEN + ':' + TOKEN)
            .replace(' args="-interface dbus"', ' args="-interface dbus -configFilePath ' + WAA_XML + '"'))


class Waa(test_guard_persistent.Fixture):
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
        self.enable()

    def install_waa(self):
        for d in ('waa', 'waa/ap'):
            (self.root / BASE / d).mkdir(exist_ok=True)
            (self.root / BASE / d).chmod(0o700)
        for name, data in PAYLOAD:
            self.put(BASE + '/waa/' + name, data, 0o700 if name in ('waa-daemon', 'ap/ap.sh') else 0o600)
        self.put(BASE + '/waa/payload.sha256', ''.join('%s  %s\n' % (sha(d), n) for n, d in PAYLOAD).encode())
        self.put(BASE + '/waa/BdsConfiguration.xml', XML)
        self.put(BASE + '/waa/BdsConfiguration.xml.sha256', (sha(XML) + '\n').encode())
        self.put(BASE + '/guard/normal.waa.trial', self.candidate.encode())

    def g(self, name):
        return self.root / BASE / 'guard' / name

    def waa_arm(self, expect='ok', env=None):
        r = self.call('waa-arm', env=env)
        self.assertEqual(r.stdout, 'waa_arm=%s\n' % expect if expect is not None else r.stdout, r.stderr)
        self.assertEqual(r.returncode, 0 if expect == 'ok' else 2, r.stdout + r.stderr)
        if expect == 'ok':
            self.assertTrue(self.g('waa-arm').is_file())
        return r

    def last(self):
        lines = self.g('waa-last').read_text().splitlines()
        self.assertEqual(lines[0], 'mx5dr-waa-v1')
        return dict(line.split('=', 1) for line in lines[1:])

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
        self.assertEqual(self.last(), dict(boot_id=BOOTS[n], requested='yes', committed='yes', reason='ok',
                                           trial=r.stdout.strip()))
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
            self.assertEqual(self.last(), dict(boot_id=BOOTS[n], requested='yes', committed='no', reason=reason,
                                               trial='none'))
            self.assertFalse(self.g('waa-arm').exists())
        return r

    def status(self):
        out = self.call('status').stdout
        return dict(line.split('=', 1) for line in out.splitlines() if line.startswith('waa_'))

    # ---- the authorized boot ------------------------------------------------
    def test_one_authorized_later_boot_is_wireless_exactly_once(self):
        self.assertEqual(self.status(), dict(waa_arm='absent', waa_inputs='ok', waa_this_boot='none'))
        self.waa_arm()
        arm = self.g('waa-arm').read_text()
        self.assertEqual(arm, 'mx5dr-waa-arm-v1\nboot_id=%s\ncandidate=%s\nxml=%s\nmanifest=%s\n' % (
            BOOTS[0], sha(self.candidate.encode()), sha(XML),
            sha((self.root / BASE / 'waa/payload.sha256').read_bytes())))
        self.assertEqual(self.g('waa-arm').stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.status()['waa_arm'], 'pending')
        r = self.expect_wireless(1)
        self.assertEqual(self.g('waa-consumed').read_text(), arm)
        self.assertEqual(self.status(), dict(waa_arm='consumed', waa_inputs='ok', waa_this_boot='yes:ok'))
        # The usual aa-dr confirmation works on the wireless trial.
        self.sm_process(r.stdout.strip())
        self.assertEqual(self.call('confirm').returncode, 0)
        self.assertEqual(self.state()['confirmed_boot'], BOOTS[1])
        for n in (2, 3):
            self.expect_canonical(n, None)
            self.assertEqual(self.status()['waa_this_boot'], 'none')
            self.sm_process(self.state()['attempt_trial'])
            self.assertEqual(self.call('confirm').returncode, 0)
        self.assertEqual(self.last()['boot_id'], BOOTS[1])  # nothing written without an authorization

    def test_same_boot_second_selection_declines_wireless(self):
        self.waa_arm()
        self.expect_wireless(1)
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(r.stdout, '')
        # A second authorization in that boot is consumed by a same-boot
        # invocation; the boot's committed record (naming its trial) stays.
        record = self.g('waa-last').read_bytes()
        self.waa_arm()
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(r.stdout, '')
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
        # The enabling boot never selects (aa-dr); the authorization made in it
        # does not wait for a later unsupervised boot.
        self.waa_arm()
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(self.last(), dict(boot_id=BOOTS[0], requested='yes', committed='no',
                                           reason='product_declined', trial='none'))
        self.assertFalse(self.g('waa-arm').exists())
        self.expect_canonical(1, None)
        # An input aa-dr declines (another tool edited sm.conf) consumes too.
        self.waa_arm()
        self.put('jci/sm/sm.conf', (test_guard.CFG + '<!-- other tool -->').encode())
        self.boot(2)
        r = self.select()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(self.last()['reason'], 'product_declined')
        self.assertFalse(self.g('waa-arm').exists())

    def test_wcp_consumes_and_never_gets_a_candidate(self):
        self.waa_arm()
        self.expect_canonical(1, 'wcp', name='sm_WCP.conf')
        self.expect_canonical(2, None)

    def test_imu_states(self):
        bt_off = self.root / BASE / 'bt-off'
        # Enabled IMU: never displaced (arm refused; a later change declines).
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
        # Failure records: never overridden.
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
        # An IMU meant ON but declined for another reason is not "off".
        self.waa_arm()
        bt_off.unlink()
        (self.root / BASE / 'bt/BdsConfiguration.xml').write_bytes(BT_XML + b' ')
        self.expect_canonical(n, 'imu_not_off')
        # IMU never prepared (no argument in the template): off.
        bt_off.write_text('off\n')
        (self.root / BASE / 'bt/BdsConfiguration.xml').write_bytes(BT_XML)
        for p, text in (('normal.trial', self.canonical), ('wcp.trial', self.wcp_canonical)):
            self.put(BASE + '/guard/' + p, text.encode())
        bt_off.unlink()
        self.enable()
        self.waa_arm()
        self.expect_wireless(n + 1)
        self.assertIn('use=no\nreason=not_installed\n', self.g('bt-last').read_text())

    def test_waa_disable_markers_existence_only_fail_closed(self):
        state = self.root / 'data_persist/waa'
        n = 1
        cases = [('file', lambda: (state.mkdir(), (state / 'bt-fail').write_text('x'))),
                 ('dir', lambda: (state.mkdir(), (state / 'disable-next-start').mkdir())),
                 ('symlink', lambda: (state.mkdir(), (state / 'bt-fail').symlink_to('/nonexistent'))),
                 ('state_is_file', lambda: state.write_text('x')),
                 ('state_is_symlink', lambda: state.symlink_to(self.root / 'tmp'))]
        if os.geteuid() != 0:
            cases.append(('unreadable', lambda: (state.mkdir(), state.chmod(0))))
        for name, make in cases:
            with self.subTest(case=name):
                make()
                self.waa_arm('waa_disabled')
                self.clear_state(state)
                self.waa_arm()
                make()
                self.expect_canonical(n, 'waa_disabled')
                self.clear_state(state)
                n += 1
        state.mkdir()
        (state / 'credentials').write_text('other daemon files do not matter')
        self.waa_arm()
        self.expect_wireless(n)

    @staticmethod
    def clear_state(state):
        if state.is_symlink() or state.is_file():
            state.unlink()
            return
        state.chmod(0o700)
        for p in state.iterdir():
            p.rmdir() if p.is_dir() and not p.is_symlink() else p.unlink()
        state.rmdir()

    # ---- each optional input ------------------------------------------------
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
                saved = {p: p.read_bytes() for p in [self.g('normal.waa.trial'), manifest] + list(waa.rglob('*'))
                         if p.is_file()}
                self.waa_arm()
                mutate()
                self.expect_canonical(n, reason)
                if not reason.endswith('_changed'):   # *_changed: consistent, but not the authorized bytes
                    self.assertNotEqual(self.status()['waa_inputs'], 'ok')
                for p, b in saved.items():
                    p.write_bytes(b)
                self.assertEqual(self.status()['waa_inputs'], 'ok')
        self.waa_arm()
        self.expect_wireless(len(cases) + 1)

    def test_candidate_must_be_canonical_plus_exactly_two_differences(self):
        cand = self.g('normal.waa.trial')
        bad = [self.canonical,                                                   # no differences
               self.candidate.replace(WAA_TOKEN + ':' + TOKEN, TOKEN + ':' + WAA_TOKEN),  # order
               self.candidate.replace('-configFilePath ' + WAA_XML, '-configFilePath ' + WAA_XML.replace('waa/', 'bt/')),
               self.candidate.replace('</services>', '<!-- extra -->\n</services>'),  # a third difference
               self.candidate.replace(' -configFilePath ' + WAA_XML, ''),         # one difference only
               wireless_form(self.normal)]                                       # IMU argument kept
        for n, text in enumerate(bad, start=1):
            with self.subTest(case=n):
                cand.write_text(text)
                self.waa_arm('candidate_mismatch')
                self.assertEqual(self.status()['waa_inputs'], 'candidate_mismatch')
        cand.write_text(self.candidate)
        # A canonical configuration already naming waa files never has a candidate.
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
            ('xml_unreadable', lambda: waa.chmod(0o750 | 0o020)),
            ('xml_unreadable', lambda: (waa / 'BdsConfiguration.xml').chmod(0o666)),
            ('manifest_unreadable', lambda: (waa / 'payload.sha256').chmod(0o622)),
            ('candidate_unreadable', lambda: self.g('normal.waa.trial').chmod(0o660)),
        ]
        for n, (reason, mutate) in enumerate(cases, start=1):
            with self.subTest(case=n, reason=reason):
                self.waa_arm()
                mutate()
                self.waa_arm(None)  # pending
                self.expect_canonical(n, reason)
                self.waa_arm(reason)
                for p in [waa, waa / 'ap']:
                    p.chmod(0o700)
                if (waa / 'ap/ap.saved').exists():
                    (waa / 'ap/ap.sh').unlink()
                    (waa / 'ap/ap.saved').rename(waa / 'ap/ap.sh')
                for name, _ in PAYLOAD:
                    (waa / name).chmod(0o600)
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
        (waa / 'libwaa-jciaapa.so').write_bytes(b'x' * (2 * 1024 * 1024))   # at the cap: accepted
        (waa / 'payload.sha256').write_text(''.join('%s  %s\n' % (sha((waa / n).read_bytes()), n) for n, _ in PAYLOAD))
        self.waa_arm()
        (waa / 'libwaa-jciaapa.so').write_bytes(big)
        self.expect_canonical(1, 'payload_invalid')
        # Manifest shapes: missing line, reordered, extra line, CRLF, oversize.
        good = ''.join('%s  %s\n' % (sha(d), n) for n, d in PAYLOAD)
        for name, data in PAYLOAD:
            (waa / name).write_bytes(data)
        lines = good.splitlines(True)
        for text in (''.join(lines[:3]), ''.join([lines[1], lines[0]] + lines[2:]), good + good.splitlines(True)[0],
                     good.replace('\n', '\r\n'), good.replace('  ', ' '), good + 'x' * 1100):
            (waa / 'payload.sha256').write_text(text)
            self.waa_arm('manifest_unreadable' if len(text) > 1024 else 'payload_invalid')
        (waa / 'payload.sha256').write_text(good)
        # No payload at all (never installed, or removed): never authorized; a
        # forged authorization is consumed and declines.
        for p in sorted(waa.rglob('*'), reverse=True):
            p.rmdir() if p.is_dir() else p.unlink()
        waa.rmdir()
        self.g('normal.waa.trial').unlink()
        self.assertEqual(self.status(), dict(waa_arm='consumed', waa_inputs='absent', waa_this_boot='no:payload_invalid'))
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
        # Group-writable or a symlink: not trusted (consumed all the same).
        self.waa_arm()
        self.g('waa-arm').chmod(0o620)
        self.expect_canonical(n, 'arm_invalid')
        self.waa_arm()
        self.g('waa-arm').rename(self.g('elsewhere'))
        self.g('waa-arm').symlink_to(self.g('elsewhere'))
        self.expect_canonical(n + 1, 'arm_invalid')
        self.assertTrue(self.g('waa-consumed').is_symlink())
        # A directory cannot be renamed over the consumed record: it stays,
        # and every selection declines wireless with a reason.
        self.g('waa-consumed').unlink()
        self.g('waa-consumed').write_text('previous')
        self.g('waa-consumed').chmod(0o600)
        self.g('waa-arm').mkdir()
        for k in (n + 2, n + 3):
            r, text = self.staged(k)
            self.assertEqual(text, self.canonical)
            self.assertEqual(self.last()['reason'], 'consume_failed')
            self.assertEqual(self.last()['committed'], 'no')
        self.assertEqual(self.status()['waa_arm'], 'invalid')

    # ---- durability, cuts and the time bound ---------------------------------
    def test_fsync_failures_never_publish_wireless(self):
        n = 1
        for stage, reason in (('waa-consume', 'consume_failed'), ('waa-commit', 'record_failed'),
                              ('persist-state', None), ('last-boot', None)):
            with self.subTest(stage=stage):
                self.waa_arm()
                self.boot(n)
                r = self.select(env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC=stage))
                self.assertFalse(self.g('waa-arm').exists())
                if reason:
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
                    self.assertEqual(self.last(), dict(boot_id=BOOTS[n], requested='yes', committed='no',
                                                       reason=reason, trial='none'))
                else:
                    self.assertNotEqual(r.returncode, 0)
                    self.assertEqual(r.stdout, '')
                    self.assertEqual(self.last(), dict(boot_id=BOOTS[n], requested='yes', committed='no',
                                                       reason='state_write_failed', trial='none'))
                self.assertEqual([p.read_text() for p in (self.root / 'tmp').glob('mx5dr-trial-*/sm.conf')
                                  if p.read_text() == self.candidate], [])
                n += 1
        # The first record of the consumption itself failing: canonical, no record.
        self.waa_arm()
        self.boot(n)
        r = self.select(env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-last'))
        self.assertEqual(pathlib.Path(r.stdout.strip()).read_text(), self.canonical)
        self.assertFalse(self.g('waa-arm').exists())
        self.assertEqual(self.last()['committed'], 'no')
        self.expect_canonical(n + 1, None)

    def test_power_cut_at_each_boundary(self):
        """A cut (the guard is killed by its own deadline at a hang point)
        before the durable consumption leaves the authorization for the next
        boot (the review's acknowledged residual: the operator keeps the trial
        supervised through selection); every cut after it never yields
        wireless again."""
        n = 1
        for stage, consumed, record in (('waa-consume', False, None), ('waa-consumed', True, None),
                                        ('waa', True, ('no', 'consumed')), ('waa-staged', True, ('yes', 'ok'))):
            with self.subTest(stage=stage):
                self.waa_arm()
                self.boot(n)
                started = time.monotonic()
                r = self.select(env=dict(self.env, MX5DR_GUARD_HANG=stage, MX5DR_GUARD_ALARM='2'))
                self.assertLess(time.monotonic() - started, 20)
                self.assertEqual(r.returncode, -signal.SIGALRM)
                self.assertEqual(r.stdout, '')
                self.assertEqual(self.g('waa-arm').exists(), not consumed)
                if record:
                    last = self.last()
                    self.assertEqual((last['boot_id'], last['committed'], last['reason']), (BOOTS[n],) + record)
                # The next boot: aa-dr decides as always; wireless only if the
                # authorization was never consumed.
                if consumed:
                    self.expect_canonical(n + 1, None)
                else:
                    self.expect_wireless(n + 1)
                n += 2

    def test_guard_timeout_during_optional_work_has_consumed_already(self):
        self.waa_arm()
        self.boot(1)
        # The optional reads are reached only after consumption: hang there.
        r = self.select(env=dict(self.env, MX5DR_GUARD_HANG='waa', MX5DR_GUARD_ALARM='2'))
        self.assertEqual(r.returncode, -signal.SIGALRM)
        self.assertFalse(self.g('waa-arm').exists())
        self.assertEqual(self.last(), dict(boot_id=BOOTS[1], requested='yes', committed='no', reason='consumed',
                                           trial='none'))
        # Without an authorization the hang point is never reached.
        self.expect_canonical(2, None, env=dict(self.env, MX5DR_GUARD_HANG='waa', MX5DR_GUARD_ALARM='2'))

    def test_concurrent_selection_publishes_at_most_one_wireless(self):
        self.waa_arm()
        self.boot(1)
        procs = [subprocess.Popen(self.command + ['select', '/jci/sm/sm.conf'], env=self.env, text=True,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(8)]
        outs = [p.communicate()[0] for p in procs]
        self.assertEqual(sum(p.returncode == 0 for p in procs), 1)
        texts = [pathlib.Path(o.strip()).read_text() for o in outs if o.strip()]
        self.assertEqual(texts, [self.candidate])

    # ---- creation ------------------------------------------------------------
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
        # A failed publication is revoked; an unconfirmed revocation is explicit.
        r = self.call('waa-arm', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-arm'))
        self.assertEqual(r.returncode, 2)
        self.assertFalse(self.g('waa-arm').exists())
        r = self.call('waa-arm', env=dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-arm,waa-arm-cancel'))
        self.assertEqual(r.returncode, 3)
        self.assertIn('unable to confirm durable rollback', r.stderr)
        self.assertFalse(self.g('waa-arm').exists())
        # Tripped product: refused.
        self.staged(1)                       # unconfirmed probation boot
        self.reset_during('boot1')
        self.product_boot(2, expect=False)   # probation reset trips
        self.waa_arm('product:tripped:probation')
        # Nothing but waa-arm creates it: enable, check, verify, status, confirm.
        for args in (('enable',), ('check',), ('verify',), ('status',), ('confirm',)):
            self.call(*args)
            self.assertFalse(self.g('waa-arm').exists(), args)

    def test_existing_rules_still_apply_to_the_wireless_boot(self):
        """Probation: the wireless boot (unconfirmed) followed by an SM reset
        trips the product exactly as any boot; no IMU failure is attributed."""
        self.waa_arm()
        self.expect_wireless(1)
        self.reset_during('wireless boot')
        self.product_boot(2, expect=False)
        self.assertEqual(self.state()['tripped'], 'probation')
        self.assertFalse(self.g('bt-fail').exists())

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
