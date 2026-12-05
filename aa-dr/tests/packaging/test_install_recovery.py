"""Interrupted installation and removal (power loss) recover with number menus.

v1.0 stable (validation/V1_STABLE_AUDIT_2026-10-18.md risk 6): a power cut
during menu 1 left the install lock and/or the pending transaction marker,
and only menu 6 (which refuses while owned blocks exist) could reclaim the
lock. Menu 4 now reclaims a lock no live run owns (proof: it holds the kernel
mount lock every installer holds while its lock directory exists) and then
removes the package as usual; menu 1 succeeds afterwards.

Power loss is simulated by SIGKILL (no exit trap, no cleanup) injected before
every top-level statement of install.sh and uninstall.sh in a copy of the
script. Host shells (dash, and BusyBox ash when present) on synthetic
fixtures (SYNTHETIC, NOT OEM); the stock BusyBox emulation covers the CMU
shell separately. SIGKILL keeps every completed write, so this does not model
lost unsynced data; the atomic rename properties are what it exercises.
"""
import fcntl
import os
from pathlib import Path
import re
import shutil
import subprocess
import unittest

import test_synthetic_install

SHELLS = [['sh']] + ([['busybox', 'sh']] if shutil.which('busybox') else [])
CLOSERS = ('fi', 'done', 'esac', 'else', 'elif', 'then', 'do', '}', ';;', ')')


def kill_points(text):
    """Line indexes before which a top-level `kill -KILL $$` is valid."""
    lines = text.split('\n')
    points = []
    delimiter = None
    for i, line in enumerate(lines):
        # A script written by cat is data here. Inject only into the installer.
        if delimiter is not None:
            if line == delimiter:
                delimiter = None
            continue
        heredoc = re.match(r'''^\s*cat\s+<<\s*(['"]?)(\w+)\1\s*$''', line)
        if heredoc:
            delimiter = heredoc.group(2)
        if i == 0 or not line or line[0] in ' \t#':
            continue
        if line.split()[0] in CLOSERS:
            continue
        previous = lines[i - 1].rstrip()
        if previous.endswith(('\\', '|', '&&', '||')):
            continue
        points.append(i)
    return points


class InstallRecoveryTests(unittest.TestCase):
    def setUp(self):
        self.fixture = test_synthetic_install.SyntheticPackagingTests()
        self.addCleanup(self.fixture.doCleanups)
        self.fixture.setUp()
        self.root = self.fixture.root
        self.bundle = self.fixture.bundle
        (self.root / 'tmp').mkdir(exist_ok=True)
        self.base = self.root / 'data_persist/mx5-aa-dr'
        self.lock = self.root / 'data_persist/.mx5dr-install-lock'
        self.env = dict(os.environ, MX5DR_FIXTURE_ROOT=str(self.root), MX5DR_FIXTURE_MOUNT_LOCK='1')
        self.install_text = (self.bundle / 'install.sh').read_text()
        self.uninstall_text = (self.bundle / 'uninstall.sh').read_text()

    def script(self, name, *args, shell=('sh',), env=None):
        return subprocess.run(list(shell) + [str(self.bundle / name), *args], env=env or self.env,
                              capture_output=True, text=True, timeout=60)

    def killed_copy(self, name, text, index):
        lines = text.split('\n')
        lines.insert(index, 'kill -KILL $$')
        path = self.bundle / name
        path.write_text('\n'.join(lines))
        if subprocess.run(['sh', '-n', str(path)], capture_output=True).returncode != 0:
            return False
        return True

    def restore(self):
        (self.bundle / 'install.sh').write_text(self.install_text)
        (self.bundle / 'uninstall.sh').write_text(self.uninstall_text)

    def assert_stock_configs(self, context):
        self.assertEqual(self.fixture.sm.read_bytes(), self.fixture.original, context)
        self.assertEqual(self.fixture.wcp.read_bytes(), self.fixture.original_wcp, context)

    def reset_root(self):
        """Back to a never-installed CMU (stock files as before)."""
        shutil.rmtree(self.base, ignore_errors=True)
        if self.lock.exists():
            shutil.rmtree(self.lock)
        self.fixture.autostart.write_bytes(self.fixture.original_autostart)
        for path in list((self.root / 'usr/bin').glob('autostart.mx5dr-*')) + \
                list((self.root / 'jci/sm').glob('*.mx5dr-remove.*')):
            path.unlink()

    def test_install_killed_at_every_stage_recovers_with_menu_four_then_one(self):
        points = kill_points(self.install_text)
        self.assertGreater(len(points), 100)
        for shell in SHELLS:
            stages = 0
            # Every stage under the host sh; every fourth under BusyBox ash.
            for index in (points if shell == ['sh'] else points[::4]):
                context = '%s kill before install.sh line %d: %s' % (
                    shell[-1], index + 1, self.install_text.split('\n')[index][:60])
                with self.subTest(context=context):
                    self.reset_root()
                    if not self.killed_copy('install.sh', self.install_text, index):
                        continue
                    killed = self.script('install.sh', '--mode=BETA', shell=shell)
                    self.assertEqual(killed.returncode, -9, context + killed.stderr)
                    stages += 1
                    self.restore()
                    # Stock service configs are never edited by an install;
                    # autostart is either the original or the complete new one.
                    self.assert_stock_configs(context)
                    autostart = self.fixture.autostart.read_bytes()
                    self.assertTrue(autostart == self.fixture.original_autostart or
                                    b'MX5DR ONE-BOOT BEGIN' in autostart, context)
                    self.assertFalse((self.base / 'guard/persist').exists(), context)
                    # Menu 1 straight away either works or names menu 4.
                    retry = self.script('install.sh', '--mode=BETA', shell=shell)
                    if retry.returncode != 0:
                        self.assertTrue('choose 4, then 1 again' in retry.stderr, context + retry.stderr)
                        self.assertEqual(self.fixture.autostart.read_bytes(), autostart, context)
                    removed = self.script('uninstall.sh', shell=shell)
                    self.assertEqual(removed.returncode, 0, context + removed.stderr + removed.stdout)
                    self.assertEqual(self.fixture.autostart.read_bytes(), self.fixture.original_autostart, context)
                    self.assert_stock_configs(context)
                    self.assertFalse(self.lock.exists(), context)
                    self.assertFalse((self.base / 'pending').exists(), context)
                    installed = self.script('install.sh', '--mode=BETA', shell=shell)
                    self.assertEqual(installed.returncode, 0, context + installed.stderr)
                    self.assertTrue((self.base / 'installed.txt').exists(), context)
                    self.assertEqual((self.base / 'bt-off').read_bytes(), b'off\n', context)
                    self.assertFalse((self.base / 'g3-garage-off').exists(), context)
                    self.assertFalse(self.lock.exists(), context)
                    self.assertIn(b'MX5DR ONE-BOOT BEGIN', self.fixture.autostart.read_bytes(), context)
                    self.assert_stock_configs(context)
            self.assertGreater(stages, 100 if shell == ['sh'] else 25, shell)

    def test_uninstall_killed_at_every_stage_recovers_with_menu_four(self):
        points = kill_points(self.uninstall_text)
        for shell in SHELLS:
            stages = 0
            for index in points:
                context = '%s kill before uninstall.sh line %d: %s' % (
                    shell[-1], index + 1, self.uninstall_text.split('\n')[index][:60])
                with self.subTest(context=context):
                    self.reset_root()
                    self.assertEqual(self.script('install.sh', '--mode=BETA', shell=shell).returncode, 0)
                    (self.base / 'diag').write_text('on\n')
                    if not self.killed_copy('uninstall.sh', self.uninstall_text, index):
                        continue
                    killed = self.script('uninstall.sh', shell=shell)
                    self.assertEqual(killed.returncode, -9, context + killed.stderr)
                    stages += 1
                    self.restore()
                    self.assert_stock_configs(context)
                    removed = self.script('uninstall.sh', shell=shell)
                    self.assertEqual(removed.returncode, 0, context + removed.stderr + removed.stdout)
                    self.assertEqual(self.fixture.autostart.read_bytes(), self.fixture.original_autostart, context)
                    self.assertFalse(self.lock.exists(), context)
                    for name in ('bt-off', 'g3-garage-off', 'diag'):
                        self.assertFalse((self.base / name).exists(), context)
                    self.assertEqual(self.script('install.sh', '--mode=BETA', shell=shell).returncode, 0, context)
            self.assertGreater(stages, 15, shell)

    def test_remove_clears_radio_trial_at_installed_marker(self):
        self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)
        persist = self.root / 'data_persist'
        record = persist / 'waa/radio-arm'
        retired = persist / 'waa/radio-arm-retired'
        staged = persist / 'waa/.radio-arm.new'
        want = persist / 'cmu-tune/radio/want'
        boot = self.root / 'proc/sys/kernel/random/boot_id'
        boot.parent.mkdir(parents=True, exist_ok=True)
        boot.write_text('0123abcd-0000-4000-8000-000000000001\n')
        for path in (record, retired, staged, want):
            path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            path.write_text('trial evidence\n')
        # Lose power at the final sync, after both the installed marker and the trial files are gone.
        lines = self.uninstall_text.splitlines()
        marker = next(i for i, line in enumerate(lines) if line.startswith('    rm -f "$persist/waa/radio-arm"'))
        cut = next(i for i in range(marker + 1, len(lines)) if lines[i] == 'sync')
        self.assertTrue(self.killed_copy('uninstall.sh', self.uninstall_text, cut + 1))
        removed = self.script('uninstall.sh')
        self.assertEqual(removed.returncode, -9, removed.stderr)
        self.assertFalse((self.base / 'installed.txt').exists())
        for path in (record, retired, staged, want):
            self.assertFalse(path.exists(), f'{path.name} survived the removal commit')

    def test_aborted_remove_keeps_the_installed_radio_trial(self):
        self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)
        persist = self.root / 'data_persist'
        files = (persist / 'waa/radio-arm', persist / 'waa/radio-arm-retired',
                 persist / 'cmu-tune/radio/want')
        for path in files:
            path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            path.write_text('trial evidence\n')
        guard = '[ "$(hash "$ROOT/usr/bin/autostart")" = "$autostart_before" ]'
        self.assertIn(guard, self.uninstall_text)
        script = self.uninstall_text.replace(guard, 'false', 1)
        (self.bundle / 'uninstall.sh').write_text(script)
        result = self.script('uninstall.sh')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('Concurrent autostart edit', result.stderr + result.stdout)
        self.assertTrue((self.base / 'installed.txt').exists())
        for path in files:
            self.assertTrue(path.exists(), f'aborted REMOVE erased {path.name}')
            self.assertEqual(path.read_text(), 'trial evidence\n')

    def test_remove_unlink_failure_preserves_trial_or_requires_recovery(self):
        common = '. "$HERE/common.sh"\n'
        hook = """
rm() {
    for target do
        [ "$target" = "$FAIL_REMOVE_PATH" ] || continue
        # Stock BusyBox under QEMU: rm -f a_directory a_file exits 1 and removes a_file.
        for path do
            case "$path" in -f|"$FAIL_REMOVE_PATH") ;; *) command rm -f "$path";; esac
        done
        return 1
    done
    command rm "$@"
}
"""
        self.assertIn(common, self.uninstall_text)
        persist = self.root / 'data_persist'
        installed = self.base / 'installed.txt'
        record = persist / 'waa/radio-arm'
        files = (record, persist / 'waa/radio-arm-retired', persist / 'cmu-tune/radio/want')
        for fail_path in (installed, record):
            with self.subTest(unlink=fail_path.name):
                self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)
                for path in files:
                    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
                    path.write_text('trial evidence\n')
                (self.bundle / 'uninstall.sh').write_text(self.uninstall_text.replace(common, common + hook, 1))
                removed = self.script('uninstall.sh', env=dict(self.env, FAIL_REMOVE_PATH=str(fail_path)))
                self.restore()
                self.assertNotEqual(removed.returncode, 0)
                if fail_path == installed:
                    self.assertTrue(installed.exists())
                    for path in files:
                        self.assertTrue(path.exists(), f'failed REMOVE commit erased {path.name}')
                else:
                    self.assertFalse(installed.exists())
                    self.assertTrue(record.exists(), 'the injected cleanup failure did not leave a stale trial')
                    install = self.script('install.sh', '--mode=BETA')
                    self.assertNotEqual(install.returncode, 0, 'INSTALL accepted a failed trial cleanup')
                    self.assertIn('choose 4, then 1 again', install.stderr)
                self.assertEqual(self.script('uninstall.sh').returncode, 0)
                for path in files:
                    self.assertFalse(path.exists(), f'{path.name} survived recovery')

    def test_interrupted_remove_cannot_reinstall_stale_radio_trial(self):
        self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)
        record = self.root / 'data_persist/waa/radio-arm'
        record.parent.mkdir(mode=0o700, exist_ok=True)
        record.write_text('trial evidence\n')
        retired = record.with_name('radio-arm-retired')
        retired.write_text('gen=3 arm=n1 why=stall\n')
        # Cut after unlinking the installed marker but before unlinking the
        # decision, regardless of whether the shell uses the same rm call.
        hook = """
rm() {
    for target do
        [ "$target" = "$BASE/installed.txt" ] || continue
        while [ "$1" != "$target" ]; do
            case "$1" in -*) ;; *) command rm -f "$1";; esac
            shift
        done
        command rm -f "$target" && kill -KILL $$
    done
    command rm "$@"
}
"""
        common = '. "$HERE/common.sh"\n'
        self.assertIn(common, self.uninstall_text)
        (self.bundle / 'uninstall.sh').write_text(self.uninstall_text.replace(common, common + hook, 1))
        removed = self.script('uninstall.sh')
        self.assertEqual(removed.returncode, -9, removed.stderr)
        self.assertFalse((self.base / 'installed.txt').exists())
        self.assertTrue(record.exists(), "the cut occurred after trial cleanup")
        self.restore()
        install = self.script('install.sh', '--mode=BETA')
        self.assertNotEqual(install.returncode, 0, 'INSTALL accepted the interrupted REMOVE')
        self.assertIn('choose 4, then 1 again', install.stderr)
        self.assertEqual((self.base / 'pending').read_text(), 'remove: wireless trial cleanup\n')
        # car/touch.sh dispatches these exact two calls on interrupted INSTALL.
        repair = dict(self.env, MX5DR_REPAIR='1')
        recovered = self.script('uninstall.sh', env=repair)
        self.assertEqual(recovered.returncode, 0, recovered.stderr)
        self.assertFalse((self.base / 'pending').exists())
        self.assertEqual(self.script('install.sh', '--mode=BETA', env=repair).returncode, 0)
        self.assertFalse(retired.exists(), 'touch INSTALL repair retained the interrupted REMOVE retirement')
        self.assertFalse(record.exists(), 'touch INSTALL repair retained the interrupted REMOVE trial')

    def leave_lock(self, pid=True):
        self.lock.mkdir()
        if pid:
            (self.lock / 'pid').write_text('4242\n')

    def test_menu_four_reclaims_an_empty_or_pid_only_lock_and_pending(self):
        for pid in (False, True):
            with self.subTest(pid=pid):
                self.reset_root()
                self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)
                self.leave_lock(pid)
                (self.base / 'pending').write_text('persistent install: baseline configs and autostart\n')
                blocked = self.script('install.sh', '--mode=BETA')
                self.assertNotEqual(blocked.returncode, 0)
                self.assertIn('Install lock present', blocked.stderr)
                self.assertIn('choose 4, then 1 again', blocked.stderr)
                removed = self.script('uninstall.sh')
                self.assertEqual(removed.returncode, 0, removed.stderr)
                self.assertIn('Removed an install lock left by an interrupted run.', removed.stdout)
                self.assertIn('Recovered an interrupted run', removed.stdout)
                self.assertFalse(self.lock.exists())
                self.assertFalse((self.base / 'pending').exists())
                self.assertEqual(self.fixture.autostart.read_bytes(), self.fixture.original_autostart)
                self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)

    def test_pending_alone_names_menu_four(self):
        self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)
        (self.base / 'pending').write_text('persistent install: baseline configs and autostart\n')
        blocked = self.script('install.sh', '--mode=BETA')
        self.assertNotEqual(blocked.returncode, 0)
        self.assertIn('Incomplete transaction (an earlier install was interrupted): choose 4, then 1 again', blocked.stderr)
        self.assertEqual(self.script('uninstall.sh').returncode, 0)
        self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)

    def test_lock_of_a_live_run_is_never_reclaimed(self):
        # The live run holds the kernel mount lock: menu 4 stops before any
        # change (autostart keeps the installed blocks, the lock stays).
        self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)
        installed = self.fixture.autostart.read_bytes()
        self.leave_lock()
        mount_lock = self.root / 'tmp/.mx5dr-mount.lock'
        mount_lock.touch()
        with open(mount_lock, 'rb') as held:
            fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
            removed = self.script('uninstall.sh')
        self.assertNotEqual(removed.returncode, 0)
        self.assertIn('Another installer or USB export is active', removed.stderr)
        self.assertTrue((self.lock / 'pid').exists())
        self.assertEqual(self.fixture.autostart.read_bytes(), installed)

    def test_lock_without_proof_or_with_foreign_entries_is_refused(self):
        self.assertEqual(self.script('install.sh', '--mode=BETA').returncode, 0)
        installed = self.fixture.autostart.read_bytes()
        self.leave_lock()
        # A fixture without the kernel lock hook cannot prove the owner gone.
        env = dict(self.env)
        del env['MX5DR_FIXTURE_MOUNT_LOCK']
        removed = self.script('uninstall.sh', env=env)
        self.assertNotEqual(removed.returncode, 0)
        self.assertIn('owner cannot be checked', removed.stderr)
        self.assertTrue((self.lock / 'pid').exists())
        self.assertEqual(self.fixture.autostart.read_bytes(), installed)
        for extra in ('other', '..hidden', '.x'):
            with self.subTest(extra=extra):
                (self.lock / extra).write_text('not ours\n')
                removed = self.script('uninstall.sh')
                self.assertNotEqual(removed.returncode, 0)
                self.assertIn('Install lock holds unexpected entries; nothing changed', removed.stderr)
                self.assertTrue((self.lock / extra).exists())
                self.assertEqual(self.fixture.autostart.read_bytes(), installed)
                (self.lock / extra).unlink()
        (self.lock / 'pid').unlink()
        (self.lock / 'pid').mkdir()
        removed = self.script('uninstall.sh')
        self.assertNotEqual(removed.returncode, 0)
        self.assertIn('unexpected entries', removed.stderr)
        (self.lock / 'pid').rmdir()
        self.lock.rmdir()
        self.lock.symlink_to(self.root / 'tmp')
        removed = self.script('uninstall.sh')
        self.assertNotEqual(removed.returncode, 0)
        self.assertIn('Install lock is not a directory', removed.stderr)
        self.assertEqual(self.fixture.autostart.read_bytes(), installed)
        self.assertTrue((self.root / 'tmp').is_dir())


if __name__ == '__main__':
    unittest.main()
