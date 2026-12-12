"""Numeric USB workflow with real helpers and synthetic firmware fixtures."""
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import unittest

import test_synthetic_install

BOOT = '12345678-1234-1234-1234-123456789abc\n'
MANIFEST = 'mx5dr-one-boot-v3\n' + ('a' * 64 + '\n') * 8


class TrialMenuTests(unittest.TestCase):
    def setUp(self):
        self.fixture = test_synthetic_install.SyntheticPackagingTests()
        self.addCleanup(self.fixture.doCleanups)
        self.fixture.setUp()
        self.root = self.fixture.root
        self.usb = self.root / 'tmp/mnt/sdb1'
        self.usb.parent.mkdir(parents=True)
        shutil.move(str(self.fixture.bundle), self.usb)
        self.fixture.bundle = self.usb
        self.base = self.root / 'data_persist/mx5-aa-dr'
        self.logs = self.base / 'logs'
        bootfile = self.root / 'proc/sys/kernel/random/boot_id'
        bootfile.parent.mkdir(parents=True, exist_ok=True)
        bootfile.write_text(BOOT)
        (self.root / 'proc/uptime').write_text('100.00 1.00\n')
        # Linux exposes /proc/mounts as a kernel-owned relative symlink. The
        # earlier regular-file fixture missed the actual menu3 startup failure.
        (self.root / 'proc/self').mkdir()
        self.mounts = self.root / 'proc/self/mounts'
        self.mounts.write_text(f'/dev/sdb1 {self.usb} vfat rw 0 0\n')
        (self.root / 'proc/mounts').symlink_to('self/mounts')
        self.env = dict(os.environ, MX5DR_FIXTURE_ROOT=str(self.root),
                        MX5DR_FIXTURE_FINISH_WAIT='0')

    def menu(self, keys, preexec_fn=None):
        return subprocess.run(['sh', str(self.usb / 'trial')], input=keys,
                              text=True, capture_output=True, env=self.env,
                              cwd=self.root, timeout=20, preexec_fn=preexec_fn)

    def prepare_logs(self, acknowledged=True):
        self.fixture.run_script('install.sh')
        (self.logs / 'trace.0.jsonl').write_text('retained raw evidence\n')
        if acknowledged:
            (self.logs / 'capture.done').write_text(BOOT)

    def assert_export(self):
        archives = list(self.usb.glob('mx5dr-logs-*.tar')) + list(self.usb.glob('mx5dr-logs-*.tar.gz'))
        self.assertEqual(len(archives), 1)
        archive = archives[0]
        checksum = Path(str(archive) + '.sha256').read_text().split()[0]
        self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(), checksum)
        with tarfile.open(archive, 'r:*') as tar:
            member, = [m for m in tar.getmembers()
                       if m.name.endswith('/mx5-aa-dr/logs/trace.0.jsonl')]
            self.assertEqual(tar.extractfile(member).read(),
                             b'retained raw evidence\n')
        report = (self.usb / 'trial-result.txt').read_text()
        # v1.0.5: an acknowledged freeze plus a complete export deletes the
        # exported journals from the CMU (prune_logs.sh); otherwise they stay.
        if 'prune=done' in report:
            self.assertFalse((self.logs / 'trace.0.jsonl').exists())
        else:
            self.assertEqual((self.logs / 'trace.0.jsonl').read_text(),
                             'retained raw evidence\n')
        return report

    def test_eof_blank_and_invalid_input_never_install(self):
        for keys in ('', '\n0\n', 'bad\n0\n', '$(touch unexpected)\n0\n'):
            result = self.menu(keys)
            self.assertIn('1 Install', result.stdout)
            self.assertFalse(self.base.exists())
            self.assertEqual(self.fixture.autostart.read_bytes(),
                             self.fixture.original_autostart)
            self.assertFalse((self.root / 'unexpected').exists())

    def test_menu_six_runs_purge_only_after_a_second_six(self):
        # purge.sh replaced by a recorder: the menu itself must not start it
        # unless the second line is exactly 6 (2026-10-08 owner request).
        ran = self.root / 'purge-ran'
        (self.usb / 'purge.sh').write_text(f": > '{ran}'\n")
        for keys in ('6\n0\n', '6\n\n0\n', '6\nyes\n0\n', '6\n06\n0\n', '6\n'):
            with self.subTest(keys=keys):
                result = self.menu(keys)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('Menu 6 deletes the collected logs too.', result.stdout)
                self.assertIn('Run 3 first to save them to this USB.', result.stdout)
                self.assertIn('Cancelled; nothing deleted.', result.stdout)
                self.assertFalse(ran.exists())
        cancelled = self.menu('6\n1x\n0\n')
        # A cancel returns to the menu (the full list is shown again).
        self.assertEqual(cancelled.stdout.count('6 Delete everything this package left on the CMU'), 2)
        result = self.menu('6\n6\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(ran.exists())
        self.assertNotIn('Cancelled', result.stdout)

    def test_menu_seven_toggles_the_vim_side_channel_marker(self):
        # Owner switch of the log-only VIM side channel (2026-10-10): state
        # first, one numeric confirmation, marker written/removed atomically,
        # mx5dr.conf untouched, existing numbers unchanged.
        marker = self.base / 'vimchan-off'
        result = self.menu('7\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('7 VIM side-channel log on/off (log only)', result.stdout)
        self.assertIn('package not installed; nothing changed.', result.stdout)
        self.assertFalse(self.base.exists())
        self.fixture.run_script('install.sh')
        config = (self.base / 'mx5dr.conf').read_bytes()
        for keys in ('7\n0\n', '7\n\n0\n', '7\n77\n0\n', '7\n1\n0\n'):
            with self.subTest(keys=keys):
                result = self.menu(keys)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('VIM side-channel log now: ON', result.stdout)
                self.assertIn('Enter 7 again to switch it OFF,', result.stdout)
                self.assertIn('Cancelled; nothing changed.', result.stdout)
                self.assertFalse(marker.exists())
        eof = self.menu('7\n')
        self.assertIn('Cancelled; nothing changed.', eof.stdout)
        self.assertFalse(marker.exists())
        result = self.menu('7\n7\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('VIM side-channel log set to OFF.', result.stdout)
        self.assertIn('Read once at CMU start: choose 5', result.stdout)
        self.assertEqual(marker.read_text(), 'off\n')
        self.assertFalse(list(self.base.glob('vimchan-off.new.*')))
        self.assertEqual((self.base / 'mx5dr.conf').read_bytes(), config)
        # The menu returns to the full list (all seven items) after the toggle.
        self.assertEqual(result.stdout.count('6 Delete everything this package left on the CMU'), 2)
        result = self.menu('7\n7\n0\n')
        self.assertIn('VIM side-channel log now: OFF', result.stdout)
        self.assertIn('VIM side-channel log set to ON.', result.stdout)
        self.assertFalse(marker.exists())
        self.assertEqual((self.base / 'mx5dr.conf').read_bytes(), config)
        # A directory in its place is reported, never changed.
        marker.mkdir()
        result = self.menu('7\n7\n0\n')
        self.assertIn('OFF (vimchan-off is a directory).', result.stdout)
        self.assertTrue(marker.is_dir())
        marker.rmdir()
        # Menu 1 (reinstall) clears the marker: the default is on again.
        marker.write_text('off\n')
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Cleared vimchan-off', result.stdout)
        self.assertFalse(marker.exists())

    def test_menu_eight_toggles_the_g3_heading_marker(self):
        # Owner switch of the record-only heading log G3 (2026-10-11): the
        # same pattern as menu 7, 40-column text, mx5dr.conf untouched.
        marker = self.base / 'g3-off'
        result = self.menu('8\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('8 Heading (G3) log and start bearing on/off', result.stdout)
        self.assertIn('Heading log: package not installed;', result.stdout)
        self.assertFalse(self.base.exists())
        self.fixture.run_script('install.sh')
        config = (self.base / 'mx5dr.conf').read_bytes()
        for keys in ('8\n0\n', '8\n\n0\n', '8\n88\n0\n', '8\n7\n0\n'):
            with self.subTest(keys=keys):
                result = self.menu(keys)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('Heading log (G3) now: ON', result.stdout)
                self.assertIn('Enter 8 again to switch it OFF,', result.stdout)
                self.assertIn('Cancelled; nothing changed.', result.stdout)
                self.assertFalse(marker.exists())
        eof = self.menu('8\n')
        self.assertIn('Cancelled; nothing changed.', eof.stdout)
        self.assertFalse(marker.exists())
        result = self.menu('8\n8\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Heading log set to OFF.', result.stdout)
        self.assertEqual(marker.read_text(), 'off\n')
        self.assertFalse(list(self.base.glob('g3-off.new.*')))
        self.assertFalse((self.base / 'vimchan-off').exists())
        self.assertEqual((self.base / 'mx5dr.conf').read_bytes(), config)
        out = result.stdout
        start = out.index('Heading log (G3) now:')
        for line in out[start:out.index('(parked reboot) for it to take effect.') + 40].splitlines():
            self.assertLessEqual(len(line.replace('Number, then Enter: ', '')), 40, line)
        status = self.menu('2\n0\n')
        self.assertIn('g3_marker=present', status.stdout)
        result = self.menu('8\n8\n0\n')
        self.assertIn('Heading log (G3) now: OFF', result.stdout)
        self.assertIn('Heading log set to ON.', result.stdout)
        self.assertFalse(marker.exists())
        self.assertIn('g3_marker=absent', self.menu('2\n0\n').stdout)
        marker.mkdir()
        result = self.menu('8\n8\n0\n')
        self.assertIn('Heading log: OFF (g3-off is a dir).', result.stdout)
        self.assertTrue(marker.is_dir())
        marker.rmdir()
        # Menu 1 (reinstall) clears the marker: the default is on again.
        marker.write_text('off\n')
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Cleared g3-off', result.stdout)
        self.assertFalse(marker.exists())

    def test_menu_nine_is_removed_and_its_marker_is_cleared(self):
        # v1.0 stable (validation/V1_STABLE_DECISIONS_2026-10-18.md): the
        # diagnostic tunnel test is removed. The other numbers keep their
        # meaning; 9 is not listed and does nothing; the short prompt after
        # menu 2 lists the real numbers; a diag marker left by an earlier
        # build is cleared by menu 1 and menu 4 and no longer reported.
        marker = self.base / 'diag'
        result = self.menu('9\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn('\n9 ', result.stdout)
        self.assertNotIn('Tunnel test', result.stdout)
        self.assertIn('Enter one of the listed numbers; no action taken.', result.stdout)
        self.assertFalse(self.base.exists())
        self.fixture.run_script('install.sh')
        before = sorted(p.name for p in self.base.iterdir())
        result = self.menu('9\n9\n0\n')
        self.assertEqual(result.stdout.count('Enter one of the listed numbers; no action taken.'), 2)
        self.assertEqual(sorted(p.name for p in self.base.iterdir()), before)
        self.assertFalse(marker.exists())
        listed = [line.split(' ', 1)[0] for line in result.stdout.splitlines()
                  if line[:1].isdigit() and ' ' in line and line.split(' ', 1)[0].isdigit()]
        # Menu 11 (the phone Bluetooth channel) left on 2026-12-06.
        self.assertEqual(listed[:11], ['1', '2', '3', '4', '5', '6', '7', '8', '10', '12', '0'])
        status = self.menu('2\n0\n')
        self.assertIn('0 Exit (1-8, 10, 12 as listed before)', status.stdout)
        self.assertNotIn('1-11', status.stdout)
        self.assertNotIn('diag_marker', status.stdout)
        self.assertNotIn('TEST ', status.stdout)
        marker.write_text('on\n')
        self.assertNotIn('TEST ', self.menu('2\n0\n').stdout)
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Cleared diag', result.stdout)
        self.assertFalse(marker.exists())
        marker.write_text('on\n')
        result = self.menu('4\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(marker.exists())

    def test_menu_ten_toggles_the_acc_cap_off_marker(self):
        # Tunnel accuracy ceiling (2026-10-12, validation/TUNNEL_REPORT_CAP_2026-10-12.md):
        # the menu 7/8 pattern (present = off), 40-column text, mx5dr.conf
        # untouched, cleared by menu 1 and menu 4.
        marker = self.base / 'acc-cap-off'
        result = self.menu('10\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('10 Tunnel 25 m cap on/off (BETA)', result.stdout)
        self.assertIn('Tunnel 25 m cap: package not installed;', result.stdout)
        self.assertFalse(self.base.exists())
        self.fixture.run_script('install.sh')
        config = (self.base / 'mx5dr.conf').read_bytes()
        for keys in ('10\n0\n', '10\n\n0\n', '10\n1\n0\n', '10\n100\n0\n', '10\n9\n0\n'):
            with self.subTest(keys=keys):
                result = self.menu(keys)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('Tunnel 25 m cap now: ON', result.stdout)
                self.assertIn('Enter 10 again to switch it OFF,', result.stdout)
                self.assertIn('Cancelled; nothing changed.', result.stdout)
                self.assertFalse(marker.exists())
        eof = self.menu('10\n')
        self.assertIn('Cancelled; nothing changed.', eof.stdout)
        self.assertFalse(marker.exists())
        result = self.menu('10\n10\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Tunnel 25 m cap set to OFF.', result.stdout)
        self.assertEqual(marker.read_bytes(), b'off\n')
        self.assertFalse(list(self.base.glob('acc-cap-off.new.*')))
        for other in ('diag', 'g3-off', 'vimchan-off'):
            self.assertFalse((self.base / other).exists())
        self.assertEqual((self.base / 'mx5dr.conf').read_bytes(), config)
        out = result.stdout
        start = out.index('Tunnel 25 m cap now:')
        for line in out[start:out.index('(parked reboot) for it to take effect.') + 40].splitlines():
            self.assertLessEqual(len(line.replace('Number, then Enter: ', '')), 40, line)
        status = self.menu('2\n0\n')
        self.assertIn('acc_cap_marker=present', status.stdout)
        self.assertIn('CAP 25 m tunnel cap OFF (menu 10)', status.stdout)
        result = self.menu('10\n10\n0\n')
        self.assertIn('Tunnel 25 m cap now: OFF', result.stdout)
        self.assertIn('Tunnel 25 m cap set to ON.', result.stdout)
        self.assertFalse(marker.exists())
        status = self.menu('2\n0\n')
        self.assertIn('acc_cap_marker=absent', status.stdout)
        self.assertNotIn('CAP 25 m', status.stdout)
        # A directory is not changed here (menu 6 removes it).
        marker.mkdir()
        result = self.menu('10\n10\n0\n')
        self.assertIn('Tunnel 25 m cap: OFF (marker is a dir).', result.stdout)
        self.assertTrue(marker.is_dir())
        marker.rmdir()
        # A symlink (even to a directory) counts as present; switching ON
        # removes the link itself and never touches its target.
        outside = self.base.parent / 'acc-cap-outside-dir'
        outside.mkdir()
        (outside / 'keep').write_text('x')
        marker.symlink_to(outside, target_is_directory=True)
        self.assertIn('acc_cap_marker=present', self.menu('2\n0\n').stdout)
        result = self.menu('10\n10\n0\n')
        self.assertIn('Tunnel 25 m cap now: OFF', result.stdout)
        self.assertIn('Tunnel 25 m cap set to ON.', result.stdout)
        self.assertFalse(marker.is_symlink() or marker.exists())
        self.assertEqual(sorted(p.name for p in outside.iterdir()), ['keep'])
        (outside / 'keep').unlink()
        outside.rmdir()
        # Content does not matter (NUL bytes included): present = off.
        marker.write_bytes(b'on\x00')
        self.assertIn('acc_cap_marker=present', self.menu('2\n0\n').stdout)
        marker.unlink()
        # Menu 1 (reinstall) clears the marker: the default is on again.
        marker.write_text('off\n')
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Cleared acc-cap-off', result.stdout)
        self.assertFalse(marker.exists())
        # Menu 4 (uninstall) removes it too.
        marker.write_text('off\n')
        result = self.menu('4\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(marker.exists())

    def test_menu_twelve_turns_the_garage_heading_off_and_on(self):
        # Default ON (validation/G3_GARAGE_DEFAULT_ON_2026-11-10.md): menu 1
        # writes no g3-garage-off and clears one an earlier installation or
        # menu 12 left; menu 12 turns the carry OFF by writing the marker and
        # ON by removing it, each after the same number twice; 40-column
        # text, mx5dr.conf untouched; menu 2 names it on the EXP line while
        # ON; menu 4 removes the marker.
        marker = self.base / 'g3-garage-off'
        result = self.menu('12\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('12 Garage heading: turn on/off (unverified on the car, default ON)', result.stdout)
        self.assertIn('Garage heading: package not installed;', result.stdout)
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(marker.exists())
        self.assertFalse((self.base / 'bt-off').exists())
        self.assertNotIn('Experimental: 11', result.stdout)
        self.assertIn('12 garage heading: ON (unverified).', result.stdout)
        self.assertIn('지하 출구 방위 이월은 켜짐입니다.', result.stdout)
        self.assertNotIn('Cleared g3-garage-off', result.stdout)
        for line in result.stdout[result.stdout.index('12 garage heading'):].splitlines()[:4]:
            self.assertLessEqual(sum(2 if ord(c) > 0x1100 else 1 for c in line), 40, line)
        status = self.menu('2\n0\n')
        self.assertIn('g3_garage_marker=absent', status.stdout)
        self.assertIn('experimental_on=garage', status.stdout)
        self.assertIn('EXP ON: 12 garage', status.stdout)
        # The marker of an earlier installation (v1.0.0 to 1.0.7 wrote it on
        # every menu 1) is cleared by the reinstall.
        marker.write_text('off\n')
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Cleared g3-garage-off (garage heading on from the next start).', result.stdout)
        self.assertFalse(marker.exists())
        # The switched-OFF state, from which the flow below starts.
        marker.write_text('off\n')
        config = (self.base / 'mx5dr.conf').read_bytes()
        status = self.menu('2\n0\n')
        self.assertIn('g3_garage_marker=present', status.stdout)
        self.assertIn('experimental_on=none', status.stdout)
        self.assertIn('EXP none (12 off)', status.stdout)
        for keys in ('12\n0\n', '12\n\n0\n', '12\n10\n0\n', '12\n1\n0\n', '12\n11\n0\n'):
            with self.subTest(keys=keys):
                result = self.menu(keys)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('Garage heading now:\n  OFF 꺼짐', result.stdout)
                self.assertIn('Enter 12 again to turn it ON,', result.stdout)
                self.assertIn('Cancelled; nothing changed.', result.stdout)
                self.assertTrue(marker.exists())
        self.assertIn('Cancelled; nothing changed.', self.menu('12\n').stdout)
        self.assertTrue(marker.exists())
        result = self.menu('12\n12\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Garage heading turned ON 켜짐(실험).', result.stdout)
        self.assertFalse(marker.exists())
        self.assertFalse(list(self.base.glob('g3-garage-off.new.*')))
        self.assertEqual((self.base / 'mx5dr.conf').read_bytes(), config)
        out = result.stdout
        start = out.index('Garage heading now:')
        for line in out[start:out.index('(parked reboot) for it to take effect.') + 40].splitlines():
            line = line.replace('Number, then Enter: ', '')
            width = sum(2 if ord(c) > 0x1100 else 1 for c in line)
            self.assertLessEqual(width, 40, line)
        status = self.menu('2\n0\n')
        self.assertIn('g3_garage_marker=absent', status.stdout)
        self.assertIn('experimental_on=garage', status.stdout)
        self.assertIn('EXP ON: 12 garage', status.stdout)
        # Menu 8 (whole heading off) makes the garage carry moot: not listed.
        (self.base / 'g3-off').write_text('off\n')
        self.assertIn('experimental_on=none', self.menu('2\n0\n').stdout)
        (self.base / 'g3-off').unlink()
        result = self.menu('12\n12\n0\n')
        self.assertIn('Garage heading now:\n  ON (experimental) 켜짐(실험)', result.stdout)
        self.assertIn('Enter 12 again to turn it OFF,', result.stdout)
        self.assertIn('Garage heading turned OFF 꺼짐.', result.stdout)
        self.assertEqual(marker.read_bytes(), b'off\n')
        self.assertEqual((self.base / 'mx5dr.conf').read_bytes(), config)
        marker.unlink()
        marker.mkdir()
        result = self.menu('12\n12\n0\n')
        self.assertIn('Garage heading: OFF (marker is a dir).', result.stdout)
        self.assertTrue(marker.is_dir())
        # Menu 1 leaves a directory (the carry stays OFF) for menu 6.
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(marker.is_dir())
        self.assertIn('Garage heading stays OFF (g3-garage-off is a directory; menu 6 removes it).', result.stdout)
        self.assertIn('12 garage heading OFF (marker is a dir).', result.stdout)
        self.assertNotIn('12 garage heading: ON', result.stdout)
        marker.rmdir()
        # A symlink in its place: menu 1 and ON remove the link itself and
        # never write into the linked directory.
        outside = self.base.parent / 'garage-outside-dir'
        outside.mkdir()
        marker.symlink_to(outside, target_is_directory=True)
        self.assertEqual(self.menu('1\n0\n').returncode, 0)
        self.assertFalse(marker.is_symlink() or marker.exists())
        self.assertEqual(list(outside.iterdir()), [])
        self.assertTrue(outside.is_dir())
        marker.symlink_to(outside, target_is_directory=True)
        result = self.menu('12\n12\n0\n')
        self.assertIn('Garage heading turned ON 켜짐(실험).', result.stdout)
        self.assertFalse(marker.is_symlink() or marker.exists())
        self.assertTrue(outside.is_dir())
        # Reinstall resets an OFF choice to ON; menu 4 removes a marker.
        marker.write_text('off\n')
        result = self.menu('1\n0\n')
        self.assertFalse(marker.exists())
        marker.write_text('off\n')
        result = self.menu('4\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(marker.exists())

    def test_menu_four_removes_every_owner_marker_and_both_chain_files(self):
        # v1.0 stable: menu 4 removes all six owner markers and both garage
        # chain files uniformly (a directory of such a name is left for menu
        # 6 with a warning); the stored heading record and the logs stay.
        self.fixture.run_script('install.sh')
        names = ('vimchan-off', 'g3-off', 'bt-off', 'g3-garage-off', 'acc-cap-off', 'diag')
        for name in names:
            (self.base / name).write_text('off\n')
        for name in ('g3-last-start', 'g3-worker-boot'):
            (self.logs / name).write_text('x\n')
        (self.logs / 'g3-heading.v1').write_text('kept\n')
        (self.logs / 'wheel-scale.v1').write_text('kept\n')
        (self.logs / 'trace.0.jsonl').write_text('kept\n')
        result = self.menu('4\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for name in names:
            self.assertFalse((self.base / name).exists(), name)
        for name in ('g3-last-start', 'g3-worker-boot'):
            self.assertFalse((self.logs / name).exists(), name)
        self.assertEqual((self.logs / 'g3-heading.v1').read_text(), 'kept\n')
        self.assertEqual((self.logs / 'wheel-scale.v1').read_text(), 'kept\n')
        self.assertEqual((self.logs / 'trace.0.jsonl').read_text(), 'kept\n')
        self.assertEqual(self.fixture.autostart.read_bytes(), self.fixture.original_autostart)
        (self.base / 'vimchan-off').mkdir()
        result = self.menu('4\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('Warning: cannot remove the vimchan-off marker; menu 6 removes it.', result.stdout)
        self.assertTrue((self.base / 'vimchan-off').is_dir())

    def test_low_gyro_marker_is_cleared_by_install_and_uninstall(self):
        # Low-speed gyro off switch (validation/ENTRY_HEADING_LOWSPEED_GYRO_2026-11-14.md):
        # no menu, like tunnelmap-off; menu 1 clears it (default on), menu 4 removes it.
        # gpslag-off (GPS lag shift, validation/GPS_LAG_SHIFT_2026-12-11.md), wheelscale-off
        # (wheel distance scale learning) and fmhold-off (FM hold, validation/FM_HOLD_2026-12-12.md)
        # work the same way.
        self.fixture.run_script('install.sh')
        names = ('low-gyro-off', 'tunnelmap-off', 'gpslag-off', 'wheelscale-off', 'fmhold-off')
        for name in names:
            (self.base / name).write_text('off\n')
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for name in names:
            self.assertIn('Cleared ' + name, result.stdout)
            self.assertFalse((self.base / name).exists(), name)
        for name in names:
            (self.base / name).write_text('off\n')
        result = self.menu('4\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for name in names:
            self.assertFalse((self.base / name).exists(), name)

    def test_install_and_uninstall_clear_the_garage_chain_token(self):
        # Lazy previous-product-boot token (fourth fix): an idle boot no
        # longer swaps it, so an installation (possibly after days without
        # the package) removes it; the next boot refuses every older record.
        # Here the token names the installing boot itself (not a standing
        # chain, see the next test), and menu 1 installs OBSERVE.
        # The stored record itself stays; the worker-boot file stays on menu
        # 1 (a running worker may use it) and is removed by menu 4.
        self.fixture.run_script('install.sh')
        token, record = self.logs / 'g3-last-start', self.logs / 'g3-heading.v1'
        worker = self.logs / 'g3-worker-boot'
        record.write_text('kept\n')
        for keys in ('1\n0\n', '4\n'):
            with self.subTest(keys=keys):
                token.write_text('mx5g3start 1 %s' % BOOT)
                worker.write_text('mx5g3worker 1 %s' % BOOT)
                result = self.menu(keys)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertFalse(token.exists())
                self.assertEqual(worker.exists(), keys == '1\n0\n')
                self.assertEqual(record.read_text(), 'kept\n')
                if keys == '4\n':
                    self.fixture.run_script('install.sh')
        # A symlink is removed, never followed; a directory is left alone.
        target = self.root / 'outside'
        target.write_text('x')
        token.symlink_to(target)
        self.assertEqual(self.menu('1\n0\n').returncode, 0)
        self.assertFalse(token.is_symlink() or token.exists())
        self.assertEqual(target.read_text(), 'x')
        token.mkdir()
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(token.is_dir())

    def test_upgrade_install_keeps_the_token_of_a_standing_garage_chain(self):
        # validation/G3_INSTALL_KEEP_2026-11-25.md (car log 2026-11-24, boot 72):
        # a BETA upgrade INSTALL keeps logs/g3-last-start only when this boot's
        # own garage-on worker started (g3-worker-boot names this boot), the
        # token still names an earlier boot (this boot did not move 2 m, was
        # not blind and wrote no record of its own) and the record on disk is
        # that boot's parked S with a heading and the departure flag (no
        # departure mark since) in the record format this bundle reads.
        # Every other case removes it, as before.
        now = BOOT.strip()
        prev = '00000000-0000-4000-8000-0000000000a1'
        other = '00000000-0000-4000-8000-0000000000a2'
        token, record = self.logs / 'g3-last-start', self.logs / 'g3-heading.v1'
        worker = self.logs / 'g3-worker-boot'
        (self.usb / 'bundle-default-mode').write_text('BETA\n')
        self.fixture.run_script('install.sh', '--mode=BETA')

        def record_line(boot=prev, state='S', flags='7', version='1'):
            return 'mx5g3 %s 553 %s %s %s 25740 3730 0 0 0 0 0 41000 none 0badc0de\n' % (
                version, boot, state, flags)

        standing = dict(token='mx5g3start 1 %s\n' % prev, worker='mx5g3worker 1 %s\n' % now,
                        record=record_line(), installed=True, mode='BETA')
        cases = {
            'standing chain': ({}, True),
            'token names this boot (moved, blind or own record)': (dict(token='mx5g3start 1 %s\n' % now), False),
            'no worker of this boot (product did not run)': (dict(worker='mx5g3worker 1 %s\n' % other), False),
            'no worker-boot file': (dict(worker=None), False),
            'departure mark since the record (moved)': (dict(record=record_line(state='M', flags='4')), False),
            'record of another boot': (dict(record=record_line(boot=other)), False),
            'token of another boot': (dict(token='mx5g3start 1 %s\n' % other), False),
            'record without the departure flag': (dict(record=record_line(flags='3')), False),
            'record without a heading': (dict(record=record_line(flags='6')), False),
            'record format change': (dict(record=record_line(version='2')), False),
            'observation-end token': (dict(token='mx5g3end 1 %s capture_stop\n' % prev), False),
            'no record': (dict(record=None), False),
            'first install': (dict(installed=False), False),
            'not BETA': (dict(mode='SHADOW'), False),
        }
        for name, (change, kept) in cases.items():
            with self.subTest(case=name):
                state = dict(standing, **change)
                for path, key in ((token, 'token'), (worker, 'worker'), (record, 'record')):
                    if path.exists():
                        path.unlink()
                    if state[key] is not None:
                        path.write_text(state[key])
                installed = self.base / 'installed.txt'
                saved = installed.read_text()
                if not state['installed']:
                    installed.unlink()
                (self.usb / 'bundle-default-mode').write_text(state['mode'] + '\n')
                result = self.menu('1\n0\n')
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(token.exists(), kept)
                if kept:
                    self.assertEqual(token.read_text(), standing['token'])
                    self.assertIn('Kept the garage heading chain', result.stdout)
                else:
                    self.assertNotIn('Kept the garage heading chain', result.stdout)
                self.assertEqual(record.exists(), state['record'] is not None)
                if not installed.exists():
                    installed.write_text(saved)
        # The shell's record format and file heads are the runtime's
        # (src/runtime/g3_heading.h): a format change there must change both.
        source =(Path(__file__).resolve().parents[2] / 'src/runtime/g3_heading.h').read_text()
        common = (self.usb / 'common.sh').read_text()
        version = [l for l in source.splitlines() if 'unsigned G3_STORE_VERSION=' in l]
        self.assertEqual(len(version), 1)
        self.assertIn("G3_RECORD_VERSION=%s\n" % version[0].split('=')[1].rstrip(';').strip(), common)
        for head in ('mx5g3start 1 ', 'mx5g3worker 1 ', '"mx5g3 %u '):
            self.assertIn(head, source)

    def test_install_leaves_a_record_with_its_uptimes_and_what_it_applied(self):
        # Survey 2026-11-25 ("rows still missing"): the boot in which INSTALL ran
        # restarts before any boot record. logs/install.log keeps, per INSTALL,
        # the uptime at its start and end and what it applied; bounded (4 KiB).
        (self.usb / 'bundle-default-mode').write_text('BETA\n')
        (self.usb / 'bundle-version').write_text('1.0.16\n')
        record = self.logs / 'install.log'
        result = self.menu('1\n0\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        lines = record.read_text().splitlines()
        self.assertEqual(len(lines), 2, lines)
        self.assertEqual(lines[0], '100.00 install_start boot=12345678 bundle=1.0.16 mode=BETA policy=persistent '
                                   'previous=none')
        self.assertRegex(lines[1], r'^100\.00 install_end boot=12345678 result=ok waa=no:\S+ g3_token=removed '
                                   r'bt=[01]$')
        self.assertIn(lines[1], result.stdout)
        # The stock side's source/resume lines at the INSTALL stop (common.sh
        # stock_resume_rows, covered in test_debug_export) go to the INSTALL output.
        self.assertIn('stock_resume.uptime=100.00\nstock_resume.status=no_log\n', result.stdout)
        # A second INSTALL names the installed version; the file stays bounded.
        record.write_text('x' * 5000 + '\n' + record.read_text())
        (self.root / 'proc/uptime').write_text('200.50 1.00\n')
        self.assertEqual(self.menu('1\n0\n').returncode, 0)
        text = record.read_text()
        self.assertLessEqual(len(text), 4096)
        self.assertTrue(text.endswith('\n') and text.splitlines()[-2].startswith(
            '200.50 install_start boot=12345678 bundle=1.0.16 mode=BETA policy=persistent previous=1.0.16'), text[-400:])
        self.assertTrue(text.splitlines()[-1].startswith('200.50 install_end '))

    def test_install_uses_bundle_mode_without_more_typed_commands(self):
        (self.usb / 'bundle-default-mode').write_text('SHADOW\n')
        result = self.menu('1\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('mode=SHADOW', (self.base / 'mx5dr.conf').read_text())
        self.assertIn('ONE-BOOT BEGIN', self.fixture.autostart.read_text())
        self.assertFalse(list(self.usb.glob('mx5dr-logs-*')))

    def test_menu_two_distinguishes_arming_boot_from_new_linux_boot(self):
        installed = self.menu('1\n')
        self.assertEqual(installed.returncode, 0, installed.stdout + installed.stderr)
        self.assertEqual((self.base / 'guard/armed-boot').read_text(), BOOT)
        # This host fixture stages files but cannot execute the ARM guard.
        (self.base / 'guard/arm').write_text(MANIFEST)
        before = self.menu('2\n0\n')
        self.assertIn('current_boot_id=' + BOOT.strip(), before.stdout)
        self.assertIn('startup_state=awaiting_linux_reboot', before.stdout)
        self.assertIn('one_boot=arm_present retained_bytes=0', before.stdout)
        self.assertIn('NO   GUARD awaiting_linux_reboot', before.stdout)
        self.assertIn('NO-GO', before.stdout)
        self.assertIn('startup_state=awaiting_linux_reboot',
                      (self.usb / 'startup-result.txt').read_text())
        (self.root / 'proc/sys/kernel/random/boot_id').write_text(
            BOOT.replace('12345678', '87654321'))
        after = self.menu('2\n0\n')
        self.assertIn('startup_state=new_linux_boot_arm_unconsumed', after.stdout)
        self.assertIn('wait GUARD not consumed yet', after.stdout)
        self.assertIn('one_boot=arm_present retained_bytes=0', after.stdout)
        self.assertFalse((self.base / 'guard/last-boot').exists())

    def test_install_failure_is_not_reported_as_success(self):
        (self.usb / 'libmx5dr.so').write_bytes(b'damaged')
        result = self.menu('1\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Truncated ELF header', result.stderr)
        self.assertEqual(self.fixture.autostart.read_bytes(),
                         self.fixture.original_autostart)

    def reboot_witness(self):
        # This witness only checks the explicit menu handoff. The reboot
        # helper and original BusyBox/PID 1 path have separate tests.
        (self.usb / 'reboot_cmu.sh').write_text(
            '#!/bin/sh\necho requested >> "$MX5DR_FIXTURE_ROOT/reboot.calls"\n')

    def test_install_returns_to_menu_and_reboot_requires_explicit_five(self):
        self.reboot_witness()
        result = self.menu('1\n5\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual((self.root / 'reboot.calls').read_text(), 'requested\n')
        self.assertIn('5 Reboot CMU', result.stdout)

    def test_eof_after_install_never_requests_reboot(self):
        self.reboot_witness()
        result = self.menu('1\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.root / 'reboot.calls').exists())

    def test_failed_reboot_request_is_reported(self):
        (self.usb / 'reboot_cmu.sh').write_text('#!/bin/sh\nexit 7\n')
        result = self.menu('5\n')
        self.assertEqual(result.returncode, 7, result.stdout + result.stderr)

    def test_status_checks_boot_boundary_and_saves_it_without_aa_connected(self):
        self.prepare_logs()
        receipt = self.usb / 'reboot-request.txt'
        receipt.write_text('schema=1\nboot_id=' + BOOT)
        result = self.menu('2\n0\n')
        self.assertIn('reboot_check=same_boot', result.stdout)
        report = self.usb / 'startup-result.txt'
        self.assertIn('reboot_check=same_boot', report.read_text())
        self.assertIn('NO   BOOT  same_boot', result.stdout)
        (self.root / 'proc/sys/kernel/random/boot_id').write_text(
            BOOT.replace('12345678', '87654321'))
        result = self.menu('2\n0\n')
        self.assertIn('reboot_check=new_boot_observed', result.stdout)
        self.assertIn('reboot_check=new_boot_observed', report.read_text())
        self.assertIn('ok   BOOT  new boot', result.stdout)
        # The verdict is also kept at the end of the saved startup report.
        self.assertIn('---- GO / NO-GO ----', report.read_text())
        self.assertIn('ok   BOOT  new boot', report.read_text())

    def test_verdict_is_the_last_thing_on_the_screen_after_menu_two(self):
        self.prepare_logs()
        result = self.menu('2\n0\n')
        self.assertEqual(result.stdout.count('Parked USB trial menu'), 1)
        out = result.stdout
        self.assertLess(out.index('---- GO / NO-GO ----'), out.index('0 Exit (1-8, 10, 12 as listed before)'))
        self.assertIn('Startup check saved', out[:out.index('---- GO / NO-GO ----')])
        for line in out[out.index('---- GO / NO-GO ----'):].splitlines():
            self.assertLessEqual(len(line), 40, line)

    def verdict(self, text, want=''):
        script = (self.usb / 'trial').read_text()
        start = script.index('startup_verdict() {')
        function = script[start:script.index('\n}\n', start) + 3]
        return subprocess.run(['sh', '-c', function + '\nstartup_verdict "$1"', 'sh', want], input=text,
                              text=True, capture_output=True, check=True).stdout

    def test_beta_verdict_shows_mode_enable_hook_fence_and_counts(self):
        go = self.verdict(self.BETA_GO, 'BETA').splitlines()
        self.assertEqual(go[-1], 'GO')
        for expect in ('ok   MODE  BETA', 'ok   BETA  armed', 'ok   HOOK  installed', 'ok   FENCE declined'):
            self.assertIn(expect, go)
        self.assertEqual(sum(l.startswith('ok   ') for l in go), 13)
        # Counted while the capture still runs (menu 2, and menu 3 before its finish).
        self.assertIn('BETA so far (capture still running):', go)
        self.assertIn(' engaged 0 times,', go)
        self.assertIn(' replaced 0 sends (rc!=0: 0),', go)
        self.assertIn(' speed overlay sends 0 (rc!=0: 0),', go)
        for line in go:
            self.assertLessEqual(len(line), 40, line)
        after = self.BETA_GO.replace('beta_engaged=0', 'beta_engaged=12').replace(
            'BETA so far (capture still running): engaged 0 times, replaced 0 sends (rc!=0: 0), '
            'speed overlay sends 0 (rc!=0: 0), hold 0, last state ARMED (enabled), scope current_boot',
            'BETA: engaged 12 times, replaced 3456 sends (rc!=0: 0), speed overlay sends 52345 '
            '(rc!=0: 1), hold 1, last state WITHDRAWN (budget_limit), scope previous_boot').replace(
            'beta_scope=current_boot', 'beta_scope=previous_boot')
        lines = self.verdict(after, 'BETA').splitlines()
        text = ' '.join(l.strip() for l in lines)
        self.assertIn('BETA: engaged 12 times, replaced 3456 sends (rc!=0: 0), speed overlay sends 52345 '
                      '(rc!=0: 1), hold 1, last state WITHDRAWN (budget_limit), scope previous_boot', text)
        # The speed overlay count is its own folded line; nothing is cut.
        self.assertIn(' speed overlay sends 52345 (rc!=0: 1),', lines)
        long_state = after.replace('WITHDRAWN (budget_limit)', 'SPEED_ENGAGED (speed_published)')
        lines = self.verdict(long_state, 'BETA').splitlines()
        self.assertIn(' last state SPEED_ENGAGED', ' '.join(lines))
        self.assertIn('(speed_published)', ' '.join(lines))
        self.assertIn('wait BETA  not started', lines)
        for line in lines:
            self.assertLessEqual(len(line), 40, line)

    def test_verdict_shows_poll_and_health_age(self):
        text = self.GO.replace('collector_poll_recent=observed window=8s',
                               'collector_poll_recent=observed window=8s poll_age_s=1') + \
            'health_recent=observed window=5s health_age_s=0\n'
        lines = self.verdict(text).splitlines()
        self.assertIn('ok   POLL  polling 1s ago', lines)
        self.assertIn('ok   HLTH  runtime 0s ago', lines)
        self.assertEqual(lines[-1], 'GO')
        stale = text.replace('collector_poll_recent=observed window=8s poll_age_s=1',
                             'collector_poll_recent=unavailable window=8s poll_age_s=12').replace(
            'health_recent=observed window=5s health_age_s=0', 'health_recent=unavailable window=5s health_age_s=none')
        lines = self.verdict(stale).splitlines()
        self.assertIn('wait POLL  last poll 12s ago', lines)
        self.assertIn('wait HLTH  no health yet', lines)
        self.assertEqual(lines[-1], 'WAIT 60 s, then run 2 again')

    def test_beta_verdict_prints_the_optional_no_fix_line(self):
        lines = self.verdict(self.BETA_GO + 'BETA NO_FIX: 3 state rows\n', 'BETA').splitlines()
        self.assertIn('BETA NO_FIX: 3 state rows', lines)
        self.assertEqual(lines[-1], 'GO')
        self.assertNotIn('BETA NO_FIX', self.verdict(self.BETA_GO, 'BETA'))

    def test_beta_verdict_failures_and_mode_mismatch(self):
        for old, new, expect in (
                ('beta_enable=armed', 'beta_enable=disabled:hook_not_installed', 'NO   BETA  disabled:hook_not_instal'),
                ('beta_enable=armed', 'beta_enable=none_observed', 'wait BETA  no state yet'),
                ('beta_hook=installed', 'beta_hook=not_installed', 'NO   HOOK  not_installed'),
                ('beta_session_fence=declined', 'beta_session_fence=missing', 'NO   FENCE missing')):
            lines = self.verdict(self.BETA_GO.replace(old, new), 'BETA').splitlines()
            self.assertIn(expect, lines)
        # A BETA USB must not pass a SHADOW installation, nor the reverse.
        lines = self.verdict(self.GO, 'BETA').splitlines()
        self.assertIn('NO   MODE  SHADOW not BETA', lines)
        self.assertEqual(lines[-1], 'NO-GO')
        lines = self.verdict(self.BETA_GO, 'SHADOW').splitlines()
        self.assertIn('NO   MODE  BETA not SHADOW', lines)
        self.assertEqual(self.verdict(self.GO, 'SHADOW').splitlines()[-1], 'GO')

    def test_beta_bundle_menu_names_the_mode_and_installs_it_with_one_key(self):
        (self.usb / 'bundle-default-mode').write_text('BETA\n')
        result = self.menu('1\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('This USB installs mode BETA: BETA = SHADOW capture', result.stdout)
        # BETA is the persistent v1.0 product: one key installs it for every boot.
        self.assertIn('1 Install or re-enable BETA, every boot', result.stdout)
        self.assertNotIn('for the next boot', result.stdout)
        self.assertIn('Installed BETA persistent: the guard starts it on every CMU boot.', result.stdout)
        self.assertIn('policy=persistent', (self.base / 'installed.txt').read_text())
        self.assertIn('mode=BETA', (self.base / 'mx5dr.conf').read_text())
        for name in ('normal.trial', 'wcp.trial'):
            self.assertIn('libmx5dr-vimtap.so', (self.base / 'guard' / name).read_text())
        status = self.menu('2\n0\n')
        self.assertIn('bundle_mode=BETA', status.stdout)
        self.assertIn('bundle_mode=BETA', (self.usb / 'startup-result.txt').read_text())

    def test_shadow_bundle_menu_says_location_is_never_replaced(self):
        (self.usb / 'bundle-default-mode').write_text('SHADOW\n')
        result = self.menu('0\n')
        self.assertIn('This USB installs mode SHADOW: SHADOW = capture only; LOCATION is never replaced',
                      result.stdout)
        self.assertIn('1 Install SHADOW for the next boot', result.stdout)

    GO = ('reboot_check=new_boot_observed (boot ID comparison)\n'
          'runtime_disable_next_start=absent\n'
          'one_boot=consumed_this_boot retained_bytes=1275 trace_cap_bytes=1\n'
          'guard_arm=absent guard_armed_boot=different startup_state=guard_committed_after_new_boot\n'
          'config_mode=SHADOW\n'
          'service_jciAAPA=running pid=812 uid=0 stack_soft_bytes=131072 package_preload=yes\n'
          'service_jciLDS=running pid=813 uid=0 stack_soft_bytes=131072 package_preload=yes\n'
          'service_jciVBS=running pid=814 uid=0 stack_soft_bytes=131072 package_preload=yes\n'
          'collector_poll_recent=observed window=8s\n')

    BETA_GO = (GO.replace('config_mode=SHADOW', 'config_mode=BETA') +
               'beta_requested=true beta_scope=current_boot records_only_not_phone_acceptance\n'
               'beta_boot_enabled=true beta_boot_reason=adapter_opt_in beta_hook=installed beta_install=ok '
               'beta_session_fence=declined beta_session_hooks=declined_third_party_interposer\n'
               'beta_enable=armed beta_last_state=ARMED beta_last_reason=enabled\n'
               'beta_engaged=0 beta_replaced_sends=0 beta_replaced_result_nonzero=0 beta_hold_set=0 '
               'beta_withdrawals=0 beta_last_withdraw_reason=none\n'
               'beta_speed_engaged=0 beta_speed_overlay_sends=0 beta_speed_overlay_result_nonzero=0\n'
               'beta_counts=so_far capture_end_record=not_observed\n'
               'BETA so far (capture still running): engaged 0 times, replaced 0 sends (rc!=0: 0), '
               'speed overlay sends 0 (rc!=0: 0), hold 0, last state ARMED (enabled), scope current_boot\n')

    def test_verdict_go_wait_and_no_go(self):
        go = self.verdict(self.GO).splitlines()
        self.assertEqual(go[0], '---- GO / NO-GO ----')
        self.assertEqual(go[-1], 'GO')
        self.assertEqual(sum(l.startswith('ok   ') for l in go), 10)
        wait = self.verdict(self.GO.replace(
            'service_jciAAPA=running pid=812 uid=0 stack_soft_bytes=131072 package_preload=yes',
            'service_jciAAPA=not_running')).splitlines()
        self.assertIn('wait AAPA  not running', wait)
        self.assertEqual(wait[-1], 'WAIT 60 s, then run 2 again')
        wait = self.verdict(self.GO.replace('retained_bytes=1275', 'retained_bytes=0').replace(
            'collector_poll_recent=observed', 'collector_poll_recent=none')).splitlines()
        self.assertIn('wait DATA  0 bytes', wait)
        self.assertIn('wait POLL  none', wait)
        # A definite failure wins over a pending item.
        mixed = self.verdict(self.GO.replace('package_preload=yes', 'package_preload=no', 1).replace(
            'collector_poll_recent=observed', 'collector_poll_recent=none')).splitlines()
        self.assertIn('NO   AAPA  preload no', mixed)
        self.assertEqual(mixed[-1], 'NO-GO')
        for text, expect in (('reboot_check=same_boot\n', 'NO   BOOT  same_boot'),
                             (self.GO.replace('config_mode=SHADOW', 'config_mode=OFF'), 'NO   MODE  OFF'),
                             (self.GO.replace('guard_committed_after_new_boot', 'invalid_arm_marker'),
                              'NO   GUARD invalid_arm_marker'),
                             (self.GO.replace('absent', 'present'), 'NO   STOP  present')):
            result = self.verdict(text).splitlines()
            self.assertIn(expect, result)
            self.assertEqual(result[-1], 'NO-GO')
        empty = self.verdict('').splitlines()
        self.assertEqual(empty[-1], 'NO-GO')
        self.assertEqual(sum(l.startswith('NO ') for l in empty), 9)

    def test_beta_bundle_after_removal_says_stock_or_reboot_pending(self):
        # After menu 4 the persistent policy is gone and the mode is OFF.
        removed = self.BETA_GO.replace('config_mode=BETA', 'config_mode=OFF')
        # Still loaded in this boot (AAPA preloads the library): reboot first.
        pending = self.verdict(removed, 'BETA').splitlines()
        self.assertIn('wait BOOT  reboot pending', pending)
        self.assertEqual(pending[-1], 'WAIT choose 5, then run 2 again')
        self.assertFalse([l for l in pending if l.startswith('NO')])
        # After the reboot nothing is preloaded: one clear stock line.
        gone = self.verdict(removed.replace('package_preload=yes', 'package_preload=no'), 'BETA').splitlines()
        self.assertIn('ok   BOOT  stock this boot', gone)
        self.assertEqual(gone[-1], 'STOCK')
        self.assertFalse([l for l in gone if l.startswith('NO')])
        # A SHADOW bundle with the mode missing stays a failure.
        shadow = self.verdict(self.GO.replace('config_mode=SHADOW', 'config_mode=OFF'), 'SHADOW').splitlines()
        self.assertEqual(shadow[-1], 'NO-GO')
        # A BETA bundle that is still persistent is judged as before.
        still = self.verdict(removed + 'guard_policy=persistent\n', 'BETA').splitlines()
        self.assertEqual(still[-1], 'NO-GO')

    def test_invalid_reboot_receipt_does_not_claim_a_new_boot(self):
        self.prepare_logs()
        (self.usb / 'reboot-request.txt').write_text('boot_id=broken\n')
        result = self.menu('2\n0\n')
        self.assertIn('reboot_check=unavailable', result.stdout)
        self.assertNotIn('reboot_check=new_boot_observed', result.stdout)

    def test_status_report_write_error_is_not_reported_as_saved(self):
        import resource
        import signal
        self.prepare_logs()
        report = self.usb / 'startup-result.txt'
        report.write_text('previous parked check\n')

        def disallow_file_growth():
            # A real kernel write error, including when this test runs as root.
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (0, 0))

        result = self.menu('2\n0\n', preexec_fn=disallow_file_growth)
        self.assertIn('Startup check could not be saved', result.stdout)
        self.assertNotIn('Startup check saved:', result.stdout)
        self.assertEqual(report.read_text(), 'previous parked check\n')
        self.assertFalse(list(self.usb.glob('startup-result.??????')))

    def test_status_is_read_only_and_failure_remains_visible(self):
        self.prepare_logs()
        before = self.fixture.autostart.read_bytes()
        result = self.menu('2\n0\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('capture_active=unavailable', result.stdout)
        self.assertFalse((self.logs / 'capture.stop').exists())
        self.assertEqual(self.fixture.autostart.read_bytes(), before)
        self.assertFalse(list(self.usb.glob('mx5dr-logs-*')))

    def test_finish_exports_to_the_launching_usb_and_records_outcome(self):
        self.prepare_logs()
        self.assertTrue((self.root / 'proc/mounts').is_symlink())
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.assert_export()
        self.assertIn('finish_exit=0', report)
        self.assertIn('export_exit=0', report)
        self.assertTrue((self.logs / 'capture.stop').is_dir())

    # ---- v1.0.5: delete exported journals (validation/PRUNE_EXPORTED_LOGS_2026-11-03.md) ----
    def journals(self):
        # trace.3.jsonl and trace.N.jsonl.gz: a closed trace file taken out of the ring and the
        # archives made of earlier ones (validation/LOG_RETENTION_10H_2026-11-13.md).
        names = ('trace.0.jsonl', 'trace.1.jsonl', 'collector.0.jsonl', 'collector.1.jsonl', 'pimu.0.jsonl',
                 'trace.3.jsonl', 'trace.4.jsonl.gz', 'trace.12.jsonl.gz')
        for name in names[1:]:
            (self.logs / name).write_text(name + ' rows\n')
        kept = {'g3-heading.v1': 'heading\n', 'g3-last-start': 'token\n', 'wheel-scale.v1': 'scale\n'}
        for name, text in kept.items():
            (self.logs / name).write_text(text)
        return names, kept

    def prune(self, archive):
        return subprocess.run(['sh', str(self.usb / 'prune_logs.sh'), str(archive)],
                              text=True, capture_output=True, env=self.env, cwd=self.root, timeout=20)

    def test_finish_deletes_only_the_exported_journals(self):
        self.prepare_logs()
        names, kept = self.journals()
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.assert_export()
        self.assertIn('prune=done files=8', report)
        self.assertIn('prune_exit=0', report)
        self.assertIn('prune=done', result.stdout)
        archive, = list(self.usb.glob('mx5dr-logs-*.tar')) + list(self.usb.glob('mx5dr-logs-*.tar.gz'))
        with tarfile.open(archive) as tar:
            exported = {m.name.rsplit('/', 1)[-1] for m in tar.getmembers() if '/mx5-aa-dr/logs/' in m.name}
        for name in names:
            self.assertIn(name, exported)
            self.assertFalse((self.logs / name).exists(), name)
        for name, text in kept.items():
            self.assertEqual((self.logs / name).read_text(), text)
        self.assertTrue((self.logs / 'capture.done').exists())
        self.assertTrue((self.base / 'installed.txt').exists())
        self.assertTrue((self.base / 'guard').is_dir())

    def test_unacknowledged_finish_keeps_every_journal(self):
        self.prepare_logs(acknowledged=False)
        names, _ = self.journals()
        result = self.menu('3\n')
        report = self.assert_export()
        self.assertIn('prune=skipped', report)
        self.assertIn('prune_exit=skipped', report)
        for name in names:
            self.assertTrue((self.logs / name).exists(), name)

    def exported_without_prune(self):
        self.prepare_logs(acknowledged=False)
        names, _ = self.journals()
        self.menu('3\n')
        archive, = list(self.usb.glob('mx5dr-logs-*.tar')) + list(self.usb.glob('mx5dr-logs-*.tar.gz'))
        (self.logs / 'capture.done').write_text(BOOT)
        return names, archive

    def assert_nothing_deleted(self, result, names, why):
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn(why, result.stderr)
        self.assertIn('nothing deleted', result.stderr)
        for name in names:
            self.assertTrue((self.logs / name).exists(), name)

    def test_prune_refuses_a_checksum_mismatch(self):
        names, archive = self.exported_without_prune()
        sums = archive.with_suffix('.tar.sha256')
        sums.write_text('0' * 64 + sums.read_text()[64:])
        self.assert_nothing_deleted(self.prune(archive), names, 'checksum does not match')

    def test_prune_refuses_a_journal_that_changed_after_export(self):
        names, archive = self.exported_without_prune()
        with open(self.logs / 'collector.0.jsonl', 'a') as grown:
            grown.write('row written after the export\n')
        self.assert_nothing_deleted(self.prune(archive), names, 'not in the archive with its current size')

    def test_prune_refuses_a_journal_missing_from_the_archive(self):
        names, archive = self.exported_without_prune()
        (self.logs / 'pimu.1.jsonl').write_text('new journal\n')
        self.assert_nothing_deleted(self.prune(archive), names, 'pimu.1.jsonl is not in the archive')

    def test_prune_refuses_a_running_collector_or_another_boot(self):
        names, archive = self.exported_without_prune()
        (self.logs / 'collector.pid').write_text('266\n')
        self.assert_nothing_deleted(self.prune(archive), names, 'Collector PID marker present')
        (self.logs / 'collector.pid').unlink()
        (self.logs / 'capture.done').write_text('87654321-1234-1234-1234-123456789abc\n')
        self.assert_nothing_deleted(self.prune(archive), names, 'not from this boot')
        (self.logs / 'capture.done').unlink()
        self.assert_nothing_deleted(self.prune(archive), names, 'No capture freeze acknowledgement')

    def test_prune_refuses_an_archive_inside_persistent_storage(self):
        names, archive = self.exported_without_prune()
        inside = self.base / 'backups' / archive.name
        shutil.copy(archive, inside)
        shutil.copy(archive.with_suffix('.tar.sha256'), inside.with_suffix('.tar.sha256'))
        self.assert_nothing_deleted(self.prune(inside), names, 'inside persistent storage')

    def test_regular_mount_table_remains_compatible(self):
        mounts_alias = self.root / 'proc/mounts'
        mounts_alias.unlink()
        mounts_alias.write_bytes(self.mounts.read_bytes())
        self.prepare_logs()
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('export_exit=0', self.assert_export())

    def test_finish_saves_startup_diagnostics_in_usb_report(self):
        self.prepare_logs()
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.assert_export()
        self.assertIn('diagnostics_scope=current_recovery_boot', report)
        self.assertIn('diagnostic_schema=1', report)
        self.assertIn('diagnostics_exit=', report)

    def test_finish_reports_step_uptimes(self):
        # SAVE LOGS of 2026-11-24 took 113 s in this menu; the split per step was read from file
        # times. Each step's start uptime (and the end) is now one line of the menu's output.
        self.prepare_logs()
        (self.root / 'proc').mkdir(exist_ok=True)
        (self.root / 'proc/uptime').write_text('3679.42 100.00\n')
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r'(?m)^step_uptimes diagnostics=3679\.42 status=3679\.42 finish=3679\.42 '
                                        r'export=3679\.42 prune=3679\.42 end=3679\.42$')
        self.assertEqual(result.stdout.count('step_uptimes '), 1)

    def test_diagnostic_failure_preserves_partial_facts_and_raw_export(self):
        self.prepare_logs()
        # Authored failure endpoint tests only menu error propagation, not the
        # real helper's collection. A partial diagnostic cannot veto export.
        (self.usb / 'startup_diagnostics.sh').write_text(
            '#!/bin/sh\nprintf "diagnostic_schema=1\\npartial_fact=retained\\n"\necho fixture-helper-secret >&2\nexit 7\n')
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.assert_export()
        self.assertIn('partial_fact=retained', report)
        self.assertIn('diagnostics_exit=7', report)
        self.assertNotIn('fixture-helper-secret', report)
        self.assertIn('finish_exit=0', report)
        self.assertIn('export_exit=0', report)

    def test_missing_diagnostic_helper_still_exports_retained_logs(self):
        self.prepare_logs()
        helper = self.usb / 'startup_diagnostics.sh'
        if helper.exists():
            helper.unlink()
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.assert_export()
        self.assertRegex(report, r'diagnostics_exit=[1-9][0-9]*')
        self.assertIn('export_exit=0', report)

    def test_diagnostic_snapshot_precedes_capture_stop(self):
        self.prepare_logs()
        # An authored endpoint witnesses ordering around the real finish helper.
        (self.usb / 'startup_diagnostics.sh').write_text(
            '#!/bin/sh\n'
            'if [ -d "$MX5DR_FIXTURE_ROOT/data_persist/mx5-aa-dr/logs/capture.stop" ]; '
            'then echo snapshot=after_stop; else echo snapshot=before_stop; fi\n')
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.assert_export()
        self.assertIn('snapshot=before_stop', report)
        self.assertNotIn('snapshot=after_stop', report)
        self.assertTrue((self.logs / 'capture.stop').is_dir())

    def test_status_failure_does_not_block_finish_and_export(self):
        self.prepare_logs()
        result = self.menu('2\n3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assert_export()

    def previous_boot_retrieval(self, acknowledged):
        self.prepare_logs(acknowledged=acknowledged)
        rows = [dict(kind='boot', boot_id=BOOT.strip(), mono_ns=1000000000, mode=4),
                dict(kind='position', mono_ns=99000000000, mode=1),
                dict(kind='motion_batch', schema=1, epoch=1, events=[[1, 1, 99000000000, 1, 0, 0, 0, 0, 1, 0]])]
        payload = ''.join(json.dumps(row, separators=(',', ':')) + '\n' for row in rows).encode()
        (self.logs / 'trace.0.jsonl').write_bytes(payload)
        (self.base / 'guard/last-boot').write_text(BOOT)
        (self.root / 'proc/sys/kernel/random/boot_id').write_text(BOOT.replace('12345678', '87654321'))
        (self.root / 'proc/uptime').write_text('2.00 1.00\n')
        before = self.fixture.autostart.read_bytes()
        # No menu2/arm/install command is issued on return; AA occupied the
        # single USB port during the authored previous-boot recording.
        result = self.menu('3\n')
        # This boot is not the guard's (guard/last-boot names the recorded one), so it started
        # no collector: with the collector's lock free nothing writes the logs and the finish
        # has nothing to freeze (wireless round 8 S2; before, it waited for an acknowledgement
        # that could not come and the save was reported as unconfirmed). The export is
        # complete; nothing is deleted, because no freeze of this boot was acknowledged.
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = (self.usb / 'trial-result.txt').read_text()
        self.assertIn('status_scope=current_boot', report)
        self.assertIn('export_scope=all_retained_boots', report)
        self.assertIn('retained_runtime_last_boot=previous_boot boot_id=' + BOOT.strip(), report)
        self.assertIn('position_records=1 motion_batches=1', report)
        self.assertIn('status_exit=1', report)
        self.assertIn('This boot started no AA DR collector', report)
        self.assertIn('finish_exit=0', report)
        self.assertIn('export_exit=0', report)
        self.assertIn('nothing deleted', report)
        self.assertIn('prune_exit=1', report)
        self.assertIn('Current status is not a verdict on the retained trial', result.stdout)
        archive, = list(self.usb.glob('mx5dr-logs-*.tar')) + list(self.usb.glob('mx5dr-logs-*.tar.gz'))
        self.assertEqual(Path(str(archive) + '.sha256').read_text().split()[0],
                         hashlib.sha256(archive.read_bytes()).hexdigest())
        with tarfile.open(archive) as tar:
            member, = [m for m in tar.getmembers()
                       if m.name.endswith('/mx5-aa-dr/logs/trace.0.jsonl')]
            self.assertEqual(tar.extractfile(member).read(), payload)
        self.assertEqual((self.logs / 'trace.0.jsonl').read_bytes(), payload)
        self.assertFalse((self.base / 'guard/arm').exists())
        self.assertEqual(self.fixture.autostart.read_bytes(), before)

    def test_single_port_reboot_return_exports_without_previous_ack(self):
        self.previous_boot_retrieval(acknowledged=False)

    def test_single_port_reboot_return_exports_without_accepting_old_ack(self):
        self.previous_boot_retrieval(acknowledged=True)

    def test_unconfirmed_finish_still_exports_and_retains_failure(self):
        self.prepare_logs(acknowledged=False)
        result = self.menu('3\n')
        self.assertNotEqual(result.returncode, 0)
        report = self.assert_export()
        self.assertIn('finish_exit=1', report)
        self.assertIn('export_exit=0', report)
        self.assertIn('Freeze not confirmed', report)

    def test_missing_usb_mount_does_not_freeze_or_fill_cmu_tmp(self):
        self.prepare_logs()
        self.mounts.write_text('rootfs / rootfs rw 0 0\n')
        result = self.menu('3\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('mounted USB', result.stdout + result.stderr)
        self.assertFalse((self.logs / 'capture.stop').exists())
        self.assertFalse(list(self.usb.glob('mx5dr-logs-*')))

    def test_hidden_usb_mount_does_not_stop_capture(self):
        self.prepare_logs()
        self.mounts.write_text(
            f'/dev/sdb1 {self.usb} vfat rw 0 0\n'
            f'tmpfs {self.usb} tmpfs rw 0 0\n')
        result = self.menu('3\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('mounted USB', result.stdout + result.stderr)
        self.assertFalse((self.logs / 'capture.stop').exists())

    def test_other_mount_does_not_make_the_launching_usb_mounted(self):
        self.prepare_logs()
        for row in (f'/dev/sda1 {self.usb.parent}/sda1 vfat rw 0 0\n',
                    f'/dev/sdb1 {self.usb}/nested vfat rw 0 0\n',
                    f'/dev/mmcblk0p1 {self.usb} ext4 rw 0 0\n'):
            with self.subTest(mount=row):
                self.mounts.write_text(row)
                result = self.menu('3\n')
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('mounted USB', result.stdout + result.stderr)
                self.assertFalse((self.logs / 'capture.stop').exists())
                self.assertFalse(list(self.usb.glob('mx5dr-logs-*')))

    def test_missing_mount_table_does_not_freeze_or_export(self):
        self.prepare_logs()
        self.mounts.unlink()  # The real /proc/mounts alias is now dangling.
        result = self.menu('3\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.logs / 'capture.stop').exists())
        self.assertFalse(list(self.usb.glob('mx5dr-logs-*')))

    def test_kernel_alias_exception_does_not_allow_a_symlink_usb_report(self):
        self.prepare_logs()
        sentinel = self.root / 'untouched-report'
        sentinel.write_bytes(b'preserve original report target\n')
        (self.usb / 'trial-result.txt').symlink_to(sentinel)
        result = self.menu('3\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Not a regular non-symlink file: ' + str(self.usb / 'trial-result.txt'),
                      result.stderr)
        self.assertEqual(sentinel.read_bytes(), b'preserve original report target\n')

    def test_export_after_remove_preserves_raw_logs_without_reinstall_or_rearm(self):
        self.prepare_logs(acknowledged=False)
        removed = self.menu('4\n')
        self.assertEqual(removed.returncode, 0, removed.stdout + removed.stderr)
        self.assertIn('mode=OFF', (self.base / 'mx5dr.conf').read_text())
        before = {path: path.read_bytes() for path in
                  (self.fixture.autostart, self.fixture.sm,
                   self.root / 'jci/sm/sm_WCP.conf', self.base / 'mx5dr.conf')}
        result = self.menu('3\n')  # No install, arm or diagnostic command.
        self.assertNotEqual(result.returncode, 0)  # Current-boot finish unproved.
        self.assertIn('export_exit=0', result.stdout)
        report = self.assert_export()
        self.assertIn('status_exit=1', report)
        self.assertIn('finish_exit=1', report)
        self.assertIn('export_scope=all_retained_boots', report)
        archive, = list(self.usb.glob('mx5dr-logs-*.tar')) + list(self.usb.glob('mx5dr-logs-*.tar.gz'))
        with tarfile.open(archive) as tar:
            member, = [m for m in tar.getmembers()
                       if m.name.endswith('/mx5-aa-dr/mx5dr.conf')]
            self.assertEqual(tar.extractfile(member).read(),
                             before[self.base / 'mx5dr.conf'])
        for path, contents in before.items():
            self.assertEqual(path.read_bytes(), contents)
        self.assertFalse((self.base / 'guard/arm').exists())
        self.assertFalse((self.base / 'pending').exists())
        self.assertFalse((self.base / 'installed.txt').exists())

    def test_export_failure_is_visible_and_logged(self):
        self.prepare_logs()
        # Simulate an export I/O failure, not a missing optional input. Missing
        # config is now valid evidence that the expanded archive must retain.
        (self.usb / 'export_logs.sh').write_text(
            '#!/bin/sh\necho "Export failed: authored I/O failure" >&2\nexit 1\n')
        result = self.menu('3\n')
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue((self.usb / 'trial-result.txt').is_file())
        report = (self.usb / 'trial-result.txt').read_text()
        self.assertIn('finish_exit=0', report)
        self.assertIn('export_exit=1', report)
        self.assertIn('Export failed', report)

    def test_remove_keeps_original_settings_and_logs(self):
        self.prepare_logs()
        result = self.menu('4\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.fixture.autostart.read_bytes(),
                         self.fixture.original_autostart)
        self.assertTrue((self.logs / 'trace.0.jsonl').exists())


GZIP_HELPER = Path(os.environ['MX5DR_TEST_GZIP_OVERRIDE']) if os.environ.get('MX5DR_TEST_GZIP_OVERRIDE') else Path(os.environ.get('MX5DR_TEST_BUILD', Path(__file__).resolve().parents[2] / 'build')) / 'test_collector'


@unittest.skipUnless(GZIP_HELPER.exists(), 'host collector (gzip helper) not built')
class CompressedExportTests(TrialMenuTests):
    """v1.0.6 (validation/LOG_COMPRESSION_2026-11-04.md): one gzip stream for the
    export, collector gzip archives exported and pruned, bundle-identical
    binaries recorded by checksum only, undecodable OEM gzip tails skipped.
    Inherits every TrialMenuTests case, now run on the compressed path."""
    def setUp(self):
        super().setUp()
        self.env['MX5DR_TEST_GZIP_HELPER'] = str(GZIP_HELPER)

    def archive(self):
        archive, = self.usb.glob('mx5dr-logs-*.tar.gz')
        return archive

    def members(self, archive):
        with tarfile.open(archive, 'r:gz') as tar:
            return {m.name: (tar.extractfile(m).read() if m.isfile() else None) for m in tar.getmembers()}

    def exported_without_prune(self):
        self.prepare_logs(acknowledged=False)
        names, _ = self.journals()
        self.menu('3\n')
        archive = self.archive()
        (self.logs / 'capture.done').write_text(BOOT)
        return names, archive

    def test_prune_refuses_a_checksum_mismatch(self):
        names, archive = self.exported_without_prune()
        sums = Path(str(archive) + '.sha256')
        sums.write_text('0' * 64 + sums.read_text()[64:])
        self.assert_nothing_deleted(self.prune(archive), names, 'checksum does not match')

    def test_prune_refuses_an_archive_inside_persistent_storage(self):
        names, archive = self.exported_without_prune()
        inside = self.base / 'backups' / archive.name
        shutil.copy(archive, inside)
        shutil.copy(str(archive) + '.sha256', str(inside) + '.sha256')
        self.assert_nothing_deleted(self.prune(inside), names, 'inside persistent storage')

    def test_compressed_export_carries_archives_and_prune_deletes_them(self):
        self.prepare_logs()
        names, kept = self.journals()
        archived = {'collector.2.jsonl.gz': gzip.compress(b'{"row":2}\n'),
                    'collector.17.jsonl.gz': gzip.compress(b'{"row":17}\n')}
        for name, data in archived.items():
            (self.logs / name).write_bytes(data)
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.assert_export()
        self.assertIn('prune=done files=10', report)
        members = self.members(self.archive())
        logs = {k.rsplit('/', 1)[-1]: v for k, v in members.items() if '/mx5-aa-dr/logs/' in k}
        for name, data in archived.items():
            self.assertEqual(logs[name], data)
            self.assertFalse((self.logs / name).exists(), name)
        for name in names:
            self.assertIn(name, logs)
            self.assertFalse((self.logs / name).exists(), name)
        for name, text in kept.items():
            self.assertEqual((self.logs / name).read_text(), text)
        collection, = [v for k, v in members.items() if k.endswith('/collection.txt')]
        self.assertIn(b'archive_compression=gzip', collection)

    def test_prune_refuses_an_archive_that_does_not_decompress(self):
        names, archive = self.exported_without_prune()
        data = archive.read_bytes()[:-40]
        archive.write_bytes(data)
        Path(str(archive) + '.sha256').write_text(hashlib.sha256(data).hexdigest() + '  ' + archive.name + '\n')
        self.assert_nothing_deleted(self.prune(archive), names, 'does not decompress')

    def test_bundle_identical_binaries_are_recorded_not_archived(self):
        self.prepare_logs()
        installed = [p for p in (self.base / 'libmx5dr.so', self.base / 'guard/mx5dr-guard',
                                 self.base / 'tools/mx5dr-sha256', self.base / 'mx5dr-collector') if p.is_file()]
        self.assertTrue(installed)
        changed = installed[0]
        changed.write_bytes(changed.read_bytes() + b'changed')
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assert_export()
        members = self.members(self.archive())
        names = {k.split('/mx5-aa-dr/', 1)[-1] for k in members if '/mx5-aa-dr/' in k}
        collection, = [v for k, v in members.items() if k.endswith('/collection.txt')]
        self.assertIn(changed.relative_to(self.base).as_posix(), names)
        for path in installed[1:]:
            rel = path.relative_to(self.base).as_posix()
            self.assertNotIn(rel, names)
            self.assertIn(('installation.%s=bundle_copy_not_archived sha256:%s' %
                           (rel, hashlib.sha256(path.read_bytes()).hexdigest())).encode(), collection)
        self.assertIn(b'installation=tree_except_bundle_copies', collection)

    def test_large_oem_gzip_log_is_listed_not_tail_copied(self):
        self.prepare_logs()
        errors = self.root / 'data_persist/log/error_logs'
        errors.mkdir(parents=True, exist_ok=True)
        (errors / 'log_0001.tar.gz').write_bytes(os.urandom(200000))
        (errors / 'log_0002.tar.gz').write_bytes(gzip.compress(b'small'))
        (errors / 'log').write_text('plain text log\n')
        result = self.menu('3\n')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assert_export()
        members = self.members(self.archive())
        collection, = [v for k, v in members.items() if k.endswith('/collection.txt')]
        self.assertIn(b'oem_logs.errors.log_0001.tar.gz=compressed_not_captured source_bytes=200000', collection)
        self.assertFalse([k for k in members if k.endswith('log_0001.tar.gz.txt')])
        self.assertTrue([k for k in members if k.endswith('log_0002.tar.gz.txt')])
        self.assertTrue([k for k in members if k.endswith('errors/log.txt')])


if __name__ == '__main__':
    unittest.main()
