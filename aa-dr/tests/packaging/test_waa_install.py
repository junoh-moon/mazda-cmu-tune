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
from unittest.mock import patch

import test_packaging
import test_phone_imu_install as imu

REPO = Path(__file__).resolve().parents[2]
TOKEN = test_packaging.TOKEN
TOUCH = test_packaging.TOUCH
WAA_TOKEN = '/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so'
WAA_XML = '/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml'
WAA_AAC_TOKEN = '/data_persist/mx5-aa-dr/waa/libwaa-aacfix.so'
AAC_LINE = '            <environ_var env_name="LD_PRELOAD" env_value="%s"/>\n' % WAA_AAC_TOKEN
BASE_LOGS = 'data_persist/mx5-aa-dr/logs'
LINE = ('       <serialPort id="16" name="AA Wireless" noOfInstances="1" critical="false" enabled="true" '
        'uuidServer="4DE17A0052CB11E6BDF40800200C9A66" uuidClient="2AC15DBD01BE4334A0F46B0ED3456B43" writeDelay="3" '
        'securityLevel="LEVEL3"/>\n')
STOCK_HFP = 'hfpSupportedFeatures="0x0000006F"'
S4_HFP = 'hfpSupportedFeatures="0x0000026F"'
V166_XML = imu.XML.replace('  </serviceConfiguration>', LINE + '  </serviceConfiguration>')
S4_XML = V166_XML.replace(STOCK_HFP, S4_HFP)
# A stand-in for the other track's on-car decoder self-test: MX5DR_FIXTURE_SELFTEST selects pass,
# fail:<reason>, hang or the two-attempt sequences timeout-then-pass / timeout-then-error. It prints
# the marker line without build= and follows the script's exit contract. MX5DR_FIXTURE_SELFTEST_STATE,
# when set, is a counter file: each invocation increments it, so a test can count attempts and make
# the first and second answers differ.
FAKE_SELFTEST = (b'#!/bin/sh\n'
                 b'n_file=${MX5DR_FIXTURE_SELFTEST_STATE:-}\n'
                 b'n=0\n'
                 b'[ -n "$n_file" ] && [ -f "$n_file" ] && n=$(cat "$n_file")\n'
                 b'n=$((n + 1))\n'
                 b'[ -n "$n_file" ] && echo "$n" > "$n_file"\n'
                 b'case "${MX5DR_FIXTURE_SELFTEST:-pass}" in\n'
                 b'  pass) echo "pass ms=1899 bytes=534376"; exit 0;;\n'
                 b'  fail:*) why=${MX5DR_FIXTURE_SELFTEST#fail:}; echo "fail why=$why ms=1900"; exit 1;;\n'
                 b'  fail) echo "fail why=error ms=1900"; exit 1;;\n'
                 b'  hang) sleep 60;;\n'
                 b'  garbage) echo "not a marker line"; exit 0;;\n'
                 b'  timeout-then-pass) [ "$n" = 1 ] && { echo "fail why=timeout ms=1900"; exit 1; }\n'
                 b'    echo "pass ms=1899 bytes=534376"; exit 0;;\n'
                 b'  timeout-then-error) [ "$n" = 1 ] && { echo "fail why=timeout ms=1900"; exit 1; }\n'
                 b'    echo "fail why=error ms=1900"; exit 1;;\n'
                 b'  *) echo "pass ms=1899 bytes=534376"; exit 0;;\n'
                 b'esac\n')
PAYLOAD = [('libwaa-jciaapa.so', b'placeholder shim (not an ELF)'), ('waa-daemon', b'placeholder daemon'),
           ('ap/ap.sh', b'#!/bin/sh\n# placeholder\n'), ('ap/lib.sh', b'# placeholder\n'),
           ('libwaa-aacfix.so', b'placeholder AAC adapter (not an ELF)'),
           ('aac-selftest.sh', FAKE_SELFTEST), ('aac-selftest.aac', b'placeholder AAC clip')]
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


def aac_form(text):
    """The AAC adapter first in aap_service's preload: the stock aap_service has none, so a new line
    before its closing tag (an existing value, as on the owner's car, gets the token as a prefix)."""
    start = text.index('name="aap_service"')
    end = text.index('        </service>', start)
    block = text[start:end]
    if 'LD_PRELOAD' in block:
        at = start + block.index(' env_name="LD_PRELOAD" env_value="') + len(' env_name="LD_PRELOAD" env_value="')
        return text[:at] + WAA_AAC_TOKEN + ':' + text[at:]
    return text[:end] + AAC_LINE + text[end:]


def wireless_form(canonical):
    return aac_form(canonical.replace(' env_value="' + TOKEN, ' env_value="' + WAA_TOKEN + ':' + TOKEN)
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


BUILD = None
GUARD = None


def setUpModule():
    """One host build of the real guard source (MX5DR_GUARD_TESTING) for the
    installer's own guard check and the WithGuard tests."""
    global BUILD, GUARD
    BUILD = tempfile.TemporaryDirectory()
    GUARD = Path(BUILD.name) / 'guard'
    subprocess.run(shlex.split(os.environ.get('GUARD_CXX', 'g++')) +
                   ['-std=c++11', '-Wall', '-Wextra', '-Werror', '-DMX5DR_GUARD_TESTING',
                    str(REPO / 'src/guard/guard.cpp'), str(REPO / 'src/runtime/sha256.cpp'), '-o', str(GUARD)],
                   check=True)


def tearDownModule():
    BUILD.cleanup()


# aap_service as the stock sm.conf declares it (NA 74.00.324A jci/sm/sm.conf): the wireless candidate puts
# the AAC adapter in front of its (absent) preload.
AAP_SERVICE = ('        <service type="process" name="aap_service" path="/usr/bin/aap_service" autorun="yes" '
               'retry_count="0" reset_board="yes" stop_timeout="30000" affinity_mask="0x02">\n'
               '            <dependency type="service" value="devicemanager"/>\n'
               '        </service>\n')


BT_ARG = b' -configFilePath /data_persist/mx5-aa-dr/bt/BdsConfiguration.xml'


class Installer(imu.Installer):
    def setUp(self):
        super().setUp()
        # The stand-in's default is a failed self-test: most packaging fixtures carry no stock player or
        # attribute files, so they cannot derive a valid aac selection. The stream tests set `pass` (and a
        # short timeout for the hanging case) explicitly where that is what they check.
        env = patch.dict(os.environ, {'MX5DR_FIXTURE_SELFTEST': os.environ.get('MX5DR_FIXTURE_SELFTEST', 'fail:error'),
                                      'MX5DR_FIXTURE_SELFTEST_LIMIT': os.environ.get('MX5DR_FIXTURE_SELFTEST_LIMIT', '1')})
        env.start()
        self.addCleanup(env.stop)
        self.guard_dir = self.base / 'guard'
        for name in ('sm.conf', 'sm_WCP.conf'):
            path = self.root / 'jci/sm' / name
            path.write_text(path.read_text().replace('</services>', AAP_SERVICE + '</services>'))
        self.fx.original = self.fx.sm.read_bytes()
        self.fx.original_wcp = self.fx.wcp.read_bytes()

    def install(self, mode='BETA', ok=True, guard=True, target=False):
        """Menu 1; the guard check of the candidate runs with the host build
        (guard=False: a fixture without one, recorded as unverified).
        target=True: the host build also stands for the guard this bundle
        installs, so menu 1 runs its enable and turns wireless on, as on the
        car (MX5DR_FIXTURE_TARGET_GUARD)."""
        env = {'MX5DR_FIXTURE_GUARD': str(GUARD)} if guard else {}
        if target:
            env['MX5DR_FIXTURE_TARGET_GUARD'] = str(GUARD)
        with patch.dict(os.environ, env):
            if not guard:
                os.environ.pop('MX5DR_FIXTURE_GUARD', None)
            if not target:
                os.environ.pop('MX5DR_FIXTURE_TARGET_GUARD', None)
            return super().install(mode, ok)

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
        # canonical -> candidate: exactly the three differences, nothing else.
        self.assertEqual(cand, wireless_form(canonical))
        self.assertEqual(cand.count(AAC_LINE), 1)
        a, b = canonical.splitlines(), cand.replace(AAC_LINE, '', 1).splitlines()
        self.assertEqual(len(a), len(b))
        changed = [(x, y) for x, y in zip(a, b) if x != y]
        self.assertEqual(len(changed), 2, changed)
        self.assertIn('env_value="' + WAA_TOKEN + ':' + TOKEN, changed[0][1] + changed[1][1])
        self.assertIn('args="-interface dbus -configFilePath ' + WAA_XML + '"', changed[0][1] + changed[1][1])
        # candidate -> canonical: undoing exactly those two gives the bytes back.
        undone = (cand.replace(AAC_LINE, '', 1).replace(WAA_TOKEN + ':', '', 1)
                  .replace(' -configFilePath ' + WAA_XML + '"', '"', 1))
        self.assertEqual(undone, canonical)
        self.assertNotIn('-wcp', cand)
        self.assertNotIn(WAA_TOKEN, (i.guard_dir / 'wcp.trial').read_text())
        return cand

    def test_prepared_candidate_payload_and_xml(self):
        add_payload(self.bundle)
        r = self.i.install()
        self.assertIn('Wireless AA (optional) prepared; fixture: not turned on (no target guard).', r.stdout)
        self.assertEqual(self.i.prepare_record(), 'mx5dr-waa-prepare-v1\nprepared=yes\nreason=ok\n')
        # The daemon's private state directory, provisioned root-only (0700).
        state = self.root / 'data_persist/waa'
        self.assertEqual((state.is_dir(), state.stat().st_mode & 0o7777), (True, 0o700))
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
        self.assertEqual(xml, S4_XML)
        self.assertFalse((self.base / 'bt').exists())   # the phone channel left on 2026-12-06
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

    def test_upgrade_replaces_the_old_wireless_xml_and_its_digest(self):
        add_payload(self.bundle)
        self.i.install()
        xml = self.base / 'waa/BdsConfiguration.xml'
        digest = xml.with_suffix('.xml.sha256')
        # d6eee080 also enabled the OEM UART sniffer in the generated copy.
        calltrace = S4_XML.replace('uartsnifferenable="false"', 'uartsnifferenable="true"')
        for version, previous in (('v1.6.6', V166_XML), ('calltrace', calltrace)):
            with self.subTest(version=version):
                xml.write_text(previous)
                digest.write_text(sha(previous.encode()) + '\n')
                self.i.install()
                self.assertIn('prepared=yes\nreason=ok', self.i.prepare_record())
                self.assertEqual(xml.read_bytes(), S4_XML.encode())
                self.assertEqual(digest.read_text(), sha(S4_XML.encode()) + '\n')

    def test_wireless_refused_unless_one_stock_hfp_feature_word_can_change(self):
        add_payload(self.bundle)
        stock = self.root / 'jci/bds/BdsConfiguration.xml'
        for word in ('', S4_HFP, STOCK_HFP + '/>\n   <hfpConfiguration ' + STOCK_HFP):
            with self.subTest(word=word):
                stock.write_text(imu.XML.replace(STOCK_HFP, word))
                self.i.pin()
                self.i.install()
                self.assertIn('prepared=no\nreason=xml_failed', self.i.prepare_record())
                self.assertFalse((self.guard_dir / 'normal.waa.trial').exists())
                self.assertTrue((self.guard_dir / 'normal.trial').is_file())

    def test_wireless_refused_when_editor_also_enables_hci_trace(self):
        add_payload(self.bundle)
        editor = self.bundle / 'edit_bds.awk'
        trace_on = r'entry == "waa" { sub(/uartsnifferenable="false"/, "uartsnifferenable=\"true\"") }'
        editor.write_text(trace_on + '\n' + editor.read_text())
        self.i.install()
        self.assertIn('prepared=no\nreason=xml_failed', self.i.prepare_record())
        self.assertFalse((self.guard_dir / 'normal.waa.trial').exists())

    def test_install_forgets_the_access_points_tuned_verdicts(self):
        """The AP worker (waa/ap/ap.sh) keeps its start records in the daemon's state directory, each
        named ap-*: ap-tuned-try (on flash before a tuned start's scan and radio start, removed once
        the AP is ready; an unfinished one makes later starts plain and without a scan) and
        ap-tuned-refused (the radio refused the tuned lines once). ap-scan-try is a stale record of
        the 2026-11-23 builds. A new version may carry another tuned file and another scan: an
        INSTALL that prepares wireless removes every ap-* file (by pattern, so a record a later
        build adds is not missed), never a directory, and nothing else there."""
        add_payload(self.bundle)
        self.i.install()
        state = self.root / 'data_persist/waa'
        # none at all (the pattern matches nothing): no warning
        r = self.i.install()
        self.assertNotIn('cannot forget the access point start records', r.stdout)
        # INSTALL discards checkpoints from the retired comparison, including staged writes.
        for name in ('ap-tuned-try', 'ap-tuned-refused', 'ap-scan-try', 'ap-a-later-record', 'other',
                     'radio-arm', 'radio-arm-retired', '.radio-arm.new', '.radio-arm-retired.new'):
            (state / name).write_text('x\n')
        (state / 'ap-dir').mkdir()
        r = self.i.install()
        self.assertIn('Wireless AA (optional) prepared', r.stdout)
        self.assertNotIn('cannot forget the access point start records', r.stdout)
        self.assertEqual(sorted(p.name for p in state.iterdir() if p.name.startswith(('ap-', 'other', 'radio-', '.radio-'))),
                         ['ap-dir', 'other'])
        self.assertEqual(state.stat().st_mode & 0o7777, 0o700)
        # an install that prepares no wireless leaves the state directory as it is
        for name in ('ap-tuned-try', 'ap-tuned-refused'):
            (state / name).write_text('x\n')
        r = self.i.install('SHADOW')
        self.assertIn('not prepared: not_persistent_beta', r.stdout)
        self.assertTrue((state / 'ap-tuned-try').is_file() and (state / 'ap-tuned-refused').is_file())

    def test_prepared_only_when_the_guard_accepts_the_candidate(self):
        """A harmless comment naming the stock bds arguments makes the guard's
        transform ambiguous: the installer's own guard check refuses, so menu 2
        never says prepared for a candidate the guard would not select."""
        sm = self.i.fx.sm
        sm.write_text(sm.read_text().replace('</services>', '<!-- was: args="-interface dbus" -->\n</services>'))
        add_payload(self.bundle)
        r = self.i.install()
        self.assertIn('Wireless AA (optional) not prepared: guard_candidate_mismatch.', r.stdout)
        self.assertEqual(self.i.prepare_record(), 'mx5dr-waa-prepare-v1\nprepared=no\nreason=guard_candidate_mismatch\n')
        self.assertFalse((self.guard_dir / 'normal.waa.trial').exists())
        # Without any guard to ask (a fixture only): recorded as unverified.
        other = self.fixture()
        add_payload(other.bundle)
        other.install(guard=False)
        self.assertEqual(other.prepare_record(), 'mx5dr-waa-prepare-v1\nprepared=yes\nreason=unverified\n')

    def test_damaged_bundle_still_revokes_first_and_space_falls_back(self):
        add_payload(self.bundle)
        self.i.install()
        (self.guard_dir / 'waa-arm').write_text('pending\n')
        # A transfer error in an optional file under the outer manifest: the
        # whole bundle is refused, but only after the authorization is gone.
        (self.bundle / 'SHA256SUMS').write_text('%s  waa/waa-daemon\n' % ('0' * 64))
        r = self.i.install(ok=False)
        self.assertIn('Bundle checksum mismatch', r.stderr)
        self.assertIn('An old one-start wireless AA request was removed', r.stdout)
        self.assertFalse((self.guard_dir / 'waa-arm').exists())
        (self.bundle / 'SHA256SUMS').unlink()
        # Free space for the base install but not for the optional share.
        add_payload(self.bundle, [(n, b'x' * (2 * 1024 * 1024)) if n == 'libwaa-jciaapa.so' else (n, d) for n, d in PAYLOAD])
        fake = Path(self.root.parent) / 'fakebin'
        fake.mkdir()
        (fake / 'df').write_text('#!/bin/sh\necho "Filesystem 1024-blocks Used Available Capacity Mounted"\n'
                                 'echo "fake 99999999 1 $FAKE_FREE 1% /"\n')
        (fake / 'df').chmod(0o755)
        with patch.dict(os.environ, {'PATH': str(fake) + os.pathsep + os.environ['PATH'], 'FAKE_FREE': '99999999'}):
            need = int(re.search(r'required_kib=(\d+)', self.i.install().stdout).group(1))
            os.environ['FAKE_FREE'] = str(need - 1)
            r = self.i.install()
        self.assertIn('Wireless AA (optional) not prepared: no_space.', r.stdout)
        self.assertFalse((self.guard_dir / 'normal.waa.trial').exists())
        self.assertTrue((self.guard_dir / 'normal.trial').exists())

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
        # The optional wireless tools come with any bundle carrying waa/ (stop
        # and export also serve an earlier trial's private state).
        return {k: v for k, v in t.items() if '/waa' not in k and not k.endswith('guard/waa-prepare')
                and not re.search(r'/tools/(waa_arm|start_waa|stop_waa|waa_export)\.sh$', k)}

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
        # The reference installer predates four-part test builds. Compare the
        # payload variants at its version so installed.txt stays comparable.
        # test_rebaseline covers the current version and four-part installs.
        version = subprocess.check_output(
            ['git', 'show', '%s:./packaging/bundle-version' % REFERENCE], cwd=REPO)
        for fixture in (old, self.i):
            (fixture.bundle / 'bundle-version').write_bytes(version)
        r_old = old.install()
        r_new = self.i.install()
        free = lambda text: re.sub(r'storage_available_kib=\d+', 'storage_available_kib=N', text)  # host disk
        # New in this packaging (validation/EVIDENCE_ROWS_2026-11-25.md): the stock
        # resume lines at the INSTALL stop and the install record's end line.
        added = lambda text: re.sub(r'(?m)^(stock_resume\.[a-z_]+=.*|\S+ install_end .*)\n', '', text)
        # 2026-12-06: the reset rule's one-line summary changed with the rule.
        rule = lambda text: text.replace(
            'Automatic fallback: after 2 CMU resets since the last confirmed boot,',
            'Automatic fallback: after CMU resets in 2 boots in a row,')
        # 2026-12-06: the phone Bluetooth channel (menu 11) left; its lines with it.
        phone = lambda text: re.sub(r"(?m)^(Phone Bluetooth channel prepared, OFF .*|Experimental: 11 phone Bluetooth OFF\.|"
                                    r"To turn it on: menu 11, then 5\.|실험 기능 휴대폰 블루투스는 꺼짐입니다\.|켜려면 메뉴 11, 그다음 5\.)\n", '', text)
        # Its two 1 MiB logs left the space check with it (review-cand2-1614 finding 2).
        imu_logs = lambda text: re.sub(r'required_kib=(\d+) remaining_log_kib=(\d+)', lambda m: 'required_kib=%d remaining_log_kib=%d' % (
            int(m.group(1)) - 2048, int(m.group(2)) - 2048), text)
        self.assertEqual(free(added(r_new.stdout)), free(imu_logs(phone(rule(r_old.stdout)))))
        self.assertEqual(r_new.stderr, r_old.stderr)
        # Installed tools: every one is its bundle's file byte for byte, and
        # the ones this change did not touch are equal across both installs.
        tools = 'data_persist/mx5-aa-dr/tools/'
        changed = set()
        for t, bundle in ((tree(self.root), self.bundle), (tree(old.root), old.bundle)):
            for k, v in t.items():
                if k.startswith(tools) and v[0] == 'file':
                    self.assertEqual(v[2], (bundle / k[len(tools):]).read_bytes(), k)
        for k, v in tree(self.root).items():
            if k.startswith(tools) and v != tree(old.root).get(k):
                changed.add(k[len(tools):])
        # This unit's scripts plus unit 3a's export/stop wiring.
        self.assertEqual(changed, {'common.sh', 'edit_bds.awk', 'rebaseline.sh', 'uninstall.sh', 'trial_status.sh',
                                   'edit_autostart.awk', 'export_logs.sh', 'finish_capture.sh',
                                   'edit_service.awk',  # stream mode: the aap_service target
                                   # the 2026-11-24 car-log fixes: the guard state check, the
                                   # summary names and "so far", the guard timing lines
                                   'startup_diagnostics.sh', 'trial_status.awk'})
        scripts = lambda t: {k: (v[:2] if k[len(tools):] in changed else v) for k, v in t.items()
                             if k != 'data_persist/mx5-aa-dr/logs/install.log'}   # the new install record
        # 2026-12-06: the autostart block starts the collector in the background;
        # the reference's foreground line is that one line, nothing else. The
        # 90 s `confirm` lines left the block the same day.
        CONFIRM_BLOCK = (b'        if [ -f /data_persist/mx5-aa-dr/guard/persist ]; then\n'
                         b"            ( trap '' HUP; /bin/sleep 90; exec /data_persist/mx5-aa-dr/guard/mx5dr-guard confirm )"
                         b' </dev/null >/dev/null 2>&1 &\n        fi\n')
        old_tree = {k: (v[:2] + (v[2].replace(
            b'/bin/sh /data_persist/mx5-aa-dr/tools/start_collector.sh 28800 || :',
            b"( trap '' HUP; exec /bin/sh /data_persist/mx5-aa-dr/tools/start_collector.sh 28800 )"
            b' </dev/null >/dev/null 2>&1 &').replace(CONFIRM_BLOCK, b'').replace(BT_ARG, b''),) if v[0] == 'file' else v)
                    for k, v in tree(old.root).items()
                    # The phone channel's files (2026-12-06): the configuration copy and bt-off.
                    if not k.startswith('data_persist/mx5-aa-dr/bt') or k == 'data_persist/mx5-aa-dr/bt.sha256'}
        self.assertEqual(scripts(tree(self.root)), scripts(old_tree))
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
                (i.bundle / 'bundle-version').write_bytes(version)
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
        """The one-boot files of 1.6.0 (waa-arm, waa-consumed) do not survive
        an update: the car starts OFF (lead's decision 3, 2026-11-21). The
        owner's standing setting does survive it."""
        add_payload(self.bundle)
        self.i.install()
        for guard in (True, False):      # the guard's waa-cancel, or unlink + sync without one
            (self.guard_dir / 'waa-arm').write_text('pending\n')
            (self.guard_dir / 'waa-consumed').write_text('used\n')
            r = self.i.install(guard=guard)
            self.assertIn('An old one-start wireless AA request was removed' if guard else
                          'Wireless AA authorization revoked.', r.stdout)
            self.assertFalse((self.guard_dir / 'waa-arm').exists())
            self.assertFalse((self.guard_dir / 'waa-consumed').exists())
        (self.guard_dir / 'waa-on').write_text('mx5dr-waa-on-v1\nboot_id=30000001-1234-4234-8234-0123456789ab\n')
        self.i.install()
        self.assertTrue((self.guard_dir / 'waa-on').exists())

    def test_uninstall_revokes_and_keeps_what_a_live_boot_may_use(self):
        add_payload(self.bundle)
        self.i.install()
        (self.guard_dir / 'waa-arm').write_text('pending\n')
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(GUARD)}):
            r = self.i.fx.run_script('uninstall.sh')
        self.assertIn('waa_stop=not_running', r.stdout)   # the stop fence cancels first
        for p in ('guard/waa-arm', 'guard/normal.waa.trial', 'guard/waa-prepare'):
            self.assertFalse((self.base / p).exists(), p)
        # The XML and the binaries stay: bds may reread the XML, the shim stays
        # mapped until a new boot (menu 6 deletes them).
        for p in ('waa/waa-daemon', 'waa/libwaa-jciaapa.so', 'waa/BdsConfiguration.xml', 'waa/BdsConfiguration.xml.sha256'):
            self.assertTrue((self.base / p).exists(), p)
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
                self.assertEqual(r.stdout, S4_XML)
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

    def setUp(self):
        self.guard = GUARD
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

    def menu1(self, probation=False):
        """Menu 1 as on the car: install, the guard's enable and, with the
        wireless parts prepared, wireless turned on (owner 2026-11-22).
        `probation`: stop right after it (no earlier product starts)."""
        self.i.install(target=True)
        self.assertIn('\npersist=enabled\n', self.guard_call('status').stdout)
        if not probation:
            self.pass_probation()

    def pass_probation(self):
        """Two ordinary product starts after menu 1, outside the numbers the
        tests use (boot(n) = 0x30000000 + n); no state file is edited. (The
        probation they once ended, and its 90 s `confirm`, were removed on
        2026-12-06; the name stays.)"""
        boot_file = self.root / 'proc/sys/kernel/random/boot_id'
        before = boot_file.read_text() if boot_file.exists() else None
        for n in (0x0e, 0x0f):
            boot_file.write_text('2f0000%02x-1234-4234-8234-0123456789ab\n' % n)
            r = self.guard_call('select', '/jci/sm/sm.conf')
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        st = self.guard_call('status').stdout
        self.assertIn('\nprevious=confirmed\n', st)
        if before is not None:
            boot_file.write_text(before)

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

    def outcome(self, r):
        return r.returncode, r.stdout.splitlines()[-1] if r.stdout else ''

    def owner_off(self):
        """The owner's TURN OFF (it records guard/waa-owner-off)."""
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        self.assertTrue((self.base / 'guard/waa-owner-off').is_file())
        self.assertFalse((self.base / 'guard/waa-on').exists())

    def test_install_turns_on_and_it_stays_on_until_turned_off(self):
        """Owner 2026-11-22: INSTALL turns wireless on; every later start is
        wireless until TURN OFF (waa_arm.sh --cancel), which records the
        owner's choice; TURN ON removes that record again."""
        self.menu1()
        self.assertEqual(self.waa_line(), 'waa_prepared=yes waa_reason=ok waa_inputs=ok waa_arm=pending waa_state=ok waa_this_boot=none')
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-owner-off'))
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=already_pending'))
        self.assertFalse((self.root / 'data_persist/.mx5dr-install-lock').exists())
        cand = self.i.candidate()
        for n in (1, 2, 3):
            self.assertEqual(self.select(n), cand)
            self.assertEqual(self.waa_line(), 'waa_prepared=yes waa_reason=ok waa_inputs=ok waa_arm=pending waa_state=ok waa_this_boot=yes:ok')
        # TURN OFF: the next boot is canonical, and stays so.
        self.owner_off()
        self.assertEqual((self.base / 'guard/waa-owner-off').read_text(), 'mx5dr-waa-owner-off-v1\n')
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (1, 'waa_arm_result=off reason=nothing_pending'))
        canonical = (self.base / 'guard/normal.trial').read_text().replace(imu.ARG, '')
        for n in (4, 5):
            self.assertEqual(self.select(n), canonical)
        r = self.script('waa_arm.sh')                        # TURN ON
        self.assertEqual(self.outcome(r), (0, 'waa_arm_result=armed'), r.stderr)
        self.assertIn('Wireless AA is on from the next CMU boot until it is turned off', r.stdout)
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-owner-off'))
        self.assertEqual(self.select(6), cand)

    def test_turn_off_is_kept_over_an_update_and_turn_on_too(self):
        """TURN OFF once: an update keeps it off (no turn-on); TURN ON once:
        an update keeps it on; REMOVE forgets the choice, so the INSTALL after
        it turns wireless on; the touch screen's repair keeps the choice."""
        self.menu1()
        self.owner_off()
        # The owner's wireless choice survives both update and repair.
        # A v1.6.8 daemon may have left a tim request in CMU TUNE's directory.
        want = self.root / 'data_persist/cmu-tune/radio/want'
        want.parent.mkdir(parents=True, exist_ok=True)
        requests = (want, want.with_name('.want.new'), want.with_name('want.seed'))
        for request in requests:
            request.write_text('fw=tim gen=3 seq=0\n')
        r = self.i.install(target=True)                      # an update
        self.assertIn('Wireless AA (optional) prepared; it stays off (turned off on the touch screen; TURN ON turns it on).', r.stdout)
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-on'))
        self.assertTrue((self.base / 'guard/waa-owner-off').is_file())
        self.assertFalse(any(path.exists() for path in requests),
                         'standalone AA DR update kept the old firmware request')
        for request in requests:
            request.write_text('fw=tim gen=3 seq=0\n')
        # the repair of an interrupted update (menu 4, then menu 1, MX5DR_REPAIR=1) keeps it
        r = subprocess.run(['sh', str(self.bundle / 'uninstall.sh')], env=dict(self.env, MX5DR_REPAIR='1'),
                           capture_output=True, text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        with patch.dict(os.environ, {'MX5DR_REPAIR': '1'}):
            self.i.install(target=True)
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-on'))
        self.assertTrue((self.base / 'guard/waa-owner-off').is_file())
        self.assertFalse(any(path.exists() for path in requests), 'AA DR repair kept the old firmware request')
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))
        r = self.i.install(target=True)                      # an update with it on
        self.assertIn('Wireless AA (optional) prepared; it stays on', r.stdout)
        self.assertTrue((self.base / 'guard/waa-on').is_file())
        self.owner_off()
        r = self.script('uninstall.sh')                      # REMOVE
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-owner-off'))
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-on'))
        r = self.i.install(target=True)                      # INSTALL after REMOVE
        self.assertIn('Wireless AA (optional) prepared and turned on: the next start is wireless.', r.stdout)
        self.assertTrue((self.base / 'guard/waa-on').is_file())

    def test_an_update_of_a_car_that_never_chose_turns_it_on(self):
        """A v1.6.0-v1.6.2 car with wireless off never recorded a choice
        (those versions have no waa-owner-off): the update turns it on and the
        start after it is wireless."""
        self.menu1()
        self.assertEqual(self.guard_call('waa-off').stdout, 'waa_off=revoked\n')   # off, as on such a car
        r = self.i.install(target=True)
        self.assertIn('Wireless AA (optional) prepared and turned on: the next start is wireless.', r.stdout)
        self.assertEqual(self.select(1), self.i.candidate())

    def test_a_cut_between_the_two_steps_of_turn_off_reads_on_and_stays_on(self):
        """TURN OFF writes the choice before the setting goes: a cut after the
        first step leaves the setting with the record, which reads on and is
        kept on by an update (never an off that an update turns on); TURN OFF
        again finishes it. A guard that cannot answer leaves the same state."""
        self.menu1()
        (self.base / 'guard/waa-owner-off').write_text('mx5dr-waa-owner-off-v1\n')   # step 1 durable, then the cut
        r = self.i.install(target=True)
        self.assertIn('it stays on', r.stdout)
        self.assertTrue((self.base / 'guard/waa-on').is_file())
        self.assertEqual(self.select(1), self.i.candidate())
        self.owner_off()
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))
        busy = Path(self.root.parent) / 'busy-off-guard'
        busy.write_text('#!/bin/sh\n# waa_cancel= waa_on= (a current guard)\n[ "$1" = waa-off ] && exit 2\nexec "%s" "$@"\n' % self.guard)
        busy.chmod(0o755)
        r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh'), '--cancel'], env=dict(self.env, MX5DR_FIXTURE_GUARD=str(busy)),
                           capture_output=True, text=True)
        self.assertEqual(self.outcome(r), (3, 'waa_arm_result=uncertain'))
        self.assertTrue((self.base / 'guard/waa-on').is_file())
        self.assertTrue((self.base / 'guard/waa-owner-off').is_file())

    def test_install_that_the_guard_refuses_leaves_it_off_without_a_choice(self):
        """A daemon state the guard cannot use (here its lock is a directory)
        makes the guard refuse the installer's turn-on: INSTALL still
        succeeds, wireless stays off, no owner choice is recorded (the next
        INSTALL tries again). The daemon's latches of v1.6.13 and earlier
        (bt-fail) no longer refuse anything (owner 2026-12-05)."""
        state = self.root / 'data_persist/waa'
        state.mkdir(mode=0o700, exist_ok=True)
        state.chmod(0o700)
        (state / 'bt-fail').write_text('x\n')
        (state / 'lock').mkdir()
        r = self.i.install(target=True)
        self.assertIn('Wireless AA (optional) prepared but not turned on: state_unusable.', r.stdout)
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-on'))
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-owner-off'))

    def test_save_logs_stops_wireless_for_the_rest_of_its_boot_only(self):
        """SAVE LOGS runs stop_waa.sh (finish_capture/export_logs, menu lock held):
        it publishes daemon.stop and keeps the owner's setting; the next boot's
        selection retires the stop and is wireless again (owner 2026-11-21). The
        daemon is not running here (stop_waa reports not_running), as after an
        AP failure on the car (v1.6.0, boot 5a9addf3)."""
        self.menu1()                                          # INSTALL turns it on
        cand = self.i.candidate()
        self.assertEqual(self.select(1), cand)
        r = self.script('stop_waa.sh', '--menu-locked')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('waa_stop=', r.stdout)
        state = self.root / 'data_persist/waa'
        self.assertTrue((state / 'daemon.stop').exists())
        self.assertTrue((self.base / 'guard/waa-on').exists())
        self.assertEqual(self.select(2), cand)
        self.assertFalse(os.path.lexists(state / 'daemon.stop'))

    def old_generation_guard(self):
        """The guard of v1.6.0/v1.6.1 as the stick sees it: it answers
        `waa_cancel=` but has no `waa_on=`; `waa-arm` grants one start
        (guard/waa-arm), `waa-cancel` removes it. Every call is logged."""
        old = Path(self.root.parent) / 'one-start-guard'
        log = Path(self.root.parent) / 'one-start-guard.log'
        g = self.base / 'guard'
        old.write_text('#!/bin/sh\n# waa_cancel= (a one-start guard)\necho "$*" >> "%s"\n'
                       'case "$1" in\n'
                       '  waa-arm) printf "pending\\n" > "%s/waa-arm"; echo waa_arm=ok;;\n'
                       '  waa-cancel) if [ -e "%s/waa-arm" ]; then rm -f "%s/waa-arm"; echo waa_cancel=revoked; '
                       'else echo waa_cancel=absent; fi;;\n'
                       '  *) exit 2;;\nesac\n' % (log, g, g, g))
        old.chmod(0o755)
        return old, log

    def test_a_new_stick_on_a_one_start_guard_never_turns_on(self):
        """G3 (codex-a 2): this stick promises every start; a v1.6.1 guard
        would grant exactly one. TURN ON answers needs_install and writes
        nothing; TURN OFF still withdraws an old pending grant through that
        guard's own waa-cancel (never waa-off, unknown to it)."""
        self.menu1()
        self.owner_off()
        old, log = self.old_generation_guard()
        r = self.arm_with(old)
        self.assertEqual(self.outcome(r), (1, 'waa_arm_result=needs_install'), r.stderr)
        self.assertFalse((self.base / 'guard/waa-on').exists() or (self.base / 'guard/waa-arm').exists())
        self.assertFalse(log.exists())                       # the guard was not even asked
        (self.base / 'guard/waa-arm').write_text('pending\n')
        r = self.arm_with(old, '--cancel')
        self.assertEqual(self.outcome(r), (0, 'waa_arm_result=canceled'), r.stderr)
        self.assertFalse((self.base / 'guard/waa-arm').exists())
        self.assertEqual(log.read_text(), 'waa-cancel\n')

    def test_turn_off_uses_waa_off_and_save_logs_of_an_old_stick_keeps_the_setting(self):
        """G3: with this guard TURN OFF sends waa-off; the published SAVE
        LOGS of a v1.6.1 stick sends waa-cancel, which leaves the setting."""
        self.menu1()                                          # on
        r = self.guard_call('waa-cancel')                    # what the v1.6.1 stop_waa.sh sends
        self.assertEqual(r.stdout, 'waa_cancel=absent\n')
        self.assertTrue((self.base / 'guard/waa-on').exists())
        r = self.guard_call('waa-arm', 'new')                # the v1.6.1 TURN ON
        self.assertEqual((r.returncode, r.stdout), (2, 'waa_arm=old_stick\n'))
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        self.assertFalse((self.base / 'guard/waa-on').exists())

    def test_uncertain_outcomes_are_reported_as_such(self):
        self.menu1()
        self.owner_off()
        # The grant was written but its rollback could not be confirmed: the
        # wrapper withdraws it itself through the checked cancel (off), never
        # leaving one press to boot wireless after an unclear answer.
        env = dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-on,waa-on-cancel')
        r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh')], env=env, capture_output=True, text=True)
        self.assertEqual(self.outcome(r), (1, 'waa_arm_result=off reason=arm_unconfirmed'))
        self.assertFalse((self.base / 'guard/waa-on').exists())
        # A cancel whose directory barrier fails while the name is gone: uncertain.
        self.assertEqual(self.outcome(self.script('waa_arm.sh'))[1], 'waa_arm_result=armed')
        env = dict(self.env, MX5DR_GUARD_FAIL_FSYNC='waa-cancel')
        r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh'), '--cancel'], env=env, capture_output=True, text=True)
        self.assertEqual(self.outcome(r), (3, 'waa_arm_result=uncertain'))
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (1, 'waa_arm_result=off reason=nothing_pending'))

    def test_lost_arm_acknowledgement_is_withdrawn(self):
        """codex17 part 3: the guard publishes the grant and dies before its
        answer. One press must end off (withdrawn, next boot canonical); only a
        cancel that cannot be confirmed leaves uncertain, the name untouched."""
        self.menu1()
        self.owner_off()
        self.boot(1)
        # Only the arm call hangs after publishing and is ended by its own
        # (test-shortened) deadline; the wrapper waits for it to exit, so the
        # guard lock is free again. The checked cancel keeps the normal 10 s
        # deadline: a shortened one for every call (the old fixture) could
        # expire under load and turn this into uncertain.
        lost_guard = Path(self.root.parent) / 'lost-ack-guard'
        lost_guard.write_text('#!/bin/sh\n# waa_cancel= waa_on= (a current guard)\n'
                              '[ "$1" != waa-on ] || exec env MX5DR_GUARD_HANG=waa-armed MX5DR_GUARD_ALARM=2 "%s" "$@"\n'
                              'exec "%s" "$@"\n' % (self.guard, self.guard))
        lost_guard.chmod(0o755)
        lost = dict(self.env, MX5DR_FIXTURE_GUARD=str(lost_guard))
        r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh')], env=lost, capture_output=True, text=True)
        self.assertEqual(self.outcome(r), (1, 'waa_arm_result=off reason=arm_unconfirmed'), r.stderr)
        self.assertFalse((self.base / 'guard/waa-on').exists())
        self.assertNotIn(WAA_TOKEN, self.select(2))
        # Another guard call (a selection) still holds the lock for
        # two seconds when the cancel starts: the cancel waits for it (five
        # one-second retries) and still confirms absence.
        held = Path(self.root.parent) / 'held-lock-guard'
        held.write_text('#!/bin/sh\n# waa_cancel= waa_on= (a current guard)\n'
                        'if [ "$1" = waa-off ]; then\n'
                        '  ( exec 9>>"%s"; flock 9; : > "%s.held"; sleep 2 ) > /dev/null 2>&1 &\n'
                        '  while [ ! -e "%s.held" ]; do sleep 0.1; done; rm -f "%s.held"\nfi\n'
                        '[ "$1" != waa-on ] || exec env MX5DR_GUARD_HANG=waa-armed MX5DR_GUARD_ALARM=2 "%s" "$@"\n'
                        'exec "%s" "$@"\n' % ((self.base / 'guard/lock',) + (held,) * 3 + (self.guard,) * 2))
        held.chmod(0o755)
        r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh'), '--new'], env=dict(self.env, MX5DR_FIXTURE_GUARD=str(held)),
                           capture_output=True, text=True)
        self.assertEqual(self.outcome(r), (1, 'waa_arm_result=off reason=arm_unconfirmed'), r.stderr)
        self.assertFalse((self.base / 'guard/waa-on').exists())
        # The same lost answer, and the cancel is busy (a guard whose cancel
        # never gets the lock): uncertain, the pending name as it was.
        busy = Path(self.root.parent) / 'busy-cancel-guard'
        busy.write_text('#!/bin/sh\n# waa_cancel= waa_on= (a current guard)\n[ "$1" = waa-off ] && exit 2\n'
                        '[ "$1" != waa-on ] || exec env MX5DR_GUARD_HANG=waa-armed MX5DR_GUARD_ALARM=2 "%s" "$@"\n'
                        'exec "%s" "$@"\n' % (self.guard, self.guard))
        busy.chmod(0o755)
        env = dict(lost, MX5DR_FIXTURE_GUARD=str(busy))
        r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh'), '--new'], env=env, capture_output=True, text=True)
        self.assertEqual(self.outcome(r), (3, 'waa_arm_result=uncertain'))
        self.assertTrue((self.base / 'guard/waa-on').exists())

    def test_base_stick_menu_4_on_a_wireless_install(self):
        """codex17 H3/H4: menu 4 from a stick without the wireless helpers runs
        the installed stop helper inside uninstall.sh; a daemon that does not
        stop defers with everything byte-identical."""
        import fcntl
        self.menu1()
        base = Path(self.root.parent) / 'base-stick'
        shutil.copytree(self.bundle, base)
        shutil.rmtree(base / 'waa')
        for name in ('waa_arm.sh', 'start_waa.sh', 'stop_waa.sh', 'waa_export.sh', 'waa_space.sh'):
            (base / name).unlink(missing_ok=True)
        env = dict(self.env, MX5DR_FIXTURE_STOP_WAIT='1')
        held = open(self.root / 'data_persist/waa/lock', 'a')
        fcntl.flock(held, fcntl.LOCK_EX)
        try:
            before = tree(self.base), tree(self.root / 'jci'), tree(self.root / 'usr')
            r = subprocess.run(['sh', str(base / 'trial')], input='4\n', env=env, capture_output=True, text=True)
        finally:
            held.close()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('removal deferred, the installed product and its policy are kept', r.stderr)
        self.assertEqual((tree(self.base), tree(self.root / 'jci'), tree(self.root / 'usr')), before)
        r = subprocess.run(['sh', str(base / 'trial')], input='4\n', env=env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.count('waa_stop='), 1)          # one stop, inside uninstall.sh
        self.assertFalse((self.base / 'guard/persist').exists())
        self.assertEqual(self.i.fx.autostart.read_bytes(), self.i.fx.original_autostart)

    def test_integration_hooks(self):
        """H1-H4: the space helper counts, the wireless autostart block only for
        a guard-accepted candidate (else today's block), the wireless tools,
        and the stop fence before menu 4 changes anything."""
        import fcntl
        base_block = subprocess.run(['awk', '-v', 'action=add', '-f', str(REPO / 'packaging/edit_autostart.awk'),
                                     str(self.i.fx.autostart)], capture_output=True, text=True, check=True).stdout
        for name in ('start_waa.sh', 'stop_waa.sh', 'waa_export.sh', 'waa_space.sh'):
            shutil.copy2(REPO / 'packaging' / name, self.bundle / name)
        # The state directory is created 0700 in one step: a failure (or a
        # power cut) right after mkdir never leaves a wider directory.
        fake = Path(self.root.parent) / 'nochmod'
        fake.mkdir()
        (fake / 'chmod').write_text('#!/bin/sh\ncase "$*" in *data_persist/waa) exit 1;; esac\nexec /bin/chmod "$@"\n')
        (fake / 'chmod').chmod(0o755)
        with patch.dict(os.environ, {'PATH': str(fake) + os.pathsep + os.environ['PATH']}):
            r = self.i.install()
        self.assertIn('not prepared: state_failed', r.stdout)
        self.assertEqual((self.root / 'data_persist/waa').stat().st_mode & 0o777, 0o700)
        (self.root / 'data_persist/waa').rmdir()
        # H1: a failing space helper takes the optional no_space path.
        (self.bundle / 'waa_space.sh').write_text('#!/bin/sh\nexit 1\n')
        r = self.i.install()
        self.assertIn('Wireless AA (optional) not prepared: no_space.', r.stdout)
        self.assertEqual(self.i.fx.autostart.read_text(), base_block)
        shutil.copy2(REPO / 'packaging/waa_space.sh', self.bundle / 'waa_space.sh')
        # H2/H3: prepared and guard-accepted.
        r = self.i.install()
        self.assertIn('prepared; fixture: not turned on (no target guard)', r.stdout)
        auto = self.i.fx.autostart.read_text()
        self.assertEqual(auto.count('start_waa.sh'), 1)
        normal = auto.split('BEGIN SMCFG_NORMALMODE')[1].split('END SMCFG_NORMALMODE')[0]
        self.assertIn('( trap \'\' HUP; exec /bin/sh /data_persist/mx5-aa-dr/tools/start_waa.sh --worker "$MX5DR_TRIAL" ) '
                      '</dev/null >/dev/null 2>&1 &', normal)
        for name in ('waa_arm.sh', 'start_waa.sh', 'stop_waa.sh', 'waa_export.sh'):
            installed = self.base / 'tools' / name
            self.assertEqual((installed.read_bytes(), installed.stat().st_mode & 0o777),
                             ((self.bundle / name).read_bytes(), 0o644), name)
        # A matching base stick authenticates the installed copy with its bundled recovery manifest.
        installed = self.base / 'tools/waa_export.sh'
        self.assertIn(sha(installed.read_bytes()) + '  waa_export.sh',
                      (self.bundle / 'waa-recovery.sha256').read_text().splitlines())
        self.assertFalse((self.base / 'tools/waa_save_snapshots.sh').exists())
        # Fallbacks keep today's block: unverified (no guard), guard refusal.
        self.i.install(guard=False)
        self.assertEqual(self.i.fx.autostart.read_text(), base_block)
        self.i.install()
        # H4: a daemon that does not stop defers menu 4 with nothing changed.
        state = self.root / 'data_persist/waa'
        held = open(state / 'lock', 'a')
        fcntl.flock(held, fcntl.LOCK_EX)
        try:
            with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(GUARD), 'MX5DR_FIXTURE_STOP_WAIT': '1'}):
                r = self.i.fx.run_script('uninstall.sh', ok=False)
        finally:
            held.close()
        self.assertIn('Wireless stop incomplete: removal deferred', r.stderr)
        self.assertIn('waa_stop=timeout', r.stdout)
        self.assertEqual(self.i.fx.autostart.read_text(), auto)
        self.assertTrue((self.i.guard_dir / 'normal.waa.trial').exists())
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(GUARD)}):
            r = self.i.fx.run_script('uninstall.sh')
        self.assertIn('waa_stop=', r.stdout)
        self.assertEqual(self.i.fx.autostart.read_bytes(), self.i.fx.original_autostart)

    def test_one_result_line_on_every_path(self):
        """Prechecks print the result too; --cancel works on an incomplete
        install; a pending request is reported before a product refusal."""
        def lines(r):
            return [l for l in r.stdout.splitlines() if l.startswith('waa_arm_result=')]
        r = self.script('waa_arm.sh')                      # not installed
        self.assertEqual((r.returncode, lines(r)), (3, ['waa_arm_result=uncertain']))
        r = self.script('waa_arm.sh', '--bogus')
        self.assertEqual((r.returncode, lines(r)), (3, ['waa_arm_result=uncertain']))
        self.menu1()
        self.owner_off()
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))
        (self.root / BASE_LOGS / 'disable-next-start').write_text('x')
        r = self.script('waa_arm.sh')
        self.assertEqual((r.returncode, lines(r)), (0, ['waa_arm_result=already_pending']))
        (self.root / BASE_LOGS / 'disable-next-start').unlink()
        (self.base / 'pending').write_text('install interrupted\n')
        r = self.script('waa_arm.sh')
        self.assertEqual((r.returncode, lines(r)), (3, ['waa_arm_result=uncertain']))
        r = self.script('waa_arm.sh', '--cancel')          # the recovery path still works
        self.assertEqual((r.returncode, lines(r)), (0, ['waa_arm_result=canceled']))
        self.assertFalse((self.base / 'guard/waa-on').exists())

    def test_menus_never_bypass_a_busy_current_guard(self):
        """M2: a current guard that holds its lock (a selection deciding) makes
        menu 4's turn-off unresolved: it stops, the setting and everything else
        stay; menu 1 keeps the setting and needs no guard lock for it; a legacy
        guard (no waa-cancel) falls back."""
        import fcntl
        self.menu1()
        self.boot(1)
        self.assertEqual(self.script('waa_arm.sh').returncode, 0)
        lock = open(self.base / 'guard/lock', 'w')
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(self.guard)}):
                # Menu 1 keeps the setting: it never needs the guard's lock for it.
                self.i.fx.run_script('install.sh', '--mode=BETA')
                # Menu 4 turns it off through the guard: unresolved, it stops.
                r = self.i.fx.run_script('uninstall.sh', ok=False)
                self.assertIn('Cannot revoke the pending wireless AA authorization', r.stderr)
        finally:
            lock.close()
        self.assertTrue((self.base / 'guard/waa-on').exists())
        # A legacy guard implies an install without the private sibling (no stop fence).
        shutil.rmtree(self.root / 'data_persist/waa')
        legacy = Path(self.root.parent) / 'legacy-guard'
        legacy.write_text('#!/bin/sh\nexit 2\n')
        legacy.chmod(0o755)
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(legacy)}):
            r = self.i.fx.run_script('uninstall.sh')
        self.assertIn('Wireless AA authorization revoked.', r.stdout)
        self.assertFalse((self.base / 'guard/waa-on').exists())

    def test_menu1_keeps_the_setting_and_updates_in_a_wireless_boot(self):
        """Owner decision 2026-11-21: an update (menu 1) never turns wireless off.
        With wireless on every boot is wireless, so menu 1 in a wireless boot
        stops it for the rest of that boot first (stop_waa.sh, as SAVE LOGS and
        menu 4) and then installs; the update's own start is
        wireless again without a new TURN ON (owner 2026-11-22)."""
        self.menu1()                                          # INSTALL turns it on
        self.boot(1)
        (self.bundle / 'bundle-default-mode').write_text('BROKEN\n')
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(self.guard)}):
            r = self.i.fx.run_script('install.sh', ok=False)
        self.assertIn('Invalid bundle default mode', r.stderr)
        self.assertTrue((self.base / 'guard/waa-on').exists())
        (self.bundle / 'bundle-default-mode').unlink()
        self.assertEqual(self.select(2), self.i.candidate())    # boot 2: wireless
        r = self.i.install()                                    # menu 1 in it: allowed
        self.assertIn('waa_stop=', r.stdout)
        self.assertTrue((self.root / 'data_persist/waa/daemon.stop').exists())
        self.assertTrue((self.base / 'guard/waa-on').exists())
        self.assertEqual(self.guard_call('enable').returncode, 0)
        self.assertEqual(self.select(3), self.i.candidate())    # the update's first start: wireless (owner 2026-11-22)
        self.assertEqual(self.select(4), self.i.candidate())
        self.assertFalse(os.path.lexists(self.root / 'data_persist/waa/daemon.stop'))

    def install_release(self, tag, installed_guard):
        """Menu 1 of an earlier release: its packaging scripts on the stick and
        its real guard (a host build from the tag) installed; the next start
        is wireless. The stick then carries this tree's scripts again."""
        def show(path):
            return subprocess.check_output(['git', 'show', '%s:./%s' % (tag, path)], cwd=REPO)
        build = self.root.parent / ('release-' + tag)
        for path in ('src/guard/guard.cpp', 'src/runtime/sha256.h', 'src/runtime/sha256.cpp'):
            (build / path).parent.mkdir(parents=True, exist_ok=True)
            (build / path).write_bytes(show(path))
        old = build / 'guard'
        subprocess.run(shlex.split(os.environ.get('GUARD_CXX', 'g++')) +
                       ['-std=c++11', '-DMX5DR_GUARD_TESTING', str(build / 'src/guard/guard.cpp'),
                        str(build / 'src/runtime/sha256.cpp'), '-o', str(old)], check=True)
        # Only the scripts that changed since: the fixture edits some others.
        names = subprocess.check_output(['git', 'diff', '--name-only', '--relative', '--diff-filter=M', tag, '--', 'packaging/'],
                                        cwd=REPO, text=True).splitlines()
        current = {}
        for name in names:
            stick = self.bundle / Path(name).name
            if stick.is_file() and stick.suffix != '.md':
                current[stick] = stick.read_bytes()
                stick.write_bytes(show(name))
        with patch.dict(globals(), GUARD=old):
            self.i.install(target=True)
        for stick, data in current.items():
            stick.write_bytes(data)
        shutil.copy2(old, installed_guard)
        self.boot(1)
        selected = subprocess.run([installed_guard, 'select', '/jci/sm/sm.conf'],
                                  env=dict(self.env, MX5DR_GUARD_ROOT=str(self.root)), capture_output=True, text=True)
        self.assertEqual(selected.returncode, 0, selected.stderr)
        self.assertEqual(Path(selected.stdout.strip()).read_text(), self.i.candidate())
        self.assertTrue((self.base / 'bt-off').is_file())   # that release's guard needs it for wireless

    def check_cut_during_update(self, cut, release=None):
        # Kill install.sh without its exit trap. Exercise the installed guard
        # entry with the real host guard that normally stands in for the
        # fixture's synthetic ARM binary at install time.
        installed_guard = self.base / 'guard/mx5dr-guard'
        if release:
            self.install_release(release, installed_guard)
        else:
            self.menu1()
            shutil.copy2(self.guard, installed_guard)
        candidate = self.i.candidate()
        lib = self.bundle / 'libmx5dr.so'
        lib.write_bytes(lib.read_bytes() + b'updated payload')
        self.i.fx.set_payload_hash()
        tools = self.root.parent / 'cut-tools'
        tools.mkdir()
        cp = tools / 'cp'
        cp.write_text('#!/bin/sh\n[ "$1" != "$BUNDLE_GUARD" ] || set -- "$HOST_GUARD" "$2"\n'
                      'exec /bin/cp "$@"\n')
        mv = tools / 'mv'
        mv.write_text('#!/bin/sh\nfor dest do :; done\n'
                      '[ "$dest" != "$CUT_AT" ] || { kill -KILL "$PPID"; exit 1; }\nexec /bin/mv "$@"\n')
        cp.chmod(0o755)
        mv.chmod(0o755)
        # Stock BusyBox has fsync FILE...; GNU sync with paths uses fsync.
        (tools / 'fsync').symlink_to(shutil.which('sync'))
        with patch.dict(os.environ, PATH=str(tools) + ':' + os.environ['PATH'],
                        HOST_GUARD=str(self.guard), BUNDLE_GUARD=str(self.bundle / 'mx5dr-guard'),
                        CUT_AT=str(self.base / cut)):
            update = self.i.install(target=True, ok=False)
        self.assertEqual(update.returncode, -9, update.stderr)
        for n in (4, 5):
            with self.subTest(boot=n):
                self.boot(n)
                selected = subprocess.run([installed_guard, 'select', '/jci/sm/sm.conf'],
                                          env=dict(self.env, MX5DR_GUARD_ROOT=str(self.root),
                                                   PATH=str(tools) + ':' + os.environ['PATH']),
                                          capture_output=True, text=True)
                self.assertEqual(selected.returncode, 0, selected.stderr)
                self.assertEqual(Path(selected.stdout.strip()).read_text(), candidate)
                self.assertFalse((self.base / 'pending').exists())

    def test_cut_after_disarm_keeps_wireless(self):
        self.check_cut_during_update('libmx5dr.so')

    def test_cut_after_changing_a_bound_library_keeps_wireless(self):
        self.check_cut_during_update('mx5dr-collector')

    def test_cut_during_pending_transaction_keeps_wireless(self):
        self.check_cut_during_update('installed.txt')

    def test_cut_during_an_update_from_v1613_keeps_wireless(self):
        """review-cand2-1614 finding 1: the update removes bt-off; the v1.6.13
        guard its recovery puts back refuses wireless without it (imu_on)."""
        self.check_cut_during_update('installed.txt', release='v1.6.13')

    def test_kept_stock_logs_count_toward_their_allowance(self):
        """review-cand2-1614 finding 2: 8 MiB of kept stock logs and 228,300 KiB
        free. v1.6.13 turned wireless on there and its update must too: the
        kept segments already hold that part of the 32 MiB allowance, and the
        removed phone channel writes no logs."""
        def extra():
            r = subprocess.run(['sh', str(REPO / 'packaging/waa_space.sh')], env=self.env,
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            return int(r.stdout)
        empty = extra()
        state = self.root / 'data_persist/waa'
        state.mkdir(mode=0o700)
        keep = state / 'oem'
        keep.mkdir(mode=0o700)
        for i in range(128):
            name = '%06d.2f000001-1234-4234-8234-0123456789ab.log_%04d.tar.gz' % (i + 1, i)
            (keep / name).write_bytes(bytes(65536))
        (keep / '.000129.2f000001-1234-4234-8234-0123456789ab.log_0128.tar.gz.part').write_bytes(bytes(65536))
        self.assertEqual(empty - extra(), 8 * 1024 * 1024)
        fake = self.root.parent / 'df-228300'
        fake.mkdir()
        (fake / 'df').write_text('#!/bin/sh\necho "Filesystem 1024-blocks Used Available Capacity Mounted"\n'
                                 'echo "fake 99999999 1 228300 1% /"\n')
        (fake / 'df').chmod(0o755)
        with patch.dict(os.environ, PATH=str(fake) + os.pathsep + os.environ['PATH']):
            self.install_release('v1.6.13', self.base / 'guard/mx5dr-guard')
            r = self.i.install(target=True)
        self.assertEqual(self.i.prepare_record().splitlines()[-1], 'reason=ok', r.stdout)
        self.assertEqual(self.select(2), self.i.candidate())

    def test_unknown_guard_capability_is_unresolved(self):
        """codex16 item 2: a guard whose bytes cannot be read is not 'legacy':
        menu 1 stops (no raw unlink) and the wrapper reports uncertain."""
        self.menu1()
        self.boot(1)
        self.assertEqual(self.script('waa_arm.sh').returncode, 0)
        unreadable = Path(self.root.parent) / 'exec-only-guard'
        shutil.copy2(self.guard, unreadable)
        unreadable.chmod(0o111)
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(unreadable)}):
            r = self.i.fx.run_script('install.sh', '--mode=BETA', ok=False)
        self.assertIn('Cannot revoke the pending wireless AA authorization', r.stderr)
        self.assertTrue((self.base / 'guard/waa-on').exists())
        env = dict(self.env, MX5DR_FIXTURE_GUARD=str(unreadable))
        r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh'), '--cancel'], env=env, capture_output=True, text=True)
        self.assertEqual(self.outcome(r), (3, 'waa_arm_result=uncertain'))
        missing = dict(self.env, MX5DR_FIXTURE_GUARD=str(self.root.parent / 'no-such-guard'))
        r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh'), '--cancel'], env=missing, capture_output=True, text=True)
        self.assertEqual(self.outcome(r), (3, 'waa_arm_result=uncertain'))   # pending name visible
        self.assertTrue((self.base / 'guard/waa-on').exists())

    def test_result_line_even_when_common_sh_cannot_load(self):
        for env in (dict(self.env, MX5DR_FIXTURE_ROOT=str(self.root.parent)),    # not a marked fixture
                    dict(self.env, MX5DR_FIXTURE_ROOT='relative')):
            r = subprocess.run(['sh', str(self.bundle / 'waa_arm.sh')], env=env, capture_output=True, text=True)
            self.assertEqual((r.returncode, [l for l in r.stdout.splitlines() if l.startswith('waa_arm_result=')]),
                             (3, ['waa_arm_result=uncertain']), r.stderr)

    def arm_with(self, guard=None, *args, **kw):
        env = dict(self.env, MX5DR_FIXTURE_GUARD=str(guard)) if guard is not None else self.env
        return subprocess.run(['sh', str(self.bundle / 'waa_arm.sh')] + list(args), env=env, text=True,
                              stdin=subprocess.DEVNULL, **({'capture_output': True} if not kw else kw))

    def test_cancel_without_a_guard_is_never_off(self):
        """codex18: off needs the guard's checked cancel, also with no guard."""
        self.menu1()
        r = self.arm_with('', '--cancel')
        self.assertEqual(self.outcome(r), (3, 'waa_arm_result=uncertain'), r.stderr)

    def test_garbled_arm_reply_is_withdrawn(self):
        """codex18: a reply with an extra equals-field is not 'ok': withdrawn."""
        self.menu1()
        self.owner_off()
        garbled = Path(self.root.parent) / 'garbled-guard'
        garbled.write_text('#!/bin/sh\n# waa_cancel= waa_on= (a current guard)\nif [ "$1" = waa-on ]; then\n'
                           '"%s" "$@" >/dev/null && echo waa_on=ok=damaged; else exec "%s" "$@"; fi\n' % (self.guard, self.guard))
        garbled.chmod(0o755)
        r = self.arm_with(garbled)
        self.assertEqual(self.outcome(r), (1, 'waa_arm_result=off reason=arm_unconfirmed'), r.stderr)
        self.assertFalse((self.base / 'guard/waa-on').exists())

    def test_output_failure_withdraws_only_a_new_grant(self):
        """codex18: the wrapper sees its own result write fail. A grant made by
        this press is withdrawn before the locks go; an already pending one
        (confirmed by an earlier press) never is."""
        self.menu1()
        self.owner_off()
        with open('/dev/full', 'w') as full:
            r = self.arm_with(None, stdout=full, stderr=subprocess.PIPE)
        self.assertEqual(r.returncode, 3, r.stderr)
        self.assertFalse((self.base / 'guard/waa-on').exists())
        self.assertNotIn('cancellation unconfirmed', r.stderr)
        self.assertFalse((self.root / 'data_persist/.mx5dr-install-lock').exists())
        self.assertEqual(self.outcome(self.arm_with()), (0, 'waa_arm_result=armed'))
        grant = (self.base / 'guard/waa-on').read_bytes()
        with open('/dev/full', 'w') as full:
            r = self.arm_with(None, stdout=full, stderr=subprocess.PIPE)
        self.assertEqual(r.returncode, 3, r.stderr)
        self.assertEqual((self.base / 'guard/waa-on').read_bytes(), grant)

    def test_guard_without_execute_permission_can_be_repaired_by_menu_1(self):
        """A regular guard file without the execute bit cannot select or hold
        the guard lock: menu 1 withdraws beside it and replaces it; menu 4 on
        a prepared install without a grant completes."""
        self.menu1()
        self.boot(1)
        self.assertEqual(self.arm_with().returncode, 0)
        # Readability first: a guard file whose bytes cannot be read (mode 000
        # for this non-root fixture owner) stays unknown, the grant is kept.
        unreadable = Path(self.root.parent) / 'mode-000-guard'
        shutil.copy2(self.guard, unreadable)
        unreadable.chmod(0)
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(unreadable)}):
            r = self.i.fx.run_script('install.sh', '--mode=BETA', ok=False)
        self.assertIn('Cannot revoke the pending wireless AA authorization', r.stderr)
        self.assertTrue((self.base / 'guard/waa-on').exists())
        inert = Path(self.root.parent) / 'inert-guard'
        shutil.copy2(self.guard, inert)
        inert.chmod(0o644)
        self.assertEqual(self.outcome(self.arm_with(inert, '--cancel')), (3, 'waa_arm_result=uncertain'))
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(inert)}):
            self.i.fx.run_script('install.sh', '--mode=BETA')
            self.assertFalse((self.base / 'guard/waa-on').exists())
            self.i.fx.run_script('uninstall.sh')
        self.assertFalse((self.base / 'guard/persist').exists())
        self.assertEqual(self.i.fx.autostart.read_bytes(), self.i.fx.original_autostart)

    def base_stick(self):
        base = Path(self.root.parent) / 'base-stick'
        shutil.copytree(self.bundle, base)
        shutil.rmtree(base / 'waa')
        for name in ('waa_arm.sh', 'start_waa.sh', 'stop_waa.sh', 'waa_export.sh', 'waa_space.sh'):
            (base / name).unlink(missing_ok=True)
        self.assertTrue((base / 'waa-recovery.sha256').is_file())
        return base

    def test_installed_stop_helper_must_match_the_stick_pin(self):
        """codex18: a base stick runs only the installed stop helper whose bytes
        its pin names, owned and not writable by others; anything else defers
        menu 4 with nothing changed and names the stick that is needed."""
        self.menu1()
        base = self.base_stick()
        tools = self.base / 'tools'
        helper = tools / 'stop_waa.sh'
        good = helper.read_bytes()
        held = Path(self.root.parent) / 'held-stop_waa.sh'
        run = lambda: subprocess.run(['sh', str(base / 'uninstall.sh')], env=self.env, capture_output=True,
                                     text=True, stdin=subprocess.DEVNULL)

        def writable():
            helper.chmod(0o664)

        def tools_writable():
            tools.chmod(0o777)

        def symlink():
            helper.rename(held)
            helper.symlink_to(held)

        def other_bytes():
            helper.write_bytes(good + b'\n# another release\n')

        def missing():
            helper.unlink()

        for fault in (writable, tools_writable, symlink, other_bytes, missing):
            fault()
            before = tree(self.base), tree(self.root / 'jci'), tree(self.root / 'usr')
            r = run()
            self.assertNotEqual(r.returncode, 0, fault.__name__)
            self.assertIn('Use the matching wireless trial USB stick', r.stderr, fault.__name__)
            self.assertEqual((tree(self.base), tree(self.root / 'jci'), tree(self.root / 'usr')), before, fault.__name__)
            tools.chmod(0o755)
            if helper.is_symlink() or helper.exists():
                helper.unlink()
            held.unlink(missing_ok=True)
            helper.write_bytes(good)
            helper.chmod(0o644)
        r = run()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.count('waa_stop='), 1)
        self.assertFalse((self.base / 'guard/persist').exists())

    def wireless_boot(self):
        self.menu1()
        self.boot(1)
        self.assertEqual(self.script('waa_arm.sh').returncode, 0)
        self.assertEqual(self.select(2), self.i.candidate())     # boot 2 runs the candidate

    def test_base_stick_update_clears_the_v168_radio_request(self):
        self.wireless_boot()
        shutil.rmtree(self.bundle / 'waa')
        for name in ('stop_waa.sh', 'waa_arm.sh'):
            (self.bundle / name).unlink()
        result = subprocess.run(['sh', str(REPO.parent / 'tests/radio_pick_test.sh'), str(test_packaging.STOCK),
                                 '--base-update', str(self.bundle)],
                                env=dict(self.env, TEST_SHELL='', MX5DR_FIXTURE_TARGET_GUARD=str(self.guard)),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertNotIn(WAA_XML, self.select(3))
        print(result.stdout, end='', flush=True)

    def test_base_stick_update_in_a_wireless_boot_keeps_its_runtime_files(self):
        """S1 (codex-a 3): INSTALL from a stick without the wireless payload in
        a wireless start. The running SM still names this start's private XML
        and shim, and the stop of a later REMOVE in the same start needs the AP
        helpers: only the candidate goes (no wireless at the next start), the
        rest stays until the restart, and REMOVE then works in this start."""
        self.wireless_boot()
        trial = Path((self.base / 'guard/waa-last').read_text().split('trial=')[1].strip())
        (self.bundle / 'waa').rename(self.bundle / 'offline')
        (self.bundle / 'stop_waa.sh').unlink()      # a base stick: the helper comes from flash
        (self.bundle / 'waa_arm.sh').unlink()
        r = self.i.install()
        self.assertIn('waa_stop=', r.stdout)
        for rel in ('waa/BdsConfiguration.xml', 'waa/libwaa-jciaapa.so', 'waa/waa-daemon', 'waa/ap/ap.sh',
                    'waa/ap/lib.sh', 'waa/payload.sha256', 'guard/waa-on'):
            self.assertTrue((self.base / rel).exists(), rel)
        self.assertFalse((self.base / 'guard/normal.waa.trial').exists())
        self.assertIn(WAA_XML, trial.read_text())
        # After a stop the AP run directory keeps its two lock files.
        run = self.root / 'var/run/waa-ap'
        run.mkdir(parents=True, exist_ok=True)
        for name in ('control.lock', 'session.lock'):
            (run / name).touch()
        # The car's BusyBox 1.19 spells `timeout -t SECS -s SIG` (the host's not).
        stub = Path(self.root.parent) / 'car-busybox'
        stub.mkdir(exist_ok=True)
        (stub / 'busybox').write_text('#!/bin/sh\n[ "$1 $2" = "timeout -t" ] || exec /bin/busybox "$@"\n'
                                      'secs=$3; shift 3; sig=TERM\n'
                                      '[ "$1" != -s ] || { sig=$2; shift 2; }\nexec timeout -s "$sig" "$secs" "$@"\n')
        (stub / 'busybox').chmod(0o755)
        env = dict(self.env, PATH='%s:%s' % (stub, self.env.get('PATH', os.environ['PATH'])))
        r = subprocess.run(['sh', str(self.bundle / 'uninstall.sh')], env=env, capture_output=True, text=True,
                           stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn('waa_stop=timeout', r.stdout)

    def test_a_refused_update_does_not_stop_wireless(self):
        """S4 (fable-a F): a damaged stick is refused by the read-only checks
        before anything is written: wireless keeps running in this start."""
        self.wireless_boot()
        (self.bundle / 'SHA256SUMS').write_text('%s  waa/waa-daemon\n' % ('0' * 64))
        r = self.i.install(ok=False)
        self.assertIn('Bundle checksum mismatch', r.stderr)
        self.assertNotIn('waa_stop=', r.stdout)
        self.assertFalse(os.path.lexists(self.root / 'data_persist/waa/daemon.stop'))
        (self.bundle / 'SHA256SUMS').unlink()
        r = self.i.install()
        self.assertIn('waa_stop=', r.stdout)                 # the accepted update stops it

    def interrupted_update(self):
        """An update cut off after it withdrew the product policy (guard/persist
        gone, pending written) with wireless on, the collector running when
        INSTALL was pressed: its PID file stays (round 9 B). The next start is
        stock: the guard declines and starts no collector."""
        self.menu1()
        self.boot(1)
        self.assertEqual(self.script('waa_arm.sh').returncode, 0)
        self.assertEqual(self.select(2), self.i.candidate())
        (self.base / 'guard/persist').unlink()
        (self.base / 'pending').write_text('persistent install: baseline configs and autostart\n')
        (self.base / 'logs/collector.lock').touch()
        (self.base / 'logs/collector.pid').write_text('4281\n')
        self.boot(3)
        self.assertNotEqual(self.guard_call('select', '/jci/sm/sm.conf').returncode, 0)

    def finish(self):
        env = dict(self.env, MX5DR_FIXTURE_FINISH_WAIT='0', MX5DR_FIXTURE_STOP_WAIT='0')
        return subprocess.run(['sh', str(self.bundle / 'finish_capture.sh')], env=env, capture_output=True, text=True)

    def test_an_interrupted_update_can_be_saved_and_repaired_keeping_the_setting(self):
        """S2 (codex-b 3) and round 9 B, H: in that stock start a free collector
        lock decides, a leftover PID file does not veto: SAVE LOGS (finish +
        export) completes, no partial archive, nothing signalled; the touch
        screen's repair (menu 4, then menu 1, both with MX5DR_REPAIR=1) keeps
        the setting; an explicit REMOVE still turns it off."""
        self.interrupted_update()
        f = self.finish()
        self.assertEqual(f.returncode, 0, f.stderr)
        self.assertIn('started no AA DR collector', f.stdout)
        self.assertEqual((self.base / 'logs/collector.pid').read_text(), '4281\n')   # never signalled or removed
        usb = self.root / 'usb'
        usb.mkdir()
        e = subprocess.run(['sh', str(self.bundle / 'export_logs.sh'), str(usb)],
                           env=dict(self.env, MX5DR_FIXTURE_STOP_WAIT='0', MX5DR_FINISH_RC='0'),
                           capture_output=True, text=True)
        self.assertEqual(e.returncode, 0, e.stdout + e.stderr)
        self.assertEqual((len(list(usb.glob('*.tar.partial'))), len(list(usb.glob('*.tar')))), (0, 1))
        r = subprocess.run(['sh', str(self.bundle / 'uninstall.sh')], env=dict(self.env, MX5DR_REPAIR='1'),
                           capture_output=True, text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue((self.base / 'guard/waa-on').exists())
        with patch.dict(os.environ, {'MX5DR_REPAIR': '1'}):
            self.menu1()                                  # the repair's menu 1
        self.assertTrue((self.base / 'guard/waa-on').exists())
        r = self.script('uninstall.sh')                       # REMOVE
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertFalse((self.base / 'guard/waa-on').exists())

    def test_a_live_or_unclear_collector_keeps_the_freeze_wait(self):
        """Round 9 B (codex-b probe_mutation: the S2 case alone passed with the
        lock check deleted): the same stock start with the collector's lock
        held (a live writer), or a PID marker that is not a regular file, gets
        the normal wait: no early answer."""
        import fcntl
        self.interrupted_update()
        with open(self.base / 'logs/collector.lock', 'a+') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            f = self.finish()
            fcntl.flock(lock, fcntl.LOCK_UN)
        self.assertNotEqual(f.returncode, 0)
        self.assertIn('Freeze not confirmed', f.stderr)
        pid = self.base / 'logs/collector.pid'
        pid.unlink()
        pid.symlink_to(self.base / 'logs/collector.lock')
        f = self.finish()
        self.assertNotEqual(f.returncode, 0)
        self.assertNotIn('started no AA DR collector', f.stdout)
        pid.unlink()
        self.assertEqual(self.finish().returncode, 0)       # free lock, no marker: complete

    def test_a_selected_start_still_needs_the_collector_freeze(self):
        """S2 limit: in a start the guard selected, finish_capture still waits
        for the collector's acknowledgement (here: none, so it fails)."""
        self.menu1()
        self.select(1)
        f = self.finish()
        self.assertNotEqual(f.returncode, 0)
        self.assertIn('Freeze not confirmed', f.stderr)

    def test_a_fresh_install_forgets_an_earlier_installations_choice_and_turns_on(self):
        """Round 9 H, owner 2026-11-22: a v1.6.x stick's REMOVE leaves
        guard/waa-on (its waa-cancel keeps it), and a REMOVE cut short leaves
        the owner's record (modelled by their residue: installed.txt gone). A
        fresh INSTALL removes both and turns wireless on, as any first
        INSTALL does."""
        self.menu1()
        self.boot(1)
        self.owner_off()
        (self.base / 'guard/waa-on').write_text('mx5dr-waa-on-v1\nboot_id=30000009-1234-4234-8234-0123456789ab\n')
        (self.base / 'guard/waa-on').chmod(0o600)
        (self.base / 'installed.txt').unlink()           # what that REMOVE leaves
        r = self.i.install(target=True)
        self.assertIn('The wireless AA setting of an earlier installation was removed.', r.stdout)
        self.assertIn('Wireless AA (optional) prepared and turned on: the next start is wireless.', r.stdout)
        self.assertFalse(os.path.lexists(self.base / 'guard/waa-owner-off'))
        self.assertIn('boot_id=30000001-', (self.base / 'guard/waa-on').read_text())   # written in this boot

    def test_an_install_over_a_one_start_guard_turns_it_on(self):
        """Round 9 H: a v1.6.x guard never reads guard/waa-on; an INSTALL over
        it (an update from that version) removes one left there through that
        guard's own waa-cancel; with the new guard in place INSTALL turns it
        on (a v1.6.0 or v1.6.1 car never recorded a choice). In this fixture
        one variable stands for both guards, so the turn-on is the second
        menu 1; on the car the new guard checks and turns on in the same run."""
        self.menu1()
        self.boot(1)
        old, log = self.old_generation_guard()
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(old)}):
            r = self.i.fx.run_script('install.sh', '--mode=BETA')
        self.assertIn('The wireless AA setting of an earlier installation was removed.', r.stdout)
        self.assertFalse((self.base / 'guard/waa-on').exists())
        self.assertIn('waa-cancel', log.read_text())
        r = self.i.install(target=True)
        self.assertIn('Wireless AA (optional) prepared and turned on: the next start is wireless.', r.stdout)

    def test_unknown_boot_identity_refuses_replacement(self):
        """codex16 item 3: a positive receipt with an unreadable kernel boot id
        refuses menu 1 (OFF as well as BETA); a verified other boot proceeds."""
        self.wireless_boot()
        (self.root / 'proc/sys/kernel/random/boot_id').write_text('garbage\n')
        for mode in ('OFF', 'BETA'):
            with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(self.guard)}):
                r = self.i.fx.run_script('install.sh', '--mode=' + mode, ok=False)
            self.assertIn('Cannot tell whether wireless AA runs in this boot', r.stderr)
            for p in ('waa/BdsConfiguration.xml', 'waa/waa-daemon', 'guard/normal.waa.trial'):
                self.assertTrue((self.base / p).exists(), (mode, p))
        self.boot(3)
        with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(self.guard)}):
            self.i.fx.run_script('install.sh', '--mode=OFF')

    def test_damaged_positive_receipt_is_unknown(self):
        """codex18: a malformed receipt (bad stored boot UUID, wrong shape) is
        unknown even with a readable kernel boot id of another boot: OFF and
        BETA replacement and a changed registration are refused."""
        self.wireless_boot()
        self.boot(3)
        receipt = self.base / 'guard/waa-last'
        good = receipt.read_text()
        tools = self.base / 'tools/rebaseline.sh'
        register = lambda: subprocess.run(['sh', str(tools)], env=self.env, capture_output=True, text=True,
                                          stdin=subprocess.DEVNULL).stdout.splitlines()[-1]
        self.assertEqual(register(), 'result=done')          # unchanged registration may proceed
        self.i.fx.sm.write_text(self.i.fx.sm.read_text() + '<!-- other tool -->\n')
        for damaged in (good.replace('boot_id=', 'boot_id=X'), good + 'extra=1\n'):
            receipt.write_text(damaged)
            for mode in ('OFF', 'BETA'):
                with patch.dict(os.environ, {'MX5DR_FIXTURE_GUARD': str(self.guard)}):
                    r = self.i.fx.run_script('install.sh', '--mode=' + mode, ok=False)
                self.assertIn('Cannot tell whether wireless AA runs in this boot', r.stderr)
                for p in ('waa/BdsConfiguration.xml', 'waa/waa-daemon', 'guard/normal.waa.trial'):
                    self.assertTrue((self.base / p).exists(), (mode, p))
            self.assertEqual(register(), 'result=precheck_failed:waa_active')
            self.assertTrue((self.base / 'guard/normal.waa.trial').exists())
        receipt.write_text(good)
        self.assertEqual(register(), 'result=done')

    def test_changed_rebaseline_in_a_wireless_boot_stops_it_first(self):
        """With wireless on every boot is wireless: a changed register in such a
        boot stops it for the rest of the boot (stop_waa.sh) and goes on; when
        the boot cannot be told it refuses with nothing changed."""
        self.wireless_boot()
        tools = self.base / 'tools/rebaseline.sh'
        run = lambda: subprocess.run(['sh', str(tools)], env=self.env, capture_output=True, text=True,
                                     stdin=subprocess.DEVNULL)
        self.assertEqual(run().stdout.splitlines()[-1], 'result=done')          # unchanged
        self.i.fx.sm.write_text(self.i.fx.sm.read_text() + '<!-- other tool -->\n')
        boot = (self.root / 'proc/sys/kernel/random/boot_id').read_text()
        attempt = (self.base / 'guard/persist-state').read_text()
        (self.root / 'proc/sys/kernel/random/boot_id').write_text('garbage\n')
        self.assertEqual(run().stdout.splitlines()[-1], 'result=precheck_failed:waa_active')
        self.assertEqual((self.base / 'guard/persist-state').read_text(), attempt)
        (self.root / 'proc/sys/kernel/random/boot_id').write_text(boot)
        r = run()
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertTrue((self.root / 'data_persist/waa/daemon.stop').exists())
        self.assertIn('<!-- other tool -->', self.i.candidate())

    def test_bds_argv_is_matched_exactly(self):
        self.menu1()
        for argv, want in (([b'/jci/bds/bds', b'-interface', b'dbus'], 'stock'),
                           ([b'/jci/bds/bds', b'-diagnostic', b'-interface', b'dbus'], 'unknown'),
                           ([b'/jci/bds/bds', b'-interface', b'dbus', b'-configFilePath', WAA_XML.encode()], 'wireless'),
                           ([b'/jci/bds/bds', b'-interface', b'dbus', b'-configFilePath', WAA_XML.encode(), b'-x'], 'unknown')):
            proc = self.root / 'proc/301'
            proc.mkdir(parents=True, exist_ok=True)
            (proc / 'cmdline').write_bytes(b'\0'.join(argv) + b'\0')
            r = subprocess.run(['sh', str(self.bundle / 'trial_status.sh')], env=self.env, capture_output=True, text=True)
            self.assertIn('bds_args=' + want + '\n', r.stdout + r.stderr, argv)

    def test_refusals_of_the_script(self):
        r = self.script('waa_arm.sh')                       # not installed
        self.assertNotEqual(r.returncode, 0)
        self.i.install()                                    # installed, never enabled (no guard enable)
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (1, 'waa_arm_result=off reason=product:persist_unreadable'))
        self.assertEqual(self.guard_call('enable').returncode, 0)
        (self.root / 'data_persist/waa/lock').mkdir()
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (1, 'waa_arm_result=off reason=state_unusable'))
        self.assertFalse((self.base / 'guard/waa-on').exists())
        self.assertIn('waa_state=state_unusable', self.waa_line())
        # Owner 2026-12-05: a latch of v1.6.13 and earlier refuses nothing.
        (self.root / 'data_persist/waa/lock').rmdir()
        (self.root / 'data_persist/waa/disable-next-start').write_text('x')
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))

    def test_rebaseline_keeps_the_setting_and_rebuilds_the_candidate(self):
        """Owner decision 2026-11-21: a rebaseline (another tool edited sm.conf;
        the owner registers it) never turns wireless off. The candidate is
        built again from the new template; the start that follows
        is already wireless with the other tool's edit (owner 2026-11-22)."""
        self.menu1()                                          # INSTALL turns it on
        self.boot(1)
        tools = self.base / 'tools/rebaseline.sh'
        r = subprocess.run(['sh', str(tools), '--check'], env=self.env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=match', r.stdout + r.stderr)
        before = self.i.candidate()
        r = subprocess.run(['sh', str(tools)], env=self.env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertTrue((self.base / 'guard/waa-on').exists())
        self.assertEqual(self.i.candidate(), before)               # nothing changed: the same bytes
        sm = self.i.fx.sm
        sm.write_text(sm.read_text() + '<!-- other tool -->\n')
        r = subprocess.run(['sh', str(tools)], env=self.env, capture_output=True, text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertTrue((self.base / 'guard/waa-on').exists())
        self.assertIn('<!-- other tool -->', self.i.candidate())
        self.assertEqual(self.guard_call('waa-check').stdout, 'waa_inputs=ok\n')
        self.assertIn('waa_prepared=yes waa_reason=ok waa_inputs=ok waa_arm=pending', self.waa_line())
        self.assertEqual(self.select(2), self.i.candidate())     # the first start: wireless (owner 2026-11-22)
        self.assertEqual(self.select(3), self.i.candidate())
    def test_rebaseline_that_cannot_rebuild_removes_the_candidate_and_keeps_the_setting(self):
        """The candidate cannot be built from the new template (here the
        installed edit_service.awk fails): it is removed and recorded, the
        setting stays, boots are canonical until menu 1 prepares it again."""
        self.menu1()                                          # INSTALL turns it on
        self.boot(1)
        awk = self.base / 'tools/edit_service.awk'
        keep = awk.read_text()
        self.i.fx.sm.write_text(self.i.fx.sm.read_text() + '<!-- other tool -->\n')
        awk.write_text(keep + '\nEND { if (action == "add" && token ~ /waa/) exit 1 }\n')
        r = subprocess.run(['sh', str(self.base / 'tools/rebaseline.sh')], env=self.env, capture_output=True, text=True,
                           stdin=subprocess.DEVNULL)
        awk.write_text(keep)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertTrue((self.base / 'guard/waa-on').exists())
        self.assertFalse((self.base / 'guard/normal.waa.trial').exists())
        self.assertFalse(list((self.base / 'guard').glob('*.new.*')))
        self.assertEqual(self.i.prepare_record(), 'mx5dr-waa-prepare-v1\nprepared=no\nreason=rebaseline\n')

if __name__ == '__main__':
    unittest.main()
