"""Stock ash process and receipt predicates, inside a disposable PRoot."""
import errno
import fcntl
import hashlib
import os
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'gates'))
import emu

PACK = emu.REPO / 'packaging'
TRIAL = '/tmp/mx5dr-trial-Ab123z/sm.conf'
XML = '/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml'
# What the processes call themselves on the car (owner's exported process
# listings: "{[SM]MainThread} /jci/sm/sm -f ...", "{BdsMainThread} /jci/bds/bds
# ..."); the original-SM VM measured "[SM]MainThread" and "bds". Never "sm".
COMM = {'/jci/sm/sm': '[SM]MainThread', '/jci/bds/bds': 'BdsMainThread'}
BOOT = 'a1234567-0123-4321-aaaa-bbbbbbbbbbbb'


class Handoff(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        from unittest.mock import patch
        with patch.dict(os.environ, MX5DR_GATE_WORK=cls.temp.name):
            try:
                stock, proot, qemu, _ = emu.environment()
            except SystemExit as error:
                if error.code == emu.SKIP:
                    raise unittest.SkipTest('Stock ARM replica inputs unavailable')
                raise
        cls.r = emu.Replica(Path(cls.temp.name), 'handoff', stock, proot, qemu)
        cls.r.build(PACK)
        cls.addClassCleanup(cls.temp.cleanup)
        cls.addClassCleanup(cls.r.log.close)

    def setUp(self):
        self.state = self.r.base.parent / 'waa'
        self.guard = self.r.base / 'guard'
        for path in (self.state, self.r.base, self.r.root / 'tmp/mx5dr-waa-once',
                     self.r.root / 'proc/266', self.r.root / 'proc/311'):
            if path.is_dir():
                shutil.rmtree(path)
        self.state.mkdir(mode=0o700)
        self.guard.mkdir(parents=True)
        for name in ('ap/ap.sh', 'waa-daemon'):
            path = self.r.base / 'waa' / name
            path.parent.mkdir(parents=True, exist_ok=True)
            # The stock log keeper of a refused start (waa-daemon --oem-keep)
            # leaves its own mark; the real one runs until a stop marker.
            path.write_text('#!/bin/sh\n[ "$*" != --oem-keep ] || { echo "$WAA_STATE" > /tmp/kept; exit 3; }\n'
                            'echo started > /tmp/launched\n')
            path.chmod(0o700)
        (self.r.root / 'tmp/launched').unlink(missing_ok=True)
        (self.r.root / 'tmp/kept').unlink(missing_ok=True)
        (self.r.root / 'proc/sys/kernel/random/boot_id').write_text(BOOT + '\n')
        self.receipt = self.guard / 'waa-last'
        self.receipt.write_text(f'mx5dr-waa-v1\nboot_id={BOOT}\nrequested=yes\ncommitted=yes\nreason=ok\ntrial={TRIAL}\n')
        (self.guard / 'last-boot').write_text(BOOT + '\n')
        (self.guard / 'lock').touch()
        (self.guard / 'persist').touch()
        (self.guard / 'waa-prepare').write_text('mx5dr-waa-prepare-v1\nprepared=yes\nreason=ok\n')
        (self.guard / 'persist-state').write_text(
            'mx5dr-persist-state-v2\n' + 'unused\n' * 6 + f'attempt_boot={BOOT}\nattempt_reports=fixture\n'
            + f'attempt_trial={TRIAL}\nconfirmed_boot=none\nprevious=none\nhealthy_previous=no\ntripped=no\n')
        guard = self.guard / 'mx5dr-guard'
        guard.write_text("#!/bin/sh\n[ \"$1\" != waa-cancel ] || { echo waa_cancel=absent; exit; }\n[ \"$1\" = status ] && printf '%s\\n' verify=ok persist=enabled "
                         "selected_this_boot=yes last_decision=none waa_state=ok waa_inputs=ok waa_this_boot=yes:ok\n")
        for file in self.guard.iterdir():
            file.chmod(0o600)
        guard.chmod(0o700)
        self.argv(266, '/jci/sm/sm', '-f', TRIAL, '-e', '/tmp/smevents.txt')
        self.argv(311, '/jci/bds/bds', '-interface', 'dbus', '-configFilePath', XML)

    def argv(self, pid, *args, exe=None, comm=None):
        proc = self.r.root / 'proc' / str(pid)
        proc.mkdir(exist_ok=True)
        (proc / 'exe').unlink(missing_ok=True)
        (proc / 'exe').symlink_to(exe or args[0])
        (proc / 'comm').write_text((comm or COMM.get(exe or args[0], Path(args[0]).name)) + '\n')
        (proc / 'cmdline').write_bytes(b'\0'.join(arg.encode() for arg in args) + b'\0')

    def run_launch(self):
        # Use the worker entry to bound the negative test and join it in this guest.
        return self.r.sh('sh /tmp/mnt/sda1/start_waa.sh --worker ' + TRIAL, 'handoff')[0]

    def test_stop_waits_for_daemon_lock(self):
        script = """state=/data_persist/waa
( exec 7>>"$state/lock"; flock 7 || exit; touch /tmp/ready
  while [ ! -f "$state/daemon.stop" ]; do sleep 1; done
  sleep 1; echo frozen > "$state/daemon.log"
  printf 'waa-snapshot-v1 boot=%s\\nevent=exit\\n[end]\\n' "$(cat /proc/sys/kernel/random/boot_id)" > "$state/volatile.snap" ) &
child=$!
while [ ! -f /tmp/ready ]; do sleep 1; done
sh /tmp/mnt/sda1/stop_waa.sh
rc=$?
cat "$state/daemon.log"
kill "$child" 2>/dev/null || :
wait "$child" || :
exit "$rc"
"""
        rc, screen = self.r.sh(script, 'freeze')
        self.assertEqual(rc, 0, screen)
        self.assertIn('waa_stop=stopped', screen)
        self.assertIn('frozen', screen)

    def test_stop_rejects_missing_exit_snapshot_from_current_session(self):
        (self.state / 'state').write_text(BOOT + ' 0 0 0 0 boot 0 0\n')
        (self.state / 'daemon.stop').mkdir()
        rc, screen = self.r.sh('sh /tmp/mnt/sda1/stop_waa.sh', 'unacknowledged earlier exit')
        self.assertNotEqual(rc, 0)
        self.assertIn('alive=exit_evidence_unconfirmed', screen)
        self.assertTrue((self.state / 'daemon.stop').is_dir())

    def test_stalled_launcher_still_leaves_a_stop_fence(self):
        sleeper = self.r.root / 'test-bin/sleep'
        sleeper.write_text('#!/bin/sh\nexit 0\n')
        sleeper.chmod(0o700)
        self.addCleanup(sleeper.unlink)
        with (self.state / 'launch.lock').open('w') as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            rc, screen = self.r.sh('sh /tmp/mnt/sda1/stop_waa.sh', 'stalled launcher')
        self.assertNotEqual(rc, 0, screen)
        self.assertIn('waa_stop=timeout alive=launcher', screen)
        self.assertTrue((self.state / 'daemon.stop').is_file())

    def test_finish_timeout_retains_active_logs(self):
        logs = self.r.base / 'logs'
        logs.mkdir()
        (logs / 'capture.done').write_text(BOOT + '\n')
        (self.state / 'daemon.log').write_text('active\n')
        sleeper = self.r.root / 'test-bin/sleep'
        sleeper.write_text('#!/bin/sh\nexit 0\n')
        sleeper.chmod(0o700)
        self.addCleanup(sleeper.unlink)
        with (self.state / 'lock').open('w') as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            rc, screen = self.r.sh('sh /tmp/mnt/sda1/finish_capture.sh', 'wireless timeout')
        self.assertNotEqual(rc, 0, screen)
        self.assertIn('waa_stop=timeout alive=daemon', screen)
        self.assertTrue((self.state / 'daemon.stop').is_file())
        self.assertEqual((self.state / 'daemon.log').read_text(), 'active\n')

    def test_wrong_receipt_owner(self):
        stat = self.r.root / 'test-bin/stat'
        stat.write_text('#!/bin/sh\ncase "$*" in "-c %u "*/guard/waa-last) echo 1001;; '
                        '*) exec /bin/busybox stat "$@";; esac\n')
        stat.chmod(0o700)
        self.addCleanup(stat.unlink)
        self.run_launch()
        self.assertIn('not started: waa-last', (self.state / 'launch.log').read_text())
        self.assertFalse((self.r.root / 'tmp/launched').exists())

    def test_export_waits_for_fake_daemon(self):
        build = os.environ.get('MX5DR_ARM_BUILD')
        if not build:
            self.skipTest('Set MX5DR_ARM_BUILD to supply the candidate ARM checksum helper')
        usb = self.r.root / 'tmp/mnt/sda1'
        shutil.copy2(Path(build) / 'mx5dr-sha256', usb / 'mx5dr-sha256')
        script = r"""
state=/data_persist/waa
( exec 7>>"$state/lock"; flock 7 || exit; touch /tmp/fake-running
  while [ ! -f "$state/daemon.stop" ]; do sleep 1; done
  cat /tmp/video-rows > "$state/daemon.log"
  printf 'waa-snapshot-v1 boot=%s\nevent=exit\n[end]\n' "$(cat /proc/sys/kernel/random/boot_id)" > "$state/volatile.snap"
) &
child=$!
while [ ! -e /tmp/fake-running ]; do sleep 1; done
sh /tmp/mnt/sda1/export_logs.sh /tmp/mnt/sda1
rc=$?
kill "$child" 2>/dev/null || :
wait "$child" || :
exit "$rc"
"""
        self.argv(311, '/jci/bds/bds', '-interface', 'dbus', '--extra', 'fixture-private-argument')
        video = (b'161500 video lag=150000/204/987/3021/4567/13/1/1500/1499o\n'
                 b'161500 video_gap sid=1 at=130070 ms=1000 lag=3021o\n'
                 b'161500 video_worst sid=1 at=130000 in=2 out=2 kib=10 lag=12o\n')
        (self.r.root / 'tmp/video-rows').write_bytes(video)
        rc, screen = self.r.sh(script, 'export joins fake daemon')
        self.assertEqual(rc, 0, screen)
        archive, = usb.glob('*.tar')
        with tarfile.open(archive) as tar:
            member, = [m for m in tar if m.name.endswith('/wireless/daemon.log')]
            self.assertEqual(tar.extractfile(member).read(), video)
            # SM and bds argv found by exe although comm is "[SM]MainThread" / "BdsMainThread"
            argv = {m.name.rsplit('/', 1)[-1]: tar.extractfile(m).read() for m in tar if m.name.endswith('.argv')}
            self.assertEqual(sorted(argv), ['bds-311.argv', 'sm-266.argv'])
            self.assertEqual(argv['sm-266.argv'], b'sm=trial\n')
            self.assertEqual(argv['bds-311.argv'], b'bds=unknown\n')
        self.assertTrue((self.state / 'export.verified').is_file())

    def test_positive(self):
        self.state.chmod(0o2700)
        self.run_launch()
        log = self.state / 'launch.log'
        self.assertTrue((self.r.root / 'tmp/launched').exists(), log.read_text() if log.exists() else '')

    def test_processes_are_found_by_executable_not_comm(self):
        """VM finding (vm/onoff-20261119): the real SM is "[SM]MainThread".
        Any comm works when the exe link and argv match; a process that only
        calls itself sm/bds, a kernel thread and an unreadable exe are not
        the OEM process; a replaced (deleted) binary refuses."""
        sleeper = self.r.root / 'test-bin/sleep'   # the 90 s wait of the refusing cases, without waiting
        sleeper.write_text('#!/bin/sh\nexit 0\n')
        sleeper.chmod(0o700)
        self.addCleanup(sleeper.unlink)
        for name, change, launched in (
                ('car comm', lambda: None, True),
                ('vm comm', lambda: self.argv(311, '/jci/bds/bds', '-interface', 'dbus', '-configFilePath', XML, comm='bds'), True),
                ('odd comm', lambda: self.argv(266, '/jci/sm/sm', '-f', TRIAL, '-e', '/tmp/smevents.txt', comm='x'), True),
                ('kernel thread', lambda: (self.r.root / 'proc/2').mkdir(exist_ok=True), True),
                # the stock SM's / bds's fork child before its exec: same exe and argv (car boot 109)
                ('sm fork child', lambda: self.argv(400, '/jci/sm/sm', '-f', TRIAL, '-e', '/tmp/smevents.txt'), True),
                ('bds fork child', lambda: self.argv(400, '/jci/bds/bds', '-interface', 'dbus', '-configFilePath', XML), True),
                ('second sm with other argv', lambda: self.argv(400, '/jci/sm/sm', '-f', '/jci/sm/sm.conf'), False),
                ('impostor named sm', lambda: self.argv(400, '/jci/sm/sm', '-f', '/jci/sm/sm.conf', exe='/bin/busybox', comm='sm'), True),
                ('sm only by comm', lambda: self.argv(266, '/jci/sm/sm', '-f', TRIAL, '-e', '/tmp/smevents.txt', exe='/bin/busybox', comm='sm'), False),
                ('replaced sm', lambda: self.argv(266, '/jci/sm/sm', '-f', TRIAL, '-e', '/tmp/smevents.txt', exe='/jci/sm/sm (deleted)'), False)):
            with self.subTest(case=name):
                self.setUp()
                shutil.rmtree(self.r.root / 'proc/2', ignore_errors=True)
                shutil.rmtree(self.r.root / 'proc/400', ignore_errors=True)
                self.state.chmod(0o2700)
                change()
                self.run_launch()
                log = self.state / 'launch.log'
                self.assertEqual((self.r.root / 'tmp/launched').exists(), launched, log.read_text() if log.exists() else '')
        self.assertTrue(log.read_text().endswith(': sm_executable\n'), log.read_text())
        shutil.rmtree(self.r.root / 'proc/2', ignore_errors=True)
        shutil.rmtree(self.r.root / 'proc/400', ignore_errors=True)

    def test_sm_child_execs_or_exits_between_exe_and_argv(self):
        # Stock SM forks sm_svclauncher (boot 109). Reproduce the two /proc
        # reads straddling exec or exit, as in the review's BusyBox run.
        link = self.r.root / 'test-bin/readlink'
        self.addCleanup(link.unlink, missing_ok=True)
        self.addCleanup(shutil.rmtree, self.r.root / 'proc/400', ignore_errors=True)
        for change in ('rm -r /proc/400',
                       "ln -sf /jci/sm/sm_svclauncher /proc/400/exe\n"
                       "printf '%s\\000' /jci/sm/sm_svclauncher -l jciVBS > /proc/400/cmdline"):
            with self.subTest(change=change):
                self.setUp()
                self.argv(400, '/jci/sm/sm', '-f', TRIAL, '-e', '/tmp/smevents.txt')
                link.write_text('#!/bin/sh\n/bin/busybox readlink "$@" || exit 1\n'
                                '[ "$1" != /proc/400/exe ] || {\n' + change + '\n}\n')
                link.chmod(0o755)
                rc = self.run_launch()
                log = self.state / 'launch.log'
                self.assertEqual(rc, 0, log.read_text() if log.exists() else '')
                self.assertTrue((self.r.root / 'tmp/launched').exists())

    def test_the_poll_reads_exe_links_only_of_sm_and_bds_candidates(self):
        """L (fable-a C): the launcher polls /proc every 2 s in every wireless
        start, when the CMU's first CPU has no idle time. With 40 kernel
        threads (empty cmdline), 20 ordinary processes, 55 stock services
        started through the SM's service launcher (as the car's process
        listings show them: "/jci/sm/sm_svclauncher -l <name> ...", 53 to 78 a
        start), the real SM and bds as the car's ps spells them and a process
        that only calls itself bds, one pass runs readlink (a process each)
        for the three candidates instead of every entry; the impostor is still
        told apart by its executable."""
        made = []
        for pid in range(2, 42):                      # kernel threads: no argv, no readable exe
            (self.r.root / 'proc' / str(pid)).mkdir(exist_ok=True)
            (self.r.root / 'proc' / str(pid) / 'cmdline').write_bytes(b'')
            made.append(pid)
        for pid in range(100, 120):                   # ordinary processes of the car
            self.argv(pid, '/jci/scripts/some-daemon', '--flag', exe='/bin/busybox')
            made.append(pid)
        for pid in range(120, 175):                   # stock services under the SM's launcher
            self.argv(pid, '/jci/sm/sm_svclauncher', '-l', 'svc%d' % pid, '-n', exe='/jci/sm/sm_svclauncher')
            made.append(pid)
        self.argv(400, 'bds', '-interface', 'dbus', exe='/bin/busybox', comm='bds')   # bds only by name
        made.append(400)
        calls = self.r.root / 'readlink.calls'
        calls.unlink(missing_ok=True)
        stub = self.r.root / 'test-bin/readlink'
        stub.write_text('#!/bin/sh\necho "$*" >> /readlink.calls\nexec /bin/busybox readlink "$@"\n')
        stub.chmod(0o755)
        self.addCleanup(stub.unlink)
        try:
            self.state.chmod(0o2700)
            self.run_launch()
            log = self.state / 'launch.log'
            self.assertTrue((self.r.root / 'tmp/launched').exists(), log.read_text() if log.exists() else '')
            polled = [l for l in calls.read_text().splitlines() if l.startswith('/proc/')]
            entries = len(list((self.r.root / 'proc').glob('[0-9]*')))
            passes = len(polled) // 3
            print('\nlauncher poll: %d /proc entries, %d passes; readlink forks: before %d, after %d (%s)'
                  % (entries, passes, entries * passes, len(polled), ' '.join(sorted(set(polled)))))
            self.assertEqual(sorted(set(polled)), ['/proc/266/exe', '/proc/311/exe', '/proc/400/exe'])
            self.assertEqual(len(polled), 3 * passes)
        finally:
            for pid in made:
                shutil.rmtree(self.r.root / 'proc' / str(pid), ignore_errors=True)
            calls.unlink(missing_ok=True)

    def test_prelog_failures(self):
        build = os.environ.get('MX5DR_ARM_BUILD')
        if not build:
            self.skipTest('Set MX5DR_ARM_BUILD to supply the candidate ARM daemon')
        for lib in (self.r.stock / 'usr/lib').glob('libz.so*'):
            dest = self.r.root / 'usr/lib' / lib.name
            if not os.path.lexists(dest):
                shutil.copy2(lib, dest, follow_symlinks=False)
        for fault, reason in [('quarantine', 'storage_open'), ('snapshot', 'snapshot_start'),
                              ('missing_interpreter', None), ('missing_library', None)]:
            with self.subTest(fault=fault):
                self.setUp()
                daemon = self.r.base / 'waa/waa-daemon'
                shutil.copy2(Path(build) / 'waa/waa-daemon', daemon)
                if fault == 'quarantine':
                    (self.state / 'state').write_text('broken')
                    (self.state / 'state').chmod(0o600)
                    (self.state / 'state.bad').mkdir()
                elif fault == 'snapshot':
                    (self.state / 'volatile.snap').mkdir()
                elif fault == 'missing_interpreter':
                    daemon.write_text('#!/missing-interpreter\n')
                else:
                    lib = self.r.root / 'usr/lib/libdbus-1.so.3'
                    held = lib.with_suffix('.held')
                    lib.rename(held)
                    self.addCleanup(held.rename, lib)
                # Same exec and detached descriptors as the owned NORMAL
                # block. The test parent joins the worker to observe its exit.
                rc, _ = self.r.sh("( trap '' HUP; exec /bin/sh /tmp/mnt/sda1/start_waa.sh --worker "
                                  + TRIAL + ' ) </dev/null >/dev/null 2>&1 & wait $!', fault, timeout=120)
                self.assertGreater(rc, 0)
                self.assertFalse((self.state / 'daemon.log').exists())
                expected = f'boot={BOOT} launching\n'
                if reason:
                    expected += f'failed={reason} errno={errno.EISDIR}\n'
                record = self.guard / 'waa-startup'
                self.assertTrue(record.is_file(), 'missing pre-exec evidence')
                self.assertEqual(record.read_text(), expected)

    def test_base_autostart_bytes(self):
        rc, out = self.r.sh('awk -v action=add -f /tmp/mnt/sda1/edit_autostart.awk '
                             '/usr/bin/autostart > /tmp/base-script', 'base editor')
        self.assertEqual(rc, 0, out)
        # Golden digest of the same OEM input and editor at 987dcab, updated on
        # 2026-12-06 for the one changed line: start_collector.sh runs in the
        # background (was abffaa6f...), and again the same day for the removed
        # 90 s `confirm` lines (was 3db08f5b...).
        self.assertEqual(hashlib.sha256((self.r.root / 'tmp/base-script').read_bytes()).hexdigest(),
                         '9f41212ac3ccd7d34bb1270b815f656f85540f937d9154f1f377d4c862fe5e73')

    def test_once_and_timeout(self):
        self.run_launch()
        (self.r.root / 'tmp/launched').unlink()
        self.run_launch()
        self.assertFalse((self.r.root / 'tmp/launched').exists())
        self.assertIn('already_attempted', (self.state / 'launch.log').read_text())
        self.setUp()
        shutil.rmtree(self.r.root / 'proc/266')
        shutil.rmtree(self.r.root / 'proc/311')
        sleeper = self.r.root / 'test-bin/sleep'
        sleeper.write_text('#!/bin/sh\nexit 0\n')
        sleeper.chmod(0o700)
        self.addCleanup(sleeper.unlink)
        self.run_launch()
        self.assertIn('wait_sm_0_bds_0', (self.state / 'launch.log').read_text())

    def test_refusals(self):
        checks = {
            'missing': lambda: self.receipt.unlink(),
            'negative': lambda: self.receipt.write_text(self.receipt.read_text().replace('committed=yes', 'committed=no')),
            'extended': lambda: self.receipt.write_bytes(self.receipt.read_bytes() + b'\n'),
            'boot': lambda: self.receipt.write_text(self.receipt.read_text().replace(BOOT, BOOT[::-1])),
            'last-boot': lambda: (self.guard / 'last-boot').write_text(BOOT[::-1] + '\n'),
            'attempt': lambda: (self.guard / 'persist-state').write_text('attempt_trial=none\n'),
            'stale': lambda: self.receipt.write_text(self.receipt.read_text().replace(TRIAL, TRIAL.replace('123','456'))),
            'sm': lambda: self.argv(266, '/jci/sm/sm', '-f', '/jci/sm/sm.conf'),
            'sm-exe': lambda: (self.r.root / 'proc/266/exe').unlink(),
            'bds-extra': lambda: self.argv(311, '/jci/bds/bds', '-interface', 'dbus', '-configFilePath', XML, '-configFilePath', XML),
            'missing-nul': lambda: (self.r.root / 'proc/311/cmdline').write_bytes(
                (self.r.root / 'proc/311/cmdline').read_bytes()[:-1]),
            'superseded': lambda: (self.guard / 'last-decision').write_text('boot_id=' + BOOT + '\n'),
            'stock': lambda: self.argv(311, '/jci/bds/bds', '-interface', 'dbus'),
            'wcp': lambda: self.argv(311, '/jci/bds/bds', '-interface', 'dbus', '-wcp'),
            'imu': lambda: self.argv(311, '/jci/bds/bds', '-interface', 'dbus', '-configFilePath', XML.replace('/waa/', '/bt/')),
            'unknown': lambda: self.argv(311, '/jci/bds/bds', '-interface dbus', '-configFilePath', XML),
            'payload': lambda: (self.guard / 'mx5dr-guard').write_text('#!/bin/sh\nexit 1\n'),
            'late-stop': lambda: (self.guard / 'mx5dr-guard').write_text(
                (self.guard / 'mx5dr-guard').read_text() + 'touch /data_persist/waa/daemon.stop\n'),
            'receipt-mode': lambda: self.receipt.chmod(0o666),
            'not-executable': lambda: (self.r.base / 'waa/waa-daemon').chmod(0o600),
            'missing-state': lambda: self.state.rmdir(),
            'linked-lock': lambda: (self.state / 'lock').symlink_to('/dev/null'),
            'state-mode': lambda: self.state.chmod(0o755),
        }
        checks['daemon.stop'] = lambda: (self.state / 'daemon.stop').touch()
        for name, change in checks.items():
            with self.subTest(case=name):
                self.setUp()
                change()
                self.run_launch()
                self.assertFalse((self.r.root / 'tmp/launched').exists())
                # Car boot 109: a refused start still keeps the stock log
                # segments of its boot. Not before the once gate (no state
                # directory to keep them in) or without a runnable payload.
                kept = self.r.root / 'tmp/kept'
                if name in ('missing', 'boot', 'negative', 'state-mode', 'missing-state', 'not-executable'):
                    self.assertFalse(kept.exists(), name)
                else:
                    self.assertEqual(kept.read_text(), '/data_persist/waa\n', name)
                # Car boot 109: the startup record (SAVE LOGS'
                # decision-startup.txt, the touch status) stayed the earlier
                # boot's. After the once gate a refusal is this boot's record.
                startup = self.guard / 'waa-startup'
                if name in ('missing', 'boot', 'negative', 'state-mode', 'missing-state'):
                    self.assertFalse(startup.exists(), name)
                else:
                    self.assertRegex(startup.read_text(), '^boot=%s refused\nfailed=launch_[a-z0-9_.-]+\n$' % BOOT)
                    if name == 'sm':
                        self.assertEqual(startup.read_text(), 'boot=%s refused\nfailed=launch_sm_argv\n' % BOOT)
                if name in ('missing', 'boot', 'negative'):
                    # No decision of this boot, or a declined one (committed=no:
                    # this boot ran the canonical configuration, adv3 fix A3):
                    # an ordinary boot, nothing written.
                    self.assertFalse((self.state / 'launch.log').exists(), name)
                    self.assertFalse((self.guard / 'waa-launch-refusal').exists(), name)
                    continue
                log = self.state / 'launch.log' if name not in ('state-mode', 'missing-state') else self.guard / 'waa-launch-refusal'
                self.assertTrue(log.is_file(), name)
                reasons = {'stock': 'bds_stock', 'imu': 'bds_imu', 'wcp': 'bds_wcp',
                           'unknown': 'bds_unknown', 'late-stop': 'daemon.stop',
                           'extended': 'receipt', 'stale': 'receipt', 'sm': 'sm_argv'}
                if name in reasons:
                    self.assertTrue(log.read_text().endswith(': ' + reasons[name] + '\n'), log.read_text())
                self.assertEqual(log.read_text().count('wireless configuration selected but the daemon was not started: '), 1)

    def test_guard_status_fields(self):
        # The phone IMU fields (bt_this_boot) and their refusals left on
        # 2026-12-06 with the channel (owner: wireless starts on every boot).
        for field in ('verify=ok', 'persist=enabled', 'selected_this_boot=yes', 'last_decision=none',
                      'waa_state=ok', 'waa_inputs=ok', 'waa_this_boot=yes:ok'):
            with self.subTest(field=field):
                self.setUp()
                guard = self.guard / 'mx5dr-guard'
                guard.write_text(guard.read_text().replace(field + ' ', field + ' ' + field + ' ')
                                 .replace(field + '\n', field + ' ' + field + '\n'))
                reason = field.split('=')[0]
                self.assertNotEqual(self.run_launch(), 0)
                self.assertTrue((self.state / 'launch.log').read_text().endswith(': ' + reason + '\n'))

    def test_latches_of_an_older_release_do_not_refuse(self):
        # Owner 2026-12-05: wireless starts on every boot. The daemon's
        # cross-boot latches of v1.6.13 and earlier stay as evidence and
        # refuse nothing.
        for marker in ('disable-next-start', 'bt-fail'):
            with self.subTest(marker=marker):
                self.setUp()
                (self.state / marker).touch()
                self.run_launch()
                log = self.state / 'launch.log'
                self.assertTrue((self.r.root / 'tmp/launched').exists(), log.read_text() if log.exists() else '')
        # The removed phone IMU channel's records (2026-12-06) refuse nothing either.
        for record in (self.guard / 'bt-fail', self.r.base / 'logs/bt-fail'):
            with self.subTest(record=record.name, where=record.parent.name):
                self.setUp()
                record.parent.mkdir(exist_ok=True)
                record.write_text('mx5dr-bt-fail-v1\nboot_id=x\nreason=reset_after_bt\n')
                self.run_launch()
                log = self.state / 'launch.log'
                self.assertTrue((self.r.root / 'tmp/launched').exists(), log.read_text() if log.exists() else '')

    def test_launch_waits_for_a_busy_guard(self):
        # Another guard call or a menu
        # action can hold the guard lock when the launcher gets there: it
        # waits for the lock (bounded) instead of refusing (2026-12-05).
        script = """( exec 9<>/data_persist/mx5-aa-dr/guard/lock; flock 9; touch /tmp/held; sleep 3 ) &
while [ ! -f /tmp/held ]; do sleep 1; done
sh /tmp/mnt/sda1/start_waa.sh --worker %s
wait
rm -f /tmp/held
""" % TRIAL
        rc, screen = self.r.sh(script, 'busy guard')
        log = self.state / 'launch.log'
        self.assertTrue((self.r.root / 'tmp/launched').exists(), screen + (log.read_text() if log.exists() else ''))

    def test_stop_during_guard_wait_prevents_launch(self):
        # Signal the failed lock attempts, so the real stop and launcher
        # interleave as in the BusyBox review without guessing their timing.
        flock = self.r.root / 'test-bin/flock'
        flock.write_text('#!/bin/sh\nPATH=/bin:/usr/bin:/sbin:/usr/sbin flock "$@" && exit 0\n'
                         'case "$*" in "-n 6") touch /tmp/guard-wait;; '
                         '"-n 8") touch /tmp/stop-wait;; esac\nexit 1\n')
        flock.chmod(0o755)
        self.addCleanup(flock.unlink)
        rc, screen = self.r.sh(f'''
exec 5</data_persist/mx5-aa-dr/guard/lock
flock 5 || exit 1
sh /tmp/mnt/sda1/start_waa.sh --worker {TRIAL} 5<&- &
launcher=$!
while [ ! -f /tmp/guard-wait ]; do sleep 1; done
sh /tmp/mnt/sda1/stop_waa.sh 5<&- &
stop=$!
while [ ! -f /data_persist/waa/daemon.stop ] && [ ! -f /tmp/stop-wait ]; do sleep 1; done
exec 5<&-
wait "$launcher"
wait "$stop"
''', 'stop during guard wait', timeout=45)
        self.assertEqual(rc, 0, screen)
        self.assertTrue((self.state / 'daemon.stop').is_file())
        self.assertFalse((self.r.root / 'tmp/launched').exists(), screen)

    def test_live_locks_block_launch(self):
        for directory, name, reason in ((self.guard, 'lock', 'guard_busy'),
                                        (self.state, 'lock', 'daemon_busy'),
                                        (self.state, 'launch.lock', 'stop_in_progress')):
            with self.subTest(reason=reason):
                self.setUp()
                if reason == 'guard_busy':
                    # A lock that stays held: refused after the bounded wait
                    # (sleep returns at once here).
                    sleeper = self.r.root / 'test-bin/sleep'
                    sleeper.write_text('#!/bin/sh\nexit 0\n')
                    sleeper.chmod(0o700)
                    self.addCleanup(sleeper.unlink, missing_ok=True)
                with (directory / name).open('a') as held:
                    os.fchmod(held.fileno(), 0o600)
                    fcntl.flock(held, fcntl.LOCK_EX)
                    self.assertNotEqual(self.run_launch(), 0)
                log = (self.state / 'launch.log').read_text()
                self.assertTrue(log.endswith(': ' + reason + '\n'), log)
                # A running daemon or a stop in progress: no second keeper.
                self.assertEqual((self.r.root / 'tmp/kept').exists(), reason == 'guard_busy')
                self.assertEqual((self.guard / 'waa-startup').exists(), reason == 'guard_busy')

    def test_launch_lock_open_failure_leaves_evidence(self):
        # Fail the gate open after the path check, while observing live BDS.
        cmp = self.r.root / 'test-bin/cmp'
        cmp.write_text('#!/bin/sh\ncase "$*" in */proc/311/cmdline) '
                       'mkdir -p /data_persist/waa/launch.lock;; esac\nexec /bin/busybox cmp "$@"\n')
        cmp.chmod(0o755)
        self.addCleanup(cmp.unlink)
        self.assertNotEqual(self.run_launch(), 0)
        self.assertIn('not started: launch_lock', (self.state / 'launch.log').read_text())

    def test_declined_receipt_and_refusal_rotation(self):
        # A declined authorization (committed=no) records nothing: the boot ran
        # the canonical configuration (adv3 opus-a R2, fix A3).
        self.receipt.write_text(f'mx5dr-waa-v1\nboot_id={BOOT}\nrequested=yes\ncommitted=no\n'
                                'reason=inputs_timeout\ntrial=none\n')
        full_log = b'x\n' * 2048
        (self.state / 'launch.log').write_bytes(full_log)
        (self.state / 'launch.log').chmod(0o600)
        self.assertEqual(self.run_launch(), 0)
        self.assertEqual((self.state / 'launch.log').read_bytes(), full_log)
        self.assertFalse((self.state / 'launch.log.1').exists())
        # A real refusal of a selected boot still rotates the full log.
        self.setUp()
        (self.state / 'launch.log').write_bytes(full_log)
        (self.state / 'launch.log').chmod(0o600)
        (self.state / 'daemon.stop').touch()
        self.assertNotEqual(self.run_launch(), 0)
        self.assertEqual((self.state / 'launch.log.1').read_bytes(), full_log)
        self.assertEqual((self.state / 'launch.log').read_text(),
                         'wireless configuration selected but the daemon was not started: daemon.stop\n')


if __name__ == '__main__':
    unittest.main()
