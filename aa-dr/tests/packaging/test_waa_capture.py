"""Wireless evidence boundaries alongside legacy synthetic-install tests."""
import fcntl
import gzip
import hashlib
import os
import random
import re
import shlex
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

import test_debug_export
import test_purge
import test_trial_menu

# The car's own BusyBox (its "timeout" applet), run under qemu-arm.
QEMU = os.environ.get('QEMU_ARM') or shutil.which('qemu-arm')
CAR_BUSYBOX = Path(os.environ.get('MX5DR_STOCK_ROOT', '/nonexistent')) / 'bin/busybox'
CAR_SKIP = '' if QEMU and Path(QEMU).exists() and CAR_BUSYBOX.exists() else \
    'needs QEMU_ARM and MX5DR_STOCK_ROOT (the stock rootfs)'
# A busy node can make a healthy SAVE slow, so wall time is not a verdict.
# The watchdog only separates a run that stalled from one that finished; the
# verdict below is the completed archive, its checksum and its member bytes.
SAVE_WATCHDOG_S = 600


class MonitorSave(unittest.TestCase):
    # The caps come from vidmon.c: publish_inputs and VIDMON_LINE.
    INPUT = b'pid=19 missed=0\n10001 32 64 30 30 66 66\n'
    VIDEO = b'pid=19 frames=30 bytes=3210\n'
    DAEMON = b'100 dns_monitor udp=1\n60100 dns n=1 names=map.naver.com naver=1 session=100\n'
    INPUT_SOURCE = '*/waa-aac/inputs|*/mx5dr-waa-save.*/.pin-inputs'
    VIDEO_SOURCE = '*/waa-aac/video|*/mx5dr-waa-save.*/.pin-video'

    def setUp(self):
        self.f = f = test_trial_menu.TrialMenuTests()
        self.addCleanup(f.doCleanups)
        f.setUp()
        f.prepare_logs()
        self.helper = f.usb / 'waa_save_snapshots.sh'
        self.manifest = f.usb / 'SHA256SUMS'
        self.pin_snapshot_helper()
        self.monitor = f.root / 'tmp/waa-aac'
        self.monitor.mkdir(mode=0o700)
        (self.monitor / 'inputs').write_bytes(self.INPUT)
        (self.monitor / 'video').write_bytes(self.VIDEO)
        self.state = f.base.parent / 'waa'
        self.state.mkdir(mode=0o700)
        (self.state / 'daemon.log').write_bytes(self.DAEMON)
        self.bin = self.monitor.parent / 'tools'
        self.bin.mkdir()
        f.env['PATH'] = str(self.bin) + os.pathsep + f.env['PATH']
        shell = os.environ.get('TEST_SHELL')
        if shell:
            self.shell = [shell]
        elif not CAR_SKIP:
            self.shell = [QEMU, '-L', str(CAR_BUSYBOX.parent.parent), str(CAR_BUSYBOX), 'sh']
        else:
            self.shell = ['sh']

    def pin_snapshot_helper(self):
        digest = hashlib.sha256(self.helper.read_bytes()).hexdigest()
        self.manifest.write_text(f'{digest}  {self.helper.name}\n')

    def tool(self, name, body):
        tool = self.bin / name
        tool.write_text('#!/bin/sh\nset -eu\n' + body)
        tool.chmod(0o755)

    def save(self, **members):
        f = self.f
        before = set(f.usb.glob('mx5dr-logs-*.tar*'))
        try:
            result = subprocess.run([*self.shell, str(f.usb / 'trial')], input='3\n',
                                    text=True, capture_output=True, env=f.env,
                                    timeout=SAVE_WATCHDOG_S)
        except subprocess.TimeoutExpired as exc:
            self.fail(f'SAVE LOGS stalled after {SAVE_WATCHDOG_S}s watchdog '
                      f'(stalled run, not a capacity verdict): {exc}')
        self.assertEqual(result.returncode, 0,
                         f'menu 3 exit={result.returncode}\n{result.stdout}{result.stderr}')
        # Synthetic firmware lacks parts of the startup evidence. Menu 3 must
        # still reach diagnostics, finish, export and write its final report.
        self.assertRegex(result.stdout, r'diagnostics_exit=[01] ')
        self.assertIn('finish_exit=0', result.stdout)
        self.assertIn('wireless_export=verified', result.stdout, result.stdout + result.stderr)
        self.assertIn('export_exit=0', (f.usb / 'trial-result.txt').read_text())
        self.assertFalse(list(self.monitor.parent.glob('mx5dr-waa-save.*')))
        archives = set(f.usb.glob('mx5dr-logs-*.tar*')) - before
        archive, = [p for p in archives if p.suffix in ('.tar', '.gz')]
        if f.env.get('MX5DR_TEST_GZIP_HELPER'):
            self.assertTrue(archive.name.endswith('.tar.gz'), archive.name)
        sidecar = Path(str(archive) + '.sha256')
        self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(),
                         sidecar.read_text().split()[0])
        self.assertEqual(archives, {archive, sidecar})
        with tarfile.open(archive) as tar:
            evidence = {Path(m.name).name: tar.extractfile(m).read()
                        for m in tar.getmembers() if m.isfile() and '/wireless/' in m.name}
            self.assertEqual(evidence.get('daemon.log'), self.DAEMON)
            for name, expected in members.items():
                self.assertEqual(evidence.get(name), expected, f'wireless/{name}')
            self.assertFalse(any(name.startswith(('.', 'mx5dr-waa-member.')) for name in evidence),
                             evidence.keys())
            report, = [m for m in tar.getmembers() if m.name.endswith('/collection.txt')]
            return tar.extractfile(report).read().decode()

    def save_refused(self):
        """Menu 3 with a base stick whose pin does not name the installed stop helper: it must
        refuse to run that helper, verify nothing, delete nothing from the CMU and leave no
        verified archive on the stick."""
        f = self.f
        before = set(f.usb.glob('mx5dr-logs-*.tar*'))
        result = subprocess.run([*self.shell, str(f.usb / 'trial')], input='3\n',
                                text=True, capture_output=True, env=f.env,
                                timeout=SAVE_WATCHDOG_S)
        out = result.stdout + result.stderr
        self.assertEqual(result.returncode, 1, out)
        self.assertIn('Cannot verify the stop helper. Use the matching wireless trial USB stick.', out)
        self.assertIn('finish_exit=1', out)
        self.assertNotIn('wireless_export=verified', out)
        self.assertIn('prune=skipped', out)
        self.assertEqual((f.logs / 'trace.0.jsonl').read_bytes(), b'retained raw evidence\n')
        left = set(f.usb.glob('mx5dr-logs-*.tar*')) - before
        self.assertFalse([p for p in left if p.suffix in ('.tar', '.gz', '.sha256')], left)
        for path in left:
            path.unlink()

    def test_monitor_save_freezes_before_diagnostics_and_resamples_on_second_menu(self):
        # Injection at startup_diagnostics.sh entry. The real trial and export
        # both still run. vidmon.c/state.c publish by rename, as this hook does.
        self.tool('sh', f'''
if [ "${{1##*/}}" = startup_diagnostics.sh ]; then
    printf 'pid=19 missed=0\\n90001 7 11 30 30 66 66\\n' > {shlex.quote(str(self.monitor / 'inputs.new'))}
    mv {shlex.quote(str(self.monitor / 'inputs.new'))} {shlex.quote(str(self.monitor / 'inputs'))}
fi
exec /bin/sh "$@"
''')
        self.save(inputs=self.INPUT, video=self.VIDEO)
        updated = (self.monitor / 'inputs').read_bytes()
        self.assertIn(b'90001', updated)
        (self.monitor / 'video').unlink()
        self.save(inputs=updated, video=None)

    def test_monitor_save_pins_both_files_before_copying_either(self):
        # The producer replaces the inode by rename (vidmon.c/state.c).
        video = shlex.quote(str(self.monitor / 'video'))
        self.tool('head', f'''
case "${{3:-}}" in
    {self.INPUT_SOURCE})
        printf 'pid=19 frames=31 bytes=3300\n' > {video}.new
        mv {video}.new {video}
        ;;
esac
exec {shlex.quote(shutil.which('head'))} "$@"
''')
        self.save(inputs=self.INPUT, video=self.VIDEO)
        self.assertIn(b'frames=31', (self.monitor / 'video').read_bytes())

    def test_monitor_save_keeps_long_video_publication(self):
        # write_snap() in waa/aacfix/vidmon.c: 64 one-second bins, ten worst gaps
        # and up to 128 recent picture gaps. All times and counters are synthetic.
        last = 187654321
        pics = [last - 600 * i for i in reversed(range(128))]
        fields = ['vidmon=1 pid=19 resolved=1 pub=thread probe=1 vdrop=off sid=1 ended=0',
                  'starts=1 frames=30000 out=30000 bytes=15000000 keys=150 fails=0 frame_max=65536',
                  f'gap100=128 gap250=128 gap500=128 gap_max=600 gap_at={last}',
                  f'out_gap100=128 out_gap250=128 out_gap500=128 out_max=600 out_at={last}',
                  f'first_ms={last - 999999} last_ms={last} sec={last // 1000}']
        for key, value in [('fin', 30), ('fout', 30), ('kib', 256), ('fmax', 64), ('lnear', 12)]:
            fields.append(key + '=' + ','.join([str(value)] * 64))
        fields.extend(['worst=' + ','.join(f'{t}/600/4096/30/256/30/256/0/600/12' for t in pics[-10:]),
                       'oworst=' + ','.join(f'{t}/600' for t in pics[-10:]),
                       'burst=0/0/0/0/0,0/0/0/0/0',
                       'short=' + ';'.join(f'{m}/4/0/0/0/0/0/0/0:' +
                                           ','.join(f'{m * 60000 + i * 1000}/60' for i in range(4))
                                           for m in range(last // 60000 - 3, last // 60000 + 1)),
                       'lat=' + ','.join(f'{m}/12/14/18/0/1/0/1800/1800'
                                         for m in range(last // 60000 - 3, last // 60000 + 1)),
                       'pics=' + ','.join(f'{t}/600' for t in pics)])
        video = (' '.join(fields) + '\n').encode()
        self.assertTrue(4096 < len(video) < 8192)
        (self.monitor / 'video').write_bytes(video)
        self.save(inputs=self.INPUT, video=video)

    def test_monitor_save_rejects_oversize_and_bounds_the_initial_read(self):
        (self.monitor / 'video').write_bytes(b'v' * 8192)
        self.tool('head', f'''
case "${{3:-}}" in
    {self.INPUT_SOURCE})
        # Grow after any preflight inspection, at the actual read.
        printf '%s' "$2" > {shlex.quote(str(self.monitor.parent / 'head.bytes'))}
        head_cmd={shlex.quote(shutil.which('head'))}
        "$head_cmd" -c 32768 /dev/zero > "$3"
        ;;
esac
exec {shlex.quote(shutil.which('head'))} "$@"
''')
        # Mask only the staging cap. The real freeze still has to reject
        # both over-cap reads before it publishes its marker.
        self.tool('stat', f'''
case "$*" in
    "-c %s "*/mx5dr-waa-save.*/inputs|"-c %s "*/mx5dr-waa-save.*/video)
        if [ -f "${{3%/*}}/boot-id" ]; then echo 1; exit 0; fi
        ;;
esac
exec {shlex.quote(shutil.which('stat'))} "$@"
''')
        self.save(inputs=None, video=None)
        count = self.monitor.parent / 'head.bytes'
        self.assertTrue(count.is_file(), 'inputs was not read with a byte limit')
        self.assertEqual(count.read_text(), '11561')

    def test_monitor_save_checks_marker_after_copy_and_rejects_previous_boot(self):
        self.tool('head', f'''
case "${{3:-}}" in
    {self.INPUT_SOURCE}|{self.VIDEO_SOURCE})
        for marker in "$MX5DR_FIXTURE_ROOT"/tmp/mx5dr-waa-save.*/boot-id; do
            if [ -e "$marker" ]; then : > "$MX5DR_FIXTURE_ROOT/tmp/early-marker"; fi
        done
        ;;
esac
exec /usr/bin/head "$@"
''')
        self.tool('sh', '''
if [ "${1##*/}" = startup_diagnostics.sh ]; then
    for marker in "$MX5DR_FIXTURE_ROOT"/tmp/mx5dr-waa-save.*/boot-id; do
        [ -f "$marker" ] || continue
        printf '00000000-0000-4000-8000-000000000001\\n' > "$marker"
        : > "$MX5DR_FIXTURE_ROOT/tmp/stale-marker"
    done
fi
exec /bin/sh "$@"
''')
        self.save(inputs=None, video=None)
        self.assertTrue((self.monitor.parent / 'stale-marker').exists(), 'no boot marker was published')
        self.assertFalse((self.monitor.parent / 'early-marker').exists(), 'marker preceded the copy')

    def test_monitor_save_omits_optional_files_if_final_space_is_unknown(self):
        self.tool('df', '''
# The legacy wireless staging check succeeds. The final USB cwd check
# cannot establish free space for the optional files.
[ "$2" != . ] || exit 1
printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\n'
printf '/dev/sdb1 4096 2048 2048 50%% /mnt/usb\n'
''')
        report = self.save(inputs=None, video=None)
        self.assertNotIn('wireless_snapshot.', report)

    def test_monitor_save_skips_helper_without_a_readable_digest(self):
        pinned = self.manifest.read_text()
        sha256sum = shlex.quote(shutil.which('sha256sum'))
        # Change the helper after the manifest was pinned. The harmless write
        # below runs only if a source happens before the checksum verdict;
        # boot-id (used by the older fixture) is created much later instead.
        sourced = self.f.root / 'helper-sourced'
        with self.helper.open('a') as out:
            out.write(f'\n: > {shlex.quote(str(sourced))}\n')
        # The fixture runs as root. Inject a failed read at the hash command
        # for this file only, leaving the archive checksum path untouched.
        self.tool('sha256sum', f'''
case "$1" in
    */waa_save_snapshots.sh) [ "${{WAA_TEST_READ_ERROR:-0}}" = 0 ] || exit 1;;
esac
exec {sha256sum} "$@"
''')
        for reason in ('missing entry', 'read error'):
            with self.subTest(reason=reason):
                self.manifest.write_text('' if reason == 'missing entry' else pinned)
                self.f.env['WAA_TEST_READ_ERROR'] = str(int(reason == 'read error'))
                report = self.save(inputs=None, video=None)
                self.assertFalse(sourced.exists(),
                                 'trial sourced the changed helper before its checksum')
                self.assertNotIn('wireless_snapshot.', report)

    def test_monitor_save_rechecks_helper_after_freezing(self):
        quoted = shlex.quote(str(self.helper))
        frozen = self.bin / 'frozen'
        # Change the file after the real trial has frozen both inputs. The
        # appended marker would run if the exporter sourced it unchecked.
        sourced = self.bin / 'sourced'
        self.tool('sh', f'''
if [ "${{1##*/}}" = startup_diagnostics.sh ]; then
    for marker in "$MX5DR_FIXTURE_ROOT/tmp"/mx5dr-waa-save.*/boot-id; do
        [ -f "$marker" ] || continue
        : > {shlex.quote(str(frozen))}
    done
    printf ': > "%s"\n' {shlex.quote(str(sourced))} >> {quoted}
fi
exec /bin/sh "$@"
''')
        report = self.save()
        self.assertTrue(frozen.exists(), 'trial did not freeze the inputs')
        self.assertFalse(sourced.exists(), 'exporter sourced the changed helper')
        self.assertNotIn('wireless_snapshot.', report)

    def test_monitor_save_budget_stops_if_path_does_not_shrink(self):
        # Same stuck-prefix mutation as the touch test, with a matching
        # digest so this exercises the budget loop independently.
        original = self.helper.read_bytes()
        assignment = b'\n        prefix=${prefix%/*}'
        self.assertEqual(original.count(assignment), 1)
        self.helper.write_bytes(original.replace(assignment, assignment.replace(b'prefix=', b'prefiX=')))
        self.pin_snapshot_helper()
        self.shell = ['timeout', '-k', '2', '30', *self.shell]
        report = self.save(inputs=None, video=None)
        self.assertNotIn('wireless_snapshot.', report)

    @unittest.skipIf(CAR_SKIP, f'needs the stock BusyBox shell: {CAR_SKIP}')
    def test_monitor_save_accounts_for_large_stick_in_stock_ash(self):
        # The stock 1.19.2 ash wraps byte counts at 2 GiB. Run the real
        # trial with its stock applets under PRoot, injecting only df's
        # POSIX response to represent each size without a physical stick.
        stock = CAR_BUSYBOX.parent.parent
        # The packaging suite also runs without a build (make test-packaging).
        arm = Path(os.environ.get('MX5DR_ARM_BUILD', '/nonexistent'))
        proot = os.environ.get('MX5DR_PROOT')
        if not (arm / 'mx5dr-sha256').is_file() or not proot:
            self.skipTest('Set MX5DR_ARM_BUILD and MX5DR_PROOT to run the trial in the stock shell')
        shutil.copy2(arm / 'mx5dr-sha256', self.f.usb / 'mx5dr-sha256')
        self.f.env['PROOT_NO_SECCOMP'] = '1'
        self.shell = [proot, '-q', QEMU, '-r', str(stock),
                      '-b', tempfile.gettempdir(), '-b', '/dev', '-b', '/proc', '-w', '/',
                      '/usr/bin/env', f'PATH={self.bin}:/bin:/usr/bin:/sbin:/usr/sbin', '/bin/sh']
        self.tool('df', '''
[ "$1" = -Pk ] || exit 7
printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\n'
printf '/dev/long-usb-device-name-to-check-posix-df %s 1024 %s 1%% /mnt/usb\n' \
    "$((WAA_TEST_FREE_KIB + 1024))" "$WAA_TEST_FREE_KIB"
''')
        for gib in (2, 16, 32, 64):
            with self.subTest(free_gib=gib):
                self.f.env['WAA_TEST_FREE_KIB'] = str(gib * 1024 * 1024)
                (self.f.logs / 'trace.0.jsonl').write_bytes(b'retained raw evidence\n')
                self.save(inputs=self.INPUT, video=self.VIDEO)
                print(f'stock BusyBox SAVE: {gib} GiB free, archive and both snapshots verified',
                      flush=True)

    def test_monitor_save_charges_both_members_against_one_space_budget(self):
        inputs = b'i' * 2048
        (self.monitor / 'inputs').write_bytes(inputs)
        video = self.monitor / 'video'
        video.unlink()
        free = self.bin / 'free-kib'
        self.tool('df', f'''
kib=2048
[ "$2" != . ] || kib=$(cat {shlex.quote(str(free))})
printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\n'
printf '/dev/sdb1 4096 2048 %s 50%% /mnt/usb\n' "$kib"
''')

        def save_at(kib, **members):
            free.write_text(str(kib))
            (self.f.logs / 'trace.0.jsonl').write_bytes(b'retained raw evidence\n')
            return self.save(**members)

        # Find the first KiB at which one 2 KiB member fits. At that same
        # allowance a second member of equal size must be omitted.
        low, high = 0, 2048
        while low < high:
            mid = (low + high) // 2
            if 'wireless_snapshot.inputs=captured' in save_at(mid):
                high = mid
            else:
                low = mid + 1
        video.write_bytes(b'v' * len(inputs))
        report = save_at(high, inputs=inputs, video=None)
        self.assertIn('wireless_snapshot.inputs=captured bytes=2048\n', report)
        self.assertIn('wireless_snapshot.video=no_space\n', report)

    @unittest.skipIf(CAR_SKIP, f'needs the stock BusyBox tar: {CAR_SKIP}')
    def test_monitor_save_preserves_verified_release_archives_across_capacity_boundary(self):
        # The low-space review used a retained ~2.6 MB compressed trace and
        # stock tar/gzip readback. Reproduce it with synthetic, poorly
        # compressible bytes and an actually full filesystem, no df stub.
        rng = random.Random(55)
        journal = gzip.compress(rng.randbytes(2_610_000), mtime=0)
        legacy = {name: subprocess.check_output(
            ['git', 'show', f'v1.6.9:aa-dr/packaging/{name}'],
            cwd=Path(__file__).resolve().parent)
            for name in ('trial', 'common.sh', 'export_logs.sh', 'waa_export.sh', 'waa-recovery.sha256')}
        (self.monitor / 'inputs').write_bytes(self.INPUT * 125)
        (self.monitor / 'video').write_bytes(self.VIDEO * 44)
        free_at_readback = self.bin / 'free-at-readback'
        qemu = [QEMU, '-L', str(CAR_BUSYBOX.parent.parent)]
        stock_tar = shlex.join([*qemu, str(CAR_BUSYBOX), 'tar'])
        self.tool('tar', f'''
{stock_tar} "$@" || exit $?
case "$1" in
    -xf|-xzf) stat -f -c '%a %S' . > {shlex.quote(str(free_at_readback))};;
esac
''')
        # Run the real ARM gzip helper when the gate's build is supplied.
        # The packaging suite also runs without a build; its fixture gzip
        # writer can feed the same stock tar/gzip readback in that case.
        collector = Path(os.environ.get('MX5DR_ARM_BUILD', '/nonexistent')) / 'mx5dr-collector'
        if collector.is_file():
            gzip_cmd = 'exec ' + shlex.join([*qemu, str(collector)]) + ' "$@"'
        else:
            gzip_cmd = '[ "$*" = --gzip ]; exec gzip -c'
        self.tool('gzip-helper', gzip_cmd)
        f = self.f
        trace = f.logs / 'trace.1.jsonl.gz'

        def free(path):
            info = os.statvfs(path)
            return info.f_bavail * info.f_frsize

        def save(published, compressed, kib=None):
            trace.write_bytes(journal)
            (f.logs / 'trace.0.jsonl').write_bytes(b'retained raw evidence\n')
            for marker in ('capture.stop', 'collector.stop'):
                path = f.logs / marker
                if path.is_dir():
                    path.rmdir()
            free_at_readback.unlink(missing_ok=True)
            with tempfile.TemporaryDirectory(dir='/dev/shm', prefix='waa-save-') as d:
                root = Path(d)
                media = root / 'sdb1'
                shutil.copytree(f.usb, media)
                f.mounts.write_text(f'/dev/sdb1 {media} vfat rw 0 0\n')
                if published:
                    for name, contents in legacy.items():
                        (media / name).write_bytes(contents)
                env = f.env.copy()
                if compressed:
                    env['MX5DR_TEST_GZIP_HELPER'] = str(self.bin / 'gzip-helper')
                else:
                    env.pop('MX5DR_TEST_GZIP_HELPER', None)
                if kib is not None:
                    with (root / 'filler').open('wb') as filler:
                        os.posix_fallocate(filler.fileno(), 0, free(media) - kib * 1024)
                    self.assertEqual(free(media), kib * 1024)
                before = free(media)
                r = subprocess.run([*self.shell, str(media / 'trial')], input='3\n',
                                   text=True, capture_output=True, env=env, timeout=60)
                if 'wireless_export=verified' not in r.stdout or 'export_exit=0' not in r.stdout:
                    return None, '\n'.join(line for line in (r.stdout + r.stderr).splitlines()
                                           if any(tag in line for tag in ('export_exit=', 'failed', 'partial'))), None
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                archive, = media.glob('mx5dr-logs-*.tar.gz' if compressed else 'mx5dr-logs-*.tar')
                self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(),
                                 Path(str(archive) + '.sha256').read_text().split()[0])
                with tarfile.open(archive) as tar:
                    members = {}
                    for m in tar.getmembers():
                        name = re.sub(r'^dev/shm/waa-save-[^/]+/sdb1/mx5dr-diagnostics-[^/]+',
                                      'diagnostics', m.name)
                        members[name] = m
                    for suffix, value in (('/logs/trace.1.jsonl.gz', journal),
                                          ('/logs/trace.0.jsonl', b'retained raw evidence\n'),
                                          ('/wireless/daemon.log', self.DAEMON)):
                        member, = [m for n, m in members.items() if n.endswith(suffix)]
                        self.assertEqual(tar.extractfile(member).read(), value, suffix)
                blocks, unit = map(int, free_at_readback.read_text().split())
                return set(members), '', (before - blocks * unit) // 1024

        for compressed in (True, False):
            with self.subTest(compressed=compressed):
                released, output, peak = save(True, compressed)
                self.assertIsNotNone(released, output)
                both, output, _ = save(False, compressed)
                self.assertIsNotNone(both, output)
                self.assertTrue(any(n.endswith('/wireless/inputs') for n in both))
                self.assertTrue(any(n.endswith('/wireless/video') for n in both))
                step = os.statvfs('/dev/shm').f_frsize // 1024
                verified = []
                regressions = []
                for kib in range(peak - 2 * step, peak + 8 * step, step):
                    old, _, _ = save(True, compressed, kib)
                    new, output, _ = save(False, compressed, kib)
                    if old is not None:
                        verified.append(kib)
                        if new is None:
                            regressions.append(f'{kib} KiB: {output}')
                        else:
                            self.assertFalse(old - new, f'{kib} KiB omitted legacy members')
                self.assertTrue(verified and min(verified) <= peak + step, verified)
                mode = 'gzip' if compressed else 'tar'
                print(f'{mode}: legacy verified at {verified} KiB (step {step} KiB), '
                      f'candidate verified at {len(verified) - len(regressions)}/{len(verified)}',
                      flush=True)
                self.assertFalse(regressions, '\n'.join(regressions))

    def test_monitor_save_starts_clean_with_a_previous_boot_marker(self):
        (self.monitor / 'inputs').unlink()
        self.tool('mktemp', '''
case "$*" in
    */mx5dr-waa-save.XXXXXX)
        dir=$(/usr/bin/mktemp "$@")
        printf '00000000-0000-4000-8000-000000000001\\n' > "$dir/boot-id"
        printf 'previous-boot episode\\n' > "$dir/inputs"
        printf '%s\\n' "$dir"
        ;;
    *) exec /usr/bin/mktemp "$@";;
esac
''')
        self.save(inputs=None, video=self.VIDEO)

    def test_monitor_save_omits_short_and_same_size_wrong_usb_copies(self):
        self.tool('cp', '''
case "$1" in
    */mx5dr-waa-save.*/inputs) printf 'pid=19\\n' > "$2"; exit 1;;
    */mx5dr-waa-save.*/video) tr 0-9 9 < "$1" > "$2"; exit 0;;
esac
exec /bin/cp "$@"
''')
        report = self.save(inputs=None, video=None)
        for member in ('inputs', 'video'):
            self.assertIn(f'wireless_snapshot.{member}=copy_failed\n', report)

    def test_monitor_save_withholds_optional_file_on_a_full_target(self):
        self.tool('cp', '''
case "$1" in
    */mx5dr-waa-save.*/inputs) echo 'No space left on device' >&2; exit 1;;
esac
exec /bin/cp "$@"
''')
        report = self.save(inputs=None, video=self.VIDEO)
        self.assertIn('wireless_snapshot.inputs=copy_failed\n', report)

    def test_monitor_save_screens_frozen_bytes_before_usb(self):
        (self.state / 'credentials').write_bytes(b'monitor-test-ssid\nmonitor-test-key\n')
        (self.monitor / 'inputs').write_bytes(b'monitor-test-key\n')
        self.save(inputs=None, video=self.VIDEO)

    def test_monitor_save_pairs_published_and_candidate_installations_and_sticks(self):
        f = self.f
        helpers = ('waa_export.sh', 'stop_waa.sh')
        scripts = ('trial', 'common.sh', 'export_logs.sh', 'waa-recovery.sha256', *helpers)
        published = {name: subprocess.check_output(
            ['git', 'show', f'v1.6.9:aa-dr/packaging/{name}'],
            cwd=Path(__file__).resolve().parent) for name in scripts}
        candidate = {name: (f.usb / name).read_bytes() for name in scripts}
        snapshot_helper = f.usb / 'waa_save_snapshots.sh'
        snapshot_source = snapshot_helper.read_bytes() if snapshot_helper.exists() else None
        # These are the tool copies made by install.sh, also checked by
        # test_waa_install. A base stick's own digest selects the flash copy.
        for installed, flash in (('v1.6.9', published), ('candidate', candidate)):
            for name in helpers:
                tool = f.base / 'tools' / name
                tool.write_bytes(flash[name])
                tool.chmod(0o644)
            for stick, usb in (('v1.6.9', published), ('candidate', candidate)):
                for base_only in (False, True):
                    with self.subTest(installed=installed, stick=stick, base_only=base_only):
                        for name in scripts:
                            path = f.usb / name
                            if base_only and name in helpers:
                                path.unlink(missing_ok=True)
                            else:
                                path.write_bytes(usb[name])
                        if stick == 'candidate' and snapshot_source is not None:
                            snapshot_helper.write_bytes(snapshot_source)
                        else:
                            snapshot_helper.unlink(missing_ok=True)
                        (f.logs / 'trace.0.jsonl').write_bytes(b'retained raw evidence\n')
                        kind = 'base-only' if base_only else 'full'
                        # A base stick carries no helper: it runs the installed copy only when
                        # its own pin names exactly those bytes (common.sh waa_recovery_helper).
                        # Across a release that changed a helper (v1.6.9 -> the native DHCP
                        # child in stop_waa.sh) the mixed base pairs must refuse, not run it.
                        pins = usb['waa-recovery.sha256'].decode()
                        if base_only and not all(
                                hashlib.sha256(flash[name]).hexdigest() in pins for name in helpers):
                            self.save_refused()
                            print(f'installed={installed} stick={stick} ({kind}): '
                                  f'refused, logs kept on the CMU', flush=True)
                            continue
                        snapshots = stick == 'candidate'
                        self.save(inputs=self.INPUT if snapshots else None,
                                  video=self.VIDEO if snapshots else None)
                        print(f'installed={installed} stick={stick} ({kind}): '
                              f'daemon.log verified, snapshots={snapshots}', flush=True)


class WirelessEvidence(unittest.TestCase):
    def fixture(self, cls):
        fixture = cls()
        self.addCleanup(fixture.doCleanups)
        fixture.setUp()
        return fixture

    def stopped_ap(self, f):
        run = f.root / 'var/run/waa-ap'
        run.mkdir(parents=True, mode=0o700)
        source = Path(__file__).resolve().parents[3] / 'waa/ap'
        ap = f.base / 'waa/ap'
        ap.mkdir(parents=True)
        for name in ('ap.sh', 'lib.sh'):
            shutil.copy(source / name, ap / name)
        (ap.parent / 'payload.sha256').write_text(''.join(
            '%s  ap/%s\n' % (hashlib.sha256((ap / name).read_bytes()).hexdigest(), name)
            for name in ('ap.sh', 'lib.sh')))
        tools = f.root.parent / 'car-tools'
        tools.mkdir()
        (tools / 'busybox').write_text('#!/bin/sh\nexec %s "$@"\n' % shlex.join(
            [QEMU, '-L', str(CAR_BUSYBOX.parent.parent), str(CAR_BUSYBOX)]))
        (tools / 'busybox').chmod(0o755)
        f.env.update(PATH=str(tools) + os.pathsep + f.env['PATH'], WAA_AP_RUN=str(run))
        return run

    def test_export_names_and_credential_bytes(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        private = f.base.parent / 'waa'
        private.mkdir(mode=0o700)
        secret = b'04b29257ce26cf170f4493ac5dd65912'
        (private / 'credentials').write_bytes(b'Mazda-AA-fixture\n' + secret + b'\n')
        (private / 'launch.log').write_text('receipt refused\n')
        # H13: the five state files that decide what a session actually did
        # must be exported at SAVE LOGS. None holds a credential (checked by
        # waa_public_file below); their formats are fixed by the daemon.
        # They live in the installer directory $BASE/waa, where the daemon
        # (stream.c, vwin.c) and the installer (common.sh) write them, not in
        # the daemon's log directory.
        installed = f.base / 'waa'
        installed.mkdir()
        state_rows = {
            'stream-mode': 'aac\nwhy=-\n',
            'video-window': '8\n',
            'aac-selftest': 'pass ms=10 bytes=100 build=' + secret[:12].decode() + '\n',
            'aac-strike': 'n=1 boot=boot-1 pcm=0 why=own-noout\n',
            'payload.sha256': 'a' * 32 + '  waa-daemon\n',
        }
        trial = b'gen=3 boot=00000000-0000-4000-8000-000000000001 c=n1 dec=-\n'
        request = b'fw=stock gen=3 seq=1\ngen=3 arm=n1 why=image\n'
        (private / 'radio-arm').write_bytes(trial)
        radio = private.parent / 'cmu-tune/radio'
        radio.mkdir(parents=True, exist_ok=True)
        (radio / 'want').write_bytes(request)
        for name, text in state_rows.items():
            (installed / name).write_text(text)
        (f.base / 'backups' / 'old').mkdir()
        for directory in (f.base / 'backups' / 'old', installed):
            (directory / 'credentials').write_bytes(secret)
        (f.base / 'backups/old/autostart.before').write_bytes(secret)
        shim = f.root / 'tmp/waa'
        shim.mkdir(parents=True)
        (shim / 'log').write_bytes(b'first public row\n' + secret + b'\nlast public row\n')
        # adv2 E3: the rotated log.1 is exported whole and filtered the same way.
        rows = [b'%d rotated row\n' % i for i in range(7000)]
        rotated = b''.join(rows)
        (shim / 'log.1').write_bytes(b''.join(rows[:3500]) + secret.upper() + b'\n' + b''.join(rows[3500:]))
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
                    body = tar.extractfile(member).read()
                    self.assertNotIn(secret, body, member.name)
                    self.assertNotIn(secret.upper(), body, member.name)
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/launch.log')).read(), b'receipt refused\n')
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/shim-log')).read(),
                             b'first public row\nlast public row\n')
            self.assertGreater(len(rotated), 32768)
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/shim-log.1')).read(), rotated)
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/decision-last.txt')).read(), b'decision')
            for name, data in [('radio-arm', trial), ('want', request)]:
                self.assertEqual(tar.extractfile(f.member(tar, 'wireless/' + name)).read(), data)
            for name, text in state_rows.items():
                self.assertEqual(tar.extractfile(f.member(tar, 'wireless/' + name)).read().decode(), text, name)
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/decision-startup.txt')).read(), startup)

    @unittest.skipIf(CAR_SKIP, f'SKIP exporter checkpoint check on the car BusyBox: {CAR_SKIP}')
    def test_export_checkpoint_check_on_stock_busybox_grep(self):
        """The car's BusyBox 1.19.2 grep has no -x. The exporter's blank-line
        check of the radio checkpoint must work with the stock grep: an intact
        checkpoint is exported, one cut inside its last row is refused."""
        intact = (b'gen=3 boot=00000000-0000-4000-8000-000000000001 c=n3 dec=-\n'
                  b'radio_verdict arm=n3 result=pass next=n3 old=1/720000/240/0/0 '
                  b'chal=1/720000/120/0/0 ident=chip claim=0/0/0/0/0,0/0/0/0/0 legs=oc final=1\n')
        for name, record, accepted in [('intact', intact, True), ('cut', intact[:-1], False)]:
            with self.subTest(record=name):
                f = self.fixture(test_debug_export.DebugExportTests)
                tools = f.root.parent / 'car-grep'
                tools.mkdir()
                (tools / 'grep').write_text('#!/bin/sh\nexec %s grep "$@"\n' % shlex.join(
                    [QEMU, '-L', str(CAR_BUSYBOX.parent.parent), str(CAR_BUSYBOX)]))
                (tools / 'grep').chmod(0o755)
                f.env['PATH'] = str(tools) + os.pathsep + f.env['PATH']
                probe = subprocess.run(['grep', '-x', 'a', '/dev/null'], env=f.env,
                                       capture_output=True, text=True)
                self.assertIn("invalid option", probe.stderr, 'not the stock grep')
                state = f.base.parent / 'waa'
                state.mkdir(mode=0o700)
                (state / 'radio-arm').write_bytes(record)
                result = f.run_export()
                self.assertNotIn("invalid option", result.stderr)
                if accepted:
                    with f.archive(result) as tar:
                        self.assertEqual(tar.extractfile(f.member(tar, 'wireless/radio-arm')).read(), record)
                else:
                    self.assertNotIn('wireless_export=verified', result.stdout)

    def test_archive_labels_stale_radio_checkpoint(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        boot = (f.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
        (state / 'volatile.snap').write_text(f'waa-snapshot-v1 boot={boot}\nevent=exit\nradio_checkpoint=stale\n[end]\n')
        (state / 'radio-arm').write_text('gen=3 c=n1 dec=-\n')
        with f.archive(f.run_export()) as tar:
            report = tar.extractfile(f.member(tar, 'collection.txt')).read().decode()
            self.assertIn('wireless_radio_checkpoint=stale\n', report)

    def test_radio_request_with_foreign_text_does_not_reach_usb(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        (f.base.parent / 'waa').mkdir(mode=0o700)
        radio = f.base.parent / 'cmu-tune/radio'
        radio.mkdir(parents=True)
        (radio / 'want').write_text('fw=stock gen=3 seq=1\nforeign-network-name\n')
        result = f.run_export()
        self.assertNotEqual(result.returncode, 0, "invalid radio request silently accepted")
        archive, = f.dest.glob('*.partial')
        with tarfile.open(archive) as tar:
            self.assertFalse(any(b'foreign-network-name' in tar.extractfile(m).read()
                                 for m in tar.getmembers() if m.isfile()))

    @unittest.skipIf(CAR_SKIP, f'SKIP AP log export on the car BusyBox: {CAR_SKIP}')
    def test_empty_child_logs_are_explained_in_the_collection_report(self):
        # qr05, daemon.log:18264 and volatile.snap:41-43. Both children were
        # ready, but neither wrote a line. The second case exercises screening.
        for hostapd, dhcp, statuses in (
            (b'', b'', ('silent', 'silent')),
            (b'Cabin Violet\n', None, ('filtered', None)),
        ):
            with self.subTest(statuses=statuses):
                f = self.fixture(test_debug_export.DebugExportTests)
                state = f.base.parent / 'waa'
                state.mkdir(mode=0o700)
                (state / 'credentials').write_bytes(b'Cabin Violet\nprivate-passphrase\n')
                ap = self.stopped_ap(f)
                members = ('hostapd.log', 'dhcp.log')
                for member, data in zip(members, (hostapd, dhcp)):
                    if data is not None:
                        (ap / member).write_bytes(data)
                with f.archive(f.run_export()) as tar:
                    suffixes = tuple('/wireless/' + name for name in members)
                    self.assertEqual([name for name in tar.getnames() if name.endswith(suffixes)], [])
                    report = tar.extractfile(f.member(tar, 'collection.txt')).read().decode().splitlines()
                    self.assertEqual([row for row in report if row.startswith('wireless_child_log=')],
                                     [f'wireless_child_log={name} status={status}'
                                      for name, status in zip(members, statuses) if status])

    def test_child_log_export_masks_mac_and_ip(self):
        """H14: the AP child logs (hostapd, udhcpd) carry the peer's MAC and the
        phone's leased IP. The awk that screens them for the export must mask
        both, not drop only credential lines. Run the REAL awk text from
        waa_export.sh, so a change of the filter changes this test."""
        script = (Path(__file__).resolve().parents[2] / 'packaging/waa_export.sh').read_text()
        m = re.search(r'tail -c "\$cap" "\$file" \| awk[^\n]*\'(.*?)\'\s*>\s*"\$wireless/\$member"',
                      script, re.S)
        self.assertIsNotNone(m, 'the child-log screening awk changed shape')
        awk = m.group(1)
        sample = ('wlan0: STA 6a:11:22:33:44:55 WPA: group key handshake completed (RSN)\n'
                  'wlan0: AP-STA-CONNECTED 6a:11:22:33:44:55\n'
                  'udhcpd: sending OFFER of 192.168.53.100\n')
        out = subprocess.run(['awk', '-v', 'creds=/dev/null', '-v', 'cap=32768', '-v', 'bytes=100', awk],
                             input=sample, capture_output=True, text=True, check=True).stdout
        self.assertNotIn('6a:11:22:33:44:55', out)
        self.assertIn('xx:xx:xx:xx:xx:xx', out)
        self.assertNotIn('192.168.53.100', out)
        self.assertIn('x.x.x.x', out)

    def test_dead_daemon_is_recorded_with_its_last_row(self):
        # adv2 E6: SAVE LOGS says the daemon was not running, quotes its last
        # own row and the guard's record of its death in this boot. adv2 E5:
        # the first-failure snapshot is exported; the negative control covers it.
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        key = b'0f1e2d3c4b5a69788796a5b4c3d2e1f0'
        (state / 'credentials').write_bytes(b'Mazda-AA-0badc0de\n' + key + b'\n')
        (state / 'lock').write_bytes(b'')
        (state / 'daemon.log').write_text('100 startup boot=x\n200 ap_ready ip=192.168.53.1\n')
        (state / 'state').write_text('a1234567-0123-4321-aaaa-bbbbbbbbbbbb 0 0 0 0 boot 0 0\n')
        boot = (f.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
        (state / 'daemon.died').write_text(f'daemon_gone boot=old-boot mono_ms=1\n'
                                           f'daemon_gone boot={boot} mono_ms=250 boottime_ms=250 realtime_ms=9 guard_pid=7\n')
        first = b'waa-snapshot-v1 boot=x\nevent=tcp-timeout\n[end]\n'
        (state / 'volatile.first').write_bytes(first)
        with f.archive(f.run_export()) as tar:
            text = tar.extractfile(f.member(tar, 'wireless-daemon.txt')).read().decode()
            self.assertEqual(text, f'daemon_running_at_save=no\nlog_boot=a1234567-0123-4321-aaaa-bbbbbbbbbbbb\n'
                             f'current_boot={boot}\ndaemon_last_row=200 ap_ready ip=192.168.53.1\n'
                             f'daemon_died=daemon_gone boot={boot} mono_ms=250 boottime_ms=250 realtime_ms=9 guard_pid=7\n')
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/volatile.first')).read(), first)
        # adv3 D6: a lock that cannot be opened for writing (read-only state)
        # is not a running daemon; one that cannot be opened at all is unknown.
        for mode, word in ((0o400, 'no'), (0o000, 'unknown')):
            (state / 'lock').chmod(mode)
            existing = set(f.dest.glob('*.partial'))
            f.run_export()  # the stop itself cannot take a read-only lock: a partial archive
            archive, = set(f.dest.glob('*.partial')) - existing
            with tarfile.open(archive) as tar:
                text = tar.extractfile(f.member(tar, 'wireless-daemon.txt')).read().decode()
            self.assertTrue(text.startswith(f'daemon_running_at_save={word}\n'), text)
            self.assertIn('daemon_last_row=200 ap_ready ip=192.168.53.1\n', text)
        (state / 'lock').chmod(0o600)
        # A first-failure copy holding the key fails the export, never leaks it.
        (state / 'volatile.first.1').write_bytes(b'waa-snapshot-v1 boot=y\n' + key.upper() + b'\n[end]\n')
        existing = set(f.dest.glob('*.partial'))
        self.assertNotEqual(f.run_export().returncode, 0)
        archive, = set(f.dest.glob('*.partial')) - existing
        with tarfile.open(archive) as tar:
            for m in tar:
                if m.isfile():
                    body = tar.extractfile(m).read()
                    self.assertNotIn(key, body.lower(), m.name)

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
        # A start the launcher refused (car boot 109) names only that stage.
        partial.unlink()
        (f.base / 'guard/waa-startup').write_text(
            'boot=a1234567-0123-4321-aaaa-bbbbbbbbbbbb refused\nfailed=launch_sm_argv\n')
        self.assertNotEqual(f.run_export().returncode, 0)
        partial, = f.dest.glob('*.partial')
        with tarfile.open(partial) as tar:
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/startup-stage.txt')).read(), b'refused\n')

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

    def test_verified_save_preserves_legacy_markers_and_reverifies(self):
        """An old wireless stop marker is part of the verified inventory."""
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        latch, bt = state / 'disable-next-start', state / 'bt-fail'
        product = f.base / 'logs/disable-next-start'
        latch.write_text('reason=reset-in-wireless-boot boot=x\n')
        bt.write_text('reason=bds-restarted boot=x count=1\n')
        product.write_text('runtime\n')
        boot = (f.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
        (f.base / 'logs/capture.done').write_text(boot + '\n')

        def save():
            for old in f.dest.glob('mx5dr-logs-*'):
                old.unlink()
            r = f.run_export()
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('wireless_export=verified', r.stdout)
            archive, = f.dest.glob('mx5dr-logs-*.tar')
            return archive

        def prune(archive):
            return subprocess.run(['sh', str(f.fixture.bundle / 'prune_logs.sh'), str(archive)],
                                  env=f.env, capture_output=True, text=True, timeout=30)
        # the marker changed after the save: not what was exported, nothing cleared
        archive = save()
        latch.write_text('reason=reset-in-wireless-boot boot=y\n')
        r = prune(archive)
        self.assertNotEqual(r.returncode, 0, r.stdout)
        self.assertTrue(latch.exists())
        # verified, but a later check of the same run fails (a journal grew after the export):
        # nothing is deleted and the marker is not consumed by the incomplete save
        archive = save()
        journal = f.base / 'logs/trace.0.jsonl'
        journal.write_bytes(journal.read_bytes() + b'one more row\n')
        r = prune(archive)
        self.assertNotEqual(r.returncode, 0, r.stdout)
        self.assertIn('is not in the archive with its current size; nothing deleted', r.stderr)
        self.assertNotIn('waa_latch=', r.stdout)
        self.assertTrue(latch.exists())
        # every check passed but removing the exported journal fails (I/O error): prune fails,
        # nothing says cleared and the marker stays (codex-b round 5 finding 1)
        tools = f.root.parent / 'faulty-tools'
        tools.mkdir(exist_ok=True)
        (tools / 'rm').write_text('#!/bin/sh\ncase "$*" in *trace.*.jsonl*) echo "rm: I/O error" >&2; exit 1;; esac\nexec /bin/rm "$@"\n')
        (tools / 'rm').chmod(0o755)
        faulty = dict(f.env, PATH=str(tools) + os.pathsep + f.env['PATH'])
        r = subprocess.run(['sh', str(f.fixture.bundle / 'prune_logs.sh'), str(save())],
                           env=faulty, capture_output=True, text=True, timeout=30)
        self.assertNotEqual(r.returncode, 0, r.stdout)
        self.assertIn('then failed at trace.0.jsonl', r.stderr)
        self.assertNotIn('waa_latch=', r.stdout)
        self.assertTrue(latch.exists())
        archive = save()
        saved_marker = latch.read_bytes()
        for _ in range(2):
            r = prune(archive)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(latch.read_bytes(), saved_marker)
        self.assertTrue(bt.exists())
        self.assertEqual(product.read_text(), 'runtime\n')

    def test_verified_save_keeps_stop_markers_of_other_reasons(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        latch = state / 'disable-next-start'
        boot = (f.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
        (f.base / 'logs/capture.done').write_text(boot + '\n')
        for reason in ('bt-fail-write-failed', 'pin-failed', 'credentials-unavailable'):
            with self.subTest(reason=reason):
                latch.write_text('reason=%s boot=x\n' % reason)
                for old in f.dest.glob('mx5dr-logs-*'):
                    old.unlink()
                r = f.run_export()
                self.assertIn('wireless_export=verified', r.stdout, r.stderr)
                archive, = f.dest.glob('mx5dr-logs-*.tar')
                r = subprocess.run(['sh', str(f.fixture.bundle / 'prune_logs.sh'), str(archive)],
                                   env=f.env, capture_output=True, text=True, timeout=30)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertEqual(latch.read_text(), 'reason=%s boot=x\n' % reason)

    # Owner 2026-11-21: the stock log segments the daemon kept on flash go
    # whole into the private bundle; only a verified, synced save deletes them
    # from the car, exactly those it holds.
    OLD_BOOT = 'a1234567-0123-4321-aaaa-bbbbbbbbbbbb'

    def kept_segments(self, state, count=3, first=1):
        keep = state / 'oem'
        keep.mkdir(mode=0o700, exist_ok=True)
        files = {}
        for seq in range(first, first + count):
            name = '%06d.%s.log_%04d.tar.gz' % (seq, self.OLD_BOOT, seq)
            data = bytes([seq]) * (20000 + seq) + b'\x1f\x8b raw'
            (keep / name).write_bytes(data)
            files[name] = data
        return keep, files

    def test_kept_stock_segments_travel_whole_then_leave_the_car(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        (state / 'daemon.log').write_text('100 oem_keep why=tick kept=log_0001.tar.gz:20001\n')
        keep, files = self.kept_segments(state)
        (keep / '.000004.part').write_bytes(b'copy in progress')
        r = f.run_export()
        self.assertIn('wireless_export=verified', r.stdout, r.stderr)
        self.assertIn('wireless_oem_released=3 bytes=%d' % sum(map(len, files.values())), r.stdout)
        archive, = f.dest.glob('mx5dr-logs-*.tar')
        first = archive.read_bytes()
        with f.archive(r) as tar:
            for name, data in files.items():
                self.assertEqual(tar.extractfile(f.member(tar, 'wireless/oem-' + name)).read(), data)
            self.assertFalse(any('000004' in m.name for m in tar))
            report = tar.extractfile(f.member(tar, 'collection.txt')).read().decode()
            self.assertIn('wireless_oem_kept=3 bytes=%d\n' % sum(map(len, files.values())), report)
        self.assertEqual(sorted(p.name for p in keep.iterdir()), ['.000004.part'])
        # A later (ordinary) start's save: the next kept segments, an earlier
        # archive on the stick never overwritten.
        (keep / '.000004.part').unlink()
        keep, files = self.kept_segments(state, count=2, first=4)
        r = f.run_export()
        self.assertIn('wireless_oem_released=2 ', r.stdout, r.stderr)
        self.assertEqual(list(keep.iterdir()), [])
        self.assertEqual(len(list(f.dest.glob('mx5dr-logs-*.tar'))), 2)
        self.assertEqual(archive.read_bytes(), first)
        r = f.run_export()
        self.assertIn('wireless_oem_released=0 bytes=0', r.stdout, r.stderr)

    def saved_report(self, f):
        for old in f.dest.glob('mx5dr-logs-*'):
            old.unlink()
        r = f.run_export()
        self.assertIn('wireless_export=verified', r.stdout, r.stderr)
        with f.archive(r) as tar:
            return tar.extractfile(f.member(tar, 'collection.txt')).read().decode()

    def car_awk(self, f, dead_on=None):
        """Every awk of the save is the car's BusyBox 1.19.2 awk under qemu-arm.
        dead_on: an awk program holding this text exits 1 without output, as
        the car's awk did on the coverage program (below)."""
        tools = f.root.parent / 'car-awk'
        tools.mkdir()
        dead = ('case "$*" in *%s*) echo "awk: Call to undefined function" >&2; exit 1;; esac\n'
                % dead_on) if dead_on else ''
        (tools / 'awk').write_text('#!/bin/sh\n%sexec %s awk "$@"\n' % (dead, shlex.join(
            [QEMU, '-L', str(CAR_BUSYBOX.parent.parent), str(CAR_BUSYBOX)])))
        (tools / 'awk').chmod(0o755)
        f.env['PATH'] = str(tools) + os.pathsep + f.env['PATH']
        # The stock awk reads "name (" as a call of a function "name".
        probe = subprocess.run(['awk', 'BEGIN { a = "x"; b = a ("y") }'], env=f.env,
                               capture_output=True, text=True)
        self.assertIn('Call to undefined function', probe.stderr, 'not the stock awk')

    @unittest.skipIf(CAR_SKIP, f'SKIP stock segment coverage on the car BusyBox awk: {CAR_SKIP}')
    def test_save_names_the_stock_segments_it_lacks(self):
        # Car boot 109 (2026-12-05): no daemon ran, nothing kept the ring's
        # oldest segments, and the save said wireless_oem_kept=0 beside
        # wireless_complete=yes. The save now names the stock segments of
        # each boot it holds neither kept nor from the ring, and is partial.
        # The car's BusyBox 1.19.2 awk runs it: it read "out (" in the first
        # version as a call, died, and the save said complete=yes anyway
        # (qemu run mba-runs/q-1219-220917-893293, 2026-12-19).
        f = self.fixture(test_debug_export.DebugExportTests)
        self.car_awk(f)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        boot = (f.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
        ring = f.root / 'var/log/running_log'
        ring.mkdir(parents=True)
        (ring / 'log').write_text('live\n')
        for n in (11, 12):
            (ring / ('log_%04d.tar.gz' % n)).write_bytes(bytes([n]) * 1000)
        report = self.saved_report(f)
        self.assertIn('wireless_oem_missing.%s=0000-0010\n' % boot, report)
        self.assertIn('wireless_oem_complete=no\n', report)
        # (diagnostic_partial=1 follows; this fixture is partial anyway.)
        # Kept 0000-0010 of this boot and the ring's 0011-0012: whole.
        keep = state / 'oem'
        keep.mkdir(mode=0o700)
        for n in range(11):
            (keep / ('%06d.%s.log_%04d.tar.gz' % (n + 1, boot, n))).write_bytes(b'k' * 100)
        report = self.saved_report(f)
        self.assertNotIn('wireless_oem_missing', report)
        self.assertIn('wireless_oem_complete=yes\n', report)
        # An earlier boot's kept segments say what of that boot is gone.
        for seq, n in ((12, 0), (13, 2), (14, 3), (15, 5)):
            (keep / ('%06d.%s.log_%04d.tar.gz' % (seq, self.OLD_BOOT, n))).write_bytes(b'o' * 100)
        report = self.saved_report(f)
        self.assertIn('wireless_oem_missing.%s=0001,0004\n' % self.OLD_BOOT, report)
        self.assertIn('wireless_oem_complete=no\n', report)

    @unittest.skipIf(CAR_SKIP, f'SKIP stock segment coverage on the car BusyBox awk: {CAR_SKIP}')
    def test_save_whose_coverage_check_died_is_not_complete(self):
        # The coverage awk died on the car's awk and printed nothing, which
        # read as "nothing missing". A check that did not finish says so.
        f = self.fixture(test_debug_export.DebugExportTests)
        self.car_awk(f, dead_on='wireless_oem_missing')
        (f.base.parent / 'waa').mkdir(mode=0o700)
        report = self.saved_report(f)
        self.assertIn('wireless_oem_check=failed\nwireless_oem_complete=no\n', report)
        self.assertNotIn('wireless_oem_complete=yes', report)

    def test_refused_launch_reports_missing_tail_through_stock_count(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        boot = (f.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
        startup = f.base / 'guard/waa-startup'
        startup.write_text(f'boot={boot} refused\nfailed=launch_sm_argv\n')
        ring = f.root / 'var/log/running_log'
        ring.mkdir(parents=True)
        # process-log advances the four-byte LE next index only after closing
        # an archive (car boot 109, snapshot.c:ring_committed). The keeper
        # stopped before 0001, which exceeds the ordinary export's 128 KiB.
        (ring / 'count.bin').write_bytes((2).to_bytes(4, 'little'))
        (ring / 'log_0001.tar.gz').write_bytes(b'x' * 145063)
        keep = state / 'oem'
        keep.mkdir(mode=0o700)
        (keep / f'000001.{boot}.log_0000.tar.gz').write_bytes(b'kept')
        report = self.saved_report(f)
        self.assertIn(f'wireless_oem_missing.{boot}=0001\n', report)
        self.assertIn('wireless_oem_complete=no\n', report)
        # The first save released 0000. Even an empty listing has a known tail.
        self.assertIn(f'wireless_oem_missing.{boot}=0000-0001\n', self.saved_report(f))
        startup.write_text('boot=earlier refused\nfailed=launch_sm_argv\n')
        self.assertNotIn('wireless_oem_missing', self.saved_report(f))

    def test_save_skips_the_stock_segment_still_being_compressed(self):
        # process-log compresses straight into log_NNNN.tar.gz and advances
        # count.bin only afterwards (snapshot.c ring_committed). A save in
        # that window copied a truncated 0001 and said complete (review
        # cand2-1614 finding 3). A segment at or above count.bin is not read;
        # one that completes during the save is named missing.
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        boot = (f.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
        (f.base / 'guard/waa-startup').write_text(f'boot={boot} refused\nfailed=launch_sm_argv\n')
        ring = f.root / 'var/log/running_log'
        ring.mkdir(parents=True)
        (ring / 'log').write_text('live\n')
        keep = state / 'oem'
        keep.mkdir(mode=0o700)

        def save():
            (ring / 'count.bin').write_bytes((1).to_bytes(4, 'little'))
            (ring / 'log_0001.tar.gz').write_bytes(b'half' * 2500)
            (keep / f'000001.{boot}.log_0000.tar.gz').write_bytes(b'kept')
            report = self.saved_report(f)
            self.assertIn('oem_logs.running.log_0001.tar.gz=open next=1\n', report)
            self.assertNotIn('log_0001.tar.gz=tail_captured', report)
            return report
        self.assertIn('wireless_oem_complete=yes\n', save())
        # The compressor finishes 0001 while the save copies the ring's files.
        commands = f.root / 'commands'
        commands.mkdir()
        (commands / 'tail').write_text(
            '#!/bin/sh\nfor a; do last=$a; done\n'
            'case "$last" in */running_log/count.bin) printf "\\002\\000\\000\\000" > %s;; esac\n'
            'exec %s "$@"\n' % (shlex.quote(str(ring / 'count.bin')), shlex.quote(shutil.which('tail'))))
        (commands / 'tail').chmod(0o755)
        f.env['PATH'] = str(commands) + os.pathsep + os.environ['PATH']
        report = save()
        self.assertIn(f'wireless_oem_missing.{boot}=0001\n', report)
        self.assertIn('wireless_oem_complete=no\n', report)

    def test_a_segment_kept_after_the_listing_stays_for_the_next_save(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        keep, files = self.kept_segments(state, count=2)
        late = keep / ('000003.%s.log_0003.tar.gz' % self.OLD_BOOT)
        commands = f.root / 'commands'
        commands.mkdir()
        (commands / 'cp').write_text('#!/bin/sh\ncase "$1" in */oem/000002.*) printf late > "%s";; esac\n'
                                     'exec /bin/cp "$@"\n' % late)
        (commands / 'cp').chmod(0o755)
        f.env['PATH'] = str(commands) + os.pathsep + os.environ['PATH']
        r = f.run_export()
        self.assertIn('wireless_oem_released=2 ', r.stdout, r.stderr)
        self.assertEqual(list(keep.iterdir()), [late])

    def test_incomplete_save_deletes_no_kept_segment(self):
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        keep, files = self.kept_segments(state)
        # A daemon that does not stop: a partial archive only.
        f.env['MX5DR_FIXTURE_STOP_WAIT'] = '0'
        with (state / 'lock').open('w') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            r = f.run_export()
        self.assertNotEqual(r.returncode, 0)
        self.assertNotIn('wireless_oem_released', r.stdout)
        self.assertEqual({p.name: p.read_bytes() for p in keep.iterdir()}, files)
        del f.env['MX5DR_FIXTURE_STOP_WAIT']
        # Too little room on the USB for three copies of the bundle.
        fake = f.root / 'fakedf'
        fake.mkdir()
        (fake / 'df').write_text('#!/bin/sh\necho "Filesystem 1024-blocks Used Available Capacity Mounted"\n'
                                 'echo "fake 99999 1 100 1% /"\n')
        (fake / 'df').chmod(0o755)
        f.env['PATH'] = str(fake) + os.pathsep + os.environ['PATH']
        r = f.run_export()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual({p.name: p.read_bytes() for p in keep.iterdir()}, files)
        # The final archive cannot be published: nothing verified, nothing deleted.
        f.env['PATH'] = os.environ['PATH']
        mv = fake / 'mv'
        mv.write_text('#!/bin/sh\ncase "$1" in *.tar.partial) exit 1;; esac\nexec /bin/mv "$@"\n')
        mv.chmod(0o755)
        (fake / 'df').unlink()
        f.env['PATH'] = str(fake) + os.pathsep + os.environ['PATH']
        r = f.run_export()
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual({p.name: p.read_bytes() for p in keep.iterdir()}, files)

    def test_verified_purge_rechecks_bytes_and_processes(self):
        f = self.fixture(test_purge.PurgeTests)
        f.install_and_uninstall('--mode=SHADOW')
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        log = state / 'daemon.log'
        log.write_bytes(b'original')
        # The keeper's floor marker stays after a save; REMOVE takes the directory.
        (state / 'oem').mkdir(mode=0o700)
        (state / 'oem/.floor').write_text(self.OLD_BOOT + '\n')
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

    @unittest.skipIf(CAR_SKIP, f'SKIP save after stop on the car BusyBox: {CAR_SKIP}')
    def test_save_after_stop_finds_the_menu_lock_free_on_the_cars_busybox(self):
        """Car, v1.6.0: every SAVE LOGS of a wireless start ended "Another installer or USB
        export is active". The stop ran "busybox timeout ... ap.sh down" under the menu lock;
        the car's timeout leaves a watcher that inherits the lock and lives up to a second
        longer, and the export starts within that second. Fixtures skipped the lock and
        faked the applet, so this runs the car's sequence with both real."""
        f = self.fixture(test_debug_export.DebugExportTests)
        state = f.base.parent / 'waa'
        state.mkdir(mode=0o700)
        (state / 'daemon.log').write_text('evidence\n')
        ap = self.stopped_ap(f)
        (ap / 'hostapd.log').write_bytes(b'wlan0: AP-STA-CONNECTED 02-00-00-00-00-37\n'
                                         b'unknown proprietary detail\n')
        (ap / 'dhcp.log').write_bytes(b'Sending ACK to 192.0.2.37 (Cabin Violet)\n')
        (f.root / 'tmp').mkdir(exist_ok=True)                         # home of the menu lock
        f.env['MX5DR_FIXTURE_MOUNT_LOCK'] = '1'
        boot = (f.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
        (f.base / 'logs/capture.done').write_text(boot + '\n')
        r = subprocess.run(['sh', str(f.fixture.bundle / 'finish_capture.sh')], env=f.env,
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('waa_stop=not_running', r.stdout)
        r = f.run_export()   # at once, as the menu does
        self.assertNotIn('Another installer or USB export is active', r.stderr)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('wireless_export=verified', r.stdout)
        with f.archive(r) as tar:
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/hostapd.log')).read(),
                             b'AP-STA-CONNECTED\nunclassified_lines=1\n')
            self.assertEqual(tar.extractfile(f.member(tar, 'wireless/dhcp.log')).read(), b'Sending ACK\n')
        # and the lifetime lock does not read as a running daemon
        with (state / 'lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)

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
