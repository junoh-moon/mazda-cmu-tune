"""Wireless evidence boundaries alongside legacy synthetic-install tests."""
import fcntl
import os
import subprocess
import tarfile
import unittest

import test_debug_export
import test_purge


class WirelessEvidence(unittest.TestCase):
    def fixture(self, cls):
        fixture = cls()
        self.addCleanup(fixture.doCleanups)
        fixture.setUp()
        return fixture

    def test_export_names_and_credential_bytes(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        private = f.base.parent / 'waa'
        private.mkdir(mode=0o700)
        secret = b'04b29257ce26cf170f4493ac5dd65912'
        (private / 'credentials').write_bytes(b'Mazda-AA-fixture\n' + secret + b'\n')
        (private / 'launch.log').write_text('receipt refused\n')
        for directory in (f.base / 'backups' / 'old', f.base / 'waa'):
            directory.mkdir()
            (directory / 'credentials').write_bytes(secret)
        (f.base / 'backups/old/autostart.before').write_bytes(secret)
        shim = f.root / 'tmp/waa'
        shim.mkdir(parents=True)
        (shim / 'log').write_bytes(b'first public row\n' + secret + b'\nlast public row\n')
        cancel = f.root / 'cancel'
        cancel.write_text('#!/bin/sh\nrm "$MX5DR_GUARD_ROOT/data_persist/mx5-aa-dr/guard/waa-arm" && echo waa_cancel=revoked\n')
        cancel.chmod(0o700)
        f.env['MX5DR_FIXTURE_GUARD'] = str(cancel)
        (f.base / 'guard/waa-arm').write_bytes(b'pending')
        (f.base / 'guard/waa-last').write_bytes(b'decision')
        startup = b'boot=a1234567-0123-4321-aaaa-bbbbbbbbbbbb launching\nfailed=storage_open errno=21\n'
        (f.base / 'guard/waa-startup').write_bytes(startup)
        private.chmod(0o2700)
        with f.archive(f.run_export()) as tar:
            for member in tar.getmembers():
                self.assertNotIn(member.name.rsplit('/', 1)[-1], ('credentials', 'waa-last', 'waa-arm'))
                if member.isfile():
                    self.assertNotIn(secret, tar.extractfile(member).read(), member.name)
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/launch.log')).read(), b'receipt refused\n')
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/shim-log')).read(),
                             b'first public row\nlast public row\n')
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/decision-last.txt')).read(), b'decision')
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/decision-startup.txt')).read(), startup)

    def test_prelog_evidence_export_with_damaged_private_member(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        (state / 'state.bad').mkdir()
        key = b'distinct-private-key-for-export-check'
        (state / 'credentials').write_bytes(b'private-network\n' + key + b'\n')
        startup = f.base / 'guard/waa-startup'
        record = b'boot=a1234567-0123-4321-aaaa-bbbbbbbbbbbb launching\nfailed=storage_open errno=21\n'
        for data in (record, key):
            startup.write_bytes(data)
            existing = set(f.dest.glob('*.partial'))
            self.assertNotEqual(f.run_export().returncode, 0)
            archive, = set(f.dest.glob('*.partial')) - existing
            with tarfile.open(archive) as tar:
                files = {m.name: tar.extractfile(m).read() for m in tar if m.isfile()}
            self.assertTrue(all(key not in body for body in files.values()))
            self.assertEqual([body for name, body in files.items()
                              if name.endswith('/wireless/decision-startup.txt')],
                             [record] if data == record else [])

    def test_timeout_preserves_files_and_withholds_verified_name(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        (state / 'daemon.log').write_text('still running\n')
        f.env['MX5DR_FIXTURE_STOP_WAIT'] = '0'
        with (state / 'lock').open('w') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            result = f.run_export()
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(list(f.dest.glob('*.tar')))
        self.assertFalse((state / 'export.verified').exists())
        partial, = f.dest.glob('*.tar.partial')
        with tarfile.open(partial) as tar:
            self.assertIn(b'waa_stop=timeout alive=daemon',
                          tar.extractfile(f.member(tar, 'wireless-stop.txt')).read())
        self.assertTrue((state / 'daemon.stop').exists())
        self.assertEqual((state / 'daemon.log').read_text(), 'still running\n')

    def test_startup_reason_survives_unreadable_credentials(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        (state / 'credentials').mkdir()
        (f.base / 'guard/waa-startup').write_text(
            'boot=a1234567-0123-4321-aaaa-bbbbbbbbbbbb launching\nfailed=snapshot_start errno=21\n')
        self.assertNotEqual(f.run_export().returncode, 0)
        partial, = f.dest.glob('*.partial')
        with tarfile.open(partial) as tar:
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/startup-stage.txt')).read(),
                             b'snapshot_start\n')

    def test_final_archive_rename_failure_cannot_authorize_reclamation(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        (state / 'daemon.log.1').write_bytes(b'sealed evidence')
        commands = f.root / 'commands'
        commands.mkdir()
        mv = commands / 'mv'
        mv.write_text('#!/bin/sh\ncase "$1" in *.tar.partial) exit 1;; esac\nexec /bin/mv "$@"\n')
        mv.chmod(0o755)
        f.env['PATH'] = str(commands) + os.pathsep + os.environ['PATH']
        self.assertNotEqual(f.run_export().returncode, 0)
        self.assertFalse(list(f.dest.glob('*.tar')))
        self.assertFalse((state / 'export.verified').exists())
        self.assertEqual((state / 'daemon.log.1').read_bytes(), b'sealed evidence')

    def test_verified_purge_rechecks_bytes_and_processes(self):
        f = self.fixture(test_purge.PurgeTests)
        f.install_and_uninstall('--mode=SHADOW')
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        log = state / 'daemon.log'
        log.write_bytes(b'original')
        startup = f.base / 'guard/waa-startup'
        startup.write_text('boot=a1234567-0123-4321-aaaa-bbbbbbbbbbbb launching\n')
        r = subprocess.run(['sh', f.usb / 'export_logs.sh', f.usb], env=f.env,
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        saved_startup = startup.read_bytes()
        startup.write_bytes(saved_startup + b'failed=snapshot_start errno=21\n')
        self.assertNotEqual(f.purge().returncode, 0)
        startup.write_bytes(saved_startup)
        log.write_bytes(b'mutated!')
        self.assertNotEqual(f.purge().returncode, 0)
        log.write_bytes(b'original')
        proc = f.process(412, cmdline='/jci/bds/bds\0-configFilePath\0/data_persist/waa/other.xml\0')
        self.assertNotEqual(f.purge().returncode, 0)
        (proc / 'cmdline').write_bytes(b'/jci/bds/bds\0')
        archive, = f.usb.glob('*.tar')
        saved = archive.read_bytes()
        archive.write_bytes(saved + b'x')
        self.assertNotEqual(f.purge().returncode, 0)
        archive.write_bytes(saved)
        r = f.purge()
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertFalse(state.exists())
        self.assertFalse(f.base.exists())
        self.assertTrue((f.root / 'data_persist/oem-aa-mod/libpatch.conf').is_file())

    def base_stick(self, stick, base):
        """codex18: a base stick carries the recovery pins, not the wireless
        helpers; the wireless-prepared install has them in tools (0644)."""
        self.assertTrue((stick / 'waa-recovery.sha256').is_file())
        for name in ('stop_waa.sh', 'waa_export.sh'):
            (stick / name).rename(base / 'tools' / name)
            (base / 'tools' / name).chmod(0o644)
        for d in (base, base / 'tools'):
            d.chmod(0o755)

    def test_base_stick_save_logs_uses_the_pinned_installed_helpers(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        self.base_stick(f.fixture.bundle, f.base)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        (state / 'daemon.log').write_text('evidence\n')
        r = f.run_export()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('wireless_export=verified', r.stdout)
        self.assertTrue((state / 'export.verified').exists())
        # A daemon holding its lock: timeout, partial only, no verified receipt.
        (state / 'export.verified').unlink()
        f.env['MX5DR_FIXTURE_STOP_WAIT'] = '0'
        with (state / 'lock').open('w') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            r = f.run_export()
        self.assertNotEqual(r.returncode, 0)
        self.assertFalse((state / 'export.verified').exists())
        partial, = f.dest.glob('*.tar.partial')
        with tarfile.open(partial) as tar:
            self.assertIn(b'waa_stop=timeout', tar.extractfile(f.member(tar, 'wireless-stop.txt')).read())
        # Installed helper of another revision: refused before any archive.
        exporter = f.base / 'tools/waa_export.sh'
        exporter.write_bytes(exporter.read_bytes() + b'\n# another release\n')
        archives = set(f.dest.glob('*.tar*'))
        r = f.run_export()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('Use the matching wireless trial USB stick', r.stderr)
        self.assertEqual(set(f.dest.glob('*.tar*')), archives)
        self.assertFalse((state / 'export.verified').exists())

    def test_refused_export_leaves_existing_staging_directories_alone(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        self.base_stick(f.fixture.bundle, f.base)
        (f.base.parent / 'waa').mkdir(mode=0o700)
        (f.base / 'tools/waa_export.sh').write_text('# different release\n')
        existing = f.dest / 'mx5dr-diagnostics-existing'
        existing.mkdir()
        result = f.run_export()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Cannot verify the export helper', result.stderr)
        self.assertEqual(list(f.dest.glob('mx5dr-diagnostics-*')), [existing])

    def test_base_stick_purge_resolves_the_pinned_verifier(self):
        f = self.fixture(test_purge.PurgeTests)
        f.install_and_uninstall('--mode=SHADOW')
        (f.base / 'tools').mkdir(exist_ok=True)
        self.base_stick(f.usb, f.base)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        (state / 'daemon.log').write_bytes(b'capture')
        r = subprocess.run(['sh', f.usb / 'export_logs.sh', f.usb], env=f.env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        exporter = f.base / 'tools/waa_export.sh'
        good = exporter.read_bytes()
        exporter.write_bytes(good + b'\n# another release\n')
        r = f.purge()
        self.assertNotEqual(r.returncode, 0, r.stdout)
        self.assertIn('matching wireless trial USB stick', r.stdout + r.stderr)
        self.assertEqual((state / 'daemon.log').read_bytes(), b'capture')
        exporter.write_bytes(good)
        r = f.purge()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertFalse(state.exists())
        self.assertFalse(f.base.exists())

    def test_purge_requires_export_for_private_sibling(self):
        f = self.fixture(test_purge.PurgeTests)
        f.install_and_uninstall('--mode=SHADOW')
        sibling = f.base.parent / 'waa'
        sibling.mkdir(mode=0o700)
        (sibling / 'daemon.log').write_bytes(b'capture')
        r = f.purge()
        self.assertNotEqual(r.returncode, 0, r.stdout)
        self.assertTrue(f.base.exists())
        self.assertEqual((sibling / 'daemon.log').read_bytes(), b'capture')


if __name__ == '__main__':
    unittest.main()
