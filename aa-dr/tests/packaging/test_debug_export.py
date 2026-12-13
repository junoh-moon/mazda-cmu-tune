"""Recovery archive contents and failure behavior with authored filesystems."""
import hashlib
import os
from pathlib import Path
import subprocess
import tarfile
import time
import unittest

import test_synthetic_install


class DebugExportTests(unittest.TestCase):
    def setUp(self):
        self.fixture = test_synthetic_install.SyntheticPackagingTests()
        self.addCleanup(self.fixture.doCleanups)
        self.fixture.setUp()
        self.fixture.run_script('install.sh', '--mode=SHADOW')
        self.root = self.fixture.root
        self.base = self.root / 'data_persist/mx5-aa-dr'
        self.dest = Path(self.fixture.tmp.name) / 'usb'
        self.dest.mkdir()
        self.env = dict(os.environ, MX5DR_FIXTURE_ROOT=str(self.root))
        (self.base / 'guard/arm').write_bytes(b'retained arm\n')
        (self.base / 'logs/trace.0.jsonl').write_bytes(b'raw input\n')
        (self.root / 'proc/self').mkdir(parents=True)
        (self.root / 'proc/self/mounts').write_text('tmpfs /tmp tmpfs rw 0 0\n')
        (self.root / 'proc/mounts').symlink_to('self/mounts')
        (self.root / 'proc/uptime').write_text('123.45 0.00\n')

    def run_export(self):
        return subprocess.run(['sh', str(self.fixture.bundle / 'export_logs.sh'),
                               str(self.dest)], capture_output=True, text=True,
                              env=self.env, timeout=20)

    def archive(self, result):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        archive, = self.dest.glob('mx5dr-logs-*.tar')
        self.assertEqual(hashlib.sha256(archive.read_bytes()).hexdigest(),
                         archive.with_suffix('.tar.sha256').read_text().split()[0])
        self.assertFalse(list(self.dest.glob('mx5dr-diagnostics-*')))
        return tarfile.open(archive)

    def member(self, tar, suffix):
        matches = [m for m in tar.getmembers() if m.name.endswith('/' + suffix)]
        self.assertEqual(len(matches), 1, (suffix, tar.getnames()))
        return matches[0]

    def test_entire_installation_and_current_oem_files_keep_bytes_and_metadata(self):
        (self.base / 'unexpected-owned-file').write_bytes(b'extra evidence')
        (self.base / 'guard/arm').chmod(0o600)
        files = [p for p in self.base.rglob('*') if p.is_file()]
        files += [self.fixture.autostart, self.fixture.sm, self.fixture.wcp]
        before = {p: (p.read_bytes(), p.stat().st_mode & 0o777,
                      p.stat().st_uid, p.stat().st_gid) for p in files}
        # v1.0.6 (validation/LOG_COMPRESSION_2026-11-04.md): product binaries
        # identical to the USB bundle are recorded by checksum, not archived.
        bundled = {self.base / name for name in ('libmx5dr.so', 'libmx5dr-vimtap.so', 'libmx5dr-ldstap.so',
                                                 'mx5dr-collector', 'guard/mx5dr-guard', 'tools/mx5dr-sha256')}
        with self.archive(self.run_export()) as tar:
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('installation=tree_except_bundle_copies', report)
            for path, (data, mode, uid, gid) in before.items():
                if path in bundled:
                    rel = path.relative_to(self.base).as_posix()
                    self.assertIn('installation.%s=bundle_copy_not_archived sha256:%s bytes=%d'
                                  % (rel, hashlib.sha256(data).hexdigest(), len(data)), report)
                    self.assertFalse([m for m in tar.getmembers() if m.name.endswith('/mx5-aa-dr/' + rel)])
                    continue
                member = self.member(tar, str(path.relative_to(self.root)))
                self.assertEqual(tar.extractfile(member).read(), data)
                self.assertEqual((member.mode, member.uid, member.gid), (mode, uid, gid))
                self.assertEqual(path.read_bytes(), data)

    def test_save_summary_lists_the_stream_files_with_their_sizes(self):
        # One summary per save in collection.txt: every trace, RAW and
        # collector stream file with its size; other files of logs/ are not
        # listed, a symlink is not read, and more than 64 files are cut.
        # The closed traces that start_collector.sh compresses
        # (trace.4.jsonl.gz and up) are stream files too. The collector files
        # come before the compressed traces and the RAW files, the two
        # families that can be many.
        logs = self.base / 'logs'
        (logs / 'trace.1.jsonl').write_bytes(b'x' * 300)
        (logs / 'trace.4.jsonl.gz').write_bytes(b'g' * 77)
        (logs / 'trace.5.jsonl.gz').write_bytes(b'h' * 1234)
        (logs / 'raw.7.jsonl.gz').write_bytes(b'y' * 41)
        (logs / 'collector.0.jsonl').write_bytes(b'z' * 5)
        (logs / 'collector.2.jsonl.gz').write_bytes(b'')
        (logs / 'trace.9.jsonl').symlink_to(logs / 'trace.1.jsonl')
        (logs / 'g3-heading.v1').write_bytes(b'not a stream\n')
        with self.archive(self.run_export()) as tar:
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
        lines = [line for line in report.splitlines() if line.startswith('save_summary')]
        self.assertEqual(lines, ['save_summary.trace.0.jsonl=bytes=10', 'save_summary.trace.1.jsonl=bytes=300',
                                 'save_summary.collector.0.jsonl=bytes=5', 'save_summary.collector.2.jsonl.gz=bytes=0',
                                 'save_summary.trace.4.jsonl.gz=bytes=77', 'save_summary.trace.5.jsonl.gz=bytes=1234',
                                 'save_summary.raw.7.jsonl.gz=bytes=41', 'save_summary.files=7'])
        self.assertLessEqual(sum(len(line) + 1 for line in lines), 320)

    def test_save_summary_is_bounded_and_says_when_logs_are_missing(self):
        import shutil
        logs = self.base / 'logs'
        for n in range(70):
            (logs / ('raw.%d.jsonl.gz' % n)).write_bytes(b'r')
        (logs / 'collector.0.jsonl').write_bytes(b'cc')
        (logs / 'trace.4.jsonl.gz').write_bytes(b'ggg')
        with self.archive(self.run_export()) as tar:
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
        lines = [line for line in report.splitlines() if line.startswith('save_summary')]
        self.assertEqual(len(lines), 66)
        self.assertEqual(lines[-2:], ['save_summary=truncated file_limit=64', 'save_summary.files=64'])
        # The cut takes RAW files only: the collector file and the compressed trace are listed.
        self.assertEqual(lines[:3], ['save_summary.trace.0.jsonl=bytes=10', 'save_summary.collector.0.jsonl=bytes=2',
                                     'save_summary.trace.4.jsonl.gz=bytes=3'])
        self.assertEqual(len([line for line in lines if line.startswith('save_summary.raw.')]), 61)
        for archive in self.dest.glob('mx5dr-logs-*'):
            archive.unlink()
        shutil.rmtree(logs)
        with self.archive(self.run_export()) as tar:
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
        self.assertEqual([line for line in report.splitlines() if line.startswith('save_summary')],
                         ['save_summary=logs_unavailable'])

    def test_kernel_mount_alias_is_copied_as_bytes_with_current_boot_scope(self):
        with self.archive(self.run_export()) as tar:
            mounts = self.member(tar, 'proc/mounts.txt')
            self.assertTrue(mounts.isfile())
            self.assertEqual(tar.extractfile(mounts).read(), b'tmpfs /tmp tmpfs rw 0 0\n')
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('scope=current_recovery_boot', report)
            self.assertIn('snapshot=sequential_nonatomic', report)

    def test_missing_current_sm_does_not_block_retained_raw_or_autostart(self):
        self.fixture.wcp.unlink()
        with self.archive(self.run_export()) as tar:
            self.assertEqual(tar.extractfile(self.member(tar, 'mx5-aa-dr/logs/trace.0.jsonl')).read(), b'raw input\n')
            self.member(tar, 'usr/bin/autostart')
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('jci/sm/sm_WCP.conf=missing', report)

    def test_empty_or_missing_logs_still_collect_installation(self):
        import shutil
        shutil.rmtree(self.base / 'logs')
        with self.archive(self.run_export()) as tar:
            self.member(tar, 'mx5-aa-dr/guard/arm')
            self.member(tar, 'usr/bin/autostart')

    def test_missing_installation_still_collects_current_startup(self):
        import shutil
        shutil.rmtree(self.base)
        with self.archive(self.run_export()) as tar:
            self.member(tar, 'usr/bin/autostart')
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('installation=missing', report)

    def test_owned_symlink_and_fifo_are_preserved_without_reading_targets(self):
        outside = self.root / 'outside-secret'
        outside.write_bytes(b'must not read this')
        (self.base / 'link').symlink_to(outside)
        os.mkfifo(self.base / 'fifo')
        with self.archive(self.run_export()) as tar:
            self.assertTrue(self.member(tar, 'mx5-aa-dr/link').issym())
            self.assertTrue(self.member(tar, 'mx5-aa-dr/fifo').isfifo())
            self.assertFalse(any(m.name.endswith('/outside-secret') for m in tar))

    def test_stock_last_source_and_resume_lines_are_kept_without_identifiers(self):
        # Survey 2026-11-25 ("rows still missing"): after a SAVE LOGS stop the next
        # boot begins on FM; the stock side's source and resume lines around our
        # stop were not kept. stock-resume.txt: the uptime and the last 12 such
        # lines of the live running log (read only), serial IDs and MACs removed.
        # Line shapes from the stock running log of the 2026-11-24 upload.
        log = self.root / 'var/log/running_log/log'
        log.parent.mkdir(parents=True)
        lines = ['00:00:35.007 BCA[2691] Info (bca_persist_interface.c:1449 bcaSetAllSerialIdInfo) SetAllSerialIdInfo '
                 'SerialID_BufGet count=[%d], SerialId=[], lastVideo=[0], lastAudio=[0]' % n for n in range(14)]
        lines += ['00:00:40.000 OTHER[1] Info (x.c:1 f) unrelated line %d' % n for n in range(50)]
        lines += ['00:01:08.490 BLM_AAPA[3266] Info (AapConnectionManager.cpp:833 FindConnectedDeviceSettings) found '
                  'registered device: Device[0]:serialId=PHONE-SERIAL-1, strSize=8, connectMode=1, lastVideo=1, lastAudio=1 peer=192.0.2.91',
                  '00:01:24.692 MMUI_COMMON[1454] Info (uia_common_lookup_tables.c:753 UIA_COMMON_SetCurrentAudioSource) '
                  'Current Audio Source is =43 token=PrivateLabel',
                  '00:01:24.692 MMUI_AUDIOAGGREGATOR[1454] Info (uia_audioaggregator.c:413 '
                  'AUDIOAGGREGATOR_ConvertAppNameToAudioSourceType) Application name: androidauto peer=PrivateLabel',
                  '01:01:09.100 BLM_AAPA[3266] Info (AapConnectionManager.cpp:900 DeactivateAapSession) '
                  'SaveResumeInfo=2, WaitingAAVideoInFocus=0 peer 0A:1B:2C:3D:4E:5F pin=111111',
                  '01:01:09.200 MMUI_SYSTEM[1454] Info (uia_system_audio_source_manager.c:547 '
                  'UIA_SYSTEM_AudioSourceManager_setLastModeStack) fmradio, NONE, fmradio']
        log.write_text('\n'.join(lines) + '\n')
        with self.archive(self.run_export()) as tar:
            text = tar.extractfile(self.member(tar, 'stock-resume.txt')).read().decode()
        rows = text.splitlines()
        self.assertEqual(rows[0], 'stock_resume.uptime=123.45')
        self.assertEqual(rows[1], 'stock_resume.status=read lines=5')
        self.assertEqual(rows[2:], [
            'stock_resume.line=00:01:08.490 BLM_AAPA FindConnectedDeviceSettings '
            'connectMode=1 lastVideo=1 lastAudio=1',
            'stock_resume.line=00:01:24.692 MMUI_COMMON Current Audio Source is =43',
            'stock_resume.line=00:01:24.692 MMUI_AUDIOAGGREGATOR Application name: androidauto',
            'stock_resume.line=01:01:09.100 BLM_AAPA SaveResumeInfo=2, WaitingAAVideoInFocus=0',
            'stock_resume.line=01:01:09.200 MMUI_SYSTEM fmradio, NONE, fmradio'])
        self.assertNotIn('PHONE-SERIAL', text)
        self.assertNotIn('PrivateLabel', text)
        # No running log: said so.
        log.unlink()
        self.dest = self.dest.parent / 'usb2'
        self.dest.mkdir()
        with self.archive(self.run_export()) as tar:
            text = tar.extractfile(self.member(tar, 'stock-resume.txt')).read().decode()
        self.assertEqual(text, 'stock_resume.uptime=123.45\nstock_resume.status=no_log\n')

    def test_stock_resume_across_last_committed_rotation(self):
        # Boot 89 (2026-12-02): source decision in completed segment 0003,
        # read before the new live log. process-log advances count.bin
        # only after its tar.gz is complete (waa/daemon/snapshot.c). The live
        # row proves the order: archive rows first, then the live tail.
        log = self.root / 'var/log/running_log/log'
        log.parent.mkdir(parents=True)
        for seq, message in ((2, 'ResumeLastMode older'), (3, 'No Resume'),
                             (4, 'ResumeLastMode still being written')):
            log.write_text(f'00:03:00.000 BLM_AAPA[1] Info (x:1 f) {message}\n')
            if seq == 3:
                with log.open('a') as f:
                    f.write('00:03:01.000 MMUI_AUDIOAGGREGATOR[2] Info (x:2 f) Application name: fmradio\n')
            with tarfile.open(log.with_name(f'log_{seq:04d}.tar.gz'), 'w:gz') as tar:
                tar.add(log, arcname='log')
        log.with_name('count.bin').write_bytes((4).to_bytes(4, 'little'))
        log.write_text('00:03:10.000 OTHER[3] Info (x:3 f) unrelated\n'
                       '00:03:11.000 BLM_AAPA[1] Info (x:1 f) ResumeLastMode live\n')
        with self.archive(self.run_export()) as tar:
            rows = tar.extractfile(self.member(tar, 'stock-resume.txt')).read().decode().splitlines()
        self.assertEqual(rows[1:], [
            'stock_resume.status=read lines=3',
            'stock_resume.line=00:03:00.000 BLM_AAPA No Resume',
            'stock_resume.line=00:03:01.000 MMUI_AUDIOAGGREGATOR Application name: fmradio',
            'stock_resume.line=00:03:11.000 BLM_AAPA ResumeLastMode'])

    def test_stock_resume_counts_zero_matches(self):
        log = self.root / 'var/log/running_log/log'
        log.parent.mkdir(parents=True)
        log.write_text('00:03:10.000 OTHER[3] Info (x:3 f) unrelated\n')
        with self.archive(self.run_export()) as tar:
            rows = tar.extractfile(self.member(tar, 'stock-resume.txt')).read().decode().splitlines()
        self.assertEqual(rows[1:], ['stock_resume.status=read lines=0'])

    def test_proc_capture_is_bounded_and_reports_truncation(self):
        (self.root / 'proc/meminfo').write_bytes(b'x' * (256 * 1024))
        with self.archive(self.run_export()) as tar:
            member = self.member(tar, 'proc/meminfo.txt')
            self.assertEqual(member.size, 128 * 1024)
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('proc/meminfo=truncated cut=end kept_bytes=131072\n', report)

    def test_kernel_log_keeps_its_newest_end(self):
        # Car log 2026-11-24: the kernel log of a 62 min drive was cut to its first 128 KiB
        # (it ended at 3122.7 s), the stock USB manager's recovery loop having filled the head.
        # The export runs its commands only on the car (no fixture root), so the real
        # bounded_file and bounded_command of export_logs.sh run here with a stand-in dmesg.
        script = (self.fixture.bundle / 'export_logs.sh').read_text()
        def body(name):
            start = script.index('\n%s() {\n' % name) + 1
            return script[start:script.index('\n}\n', start) + 3]
        work = Path(self.fixture.tmp.name) / 'klog'
        (work / 'stage').mkdir(parents=True)
        lines = b''.join(b'[%9.3f] line %06d\n' % (i / 10.0, i) for i in range(20000))   # about 540 KB
        (work / 'dmesg.txt').write_bytes(lines)
        harness = ('stage=%s; report=%s; diagnostic_partial=0\n' % (work / 'stage', work / 'report') + body('bounded_file')
                   + body('bounded_command') + 'bounded_command kernel-log cat %s\n'
                   'bounded_command short-log printf "x\\n"\nprintf "partial=%%s\\n" "$diagnostic_partial" >> "$report"\n'
                   % (work / 'dmesg.txt'))
        result = subprocess.run(['sh', '-c', harness], capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr)
        kept = (work / 'stage/kernel-log.txt').read_bytes()
        self.assertEqual(len(kept), 128 * 1024)
        self.assertTrue(lines.endswith(kept), kept[-80:])
        report = (work / 'report').read_text()
        self.assertIn('kernel-log=truncated cut=start kept_bytes=131072\n', report)
        self.assertIn('short-log=captured bytes=2\n', report)
        self.assertEqual((work / 'stage/kernel-log.exit').read_text(), '0\n')   # the producer was not cut off

    def test_diagnostic_helper_failure_keeps_partial_output_and_raw(self):
        (self.fixture.bundle / 'startup_diagnostics.sh').write_text(
            '#!/bin/sh\necho partial_fact=retained\necho fixture-helper-secret >&2\nexit 7\n')
        with self.archive(self.run_export()) as tar:
            data = tar.extractfile(self.member(tar, 'startup-diagnostics.txt')).read()
            self.assertIn(b'partial_fact=retained', data)
            self.assertNotIn(b'fixture-helper-secret', data)
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('startup_diagnostics_exit=7', report)
            self.member(tar, 'mx5-aa-dr/logs/trace.0.jsonl')

    def test_absent_testmode_preserves_the_release_diagnostics_directory(self):
        self.assertFalse((self.root / 'data_persist/testmode.conf').exists())
        with self.archive(self.run_export()) as tar:
            self.assertTrue(any(m.isdir() and m.name.endswith('/persist') for m in tar),
                            'missing released diagnostics/persist directory')
            self.assertFalse(any(m.name.endswith('/persist/testmode.conf.txt') for m in tar))
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('persist/testmode.conf=missing', report.splitlines())

    def test_actual_testmode_and_relevant_process_maps_are_collected(self):
        (self.root / 'data_persist/testmode.conf').write_text('TDE_TRIG_TEST_MODE\npassword=fixture-only-value\n')
        process = self.root / 'proc/42'
        process.mkdir()
        (process / 'comm').write_text('sm\n')
        (process / 'cmdline').write_bytes(b'/jci/sm/sm\0-f\0/tmp/mx5dr-trial-abcdef/sm.conf\0--token\0fixture-only-value\0')
        (process / 'maps').write_text('authored mapped libmx5dr.so\n')
        with self.archive(self.run_export()) as tar:
            self.assertEqual(tar.extractfile(self.member(tar, 'persist/testmode.conf.txt')).read(),
                             b'TDE_TRIG_TEST_MODE\n')
            self.assertEqual(tar.extractfile(self.member(tar, 'proc/42/cmdline.txt')).read(),
                             b'sm=unknown\n', 'selected service arguments reached USB')
            self.assertEqual(tar.extractfile(self.member(tar, 'proc/42/maps.txt')).read(),
                             b'authored mapped libmx5dr.so\n')

    def test_missing_process_stats_use_only_the_collection_report(self):
        self.assertFalse(any((self.root / 'proc').glob('[0-9]*/stat')))
        with self.archive(self.run_export()) as tar:
            sidecars = sorted(Path(m.name).name for m in tar
                              if m.name.endswith(('/processes.txt', '/processes.exit')))
            self.assertEqual(sidecars, [], 'empty process capture took space on USB')
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('processes=unavailable', report.splitlines())

    def test_process_list_exposes_ticks_without_helper_arguments(self):
        # Layout from the kernel stat used in tests/car_fixture_test.sh.
        proc = self.root / 'proc/765'
        proc.mkdir()
        (proc / 'stat').write_text('765 (ping) S 1 1 1 0 -1 0 0 0 0 0 123 37 0 0 20 0 1 0 900 1024 11\n')
        (proc / 'cmdline').write_bytes(b'ping\0-c1\000192.0.2.91\0')
        with self.archive(self.run_export()) as tar:
            matches = [m for m in tar if m.name.endswith('/processes.txt')]
            self.assertTrue(matches, 'SAVE missing process identity and ticks')
            self.assertIn(b'765 ping 123 37 11\n', tar.extractfile(matches[0]).read())

    def test_bds_export_recognizes_wcp_with_the_phone_imu(self):
        # edit_bds.awk retains -wcp in the IMU launch on WCP configurations.
        proc = self.root / 'proc/76'
        proc.mkdir()
        (proc / 'comm').write_text('bds\n')
        argv = ['bds', '-interface', 'dbus', '-wcp', '-configFilePath',
                '/data_persist/mx5-aa-dr/bt/BdsConfiguration.xml']
        (proc / 'cmdline').write_bytes(b'\0'.join(x.encode() for x in argv) + b'\0')
        with self.archive(self.run_export()) as tar:
            self.assertEqual(tar.extractfile(self.member(tar, 'proc/76/cmdline.txt')).read(),
                             b'bds=imu\n')

    def test_real_launcher_comm_names_of_the_three_services_are_collected(self):
        # Real CMU form (2026-10-04): comm L_<svc>, argv "/jci/sm/sm_svclauncher -l <svc> ...".
        for pid, name in ((51, 'jciAAPA'), (52, 'jciLDS'), (53, 'jciVBS'), (54, 'jciAudio')):
            process = self.root / 'proc' / str(pid)
            process.mkdir()
            (process / 'comm').write_text('L_' + name + '\n')
            (process / 'cmdline').write_bytes(
                b'\0'.join(x.encode() for x in ['/jci/sm/sm_svclauncher', '-l', name, '/jci/x.so', '0', '-a']) + b'\0')
            (process / 'maps').write_text('authored maps for ' + name + '\n')
        with self.archive(self.run_export()) as tar:
            for pid in (51, 52, 53):
                self.assertEqual(tar.extractfile(self.member(tar, 'proc/%d/maps.txt' % pid)).read(),
                                 b'authored maps for ' + {51: b'jciAAPA', 52: b'jciLDS', 53: b'jciVBS'}[pid] + b'\n')
            self.assertFalse(any('/proc/54/' in m.name for m in tar))

    def test_sm_reset_reports_in_data_are_collected_when_present(self):
        data = self.root / 'data'
        data.mkdir()
        (data / 'thread_info.out').write_text('authored kernel stacks: jciblmVdt futex_wait\n')
        (data / 'unrelated.bin').write_text('must not be collected\n')
        with self.archive(self.run_export()) as tar:
            self.assertIn(b'jciblmVdt futex_wait',
                          tar.extractfile(self.member(tar, 'sm-reports/thread_info.out.txt')).read())
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('sm-reports/thread_info.out.mtime=', report)
            self.assertIn('sm-reports/ps_info.out=missing', report)
            self.assertFalse(any('unrelated' in m.name for m in tar))

    def test_sm_report_mtime_fallback_without_a_readable_guard_record(self):
        # The 2026-11-27 capture's SM thread report survived an earlier boot.
        # Its mtime was even ahead of the wall clock after the clock restarted.
        data = self.root / 'data'
        data.mkdir()
        source = data / 'thread_info.out'
        payload = b'x' * 132000
        source.write_bytes(payload)
        (self.base / 'guard/arm').unlink()  # This fixture's intentionally malformed retained arm.
        # Covering root row in the format of the car's /proc/self/mountinfo.
        (self.root / 'proc/self/mountinfo').write_text('1 0 0:1 / / rw - rootfs rootfs rw\n')
        export_root = self.dest.parent
        now = int(time.time())
        state = self.base / 'guard/persist-state'
        cases = ((-3600, True, False), (3600, True, False), (-10, False, False),
                 (3600, True, True), (-10, False, True))
        for delta, stale, unreadable in cases:
            with self.subTest(mtime_offset=delta, unreadable_state=unreadable):
                if unreadable and not state.exists():
                    state.mkdir()  # Cannot read a directory as a guard record, even as root.
                self.dest = export_root / f'usb-{delta}-{unreadable}'
                self.dest.mkdir()
                os.utime(source, (now + delta, now + delta))
                with self.archive(self.run_export()) as tar:
                    report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
                    self.assertEqual(payload[:131072],
                                     tar.extractfile(self.member(tar, 'sm-reports/thread_info.out.txt')).read())
                    self.assertIn('sm-reports/thread_info.out=truncated cut=end kept_bytes=131072', report)
                    self.assertIn(f'startup_diagnostics_exit={int(unreadable)}', report, tar.extractfile(
                        self.member(tar, 'startup-diagnostics.txt')).read().decode())
                    self.assertEqual(next(line for line in report.splitlines() if line.startswith('diagnostic_partial=')),
                                     f'diagnostic_partial={int(not stale or unreadable)}')
                    self.assertEqual('sm-reports/thread_info.out.boot_scope=stale' in report, stale)

    def test_installed_oem_aa_mod_patch_is_identified_by_hash(self):
        mod = self.root / 'data_persist/oem-aa-mod'
        mod.mkdir(parents=True, exist_ok=True)
        (mod / 'libpatch-blmjciaapa.so').write_bytes(b'authored patch bytes')
        (mod / 'libpatch.conf').write_text('touch = true\nprivate = fixture-only-value\n')
        with self.archive(self.run_export()) as tar:
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            digest = hashlib.sha256(b'authored patch bytes').hexdigest()
            self.assertIn('oem_aa_mod.libpatch-blmjciaapa.so=sha256:%s bytes=20' % digest, report)
            self.assertEqual(tar.extractfile(self.member(tar, 'oem-aa-mod/libpatch.conf.txt')).read(),
                             b'touch = true\n')

    def test_oem_redirect_fifos_are_metadata_only_and_log_tails_are_bounded(self):
        redirects = self.root / 'tmp/redirlogs'
        redirects.mkdir(parents=True)
        for name in ('stdout', 'stderr'):
            os.mkfifo(redirects / name)
        running = self.root / 'var/log/running_log'
        running.mkdir(parents=True)
        (running / 'boot.log').write_bytes(b'x' * (256 * 1024) + b'last failure\n')
        # adv1 C3: the live segment (syslog-ng rotates at 512 KiB) is taken whole.
        live = b'first line of the live segment\n' + b'y' * (500 * 1024) + b'just before SAVE LOGS\n'
        (running / 'log').write_bytes(live)
        # The RAM copy under /tmp/waa-oem is gone: the wireless daemon keeps
        # the segments on flash and they travel in its private bundle (test_waa_capture).
        stale = self.root / 'tmp/waa-oem'
        stale.mkdir(parents=True, mode=0o700)
        (stale / 'log_0007.tar.gz').write_bytes(b'kept archive bytes')
        with self.archive(self.run_export()) as tar:
            self.assertEqual(tar.extractfile(self.member(tar, 'oem-logs/running/log.txt')).read(), live)
            self.assertFalse(any('/incident/' in m.name for m in tar))
            self.assertNotIn('oem_logs.incident', tar.extractfile(self.member(tar, 'collection.txt')).read().decode())
            report = tar.extractfile(self.member(tar, 'collection.txt')).read().decode()
            self.assertIn('tmp/redirlogs/stdout.metadata=fifo', report)
            self.assertFalse(any(m.name.endswith('redirlogs/stdout.txt') for m in tar))
            member = self.member(tar, 'oem-logs/running/boot.log.txt')
            self.assertEqual(member.size, 128 * 1024)
            self.assertTrue(tar.extractfile(member).read().endswith(b'last failure\n'))

    def test_export_never_creates_archive_or_diagnostics_in_persistent_storage(self):
        before = {str(p.relative_to(self.base)) for p in self.base.rglob('*')}
        with self.archive(self.run_export()):
            pass
        self.assertEqual(before, {str(p.relative_to(self.base)) for p in self.base.rglob('*')})

    def test_detached_destination_never_receives_fallback_writes(self):
        import shutil
        commands = Path(self.fixture.tmp.name) / 'commands'
        commands.mkdir()
        # Model the mount pathname changing after export enters the USB.
        # Holding the directory as cwd must keep all writes on that original
        # filesystem. This is not a physical USB unplug or remount test.
        wrapper = commands / 'mkdir'
        wrapper.write_text('#!/bin/sh\n'
            'if [ ! -e "$DETACH_MARKER" ]; then\n'
            '  touch "$DETACH_MARKER"\n'
            '  mv "$DETACH_DEST" "$DETACH_DEST.detached"\n'
            '  "$REAL_MKDIR" "$DETACH_DEST"\n'
            'fi\nexec "$REAL_MKDIR" "$@"\n')
        wrapper.chmod(0o755)
        self.env.update(PATH=str(commands) + os.pathsep + os.environ['PATH'],
                        REAL_MKDIR=shutil.which('mkdir'), DETACH_DEST=str(self.dest),
                        DETACH_MARKER=str(Path(self.fixture.tmp.name) / 'detached'))
        result = self.run_export()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(list(self.dest.iterdir()), [])
        detached = self.dest.with_name(self.dest.name + '.detached')
        self.assertTrue(list(detached.glob('mx5dr-logs-*.tar.partial')))
        self.assertTrue((self.base / 'logs/trace.0.jsonl').is_file())


if __name__ == '__main__':
    unittest.main()
