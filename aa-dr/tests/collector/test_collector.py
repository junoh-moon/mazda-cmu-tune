"""Independent-process host fixtures; no OEM firmware or vehicle is executed."""
import gzip
import json
import os
from pathlib import Path
import signal
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

REPO = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get('MX5DR_TEST_BUILD', REPO / 'build'))
COLLECTOR = BUILD / 'test_collector'
FAKE_BCA = BUILD / 'fake_bca'
# Deadlock watchdog for fixture events and process completion.
WATCHDOG_S = 120
BUS_CONF = '''<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><type>session</type><listen>unix:path={path}</listen><auth>EXTERNAL</auth>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy>
</busconfig>
'''


class StuckBus:
    """A unix socket in place of the service-bus dbus-daemon: it accepts and
    then never answers SASL ('silent'), or answers SASL and never answers
    Hello ('auth_only'). Records the duration of every connection."""
    def __init__(self, path, kind):
        self.kind, self.conns = kind, []
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(str(path))
        self.srv.listen(64)
        threading.Thread(target=self.accept_loop, daemon=True).start()

    def accept_loop(self):
        while True:
            try:
                c, _ = self.srv.accept()
            except OSError:
                return
            rec = {'accept': time.monotonic(), 'eof': None, 'sock': c}
            self.conns.append(rec)
            threading.Thread(target=self.serve, args=(rec,), daemon=True).start()

    def serve(self, rec):
        c, buf, authed = rec['sock'], b'', False
        try:
            while True:
                chunk = c.recv(4096)
                if not chunk:
                    break
                if self.kind != 'auth_only' or authed:
                    continue
                buf += chunk
                while b'\r\n' in buf:
                    line, buf = buf.split(b'\r\n', 1)
                    line = line.lstrip(b'\0')
                    if line.startswith(b'AUTH'):
                        c.sendall(b'OK ' + b'0123456789abcdef' * 2 + b'\r\n')
                    elif line.startswith(b'NEGOTIATE_UNIX_FD'):
                        c.sendall(b'AGREE_UNIX_FD\r\n')
                    elif line.startswith(b'BEGIN'):
                        authed = True
                        break
                    else:
                        c.sendall(b'ERROR\r\n')
        except OSError:
            pass
        rec['eof'] = time.monotonic()

    def close(self):
        self.srv.close()
        for rec in self.conns:
            try:
                rec['sock'].close()
            except OSError:
                pass


def polling_imports(report):
    # nm suffixes symbol versions with @. Registering a child cleanup callback
    # is not an import of fork(): match functions, not substrings of the report.
    symbols = {line.split()[-1].split('@', 1)[0]
               for line in report.splitlines() if line.split()}
    calls = {'fork', 'vfork', '__fork', '__libc_fork', 'posix_spawn',
             'posix_spawnp', 'waitpid', '__waitpid'}
    return {name for name in symbols if name.startswith('dbus_') or name in calls}


class CollectorTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / 'logs').mkdir()
        self.config = self.root / 'mx5dr.conf'
        self.config.write_text('mode=OBSERVE\nmax_log_bytes=65536\nmax_log_files=2\nsample_ms=500\n')
        self.cmd = [str(COLLECTOR), '--root', str(self.root), '--bus-address',
                    'unix:path=' + str(self.root / 'missing-bus')]

    def rows(self):
        result = []
        for path in sorted((self.root / 'logs').glob('collector.*.jsonl'), reverse=True):
            result.extend(json.loads(line) for line in path.read_text().splitlines())
        return result

    def wait_boot(self, process):
        deadline = time.monotonic() + WATCHDOG_S
        while time.monotonic() < deadline:
            if (self.root / 'logs/collector.0.jsonl').exists():
                if 'collector_boot' in (self.root / 'logs/collector.0.jsonl').read_text():
                    return
            self.assertIsNone(process.poll())
            time.sleep(.02)
        self.fail('collector did not boot')

    def spawn(self, *args):
        process = subprocess.Popen(self.cmd + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        def cleanup():
            if process.poll() is None:
                process.kill()
            process.communicate(timeout=WATCHDOG_S)
        self.addCleanup(cleanup)
        return process

    def test_bus_disconnected_records_unknown_producer_time(self):
        p = self.spawn('--samples', '1')
        p.communicate(timeout=WATCHDOG_S)
        self.assertEqual(p.returncode, 0)
        rows = self.rows()
        self.assertEqual(rows[0]['kind'], 'collector_boot')
        self.assertEqual(rows[0]['boot_id'], Path('/proc/sys/kernel/random/boot_id').read_text().strip())
        self.assertEqual(rows[-1]['kind'], 'collector_stop')
        for row in rows:
            self.assertEqual(row['stream'], 'collector')
            self.assertEqual(row['collector_pid'], p.pid)
            self.assertGreater(row['observed_at_mono_ns'], 0)
            self.assertIsNone(row['producer_mono_ns'])
            self.assertEqual(row['producer_time_status'], 'unknown')
        self.assertIn('position_poll_error', [row['kind'] for row in rows])
        self.assertFalse(list((self.root / 'logs').glob('trace.*')))

    def test_no_constant_poll_row_and_a_position_row_every_sample(self):
        # The "poll" row only ever said smdb_disabled (the SMDB is not read):
        # 3,650 of 3,650 rows in the 2026-12-05 upload, 1.3 of 6.8 MB. The
        # liveness reader (trial_status.awk) uses the position row that every
        # sample writes, with or without the service bus.
        p = self.spawn('--samples', '7')
        p.communicate(timeout=WATCHDOG_S)
        self.assertEqual(p.returncode, 0)
        rows = self.rows()
        self.assertNotIn('poll', [r['kind'] for r in rows])
        self.assertNotIn('smdb_disabled', (self.root / 'logs/collector.0.jsonl').read_text())
        self.assertEqual(len([r for r in rows if r['kind'] == 'position_poll_error']), 7)
        self.assertEqual(rows[-1]['samples'], 7)

    def long_wait(self):
        """A collector asleep in a 3 s sample wait (its first sample done)."""
        self.config.write_text('mode=OBSERVE\nmax_log_bytes=65536\nmax_log_files=2\nsample_ms=3000\n')
        p = self.spawn()
        deadline = time.monotonic() + WATCHDOG_S
        log = self.root / 'logs/collector.0.jsonl'
        while not (log.exists() and 'position_poll_error' in log.read_text()):
            self.assertLess(time.monotonic(), deadline, 'no first sample')
            self.assertIsNone(p.poll())
            time.sleep(.02)
        return p

    def test_stop_marker_ends_a_long_wait_at_once(self):
        # stop_collector.sh only creates the marker; finish_capture.sh then
        # waits for the PID file to go. The wait must not hide the marker.
        p = self.long_wait()
        started = time.monotonic()
        (self.root / 'logs/collector.stop').mkdir()
        p.communicate(timeout=WATCHDOG_S)
        self.assertLess(time.monotonic() - started, 1.0)
        self.assertEqual(self.rows()[-1]['reason'], 'stop_marker')
        self.assertEqual(self.rows()[-1]['samples'], 1)

    def test_signal_ends_a_long_wait_at_once(self):
        p = self.long_wait()
        started = time.monotonic()
        p.send_signal(signal.SIGTERM)
        p.communicate(timeout=WATCHDOG_S)
        self.assertLess(time.monotonic() - started, 1.0)
        self.assertEqual(p.returncode, 0)
        self.assertEqual(self.rows()[-1]['reason'], 'signal')

    def test_wait_wakes_once_per_sample(self):
        # The receiver is off by default; without it the wait sleeps once per
        # sample instead of 20 times a second (50 ms slices). Voluntary
        # context switches of the main thread count the wake-ups.
        self.config.write_text('mode=OBSERVE\nmax_log_bytes=65536\nmax_log_files=2\nsample_ms=1000\n')
        p = self.spawn()
        self.wait_boot(p)
        status = Path('/proc/%d/status' % p.pid)
        def switches():
            for line in status.read_text().splitlines():
                if line.startswith('voluntary_ctxt_switches:'):
                    return int(line.split()[1])
            self.fail('no voluntary_ctxt_switches')
        before, started = switches(), time.monotonic()
        time.sleep(3)
        after, elapsed = switches(), time.monotonic() - started
        self.assertIsNone(p.poll())
        # One sleep per 1 s sample plus file and bus work: a few per second.
        # 50 ms slices give about 20 per second.
        self.assertLess((after - before) / elapsed, 6, (before, after, elapsed))

    def test_invalid_off_and_production_no_test_overrides(self):
        for config in ('mode=OFF\n', 'mode=ASSIST\n'):
            self.config.write_text(config)
            self.assertEqual(subprocess.run(self.cmd).returncode, 78)
            self.assertFalse((self.root / 'logs/collector.0.jsonl').exists())
        result = subprocess.run([str(BUILD / 'mx5dr-collector-host'), '--root', str(self.root)], capture_output=True)
        self.assertEqual(result.returncode, 64)

    def test_singleton_and_cooperative_stop(self):
        p = self.spawn()
        self.wait_boot(p)
        self.assertEqual(subprocess.run(self.cmd, timeout=WATCHDOG_S).returncode, 73)
        (self.root / 'logs/collector.stop').mkdir()
        p.communicate(timeout=WATCHDOG_S)
        self.assertEqual(p.returncode, 0)
        self.assertEqual(self.rows()[-1]['reason'], 'stop_marker')
        self.assertFalse((self.root / 'logs/collector.pid').exists())
        # Kernel lock is released and stale stop marker cleared on explicit restart.
        again = self.spawn('--samples', '1')
        again.communicate(timeout=WATCHDOG_S)
        self.assertEqual(again.returncode, 0)

    def test_config_off_stops_running_collector(self):
        p = self.spawn()
        self.wait_boot(p)
        self.config.write_text('mode=OFF\n')
        p.communicate(timeout=WATCHDOG_S)
        self.assertEqual(p.returncode, 0)
        self.assertEqual(self.rows()[-1]['reason'], 'config_disabled')

    def test_hang_and_crash_do_not_block_aa_send_or_writer(self):
        p = self.spawn()
        self.wait_boot(p)
        try:
            p.send_signal(signal.SIGSTOP)
            _, status = os.waitpid(p.pid, os.WUNTRACED)
            self.assertTrue(os.WIFSTOPPED(status))
            self.assertEqual(os.WSTOPSIG(status), signal.SIGSTOP)
            # These must complete while the collector is still stopped.
            for test in ([str(BUILD / 'test_journal')], [str(BUILD / 'test_adapter'), 'observe']):
                result = subprocess.run(test, timeout=WATCHDOG_S, capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr)
        finally:
            p.kill()
            p.communicate(timeout=WATCHDOG_S)
        self.assertEqual(p.returncode, -signal.SIGKILL)
        for test in ([str(BUILD / 'test_journal')], [str(BUILD / 'test_adapter'), 'scrub']):
            result = subprocess.run(test, timeout=WATCHDOG_S, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_collector_never_touches_the_stock_smdb_or_other_processes(self):
        # A killed smdb-read can leak libjcismdb's named semaphore and stall
        # jciblmVdt (vehicle reset 2026-10-04). The collector must not read the
        # SMDB, fork, exec, signal or wait on any process.
        imports = subprocess.check_output(['nm', '-u', str(COLLECTOR)], text=True)
        names = {line.split()[-1].split('@')[0] for line in imports.splitlines() if line.strip()}
        for name in ('fork', 'vfork', '__fork', '__libc_fork', 'posix_spawn', 'posix_spawnp',
                     'execv', 'execve', 'execvp', 'execl', 'execlp', 'system', 'popen',
                     'waitpid', '__waitpid', 'wait', 'wait4', 'kill', 'killpg', 'sem_open',
                     'sem_wait', 'sem_post', 'shm_open'):
            with self.subTest(name=name):
                self.assertNotIn(name, names)
        strings = subprocess.check_output(['strings', '-a', str(COLLECTOR)], text=True)
        self.assertNotIn('smdb-read', strings)
        self.assertNotIn('/jci/smdb', strings)
        self.assertNotIn('vdm_vdt_current_data', strings)
        p = self.spawn('--samples', '1')
        p.communicate(timeout=WATCHDOG_S)
        self.assertEqual(p.returncode, 0)
        self.assertIn('position_poll_error', [row['kind'] for row in self.rows()])

    def test_symlink_log_file_and_pid_are_rejected(self):
        target = self.root / 'untouched'
        target.write_text('sentinel')
        (self.root / 'logs/collector.pid').symlink_to(target)
        self.assertEqual(subprocess.run(self.cmd).returncode, 73)
        self.assertEqual(target.read_text(), 'sentinel')
        (self.root / 'logs/collector.pid').unlink()
        (self.root / 'logs/collector.0.jsonl').symlink_to(target)
        self.assertEqual(subprocess.run(self.cmd, timeout=WATCHDOG_S).returncode, 74)
        self.assertEqual(target.read_text(), 'sentinel')

    def test_preload_runtime_has_no_polling_imports(self):
        imports = subprocess.check_output(['nm', '-u', str(BUILD / 'test_journal')], text=True)
        self.assertEqual(polling_imports(imports), set())
        needed = subprocess.check_output(['readelf', '-d', str(BUILD / 'test_journal')], text=True)
        self.assertNotIn('libdbus', needed)
        collector_needed = subprocess.check_output(['readelf', '-d', str(COLLECTOR)], text=True)
        self.assertIn('libdbus', collector_needed)

    def test_atfork_registration_does_not_hide_process_or_dbus_imports(self):
        allowed = ' U __register_atfork@GLIBC_2.3.2\n U pthread_atfork@GLIBC_2.2.5\n'
        self.assertEqual(polling_imports(allowed), set())
        for name in ('fork', 'vfork', '__fork', '__libc_fork', 'posix_spawn',
                     'posix_spawnp', 'waitpid', '__waitpid', 'dbus_connection_send'):
            with self.subTest(name=name):
                self.assertEqual(polling_imports(allowed + ' U ' + name + '@GLIBC_2.4\n'),
                                 {name})

    def test_separate_collector_trace_does_not_create_fake_aa_session(self):
        p = self.spawn('--samples', '1')
        p.communicate(timeout=WATCHDOG_S)
        result = subprocess.run(['python3', str(REPO / 'tools/analyze_logs.py'), '--json', str(self.root / 'logs')],
                                capture_output=True, text=True)
        report = json.loads(result.stdout)
        codes = [issue['code'] for issue in report['issues']]
        self.assertNotIn('missing_boot', codes)
        self.assertNotIn('missing_health', codes)
        self.assertNotIn('unknown_record_kind', codes)
        self.assertIn('no_location_samples', codes)  # Polls do not replace AA evidence.
        self.assertEqual(report['collector']['pids'], [p.pid])

    # ---- bounded service-bus registration (validation/V1_A_PRODUCT_HARDENING_2026-10-18.md) ----
    # dbus_bus_register() waited without limit on a socket that accepts but
    # never answers SASL, and 25 s for an unanswered Hello: position polling
    # and row writing froze. Now 2 s handshake + 1 s Hello per sample.
    def stuck_service_bus(self, kind, attempt_max_s):
        sock = self.root / 'stuckbus'
        stuck = StuckBus(sock, kind)
        self.addCleanup(stuck.close)
        cmd = [str(COLLECTOR), '--root', str(self.root), '--bus-address', 'unix:path=' + str(sock), '--samples', '3']
        started = time.monotonic()
        result = subprocess.run(cmd, capture_output=True, timeout=WATCHDOG_S)
        elapsed = time.monotonic() - started
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = self.rows()
        errors = [r for r in rows if r['kind'] == 'position_poll_error']
        self.assertEqual(len(errors), 3, rows)
        self.assertTrue(all(r['reason'] == 'unavailable' for r in errors))
        self.assertNotIn('poll', [r['kind'] for r in rows])
        self.assertEqual(rows[-1]['kind'], 'collector_stop')
        self.assertEqual(rows[-1]['samples'], 3)
        self.assertGreaterEqual(len(stuck.conns), 3, 'a new connection per sample')
        deadline = time.monotonic() + WATCHDOG_S       # the server threads see EOF after the exit
        while any(rec['eof'] is None for rec in stuck.conns) and time.monotonic() < deadline:
            time.sleep(.02)
        for rec in stuck.conns:
            self.assertIsNotNone(rec['eof'], 'every attempt closed its socket')
            self.assertLessEqual(rec['eof'] - rec['accept'], attempt_max_s)
        self.assertLess(elapsed, 3 * attempt_max_s + 3)

    def test_silent_service_bus_times_out_and_polling_continues(self):
        self.stuck_service_bus('silent', 2.6)

    def test_unanswered_hello_times_out_and_polling_continues(self):
        self.stuck_service_bus('auth_only', 1.6)

    def test_stop_signal_interrupts_a_stuck_handshake(self):
        sock = self.root / 'stuckbus'
        stuck = StuckBus(sock, 'silent')
        self.addCleanup(stuck.close)
        p = subprocess.Popen([str(COLLECTOR), '--root', str(self.root), '--bus-address', 'unix:path=' + str(sock)],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(lambda: (p.poll() is None and p.kill(), p.communicate(timeout=WATCHDOG_S)))
        self.wait_boot(p)
        deadline = time.monotonic() + WATCHDOG_S
        while not stuck.conns:
            self.assertLess(time.monotonic(), deadline, 'no connection attempt')
            time.sleep(.02)
        p.send_signal(signal.SIGTERM)
        p.communicate(timeout=1.5)
        self.assertEqual(p.returncode, 0)
        self.assertEqual(self.rows()[-1]['reason'], 'signal')

    def start_lds_bus(self, *lds_args):
        """A private dbus-daemon and the fake LDS (com.jci.lds.data and
        com.jci.lds.control) on it; returns (bus path, fake process)."""
        bus = self.root / 'bus'
        conf = self.root / 'bus.conf'
        conf.write_text(BUS_CONF.format(path=bus))
        daemon = subprocess.Popen(['dbus-daemon', '--nofork', '--config-file', str(conf)],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(lambda: (daemon.kill(), daemon.wait(timeout=WATCHDOG_S)))
        deadline = time.monotonic() + WATCHDOG_S
        while not bus.exists():
            self.assertLess(time.monotonic(), deadline, 'dbus-daemon did not start')
            time.sleep(.02)
        lds = subprocess.Popen([str(FAKE_BCA), 'unix:path=' + str(bus), '--lds'] + list(lds_args),
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.addCleanup(lambda: (lds.kill(), lds.communicate(timeout=WATCHDOG_S)))
        self.assertTrue(lds.stdout.readline().startswith('ready '))
        return bus, lds

    @unittest.skipUnless(shutil.which('dbus-daemon') and FAKE_BCA.exists(), 'dbus-daemon or build/fake_bca missing')
    def test_owner_and_receiver_rows_only_on_change(self):
        # Every 5th sample asks who owns com.jci.lds.data and which receiver is
        # selected. The 2026-12-05 upload: owner L_jciLDS in 2905 of 2905 rows,
        # receiver 2 (2822) or 0 (83). A row is written only when the answer
        # differs from the last one written.
        bus, lds = self.start_lds_bus('1', '2')
        p = subprocess.Popen([str(COLLECTOR), '--root', str(self.root), '--bus-address', 'unix:path=' + str(bus),
                              '--samples', '21'], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(lambda: (p.poll() is None and p.kill(), p.communicate(timeout=WATCHDOG_S)))
        deadline = time.monotonic() + WATCHDOG_S
        log = self.root / 'logs/collector.0.jsonl'
        while not (log.exists() and '"kind":"receiver_poll"' in log.read_text()):
            self.assertLess(time.monotonic(), deadline, 'no receiver row')
            time.sleep(.02)
        lds.stdin.write('receiver 0\n')
        lds.stdin.flush()
        p.communicate(timeout=WATCHDOG_S)
        self.assertEqual(p.returncode, 0)
        rows = self.rows()
        self.assertEqual(rows[-1]['samples'], 21)
        self.assertEqual([r['receiver'] for r in rows if r['kind'] == 'receiver_poll'], [2, 0])
        owners = [r for r in rows if r['kind'] == 'owner_poll']
        self.assertEqual(len(owners), 1, owners)
        self.assertTrue(owners[0]['owner'].startswith(':'))
        self.assertEqual(len([r for r in rows if r['kind'] == 'position_poll']), 21)

    # ---- coordinate rounding (validation/V1_STABLE_PRIVACY_2026-10-18.md) ----
    @unittest.skipUnless(shutil.which('dbus-daemon') and FAKE_BCA.exists(), 'dbus-daemon or build/fake_bca missing')
    def test_position_poll_coordinates_rounded_to_three_decimals(self):
        bus = self.root / 'bus'
        conf = self.root / 'bus.conf'
        conf.write_text(BUS_CONF.format(path=bus))
        daemon = subprocess.Popen(['dbus-daemon', '--nofork', '--config-file', str(conf)],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(lambda: (daemon.kill(), daemon.wait(timeout=WATCHDOG_S)))
        deadline = time.monotonic() + WATCHDOG_S
        while not bus.exists():
            self.assertLess(time.monotonic(), deadline, 'dbus-daemon did not start')
            time.sleep(.02)
        # Synthetic values (not a place): the fourth decimal decides rounding.
        lds = subprocess.Popen([str(FAKE_BCA), 'unix:path=' + str(bus), '--lds', '12.3456789', '-45.6784999'],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.addCleanup(lambda: (lds.kill(), lds.communicate(timeout=WATCHDOG_S)))
        self.assertTrue(lds.stdout.readline().startswith('ready '))
        cmd = [str(COLLECTOR), '--root', str(self.root), '--bus-address', 'unix:path=' + str(bus), '--samples', '2']
        result = subprocess.run(cmd, capture_output=True, timeout=WATCHDOG_S)
        self.assertEqual(result.returncode, 0, result.stderr)
        text = (self.root / 'logs/collector.0.jsonl').read_text()
        polls = [r for r in self.rows() if r['kind'] == 'position_poll']
        self.assertEqual(len(polls), 2, text[-600:])
        for row in polls:
            self.assertEqual((row['lat'], row['lon']), (12.346, -45.678))
            self.assertEqual((row['mode'], row['heading'], row['kmh']), (2, 87.25, 42.5))
        self.assertIn('"lat":12.346,"lon":-45.678,', text)
        self.assertNotIn('12.3456789', text)
        self.assertNotIn('45.6784999', text)
        # The analyzer still accepts the rounded rows.
        report = json.loads(subprocess.run(['python3', str(REPO / 'tools/analyze_logs.py'), '--json',
                                            str(self.root / 'logs')], capture_output=True, text=True).stdout)
        self.assertNotIn('partial_record', [i['code'] for i in report['issues']])
        self.assertEqual(report['position_poll_modes'], {'2': 2})

    def test_gear_notification_wins_over_query_on_each_owner(self):
        import select
        bus = self.root / 'bus'
        address = 'unix:path=' + str(bus)
        conf = self.root / 'bus.conf'
        conf.write_text(BUS_CONF.format(path=bus))
        daemon = subprocess.Popen(['dbus-daemon', '--nofork', '--config-file', str(conf)])
        self.addCleanup(lambda: (daemon.kill(), daemon.wait()))
        deadline = time.monotonic() + WATCHDOG_S
        while not bus.exists():
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.02)
        self.config.write_text(self.config.read_text().replace('OBSERVE', 'BETA'))
        p = self.spawn('--bus-address', address)
        self.wait_boot(p)

        def worker():
            proc = subprocess.Popen([str(BUILD / 'test_channel'), '--gear', str(self.root)],
                                    stdout=subprocess.PIPE, bufsize=0)
            self.addCleanup(proc.communicate)
            self.addCleanup(proc.terminate)
            return proc

        def observation(proc):
            while True:
                self.assertTrue(select.select([proc.stdout], [], [], WATCHDOG_S)[0],
                                'no gear observation on worker attach')
                line = proc.stdout.readline()
                self.assertTrue(line, 'worker closed before a gear observation')
                stamp, gen, src, value = map(int, line.split())
                if src:
                    return stamp, gen, src, value

        for i, option in enumerate(('--gear', '--gear-cache', '--gear')):
            owner = subprocess.Popen([str(FAKE_BCA), address, option], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, bufsize=0)
            try:
                self.assertTrue(owner.stdout.readline().startswith(b'ready '))
                self.assertTrue(select.select([owner.stdout], [], [], WATCHDOG_S)[0], 'missing GetGearPos')
                self.assertEqual(owner.stdout.readline(), b'gear query\n')
                if i < 2:
                    # BCM has sent all its messages. Attach a worker later,
                    # with no further publication to trigger the handoff.
                    proc = worker()
                stamp, gen, src, value = observation(proc)
                self.assertEqual((src, value), (1, 14) if i == 1 else (2, 4))
                if i < 2:
                    # The first worker is a delivery barrier. The second
                    # must receive the same observation with its exact stamp.
                    proc.terminate()
                    proc.communicate(timeout=WATCHDOG_S)
                    proc = worker()
                    stamp2, gen, src2, value2 = observation(proc)
                    self.assertEqual((stamp2, src2, value2), (stamp, src, value))
                if i == 2:
                    self.assertGreater(gen, previous)
                previous = gen
                self.assertFalse(select.select([proc.stdout, owner.stdout], [], [], .2)[0],
                                 'late cached reply or duplicate query')
                if i == 0:
                    proc.terminate()
                    proc.communicate(timeout=WATCHDOG_S)
            finally:
                owner.communicate(b'quit\n', timeout=WATCHDOG_S)

    def test_parked_helpers_request_one_launch_and_cooperative_stop(self):
        fixture = self.root / 'fixture'
        fixture.mkdir()
        (fixture / '.mx5dr-fixture').touch()
        base = fixture / 'data_persist/mx5-aa-dr'
        (base / 'logs').mkdir(parents=True)
        (base / 'mx5dr.conf').write_text('mode=OBSERVE\n')
        tools = base / 'tools'
        tools.mkdir()
        for name in ('start_collector.sh', 'stop_collector.sh', 'common.sh'):
            shutil.copyfile(REPO / 'packaging' / name, tools / name)
        # Fixture executable records launch arguments/environment, never touches AA.
        executable = base / 'mx5dr-collector'
        executable.write_text('#!/bin/sh\nprintf "%s|%s|%s\\n" "${LD_PRELOAD-unset}" '
                              '"${LD_AUDIT-unset}" "$*" > "' + str(base / 'logs/launched') + '"\n')
        executable.chmod(0o700)
        environment = dict(os.environ, MX5DR_FIXTURE_ROOT=str(fixture), LD_PRELOAD='libm.so.6')
        result = subprocess.run(['sh', str(tools / 'start_collector.sh'), '60'],
                                env=environment, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        deadline = time.monotonic() + WATCHDOG_S
        launched = base / 'logs/launched'
        # The fixture's `>` creates the file before printf fills it: wait for
        # the finished line, not for the name (an empty read failed once here).
        while time.monotonic() < deadline and not (
                launched.exists() and launched.read_text().endswith('\n')):
            time.sleep(.02)
        self.assertEqual(launched.read_text().strip(), 'unset|unset|--session-seconds 60')
        result = subprocess.run(['sh', str(tools / 'stop_collector.sh')], env=environment, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((base / 'logs/collector.stop').is_dir())
        result = subprocess.run(['sh', str(tools / 'start_collector.sh'), '0'], env=environment, capture_output=True)
        self.assertNotEqual(result.returncode, 0)


class TraceArchiveTests(unittest.TestCase):
    """start_collector.sh --archive-traces (validation/LOG_RETENTION_10H_2026-11-13.md): the oldest
    closed trace file leaves the runtime's ring as a gzip archive instead of being overwritten."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        fixture = Path(self.tmp.name) / 'fixture'
        fixture.mkdir()
        (fixture / '.mx5dr-fixture').touch()
        self.fixture = fixture
        self.base = fixture / 'data_persist/mx5-aa-dr'
        self.logs = self.base / 'logs'
        self.logs.mkdir(parents=True)
        (self.base / 'mx5dr.conf').write_text('mode=BETA\n')
        tools = self.base / 'tools'
        tools.mkdir()
        for name in ('start_collector.sh', 'common.sh'):
            shutil.copyfile(REPO / 'packaging' / name, tools / name)
        shutil.copyfile(COLLECTOR, self.base / 'mx5dr-collector')
        (self.base / 'mx5dr-collector').chmod(0o700)
        self.script = tools / 'start_collector.sh'
        self.loops = []

    def tearDown(self):
        (self.logs / 'collector.stop').mkdir(exist_ok=True)
        for loop in self.loops:
            try:
                loop.wait(WATCHDOG_S)
            except subprocess.TimeoutExpired:
                loop.kill()
                loop.wait(WATCHDOG_S)
        # A plain start_collector.sh launch detaches its own archive loop (and the collector):
        # wait until no process of this fixture is left, or a late loop recreates
        # fixture/tmp while the directory is removed ("Directory not empty: 'fixture'").
        self.assertTrue(self.wait(lambda: not self.fixture_processes()), self.fixture_processes())
        self.tmp.cleanup()

    def fixture_processes(self):
        mine = (str(self.script).encode(), str(self.base / 'mx5dr-collector').encode())
        found = []
        for entry in Path('/proc').iterdir():
            if not entry.name.isdigit():
                continue
            try:
                cmdline = (entry / 'cmdline').read_bytes()
            except OSError:
                continue
            if any(m in cmdline for m in mine):
                found.append(int(entry.name))
        return found

    def start(self, budget=None):
        env = dict(os.environ, MX5DR_FIXTURE_ROOT=str(self.fixture), MX5DR_FIXTURE_ARCHIVE_PERIOD='0.05')
        if budget is not None:
            env['MX5DR_FIXTURE_ARCHIVE_BYTES'] = str(budget)
        loop = subprocess.Popen(['sh', str(self.script), '--archive-traces'], env=env,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.loops.append(loop)
        return loop

    def wait(self, predicate, seconds=WATCHDOG_S):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if predicate():
                return True
            time.sleep(.02)
        return predicate()

    def rows(self, tag, count=2000):
        return ''.join('{"kind":"health","tag":"%s","n":%d}\n' % (tag, n) for n in range(count)).encode()

    def names(self):
        # The loop renames and prunes inside its marker (finish_capture.sh waits for it too).
        self.assertTrue(self.wait(lambda: not (self.logs / 'trace.archiving').exists()),
                        'archive transaction did not end')
        return sorted(p.name for p in self.logs.iterdir())

    def test_oldest_closed_file_is_archived_and_the_ring_is_left_alone(self):
        a, b = self.rows('a'), self.rows('b')
        (self.logs / 'trace.2.jsonl').write_bytes(a)
        (self.logs / 'trace.1.jsonl').write_bytes(b)
        (self.logs / 'trace.0.jsonl').write_bytes(b'{"kind":"live"}\n')
        self.start()
        self.assertTrue(self.wait(lambda: (self.logs / 'trace.4.jsonl.gz').exists() and
                                  not (self.logs / 'trace.3.jsonl').exists()), self.names())
        self.assertEqual(gzip.decompress((self.logs / 'trace.4.jsonl.gz').read_bytes()), a)
        self.assertEqual(self.names(), ['trace.0.jsonl', 'trace.1.jsonl', 'trace.4.jsonl.gz'])
        self.assertEqual((self.logs / 'trace.1.jsonl').read_bytes(), b)
        self.assertEqual(os.stat(self.logs / 'trace.4.jsonl.gz').st_mode & 0o777, 0o600)
        # the next rotation: the newest archive is trace.4, the older one moves up
        (self.logs / 'trace.1.jsonl').rename(self.logs / 'trace.2.jsonl')
        self.assertTrue(self.wait(lambda: (self.logs / 'trace.5.jsonl.gz').exists() and
                                  not (self.logs / 'trace.3.jsonl').exists()), self.names())
        self.assertEqual(gzip.decompress((self.logs / 'trace.4.jsonl.gz').read_bytes()), b)
        self.assertEqual(gzip.decompress((self.logs / 'trace.5.jsonl.gz').read_bytes()), a)
        self.assertEqual(list((self.fixture / 'tmp').glob('mx5dr-trace-archive.*')), [])
        # the analyzer reads oldest first: archives (higher number first), then the plain ring
        sys.path.insert(0, str(REPO / 'tools'))
        import analyze_logs
        order = sorted(self.names(), key=analyze_logs.rotation_key)
        self.assertEqual(order, ['trace.5.jsonl.gz', 'trace.4.jsonl.gz', 'trace.0.jsonl'])
        self.assertEqual(len({analyze_logs.trace_group(n) for n in order}), 1)

    def test_a_file_taken_before_a_power_cut_is_archived_first(self):
        a = self.rows('taken')
        (self.logs / 'trace.3.jsonl').write_bytes(a)
        (self.logs / 'trace.2.jsonl').write_bytes(self.rows('next'))
        (self.logs / 'trace.archive.tmp').write_bytes(b'half')
        self.start()
        self.assertTrue(self.wait(lambda: self.names() == ['trace.4.jsonl.gz', 'trace.5.jsonl.gz']), self.names())
        self.assertEqual(gzip.decompress((self.logs / 'trace.5.jsonl.gz').read_bytes()), a)

    def test_budget_drops_the_oldest_archives_but_keeps_the_newest(self):
        self.start(budget=1)
        for tag in ('one', 'two', 'three'):
            (self.logs / 'trace.2.jsonl').write_bytes(self.rows(tag))
            self.assertTrue(self.wait(lambda: not (self.logs / 'trace.2.jsonl').exists() and
                                      not (self.logs / 'trace.3.jsonl').exists()), self.names())
        self.assertTrue(self.wait(lambda: self.names() == ['trace.4.jsonl.gz']), self.names())
        self.assertEqual(gzip.decompress((self.logs / 'trace.4.jsonl.gz').read_bytes()), self.rows('three'))

    def test_failed_gzip_keeps_the_plain_file_and_retries(self):
        helper = self.base / 'mx5dr-collector'
        real = helper.read_bytes()
        attempted = Path(self.tmp.name) / 'gzip-attempted'
        helper.write_text(f'#!/bin/sh\nprintf . >> "{attempted}"\nexit 69\n')
        a = self.rows('kept')
        (self.logs / 'trace.2.jsonl').write_bytes(a)
        self.start()
        self.assertTrue(self.wait(lambda: attempted.exists() and attempted.stat().st_size >= 2), self.names())
        self.assertEqual(self.names(), ['trace.3.jsonl'])
        self.assertEqual((self.logs / 'trace.3.jsonl').read_bytes(), a)
        helper.unlink(); helper.write_bytes(real); helper.chmod(0o700)
        self.assertTrue(self.wait(lambda: (self.logs / 'trace.4.jsonl.gz').exists()), self.names())
        self.assertEqual(gzip.decompress((self.logs / 'trace.4.jsonl.gz').read_bytes()), a)
        self.assertEqual(self.names(), ['trace.4.jsonl.gz'])
        # nothing is left under /tmp once the loop is idle (each attempt uses and removes one file)
        self.assertTrue(self.wait(lambda: not list((self.fixture / 'tmp').glob('mx5dr-trace-archive.*'))))

    def test_unarchived_file_never_adds_more_than_one_to_the_ring(self):
        helper = self.base / 'mx5dr-collector'
        helper.write_text('#!/bin/sh\nexit 69\n')
        first, second = self.rows('first'), self.rows('second')
        (self.logs / 'trace.2.jsonl').write_bytes(first)
        self.start()
        self.assertTrue(self.wait(lambda: (self.logs / 'trace.3.jsonl').exists()), self.names())
        # the runtime rotates again while the taken file is still not archived:
        # the taken one goes (as the rotation dropped it before), then the next is taken
        (self.logs / 'trace.2.jsonl').write_bytes(second)
        self.assertTrue(self.wait(lambda: self.names() == ['trace.3.jsonl'] and
                                  (self.logs / 'trace.3.jsonl').read_bytes() == second), self.names())

    def test_nothing_is_taken_without_the_helper(self):
        (self.base / 'mx5dr-collector').unlink()
        a = self.rows('stays')
        (self.logs / 'trace.2.jsonl').write_bytes(a)
        self.start()
        time.sleep(.4)
        self.assertEqual(self.names(), ['trace.2.jsonl'])
        self.assertEqual((self.logs / 'trace.2.jsonl').read_bytes(), a)

    def test_stop_marker_ends_the_loop_and_a_second_loop_does_not_start(self):
        first = self.start()
        self.assertTrue(self.wait(lambda: (self.fixture / 'tmp/mx5dr-trace-archiver.pid').exists()))
        second = self.start()
        self.assertEqual(second.wait(WATCHDOG_S), 0)  # the first loop holds this boot
        self.assertIsNone(first.poll())
        (self.logs / 'collector.stop').mkdir()
        self.assertEqual(first.wait(WATCHDOG_S), 0)
        (self.logs / 'trace.2.jsonl').write_bytes(self.rows('after'))
        self.assertEqual(self.names(), ['collector.stop', 'trace.2.jsonl'])

    def test_session_default_covers_a_day_also_for_the_old_autostart_line(self):
        helper = self.base / 'mx5dr-collector'
        helper.unlink()
        helper.write_text('#!/bin/sh\ncase "$1" in --gzip) exit 69;; esac\necho "$*" >> "' +
                          str(self.logs / 'launched') + '"\n')
        helper.chmod(0o700)
        env = dict(os.environ, MX5DR_FIXTURE_ROOT=str(self.fixture), MX5DR_FIXTURE_ARCHIVE_PERIOD='0.05')
        for argument in ([], ['28800'], ['3600']):
            subprocess.run(['sh', str(self.script)] + argument, env=env, capture_output=True, check=True)
        self.assertTrue(self.wait(lambda: (self.logs / 'launched').exists() and
                                  len((self.logs / 'launched').read_text().splitlines()) == 3))
        self.assertEqual(sorted((self.logs / 'launched').read_text().splitlines()),
                         ['--session-seconds 3600', '--session-seconds 86400', '--session-seconds 86400'])


class GzipHelperTests(unittest.TestCase):
    """--gzip/--gunzip export helper modes (validation/LOG_COMPRESSION_2026-11-04.md):
    stdin -> stdout through the CMU's zlib, 69 when zlib is unavailable."""
    def run_mode(self, mode, data, env=None):
        return subprocess.run([str(COLLECTOR), mode], input=data, capture_output=True,
                              timeout=WATCHDOG_S, env=env)

    def test_round_trip_matches_python_gzip(self):
        import gzip
        data = (b'{"kind":"position_poll","heading":326}\n' * 20000) + os.urandom(70000)
        packed = self.run_mode('--gzip', data)
        self.assertEqual(packed.returncode, 0)
        self.assertLess(len(packed.stdout), len(data) // 2)
        self.assertEqual(gzip.decompress(packed.stdout), data)
        unpacked = self.run_mode('--gunzip', packed.stdout)
        self.assertEqual(unpacked.returncode, 0)
        self.assertEqual(unpacked.stdout, data)
        # Concatenated members decode as one stream (python gzip as producer).
        both = gzip.compress(b'first\n') + gzip.compress(b'second\n')
        self.assertEqual(self.run_mode('--gunzip', both).stdout, b'first\nsecond\n')
        empty = self.run_mode('--gzip', b'')
        self.assertEqual((empty.returncode, gzip.decompress(empty.stdout)), (0, b''))

    def test_truncated_corrupt_or_unavailable(self):
        import gzip
        packed = gzip.compress(os.urandom(50000))
        self.assertEqual(self.run_mode('--gunzip', packed[:-9]).returncode, 1)
        self.assertEqual(self.run_mode('--gunzip', b'not gzip').returncode, 1)
        self.assertEqual(self.run_mode('--gunzip', b'').returncode, 1)
        self.assertEqual(self.run_mode('--gunzip', packed + b'junk').returncode, 1)
        env = dict(os.environ, MX5_TEST_ZLIB_PATH='/nonexistent/libz.so.1')
        self.assertEqual(self.run_mode('--gzip', b'x', env).returncode, 69)
        self.assertEqual(self.run_mode('--gunzip', packed, env).returncode, 69)
        # The mode takes no other argument and never starts collecting.
        self.assertEqual(subprocess.run([str(COLLECTOR), '--gzip', 'extra'], capture_output=True,
                                        timeout=WATCHDOG_S).returncode, 64)


if __name__ == '__main__':
    unittest.main()
