"""The removed phone IMU Bluetooth service (validation/PHONE_IMU_CHANNEL_2026-10-14.md;
removed 2026-12-06, private/research/aadr-guards-20261206/NOTES.md): menu 1
prepares nothing of it and clears what an older installation left, menu 11 is
gone, removal still strips its argument. The bds editor stays (wireless AA).

Authored fixtures (SYNTHETIC, NOT OEM) like test_synthetic_install: a
stock-shaped BdsConfiguration.xml written here and synthetic bt.sha256 pins.
The editors also run under the host BusyBox ash/awk; the stock BusyBox awk and
the original bds are exercised in test_bds_parse_qemu.py.
"""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

import test_synthetic_install
import test_trial_menu

REPO = Path(__file__).resolve().parents[2]
EDIT = REPO / 'packaging/edit_bds.awk'
XML_PATH = '/data_persist/mx5-aa-dr/bt/BdsConfiguration.xml'
ARG = ' -configFilePath ' + XML_PATH
UUID = 'FAE5777963AA4424BF7166CE5951B0BE'
SERIAL = ('       <serialPort id="%d" name="%s" noOfInstances="1" critical="false" enabled="true" '
          'uuidServer="%s" uuidClient="%s" writeDelay="3"/>\n')
XML = ('<bdsConfig logLevel="info">\n'
       '   <transport uartsnifferenable="false"/>\n'  # NA 74.00.324A stock BdsConfiguration.xml
       '   <didInfo enableDid="true" productId="0x5701" version="0x0001" />\n'
       '    <!-- authored fixture, not the OEM file -->\n'
       '   <serviceConfiguration>\n'
       '       <callClient id="1" name="Handsfree" noOfInstances="1" critical="true" enabled="true" securityLevel="LEVEL2"/>\n'
       '       <audioSink id="2" name="Audio Sink" noOfInstances="1" critical="true" enabled="true" securityLevel="LEVEL1"/>\n'
       + ''.join(SERIAL % (i, 'Serial %d' % i, '%032X' % (0x1000 + i), '%032X' % (0x1000 + i)) for i in (5, 8, 9, 10, 11, 12, 14)) +
       '  </serviceConfiguration>\n'
       '   <hfpConfiguration hfpSupportedFeatures="0x0000006F"/>\n'
       '</bdsConfig>\n')
BDS_LINE = ('        <service type="process" name="bds" path="/jci/bds/bds" autorun="yes" reset_board="yes" '
            'retry_count="30" args="%s" ready_flag="/tmp/bds_ready_flag">\n'
            '            <dependency type="service" value="stage_3"/>\n        </service>\n')
BOOT = '12345678-1234-1234-1234-123456789abc\n'
SHELLS = [['awk']] + ([['busybox', 'awk']] if shutil.which('busybox') else [])


def edit(args, text, awk=('awk',)):
    with tempfile.NamedTemporaryFile('w', suffix='.xml', delete=False) as f:
        f.write(text)
    try:
        return subprocess.run(list(awk) + args + ['-f', str(EDIT), f.name], capture_output=True, text=True)
    finally:
        os.unlink(f.name)


class Editors(unittest.TestCase):
    def test_xml_adds_exactly_one_line(self):
        for awk in SHELLS:
            with self.subTest(awk=awk):
                r = edit(['-v', 'what=xml'], XML, awk)
                self.assertEqual(r.returncode, 0, r.stderr)
                added = SERIAL % (15, 'MX5DR IMU', UUID, UUID)
                self.assertEqual(r.stdout, XML.replace('  </serviceConfiguration>', added + '  </serviceConfiguration>'))

    def test_xml_refuses_unknown_shapes(self):
        cases = {
            'crlf': XML.replace('\n', '\r\n'),
            'id15': XML.replace('id="14"', 'id="15"'),
            'ours': XML.replace('%032X' % 0x100e, UUID.lower()),
            'name': XML.replace('Serial 5', 'MX5DR IMU'),
            'duplicate': XML.replace('id="12"', 'id="11"'),
            'comment': XML.replace('  </serviceConfiguration>', '<!-- x -->\n  </serviceConfiguration>'),
            'unknown': XML.replace('  </serviceConfiguration>', '       <bogus id="30" x="1"/>\n  </serviceConfiguration>'),
            'multiline': XML.replace('<audioSink id="2"', '<audioSink\n id="2"'),
            'no_block': XML.replace('<serviceConfiguration>', '<serviceConfig>'),
            'two_blocks': XML + '<serviceConfiguration>\n</serviceConfiguration>\n',
            'full': XML.replace('  </serviceConfiguration>', ''.join(
                SERIAL % (40 + i, 'L%d' % i, '%032X' % i, '%032X' % i) for i in range(13)) + '  </serviceConfiguration>'),
            'no_uuid': XML.replace(' uuidClient="%032X"' % 0x1005, ''),
            'empty': '',
        }
        for awk in SHELLS:
            for name, text in cases.items():
                with self.subTest(awk=awk, case=name):
                    r = edit(['-v', 'what=xml'], text, awk)
                    self.assertNotEqual(r.returncode, 0, r.stdout)
                    self.assertIn('edit_bds:', r.stderr)
        # 19 serialPort entries is the last accepted shape (bds keeps 20).
        r = edit(['-v', 'what=xml'], XML.replace('  </serviceConfiguration>', ''.join(
            SERIAL % (40 + i, 'L%d' % i, '%032X' % i, '%032X' % i) for i in range(12)) + '  </serviceConfiguration>'))
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_args_add_remove_and_refusals(self):
        conf = '<sm_config><services>\n' + BDS_LINE % '-interface dbus' + '</services></sm_config>\n'
        wcp = conf.replace('-interface dbus', '-interface dbus -wcp')
        args = ['-v', 'what=args', '-v', 'xml=' + XML_PATH]
        for awk in SHELLS:
            for base in (conf, wcp):
                with self.subTest(awk=awk, wcp=base is wcp):
                    added = edit(args + ['-v', 'action=add'], base, awk)
                    self.assertEqual(added.returncode, 0, added.stderr)
                    self.assertEqual(added.stdout.count(ARG + '"'), 1)
                    self.assertEqual(added.stdout.replace(ARG, ''), base)
                    again = edit(args + ['-v', 'action=add'], added.stdout, awk)
                    self.assertNotEqual(again.returncode, 0)
                    removed = edit(args + ['-v', 'action=remove'], added.stdout, awk)
                    self.assertEqual((removed.returncode, removed.stdout), (0, base))
                    same = edit(args + ['-v', 'action=remove'], base, awk)
                    self.assertEqual((same.returncode, same.stdout), (0, base))
            bad = {
                'two': conf.replace('</services>', BDS_LINE % '-interface dbus' + '</services>'),
                'none': '<sm_config></sm_config>\n',
                'other_args': conf.replace('-interface dbus', '-interface dbus -radioOnly'),
                'path': conf.replace('/jci/bds/bds', '/tmp/bds'),
                'type': conf.replace('type="process"', 'type="jci_service"'),
                'comment': conf.replace('<service type', '<!-- <service type'),
                'split': conf.replace(' args=', '\n args='),
            }
            for name, text in bad.items():
                with self.subTest(awk=awk, case=name):
                    self.assertNotEqual(edit(args + ['-v', 'action=add'], text, awk).returncode, 0)
            for xml in ('relative/path', '/with space', '/x"y'):
                self.assertNotEqual(edit(['-v', 'what=args', '-v', 'action=add', '-v', 'xml=' + xml], conf, awk).returncode, 0)


class Installer(unittest.TestCase):
    """Installer staging with an authored stock-shaped Bluetooth tree."""

    def setUp(self):
        self.fx = test_synthetic_install.SyntheticPackagingTests()
        self.addCleanup(self.fx.doCleanups)
        self.fx.setUp()
        self.root, self.bundle = self.fx.root, self.fx.bundle
        self.base = self.root / 'data_persist/mx5-aa-dr'
        for name, args in (('sm.conf', '-interface dbus'), ('sm_WCP.conf', '-interface dbus -wcp')):
            path = self.root / 'jci/sm' / name
            path.write_text(path.read_text().replace('</services>', BDS_LINE % args + '</services>'))
        self.fx.original = self.fx.sm.read_bytes()
        self.fx.original_wcp = self.fx.wcp.read_bytes()
        (self.root / 'jci/bds').mkdir(parents=True)
        (self.root / 'jci/bds/BdsConfiguration.xml').write_text(XML)
        (self.root / 'jci/bds/bds').write_bytes(b'SYNTHETIC, NOT OEM: bds')
        self.pin()

    def pin(self):
        lines = ''.join('%s  %s\n' % (hashlib.sha256((self.root / n).read_bytes()).hexdigest(), n)
                        for n in ('jci/bds/BdsConfiguration.xml', 'jci/bds/bds'))
        (self.bundle / 'bt.sha256').write_text(lines)

    def install(self, mode='BETA', ok=True):
        return self.fx.run_script('install.sh', '--mode=' + mode, ok=ok)

    def templates(self):
        return [(self.base / 'guard' / n).read_text() for n in ('normal.trial', 'wcp.trial')]

    def assert_nothing_of_the_channel(self, r):
        for text in ('Phone Bluetooth', 'Phone IMU', 'menu 11', 'Experimental: 11'):
            self.assertNotIn(text, r.stdout)
        self.assertFalse(os.path.lexists(self.base / 'bt'))
        self.assertFalse(os.path.lexists(self.base / 'bt-off'))
        self.assertNotIn('-configFilePath', ''.join(self.templates()))
        self.assertEqual(self.fx.sm.read_bytes(), self.fx.original)
        self.assertEqual(self.fx.wcp.read_bytes(), self.fx.original_wcp)
        self.assertEqual((self.root / 'jci/bds/BdsConfiguration.xml').read_text(), XML)

    def test_install_prepares_nothing_of_the_channel(self):
        for mode in ('BETA', 'SHADOW', 'OBSERVE'):
            with self.subTest(mode=mode):
                self.assert_nothing_of_the_channel(self.install(mode))

    def test_stock_bluetooth_files_no_longer_matter_to_aa_dr(self):
        # A pin mismatch or an unknown stock shape used to skip the service
        # or refuse the install; aa-dr itself installs the same either way.
        (self.root / 'jci/bds/bds').write_bytes(b'SYNTHETIC, NOT OEM: other bds')
        self.assert_nothing_of_the_channel(self.install())
        (self.root / 'jci/bds/BdsConfiguration.xml').write_text(XML.replace('id="14"', 'id="15"'))
        self.pin()
        r = self.install()
        self.assertNotIn('Unsupported stock Bluetooth configuration', r.stderr)
        self.assertNotEqual(self.fx.autostart.read_bytes(), self.fx.original_autostart)
        self.assertNotIn('-configFilePath', ''.join(self.templates()))

    def test_menu1_clears_what_an_older_installation_left(self):
        self.install()
        bt = self.base / 'bt'
        bt.mkdir()
        (bt / 'BdsConfiguration.xml').write_text('older copy\n')
        (bt / 'BdsConfiguration.xml.sha256').write_text('0' * 64 + '\n')
        (self.base / 'bt-off').write_text('off\n')
        (self.base / 'logs/bt-fail').write_text('mx5dr-bt-fail-v1\nboot_id=x\nreason=restart\n')
        (self.base / 'guard/bt-fail').write_text('mx5dr-bt-fail-v1\nboot_id=x\nreason=reset_after_bt\n')
        r = self.install()
        self.assertIn('Cleared logs/bt-fail', r.stdout)
        self.assertIn('Cleared guard/bt-fail', r.stdout)
        self.assertIn('Cleared bt-off', r.stdout)
        for p in ('logs/bt-fail', 'guard/bt-fail'):
            self.assertFalse((self.base / p).exists(), p)
        self.assert_nothing_of_the_channel(r)

    def test_uninstall_removes_an_older_config_copy_and_keeps_stock(self):
        self.install()
        (self.base / 'bt').mkdir()
        (self.base / 'bt/BdsConfiguration.xml').write_text('older copy\n')
        (self.base / 'bt-off').write_text('off\n')
        self.fx.run_script('uninstall.sh')
        self.assertFalse((self.base / 'bt').exists())
        self.assertFalse((self.base / 'bt-off').exists())
        self.assertEqual((self.root / 'jci/bds/BdsConfiguration.xml').read_text(), XML)
        self.assertEqual(self.fx.sm.read_bytes(), self.fx.original)

    def test_uninstall_strips_a_bds_argument_left_in_a_stock_file(self):
        # Never written by the installer; removal still recognises it.
        text = self.fx.sm.read_text().replace('args="-interface dbus"', 'args="-interface dbus' + ARG + '"')
        self.install()
        self.fx.sm.write_text(text)
        self.fx.run_script('uninstall.sh')
        self.assertEqual(self.fx.sm.read_bytes(), self.fx.original)


class MenuEleven(unittest.TestCase):
    """Menu 11 (the phone channel switch) is gone (2026-12-06)."""

    def setUp(self):
        self.t = test_trial_menu.TrialMenuTests()
        self.addCleanup(self.t.doCleanups)
        self.t.setUp()

    def test_menu_eleven_is_not_offered_and_changes_nothing(self):
        t = self.t
        result = t.menu('11\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn('Phone Bluetooth', result.stdout)
        self.assertIn('Enter one of the listed numbers; no action taken.', result.stdout)
        t.fixture.run_script('install.sh')
        self.assertFalse(os.path.lexists(t.base / 'bt-off'))
        status = t.menu('2\n0\n').stdout
        self.assertNotIn('phone', status)
        self.assertIn('experimental_on=garage', status)


if __name__ == '__main__':
    unittest.main()
