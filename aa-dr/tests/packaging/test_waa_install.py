"""Optional wireless Android Auto (waa), installer unit 2: payload, waa
Bluetooth XML, the NORMAL-only wireless candidate, menu 1/4/rebaseline and the
explicit single-use authorization (waa_arm.sh) with the real guard source.

Authored fixtures (SYNTHETIC, NOT OEM) like test_phone_imu_install: a
stock-shaped BdsConfiguration.xml, synthetic pins and placeholder payload
files (the payload is opaque to this unit). The stock BusyBox awk and the
original bds parse of the exact waa XML are in test_bds_parse_qemu.py.
"""
import hashlib
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest

import test_packaging
import test_phone_imu_install as imu

REPO = Path(__file__).resolve().parents[2]
TOKEN = test_packaging.TOKEN
TOUCH = test_packaging.TOUCH
WAA_TOKEN = '/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so'
WAA_XML = '/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml'
LINE = ('       <serialPort id="16" name="AA Wireless" noOfInstances="1" critical="false" enabled="true" '
        'uuidServer="4DE17A0052CB11E6BDF40800200C9A66" uuidClient="2AC15DBD01BE4334A0F46B0ED3456B43" writeDelay="3"/>\n')
PAYLOAD = [('libwaa-jciaapa.so', b'placeholder shim (not an ELF)'), ('waa-daemon', b'placeholder daemon'),
           ('ap/ap.sh', b'#!/bin/sh\n# placeholder\n'), ('ap/lib.sh', b'# placeholder\n')]
# The packaging before this unit (last change of aa-dr/packaging); env override.
REFERENCE = os.environ.get('MX5DR_PACKAGING_REFERENCE', 'cf5d9257d3c99b3ff1ae9f11e677e60151e054eb')


def sha(b):
    return hashlib.sha256(b).hexdigest()


def manifest(payload):
    return ''.join('%s  %s\n' % (sha(d), n) for n, d in payload)


def add_payload(bundle, payload=PAYLOAD, text=None):
    (bundle / 'waa/ap').mkdir(parents=True, exist_ok=True)
    for name, data in payload:
        (bundle / 'waa' / name).write_bytes(data)
    (bundle / 'waa/payload.sha256').write_text(manifest(payload) if text is None else text)


def wireless_form(canonical):
    return (canonical.replace(' env_value="' + TOKEN, ' env_value="' + WAA_TOKEN + ':' + TOKEN)
            .replace(' args="-interface dbus"', ' args="-interface dbus -configFilePath ' + WAA_XML + '"'))


def tree(root):
    """Every file and directory below root, backup set names normalised."""
    out = {}
    for p in sorted(root.rglob('*')):
        rel = re.sub(r'backups/\d{8}T\d{6}-\d+', 'backups/SET', str(p.relative_to(root)))
        if p.is_symlink():
            out[rel] = ('link', os.readlink(p))
        elif p.is_dir():
            out[rel] = ('dir', p.stat().st_mode & 0o7777)
        else:
            data = re.sub(rb'backup=\S+', b'backup=SET', p.read_bytes())
            out[rel] = ('file', p.stat().st_mode & 0o7777, data)
    return out


class Installer(imu.Installer):
    def setUp(self):
        super().setUp()
        self.guard_dir = self.base / 'guard'

    def candidate(self):
        return (self.guard_dir / 'normal.waa.trial').read_text()

    def prepare_record(self):
        return (self.guard_dir / 'waa-prepare').read_text()


class Install(unittest.TestCase):
    def fixture(self):
        i = Installer()
        self.addCleanup(i.doCleanups)
        i.setUp()
        return i

    def setUp(self):
        self.i = self.fixture()
        self.base, self.root, self.bundle = self.i.base, self.i.root, self.i.bundle
        self.guard_dir = self.i.guard_dir

    def check_candidate(self, i):
        normal = (i.guard_dir / 'normal.trial').read_text()
        canonical = normal.replace(imu.ARG, '')
        cand = i.candidate()
        # canonical -> candidate: exactly the two differences, nothing else.
        self.assertEqual(cand, wireless_form(canonical))
        a, b = canonical.splitlines(), cand.splitlines()
        self.assertEqual(len(a), len(b))
        changed = [(x, y) for x, y in zip(a, b) if x != y]
        self.assertEqual(len(changed), 2, changed)
        self.assertIn('env_value="' + WAA_TOKEN + ':' + TOKEN, changed[0][1] + changed[1][1])
        self.assertIn('args="-interface dbus -configFilePath ' + WAA_XML + '"', changed[0][1] + changed[1][1])
        # candidate -> canonical: undoing exactly those two gives the bytes back.
        undone = (cand.replace(WAA_TOKEN + ':', '', 1)
                  .replace(' -configFilePath ' + WAA_XML + '"', '"', 1))
        self.assertEqual(undone, canonical)
        self.assertNotIn('-wcp', cand)
        self.assertNotIn(WAA_TOKEN, (i.guard_dir / 'wcp.trial').read_text())
        return cand

    def test_prepared_candidate_payload_and_xml(self):
        add_payload(self.bundle)
        r = self.i.install()
        self.assertIn('Wireless AA (optional) prepared, not authorized', r.stdout)
        self.assertEqual(self.i.prepare_record(), 'mx5dr-waa-prepare-v1\nprepared=yes\nreason=ok\n')
        cand = self.check_candidate(self.i)
        self.assertIn('env_value="%s:%s"' % (WAA_TOKEN, TOKEN), cand)   # no other preload
        self.assertEqual((self.guard_dir / 'normal.waa.trial').stat().st_mode & 0o777, 0o600)
        waa = self.base / 'waa'
        for d in (waa, waa / 'ap'):
            self.assertEqual(d.stat().st_mode & 0o777, 0o700)
        for name, data in PAYLOAD:
            self.assertEqual((waa / name).read_bytes(), data)
            self.assertEqual((waa / name).stat().st_mode & 0o777, 0o700 if name in ('waa-daemon', 'ap/ap.sh') else 0o600)
        self.assertEqual((waa / 'payload.sha256').read_text(), manifest(PAYLOAD))
        xml = (waa / 'BdsConfiguration.xml').read_text()
        self.assertEqual(xml, imu.XML.replace('  </serviceConfiguration>', LINE + '  </serviceConfiguration>'))
        self.assertEqual(''.join(l for l in xml.splitlines(True) if 'name="AA Wireless"' not in l), imu.XML)
        self.assertEqual((waa / 'BdsConfiguration.xml.sha256').read_text(), sha(xml.encode()) + '\n')
        self.assertEqual((waa / 'BdsConfiguration.xml').stat().st_mode & 0o777, 0o600)
        self.assertFalse(list(self.base.rglob('*.new.*')))
        # Stock files untouched; a second menu 1 gives the same bytes.
        self.assertEqual(self.i.fx.sm.read_bytes(), self.i.fx.original)
        self.assertEqual(self.i.fx.wcp.read_bytes(), self.i.fx.original_wcp)
        self.assertEqual((self.root / 'jci/bds/BdsConfiguration.xml').read_text(), imu.XML)
        first = tree(self.base / 'waa'), cand
        self.i.install()
        self.assertEqual((tree(self.base / 'waa'), self.i.candidate()), first)

    def test_libpatch_preload_and_service_tuning(self):
        # The owner's touch mod line in jciAAPA, and a cmu-tune-like service
        # edit elsewhere in the same sm.conf.
        self.i.fx.add_touch()
        sm = self.i.fx.sm
        sm.write_text(sm.read_text().replace('</services>', '<service type="process" name="stage_wifi" '
                                             'path="/bin/true" autorun="no">\n</service>\n</services>'))
        add_payload(self.bundle)
        self.i.install()
        cand = self.check_candidate(self.i)
        self.assertIn('env_value="%s:%s:%s"' % (WAA_TOKEN, TOKEN, TOUCH), cand)
        self.assertIn('name="stage_wifi"', cand)

    def test_without_the_imu_channel(self):
        (self.root / 'jci/bds/bds').write_bytes(b'SYNTHETIC, NOT OEM: other bds')   # pins differ
        add_payload(self.bundle)
        r = self.i.install()
        self.assertIn('Wireless AA (optional) not prepared: stock_bluetooth_differs.', r.stdout)
        self.assertFalse((self.base / 'waa').exists())
        self.assertFalse((self.guard_dir / 'normal.waa.trial').exists())

    def aa_dr_tree(self, i):
        t = tree(i.root)
        return {k: v for k, v in t.items() if '/waa' not in k and not k.endswith('guard/waa-prepare')}

    def test_absent_or_invalid_payload_leaves_the_aa_dr_install_as_before(self):
        """Today's packaging (git REFERENCE) and this one without a payload give
        the same files and output; every invalid payload gives the same aa-dr
        files with a recorded reason and no waa files."""
        old = self.fixture()
        for p in old.bundle.iterdir():
            # Scripts only: the fixture's synthetic pins (*.sha256) stay.
            if p.is_file() and (p.suffix in ('.sh', '.awk') or p.name == 'trial') and p.name in subprocess.run(
                    ['git', '-C', str(REPO), 'ls-tree', '--name-only', REFERENCE, './packaging/'],
                    check=True, capture_output=True, text=True).stdout.replace('packaging/', '').split():
                p.write_bytes(subprocess.run(['git', '-C', str(REPO), 'show', '%s:./packaging/%s' % (REFERENCE, p.name)],
                                             check=True, capture_output=True).stdout)
        r_old = old.install()
        r_new = self.i.install()
        free = lambda text: re.sub(r'storage_available_kib=\d+', 'storage_available_kib=N', text)  # host disk
        self.assertEqual(free(r_new.stdout), free(r_old.stdout))
        self.assertEqual(r_new.stderr, r_old.stderr)
        # The installed tools are this change's own scripts: names and modes only.
        scripts = lambda t: {k: (v[:2] if '/mx5-aa-dr/tools/' in k else v) for k, v in t.items()}
        self.assertEqual(scripts(tree(self.root)), scripts(tree(old.root)))
        reference = scripts(self.aa_dr_tree(self.i))
        big = b'x' * (2 * 1024 * 1024 + 1)
        cases = {
            'missing_file': (PAYLOAD[:3], manifest(PAYLOAD)),
            'digest': ([(n, d + b'!') if n == 'waa-daemon' else (n, d) for n, d in PAYLOAD], manifest(PAYLOAD)),
            'order': (PAYLOAD, ''.join(manifest(PAYLOAD).splitlines(True)[::-1])),
            'extra_line': (PAYLOAD, manifest(PAYLOAD) + manifest(PAYLOAD).splitlines(True)[0]),
            'crlf': (PAYLOAD, manifest(PAYLOAD).replace('\n', '\r\n')),
            'no_newline': (PAYLOAD, manifest(PAYLOAD)[:-1]),
            'oversize': ([(n, big) if n == 'libwaa-jciaapa.so' else (n, d) for n, d in PAYLOAD], None),
            'symlink': (PAYLOAD, None),
            'waa_is_file': (None, None),
        }
        for name, (payload, text) in cases.items():
            with self.subTest(case=name):
                i = self.fixture()
                if payload is None:
                    (i.bundle / 'waa').write_text('not a folder')
                else:
                    add_payload(i.bundle, payload, text)
                if name == 'symlink':
                    target = i.bundle / 'waa/waa-daemon.real'
                    (i.bundle / 'waa/waa-daemon').rename(target)
                    (i.bundle / 'waa/waa-daemon').symlink_to(target)
                r = i.install()
                self.assertIn('Wireless AA (optional) not prepared: payload_invalid.', r.stdout)
                self.assertEqual(i.prepare_record(), 'mx5dr-waa-prepare-v1\nprepared=no\nreason=payload_invalid\n')
                self.assertFalse((i.base / 'waa').exists())
                self.assertEqual(scripts(self.aa_dr_tree(i)), reference)

    def test_not_persistent_beta_and_switching_removes_waa(self):
        add_payload(self.bundle)
        self.i.install()
        self.assertTrue((self.base / 'waa/waa-daemon').exists())
        r = self.i.install('SHADOW')
        self.assertIn('Wireless AA (optional) not prepared: not_persistent_beta.', r.stdout)
        self.assertFalse((self.base / 'waa').exists())
        self.assertFalse((self.guard_dir / 'normal.waa.trial').exists())
        self.i.install()
        shutil.rmtree(self.bundle / 'waa')
        r = self.i.install()                    # a bundle without the payload
        self.assertNotIn('Wireless AA', r.stdout)
        self.assertFalse((self.base / 'waa').exists())
        self.assertFalse((self.guard_dir / 'waa-prepare').exists())
        r = self.i.fx.run_script('install.sh', '--mode=BETA', '--one-boot')
        self.assertNotIn('Wireless AA', r.stdout)

    def test_stock_file_already_naming_waa_is_not_prepared(self):
        sm = self.i.fx.sm
        sm.write_text(sm.read_text() + '<!-- /data_persist/mx5-aa-dr/waa/ -->\n')
        add_payload(self.bundle)
        r = self.i.install()
        self.assertIn('not prepared: stock_has_waa.', r.stdout)
        self.assertFalse((self.guard_dir / 'normal.waa.trial').exists())

    def test_menu1_revokes_a_pending_authorization(self):
        add_payload(self.bundle)
        self.i.install()
        (self.guard_dir / 'waa-arm').write_text('pending\n')
        self.i.install()
        self.assertFalse((self.guard_dir / 'waa-arm').exists())

    def test_uninstall_removes_authorization_candidate_and_xml(self):
        add_payload(self.bundle)
        self.i.install()
        (self.guard_dir / 'waa-arm').write_text('pending\n')
        self.i.fx.run_script('uninstall.sh')
        for p in ('guard/waa-arm', 'guard/normal.waa.trial', 'guard/waa-prepare', 'waa/BdsConfiguration.xml',
                  'waa/BdsConfiguration.xml.sha256'):
            self.assertFalse((self.base / p).exists(), p)
        # Binaries stay for a running process's lifetime (menu 6 deletes them).
        self.assertTrue((self.base / 'waa/waa-daemon').exists())
        self.assertEqual(self.i.fx.sm.read_bytes(), self.i.fx.original)
        self.assertEqual(self.i.fx.wcp.read_bytes(), self.i.fx.original_wcp)
        self.assertEqual(self.i.fx.autostart.read_bytes(), self.i.fx.original_autostart)
        self.assertEqual((self.root / 'jci/bds/BdsConfiguration.xml').read_text(), imu.XML)
        self.i.install()                        # menu 1 again prepares it
        self.assertTrue((self.guard_dir / 'normal.waa.trial').exists())

    @unittest.skipUnless(shutil.which('busybox'), 'host busybox missing')
    def test_busybox_ash_installs_the_same_bytes(self):
        add_payload(self.bundle)
        self.i.install()
        want = (tree(self.base / 'waa'), self.i.candidate())
        other = self.fixture()
        add_payload(other.bundle)
        env = dict(os.environ, MX5DR_FIXTURE_ROOT=str(other.root))
        r = subprocess.run(['busybox', 'sh', str(other.bundle / 'install.sh'), '--mode=BETA'], env=env,
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertEqual((tree(other.base / 'waa'), other.candidate()), want)


class Editor(unittest.TestCase):
    def test_waa_entry_and_refusals(self):
        for awk in imu.SHELLS:
            with self.subTest(awk=awk):
                r = imu.edit(['-v', 'what=xml', '-v', 'entry=waa'], imu.XML, awk)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout, imu.XML.replace('  </serviceConfiguration>', LINE + '  </serviceConfiguration>'))
                cases = {
                    'id16': imu.XML.replace('id="14"', 'id="16"'),
                    'name': imu.XML.replace('Serial 5', 'AA Wireless'),
                    'server': imu.XML.replace('%032X' % 0x100e, '4de17a0052cb11e6bdf40800200c9a66'),
                    'client': imu.XML.replace('%032X' % 0x100e, '2AC15DBD01BE4334A0F46B0ED3456B43'),
                    'twice': r.stdout,
                    'id15': imu.XML.replace('id="14"', 'id="15"'),           # the IMU refusals hold too
                    'imu': imu.XML.replace('Serial 5', 'MX5DR IMU'),
                    'crlf': imu.XML.replace('\n', '\r\n'),
                    'full': imu.XML.replace('  </serviceConfiguration>', ''.join(
                        imu.SERIAL % (40 + i, 'L%d' % i, '%032X' % i, '%032X' % i) for i in range(13)) + '  </serviceConfiguration>'),
                }
                for name, text in cases.items():
                    bad = imu.edit(['-v', 'what=xml', '-v', 'entry=waa'], text, awk)
                    self.assertNotEqual(bad.returncode, 0, name)
                    self.assertIn('edit_bds:', bad.stderr)
                self.assertNotEqual(imu.edit(['-v', 'what=xml', '-v', 'entry=other'], imu.XML, awk).returncode, 0)
                # The IMU form is unchanged without entry=waa.
                self.assertEqual(imu.edit(['-v', 'what=xml'], imu.XML, awk).stdout,
                                 imu.XML.replace('  </serviceConfiguration>', imu.SERIAL % (15, 'MX5DR IMU', imu.UUID, imu.UUID) + '  </serviceConfiguration>'))


@unittest.skipUnless(shutil.which('g++'), 'host g++ missing')
class WithGuard(unittest.TestCase):
    """Installed files, the host build of the real guard source, waa_arm.sh,
    menu 2 (trial_status.sh) and rebaseline."""

    @classmethod
    def setUpClass(cls):
        cls.build = tempfile.TemporaryDirectory()
        cls.guard = Path(cls.build.name) / 'guard'
        subprocess.run(shlex.split(os.environ.get('GUARD_CXX', 'g++')) +
                       ['-std=c++11', '-Wall', '-Wextra', '-Werror', '-DMX5DR_GUARD_TESTING',
                        str(REPO / 'src/guard/guard.cpp'), str(REPO / 'src/runtime/sha256.cpp'), '-o', str(cls.guard)],
                       check=True)

    @classmethod
    def tearDownClass(cls):
        cls.build.cleanup()

    def setUp(self):
        self.i = Installer()
        self.addCleanup(self.i.doCleanups)
        self.i.setUp()
        self.root, self.base, self.bundle = self.i.root, self.i.base, self.i.bundle
        for d in ('tmp', 'data'):
            (self.root / d).mkdir(exist_ok=True)
        (self.root / 'proc/uptime').write_text('100.00 1.00\n')
        self.env = dict(os.environ, MX5DR_FIXTURE_ROOT=str(self.root), MX5DR_FIXTURE_GUARD=str(self.guard))
        add_payload(self.bundle)

    def guard_call(self, *args):
        return subprocess.run([str(self.guard)] + list(args), env=dict(os.environ, MX5DR_GUARD_ROOT=str(self.root)),
                              capture_output=True, text=True)

    def menu1(self):
        self.i.install()
        self.assertEqual(self.guard_call('enable').returncode, 0)

    def boot(self, n):
        (self.root / 'proc/sys/kernel/random/boot_id').write_text('%08x-1234-4234-8234-0123456789ab\n' % (0x30000000 + n))

    def select(self, n):
        self.boot(n)
        r = self.guard_call('select', '/jci/sm/sm.conf')
        self.assertEqual(r.returncode, 0, r.stderr)
        return Path(r.stdout.strip()).read_text()

    def script(self, name, *args):
        return subprocess.run(['sh', str(self.bundle / name)] + list(args), env=self.env, capture_output=True,
                              text=True, stdin=subprocess.DEVNULL)

    def waa_line(self):
        r = subprocess.run(['sh', str(self.bundle / 'trial_status.sh')], env=self.env, capture_output=True, text=True)
        line, = [l for l in (r.stdout + r.stderr).splitlines() if l.startswith('waa_prepared=')]
        return line

    def test_authorized_boot_gets_the_installed_candidate_once(self):
        self.menu1()
        self.assertEqual(self.waa_line(), 'waa_prepared=yes waa_reason=ok waa_inputs=ok waa_arm=absent waa_this_boot=none')
        r = self.script('waa_arm.sh')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('Wireless AA authorized for exactly one later CMU boot', r.stdout)
        self.assertFalse((self.root / 'data_persist/.mx5dr-install-lock').exists())
        r = self.script('waa_arm.sh')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('Wireless AA not authorized: pending', r.stderr)
        self.assertIn('waa_arm=pending', self.waa_line())
        cand = self.i.candidate()
        self.assertEqual(self.select(1), cand)
        self.assertEqual(self.waa_line(), 'waa_prepared=yes waa_reason=ok waa_inputs=ok waa_arm=consumed waa_this_boot=yes:ok')
        canonical = (self.base / 'guard/normal.trial').read_text().replace(imu.ARG, '')
        self.assertEqual(self.select(2), canonical)
        self.assertIn('waa_this_boot=none', self.waa_line())

    def test_refusals_of_the_script(self):
        r = self.script('waa_arm.sh')                       # not installed
        self.assertNotEqual(r.returncode, 0)
        self.i.install()                                    # installed, never enabled (no guard enable)
        r = self.script('waa_arm.sh')
        self.assertIn('Wireless AA not authorized: product:persist_unreadable', r.stderr)
        self.assertEqual(self.guard_call('enable').returncode, 0)
        (self.base / 'bt-off').unlink()                     # menu 11: IMU on
        r = self.script('waa_arm.sh')
        self.assertIn('not authorized: imu_on', r.stderr)
        (self.base / 'bt-off').write_text('off\n')
        (self.root / 'data_persist/waa').mkdir()
        (self.root / 'data_persist/waa/disable-next-start').write_text('x')
        r = self.script('waa_arm.sh')
        self.assertIn('not authorized: waa_disabled', r.stderr)
        self.assertFalse((self.base / 'guard/waa-arm').exists())
        self.assertNotIn('waa_prepared=yes waa_reason=ok waa_inputs=ok waa_arm=pending', self.waa_line())

    def test_rebaseline_invalidates_and_menu1_prepares_again(self):
        self.menu1()
        self.boot(1)
        self.assertEqual(self.script('waa_arm.sh').returncode, 0)
        tools = self.base / 'tools/rebaseline.sh'
        # Nothing changed: the no-op keeps both.
        r = subprocess.run(['sh', str(tools)], env=self.env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertTrue((self.base / 'guard/waa-arm').exists())
        # Another tool edits sm.conf: re-registered, the authorization and the
        # candidate (built from the old template) are gone.
        sm = self.i.fx.sm
        sm.write_text(sm.read_text() + '<!-- other tool -->\n')
        r = subprocess.run(['sh', str(tools)], env=self.env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertFalse((self.base / 'guard/waa-arm').exists())
        self.assertFalse((self.base / 'guard/normal.waa.trial').exists())
        self.assertEqual(self.i.prepare_record(), 'mx5dr-waa-prepare-v1\nprepared=no\nreason=rebaseline\n')
        self.assertIn('waa_prepared=no waa_reason=rebaseline waa_inputs=absent', self.waa_line())
        self.assertNotIn(WAA_TOKEN, self.select(2))
        self.assertIn('candidate_unreadable', self.script('waa_arm.sh').stderr)
        self.menu1()
        self.boot(3)
        self.assertEqual(self.script('waa_arm.sh').returncode, 0)
        self.assertEqual(self.select(4), self.i.candidate())
        self.assertIn('<!-- other tool -->', self.i.candidate())


if __name__ == '__main__':
    unittest.main()
