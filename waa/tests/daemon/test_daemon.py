"""Exercise the product event loop with private bus, real PTYs and the shim file contract."""

import contextlib
import ctypes
import errno
import functools
import hashlib
import operator
import os
import re
from pathlib import Path
import select
import shutil
import signal
import shlex
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "wpp"))
import fake_phone as phone

sys.path.insert(0, str(HERE.parents[1] / "ap/tests"))
from deadline import process_cpu_ns
from physical_timing import STALL_SECONDS, physical_attempts
from radio_fixture import radio_fixture

DAEMON = sys.argv[1:]
AP_STALL_WATCHDOG = 120
del sys.argv[1:]


def wait_for(fn, timeout=6):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if fn():
            return
        time.sleep(0.025)
    if not fn():
        raise AssertionError(f"timed out waiting for {fn}")


def physical_case(test):
    @functools.wraps(test)
    def run(self):
        def measure(attempt):
            if attempt.number > 1:
                self.assertTrue(self.doCleanups(), "deadline fixture cleanup failed")
                self.setUp()
            self.timing = attempt
            test(self)

        physical_attempts(measure)
    run.uses_timed_state = True
    return run


class Shim:
    def __init__(self, path):
        self.path = path
        self.serial = "-"
        self.generation = "fixture-1"
        self.cleanup = "confirmed"
        self.recv = self.activated = self.pairreq = self.btstart = 1
        self.registered = self.cdrp = True
        self.retired = self.overflow = self.held_events = 0
        self.state = "idle"
        self.pin = "ok"
        self.reply = "none"
        self.ended = self.seq = self.cmd = 0
        self.reason = "none"
        self.detail = 0
        self.busy = self.teardown = 0
        self.wired_deadline = 0
        self.xml, self.stream_mode = "derived", "aac"  # the shim's choice, read by the daemon's stream judgement
        self.refuse = False
        self.hold = False
        self.arm_delay = 0
        self.arm_release_ms = None
        self.path.mkdir(mode=0o700)
        os.mkfifo(path / "ctl", 0o600)
        self.fd = os.open(path / "ctl", os.O_RDWR | os.O_NONBLOCK)
        self.listener = self.peer = None
        self.lines = []  # attempt commands
        self.listen_arrivals = []  # wall clock at the shim FIFO
        self.listens = []
        self.listen_refusal = None
        self.hold_listen = False
        self.drain = "ok"
        self.lock = threading.RLock()
        self.save()
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.run)
        self.thread.start()

    def why(self):
        for blocked, reason in (
            (self.pin != "ok", "pin"), (self.retired, "retired"),
            (self.overflow, "hold-overflow"), (self.state != "idle", "busy"),
            (self.teardown, "teardown"), (self.cleanup != "confirmed", "cleanup-unconfirmed"),
            (self.busy, "wired-session"), (not self.registered, "no-devmgr-registration"),
            (not self.cdrp, "no-cdrp-registration"), (self.held_events, "held-events"),
        ):
            if blocked:
                return reason
        return "-"

    def save(self, state=None, reason="disconnected", detail=0x118):
        with self.lock:
            if state == "idle" and self.state in ("armed", "starting", "active"):
                self.ended += 1
                self.reason, self.detail = reason, detail
            self.state = state or self.state
            self.seq += 1
            tmp = self.path / "tmp"
            why = self.why()
            tmp.write_text(
                f"btstart={self.btstart} aap_session={self.recv} activated={self.activated} pairreq={self.pairreq} "
                f"cleanup={self.cleanup} future=ignored ready={int(why == '-')} why={why} "
                f"drain={self.drain} retired={self.retired} overflow={self.overflow} gen={self.generation} "
                f"seq={self.seq} state={self.state} pin={self.pin} wired_busy={self.busy} teardown={self.teardown} "
                f"xml={self.xml} stream={self.stream_mode} "
                f"serial={self.serial} ended={self.ended} last_end={self.reason} "
                f"last_detail={hex(self.detail) if self.detail else '0'} cmd_seq={self.cmd} last_cmd={self.reply}\n"
            )
            tmp.chmod(0o600)
            tmp.replace(self.path / "state")

    def restart(self, generation):
        with self.lock:
            self.generation = generation
            self.seq = self.cmd = self.ended = 0
            self.retired = self.overflow = self.busy = self.teardown = 0
            self.serial, self.reply, self.reason, self.detail = "-", "none", "none", 0
            self.state = "idle"
            self.wired_deadline = 0
            self.save()

    def wired_status(self, status):
        with self.lock:
            if status == 0x300:  # DISCONNECTED retains the wired claim
                self.wired_deadline = time.monotonic() + 10
            elif status == 0:
                self.busy = self.wired_deadline = 0
            self.save()

    def run(self):
        buf = b""
        while not self.stop.is_set():
            if self.wired_deadline and time.monotonic() >= self.wired_deadline:
                self.wired_status(0)
            readers = [
                fd for fd in [self.fd, self.listener, self.peer] if fd is not None
            ]
            ready = select.select(readers, [], [], 0.03)[0]
            if self.listener is not None and self.listener in ready:
                peer, _ = self.listener.accept()
                if self.state == "armed":
                    self.peer = peer
                    self.save("starting")
                else:
                    peer.close()
            if self.peer is not None and self.peer in ready:
                if self.peer.recv(1):
                    self.save("active")
                else:
                    self.close_tcp()
                    self.save("idle")
            if self.fd not in ready:
                continue
            buf += os.read(self.fd, 1024)
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.decode()
                listen = line.startswith("listen ")
                if listen:
                    self.listen_arrivals.append(time.monotonic())
                (self.listens if listen else self.lines).append(line)
                while (self.hold_listen if listen else self.hold) and not self.stop.wait(0.02):
                    pass
                if self.arm_delay and line.startswith("arm "):
                    self.stop.wait(self.arm_delay)
                    self.arm_release_ms = time.monotonic_ns() // 1000000
                with self.lock:
                    self.cmd += 1
                    if listen:
                        self.reply = ("listen-refused:" + self.listen_refusal
                                      if self.listen_refusal else "listen-ok")
                        self.save()
                    elif line.startswith("arm "):
                        reason = self.refuse or self.why()
                        if reason in ("-", "usb-attach", "wired-session") and self.listener is None:
                            self.listener = socket.socket()
                            self.listener.bind(("127.0.0.1", 0))
                            self.listener.listen(1)
                            self.tcp = self.listener.getsockname()
                        if self.refuse == "wired-session":
                            self.busy = 1  # wired start won while listener IPC was in flight
                        if reason != "-":
                            self.reply = "arm-refused:" + reason
                            self.save()
                        else:
                            self.serial = "WAA-BCA" + line.split()[1].split(":")[1]
                            self.reason, self.detail = "none", 0
                            self.reply = "arm-ok"
                            self.save("armed")
                    elif line in ("end", "end-resume"):
                        self.close_tcp()
                        self.reply = line
                        self.save("idle", "control", 0)
                    else:
                        raise ValueError(line)

    def close_tcp(self):
        if self.peer is not None:
            self.peer.close()
            self.peer = None

    def close(self):
        self.stop.set()
        self.thread.join(2)
        self.close_tcp()
        if self.listener is not None:
            self.listener.close()
        os.close(self.fd)


def fixture_processes(root):
    """Live processes whose command line names a path under root."""
    mark = (str(root) + "/").encode()
    found = []
    for pid in os.listdir("/proc"):
        if pid.isdigit() and int(pid) != os.getpid():
            try:
                if mark in Path(f"/proc/{pid}/cmdline").read_bytes():
                    found.append(int(pid))
            except OSError:
                pass
    return found


FIXTURE_ROOTS = []

# The order is the coordinator's struct pollfd array in daemon/main.c.
POLL_NAMES = ("bus", "pty", "ap_log", "shim", "address_watch", "address_sync", "pin")
POLL_HEADER = struct.Struct("=Iii")
POLL_FD = struct.Struct("=ihh")
POLL_SIZE = POLL_HEADER.size + 2 * len(POLL_NAMES) * POLL_FD.size


class Trial(unittest.TestCase):
    def setUp(self):
        test = getattr(self, self._testMethodName)
        # The timed trials supply their own flash delays. Host disk writeback
        # would add a second flash device to the same measurement.
        state_dir = "/dev/shm" if getattr(test, "uses_timed_state", False) and Path("/dev/shm").is_dir() else None
        self.tmp = self.enterContext(tempfile.TemporaryDirectory(prefix="waa-d-", dir=state_dir))
        self.root = Path(self.tmp)
        FIXTURE_ROOTS.append(self.root)
        # Runs after every other cleanup, just before the root is removed: an
        # orphaned AP supervisor (daemon killed) is still stopping its radio
        # children; without its root its cleanup fails and the fake hostapd
        # outlives the test (adv6 F4).
        self.addCleanup(self.reap_fixture_processes)
        self.ap = self.root / "ap"
        self.ap.mkdir(mode=0o700)
        self.state = self.root / "private"
        self.shim = Shim(self.root / "shim")
        self.addCleanup(self.shim.close)
        self.addr = "unix:path=" + str(self.root / "bus")
        self.proc = self.root / "proc/123"
        self.proc.mkdir(parents=True)
        self.memory(450 * 1024)
        self.identity(100)
        (self.proc / "cmdline").write_bytes(
            b"/jci/bds/bds\0-configFilePath\0/private/bds.xml\0"
        )
        self.env = dict(
            os.environ,
            WAA_STATE=str(self.state),
            WAA_DIR=str(self.shim.path),
            # Each fixture is a fresh boot, including the preload's tmpfs
            # publications and any owner stop timestamp left by an earlier daemon.
            WAA_AAC_DIR=str(self.root / "waa-aac"),
            WAA_HMI_BUS=self.addr,
            WAA_PROC=str(self.proc.parent),
            WAA_BDS_XML="/private/bds.xml",
            WAA_AP=str(HERE / "ap.py"),
            WAA_AP_RUN=str(self.ap),
            # Never the host's debugfs: a session mounts one here if none is listed.
            WAA_DEBUGFS=str(self.root / "no-debugfs"),
            # Never the host's CMU TUNE radio files: the selector's result and the radio directory (want) are here
            WAA_RADIO_PICK=str(self.root / "cmutune-radio"),
            WAA_RADIO_DIR=str(self.root / "radio"),
        )
        (self.root / "radio").mkdir(mode=0o700)
        self.env.update(WAA_VAR_RUN=str(self.ap), WAA_BLM_BOOT=str(self.ap / "blm"))
        (self.ap / "blm").touch()
        # The stock start_wifi.sh publishes this at the end, before BLM starts.
        self.env["WAA_WIFI_READY"] = str(self.ap / "start_wifi_ready")
        (self.ap / "start_wifi_ready").touch()
        self.hmi_options = []
        self.daemon = None
        self.poll_state_count = 0

    def use_clock(self, stepped=False):
        self.clock = self.root / "clock"
        self.clock.write_bytes(struct.pack("=IIIII", 0, 0, int(stepped), 0, 0))
        self.env["WAA_TEST_CLOCK"] = str(self.clock)
        self.offset = 0

    def request_advance(self, seconds):
        self.offset += round(seconds * 1000)
        with self.clock.open("r+b") as f:
            f.write(struct.pack("=I", self.offset))
        wake = self.shim.path / ".clock"
        wake.touch()
        wake.replace(self.shim.path / "clock")

    def clock_applied(self):
        return struct.unpack_from("=I", self.clock.read_bytes(), 4)[0] == self.offset

    def advance(self, seconds):
        self.request_advance(seconds)
        wait_for(self.clock_applied)

    def run_poll_timeouts(self):
        # Release the stepped clock without waking the daemon or publishing state.
        with self.clock.open("r+b") as f:
            f.seek(8)
            f.write(struct.pack("=I", 2))

    def start_timeout_clock(self):
        # From the coordinator's next poll return, its real monotonic becomes
        # the origin of the driven cadence: only its own timer expirations
        # advance the clock afterwards (a stopped process expires nothing).
        with self.clock.open("r+b") as f:
            f.seek(8)
            f.write(struct.pack("=I", 3))

    def resume_wall_clock(self):
        # Shutdown has its own poll loops and real deadlines outside the
        # event loop that advances the stepped startup clock.
        with self.clock.open("r+b") as f:
            f.seek(8)
            f.write(struct.pack("=I", 0))

    def memory(self, kib):
        (self.proc.parent / "meminfo").write_text(
            f"MemFree: {kib - 50} kB\nBuffers: 20 kB\nSwapCached: 999 kB\nCached: 30 kB\n"
        )

    def identity(self, start):
        (self.proc / "stat").write_text(
            "123 (bds) S 1 " + "0 " * 17 + str(start) + " 0\n"
        )

    def launch(self, args, **kw):
        p = subprocess.Popen(args, **kw)

        def clean():
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
            for stream in (p.stdout, p.stdin):
                if stream:
                    stream.close()

        self.addCleanup(clean)
        return p

    def bus(self):
        p = self.launch(
            [
                "dbus-daemon",
                "--session",
                "--nofork",
                "--nopidfile",
                "--address=" + self.addr,
                "--print-address=1",
            ],
            stdout=subprocess.PIPE,
        )
        self.assertTrue(p.stdout.readline().startswith(b"unix:"))
        self.bca = self.launch(
            ["/usr/bin/python3", str(HERE / "hmi_fixture.py"), self.addr, *self.hmi_options],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )
        self.assertTrue(self.bca.stdout.readline().startswith("ready "))

    def bca_cmd(self, line):
        self.bca.stdin.write(line + "\n")
        self.bca.stdin.flush()

    def bca_barrier(self):
        self.bca_cmd("barrier")
        self.assertTrue(select.select([self.bca.stdout], [], [], 6)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "barrier")

    def launch_daemon(self, trace=None):
        fixture = str(Path(DAEMON[-1]).with_name("radio-fixture.so"))
        address = self.root / "address" if "FIXTURE" in self.env else self.ap / "address"
        self.poll_state_count += 1
        self.poll_state = self.root / f"poll-state-{self.poll_state_count}"
        self.poll_state.write_bytes(bytes(POLL_SIZE))
        self.env["WAA_TEST_POLL_STATE"] = str(self.poll_state)
        self.env["WAA_FIXTURE_ADDR"] = str(address)
        self.env["WAA_TEST_ROUTE_ADDR"] = str(address.resolve())
        preload = "LD_PRELOAD=" + fixture
        cmd = [*DAEMON[:-1], "-E", preload] if len(DAEMON) > 1 else ["env", preload]
        if trace is not None:  # syscalls of this daemon, to measure the 1 s aac poll's file reads
            cmd = ["strace", "-f", "-e", "trace=openat", "-o", str(trace), *cmd]
        self.daemon = subprocess.Popen([*cmd, DAEMON[-1]], env=self.env)
        self.addCleanup(self.stop_daemon)

    def start(self, bus=True, ready=True, trace=None):
        if ready:
            (self.ap / "ready-on-up").touch()
        if bus:
            self.bus()
        self.launch_daemon(trace)
        if bus:
            self.logged("bca_ready")
            if ready:
                self.logged("ap_start bds=")
                if self.shim.why() == "-" and not (self.shim.hold_listen or self.shim.listen_refusal or
                                                    (self.state / "daemon.stop").exists()):
                    self.logged("reply=listen-ok")

    def log(self):
        p = self.state / "daemon.log"
        return p.read_text() if p.exists() else ""

    def past_session_window(self, stepped=False):
        """Move the daemon's clock past the session-start window (daemon/swin.c: 60 s of 100 ms samples from the
        accept) and wait for its rows (one written every 50 ms of the daemon's clock once it closed)."""
        self.advance(61)
        for k in range(200):
            if " swin_end " in self.log():
                if stepped and k % 20:  # back on the whole seconds the measurement steps by
                    self.advance((20 - k % 20) * .05)
                return
            if stepped:
                self.advance(.05)
            else:
                time.sleep(.05)
        self.fail(f"no swin_end row\n{self.log()[-3000:]}")

    def logged(self, token, timeout=6):
        try:
            wait_for(lambda: token in self.log(), timeout)
        except AssertionError:
            self.fail(f"missing {token}\n{self.log()}")

    def stop_daemon(self):
        if self.daemon and self.daemon.poll() is None:
            if self.daemon.args[0] == "strace":
                # strace does not forward a signal to its tracees: stop the daemon child first.
                for entry in Path("/proc").iterdir():
                    if not entry.name.isdigit():
                        continue
                    try:
                        ppid = int((entry / "stat").read_text().rsplit(") ", 1)[1].split()[1])
                    except (OSError, ValueError, IndexError):
                        continue
                    if ppid == self.daemon.pid:
                        try: os.kill(int(entry.name), signal.SIGTERM)
                        except ProcessLookupError: pass
                time.sleep(1)
                if self.daemon.poll() is None:
                    self.daemon.kill()
                self.daemon.wait(15)
                return
            self.daemon.terminate()
            try:
                self.daemon.wait(25)
            except subprocess.TimeoutExpired:
                self.daemon.kill()
                self.daemon.wait()
                raise

    def connect(self, device=7, query=False):
        master, slave = os.openpty()
        self.addCleanup(os.close, slave)
        path = os.ttyname(slave)
        if query:
            self.bca_cmd(f"state 16 3 {device} 100 {path}")
        else:
            self.bca_cmd(f"signal 16 3 {device} 100 {path}")
        return master, phone.Link(master)

    def hangup(self):
        self.bca_cmd("signal 16 6 7 104 -")

    def expect_start(self, link, timeout):
        # A dial can arrive while the AP is becoming ready.
        # Allow one empty WPP hold before the offer within the same deadline.
        deadline = time.monotonic() + timeout
        kind, payload = link.recv(timeout, "StartRequest")
        if (kind, payload) == (9, b""):
            return link.expect(1, deadline - time.monotonic())
        self.assertEqual(kind, 1)
        return phone.parse_pb(payload)

    def report_start_timeout(self, link, ssid, key):
        poll = "unavailable"
        last_wake = "unavailable"
        with contextlib.suppress(OSError, struct.error):
            for _ in range(3):
                data = self.poll_state.read_bytes()
                seq, timeout, result = POLL_HEADER.unpack_from(data)
                if not seq or seq % 2 or data != self.poll_state.read_bytes():
                    continue
                split = POLL_HEADER.size + len(POLL_NAMES) * POLL_FD.size
                current = list(POLL_FD.iter_unpack(data[POLL_HEADER.size:split]))
                poll = f"timeout_ms={timeout} fd/events=" + repr({
                    name: (fd, events) for name, (fd, events, _) in zip(POLL_NAMES, current)
                })
                if seq >= 4:
                    wake = POLL_FD.iter_unpack(data[split:])
                    ready = {name: (fd, revents) for name, (fd, _, revents) in zip(POLL_NAMES, wake) if revents}
                    last_wake = f"result={result} fd/revents={ready}"
                break
        journal = ""
        with contextlib.suppress(OSError):
            sanitized = self.log().replace(key, "[redacted]").replace(ssid, "[redacted]")
            journal = "\n".join(sanitized.splitlines()[-24:])
        ap_files = ap_calls = None
        with contextlib.suppress(OSError):
            ap_files = sorted(p.name for p in self.ap.iterdir())
        with contextlib.suppress(OSError):
            ap_calls = (self.ap / "calls").read_text().splitlines()[-6:]
        print(f"journal tail\n{journal or '(unavailable)'}", file=sys.stderr)
        print(f"coordinator poll set {poll}\nlast wake {last_wake}", file=sys.stderr)
        print(f"AP fixture files={ap_files} recent calls={ap_calls} "
              f"shim={self.shim.state}/{self.shim.reply}", file=sys.stderr)
        sent = None
        if len(link.last_sent) == 4:
            size, kind = struct.unpack(">HH", link.last_sent)
            sent = (kind, size)
        received = (link.received[-1], link.last_received_size) if link.received else None
        print(f"phone last sent (type, payload bytes)={sent} "
              f"phone last received (type, payload bytes)={received} buffered_bytes={len(link.buf)}",
              file=sys.stderr)

    def happy(self, link, *, start_timeout=4):
        ssid, key = (self.state / "credentials").read_text().splitlines()
        ap = dict(
            ssid=ssid, key=key, ip="192.168.53.1", port=5288, bssid="02:11:22:33:44:55"
        )
        try:
            request = self.expect_start(link, start_timeout)
        except phone.ReceiveTimeout:
            self.report_start_timeout(link, ssid, key)
            raise
        phone.check_start_request(request, ap)
        phone.handshake(link, ap)
        link.send(phone.frame(6, phone.pb([(1, 0)])))
        started = self.log().count("tcp_accepted source=starting")
        active = self.log().count("shim=active")
        tcp = socket.create_connection(self.shim.tcp, timeout=2)
        self.addCleanup(tcp.close)
        wait_for(lambda: self.log().count("tcp_accepted source=starting") > started)
        tcp.sendall(b"A")
        wait_for(lambda: self.log().count("shim=active") > active)
        self.assertNotIn(key, self.log())
        return tcp

    def read_hold(self, link):
        self.assertEqual(link.recv(STALL_SECONDS, "empty hold"), (9, b""))

    def expect_hold(self, link):
        self.read_hold(link)
        self.logged("hold_write_ms=", STALL_SECONDS)

    def measure_hold(self, connect, *, label, limit):
        with self.timing.watch() as watch:
            start = time.monotonic()
            master, link = connect()
            self.addCleanup(os.close, master)
            self.read_hold(link)
            elapsed = time.monotonic() - start
        self.logged("hold_write_ms=", STALL_SECONDS)
        self.timing.score(label, elapsed, limit, operator.lt, watch=watch)
        return link

    def account_child_cpu(self, count_waits=False, count_timers=False):
        self.reap_times = self.root / "reaped-cpu"
        self.env["WAA_TEST_REAP_CPU"] = str(self.reap_times)
        # None until the test engages the driven clock: its cost verdicts
        # then stay on the host clock (scored physical) and the snapshot's
        # driven fields are simply absent.
        self.timer_stats = None
        if count_waits:
            self.physical_waits = self.root / "physical-waits"
            self.physical_waits.write_bytes(bytes(4))
            self.env["WAA_TEST_PHYSICAL_WAITS"] = str(self.physical_waits)
        if count_timers:
            self.timer_stats = self.root / "timer-stats"
            self.timer_stats.write_bytes(bytes(8))
            self.env["WAA_TEST_TIMER_STATS"] = str(self.timer_stats)

    def child_cpu_ns_at(self, stamp):
        # /proc reports reaped CPU in ticks (10 ms here). A single rounding
        # step would exceed the entire six-second native CPU allowance.
        total = 0
        if self.reap_times.exists():
            for line in self.reap_times.read_text().splitlines(keepends=True):
                if not line.endswith("\n"):
                    continue
                when_us, total_us = map(int, line.split())
                if when_us * 1000 <= stamp:
                    total = max(total, total_us * 1000)
        return total

    def wakeups(self, before, after):
        """Rates over the window between two snapshots: voluntary context
        switches (wakeups), completed waits and preemptions per host second,
        and the charged CPU in ms per host and per driven second. The driven
        second is the product's own timer work (the fixture's expiration
        counter); a stopped process expires nothing, so the driven charge
        cannot be diluted by a stop. Charge CPU time from every daemon
        thread and its reaped children. The native shard measures daemon
        work. The ARM shard includes QEMU."""
        elapsed = (after["now"] - before["now"]) / 1e9
        self.wake_rate = (after["voluntary"] - before["voluntary"]) / elapsed
        self.preemptions = (after["nonvoluntary"] - before["nonvoluntary"]) / elapsed
        self.wait_rate = (after["waits"] - before["waits"]) / elapsed
        child_cpu = self.child_cpu_ns_at(after["now"]) - self.child_cpu_ns_at(before["now"])
        self.child_cpu_ms = child_cpu / 1e6
        self.cpu_s = (after["cpu_ns"] - before["cpu_ns"] + child_cpu) / 1e9
        self.cpu_ms = self.cpu_s * 1000 / elapsed
        driven_ms = after["timer_ms"] - before["timer_ms"]
        self.driven_s = driven_ms / 1000
        self.timer_rate = (after["timers"] - before["timers"]) / self.driven_s if driven_ms else 0.0
        self.cpu_driven_ms = self.cpu_s * 1000 / self.driven_s if driven_ms else None
        return elapsed

    def timer_stats_read(self):
        if self.timer_stats is None:
            return (0, 0)
        return struct.unpack("=II", self.timer_stats.read_bytes())

    def daemon_snapshot(self):
        status = Path(f"/proc/{self.daemon.pid}/status").read_text()
        switches = dict(re.findall(r"^((?:non)?voluntary)_ctxt_switches:[ \t]+(\d+)$", status, re.M))
        timers = self.timer_stats_read()
        return {"voluntary": int(switches["voluntary"]), "nonvoluntary": int(switches["nonvoluntary"]),
                "cpu_ns": process_cpu_ns(self.daemon.pid), "now": time.monotonic_ns(),
                "waits": struct.unpack("=I", self.physical_waits.read_bytes())[0],
                "timers": timers[0], "timer_ms": timers[1]}

    def wake_window(self, what, min_wakes, deadline_s=90):
        """One window that spans whole wake periods of the state under test:
        it starts just after a completed wait and ends just after a later one,
        with at least `min_wakes` completed waits in between, counted from the
        fixture's completed-waits counter (never guessed by wall time)."""
        deadline = time.monotonic() + deadline_s

        def waits():
            return struct.unpack("=I", self.physical_waits.read_bytes())[0]

        seen = waits()
        while waits() <= seen:
            if time.monotonic() >= deadline:
                raise AssertionError(f"{what}: no completed wait in {deadline_s} s")
            time.sleep(0.02)
        before = self.daemon_snapshot()
        while True:
            now = waits()
            if now >= before["waits"] + min_wakes:
                break
            if time.monotonic() >= deadline:
                raise AssertionError(f"{what}: {now - before['waits']} of {min_wakes} "
                                     f"completed waits in {deadline_s} s")
            time.sleep(0.02)
        return before, self.daemon_snapshot()

    def timer_window(self, what, min_driven_s, deadline_s=90):
        """The same whole-period window, closed by the driven clock: it ends
        once the product's own timer expirations have advanced it by
        `min_driven_s` seconds (fixture wakeups advance neither word)."""
        deadline = time.monotonic() + deadline_s

        def waits():
            return struct.unpack("=I", self.physical_waits.read_bytes())[0]

        seen = waits()
        while waits() <= seen:
            if time.monotonic() >= deadline:
                raise AssertionError(f"{what}: no completed wait in {deadline_s} s")
            time.sleep(0.02)
        before = self.daemon_snapshot()
        while True:
            after_ms = self.timer_stats_read()[1] - before["timer_ms"]
            if after_ms >= round(min_driven_s * 1000):
                break
            if time.monotonic() >= deadline:
                raise AssertionError(f"{what}: {after_ms} of {round(min_driven_s * 1000)} driven ms "
                                     f"in {deadline_s} s (no timer expiration?)")
            time.sleep(0.02)
        return before, self.daemon_snapshot()

    def physical_cost(self, what, min_wakes=3, wake_limit=None, diagnostic=False,
                      timer_limit=None, min_driven_s=0.0, cpu_limit=.8):
        with self.timing.watch() as watch:
            if min_driven_s:
                before, after = self.timer_window(what, min_driven_s)
            else:
                before, after = self.wake_window(what, min_wakes)
        elapsed = self.wakeups(before, after)
        driven_cpu = "none" if self.cpu_driven_ms is None else f"{self.cpu_driven_ms:.3f}"
        print(f"coordinator {what} attempt={self.timing.number} wakes={after['waits'] - before['waits']} "
              f"window={elapsed:.1f}s driven={self.driven_s:.1f}s "
              f"timers={after['timers'] - before['timers']} timers/s={self.timer_rate:.2f} "
              f"wakeups/s={self.wake_rate:.2f} "
              f"cpu_ms/s={self.cpu_ms:.3f} cpu_ms/driven-s={driven_cpu} "
              f"reaped_cpu_ms={self.child_cpu_ms:.3f} "
              f"waits/s={self.wait_rate:.2f} preemptions/s={self.preemptions:.2f}", flush=True)
        # Host-second rates are physical measurements: scored, judged only in
        # the lane. The driven cadence is the functional verdict.
        if wake_limit is not None:
            # The rate is a count, not CPU time: a short poll left in a loop
            # multiplies it on any worker, so three times the limit is a
            # verdict everywhere. The CPU bound below misses such a loop.
            self.assertLessEqual(self.wait_rate, 3 * wake_limit,
                                 f"{what} completed waits per second: a poll loop")
            self.timing.score(what + " completed waits/s", self.wait_rate, wake_limit, operator.le,
                              watch=watch)
        if timer_limit is not None:
            self.assertLessEqual(self.timer_rate, timer_limit,
                                 f"{what} timer expirations per driven second")
        if diagnostic:
            self.timing.score(what + " coarse CPU ms/s", self.cpu_ms, 10, operator.le, watch=watch)
        if len(DAEMON) != 1:
            return  # QEMU CPU includes translation.
        if self.timer_stats is not None:
            # The driven charge is the functional verdict of the tests that
            # engaged the driven clock. A test that stayed on the host clock
            # (the coarse diagnostic coordinator) has no driven window; its
            # CPU cost is the scored host measurement below.
            if self.cpu_driven_ms is None:
                self.fail(f"{what}: no driven timer expiration in the window")
            # The charge is CPU time, so it follows the worker's speed: the same
            # daemon measured 0.15 to 0.97 ms per driven second on one worker
            # within a day. Everywhere, the verdict is a bound that only a
            # daemon that does not sleep breaks; the fine limit is a physical
            # measurement like the host-second rates, judged in the lane.
            self.assertLessEqual(self.cpu_driven_ms, 10, f"{what} charged CPU ms "
                                 f"per driven second: the daemon does not sleep")
            self.timing.score(what + " charged CPU ms per driven second", self.cpu_driven_ms,
                              cpu_limit, operator.le, watch=watch)
        self.timing.score(what + " CPU ms/s", self.cpu_ms, .8, operator.le, watch=watch)

    @physical_case
    def test_idle_daemon_sleeps(self):
        # Idle with the AP up and no dial, the daemon must sleep: a few wakeups
        # a second at most (its periodic BCA query, the timers). (The car's
        # v1.6.3 log has no CPU row of the daemon before a session; `self_ms`
        # on the resources rows now records it.)
        self.account_child_cpu(count_waits=True, count_timers=True)
        self.use_clock()
        self.start()
        time.sleep(1)
        self.start_timeout_clock()
        self.physical_cost("idle", min_wakes=3, wake_limit=3)

    @physical_case
    def test_session_daemon_sleeps(self):
        # The same on the car during the session (~690 ticks a minute): a held
        # dial waiting for the AP, then a running projection, both sleep.
        self.account_child_cpu(count_waits=True, count_timers=True)
        self.use_clock()
        self.start(ready=False)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        time.sleep(1)
        self.start_timeout_clock()
        self.physical_cost("held dial", min_wakes=16, wake_limit=7)
        self.logged("ap_start bds=")
        (self.ap / "ready").touch()
        tcp = self.happy(link)
        self.logged("shim=active")
        # the session-start window samples every 100 ms for its first 60 s (daemon/swin.c): measured after it
        self.past_session_window()
        time.sleep(1)
        self.physical_cost("active session", min_wakes=3, wake_limit=3)
        tcp.close()

    def diagnostic_radio(self):
        self.env.update(WAA_TEST_NL80211="1", WAA_IEEE80211_SYS=str(self.root))
        (self.root / "phy0/index").write_text("0\n")
        node = self.root / "debug/ieee80211/phy0/wl12xx/txdiag_v2"
        # Radio copy's WTR2 node from fwread_test.c.
        node.write_bytes(struct.pack("<4s32I", b"WTR2", 1, 1000, 0x103, *([0] * 29)))

    @physical_case
    def test_session_sleeps_with_stock_radio_debugfs(self):
        self.account_child_cpu(count_waits=True, count_timers=True)
        self.use_clock()
        self.radio_session_fixture()
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.addCleanup(tcp.close)
        self.logged("shim=active")
        # the session-start window samples every 100 ms for its first 60 s (daemon/swin.c): measured after it
        self.past_session_window()
        time.sleep(2)
        self.start_timeout_clock()
        # Master's 1.5 was a functional bound on the product's own timer work,
        # undone here on the driven cadence it named: the fixture counts the
        # coordinator's poll expirations over a six-driven-second window, and
        # a fixture wakeup or a stopped process advances neither word. Healthy
        # is the one-per-second WLAN sample (1.17 with the other periodic
        # timers); the 650 ms mutant is about 1.7. The completed-waits rate
        # per host second stays a scored physical measurement (2.0 beside
        # burners, shared16: healthy about 1.0).
        self.physical_cost("stock radio active", wake_limit=2.0, timer_limit=1.5, min_driven_s=6)

    def diagnostic_projection(self, stepped):
        self.use_clock(stepped=stepped)
        self.radio_session_fixture()
        self.diagnostic_radio()
        work = self.root / "radio-work"
        work.write_bytes(bytes(20))
        self.env["WAA_TEST_RADIO_WORK"] = str(work)
        self.start()
        self.addCleanup(self.resume_wall_clock)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.addCleanup(tcp.close)
        self.logged("shim=active")
        return work, tcp

    @physical_case
    def test_session_sleeps_with_diagnostic_radio_replies(self):
        self.account_child_cpu(count_waits=True)
        work, _ = self.diagnostic_projection(stepped=True)
        # the session-start window samples every 100 ms for its first 60 s (daemon/swin.c): measured after it
        self.past_session_window(stepped=True)

        def waits_done():
            return struct.unpack_from("=I", work.read_bytes(), 12)[0]

        # Either fixture cadence can wake the coordinator only on its
        # scheduled edge. The initial lookup precedes the measured windows.
        with work.open("r+b") as control:
            control.seek(16)
            control.write(struct.pack("=I", 1))
        self.advance(1)
        opens = self.root / "opens"
        offset = opens.stat().st_size
        waits = []
        first = waits_done()
        for _ in range(6):
            self.advance(1)
            waits.append(struct.unpack_from("=I", work.read_bytes())[0])
            with opens.open("rb") as log:
                log.seek(offset)
                paths = [Path(path.decode().strip()).name for path in log]
                offset = log.tell()
            self.assertEqual(paths.count("tcp"), 0, "recurring full TCP table scans")
            self.assertEqual(paths.count("rx_bytes"), 1, "one WLAN sample per coordinator tick")
            self.assertEqual(paths.count("txdiag_v2"), 0, "worker owns radio diagnostics")
        self.assertEqual(waits, [1000] * 6, "coordinator requested waits (ms)")

        completed = waits_done() - first
        print(f"radio work ticks=6 waits_ms={waits} tcp_scans=0 waits_returned={completed}/6 s", flush=True)
        self.assertLessEqual(completed, 9, "coordinator exceeded 1.5 waits/s at one event/s")

        # Two acknowledged events per logical second, the radio reply cadence.
        # Include arbitrary waits between loop passes in the same counter.
        self.advance(.5)  # acknowledge entry into the counted window
        first = waits_done()
        for _ in range(12):
            self.advance(.5)
            requested = struct.unpack_from("=I", work.read_bytes())[0]
            self.assertGreaterEqual(requested, 500, "requested wait shorter than stimulus interval")
        with work.open("r+b") as control:
            control.seek(16)
            control.write(bytes(4))
        completed = waits_done() - first
        print(f"coordinator wait returns={completed}/6 s", flush=True)
        self.assertLessEqual(completed, 18, "coordinator exceeded 3 wakeups/s")

        # The counted drive ends at activation +13.5 s. Complete the
        # one-off +20 s early sample before opening the steady-cost windows.
        self.advance(7)
        self.run_poll_timeouts()
        self.advance(.001)  # release the last driven poll
        self.physical_cost("diagnostic coordinator", min_wakes=3, diagnostic=True)

    def aac_state(self, mode="aac\n", state="advert=aac path=none verdict=- verdict_ms=0\n"):
        """A real installer mode file and a stand-in for the other track's adapter state file."""
        d = self.root / "dp/mx5-aa-dr/waa"
        d.mkdir(parents=True, exist_ok=True)
        (d / "stream-mode").write_text(mode)
        (d / "stream-mode").chmod(0o600)
        a = self.root / "waa-aac"
        a.mkdir(mode=0o700, exist_ok=True)  # waa_state_write creates a private tmpfs directory
        (a / "state").write_text(state)
        # a fresh marker of this build: the daemon's start-time self-test re-run stays off in these tests
        build = hashlib.sha256(Path(DAEMON[-1]).read_bytes()).hexdigest()[:12]
        (d / "aac-selftest").write_text("pass ms=1 bytes=1 build=" + build + "\n")
        (d / "aac-selftest").chmod(0o600)
        self.env["WAA_STREAM_MODE"] = str(d / "stream-mode")
        self.env["WAA_SELFTEST"] = str(d / "aac-selftest")
        self.env["WAA_AAC_DIR"] = str(a)
        # SPEC2's freshness: the state's gen must be the live producer pid; the fixture injects both
        self.env["WAA_AAP_PID"] = "4242"
        self.env["WAA_AAC_STRIKE"] = str(d / "aac-strike")
        return d / "stream-mode", a / "state"

    def selftest_payload(self, outcome="pass", boot_ms="60000", marker=None, mode_text="aac\n"):
        """A stand-in for the other track's payload script and clip, and a stand-in for the installer's marker."""
        d = self.root / "payload"
        d.mkdir(exist_ok=True)
        (d / "aac-selftest.sh").write_text(
            '#!/bin/sh\ncase "${MX5DR_FIXTURE_SELFTEST:-pass}" in\n'
            '  pass) echo "pass ms=10 bytes=100"; exit 0;;\n'
            '  *) echo "fail why=error ms=10"; exit 1;;\n'
            'esac\n')
        (d / "aac-selftest.aac").write_bytes(b"a stand-in clip")
        if marker is not None:
            (d / "aac-selftest").write_text(marker)
            (d / "aac-selftest").chmod(0o600)
        mode = d / "stream-mode"
        mode.write_text(mode_text)
        mode.chmod(0o600)
        self.env.update(WAA_PAYLOAD_DIR=str(d), WAA_SELFTEST=str(d / "aac-selftest"),
                        WAA_STREAM_MODE=str(mode), WAA_SELFTEST_BOOT_MS=boot_ms,
                        WAA_AAC_DIR=str(d / "aac"), MX5DR_FIXTURE_SELFTEST=outcome)
        # The daemon now creates/validates this private directory with the same rule the preload's
        # state.c uses (0700, this uid, no group/other bits): a 0755 fixture would refuse the repair.
        (d / "aac").mkdir(mode=0o700, exist_ok=True)
        (d / "aac").chmod(0o700)
        return d / "aac-selftest", mode

    def test_aac_selftest_rerun_at_daemon_start(self):
        """A stale marker in an aac start is re-run once in a child; a fail result writes stock at once."""
        marker, mode = self.selftest_payload(outcome="fail:error", marker="pass ms=1 bytes=1 build=stale\n")
        self.start()
        self.logged("stream_selftest pass ms=1 bytes=1 build=stale")
        wait_for(lambda: marker.exists() and "stale" not in marker.read_text())
        build = hashlib.sha256(Path(DAEMON[-1]).read_bytes()).hexdigest()[:12]
        self.assertEqual(marker.read_text(), "fail why=error ms=10 build=" + build + "\n")
        wait_for(lambda: mode.read_text() == "stock\nwhy=selftest-error\n")
        self.logged("stream_selftest_result fail why=error")
        print("aac selftest: stale marker re-run in a child, stock written at start", flush=True)

    def test_aac_selftest_fresh_marker_needs_no_rerun(self):
        build = hashlib.sha256(Path(DAEMON[-1]).read_bytes()).hexdigest()[:12]
        marker, mode = self.selftest_payload(outcome="fail:error", marker="pass ms=1 bytes=1 build=" + build + "\n")
        before = marker.read_text()
        self.start()
        self.logged("stream_selftest pass ms=1 bytes=1 build=" + build)
        time.sleep(2)
        self.assertEqual(marker.read_text(), before)
        self.assertEqual(mode.read_text(), "aac\n", "a fail stand-in was run against a fresh marker")

    def test_aac_selftest_waits_until_thirty_seconds_after_boot(self):
        marker, mode = self.selftest_payload(outcome="pass", boot_ms="1000",
                                             marker="pass ms=1 bytes=1 build=stale\n")
        self.start()
        self.logged("stream_selftest pass ms=1 bytes=1 build=stale")
        time.sleep(2)
        self.assertEqual(marker.read_text(), "pass ms=1 bytes=1 build=stale\n", "the child ran before 30 s")
        self.assertEqual(mode.read_text(), "aac\n")

    def test_aac_selftest_timeout_repair_reruns_once_per_boot(self):
        """SPEC2 Additions: mode stock why=selftest-timeout with this build's timeout marker gets one
        re-run at the next start; a pass writes aac for the NEXT start (this start stays stock)."""
        build = hashlib.sha256(Path(DAEMON[-1]).read_bytes()).hexdigest()[:12]
        marker, mode = self.selftest_payload(
            outcome="pass", boot_ms="0", marker=f"fail why=timeout ms=17000 build={build}\n",
            mode_text="stock\nwhy=selftest-timeout\n")
        self.start()
        wait_for(lambda: marker.read_text().startswith("pass ms="), 5)
        wait_for(lambda: mode.read_text() == "aac\n", 5)
        self.logged("stream_selftest_result pass why=- ms=10 bytes=100 next=aac")
        self.logged("stream_selftest_repair mode=aac next=start")
        self.assertTrue((Path(self.env["WAA_AAC_DIR"]) / "selftest-retry").exists(),
                        "the once-per-boot repair flag was not written")
        print("aac selftest: timeout repair re-run passed, mode aac for next start", flush=True)

    def test_aac_verdict_written_within_two_seconds(self):
        """The 1 s poll records a strike for the live producer's verdict within 2 s, WITHOUT ending the
        session. The first strike keeps aac; a second strike on another boot writes stock (SPEC2)."""
        mode, state = self.aac_state()
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("shim=active")
        mark = len(self.log())
        state.write_text("gen=4242 sess=1 advert=aac path=none own_pcm=0 verdict=aac-dead "
                         "verdict_why=own-noout win_units=235 win_out=0 verdict_ms=4321\n")
        wait_for(lambda: "stream_verdict why=own-noout first_why=- strike=1 at=4321" in self.log()[mark:], 3)
        self.assertEqual(mode.read_text(), "aac\n")
        self.assertNotIn("shim_ended", self.log()[mark:], "the verdict ended the session")
        # another boot, same producer: the second strike lowers the mode
        strike = Path(self.env["WAA_AAC_STRIKE"])
        strike.write_text("n=1 boot=boot-0 pcm=0 why=own-noout\n")
        (Path(self.env["WAA_AAC_DIR"]) / "strike-recorded").unlink(missing_ok=True)
        state.write_text("gen=4242 sess=2 advert=aac path=none own_pcm=0 verdict=aac-dead "
                         "verdict_why=own-noout win_units=235 win_out=0 verdict_ms=4321\n")
        wait_for(lambda: mode.read_text() == "stock\nwhy=aac-dead\n", 3)
        # stream.c strike_record writes the mode (finish_lowering) BEFORE its stream_verdict row: the row may come a
        # moment after the mode is seen (the ARM gate under qemu-user, 133fc11: the log held only strike=1 then)
        wait_for(lambda: "stream_verdict why=own-noout first_why=own-noout strike=2 at=4321 session=wireless"
                 in self.log()[mark:], 3)
        print("aac verdict: strike 1 in 2 s keeps aac; strike 2 lowers, session still up", flush=True)
        tcp.close()

    def test_aac_gap_after_the_end_read_gets_a_late_row(self):
        """The first drive's fatal audio gap ended 207 ms after the end read of the adapter's state (cmu-20261124):
        the daemon reads the state once more 2.5 s after a session's end and names that gap for the ended session
        (stream.c stream_end_reread; the stream fixture's lategap case has the rules)."""
        mode, state = self.aac_state(state="gen=4242 sess=1 advert=aac path=own own_units=1 own_pcm=1 verdict=- "
                                           "verdict_ms=0 gap_max=1748 gap_at=1\n")
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("shim=active")
        tcp.close()
        self.logged(" stream mode=")
        end = int(re.search(r"\n(\d+) stream mode=", "\n" + self.log())[1])
        state.write_text("gen=4242 sess=1 advert=aac path=own own_units=1 own_pcm=1 verdict=- verdict_ms=0 "
                         f"gap_max=4062 gap_at={end + 50}\n")
        self.logged(f"stream_late_gap gen=4242 sess=1 gap_max=4062 gap_at={end + 50} after_ms=")
        late = int(re.search(r"\n(\d+) stream_late_gap ", "\n" + self.log())[1])
        self.assertTrue(2000 <= late - end <= 3500, (end, late))
        self.assertEqual(self.log().count("stream_late_gap"), 1)

    def test_aac_wired_session_is_judged(self):
        """A wired Android Auto session in a wireless-enabled aac start gets the same judgement and its own
        row label (SPEC.md "The design" 5). The session counts from its detection: the adapter's counts are read
        before the wired `sample=active` row, so a rescue counted after that row is this session's however long
        the row's own sampling takes (gate k-tbn-merge-a4facc9a-1210-174901 E2-aac-wired: rescued=0 resc_ok=71).
        A FIFO in place of net/snmp holds the daemon in the active row's network sample until the test has
        counted the rescues."""
        mode, state = self.aac_state()
        self.start()
        snmp = self.proc.parent / "net/snmp"
        snmp.parent.mkdir(exist_ok=True)
        os.mkfifo(snmp)
        self.shim.busy = 1
        self.shim.save()
        self.logged("transport=wired sample=active")
        state.write_text("gen=4242 sess=1 advert=aac path=pcm rescued=300 resc_ok=300 verdict=- verdict_ms=0\n")
        end = time.monotonic() + 10
        while True:  # the daemon opens the FIFO for its tcp row right after the active row; release it
            try:
                os.close(os.open(snmp, os.O_WRONLY | os.O_NONBLOCK))
                break
            except OSError as e:  # ENXIO: no reader yet
                if e.errno != errno.ENXIO or time.monotonic() > end:
                    raise
                time.sleep(0.01)
        snmp.unlink()
        self.logged("transport=wired in_segs=-1")  # the held tcp row, written after the release
        self.shim.busy = 0
        self.shim.save()
        self.logged("sample=end session=wired")  # the session end's stream-aac3 row: mode and stream-aac are written
        self.assertEqual(mode.read_text(), "aac\n", "a wired PCM session counted as phone-pcm")
        self.assertIn("stream-aac gen=4242 sess=1 advert=aac path=pcm own_units=0 own_pcm=0 own_skip=0 own_first_ms=-1 "
                      "own_err=0 own_wait=0 rescued=300 resc_ok=300 resc_wait=0 switch=0 switch_why=- verdict=- "
                      "verdict_why=- offer_why=- session=wired", self.log())
        print("aac wired: rescued PCM judged as wired, mode stays aac, session=wired row", flush=True)

    def test_aac_poll_reads_one_file_a_second_and_only_in_an_aac_session(self):
        """Measured with strace: the poll adds one openat of the adapter's state per driven second while an aac
        session runs, none while idle and none in a stock start. The seconds are driven ticks (an offset the
        daemon acknowledges), so a machine that stops the daemon for a while cannot change the count per tick."""
        self.use_clock(stepped=True)
        self.addCleanup(self.resume_wall_clock)
        mode, state = self.aac_state()
        trace = self.root / "trace-aac"
        self.start(trace=trace)
        count = lambda: trace.read_text().count(str(state)) if trace.exists() else 0
        idle = []
        for _ in range(2):
            before = count()
            self.advance(1)
            idle.append(count() - before)
        sample = trace.read_text()
        # amd64 emulation can return raw syscall numbers even with trace=openat.
        if re.search(r"(?m)^\d+\s+syscall_0x[0-9a-f]+\(", sample) and not re.search(
                r"(?m)^\d+\s+(?!syscall_0x)[A-Za-z_]\w*\(", sample):
            self.skipTest("strace emitted raw syscall numbers only; run the AAC poll check on native arm64")
        master, link = self.connect()
        self.addCleanup(os.close, master)
        try:
            tcp = self.happy(link)
        except phone.Fail as exc:
            self.fail(f"{exc}\n{self.log()}")
        self.logged("shim=active")
        active = []
        for _ in range(3):
            before = count()
            self.advance(1)
            active.append(count() - before)
        self.assertEqual(active, [1, 1, 1], "expected one AAC state read per acknowledged tick")
        self.assertEqual(idle, [0, 0], f"the poll ran outside a session: {idle}")
        tcp.close()
        self.logged("shim_ended reason=disconnected")
        # a new offer in a stock start: the poll is not armed at all
        mode.write_text("stock\nwhy=selftest-error\n")
        m, l = self.connect()
        self.addCleanup(os.close, m)
        try:
            t2 = self.happy(l)
        except phone.Fail as exc:
            self.fail(f"{exc}\n{self.log()}")
        self.logged("shim=active")
        stock = []
        for _ in range(3):
            before = count()
            self.advance(1)
            stock.append(count() - before)
        self.assertEqual(stock, [0, 0, 0], f"the poll ran in a stock start: {stock}")
        t2.close()
        print(f"aac poll: {idle} idle reads, {active} reads per driven second of a session, "
              f"{stock} in a stock session", flush=True)

    def test_handsfree_baseline_and_changes_without_dial(self):
        self.use_clock()
        self.hmi_options = ["--slow-handsfree"]
        self.start()
        self.logged("bca service=1 status=3 device=7 result=100 source=query", 2)
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")
        self.bca_cmd("signal 1 3 7 100 -")
        self.bca_cmd("signal 1 6 7 104 -")
        self.bca_cmd("signal 1 6 7 104 -")
        # Observe the next ordinary service-16 query with no RFCOMM dial.
        self.bca_cmd("state 16 6 0 104 -")
        self.bca_barrier()
        self.advance(5)
        self.logged("bca service=16 status=6 device=0 result=104 source=query")
        rows = [r.split(" bca ")[1] for r in self.log().splitlines() if " bca service=1 " in r]
        self.assertEqual(rows, ["service=1 status=3 device=7 result=100 source=query",
                                "service=1 status=6 device=7 result=104 source=signal"])
        self.assertFalse(select.select([self.bca.stdout], [], [], .1)[0])

    def test_stock_bca_unknown_service(self):
        self.start()
        self.logged("bca service=0 status=6 device=0 result=0 source=query", 1)

    def test_listener_worker_busy_recovers_on_held_dial(self):
        self.check_listener_window(at_cutoff=True)

    def test_listener_fast_until_last_millisecond(self):
        self.check_listener_window(at_cutoff=False)

    def check_listener_window(self, at_cutoff):
        self.use_clock(stepped=True)
        self.shim.listen_refusal = "worker-busy"
        self.start()
        self.logged("reply=listen-refused:worker-busy")
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_hold(link)
        state = self.state / "listen.state"

        def withdrawal(count):
            wait_for(lambda: len(self.shim.listens) == count and state.read_text().split()[3] == "5")
            return int(state.read_text().split()[-1])

        self.advance(5)
        first = withdrawal(2)  # first eligible retry opens the fast window
        self.advance(5)
        self.assertEqual(withdrawal(3) - first, 5000)
        self.advance(35 if at_cutoff else 34.999)
        before = withdrawal(4)
        self.advance(5)
        if not at_cutoff:
            self.assertEqual(int(state.read_text().split()[-1]) - first, 44999,
                             "fast listener window ended early")
            return
        self.assertEqual(int(state.read_text().split()[-1]), before, "fast retry at +45 s")
        self.advance(10)
        before = withdrawal(5)
        self.assertEqual(before - first, 55000)
        self.advance(5.452)  # shift health off the long-hold retry deadline
        self.shim.listen_refusal = None  # recovery has no publication
        self.run_poll_timeouts()
        link.expect(1, 25)
        self.assertEqual(int(state.read_text().split()[-1]) - before, 15000)
        self.assertEqual(len(self.shim.lines), 1)
        self.assertEqual((self.state / "listen.state").read_text().split()[4], "1")

    def test_blocked_credentials_close(self):
        self.start()
        master, slave = os.openpty()
        self.addCleanup(os.close, slave)
        try:
            self.bca_cmd(f"signal 16 3 7 100 {os.ttyname(slave)}")
            link = phone.Link(master)
            link.expect(1, 4)
            termios.tcflow(slave, termios.TCOOFF)
            link.send(phone.frame(2))
            self.logged("credential_request n=1")
            link.quiet(.4)
        finally:
            os.close(master)
        self.logged("finish reason=pty-drop")
        self.assertRegex(self.log(), r"finish reason=pty-drop .* credentials_written=0 connect_status_seen=0\b")
        self.assertNotIn("credential_written", self.log())

    def test_credentials_close_before_status(self):
        self.start()
        master, link = self.connect()
        link.expect(1, 4)
        link.send(phone.frame(2))
        link.expect(3, 2)
        os.close(master)
        time.sleep(.2)
        self.assertEqual(self.shim.state, "armed")
        with socket.create_connection(self.shim.tcp, timeout=2) as tcp:
            tcp.sendall(b"A")
            self.logged("projection_activated")

    def test_zero_device_disconnect(self):
        self.start()
        m, slave = os.openpty()
        self.addCleanup(os.close, slave)
        path = os.ttyname(slave)
        self.bca_cmd(f"signal 16 3 7 100 {path}")
        link = phone.Link(m)
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        self.bca_cmd("signal 16 6 0 104 -")
        self.logged("finish reason=probe", 2)
        self.bca_cmd(f"signal 16 3 7 100 {path}")
        link.expect(1, 4)

    def test_redial_down_counters(self):
        self.start(ready=False)
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_hold(link)
        link.send(phone.frame(8))
        link.expect(9, 2)
        self.logged("ap_start bds=")
        (self.ap / "ready").touch()
        self.logged("reply=listen-ok", 20)
        tcp = self.happy(link)
        self.hangup()
        m2, replacement = self.connect(8)
        self.addCleanup(os.close, m2)
        self.expect_hold(replacement)
        replacement.send(phone.frame(2))
        replacement.quiet(.2)
        self.bca_cmd("signal 16 6 8 104 -")
        wait_for(lambda: self.log().count("rfcomm_down ") == 2)
        rows = [r for r in self.log().splitlines() if "rfcomm_down " in r]
        self.assertRegex(rows[0], r"offered=1 .*pre_offer_frames=8:1")
        self.assertRegex(rows[1], r"offered=0 .*pre_offer_bytes=4 pre_offer_frames=2:1")
        self.assertIn("dial=2", rows[1])
        tcp.close()
        self.logged("finish reason=disconnected")
        self.assertRegex(self.log(), r"finish reason=disconnected .*pre_offer_frames=8:1")

    def bca_disconnects(self):
        """The fixture BCA's DisconnectRequest calls since the last call (the daemon's calls go through the bus
        daemon, this command through stdin: a short wait first)."""
        time.sleep(.5)
        self.bca_cmd("disconnects")
        self.assertTrue(select.select([self.bca.stdout], [], [], 6)[0])
        return self.bca.stdout.readline().split()[1:]

    def test_aa_drops_phone_book_and_messages_and_music_only_when_idle(self):
        """Mazda's bca_disconnectProfileForAndroidAuto: phone book (4) and messages (6) are off while AA runs,
        and the stock BCA connects them again when AA ends; it does that only when the phone's AA pairing
        request comes (~121 s into a wireless session). Music (2) is dropped early only on the player status
        rule (the test_a2dp_* tests); without any player status, as here, it is left to the stock. Another
        phone's 4/6 is not ours. Uploads ws68/xSJc: these services connected in
        the power-save sessions. The daemon asks BCA to disconnect them while the wireless session is live:
        those already connected at the start, then each new connect; never hands-free (1), and nothing
        outside the session."""
        self.radio_session_fixture()
        self.start()
        self.bca_cmd("signal 4 3 7 100 -")  # connected before the session: dropped at its start
        self.bca_cmd("signal 1 3 7 100 -")
        self.logged("bca service=4 status=3 device=7")
        self.assertEqual(self.bca_disconnects(), [])
        m, link = self.connect()
        self.addCleanup(os.close, m)
        tcp = self.happy(link)
        self.logged("tcp_accepted source=active")
        self.logged("bca_drop service=4 device=7 sent=1")
        self.assertEqual(self.bca_disconnects(), ["4/7"])
        for svc in (6, 2):
            self.bca_cmd(f"signal {svc} 3 7 100 -")
        self.bca_cmd("signal 4 3 8 100 -")  # another phone
        self.logged("bca service=4 status=3 device=8")
        self.assertEqual(self.bca_disconnects(), ["6/7"])
        tcp.close()
        self.logged("finish reason=disconnected")
        # The stock reconnects them when AA ends: measured after the stock's own disconnect (boot 87: 2, 4, 6
        # connected again 1.8-3.3 s after AA ended); after a daemon disconnect it is a reading of the stock code
        # (event 83 in bca_TopState_EventHandler, 0x11880-0x1195c, reads no record of who disconnected).
        for svc in (4, 6):
            self.bca_cmd(f"signal {svc} 6 7 103 -")
            self.bca_cmd(f"signal {svc} 3 7 100 -")
        wait_for(lambda: self.log().count("bca service=6 status=3 device=7 result=100") == 2)
        self.assertEqual(self.bca_disconnects(), [])
        self.assertEqual(self.log().count("bca_drop "), 2)
        self.assertNotIn("a2dp_idle", self.log())  # music connected, no player status: the stock's

    # A-idle (mazda-bt/AIDLE-PLAN.md): music (2) of the AA phone is dropped while AA runs, once it has been quiet.
    # Fixture evidence: the player status values and their timing are the car's (72326711 = upload 0020, boot
    # 0020 of cmu-20261219-_OXH: PS 3 at 46.682 s, A2DP connected 44.88 s, AA active 57.19 s; c8ed5f8e = 0021:
    # A2DP connected 79.88 s, PS 3 80.292 s, active 82.70 s); a disconnect brings no player status (72326711
    # 178.088 s: the last value 2 stays).
    def a2dp_session(self, before=(), quiet=0):
        """A wireless session of phone 7 started after the fixture lines `before` and `quiet` seconds."""
        self.use_clock()
        self.radio_session_fixture()
        self.start()
        for line in before:
            self.bca_cmd(line)
        if before:
            self.bca_fence()
        if quiet:
            self.advance(quiet)
        m, link = self.connect()
        self.addCleanup(os.close, m)
        tcp = self.happy(link)
        self.logged("tcp_accepted source=active")
        return tcp

    def bca_fence(self):
        """Wait until the daemon has handled every earlier fixture line: one sender, so the signals keep their
        order, and the row of an unused service shows the last one arrived."""
        self.fences = getattr(self, "fences", 0) + 1
        self.bca_cmd(f"signal 9 3 {self.fences} 100 -")
        self.logged(f"bca service=9 status=3 device={self.fences} ")

    def a2dp_drops(self):
        return [r for r in self.log().splitlines() if "bca_drop service=2 " in r]

    def test_a2dp_dropped_at_activation_when_already_quiet(self):
        """0020: paused 10.5 s before AA became active; music goes at the activation, after 4 (the order
        BCA processed 4 and 6 in on the car: 0021 82,374/82,389 ms)."""
        aac = self.root / "waa-aac"  # AA music of an earlier session: not this one's
        aac.mkdir()
        (aac / "state").write_text("start_ms=4242 playing_ms=4300 starts=1\n")
        self.a2dp_session(["signal 2 3 7 100 -", "signal 4 3 7 100 -", "btmusic 3"], quiet=10.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.assertRegex(self.log(), r"a2dp_idle decision=drop at_ms=\d+ quiet_ms=1\d{4}\b")
        self.assertEqual(self.bca_disconnects(), ["4/7", "2/7"])

    def test_a2dp_drop_waits_for_ten_quiet_seconds(self):
        """0021: the status came 2.4 s before the activation, so nothing at the activation; a later change of
        the status (still not playing) starts the ten seconds again."""
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"])
        self.assertEqual(self.bca_disconnects(), [])
        self.advance(5)  # the connection is 5 s and more older than the change below
        self.assertEqual(self.a2dp_drops(), [])
        self.bca_cmd("btmusic 1")
        self.bca_fence()
        self.advance(8)
        self.assertEqual(self.a2dp_drops(), [])
        self.advance(2.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.assertRegex(self.log(), r"a2dp_idle decision=drop at_ms=\d+ quiet_ms=1\d{4}\b")
        self.assertEqual(self.bca_disconnects(), ["2/7"])

    def test_a2dp_kept_when_playing_at_activation(self):
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 2"], quiet=10.5)
        self.logged("a2dp_idle decision=keep why=played")
        self.bca_cmd("btmusic 3")
        self.bca_fence()
        self.advance(12)
        self.assertEqual(self.a2dp_drops(), [])
        self.assertEqual(self.bca_disconnects(), [])

    def test_a2dp_kept_after_playing_in_the_session(self):
        """6a79ac86/6bb78318/dc51a4f9: paused under a second before the activation, playing again 3-5 s after
        it (AA took the music over): nothing is dropped in the session, even when it pauses again."""
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"])
        self.bca_cmd("btmusic 2")
        self.bca_fence()
        self.logged("a2dp_idle decision=keep why=played")
        self.bca_cmd("btmusic 3")
        self.bca_fence()
        self.advance(12)
        self.assertEqual(self.a2dp_drops(), [])
        self.assertEqual(self.bca_disconnects(), [])

    def test_a2dp_stale_status_cleared_at_disconnect(self):
        """A status before a disconnect is not one of the next connection (none comes with a disconnect), and
        a connection that brings no status is the stock's (36d8d21e: none in 44 s)."""
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3", "signal 2 6 7 103 -", "signal 2 3 7 100 -"],
                          quiet=10.5)
        self.advance(12)
        self.assertEqual(self.a2dp_drops(), [])
        self.advance(89)
        self.logged("a2dp_idle decision=keep why=no-status")
        self.assertEqual(self.a2dp_drops(), [])
        self.assertEqual(self.bca_disconnects(), [])

    def test_a2dp_window_closes_100_s_after_its_connection(self):
        """A connection made while AA runs gets 100 s from its own connection, not from activation."""
        self.a2dp_session()
        self.advance(20)
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_fence()
        self.advance(90)  # +110 s: past activation+100, connection+90
        self.bca_cmd("btmusic 3")
        self.bca_fence()
        self.advance(5)  # +115: quiet 5 s, window not closed yet
        self.assertNotIn("a2dp_idle", self.log())
        self.advance(6)  # +121: connection+101, quiet 11 s
        self.logged("a2dp_idle decision=keep why=window")
        self.assertEqual(self.a2dp_drops(), [])
        self.assertEqual(self.bca_disconnects(), [])

    def test_a2dp_new_connections_in_the_session(self):
        """A connection made while AA runs gets its own window and quiet rule; one drop per connection,
        including repeated power-resume reconnects."""
        self.a2dp_session()
        self.advance(20)
        for n in range(3):
            self.bca_cmd("signal 2 3 7 100 -")
            self.bca_cmd("btmusic 3")
            self.bca_fence()
            self.advance(10.5)
            wait_for(lambda: len(self.a2dp_drops()) == n + 1)
            self.bca_cmd("signal 2 6 7 103 -")
        self.logged("bca service=2 status=6 device=7")
        self.assertEqual(len(self.a2dp_drops()), 3)
        self.assertEqual(self.bca_disconnects(), ["2/7", "2/7", "2/7"])

    def test_a2dp_reconnect_after_power_resume_drops_when_quiet(self):
        """6de43dd6: after ACC-off/on with AA still connected, music (2) reconnected at 5,249.2 s
        (5249223 bca service=2 status=3 device=1; 5249452 btmusic player=1) long after activation, after an
        earlier drop and after earlier AA music (4813015 stream_stop n=4). The new connection gets its own
        window and AA music baseline, so it can be dropped when quiet."""
        aac = self.root / "waa-aac"
        aac.mkdir()
        (aac / "state").write_text("start_ms=3210 playing_ms=3300 starts=1\n")
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"], quiet=10.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.advance(3.5)
        self.bca_cmd("signal 2 6 7 103 -")
        self.bca_fence()
        self.advance(120)
        (aac / "state").write_text("start_ms=5424 playing_ms=5500 starts=2\n")
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_cmd("btmusic 1")
        self.bca_fence()
        self.advance(9)
        self.assertEqual(len(self.a2dp_drops()), 1)
        self.advance(1.5)
        wait_for(lambda: len(self.a2dp_drops()) == 2)
        self.assertEqual(self.bca_disconnects(), ["2/7", "2/7"])

    def test_a2dp_reconnect_playing_is_kept(self):
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"], quiet=10.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.advance(3.5)
        self.bca_cmd("signal 2 6 7 103 -")
        self.bca_fence()
        self.advance(120)
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_cmd("btmusic 2")
        self.bca_fence()
        self.logged("a2dp_idle decision=keep why=played")
        self.advance(12)
        self.assertEqual(len(self.a2dp_drops()), 1)
        self.assertEqual(self.bca_disconnects(), ["2/7"])

    def test_a2dp_reconnect_aa_music_after_the_connection_is_kept(self):
        aac = self.root / "waa-aac"
        aac.mkdir()
        (aac / "state").write_text("start_ms=3210 playing_ms=3300 starts=1\n")
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"], quiet=10.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.advance(3.5)
        self.bca_cmd("signal 2 6 7 103 -")
        self.bca_fence()
        self.advance(20)
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_cmd("btmusic 1")
        self.bca_fence()
        self.advance(2)
        (aac / "state").write_text("start_ms=5424 playing_ms=5500 starts=2\n")
        self.advance(10)
        self.logged("a2dp_idle decision=keep why=aa-media")
        self.assertEqual(len(self.a2dp_drops()), 1)
        self.assertEqual(self.bca_disconnects(), ["2/7"])

    def test_a2dp_reconnect_keeps_aa_music_already_flowing(self):
        """AA music can already be playing when A2DP reconnects (start_ms did not change after the
        connection): the preload's aac_bytes keeps rising while it plays, and the connection is kept."""
        aac = self.root / "waa-aac"
        aac.mkdir()
        (aac / "state").write_text("start_ms=3210 playing_ms=3300 starts=1 aac_bytes=1000\n")
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"], quiet=10.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.advance(3.5)
        self.bca_cmd("signal 2 6 7 103 -")
        self.bca_fence()
        self.advance(20)
        (aac / "state").write_text("start_ms=5424 playing_ms=5500 starts=2 aac_bytes=2000\n")
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_cmd("btmusic 1")
        self.bca_fence()
        self.advance(2)
        (aac / "state").write_text("start_ms=5424 playing_ms=5500 starts=2 aac_bytes=20000\n")
        self.advance(10)
        self.logged("a2dp_idle decision=keep why=aa-media")
        self.assertEqual(len(self.a2dp_drops()), 1)
        self.assertEqual(self.bca_disconnects(), ["2/7"])

    def test_a2dp_reconnect_after_played_is_dropped_when_quiet(self):
        """A connection kept because the player was playing does not close the next connection."""
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 2"])
        self.logged("a2dp_idle decision=keep why=played")
        self.advance(20)
        self.bca_cmd("signal 2 6 7 103 -")
        self.bca_fence()
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_cmd("btmusic 1")
        self.bca_fence()
        self.advance(10.5)
        wait_for(lambda: len(self.a2dp_drops()) == 1)
        self.assertEqual(self.bca_disconnects(), ["2/7"])

    def test_a2dp_duplicate_connected_row_keeps_its_connection_state(self):
        """A repeated status 3 for the same device (only result differs) is not a new connection: no
        second request after one was already sent."""
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"], quiet=10.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.advance(3.5)
        self.logged("a2dp_idle result=no-change")
        self.bca_cmd("signal 2 3 7 101 -")
        self.logged("bca service=2 status=3 device=7 result=101")
        self.bca_cmd("btmusic 1")
        self.bca_fence()
        self.advance(12)
        self.assertEqual(len(self.a2dp_drops()), 1)
        self.assertEqual(self.bca_disconnects(), ["2/7"])

    def test_a2dp_kept_once_aa_music_started(self):
        """The preload's AAC Start of this session (state start_ms above the one at the activation) is AA
        music: the window closes even without a player status 2."""
        aac = self.root / "waa-aac"
        aac.mkdir()
        (aac / "state").write_text("start_ms=3210 playing_ms=3300 starts=1\n")  # an earlier session's
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"])
        (aac / "state").write_text("start_ms=4242 playing_ms=4300 starts=2\n")
        self.advance(12)
        self.logged("a2dp_idle decision=keep why=aa-media")
        self.assertEqual(self.a2dp_drops(), [])
        self.assertEqual(self.bca_disconnects(), [])

    def test_a2dp_other_phone_and_outside_the_session_untouched(self):
        tcp = self.a2dp_session(["signal 2 3 8 100 -", "btmusic 3"], quiet=10.5)
        self.advance(12)  # music of another phone than the AA one
        tcp.close()
        self.logged("finish reason=disconnected")
        self.bca_cmd("signal 2 3 7 100 -")  # the AA phone's music after the session
        self.bca_cmd("btmusic 1")
        self.bca_fence()
        self.advance(12)
        self.assertEqual(self.a2dp_drops(), [])
        self.assertNotIn("a2dp_idle", self.log())
        self.assertEqual(self.bca_disconnects(), [])

    def test_a2dp_another_phones_play_leaves_the_window_open(self):
        """Another phone's music playing at the activation and again in the session; then the AA phone's music,
        paused, is dropped."""
        self.a2dp_session(["signal 2 3 8 100 -", "btmusic 2"], quiet=1)
        self.bca_cmd("btmusic 3")
        self.bca_cmd("btmusic 2")
        self.bca_cmd("signal 2 6 8 103 -")
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_cmd("btmusic 3")
        self.bca_fence()
        self.advance(10.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.assertEqual(self.bca_disconnects(), ["2/7"])

    def test_a2dp_status_that_came_during_a_blocking_pass_is_read_first(self):
        """The activation pass sends the pairing result and the daemon is held 1.5 s after it (the fixture's
        evidence delay, as a slow bus flush would): a playing status that arrives meanwhile is read before the
        drop is decided, so music that just started is kept."""
        self.env["WAA_TEST_EVIDENCE_DELAY_MS"] = "1500"
        self.use_clock()
        self.radio_session_fixture()
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_cmd("btmusic 3")
        self.bca_fence()
        self.advance(10.5)
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.assertTrue(select.select([self.bca.stdout], [], [], 6)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.bca_cmd("btmusic 2")  # the daemon is still held
        self.logged("a2dp_idle decision=keep why=played")
        self.assertEqual(self.a2dp_drops(), [])

    def test_a2dp_request_goes_before_its_decision_row(self):
        """The decision row's flash write stalls 3 s (kernel_fixture WAA_TEST_ROW_STALL; the car's logw maxima
        reach 1.6 s): the request is already with BCA while the row waits, so music that starts during the
        stall cannot be cut by a decision taken before it."""
        mark = self.root / "row-stall"
        self.env.update(WAA_TEST_ROW_STALL="a2dp_idle decision=drop", WAA_TEST_ROW_STALL_MS="3000",
                        WAA_TEST_ROW_STALL_MARK=str(mark))
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"], quiet=10.5)
        wait_for(mark.exists)
        self.assertEqual(self.bca_disconnects(), ["2/7"], "the request waited for the decision row")
        self.logged("a2dp_idle decision=drop")

    def test_a2dp_untouched_in_a_wired_session(self):
        self.use_clock()
        self.shim.busy = 1
        self.shim.save()
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.logged("wired-session")
        self.bca_cmd("signal 2 3 7 100 -")
        self.bca_cmd("btmusic 3")
        self.bca_fence()
        self.advance(12)
        self.assertNotIn("a2dp_idle", self.log())
        self.assertEqual(self.bca_disconnects(), [])

    def test_a2dp_spoofed_player_status_ignored(self):
        """Only com.jci.btmusic's owner speaks for the player: a broadcast from another connection never
        reaches the daemon (the match names the sender), one sent to it directly is dropped by the owner check."""
        self.a2dp_session(["signal 2 3 7 100 -"])
        self.bca_cmd("btmusic-spoof 3")
        time.sleep(.5)
        self.advance(12)
        self.assertNotIn("btmusic player=3", self.log())
        self.assertEqual(self.a2dp_drops(), [])
        self.bca_cmd("btmusic 1")  # the owner's status is taken
        self.bca_fence()
        self.advance(10.5)
        self.logged("bca_drop service=2 device=7 sent=1")

    def test_a2dp_no_change_logged_once_and_never_retried(self):
        """BCA leaves music connected after the request: one row, no second request (the stock's 121 s path
        is still there)."""
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"], quiet=10.5)
        self.logged("bca_drop service=2 device=7 sent=1")
        self.advance(3.5)
        self.logged("a2dp_idle result=no-change")
        self.advance(12)
        self.assertEqual(len(self.a2dp_drops()), 1)
        self.assertEqual(self.log().count("a2dp_idle result=no-change"), 1)
        self.assertEqual(self.bca_disconnects(), ["2/7"])

    def test_a2dp_idle_switched_off(self):
        self.env["WAA_A2DP_IDLE"] = "0"
        self.a2dp_session(["signal 2 3 7 100 -", "btmusic 3"], quiet=10.5)
        self.advance(12)
        self.assertNotIn("a2dp_idle", self.log())
        self.assertEqual(self.bca_disconnects(), [])

    def test_live_redial_offered_when_session_disconnects(self):
        """Car upload xSJc, boot 92: the phone left the Wi-Fi and dialled again while the session was live.
        The dial was held (session-live). When the receiver ended that session as disconnected, the held
        dial must get its StartRequest at once, not stay held until the phone gives up (62 s on the car)."""
        self.start(ready=False)
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_hold(link)
        link.send(phone.frame(8))
        link.expect(9, 2)
        self.logged("ap_start bds=")
        (self.ap / "ready").touch()
        self.logged("reply=listen-ok", 20)
        tcp = self.happy(link)
        self.hangup()
        m2, replacement = self.connect()
        self.addCleanup(os.close, m2)
        self.expect_hold(replacement)
        self.logged("reason=session-live")
        tcp.close()
        self.logged("finish reason=disconnected")
        self.expect_start(replacement, 6)
        self.logged("offer_after_hold_ms=")
        self.assertNotIn("offered=0", self.log())
        self.check_rearm_steps("disconnected")

    def check_rearm_steps(self, reason):
        """ws68 boot 95: 3.15 s from finish to the re-offer, of it 0.8 s the AP status. The rearm_steps row
        gives the start and end of each synchronous step between them, in order, all on the log's clock."""
        self.logged("rearm_steps ")
        m = re.search(r"^(\d+) rearm_steps reason=(\S+) fin=(\d+)/(\d+) snap=(\d+)/(\d+) retired=(\d+|-) "
                      r"rearm=(\d+) arm=(\d+)/(\d+) blocked=(\S+) ap=(\d+|-)/(\d+|-) armed=(\d+) ack=(\d+) "
                      r"write=(\d+)$", self.log(), re.M)
        self.assertIsNotNone(m, self.log()[-3000:])
        self.assertEqual(m[2], reason)
        at = lambda i: int(m[i])
        steps = [at(3), at(4), at(5), at(6), at(8), at(9), at(14), at(15), at(16)]
        self.assertEqual(steps, sorted(steps), m[0])
        self.assertEqual(at(16), at(1))
        if m[7] != "-":
            self.assertLessEqual(at(7), at(14))  # arm() waits for the old offer's retirement

    def live_redial(self, quiet, retrans, ack, before=None):
        """A projected wireless session, then the phone dials again (held: session-live) while the receiver's
        connection shows the given TCP_INFO (`before`: what the per-second sample saw before the dial);
        returns the held replacement link and the old session's socket."""
        self.radio_session_fixture()
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        tcp = self.happy(link)
        self.addCleanup(tcp.close)
        self.logged("shim=active")
        if before:
            self.tcp_info(*before)
            time.sleep(1.5)  # at least one per-second sample caches it
            self.tcp_info(quiet, retrans, ack)
        self.hangup()
        m2, replacement = self.connect()
        self.addCleanup(os.close, m2)
        self.expect_hold(replacement)
        self.logged("reason=session-live")
        self.tcp_info(quiet, retrans, ack)
        return replacement, tcp

    def test_live_redial_ends_a_dead_session_early(self):
        """F1, uploads xSJc boot 92 and ws68 boot 95: the phone dialled again while its old session's TCP was
        dead (no data, no ACK, RTO running); the car waited for the receiver's ~10 s ping timeout before
        offering the dial. With the connection dead for 2 s the old session ends and the dial gets its
        StartRequest."""
        replacement, _ = self.live_redial(3000, 2, 3000)
        self.logged("redial_teardown dead_ms=3000")
        self.logged("finish reason=phone-redialled")
        self.expect_start(replacement, 6)
        # the daemon's own end closes the session-start window too (Codex review of the stall rows, 2): its
        # samples stop at the end, not at 60 s
        self.logged(" swin_end n=1 ")
        self.assertRegex(self.log(), r" swin_end n=1 at=\d+ act=\d+ end=session ")
        self.logged("offer_after_hold_ms=")
        # the shim owes the picture/media resume as after the receiver's ping end (codex s203 P1)
        self.assertIn("end-resume", self.shim.lines)
        self.assertNotIn("end", self.shim.lines)
        self.check_rearm_steps("phone-redialled")

    def test_session_start_window_looks_the_connection_up_once(self):
        """Codex review of the stall rows (1, 2): the phone's accept opens the session-start window, but the
        phone is gone before the connection is in the table. The window looked it up in /proc/net/tcp (on the
        car a walk of the whole 131,072-bucket hash) every 500 ms until an activation that never came. Once at
        the accept, never again; the session's end closes the window and its rows follow."""
        self.use_clock(stepped=True)
        self.radio_session_fixture()
        (self.proc.parent / "net/tcp").write_text("  sl  local_address rem_address   st tx_queue rx_queue\n")
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        link.expect(1, 4)
        self.shim.save("starting")
        self.logged("tcp_accepted source=starting")
        for _ in range(30):  # three seconds of the window's 100 ms samples
            self.advance(.1)
        tcp = [p for p in (self.root / "opens").read_text().splitlines() if p.endswith("/net/tcp")]
        self.assertEqual(len(tcp), 1, tcp)
        self.shim.save("idle", "disconnected", 0x118)
        for _ in range(100):
            if " swin_end " in self.log():
                break
            self.advance(.05)
        self.assertIn("finish reason=disconnected", self.log())
        self.assertRegex(self.log(), r" swin_end n=1 at=\d+ act=-1 end=session slots=\d+/\d+ cpu=\d+/\d+ "
                                     r"wall=\d+ find=0:\d+/\d+ ")

    @contextlib.contextmanager
    def blocked_receiver_table(self):
        table = self.proc.parent / "net/tcp"
        row = table.read_bytes()
        table.unlink()
        os.mkfifo(table)
        fd = os.open(table, os.O_RDWR | os.O_NONBLOCK)
        try:
            yield table
        finally:
            # A queued lookup must open the current table when the old reader exits.
            table.unlink()
            table.write_bytes(row)
            os.write(fd, row)
            os.close(fd)

    def test_blocked_receiver_lookup_allows_pairing_and_window_samples(self):
        # qr05 boot 111 daemon.log:18287-18296,18322,18350. Hold the table read
        # until the pairing result has actually reached the BCA peer.
        self.use_clock(stepped=True)
        self.radio_session_fixture()
        self.tcp_info(100, 0, 100)
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        link.expect(1, 4)
        with self.blocked_receiver_table() as table:
            self.shim.save("starting")
            self.logged("tcp_accepted source=starting")
            wait_for(lambda: str(table) in (self.root / "opens").read_text(), 6)
            self.shim.save("active")
            self.assertTrue(select.select([self.bca.stdout], [], [], 6)[0],
                            "pairing waited for the diagnostic TCP table")
            self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
            self.shim.activated = 1
            self.shim.save()
            self.logged("projection_activated")
            for _ in range(12):
                self.advance(.1)
        for _ in range(10):
            self.advance(.1)
        self.shim.save("idle", "disconnected", 0x118)
        self.logged("finish reason=disconnected")
        for _ in range(10):
            self.advance(.05)
        from runpy import run_path
        decode = run_path(str(Path(__file__).resolve().parents[2] / "tools/daemon_rows.py"))["windows"]
        window, = decode(self.log().splitlines()).values()
        sampled, due = map(int, window["end"]["slots"].split("/"))
        self.assertEqual(sampled, due)
        self.assertGreaterEqual(sampled, 13)
        self.assertTrue(all(s is not None and s["data_ms"] is None for s in window["slots"][:13]))
        self.assertTrue(window["end"]["find"].startswith("1:"), window["end"])
        self.assertTrue(any(s and s["data_ms"] == 100 for s in window["slots"][13:sampled]))
        active, = (r for r in self.log().splitlines() if " resources sample=active " in r)
        self.assertIn(" tcpopt=?", active)
        end, = (r for r in self.log().splitlines() if " link kbps=" in r)
        self.assertIn("tcpopt=ts,sack,ws", end.split())

    def test_replacement_activates_with_previous_receiver_lookup_pending(self):
        self.use_clock(stepped=True)
        self.radio_session_fixture()
        self.tcp_info(100, 0, 100)
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_start(link, 6)
        with self.blocked_receiver_table() as table:
            self.shim.save("starting")
            self.logged("tcp_accepted source=starting")
            opens = self.root / "opens"
            wait_for(lambda: str(table) in opens.read_text())
            self.shim.save("idle")
            self.logged("finish reason=disconnected")
            master, link = self.connect()
            self.addCleanup(os.close, master)
            self.expect_start(link, 6)
            self.shim.save("active")  # the replacement's first observed accept
            self.logged("resources sample=active")
        self.advance(.1)
        wait_for(lambda: opens.read_text().splitlines().count(str(table)) == 2)
        self.advance(1)
        self.advance(60)
        self.logged("resources sample=minute")
        self.shim.save("idle")
        self.logged("resources sample=end")
        self.stop_daemon()  # drain both windows
        log = self.log()
        self.assertRegex(log, r" swin_end n=1 [^\n]* find=-1:0/0 ")
        self.assertRegex(log, r" swin_end n=2 [^\n]* find=1:")
        first, end = (r for r in log.splitlines() if " link kbps=" in r)
        self.assertIn("rxq=0/0", first.split())
        self.assertIn("tcpopt=ts,sack,ws", first.split())
        self.assertNotIn(" tcpopt=", end)

    def keeps_live_session(self, quiet, retrans, ack, before=None):
        replacement, tcp = self.live_redial(quiet, retrans, ack, before)
        replacement.quiet(3)
        self.assertNotIn("redial_teardown", self.log())
        self.assertNotIn("end", self.shim.lines)
        self.assertNotIn("end-resume", self.shim.lines)
        tcp.close()
        self.logged("finish reason=disconnected")
        self.expect_start(replacement, 6)

    def test_live_redial_keeps_a_session_without_rto(self):
        """F1 control: quiet but no retransmission timeout running is the session-live hold of v1.6.12;
        the session ends only when the receiver says so."""
        self.keeps_live_session(3000, 0, 3000)

    def test_live_redial_keeps_a_session_that_recovered_since_the_sample(self):
        """codex s203 P2: the per-second sample saw the connection dead, then data and ACKs came back before
        the phone dialled; a fresh lookup at the dial must keep the session."""
        self.keeps_live_session(20, 0, 10, before=(3100, 2, 3100))

    def test_live_redial_keeps_a_session_that_still_acks(self):
        """F1 control: the phone still ACKs (100 ms ago) though no data came: not dead."""
        self.keeps_live_session(3000, 2, 100)

    @staticmethod
    def write_video(aac, sid, ended, starts, frames):
        lists = " ".join(f"{k}=" + ",".join(["0"] * 64) for k in ("fin", "fout", "kib", "fmax"))
        (aac / "video.t").write_text(
            f"vidmon=1 pid=4242 resolved=1 pub=thread probe=1 vdrop=off sid={sid} ended={ended} starts={starts} frames={frames} "
            f"out={frames} bytes=0 keys=0 fails=0 frame_max=0 gap100=0 gap250=0 gap500=0 gap_max=0 gap_at=0 "
            "out_gap100=0 out_gap250=0 out_gap500=0 out_max=0 out_at=0 first_ms=0 last_ms=0 sec=10 "
            f"{lists} worst=- oworst=- burst=0/0/0/0/0/0,0/0/0/0/0/0\n")
        (aac / "video.t").rename(aac / "video")

    def test_video_window_row_counts_this_sessions_video(self):
        """main.c finish -> vwin.c: the frame count is this session's (video.c video_session_count, from the
        record at CONNECTED to the end), never the earlier session's record of the same aap_service."""
        aac = self.root / "aac"
        aac.mkdir(mode=0o700)
        inst = self.root / "inst"
        inst.mkdir(mode=0o700)
        (inst / "video-window").write_text("8\n")
        (inst / "video-window").chmod(0o600)
        (aac / "vwin").write_text("window=8 pid=4242\n")

        self.write_video(aac, 1, 1, 2, 900)  # an earlier session's record of this aap_service, deinit done
        self.env.update(WAA_AAC_DIR=str(aac), WAA_VIDEO_WINDOW=str(inst / "video-window"))
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        tcp = self.happy(link)
        self.logged("tcp_accepted source=active")
        self.write_video(aac, 2, 0, 1, 30)  # this session's record: played, 30 frames
        tcp.close()
        self.logged("finish reason=disconnected")
        self.assertRegex(self.log(), r"vwin state=window=8 file=8 frames=30 starts=1 connected_ms=\d+ next=8 why=- "
                                     r"misses=0\n")

    def test_session_summary_is_on_flash_before_the_power_cut(self):
        """Upload cmu-20261219-_OXH boot 0018 (wireless/daemon.log rows 10430-10442): the phone's Bluetooth link
        dropped (`wpp=DISCONNECTED` at 3,268,760 ms, then `bca ... status=6`) while its Wi-Fi session went on
        (`radio sta=1 sig=-92` at 3,315,706 ms, the minute `link` row still 8-11 kbit/s), and the CMU lost power
        before the receiver ended the session: no `shim_ended`, `video_session` or `finish` row. In the same
        daemon.log the receiver's `disconnected` end came 2.4-94 s after `wpp=DISCONNECTED`, and one session
        went on for 47 minutes after it. The flash holds only what the daemon synced
        (data_persist is relfs; vm.dirty_expire_centisecs=3000 in the same upload's vm-writeback.txt), and
        WAA_TEST_LOG_SYNC records the daemon.log length at each sync: a power cut keeps that prefix.
        1. At the PTY drop of a projected session the daemon writes the session's video summary as `video_hold`
           and syncs the log, before the session ends.
        2. The end still writes its own `video_session` once, and its rows are synced at the end, not left to
           the kernel's writeback (the minute sync stops with the session)."""
        synced = self.root / "log-sync-size"
        self.env["WAA_TEST_LOG_SYNC"] = str(synced)
        durable = lambda: (self.state / "daemon.log").read_bytes()[:int(synced.read_text() or 0)
                                                                  if synced.exists() else 0].decode()
        aac = self.root / "aac"
        aac.mkdir(mode=0o700)
        self.env["WAA_AAC_DIR"] = str(aac)
        self.start()
        m, link = self.connect()
        tcp = self.happy(link)
        self.logged("projection_activated ")
        self.write_video(aac, 1, 0, 1, 30)  # this session's record: played, 30 frames
        os.close(m)  # the phone's RFCOMM goes; its Wi-Fi session stays
        self.logged("wpp=DISCONNECTED")
        try:
            wait_for(lambda: " video_hold " in durable())
        except AssertionError:
            self.fail(f"no synced video_hold row while the session is live\n{self.log()[-3000:]}")
        hold = durable()
        self.assertRegex(hold, r"\n\d+ video_hold transport=wireless sid=1 ended=0 starts=1 frames=30/30 bytes=0 ")
        self.assertNotIn("shim_ended", self.log())
        self.assertNotIn(" finish ", self.log())
        self.write_video(aac, 1, 0, 1, 45)  # the session goes on after the drop
        tcp.close()
        self.logged("finish reason=disconnected")
        try:
            wait_for(lambda: " finish reason=disconnected " in durable())
        except AssertionError:
            self.fail(f"the end's rows are not synced\n{self.log()[-3000:]}")
        end = durable()
        for kind in (" shim_ended reason=disconnected ", " video_session transport=wireless sid=1 ended=0 starts=1 "
                     "frames=45/45 ", " vwin state="):
            self.assertIn(kind, end)
        log = self.log()
        self.assertEqual(log.count(" video_hold "), 1, log)
        self.assertEqual(log.count(" video_session "), 1, log)

    def test_second_incident_survives_rotation(self):
        oem = self.root / "oem"
        oem.touch()
        self.env["WAA_OEM_LOG"] = str(oem)
        self.start()
        for count in range(1, 4):
            m, link = self.connect()
            self.expect_start(link, 4)
            link.send(phone.frame(8))
            link.expect(9, 2)
            os.close(m)
            self.logged(f"finish reason=pty-drop failures={count}")
        incident = "00:00:01.000 kernel[0] Warn wlcore: ERROR firmware boot failed"
        later = "00:00:02.000 kernel[0] Info wlcore: firmware booted"
        oem.write_text("00:00:01.000 kernel[0] Warn (: ) wlcore: ERROR firmware boot failed private-first\n")
        self.identity(101)
        self.logged("bds_restarted scope=this_boot", 8)
        snap = self.state / "volatile.snap"
        wait_for(lambda: incident in snap.read_text().splitlines(), 2)
        oem.write_text("00:00:02.000 kernel[0] Info (: ) wlcore: firmware booted private-later\n")
        self.stop_daemon()
        rows = snap.read_text().splitlines()
        for row in ("event=exit", incident, later):
            self.assertIn(row, rows)
        self.assertFalse(any("private-first" in r or "private-later" in r for r in rows))

    def test_previous_boot_interrupted_bds_exit(self):
        self.state.mkdir(mode=0o700)
        boot = "00000000-0000-0000-0000-000000000000"
        header = f"waa-snapshot-v1 boot={boot}\n"
        prior = header + "event=bds-restarted\n[oem]\nincident-line\n[kernel]\n[decisions]\n[end]\n"
        (self.state / ".bds-snapshot").write_text(prior)
        (self.state / "volatile.snap").write_text(header + "event=exit-pending\n[end]\n")
        (self.state / "daemon.stop").touch()
        self.start(bus=False)
        self.assertEqual(self.daemon.wait(8), 0)
        self.assertEqual((self.state / "volatile.snap.1").read_text(), prior)

    def test_redial_after_no_accept(self):
        self.use_clock()
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        link.send(phone.frame(6, phone.pb([(1, 0)])))
        self.logged("type=6 value=0")
        self.hangup()
        m2, replacement = self.connect()
        self.addCleanup(os.close, m2)
        self.expect_hold(replacement)
        self.shim.hold = True
        try:
            self.advance(41)
            self.assertIn("finish reason=tcp-timeout", self.log())
            self.assertRegex(self.log(), r"finish reason=tcp-timeout .* dial=1 credentials_written=0 connect_status_seen=1\b")
            replacement.quiet(.3)
            self.assertEqual(self.shim.lines[-1], "end")
        finally:
            self.shim.hold = False
        replacement.expect(1, 4)
        self.assertEqual(len(self.shim.lines), 3)

    def test_redial_after_receiver_failure(self):
        self.start()
        master, link = self.connect()
        link.expect(1, 4)
        link.send(phone.frame(2))
        link.expect(3, 2)
        os.close(master)
        second, redial = self.connect()
        self.addCleanup(os.close, second)
        self.expect_hold(redial)
        self.shim.save("idle", "disconnected")
        redial.expect(1, 4)
        self.assertEqual(self.shim.lines, ["arm bca:7 192.168.53.1 5288"] * 2)

    def test_late_btstart(self):
        self.check_final_activation_edge(btstart=False)

    def test_last_handsfree_signal(self):
        self.check_final_activation_edge(btstart=True)

    def check_final_activation_edge(self, btstart):
        self.use_clock(stepped=True)
        self.shim.activated = self.shim.pairreq = 0
        self.shim.btstart = int(btstart)
        self.start()
        if btstart:
            self.bca_cmd("state 1 6 0 104 -")
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.advance(14.025)
        missing = "not-connected" if btstart else "btstart"
        self.logged(f"skipped={missing} connected_ms=14025")
        self.advance(.044)
        if btstart:
            self.bca_cmd("state 1 3 7 100 -")
            self.bca_cmd("signal 1 3 7 100 -")
        else:
            self.shim.btstart = 1
            self.shim.save()
        # At +14.069 the regular recheck would be past the +15 s cutoff.
        if btstart:
            self.logged("bca service=1 status=3 device=7 result=100 source=signal")
            self.run_poll_timeouts()  # the deferred check must wake the loop itself
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.logged(f"activation_fallback sent=1 connected_ms={14225 if btstart else 14069}")

    def test_handsfree_query_interval(self):
        self.use_clock(stepped=True)
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        self.bca_cmd("state 1 6 0 104 -")
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.happy(link)
        self.advance(2)
        self.logged("skipped=not-connected connected_ms=2000")

        self.advance(.400)
        self.bca_cmd("signal 1 3 7 100 -")
        self.logged("skipped=not-connected connected_ms=2400")
        for i in range(1, 6):
            self.advance(.025)
            self.bca_cmd("signal 1 3 7 100 -")
            # A following row from the same sender fences each notification.
            self.bca_cmd(f"signal 2 3 {i} 100 -")
            self.logged(f"service=2 status=3 device={i} result=100 source=signal")

        self.advance(.074)
        self.bca_cmd("handsfree-count")
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0])
        # One registration sample, the query on the stock start (btstart is set at CONNECTED), the +2 s query
        # and one immediate edge query.
        self.assertEqual(self.bca.stdout.readline().strip(), "4", "early Handsfree requery")
        self.run_poll_timeouts()
        self.logged("skipped=not-connected connected_ms=2600")
        self.bca_cmd("handsfree-count")
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "5")
        self.assertNotIn("activation_fallback sent=", self.log())

    def negative_handsfree_queries(self, intervals):
        self.use_clock(stepped=True)
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        self.bca_cmd("state 1 6 0 104 -")
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.happy(link)
        for interval in intervals:
            self.advance(interval)
            self.logged(f"skipped=not-connected connected_ms={self.offset} ")

    def test_handsfree_signal_crosses_cutoff(self):
        # The twelve ordinary rechecks each run 67 ms late. The last negative
        # is at +14.804 s, so normal signal spacing would run out at +15.004 s.
        self.negative_handsfree_queries([2] + [1.067] * 12)
        self.advance(.001)
        self.bca_cmd("state 1 3 7 100 -")
        self.bca_cmd("signal 1 3 7 100 -")
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0], "missed pre-cutoff result")
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.logged("activation_fallback sent=1 connected_ms=14805 ")
        self.shim.activated = 1
        self.shim.save()
        self.logged("projection_activated connected_ms=14805 vwin=- ping=-\n")
        self.advance(.195)
        self.assertEqual(self.log().count("activation_fallback sent="), 1)

    def test_activation_row_names_the_video_window_value(self):
        """C13 (adv17 fable F13): the preload's vwin state is "window=<n>"; the activation row prints the
        value (vwin=8), not a doubled key (vwin=window=8). The ping and receive timeouts (waa/aacfix/ping.c) the same
        way: "timeout=10000 recv=14000" prints as ping=10000/14000."""
        aac = Path(tempfile.mkdtemp(prefix="waa-vwin-"))
        self.addCleanup(shutil.rmtree, aac, True)
        aac.chmod(0o700)
        (aac / "vwin").write_text("window=8 pid=4242\n")
        (aac / "ping").write_text("timeout=10000 recv=14000 pid=4242\n")
        self.env["WAA_AAC_DIR"] = str(aac)
        self.negative_handsfree_queries([2] + [1.067] * 12)
        self.advance(.001)
        self.bca_cmd("state 1 3 7 100 -")
        self.bca_cmd("signal 1 3 7 100 -")
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0], "missed pre-cutoff result")
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.shim.activated = 1
        self.shim.save()
        self.logged("projection_activated connected_ms=14805 vwin=8 ping=10000/14000\n")

    def ping_row(self, line):
        """the activation row of a session whose preload wrote `line` to its ping state"""
        aac = Path(tempfile.mkdtemp(prefix="waa-ping-"))
        self.addCleanup(shutil.rmtree, aac, True)
        aac.chmod(0o700)
        (aac / "ping").write_text(line)
        self.env["WAA_AAC_DIR"] = str(aac)
        self.negative_handsfree_queries([2] + [1.067] * 12)
        self.advance(.001)
        self.bca_cmd("state 1 3 7 100 -")
        self.bca_cmd("signal 1 3 7 100 -")
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0], "missed pre-cutoff result")
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.shim.activated = 1
        self.shim.save()

    def test_activation_row_names_a_ping_mismatch(self):
        """ping.c's ping states other than timeout=<ms> (mismatch, error) print as their first word, the receive
        timeout after a slash."""
        self.ping_row("mismatch at=0x3c6b4 recv=14000 pid=4242\n")
        self.logged("projection_activated connected_ms=14805 vwin=- ping=mismatch/14000\n")

    def test_activation_row_names_a_receive_timeout_mismatch(self):
        """the receive timeout's states other than its value (mismatch, error-<why>) print as they are, at their
        widest too."""
        self.ping_row("error why=restore recv=error-mprotect pid=4242\n")
        self.logged("projection_activated connected_ms=14805 vwin=- ping=error/error-mprotect\n")

    def test_handsfree_signal_at_cutoff_only_once(self):
        self.negative_handsfree_queries([2, 12.800])
        self.advance(.001)
        self.bca_cmd("signal 1 3 7 100 -")  # BCA's actual reply still contradicts the signal
        self.logged("skipped=not-connected connected_ms=14801 ")
        self.advance(.001)
        self.bca_cmd("signal 1 3 7 100 -")
        self.bca_cmd("signal 2 3 9 100 -")
        self.logged("service=2 status=3 device=9 result=100 source=signal")
        self.advance(.197)  # dispatch the second edge with time left to query
        self.advance(.001)
        self.logged("finish reason=activation-timeout failures=1")
        self.bca_cmd("handsfree-count")
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0])
        # Registration, the query on the stock start (set at CONNECTED), two ordinary queries, one exception.
        self.assertEqual(self.bca.stdout.readline().strip(), "5", "extra pre-cutoff query")
        self.assertNotIn("activation_fallback sent=", self.log())

    def test_handsfree_spacing_just_inside_cutoff(self):
        self.negative_handsfree_queries([2, 12.799])
        self.advance(.002)
        self.bca_cmd("state 1 3 7 100 -")
        self.bca_cmd("signal 1 3 7 100 -")
        self.logged("service=1 status=3 device=7 result=100 source=signal")
        self.advance(.197)
        self.assertFalse(select.select([self.bca.stdout], [], [], .1)[0], "early pre-cutoff result")
        self.advance(.001)
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.logged("activation_fallback sent=1 connected_ms=14999 ")

    def test_missing_btstart_times_out(self):
        self.use_clock()
        self.shim.activated = self.shim.pairreq = self.shim.btstart = 0
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.advance(3)
        self.advance(13)
        # without the stock start the cutoff moves once to CONNECTED + 30 s (stock libdbus reply race)
        self.logged("activation_extend reason=no-btstart connected_ms=")
        self.assertNotIn("activation_timeout", self.log())
        self.advance(13)
        self.assertNotIn("activation_timeout", self.log())
        self.advance(2)
        self.logged("activation_timeout btstart=0 handsfree=qualified pairreq=0")
        self.assertEqual(self.log().count("activation_extend"), 1)
        self.assertNotIn("activation_fallback sent=", self.log())

    def test_btstart_during_query_across_cutoff(self):
        """review-dbus-race 1: a Handsfree query starts at +14.8 s without the stock start; the start comes and
        the clock passes +15 s while the query blocks. The cutoff still moves once (the daemon had not seen the
        start before it), and the next check sends; no activation_timeout for a session that is fine."""
        self.use_clock(stepped=True)
        self.env["WAA_TEST_CLOCK_EAGER"] = "1"  # time moves while the blocking query is in flight
        self.hmi_options = ["--slow-handsfree"]
        self.shim.activated = self.shim.pairreq = self.shim.btstart = 0
        self.start()
        self.logged("bca service=1 status=3 device=7 result=100 source=query")
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")  # readiness
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.advance(2)
        self.assertTrue(select.select([self.bca.stdout], [], [], 4)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")
        self.logged("skipped=btstart connected_ms=2000 ")
        self.request_advance(12.8)
        self.assertTrue(select.select([self.bca.stdout], [], [], 4)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")  # in flight from +14.8 s
        self.shim.btstart = 1
        self.shim.save()
        self.request_advance(.3)
        self.assertTrue(select.select([self.bca.stdout], [], [], 4)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query", self.log()[-600:])
        self.assertTrue(select.select([self.bca.stdout], [], [], 4)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.logged("activation_fallback sent=1 connected_ms=15100 ")
        self.shim.activated = 1
        self.shim.save()
        self.logged("projection_activated connected_ms=15100 ")
        log = self.log()
        self.assertIn("activation_extend reason=no-btstart connected_ms=15100", log)
        self.assertEqual(log.count("activation_extend"), 1)
        self.assertNotIn("activation_timeout", log)
        self.assertNotIn("skipped=btstart connected_ms=14800", log)  # the in-flight query was not judged

    def test_btstart_read_before_cutoff_keeps_it(self):
        """review-dbus-race2 1: Handsfree down; the stock start comes during a query that ends at +14.98 s, and
        the daemon's next look is only after +15 s. The start read at +14.98 s was seen before the cutoff: no
        extension, activation_timeout at the cutoff."""
        self.use_clock(stepped=True)
        self.env["WAA_TEST_CLOCK_EAGER"] = "1"  # time moves while the blocking query is in flight
        self.hmi_options = ["--slow-handsfree"]
        self.shim.activated = self.shim.pairreq = self.shim.btstart = 0
        self.start()
        self.logged("bca service=1 status=3 device=7 result=100 source=query")
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")  # readiness
        self.bca_cmd("state 1 6 0 104 -")
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.advance(2)
        self.assertTrue(select.select([self.bca.stdout], [], [], 4)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")
        self.logged("skipped=not-connected connected_ms=2000 ")
        self.request_advance(12.8)
        self.assertTrue(select.select([self.bca.stdout], [], [], 4)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")  # in flight from +14.8 s
        # the start in place (no rename: no wake), and +14.98 s for the query's end (no wake either)
        state = self.shim.path / "state"
        with state.open("r+") as f:
            text = f.read().replace("btstart=0 ", "btstart=1 ", 1)
            f.seek(0)
            f.write(text)
            f.truncate()
        self.shim.btstart = 1
        self.offset += 180
        with self.clock.open("r+b") as f:
            f.write(struct.pack("=I", self.offset))
        self.logged("skipped=not-connected connected_ms=14980 ")
        self.assertIn("btstart=1 handsfree=not-connected", self.log())
        self.advance(.04)  # the next look, after the cutoff
        self.logged("activation_timeout btstart=1 handsfree=not-connected pairreq=0")
        self.assertNotIn("activation_extend", self.log())

    def test_late_handsfree(self):
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        self.bca_cmd("state 1 6 0 104 -")
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.logged("skipped=not-connected", 4)
        self.assertIn("service=1 state=6 device=0 result=104", self.log())
        self.bca_cmd("state 1 3 7 100 -")
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.shim.pairreq = self.shim.activated = 1
        self.shim.save()
        self.logged("projection_activated")

    def test_boot_handsfree_rows_around_service16_dial(self):
        self.use_clock(stepped=True)
        self.shim.activated = self.shim.pairreq = 0
        self.bus()
        self.bca_cmd("state 1 6 0 104 -")
        self.bca_barrier()
        self.start(bus=False)
        self.logged("bca service=1 status=6 device=0 result=104 source=query")
        self.logged("reply=listen-ok")
        master, link = self.connect(device=1)
        self.addCleanup(os.close, master)
        self.happy(link)
        self.advance(2)
        self.logged("skipped=not-connected connected_ms=2000 service=1 state=6 device=0")
        self.assertFalse(select.select([self.bca.stdout], [], [], .1)[0])

        self.advance(.250)
        self.bca_cmd("state 1 3 1 100 -")
        self.bca_cmd("signal 1 3 1 100 -")
        self.logged("bca service=1 status=3 device=1 result=100 source=signal")
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.logged("sent=1 connected_ms=2250 service=1 state=3 device=1 result=100")

    def test_pair_request_during_handsfree_query(self):
        self.hmi_options = ["--slow-handsfree"]
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        self.logged("bca service=1 status=3 device=7 result=100 source=query")
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")  # readiness
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.assertTrue(select.select([self.bca.stdout], [], [], 4)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "handsfree-query")
        self.shim.pairreq = 1
        self.shim.save()
        self.assertFalse(select.select([self.bca.stdout], [], [], 1.5)[0])
        self.shim.activated = 1
        self.shim.save()
        self.logged("projection_activated")
        self.assertNotIn("activation_fallback sent=", self.log())

    def test_handsfree_query_recovers(self):
        # the stock start comes after BCA stopped answering (at CONNECTED the query on it would succeed)
        self.shim.activated = self.shim.pairreq = self.shim.btstart = 0
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.bca.send_signal(signal.SIGSTOP)
        try:
            self.shim.btstart = 1
            self.shim.save()
            self.logged("skipped=query-failed", 4)
        finally:
            self.bca.send_signal(signal.SIGCONT)
        self.assertTrue(select.select([self.bca.stdout], [], [], 3)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")

    def test_transient_listen_held(self):
        self.shim.listen_refusal = "update-info"
        self.start()
        self.logged("reply=listen-refused:update-info")
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.shim.listen_refusal = None
        first = link.recv(7, "retry")
        if first == (9, b""):
            first = link.recv(7, "offer after retry")
        self.assertEqual(first[0], 1)

    def test_receiver_available_edge(self):
        self.shim.recv = 0
        self.shim.listen_refusal = "no-aap-session"
        self.start()
        self.logged("reply=listen-refused:no-aap-session")
        self.shim.listen_refusal = None
        self.shim.recv = 1
        self.shim.save()
        self.logged("reply=listen-ok")
        self.assertEqual(len(self.shim.listens), 2)

    def test_idle_worker_exit_after_log_eof(self):
        self.use_clock(stepped=True)
        self.start(ready=False)
        wait_for((self.ap / "worker").exists)
        (self.ap / "exiting").touch()
        (self.ap / "stop").touch()
        self.logged("ap_worker_exit status=0", 3)

    def test_cold_boot_has_no_down_to_run(self):
        # A cold boot: /var is /tmp/var on the car (a RAM disk), so the AP's private run directory
        # does not exist. Every record of ours (the request, the children's identities, the owned
        # markers, the locks) lives there: "ap.sh down" would only create it and release nothing
        # (about 1.1 s of spawns at ~33 s of uptime on the car, cmu-20261123-f7c4 daemon.log).
        run = self.root / "cold-run"
        self.env["WAA_AP_RUN"] = str(run)
        self.start(ready=False)
        self.logged("ap_start bds=")
        wait_for((run / "calls").exists)
        self.assertEqual((run / "calls").read_text().split()[0], "up", self.log())
        self.assertIn("ap_down skipped=no-run-dir", self.log())
        self.assertNotIn("ap_down_failed", self.log())

    def test_cleanup_can_finish_before_worker_reap(self):
        self.start()
        (self.ap / "exiting").touch()
        (self.ap / "ready").unlink()
        self.shim.save()
        self.logged("ap-unavailable")
        wait_for(lambda: not (self.ap / "worker").exists())
        # Observe cleanup completion while the old supervisor is still exiting.
        until = time.monotonic() + .5
        while time.monotonic() < until:
            self.shim.save()
            time.sleep(.03)
        self.assertIsNone(self.daemon.poll(), self.log())
        self.assertNotIn("ap_supervisor_still_live", self.log())
        self.assertEqual((self.ap / "calls").read_text().split().count("down"), 2)

    def test_held_dial_worker_loss(self):
        self.use_clock()
        self.start(ready=False)
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_hold(link)
        wait_for((self.ap / "worker").exists)
        (self.ap / "blm").unlink()
        self.memory(100 * 1024)
        (self.ap / "stop").touch()
        self.logged("ap-unavailable")
        wait_for(lambda: (self.ap / "calls").read_text().split().count("down") == 2)
        (self.ap / "ready-on-up").touch()
        self.memory(200 * 1024)
        self.advance(6)
        link.quiet(.2)
        self.assertEqual((self.ap / "calls").read_text().split().count("up"), 1)
        (self.ap / "blm").touch()
        self.advance(6)
        link.expect(1, 6)
        self.assertEqual((self.ap / "calls").read_text().split()[:4], ["down", "up", "down", "up"])

    def test_starting_survives_accept_deadline(self):
        self.use_clock()
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        link.send(phone.frame(2))
        link.expect(3, 2)
        self.advance(74)  # Credentials written, no observed ConnectStatus.
        with socket.create_connection(self.shim.tcp, timeout=2) as tcp:
            self.logged("tcp_accepted source=starting")
            self.advance(8)
            self.assertEqual(self.shim.state, "starting")
            tcp.sendall(b"A")
            self.logged("shim=active")

    def test_third_tcp_attempt_after_join(self):
        self.use_clock()
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        link.send(phone.frame(6, phone.pb([(1, 0)])))
        self.logged("type=6 value=0")
        self.advance(33)
        self.assertNotIn("finish reason=tcp-timeout", self.log())
        with socket.create_connection(self.shim.tcp, timeout=2) as tcp:
            tcp.sendall(b"A")
            self.logged("projection_activated")

    def test_second_dial_preserves_starting_and_active_pty(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        with socket.create_connection(self.shim.tcp, timeout=2) as tcp:
            self.logged("tcp_accepted source=starting")
            for device in (8, 9):
                newcomer, slave = os.openpty()
                self.addCleanup(os.close, newcomer)
                try:
                    self.bca_cmd(f"signal 16 3 {device} 100 {os.ttyname(slave)}")
                    self.logged(f"rfcomm_second device={device} current_device=7", 2)
                finally:
                    os.close(slave)
                poll = select.poll()
                poll.register(newcomer, select.POLLHUP)
                self.assertEqual(poll.poll(1000), [(newcomer, select.POLLHUP)])
                self.bca_cmd(f"signal 16 6 {device} 104 -")
                link.send(phone.frame(8))
                link.expect(9, 2)
                if device == 8:
                    tcp.sendall(b"A")
                    self.logged("projection_activated")
            self.assertEqual(self.log().count("rfcomm source="), 1)
            self.assertNotIn("end", self.shim.lines)

    @physical_case
    def test_live_redial_is_hold_only(self):
        self.response_clock()
        self.trace_snapshots(1500)
        self.use_clock(stepped=True)
        self.start()
        tcp = self.happy(self.dial_link())
        first_seen = int(re.search(r"^(\d+) rfcomm .* dial=1$", self.log(), re.M)[1])
        self.hangup()
        self.logged("bca service=16 status=6")
        self.advance(59.999)
        # Queue the new BCA dial at the minute boundary. Both the hold and
        # the ongoing session's live capture are due on the next loop pass.
        offset = self.responses.stat().st_size
        dial_ms = self.coordinator_now() + 1  # the tick delivered with this dial
        self.daemon.send_signal(signal.SIGSTOP)
        try:
            proc = Path(f"/proc/{self.daemon.pid}/status")
            wait_for(lambda: re.search(r"^State:\s+T", proc.read_text(), re.M))
            with self.clock.open("r+b") as f:
                f.seek(16)
                f.write(struct.pack("=I", 1))  # apply the requested step on BCA readiness
                f.seek(0)
                f.write(struct.pack("=I", self.offset + 1))
            m2, link2 = self.connect(8)
            self.addCleanup(os.close, m2)
            self.bca_barrier()
        finally:
            resumed_at = time.monotonic_ns()
            self.daemon.send_signal(signal.SIGCONT)
        dial = self.response_start(dial_ms, resumed_at)
        # The AP status helper can complete several 10 ms polls before
        # activation. Compare the exact driven stimulus to the first dial.
        interval = (dial_ms - first_seen) & 0xffffffff
        self.assertGreaterEqual(interval, 60000)
        self.logged(f"redial_interval_ms={interval} dial=2\n")
        print(f"driven redial_interval_ms={interval} dial=2", flush=True)
        self.shim.save()  # wake the poll serving the new PTY
        self.expect_hold(link2)
        self.response_budget("active redial hold", dial, 9, offset)
        # The due capture must contain the hold for this second dial even
        # when the fixture reads the PTY after the whole capture has finished.
        snap = self.state / "volatile.snap"
        wait_for(lambda: snap.exists() and "\nevent=live\n" in snap.read_text())
        holds = re.findall(r"^\d+ hold_write_ms=\d+ .* reason=(\S+)$", snap.read_text(), re.M)
        self.assertIn("session-live", holds, "live snapshot preceded the redial hold")
        link2.send(phone.frame(2))
        link2.quiet(.3)
        tcp.close()
        self.logged("finish reason=disconnected")
        link2.quiet(.3)
        self.assertEqual(len(self.shim.lines), 1)

    def test_blocked_redial_hold_expires_independently(self):
        self.use_clock()
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        tcp = self.happy(link)
        self.hangup()
        m2, slave = os.openpty()
        self.addCleanup(os.close, m2)
        self.addCleanup(os.close, slave)
        termios.tcflow(slave, termios.TCOOFF)
        self.bca_cmd(f"signal 16 3 8 100 {os.ttyname(slave)}")
        self.logged("rfcomm source=signal device=8")
        self.advance(12)
        self.logged("redial_hold_timeout")
        self.assertFalse(select.select([tcp], [], [], .1)[0])
        self.assertEqual(self.shim.state, "active")
        self.assertEqual(len(self.shim.lines), 1)

    def test_rfcomm_close_while_starting(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        link.send(phone.frame(2))
        link.expect(3, 2)
        with socket.create_connection(self.shim.tcp, timeout=2) as tcp:
            self.logged("tcp_accepted source=starting")
            self.hangup()
            link.quiet(.2)
            tcp.sendall(b"A")
            self.logged("projection_activated")
            self.assertNotIn("end", self.shim.lines)

    def test_rfcomm_close_after_join(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        link.send(phone.frame(6, phone.pb([(1, 0)])))
        self.logged("wpp=PHONE_STATUS")
        self.hangup()
        time.sleep(.2)
        self.assertEqual(self.shim.state, "armed")
        with socket.create_connection(self.shim.tcp, timeout=2) as tcp:
            tcp.sendall(b"A")
            self.logged("shim=active")

    def test_stop_helper_after_crash(self):
        # Use the real shell entry point, its manifest and flock handoff.
        payload = self.root / "data_persist/mx5-aa-dr/waa"
        (payload / "ap").mkdir(parents=True)
        self.state = self.root / "data_persist/waa"
        shim = self.root / "tmp/waa"
        shim.parent.mkdir()
        with self.shim.lock:
            self.shim.path.rename(shim)
            self.shim.path = shim
        run = self.root / "var/run/waa-ap"
        run.parent.mkdir(parents=True)
        self.ap.rename(run)
        self.ap = run
        self.env.update(WAA_AP_RUN=str(run), WAA_DIR=str(shim), WAA_STATE=str(self.state),
                        WAA_BLM_BOOT=str(run / "blm"), WAA_WIFI_READY=str(run / "start_wifi_ready"))
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.happy(link)
        self.daemon.kill()
        self.daemon.wait(3)
        (self.root / ".mx5dr-fixture").touch()
        sysdir = self.proc.parent / "sys/kernel/random"
        sysdir.mkdir(parents=True)
        shutil.copyfile("/proc/sys/kernel/random/boot_id", sysdir / "boot_id")
        shutil.copy(HERE / "ap.py", payload / "ap/ap.sh")
        (payload / "ap/lib.sh").touch()
        exe = payload / "waa-daemon"
        exe.write_text("#!/bin/sh\nexec " + shlex.join(DAEMON) + ' "$@"\n')
        exe.chmod(0o700)
        members = ("waa-daemon", "ap/ap.sh", "ap/lib.sh")
        (payload / "payload.sha256").write_text("".join(
            f"{hashlib.sha256((payload / m).read_bytes()).hexdigest()}  {m}\n" for m in members))
        tools = self.root / "bin"
        tools.mkdir()
        for name, body in (("sync", "exit 0"), ("busybox", 'limit=$3; sig=$5; shift 5; exec timeout -s "$sig" "$limit" "$@"')):
            path = tools / name
            path.write_text("#!/bin/sh\n" + body + "\n")
            path.chmod(0o700)
        helper = HERE.parents[2] / "aa-dr/packaging/stop_waa.sh"
        result = subprocess.run(["sh", str(helper)], capture_output=True, text=True, timeout=18,
                                env=dict(self.env, MX5DR_FIXTURE_ROOT=str(self.root),
                                         PATH=str(tools) + ":" + os.environ["PATH"]))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("waa_stop=stopped", result.stdout)
        self.assertEqual(self.shim.lines.count("end"), 1)
        self.assertFalse((run / "worker").exists())
        self.assertFalse((run / "session").exists())
        self.assertIn("event=exit", (self.state / "volatile.snap").read_text())

    def test_save_logs_detects_native_dhcp_orphan(self):
        (self.root / ".mx5dr-fixture").touch()
        (self.root / "data_persist/waa").mkdir(parents=True, mode=0o700)
        sysdir = self.proc.parent / "sys/kernel/random"
        sysdir.mkdir(parents=True)
        shutil.copyfile("/proc/sys/kernel/random/boot_id", sysdir / "boot_id")
        tools = self.root / "bin"
        tools.mkdir()
        sync = tools / "sync"
        sync.write_text("#!/bin/sh\nexit 0\n")
        sync.chmod(0o700)
        orphan = self.proc.parent / "1234"
        orphan.mkdir()
        (orphan / "comm").write_text("waa-dhcp\n")
        helper = HERE.parents[2] / "aa-dr/packaging/stop_waa.sh"
        for config, expected, status in (
            (b"/var/run/waa-ap/dhcp.conf.extra", "waa_stop=not_running", 0),
            (b"/var/run/waa-ap/dhcp.conf", "waa_stop=timeout alive=waa-dhcp", 1),
        ):
            with self.subTest(config=config):
                (orphan / "cmdline").write_bytes(b"waa-daemon\0--ap-dhcp\0" + config + b"\0")
                result = subprocess.run(
                    ["sh", str(helper)], capture_output=True, text=True, timeout=10,
                    env=dict(self.env, MX5DR_FIXTURE_ROOT=str(self.root),
                             PATH=str(tools) + ":" + os.environ["PATH"]),
                )
                self.assertEqual(result.stdout.strip(), expected, result.stderr)
                self.assertEqual(result.returncode, status, result.stderr)

    def test_stop_reconciles_dead_daemon(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.daemon.kill()
        self.daemon.wait(4)
        (self.state / "daemon.stop").touch()
        self.start(bus=False)
        self.assertEqual(self.daemon.wait(10), 0)
        self.assertEqual(self.shim.lines.count("end"), 1)
        self.assertFalse((self.ap / "session").exists())
        self.assertIn("event=exit", (self.state / "volatile.snap").read_text())

    def test_stop_awaits_terminal_releases_radio(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.shim.teardown = 1
        self.shim.save()
        (self.state / "daemon.stop").touch()
        wait_for(lambda: self.shim.state == "idle")
        wait_for(lambda: not (self.ap / "worker").exists())
        time.sleep(.3)
        self.assertIsNone(self.daemon.poll())
        self.shim.teardown = 0
        self.shim.cleanup = "unconfirmed"  # shim exhausted its terminal-status grace
        self.shim.save()
        self.assertEqual(self.daemon.wait(4), 0)
        self.logged("shim_end_fallback cleanup=unconfirmed")

    def test_owner_stop_goes_directly_to_ap_down(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.assertTrue((self.ap / "session").exists())
        calls_file = self.ap / "calls"
        before = len(calls_file.read_text().splitlines())
        (self.state / "daemon.stop").touch()
        self.assertEqual(self.daemon.wait(30), 0)
        calls = calls_file.read_text().splitlines()[before:]
        self.assertEqual(calls, ["down"])
        self.assertEqual((self.ap / "down-session").read_text().splitlines()[-1], "ended")
        log = self.log()
        self.assertNotIn("chsw_probe", log)
        self.assertNotIn("chsw_link", log)
        self.assertIn("finish reason=stop-marker", log)

    def test_bds_after_breaker(self):
        self.start()
        self.shim.pin = "failed"
        self.shim.save()
        self.logged("offers_stopped reason=pin-failed")
        self.identity(101)
        # The daemon looks at bds once per 5 s tick (QUERY_MS): the usual wait
        # here is 4.5 s, so the default 6 s left 1.4 s and ran out once under
        # the ARM emulation while six reviewers' jobs shared the server.
        self.logged("bds_restarted scope=this_boot", 15)
        # Owner 2026-12-05: wireless starts on every boot. Neither stop leaves a
        # file that could refuse a later boot.
        for name in ("bt-fail", "disable-next-start"):
            self.assertFalse(os.path.lexists(self.state / name), name)

    def test_usb_preemption_after_offer(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        self.shim.save("idle", "usb-aa-attach", 0x2001)
        self.logged("finish reason=usb-aa-attach failures=0")

    def test_idle_query_and_zero_device_refusal(self):
        self.bus()
        self.bca_cmd("state 16 0 0 0 -")
        self.start(bus=False)
        self.logged("bca_idle service=16 status=0 device=0", 2)
        self.assertNotIn("bca_refused", self.log())
        self.bca_cmd("signal 16 3 0 100 -")
        self.logged("bca_refused reason=zero-device status=3")
        self.assertNotIn("rfcomm source=", self.log())

    def test_finish_reports_connect_status_on_rejection(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        link.send(phone.frame(2))
        link.expect(3, 2)
        link.send(phone.frame(6, phone.pb([(1, -11)])))
        self.logged("finish reason=phone-status")
        self.assertRegex(self.log(), r"finish reason=phone-status .* credentials_written=1 connect_status_seen=1\b")

    def test_zero_device(self):
        self.start()
        m, link = self.connect(0)
        self.addCleanup(os.close, m)
        link.quiet(.5)
        self.logged("reason=zero-device status=3")
        self.assertFalse(self.shim.lines)

    def test_activation_fallback(self):
        self.use_clock()
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.assertTrue(select.select([self.bca.stdout], [], [], 4)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.logged("activation_fallback sent=1")
        # btstart was set before CONNECTED: the first look sends (no grace of 2 s)
        self.assertRegex(self.log(), r"activation_fallback sent=1 connected_ms=\d{1,3} service=1 state=3 device=7 result=100")
        self.advance(13)  # the send came within a second of CONNECTED: its +15 s cutoff is still ahead
        self.assertNotIn("finish reason=activation-timeout", self.log())
        self.advance(3)
        self.assertIn("finish reason=activation-timeout failures=1", self.log())
        self.assertFalse(select.select([self.bca.stdout], [], [], .1)[0])

    def test_fallback_follows_the_stock_start_without_a_grace(self):
        """The fallback answers the BLM's StartBtConnection (btstart=1) as soon as it is seen and a Handsfree
        answer for the offered device qualifies, not at CONNECTED + 2 s: a bonded phone at GAL >= 1.6 never
        sends the in-session pairing request (every session of every car log), so those seconds only delayed
        every start. A phone that does send it is answered by the BLM itself in any mode (an already-paired
        phone's request: the BLM's own ready-to-pair reply), its later request is handed to BCA (blm L3 d late,
        e2e), and one seen before the check owns the answer (test_pair_request_owns_activation)."""
        self.use_clock(stepped=True)
        self.shim.activated = self.shim.pairreq = self.shim.btstart = 0
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.advance(.8)
        self.assertFalse(select.select([self.bca.stdout], [], [], .3)[0], "a result before the stock start")
        self.shim.btstart = 1
        self.shim.save()
        self.assertTrue(select.select([self.bca.stdout], [], [], 2)[0], "no result on the stock start")
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.logged("activation_fallback sent=1 connected_ms=800 service=1 state=3 device=7 result=100")

    def test_fallback_upper_bound_without_the_stock_start(self):
        """Without the stock start the first check still comes at CONNECTED + 2 s (skipped=btstart), then
        every second, as before."""
        self.use_clock(stepped=True)
        self.shim.activated = self.shim.pairreq = self.shim.btstart = 0
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.advance(2)
        self.logged("activation_fallback skipped=btstart connected_ms=2000 ")
        self.assertFalse(select.select([self.bca.stdout], [], [], .1)[0])

    def test_activation_after_fallback(self):
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        tcp = self.happy(link)
        self.assertTrue(select.select([self.bca.stdout], [], [], 8)[0])
        self.assertEqual(self.bca.stdout.readline().strip(), "pairing 1")
        self.shim.activated = 1
        self.shim.save()
        self.logged("projection_activated")
        self.hangup()
        self.assertFalse(select.select([tcp], [], [], .3)[0], "RFCOMM close ended TCP")
        self.assertNotIn("end", self.shim.lines)
        tcp.close()
        self.logged("finish reason=disconnected failures=0")

    def test_activation_requires_offered_handsfree_peer(self):
        self.use_clock()
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        self.bca_cmd("state 1 3 8 100 -")
        m, link = self.connect(7)
        self.addCleanup(os.close, m)
        self.happy(link)
        self.logged("skipped=other-handle", 4)
        self.advance(14)
        self.logged("finish reason=activation-timeout")
        self.assertIn("activation_timeout btstart=1 handsfree=other-handle pairreq=0", self.log())
        self.assertFalse(select.select([self.bca.stdout], [], [], .1)[0])

    def test_pair_request_owns_activation(self):
        self.shim.activated = 0
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.assertFalse(select.select([self.bca.stdout], [], [], 6)[0])
        self.shim.activated = 1
        self.shim.save()
        self.logged("projection_activated")
        self.assertNotIn("end", self.shim.lines)

    def test_rtnl_held_does_not_block_the_coordinator(self):
        lock = self.root / "rtnl-held"
        self.env["WAA_TEST_RTNL_HELD"] = str(lock)
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        lock.touch()
        try:
            self.shim.save("idle", "session-stopped")
            self.logged("finish reason=session-stopped", timeout=3)
        finally:
            lock.unlink()
            tcp.close()

    def test_address_snapshot_recovers_a_missed_notification(self):
        self.use_clock(stepped=True)
        assigned = self.root / "snapshot-address"
        delayed = self.root / "snapshot-pid"
        loss = self.ap / ".address-loss"
        self.env["WAA_TEST_SNAPSHOT_ADDR"] = str(assigned)
        self.env["WAA_TEST_DELAY_WAITPID"] = str(delayed)

        def release_snapshot():
            pid = int(delayed.read_text())
            stat = Path(f"/proc/{pid}/stat")
            wait_for(lambda: stat.read_text().rsplit(") ", 1)[1].startswith("Z "), timeout=2)
            delayed.unlink()

        assigned.touch()
        self.start(ready=False)
        self.addCleanup(self.resume_wall_clock)
        self.logged("reply=listen-ok")
        release_snapshot()
        loss.touch()
        wait_for(lambda: self.log().count("listen_address present=1") == 2, timeout=2)

        # The next ENOBUFS arrives while waitpid still reports that helper
        # running. present=0 acknowledges the loss before we release the child.
        assigned.unlink()
        loss.unlink()
        wait_for(lambda: self.log().count("listen_address present=0") == 2, timeout=2)
        # Restore the address outside the route watch: only a fresh snapshot can see it.
        assigned.touch()
        release_snapshot()
        self.advance(5)  # The health tick reaps the helper and starts the pending snapshot.
        wait_for(lambda: self.log().count("listen_address present=1") == 3, timeout=2)

    def test_boot_listen_address_then_ready_and_new_gen(self):
        self.shim.registered = False
        self.shim.save()
        self.start()
        wait_for(lambda: (self.ap / "address").exists())
        self.assertEqual(self.shim.listens, [])
        self.shim.registered = True
        self.shim.save()
        self.logged("reply=listen-ok")
        self.shim.restart("fixture-2")
        wait_for(lambda: len(self.shim.listens) == 2)
        self.assertEqual(self.shim.listens, ["listen 192.168.53.1 5288"] * 2)
        self.assertFalse(self.shim.lines)

    @physical_case
    def test_boot_listen_ready_then_address_retry(self):
        self.check_address_retry("update-info-0x1", 1000)

    def test_worker_busy_retries_on_address_edge(self):
        self.check_address_retry("worker-busy", 5000)

    def check_address_retry(self, refusal, cooldown):
        self.use_clock(stepped=True)
        self.shim.listen_refusal = refusal
        self.start(ready=False)
        self.logged("listen_ready gen=")
        self.advance(5)  # complete a health tick before the first send
        self.advance(1)  # give the send and the health tick distinct deadlines
        self.assertFalse(self.shim.listens)
        with self.timing.watch() if cooldown == 1000 else contextlib.nullcontext() as watch:
            (self.ap / "assigned").touch()  # address before DHCP or ready marker
            self.logged("reply=listen-refused:" + refusal)
            self.advance(.452)
            self.assertEqual(len(self.shim.listens), 1)
            self.shim.listen_refusal = None
            (self.ap / "assigned").unlink()
            self.logged("listen_address present=0")
            (self.ap / "assigned").touch()
            wait_for(lambda: self.log().count("listen_address present=1") == 2)
            self.run_poll_timeouts()
            self.logged("reply=listen-ok", 20)
        sends = [int(row.split()[0]) for row in self.log().splitlines() if " listen_sent " in row]
        self.assertEqual(sends[1] - sends[0], cooldown)
        self.assertEqual(len(self.shim.listens), 2)
        if cooldown == 1000:
            # FIFO receipt to receipt, including both checkpoint I/O and scheduling.
            # The step supplies 452 ms. Allow over 1.6 s on top of the remaining
            # 548 ms for the two address changes and a loaded host or ARM emulator.
            elapsed = self.shim.listen_arrivals[1] - self.shim.listen_arrivals[0]
            self.timing.score("listener retry at shim FIFO seconds", elapsed, 2.2, operator.lt, watch=watch)
        self.assertFalse((self.ap / "ready").exists())

    def test_listen_retry_on_ready_edge_is_bounded(self):
        self.shim.listen_refusal = "no-aap-session"
        self.start()
        sent = []

        def cooldown_over():
            return time.monotonic_ns() // 1000000 >= sent[-1] + 1000

        for attempt in (1, 2, 3):
            wait_for(lambda: self.log().count("reply=listen-refused:") == attempt, 7)
            # A wired active/end sample acknowledges each observed ready edge.
            # Keep the low level published until the daemon consumes it.
            self.shim.busy = 1
            self.shim.save()
            wait_for(lambda: self.log().count("transport=wired sample=active") == attempt)
            checkpoint = (self.state / "listen.state").read_text().split()
            self.assertEqual(int(checkpoint[4]), attempt)
            sent.append(int(checkpoint[-1]))

            # Exercise early edges for the interval, then a late edge for the cap.
            if attempt == 3:
                wait_for(cooldown_over)
            self.shim.busy = 0
            self.shim.save()
            wait_for(lambda: self.log().count("transport=wired sample=end") == attempt)
            wait_for(cooldown_over)
            self.shim.save()  # Wake the daemon with the same ready level.
        self.stop_daemon()
        self.assertEqual(self.log().count("listen_sent "), 3)
        self.assertEqual(len(self.shim.listens), 3)
        self.assertTrue(all(b - a >= 1000 for a, b in zip(sent, sent[1:])))

    def test_listen_memory_without_phone(self):
        self.use_clock(stepped=True)
        self.start(ready=False)
        wait_for(lambda: (self.ap / "worker").exists())
        self.advance(5)
        self.advance(1)
        self.memory(150 * 1024 - 1)
        (self.ap / "assigned").touch()
        self.logged("memory_block decision=listen")
        self.assertFalse(self.shim.listens)
        self.memory(150 * 1024)
        self.run_poll_timeouts()  # quiet memory recovery is sampled at the health tick
        self.logged("reply=listen-ok", 20)
        observations = [int(row.split()[0]) for row in self.log().splitlines()
                        if " memory_block decision=listen " in row or " listen_sent " in row]
        self.assertEqual(observations[1] - observations[0], 4000)
        self.assertEqual(len(self.shim.listens), 1)
        self.assertFalse(self.shim.lines)

    def test_ap_relaunch_keeps_boot_listen(self):
        self.start()
        # The supervisor not scheduled while the AP goes away (a loaded host: the Mac gate's eight parallel
        # suites, 2026-11-23): the daemon's "down" child writes its stop before the supervisor has seen any
        supervisor = int((self.ap / "worker").read_text())
        os.kill(supervisor, signal.SIGSTOP)
        try:
            (self.ap / "ready").unlink()
            (self.ap / "stop").touch()
            self.logged("ap_retry requires=eligible-dial")
            calls = self.ap / "calls"
            wait_for(lambda: calls.read_text().split().count("down") >= 2)
            time.sleep(0.3)  # that "down" has written its stop
            # The test leaves "stop" alone: removing it here took the daemon's stop request away, the supervisor
            # never saw one, and the fixture's "down" returned 0 after its 3 s with the supervisor alive, which
            # the daemon rightly called fatal (ap_supervisor_still_live). "down" itself clears it at its end, as
            # ap.sh does, before the retry starts (the retry waits for that cleanup child).
        finally:
            os.kill(supervisor, signal.SIGCONT)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        # The retry starts only after the cleanup child of the first AP has
        # ended; under eight parallel suites that child alone took 3.1 s.
        self.logged("ap_retry remaining=0", 20)
        (self.ap / "ready").touch()
        link.expect(1, 6)
        self.assertEqual(len(self.shim.listens), 1)

    def test_boot_listen_terminal_refusal(self):
        self.shim.listen_refusal = "bad-args"
        self.start()
        self.logged("reply=listen-refused:bad-args")
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_hold(link)
        self.shim.save()
        link.quiet(0.4)
        self.assertFalse(self.shim.lines)
        self.assertEqual(len(self.shim.listens), 1)

    def test_boot_listen_restart_while_pending(self):
        self.shim.hold_listen = True
        self.start()
        wait_for(lambda: self.shim.listens)
        self.daemon.kill()
        self.daemon.wait(5)
        ready = self.log().count("bca_ready")
        self.start(bus=False)
        wait_for(lambda: self.log().count("bca_ready") > ready)
        self.shim.hold_listen = False
        self.logged("reply=listen-ok")
        wait_for(lambda: self.log().count("ap_start bds=") == 2)
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_start(link, 7)
        self.stop_daemon()
        self.start(bus=False)
        wait_for(lambda: self.log().count("ap_start bds=") == 3)
        m, link = self.connect(8)
        self.addCleanup(os.close, m)
        self.expect_start(link, 7)
        self.assertEqual(len(self.shim.listens), 1)

    def test_stop_fences_pending_boot_listen(self):
        self.shim.hold_listen = True
        self.start()
        wait_for(lambda: len(self.shim.listens) == 1)
        self.daemon.terminate()
        time.sleep(0.4)
        self.assertIsNone(self.daemon.poll(), "clean stop acknowledged outstanding receiver IPC")
        self.shim.hold_listen = False
        self.assertEqual(self.daemon.wait(6), 0)
        self.logged("reply=listen-ok")
        self.assertFalse(self.shim.lines)

    def test_stalled_drain_releases_without_end(self):
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 5)
        self.shim.drain = "stalled"
        self.shim.save()
        self.assertEqual(self.daemon.wait(6), 0)
        self.assertEqual(self.log().count("shim-retired reason=drain-stalled"), 1)
        self.assertNotIn("end", self.shim.lines)
        self.assertFalse((self.ap / "worker").exists())

    def test_late_ap_arm_ack_then_second_session_and_sigterm(self):
        self.start(ready=False)
        master, link = self.connect()
        with contextlib.ExitStack() as close:
            close.callback(os.close, master)
            self.logged("rfcomm")
            self.expect_hold(link)
            link.quiet(0.2)
            self.assertFalse(self.shim.lines)
            self.shim.hold = True
            self.logged("ap_start bds=")
            (self.ap / "ready").touch()
            wait_for(lambda: self.shim.lines)
            self.assertEqual(self.shim.lines, ["arm bca:7 192.168.53.1 5288"])
            link.quiet(0.2)
            self.shim.hold = False
            self.happy(link).close()
            self.logged("disconnected")
            self.hangup()
            m2, link2 = self.connect(9)
            close.callback(os.close, m2)
            self.happy(link2)
            self.stop_daemon()
            wait_for(lambda: self.shim.state == "idle")
            self.assertFalse((self.ap / "worker").exists())
            self.assertEqual(self.daemon.returncode, 0)

    def test_stop_marker_active_captures_logs_and_releases_ap(self):
        oem = self.root / "running_log"
        self.env["WAA_OEM_LOG"] = str(oem)
        self.env["WAA_KLOG_FILE"] = str(self.root / "klog")
        (self.root / "klog").write_text("<6>[   20.000000] wlcore: loaded\n")
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.happy(link)
        ssid, key = (self.state / "credentials").read_text().splitlines()
        (self.shim.path / "log").write_text("0 ev ARM a=0 b=0\n" * 6000 + "123 state active\n")
        # The stock hostapd never writes stdout: its lines exist only in the
        # OEM running log, which the snapshot filters (adv1 C2/C3).
        (self.ap / "hostapd.log").write_text(key + "\n")
        (self.ap / "dhcp.log").write_text("Sending ACK to 192.168.53.2\n" * 1000 + ssid + "\n")
        oem.write_text("00:01:00.000 hostapd[900] Info (: ) wlan0: STA 6a:11:22:33:44:55 WPA: "
                       "pairwise key handshake completed (RSN)\n"
                       f"00:01:00.100 hostapd[900] Info (: ) wpa_passphrase={key}\n"
                       "00:01:00.200 GUI_SCHEDMAINT[204] Info (x.c:1 f) unrelated\n")
        (self.ap / "other.log").symlink_to(self.state / "credentials")
        (self.state / "daemon.stop").mkdir()
        self.assertEqual(self.daemon.wait(9), 0)
        self.assertGreater(int((self.root / "waa-aac/radio-stop").read_text()), 0)
        self.assertEqual(self.shim.state, "idle")
        self.assertFalse((self.ap / "worker").exists())
        snap = (self.state / "volatile.snap").read_text()
        self.assertLessEqual(len(snap.encode()), 65536)
        for evidence in ("state=idle", "123 state active", "Sending ACK", "exit reason=stop-marker",
                         "WPA: pairwise key handshake completed",
                         "[kernel]\n<6>[   20.000000] wlcore: loaded\n", "\nclock mono_ms="):
            self.assertIn(evidence, snap)
        self.assertNotIn("6a:11:22", snap)
        self.assertNotIn("GUI_SCHEDMAINT", snap)
        # adv1 C4: one-trip evidence rows.
        log = self.log()
        for row in ("bca service=16 status=3 device=7 result=100 source=signal",
                    "credential_request n=1 since_offer_ms=", "credential_written n=1 since_offer_ms=",
                    " build=", "clock mono_ms=", "limits stack_kib=",
                    "resources transport=ap sample=ap-ready", "resources transport=ap sample=exit"):
            self.assertIn(row, log)
        for secret in (ssid, key):
            self.assertNotIn(secret, snap)
        self.assertFalse((self.state / "disable-next-start").exists())

    def test_late_launcher_preserves_frozen_snapshot(self):
        self.start()
        (self.state / "daemon.stop").mkdir()
        self.assertEqual(self.daemon.wait(8), 0)
        snap = self.state / "volatile.snap"
        frozen = snap.read_bytes()
        self.assertIn(b"state=idle", frozen)
        self.start(bus=False, ready=False)
        self.assertEqual(self.daemon.wait(3), 0)
        self.assertEqual(snap.read_bytes(), frozen)

    def test_latches_of_an_older_release_do_not_stop_offers(self):
        # Owner 2026-12-05: wireless starts on every boot. The cross-boot
        # latches of v1.6.13 and earlier (bt-fail, disable-next-start) are left
        # alone as evidence and no longer read: the daemon offers.
        self.state.mkdir(mode=0o700)
        (self.state / "disable-next-start").write_text("reason=pin-failed boot=older-incident\n")
        (self.state / "bt-fail").write_text("reason=bds-restarted boot=older-incident count=1\n")
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        self.assertNotIn("offers_stopped", self.log())
        self.assertNotIn("offers_suspended", self.log())

    def test_preexisting_stop_prevents_delayed_start(self):
        self.state.mkdir(mode=0o700)
        (self.state / "daemon.stop").touch()
        self.start(bus=False, ready=False)
        self.assertEqual(self.daemon.wait(3), 0)
        self.assertNotIn("ap_start", self.log())
        self.assertFalse(self.shim.lines)

    def test_pin_failed_stops_on_first_observation(self):
        self.start()
        self.shim.pin = "failed"
        self.shim.save()
        self.logged("offers_stopped")
        self.assertFalse(self.shim.lines)
        self.assertFalse(os.path.lexists(self.state / "disable-next-start"))   # this boot only
        self.assertIn(" 0 1 ", (self.state / "state").read_text())
        self.assertEqual(self.log().count("offers_stopped reason=pin-failed"), 1)
        self.stop_daemon()
        previous = self.log().count("bca_ready")
        self.start(bus=False)
        wait_for(lambda: self.log().count("bca_ready") > previous)
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_hold(link)
        link.quiet(0.3)
        self.assertEqual(self.log().count("offers_stopped reason=pin-failed"), 1)

    def test_failed_pin_arm_reply_latched_once(self):
        self.start()
        self.shim.hold = True
        master, link = self.connect()
        try:
            wait_for(lambda: self.shim.lines)
            # Defensive reply decoding. A real failed activation normally only publishes state.
            self.shim.pin = "failed"
            self.shim.hold = False
            self.logged("offers_stopped reason=pin-failed")
            self.expect_hold(link)
            link.quiet(0.2)
        finally:
            os.close(master)
        self.assertIsNone(self.daemon.poll())
        self.assertEqual(self.log().count("pin-failed"), 1)
        self.assertIn(" 0 1 ", (self.state / "state").read_text())

    def test_evidence_rows_and_coalesced_pre_admission_snapshots(self):
        # adv1 C4/C7: what a held phone sent before any offer, change-only BCA
        # rows for every service, and one deferred checkpoint for many lapses.
        self.start(ready=False)
        snap = self.state / "volatile.snap"
        self.bca_cmd("signal 1 3 7 100 -")
        self.bca_cmd("signal 1 3 7 100 -")
        master, slave = os.openpty()
        self.addCleanup(os.close, slave)
        path = os.ttyname(slave)
        self.bca_cmd(f"signal 16 3 7 100 {path}")
        link = phone.Link(master)
        self.expect_hold(link)
        # IN_ACCESS is delivered after a successful slave read. If the daemon
        # read only part of our single write, wait for the next read as well.
        libc = ctypes.CDLL(None, use_errno=True)
        access = libc.inotify_init1(os.O_CLOEXEC)
        self.assertGreaterEqual(access, 0, os.strerror(ctypes.get_errno()))
        try:
            watch = libc.inotify_add_watch(access, os.fsencode(path), 0x1)  # IN_ACCESS
            self.assertGreaterEqual(watch, 0, os.strerror(ctypes.get_errno()))
            link.send(phone.frame(2) + phone.frame(7, phone.pb([(3, 0)])))
            while True:
                self.assertTrue(select.select([access], [], [], STALL_SECONDS)[0], "no PTY read acknowledgement")
                os.read(access, 4096)
                if not select.select([slave], [], [], 0)[0]:
                    break
        finally:
            os.close(access)
            os.close(master)
        self.hangup()
        self.logged("rfcomm_down held_link_ms=")
        row = next(r for r in self.log().splitlines() if "rfcomm_down" in r)
        self.assertIn("pre_offer_bytes=0 pre_offer_frames=2:1,7:1", row)
        # Pre-admission lapses coalesce; no dial takes a live snapshot.
        self.assertFalse(snap.exists())
        for _ in range(5):
            master, link = self.connect()
            self.expect_hold(link)
            os.close(master)
            self.hangup()
            wait_for(lambda: self.log().count("rfcomm_down") > _ + 1)
        self.assertFalse(snap.exists(), "a pre-admission lapse wrote the snapshot at once")
        log = self.log()
        self.assertEqual(log.count("bca service=1 status=3 device=7 result=100 source="), 1)
        self.assertIn("bca service=16 status=6 device=7", log)
        self.stop_daemon()
        text = snap.read_text()
        self.assertIn("event=exit", text)
        self.assertIn("lapse reason=", text)

    def test_credential_rows_follow_the_pty(self):
        # codex-a #5: "requested" and "fully written" are separate, timed facts.
        self.start()
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        self.bca_cmd(f"signal 16 3 7 100 {os.ttyname(slave)}")
        link = phone.Link(master)
        first = link.recv(6, "first frame")
        if first == (9, b""):
            first = link.recv(6, "offer")
        self.assertEqual(first[0], 1)
        termios.tcflow(slave, termios.TCOOFF)
        try:
            link.send(phone.frame(2))
            self.logged("credential_request n=1 since_offer_ms=")
            link.quiet(1.0)
            self.assertNotIn("credential_written", self.log())
        finally:
            termios.tcflow(slave, termios.TCOON)
        link.expect(3, 3)
        self.logged("credential_written n=1 since_offer_ms=")

    def test_refused_probe_and_drop(self):
        self.start()
        self.shim.refuse = "wired-session"
        master, link = self.connect()
        self.logged("arm-refused:wired-session")
        self.expect_hold(link)
        link.quiet(0.1)
        os.close(master)
        self.hangup()
        self.shim.refuse = False
        self.shim.wired_status(0)
        self.logged("transport=wired sample=end")
        master, link = self.connect()
        link.expect(1, 4)
        os.close(master)
        self.logged("probe")
        wait_for(lambda: self.shim.state == "idle")
        self.hangup()
        master, link = self.connect()
        link.expect(1, 4)
        link.send(phone.frame(8))
        link.expect(9, 2)
        os.close(master)
        self.logged("finish reason=pty-drop failures=1")

    def test_lost_arm_keeps_previous_result_and_listener_private(self):
        self.start()
        for reason in ("usb-attach", "wired-session"):
            with self.subTest(reason=reason):
                self.shim.serial, self.shim.reason, self.shim.detail = "WAA-BCA8", "disconnected", 0x118
                self.shim.refuse = reason
                master, link = self.connect()
                self.addCleanup(os.close, master)
                self.expect_hold(link)
                wait_for(lambda: self.shim.reply == "arm-refused:" + reason)
                link.quiet(0.2)
                self.assertIsNotNone(self.shim.listener)
                self.assertEqual((self.shim.serial, self.shim.reason, self.shim.detail),
                                 ("WAA-BCA8", "disconnected", 0x118))
                self.hangup()
                self.logged("rfcomm_down")
        self.assertNotIn("pty_write_ms=", self.log())
        self.assertNotIn("end", self.shim.lines)

    def test_abandoned_busy_refusal_does_not_end_previous_serial(self):
        self.shim.hold = True
        self.start()
        master, _ = self.connect()
        wait_for(lambda: self.shim.lines)
        os.close(master)
        self.logged("lapse reason=link-closed")
        # A refusal can report the same last successful serial as the
        # abandoned command. That identity gives no ownership of the attempt.
        self.shim.serial = "WAA-BCA7"
        self.shim.save("armed")
        self.shim.hold = False
        wait_for(lambda: self.shim.cmd > 0)
        self.stop_daemon()
        self.assertEqual(self.shim.lines, ["arm bca:7 192.168.53.1 5288"])

    def test_pending_pin_refusal_can_retry(self):
        self.shim.hold = True
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        wait_for(lambda: self.shim.lines)
        self.shim.pin = "pending"
        self.shim.hold = False
        self.expect_hold(link)
        self.assertEqual(self.shim.reply, "arm-refused:pin")
        self.assertNotIn("offers_stopped", self.log())
        self.shim.pin = "ok"
        self.shim.save()
        link.expect(1, 7)

    def test_overflow_after_offer_preserves_breaker_and_holds_next_dial(self):
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        link.expect(1, 4)
        # The TCP accept can precede the daemon's next shim snapshot.
        self.shim.save("starting")
        self.shim.overflow = 1
        self.shim.save("idle", "hold-overflow", 4)
        self.logged("finish reason=hold-overflow failures=0 stopped=0")
        wait_for(lambda: "overflow=1" in (self.state / "volatile.snap").read_text())
        self.assertFalse((self.state / "disable-next-start").exists())
        self.assertFalse((self.ap / "session").exists())
        self.hangup()
        another, next_link = self.connect()
        self.addCleanup(os.close, another)
        self.expect_hold(next_link)
        next_link.quiet(0.2)
        self.assertEqual(len(self.shim.lines), 1)

    def test_retired_armed_with_live_fifo(self):
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        link.expect(1, 4)
        self.shim.retired = 1
        self.shim.save("idle", "service-stop", 0)
        self.assertEqual(self.daemon.wait(7), 0)
        self.logged("reason=service-stop")
        self.assertFalse((self.state / "disable-next-start").exists())
        self.assertFalse((self.ap / "worker").exists())
        self.assertFalse((self.ap / "session").exists())
        self.assertNotIn("end", self.shim.lines)
        self.assertIn(" 0 0 ", (self.state / "state").read_text())

    def test_already_retired_has_no_admission(self):
        self.shim.retired = 1
        self.shim.save()
        self.start(bus=False, ready=False)
        self.assertEqual(self.daemon.wait(7), 0)
        self.assertNotIn("up", (self.ap / "calls").read_text().splitlines())
        self.assertFalse(self.shim.listens)
        self.assertFalse(self.shim.lines)

    def test_v3_readiness_reasons(self):
        self.shim.cdrp = False
        self.shim.save()
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        self.logged("admission_wait reason=no-cdrp-registration")
        self.shim.cdrp = True
        self.shim.held_events = 1
        self.shim.save()
        self.logged("admission_wait reason=held-events")
        self.shim.held_events = 0
        self.shim.overflow = 1
        self.shim.save()
        self.logged("admission_wait reason=hold-overflow")
        link.quiet(0.4)
        self.assertFalse(self.shim.lines)
        self.assertIn(" 0 0 ", (self.state / "state").read_text())
        self.shim.restart("fixture-2")
        link.expect(1, 4)

    def test_failed_sessions_never_stop_offers(self):
        """Owner 2026-12-05 ("'항상' 무선"): three or more failed sessions in
        one boot (here pty-drop; ap-lost, phone-silent and first-frame-timeout
        are charged the same way) no longer stop wireless for the rest of the
        boot. The next dial is offered, also after a daemon restart."""
        self.start()
        for n in range(1, 5):
            master, link = self.connect()
            link.expect(1, 4)
            link.send(phone.frame(8))
            link.expect(9, 2)
            os.close(master)
            wait_for(lambda: self.log().count("finish reason=pty-drop") >= n)
            self.hangup()
        self.assertIn("failures=3 stopped=0", self.log())
        self.assertNotIn("offers_stopped", self.log())
        m, link = self.connect()
        link.expect(1, 4)                                   # offered, not held
        os.close(m)
        self.hangup()
        self.stop_daemon()
        previous = self.log().count("bca_ready")
        self.start(bus=False)
        wait_for(lambda: self.log().count("bca_ready") > previous)
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_start(link, 6)                          # the AP may still be coming up: one hold, then the offer
        self.assertNotIn("offers_stopped", self.log())

    def reap_fixture_processes(self, wait=20):
        deadline = time.monotonic() + wait
        while fixture_processes(self.root) and time.monotonic() < deadline:
            time.sleep(0.1)
        left = fixture_processes(self.root)
        for pid in left:
            with contextlib.suppress(ProcessLookupError):
                os.kill(pid, signal.SIGKILL)
        if left:
            print(f"fixture processes killed after {wait} s: {len(left)}", file=sys.stderr)

    def prepare_guard(self):
        # Keep stock commands and kernel interfaces inside the existing fixtures.
        # The AP and daemon share the real worker, live status output and journal.
        self.env.update(radio_fixture(self.root))
        (self.root / "bssid").write_text("02:10:20:30:40:50\n")
        self.state.mkdir(mode=0o700)
        (self.state / "udp").symlink_to(self.root / "net/udp")
        self.bus()
        nms = self.launch(
            ["/usr/bin/python3", str(HERE / "nms.py"), self.addr, str(self.root)],
            stdout=subprocess.PIPE,
            text=True,
        )
        owner = nms.stdout.readline().strip()
        self.assertTrue(owner.startswith(":"))
        (self.root / "owner").write_text(owner[1:])
        (self.root / "guard-mode").write_text("0")
        (self.root / "guard-error").touch()
        self.env["WAA_SERVICE_BUS"] = self.addr
        # Leave WAA_GUARD entirely to /proc/self/exe in the product launcher.
        # Only prefix that shell invocation with the kernel fixture loader and,
        # on ARM hosts without binfmt registration, the explicit qemu interpreter.
        product = Path(DAEMON[-1]).resolve()
        preload = "LD_PRELOAD=" + str(product.with_name("radio-fixture.so"))
        prefix = [*DAEMON[:-1], "-E", preload] if len(DAEMON) > 1 else ["env", preload]
        script = HERE.parents[1] / "ap/ap.sh"
        launch = '"$WAA_GUARD" --ap-guard'
        source = script.read_text()
        self.assertEqual(source.count(launch), 1)
        wrapper = self.root / "ap.sh"
        wrapper.write_text(source.replace(launch, shlex.join(prefix) + " " + launch))
        wrapper.chmod(0o700)
        (self.root / "lib.sh").symlink_to(script.with_name("lib.sh"))
        self.env["WAA_AP"] = str(wrapper)

    def adopt_daemon_children(self):
        libc = ctypes.CDLL(None, use_errno=True)
        prior = ctypes.c_int()
        self.assertEqual(libc.prctl(37, ctypes.byref(prior), 0, 0, 0), 0)
        self.assertEqual(libc.prctl(36, 1, 0, 0, 0), 0)
        self.addCleanup(libc.prctl, 36, prior.value, 0, 0, 0)

    def test_daemon_loss_releases_real_ap(self):
        self.adopt_daemon_children()
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.start(bus=False, ready=False)
        wait_for(lambda: (self.root / "guard-samples").exists(), 16)
        supervisor = int((self.ap / "ready").read_text().split()[1])
        self.daemon.kill()
        self.daemon.wait(3)
        try:
            wait_for(lambda: not (self.ap / "request").exists(), 20)
            self.assertFalse((self.root / "address").exists())
            self.assertFalse((self.root / "rules").read_text().strip())
            self.assertFalse((self.ap / "ready").exists())
        finally:
            subprocess.run([self.env["WAA_AP"], "down"], env=self.env,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=30, check=True)
            wait_for(lambda: os.waitpid(supervisor, os.WNOHANG)[0] == supervisor, 5)

    def check_guard_during_ap_stop(self, trigger, kill=False):
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        archive = self.root / "log_0001.tar.gz"
        archive.write_bytes(b"before shutdown")
        # a finished segment as the stock log daemon leaves it: last written
        # a while ago and committed in count.bin (test_storage.py finished())
        old = time.time() - 10
        os.utime(archive, (old, old))
        (self.root / "count.bin").write_bytes((2).to_bytes(4, "little"))
        keep = self.root / "incident"
        keep.mkdir(mode=0o700)
        self.env.update(WAA_OEM_LOG=str(self.root / "log"), WAA_OEM_KEEP=str(keep))
        if kill:
            self.adopt_daemon_children()
            # Inject the death inside the real down command after it found the
            # occupied session lock. No race against the guard's 300 ms wait.
            script = Path(self.env["WAA_AP"])
            stop = r'''printf '%s\n' "$stop_at" > "$s/stop" || die'''
            source = script.read_text()
            self.assertEqual(source.count(stop), 1)
            inject = ('echo "$PPID" > "$s/cleanup.pid"\n'
                      '        kill -KILL "$(cat "$s/victim.pid")"\n        ')
            script.write_text(source.replace(stop, inject + stop))
        self.start(bus=False, ready=False)
        self.logged("stations=0 change=baseline", 25)
        self.logged("sample=ap-ready", 10)
        supervisor = int((self.ap / "ready").read_text().split()[1])
        # The start's own look keeps the segment that was already there.
        self.logged(f"oem_keep why=tick kept={archive.name}:")
        copy, = keep.iterdir()
        self.assertEqual(copy.read_bytes(), archive.read_bytes())
        if kill:
            (self.ap / "victim.pid").write_text(str(self.daemon.pid))
        if trigger == "ready-loss":
            (self.ap / "ready").unlink()
            self.shim.save()
        elif trigger == "pin-failed":
            self.shim.pin = "failed"
            self.shim.save()
        else:
            (self.state / "daemon.stop").touch()

        if kill:
            self.assertEqual(self.daemon.wait(20), -signal.SIGKILL)
            cleanup = int((self.ap / "cleanup.pid").read_text())
            for child in (supervisor, cleanup):
                wait_for(lambda: os.waitpid(child, os.WNOHANG)[0] == child, 30)
        elif trigger == "save":
            self.assertEqual(self.daemon.wait(30), 0)
            self.logged("exit reason=stop-marker")
        else:
            self.logged("ap-unavailable offers=suspended")
            wait_for(lambda: not (self.ap / "request").exists(), 30)
            self.assertIsNone(self.daemon.poll())
            self.stop_daemon()

        self.assertFalse((self.ap / "request").exists())
        self.assertFalse((self.root / "address").exists())
        self.assertFalse((self.root / "rules").read_text().strip())
        # A trigger's look runs at the coordinator's next pass; a death right
        # after it can take that look with it (the guard's look follows).
        first = self.log().count("oem_keep why=first-failure ")
        self.assertIn(first, (0, 1) if kill else (int(trigger == "pin-failed"),))
        self.assertEqual((self.state / "daemon.died").exists(), kill)
        self.assertEqual(self.log().count("oem_keep why=daemon-gone "), int(kill))
        self.assertEqual(self.log().count("oem_keep why=stop "), int(not kill))
        if trigger == "pin-failed" and not kill:
            self.assertIn("oem_keep why=first-failure kept=none skipped=none", self.log())
        if kill:
            self.assertIn("oem_keep why=daemon-gone kept=none skipped=none", self.log())
        self.assertEqual([p.read_bytes() for p in keep.iterdir()], [archive.read_bytes()])

    def test_death_during_ap_stop_empty_incident(self):
        self.check_guard_during_ap_stop("ready-loss", kill=True)

    def test_death_during_ap_stop_after_first_failure(self):
        self.check_guard_during_ap_stop("pin-failed", kill=True)

    def test_guard_orderly_ap_stop(self):
        self.check_guard_during_ap_stop("pin-failed")

    def test_guard_save_logs_stop(self):
        self.check_guard_during_ap_stop("save")

    def test_stock_radio_owner_releases_held_dial(self):
        self.use_clock()
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        for mode in ("mode", "guard-mode"):
            (self.root / mode).write_text("1")
        self.start(bus=False, ready=False)
        self.logged("bca_ready")
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.expect_hold(link)
        self.logged("ap NMS is using wlan0")
        self.logged("ap_retry requires=eligible-dial")
        self.logged("ap_retry waiting=stock-owner")
        self.assertFalse((self.state / "radio-arm").exists())
        self.advance(15)
        self.assertEqual(self.log().count("ap_start bds="), 1)
        self.assertEqual((self.root / "rules").read_text(), "")
        self.assertFalse((self.root / "address").exists())
        self.assertNotIn("ap_retry remaining=0", self.log())
        self.memory(150 * 1024 - 1)
        for mode in ("mode", "guard-mode"):
            (self.root / mode).write_text("0")
        self.advance(15)
        self.assertEqual(self.log().count("ap_start bds="), 1)
        self.advance(65)  # owner already idle; the memory wait may outlast its window
        self.memory(150 * 1024)
        self.advance(15)
        link.expect(1, 12)
        self.assertEqual(self.log().count("ap_retry remaining=0"), 1)
        self.assertEqual(self.log().count("ap_start bds="), 2)

    def test_stock_radio_observation_window(self):
        self.check_stock_owner_release(late=False)

    def test_stock_radio_long_hold(self):
        self.check_stock_owner_release(late=True)

    def check_stock_owner_release(self, late):
        self.use_clock(stepped=True)
        self.prepare_guard()
        (self.root / "mode").write_text("2")
        (self.root / "guard-mode").write_text("2")
        (self.root / "guard-error").unlink()
        self.start(bus=False, ready=False)
        self.logged("ap_retry requires=eligible-dial")
        samples = self.root / "guard-samples"
        self.advance(60)
        self.assertFalse(samples.exists(), "ownership probe without a dial")
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        # Cleanup can still be finishing. Anchor the window to the first probe.
        for _ in range(12):
            self.advance(5)
            if samples.exists():
                break
        self.assertTrue(samples.exists())
        for count in range(2, 13):  # +5 through +55 inclusive
            self.advance(5)
            self.assertEqual(len(samples.read_text().splitlines()), count,
                             "missing fast stock-owner probe")
        self.assertNotIn("ap_retry window_expired", self.log())
        self.advance(5)  # +60, still busy at the first slow probe
        if late:
            self.assertEqual(len(samples.read_text().splitlines()), 13)
            for _ in range(5):
                self.advance(5)
            self.assertEqual(len(samples.read_text().splitlines()), 13)
            self.advance(5)  # +90, still busy at the next slow probe
            self.assertEqual(len(samples.read_text().splitlines()), 14)
        # Release just after the +60 or +90 probe, with logical time frozen.
        for mode in ("mode", "guard-mode"):
            (self.root / mode).write_text("0")
        self.advance(25)
        self.assertNotIn("ap_retry remaining=0", self.log())
        self.advance(5)  # +90 or +120, no new RFCOMM signal
        link.expect(1, 12)
        self.assertEqual(self.log().count("ap_retry window_expired"), 1)
        self.assertEqual(self.log().count("ap_retry remaining=0"), 1)
        self.assertEqual(self.log().count("ap_start bds="), 2)

    def test_retired_helper_reaped_on_health_tick(self):
        self.use_clock()
        delayed = self.ap / "delay-waitpid"
        self.env["WAA_TEST_DELAY_WAITPID"] = str(delayed)
        self.start()
        (self.ap / "block-status").touch()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        # The note is the product's own chain: the dial-time status timeout
        # (AP_STATUS_DIAL_MS 5000) plus retire's 500 ms WNOHANG loop, so ~5.5 s
        # of daemon wall time from the dial. The 6 s liveness default left
        # ~0.5 s of scheduling headroom and the 4-lane gate ate it
        # (waa_make_s4 red "missing ap_child_reap_pending" beside a green run
        # of the same sha, k-s124m-gate2-e898acfa vs k-s124m-gate-e898acfa);
        # 12 s keeps the watchdog a liveness guard, not a measured verdict.
        self.logged("ap_child_reap_pending", timeout=12)
        pid = int(delayed.read_text())
        stat = Path(f"/proc/{pid}/stat")
        self.assertEqual(stat.read_text().split(") ")[1][0], "Z")
        self.hangup()  # No subsequent status invocation can reap the child for the tick.
        self.logged("bca service=16 status=6 device=7 result=104")
        (self.ap / "block-status").unlink()
        delayed.unlink()
        self.advance(6)
        self.assertFalse(stat.exists(), f"helper {pid} still has a process entry")

    def test_real_ap_script_and_native_guard(self):
        self.prepare_guard()
        # The stock hostapd reports stations only to an ATTACHed monitor.
        (self.root / "sta-event").write_text("AP-STA-CONNECTED 6a:11:22:33:44:55")
        self.start(bus=False, ready=False)
        self.logged("bca_ready")
        wait_for(lambda: (self.root / "guard-samples").exists(), 12)
        self.logged("NMS sample unknown")
        (self.root / "guard-error").unlink()
        samples = self.root / "guard-samples"
        wait_for(lambda: len(samples.read_text().splitlines()) >= 2, 35)
        first, second = map(float, samples.read_text().splitlines()[:2])
        self.assertGreaterEqual(second - first, 15)
        (self.root / "stations").write_text("1")
        master, link = self.connect()
        try:
            phone.check_start_request(self.expect_start(link, 6), dict(ip="192.168.53.1", port=5288))
            self.logged("first_frame_ms=")
            print(
                "parked fixture",
                next(
                    row for row in self.log().splitlines() if "first_frame_ms=" in row
                ),
            )
            self.logged("ap_ready ip=192.168.53.1 bssid=02:10:20:30:40:50")
            # The AP's config row reaches the daemon log (the AP reads WAA_STATE for its record).
            self.logged("ap hostapd_config profile=tuned reason=first-choice")
            self.assertFalse((self.state / "ap-tuned-refused").exists())
            self.logged("stations=1")
            tcp = socket.create_connection(self.shim.tcp, timeout=2)
            self.addCleanup(tcp.close)
            tcp.sendall(b"A")
            self.logged("shim=active")
            (self.root / "guard-mode").write_text("1")
            self.logged("guard releasing AP: NMS owner or mode")
            self.logged("ap sta event=connected sta=1 suppressed=0")
            self.logged("ap receiver_rule packets=0 at=release")
            self.logged("ap sta_summary connected=1 ")
            self.assertNotIn("6a:11:22", self.log())
            self.logged("offers=suspended")
            self.assertIsNone(self.daemon.poll())
            link.quiet(0.2)
            self.stop_daemon()
            self.assertEqual(self.daemon.returncode, 0)
            self.assertEqual((self.root / "rules").read_text(), "")
            self.assertFalse((self.root / "address").exists())
            self.assertFalse((self.ap / "request").exists())
            self.assertEqual(self.shim.state, "idle")
        finally:
            os.close(master)

    def test_running_dhcp_fallback_with_real_guard_and_worker(self):
        """The running-phase DHCP fallback with the real worker, guard and daemon
        together (v134f 5: each existing test mocks one of the three). The DHCP
        child alone is stood in: this fixture's unprivileged pod has no wlan0 to
        bind (SIOCGIFINDEX, SO_BINDTODEVICE, AF_PACKET and bind to UDP 67 all
        fail there), so the smallest stand-in the kernel fixture allows keeps
        the real child's outward contract: the real start_child journaling, the
        lifetime FIFO held open, and one real UDP socket named in the fixture's
        /proc/net/udp. Everything else — ap.sh's fallback and ready journal, the
        native guard's FIFO wake, replacement adoption and ready, and the
        daemon's proof and live admission checks — is real."""
        self.prepare_guard()
        fast = self.root / "bin/fast-dhcp"
        fast.write_text("""#!/bin/sh
[ "$#" = 3 ] && [ "$1" = --ap-dhcp ] && [ "$2" = "$WAA_AP_RUN/dhcp.conf" ] &&
[ "$3" = 192.168.53.1 ] || exit 64
exec 7<>"$WAA_AP_RUN/dhcp.life"
exec "$FIXTURE/bin/udhcpd" -f "$2"
""")
        fast.chmod(0o700)
        script = Path(self.env["WAA_AP"])
        source = script.read_text()
        launch = 'start_child dhcp "$WAA_DHCP" --ap-dhcp'
        self.assertEqual(source.count(launch), 1)
        script.write_text(source.replace(launch, f'start_child dhcp "{fast}" --ap-dhcp'))
        self.start(bus=False, ready=False)
        self.logged("stations=0 change=baseline", 25)
        self.logged("dhcp=native", 25)  # the ready row names the serving child

        def proof_fields():
            text = (self.ap / "ready").read_text().splitlines()
            return text[0], text[1].split()

        before = proof_fields()
        native_id = int(before[1][8])
        self.assertGreater(native_id, 1)
        os.kill(native_id, signal.SIGKILL)
        # The word crosses the real pair: the guard's FIFO hang-up request and
        # the worker's parse are pinned together here (v134f 3: each side was
        # only pinned to the literal separately, and a format change degraded
        # the row to why=unknown without either suite noticing).
        self.logged("dhcp_fallback phase=running why=hup", 15)
        self.logged("dhcp exited status=137", 15)
        self.assertEqual(self.log().count("dhcp_fallback "), 1)
        wait_for(lambda: proof_fields()[1][8] != str(native_id), 15)
        after = proof_fields()
        self.assertEqual(after[0], before[0])  # the AP generation kept its supervisor
        self.assertEqual(after[1][6:8], before[1][6:8])  # hostapd was not restarted
        self.assertNotEqual(after[1][8], str(native_id))
        self.assertTrue(Path(f"/proc/{after[1][8]}").exists(), "the stock replacement is not live")
        self.assertEqual(self.log().count("ready at uptime"), 1)
        self.assertNotIn("guard releasing AP", self.log())

        master, link = self.connect()
        try:
            phone.check_start_request(self.expect_start(link, 6), dict(ip="192.168.53.1", port=5288))
            # The proof's timestamp is the original ready, so admission takes the
            # live status path: the worker's dhcp_live on the replacement child.
            self.logged("ap_ready ip=192.168.53.1 bssid=02:10:20:30:40:50 frequency=2437 dhcp=up source=status")
            self.assertNotIn("ap-unavailable", self.log())
            link.quiet(0.2)
        finally:
            os.close(master)
        self.stop_daemon()
        self.assertEqual(self.daemon.returncode, 0)
        self.assertFalse((self.ap / "request").exists())
        self.assertEqual(self.shim.state, "idle")

    def test_ap_disappears_during_arm(self):
        self.start()
        self.shim.hold = True
        master, link = self.connect()
        try:
            wait_for(lambda: self.shim.lines)
            (self.ap / "ready").unlink()
            self.shim.hold = False
            wait_for(lambda: self.shim.state == "idle" and "end" in self.shim.lines)
            self.expect_hold(link)
            link.quiet(0.15)
        finally:
            os.close(master)
            self.shim.hold = False

    def test_wired_busy_no_arm_and_log_rotation(self):
        self.use_clock()
        self.shim.busy = 1
        self.shim.save()
        self.state.mkdir(mode=0o700)
        storage = (Path(__file__).resolve().parents[2] / "daemon/storage.c").read_text()
        size = re.search(r"LOG_SEGMENT = (\d+) \* (\d+)", storage)
        segment = int(size[1]) * int(size[2])
        (self.state / "daemon.log").write_bytes(b"x" * (segment - 8))
        self.start()
        master, link = self.connect()
        try:
            self.logged("wired-session")
            self.expect_hold(link)
            self.advance(60)
            self.advance(60)
            link.quiet(.2)
            self.shim.wired_status(0x300)
            self.assertEqual(self.shim.why(), "wired-session")
            self.assertNotIn("transport=wired sample=end", self.log())
            self.shim.wired_status(0)
            self.logged("transport=wired sample=end")
            link.quiet(0.5)
            self.assertFalse(self.shim.lines)
            self.assertTrue((self.state / "daemon.log.1").exists())
            self.assertLess((self.state / "daemon.log").stat().st_size, segment)
        finally:
            os.close(master)

    def test_shim_process_changed(self):
        self.shim.generation = "test-boot-1"
        self.shim.save()
        self.start()
        master, link = self.connect()
        try:
            link.expect(1, 4)
            self.shim.restart("test-boot-2")
            self.logged("shim-restarted")
            self.assertNotIn("end", self.shim.lines)
        finally:
            os.close(master)

    def test_teardown_redial_waits_without_offering(self):
        self.shim.teardown = 1
        self.shim.save()
        self.start()
        master, link = self.connect()
        try:
            self.logged("admission_wait reason=teardown")
            self.expect_hold(link)
            link.quiet(0.2)
            self.assertFalse(self.shim.lines)
            self.shim.teardown = 0
            self.shim.save()
            link.expect(1, 4)
        finally:
            os.close(master)

    def test_ap_deadline_and_quiet_idle(self):
        self.start(ready=False)
        wait_for(lambda: (self.ap / "worker").exists())
        calls = (self.ap / "calls").read_text()
        master, link = self.connect()
        try:
            self.logged("rfcomm")
            self.expect_hold(link)
            link.quiet(0.1)
            self.hangup()
            self.logged("held_link_ms=")
            self.assertEqual((self.ap / "calls").read_text(), calls)
            self.assertFalse(self.shim.lines)
        finally:
            os.close(master)

    def test_bus_late_initial_query_bds_restart(self):
        self.use_clock()
        self.start(bus=False)
        self.logged("hmi_unavailable")
        self.bus()
        self.logged("reply=listen-ok")
        master, link = self.connect(query=True)
        try:
            self.bca_barrier()
            self.advance(5)
            link.expect(1, 6)
            self.identity(101)
            self.advance(5)
            self.logged("bds_restarted scope=this_boot")
        finally:
            os.close(master)
        self.stop_daemon()
        self.logged("offers_stopped reason=bds-restarted")
        # Owner 2026-12-05: the stop is for this boot only; the next boot offers.
        self.assertFalse(os.path.lexists(self.state / "bt-fail"))
        self.assertFalse(os.path.lexists(self.state / "disable-next-start"))
        boot = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
        record = self.state / "state"
        record.write_text(
            record.read_text().replace(boot, "00000000-0000-0000-0000-000000000000")
        )
        before = self.log().count("ap_start bds=")
        self.start(bus=False)
        wait_for(lambda: self.log().count("ap_start bds=") > before)   # the next boot offers again
        self.assertEqual(self.log().count("offers_stopped"), 1)
        self.assertNotIn("offers_suspended", self.log())

    @physical_case
    def test_cold_boot(self):
        self.use_clock()
        self.shim.pin = "pending"
        self.shim.save()
        self.start(ready=False)
        link = self.measure_hold(self.connect, label="cold hold seconds", limit=7)
        self.advance(13)
        link.quiet(.2)
        self.shim.pin = "ok"
        self.shim.save()
        self.logged("ap_start bds=")
        (self.ap / "ready").touch()
        self.happy(link)
        self.assertEqual(self.log().count("hold_write_ms="), 1)
        self.assertEqual(self.log().count("offer_after_hold_ms="), 1)
        self.assertIn(" 0 0 ", (self.state / "state").read_text())

    def test_readiness_and_slow_arm(self):
        self.shim.registered = False
        self.shim.cleanup = "unconfirmed"
        self.shim.save()
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        link.quiet(0.5)
        self.assertEqual(self.shim.lines, [])
        self.shim.cleanup = "confirmed"
        self.shim.save()
        link.quiet(0.5)
        self.assertEqual(self.shim.lines, [])
        # Delay at receipt of the FIFO command. The daemon allows eight
        # seconds for the reply, then independently rechecks live AP facts.
        self.shim.arm_delay = 6
        self.shim.registered = True
        self.shim.save()
        wait_for(lambda: self.shim.lines)
        try:
            link.expect(1, 15)
        except phone.Fail as error:
            self.fail(f"{error}\n{self.log()}")
        self.assertIsNotNone(self.shim.arm_release_ms)
        self.logged("pty_write_ms=")
        row = next(row for row in self.log().splitlines() if "pty_write_ms=" in row)
        written = int(dict(field.split("=", 1) for field in row.split()[1:])["pty_write_ms"])
        self.assertGreaterEqual(written, self.shim.arm_release_ms)

    def test_fast_local_arm_checks_the_ap_once(self):
        """A redial: the boot listen made the listener, so the shim answers the arm locally within milliseconds.
        The AP facts the arm's own status read are then younger than a second status call would take (969 ms on
        the first drive), which re-read them about 1 s later only to cost every start that second: one status
        call per dial, the StartRequest right after the arm-ok."""
        self.use_clock(stepped=True)
        self.start()
        link = self.dial_link()
        phone.check_start_request(link.expect(1, 4), dict(
            ssid=(self.state / "credentials").read_text().splitlines()[0],
            key=(self.state / "credentials").read_text().splitlines()[1],
            ip="192.168.53.1", port=5288, bssid="02:11:22:33:44:55"))
        calls = (self.ap / "calls").read_text().split()
        self.assertEqual(calls[calls.index("up") + 1:].count("status"), 1, calls)

    def response_clock(self):
        self.responses = self.root / "response-times"
        self.env["WAA_TEST_RESPONSE_CLOCK"] = str(self.responses)

    def coordinator_now(self):
        # Published uptime in milliseconds at the acknowledged poll and
        # after each completed wait. One aligned word on stock ARM.
        return struct.unpack_from("=I", self.clock.read_bytes(), 12)[0]

    def response_start(self, logical=None, stamp=None):
        window = contextlib.ExitStack()
        self.addCleanup(window.close)
        watch = window.enter_context(self.timing.watch())
        return (self.coordinator_now() if logical is None else logical,
                time.monotonic_ns() if stamp is None else stamp, watch, window)

    def response_time(self, kind, offset=0):
        def observed():
            if self.responses.exists():
                with self.responses.open() as rows:
                    rows.seek(offset)
                    for line in rows:
                        if not line.endswith("\n"):
                            break
                        k, *stamp = map(int, line.split())
                        if k == kind:
                            return stamp
            return None
        wait_for(observed)
        return observed()

    def response_budget(self, label, start, kind, offset=0):
        logical, wall = self.response_time(kind, offset)
        start_logical, start_wall, watch, window = start
        window.close()
        waits_ms = (logical - start_logical) & 0xffffffff
        wall_s = (wall - start_wall) / 1e9
        self.assertGreaterEqual(wall_s, 0, label)
        self.assertLess(waits_ms, 1000, f"{label} driven coordinator time (limit 1000 ms)")
        self.timing.score(label + " seconds", wall_s, 1, operator.lt, watch=watch)

        return logical

    def trace_snapshots(self, delay_ms):
        self.sync = self.root / "snapshot-sync"
        self.env.update(WAA_TEST_SNAPSHOT_SYNC=str(self.sync), WAA_TEST_SNAPSHOT_MS=str(delay_ms))

    def snapshot_syncs(self):
        return self.sync.read_text().splitlines() if self.sync.exists() else []

    def dial_link(self):
        master, link = self.connect()
        self.addCleanup(os.close, master)
        return link

    def boot_listener_before_ready(self):
        # On boots 80/81/85/87, the stock listener and the first dial preceded readiness.
        self.start(ready=False)
        self.logged("ap_start bds=")
        (self.ap / "assigned").touch()
        self.shim.save()
        self.logged("reply=listen-ok", 12)

    @physical_case
    def test_first_hold_precedes_slow_snapshot(self):
        self.response_clock()
        self.trace_snapshots(1500)
        self.use_clock(stepped=True)
        self.boot_listener_before_ready()
        dial = self.response_start()
        link = self.dial_link()
        self.expect_hold(link)
        # The product's own row: dial seen to hold written on its clock
        # (master 26268c50 asserted this unconditionally; restore it in both
        # modes beside the driven-clock budget below).
        first_hold_seen = int(re.search(r"hold_write_ms=\d+ since_seen_ms=(\d+)", self.log())[1])
        self.assertLess(first_hold_seen, 1000, "first hold product since_seen_ms (limit 1000 ms)")
        self.assertEqual(self.snapshot_syncs(), [])
        self.response_budget("first hold", dial, 9)
        self.advance(0.001)
        ready = self.response_start()
        (self.ap / "ready").touch()
        self.shim.save()
        self.expect_start(link, 6)
        self.logged("pty_write_ms=")
        self.response_budget("ready to offer", ready, 1)
        self.assertEqual(self.snapshot_syncs(), [])
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)
        self.logged("sample=ap-ready")
        self.assertLess(self.log().index("pty_write_ms="), self.log().index("sample=ap-ready"))

    @physical_case
    def test_first_live_snapshot_waits_a_minute_after_activation(self):
        self.response_clock()
        self.trace_snapshots(1500)
        self.use_clock(stepped=True)
        self.boot_listener_before_ready()
        link = self.dial_link()
        self.expect_hold(link)
        self.advance(0.001)  # readiness comes strictly after the dial
        (self.ap / "ready").touch()
        self.shim.save()
        self.happy(link)
        self.logged("projection_activated")
        offset = self.responses.stat().st_size
        sent = self.response_start()
        link.send(phone.frame(8, phone.pb([(1, 123)])))
        self.assertEqual(phone.one(link.expect(9, 4), 1, 0), 123)
        active = int(re.search(r"^(\d+) projection_activated ", self.log(), re.M)[1])
        pong = self.response_budget("activation ping", sent, 9, offset)
        since_active = (pong - active) & 0xffffffff
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)
        self.advance((59999 - since_active) / 1000)
        self.assertEqual(self.snapshot_syncs(), [])
        self.advance(0.001)
        self.logged("result=combined")
        ready, start, end = map(int, re.search(
            r" ap_snapshot ready_ms=(\d+) start_ms=(\d+) end_ms=(\d+) result=combined", self.log()).groups())
        ack = int(re.search(r" arm_ack_ms=(\d+)", self.log())[1])
        offer = int(re.search(r" pty_write_ms=(\d+)", self.log())[1])
        active = int(re.search(r"^(\d+) projection_activated ", self.log(), re.M)[1])
        self.assertLessEqual(ready, ack)
        self.assertLessEqual(ack, offer)
        self.assertLessEqual(offer, active)
        self.assertEqual(start - active, 60000)
        self.assertEqual(self.snapshot_syncs(), [f"live begin {start}", f"live end {end}"])
        snap = (self.state / "volatile.snap").read_text()
        self.assertIn(f"\nap_ready_ms={ready}\n", snap)
        self.assertIn("\nevent=live\n", snap)
        self.assertTrue(snap.endswith("[end]\n"))

    def test_readiness_checkpoint_survives_sigkill(self):
        # Let unrelated AP start syncs and the checkpoint share a clock tick.
        self.use_clock(stepped=True)
        synced = self.root / "log-sync-size"
        times = self.root / "log-times"
        self.env.update(WAA_TEST_LOG_SYNC=str(synced), WAA_TEST_LOG_TIMES=str(times))
        self.trace_snapshots(0)
        self.start()
        self.logged("sample=ap-ready")
        self.daemon.kill()
        self.daemon.wait(5)
        durable = (self.state / "daemon.log").read_bytes()[:int(synced.read_text()) if synced.exists() else 0]
        row = re.search(rb"^\d+ ap_checkpoint ap_ready_ms=(\d+) dial=0\n", durable, re.M)
        self.assertIsNotNone(row, "ap_ready_ms absent from the synced journal")
        ready = int(row[1])
        syncs = [r.split() for r in times.read_text().splitlines()]
        data = next((i for i, (kind, size, _) in enumerate(syncs)
                     if kind == "journal" and int(size.removeprefix("bytes=")) >= row.end()), None)
        self.assertIsNotNone(data, f"missing checkpoint journal sync: {syncs}")
        self.assertEqual([r[0] for r in syncs[data + 1:data + 2]], ["directory"], syncs)
        end = int(syncs[data + 1][2])
        print(f"readiness checkpoint={len(row[0])} bytes write+sync={end-ready} ms", flush=True)
        self.assertEqual(self.snapshot_syncs(), [])

    def pin_chain_mask(self):
        """Pin the test process so the forked chain inherits a one-CPU mask;
        the row's mask fields then have one exact value on any host."""
        cpus = os.sched_getaffinity(0)
        os.sched_setaffinity(0, {min(cpus)})
        self.addCleanup(os.sched_setaffinity, 0, cpus)
        return f"{1 << min(cpus):x}"

    def test_ap_ready_row_reports_the_chain_cpu_and_waits(self):
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        # Every GET answers base + add * (GETs so far of that pid): the
        # coordinator reads itself at begin and end (wait exactly add), the
        # members are read once at the row (their whole life, born in the
        # window). Numeric keys pin the pids the test can name before the row;
        # the guard's race keeps the comm-keyed fallbacks (under qemu the
        # interpreter's name covers the ARM shard).
        authors = self.root / "taskstats-authors"
        self.env["WAA_TEST_TASKSTATS"] = str(authors)
        mask = self.pin_chain_mask()
        self.use_clock()
        self.start(bus=False, ready=False)
        authors.write_text(f"{self.daemon.pid} 1000000 5000000\n")
        # The worker is a shebang script: its comm is ap.sh, its cmdline is
        # "/bin/sh\0<the wrapper>\0up\0...". Match the wrapper's argv pair.
        ap = str(self.env["WAA_AP"]).encode() + b"\0up\0"

        def worker_pid():
            for entry in Path("/proc").iterdir():
                if not entry.name.isdigit():
                    continue
                try:
                    cmdline = (entry / "cmdline").read_bytes()
                except OSError:
                    continue
                if cmdline.endswith(b"\0") and ap in cmdline:
                    return int(entry.name)
            return 0

        wait_for(worker_pid, AP_STALL_WATCHDOG)  # the daemon forked the worker
        worker = worker_pid()
        wait_for(lambda: (self.ap / "hostapd.child").exists() and (self.ap / "dhcp.child").exists(), AP_STALL_WATCHDOG)
        hostapd = int((self.ap / "hostapd.child").read_text().split()[0])
        dhcp = int((self.ap / "dhcp.child").read_text().split()[0])
        # prepare_guard launches the same binary with the same interpreter.
        guard_comm = Path(f"/proc/{self.daemon.pid}/comm").read_text().strip()
        authors.write_text(f"{self.daemon.pid} 1000000 5000000\n"   # d: begin 1 ms, end 6 ms
                           f"{worker} 40000000 0\n"                 # w: 40 ms
                           f"{hostapd} 2000000 0\n"                # h: 2 ms
                           f"{dhcp} 0 0\n"                         # c: 0 ms
                           f"{guard_comm} 1000000 0\n")            # g: 1 ms when it won the race
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        self.logged(" ap_cpu ", AP_STALL_WATCHDOG)  # published after the resource sample
        row = re.search(rf"^(\d+) ap_cpu win_ms=(\d+) d={mask}/(\d+)/5 w={mask}/(\d+)/40 "
                        rf"h={mask}/(\d+)/2 c={mask}/(\d+)/0 (?:g={mask}/(\d+)/1|g=late) "
                        r"busy0=(\d+) busy1=(\d+)$", self.log(), re.M)
        if row is None:
            for name, pid in (("worker", worker), ("hostapd", hostapd), ("dhcp", dhcp)):
                try:
                    comm = Path(f"/proc/{pid}/comm").read_text().strip()
                except OSError:
                    comm = "gone"
                print(f"S135 comm {name} pid={pid} comm={comm}", file=sys.stderr)
            guard = self.ap / "guard.child"
            if guard.exists():
                print(f"S135 guard.child {guard.read_text().strip()}", file=sys.stderr)
        self.assertIsNotNone(row, f"no ap_cpu row:\n{self.log()}")
        start_ts = int(re.search(r"^(\d+) ap_start bds=", self.log(), re.M)[1])
        check_ts = int(re.search(r"^(\d+) ap_checkpoint ap_ready_ms=", self.log(), re.M)[1])
        self.assertGreaterEqual(int(row[2]), check_ts - start_ts - 300,
                                f"win_ms={row[2]} but the driven clock spanned "
                                f"{check_ts - start_ts} from the launch row to the checkpoint")

    def test_ap_start_failure_row_reports_what_survived(self):
        authors = self.root / "taskstats-authors"
        self.env["WAA_TEST_TASKSTATS"] = str(authors)
        mask = self.pin_chain_mask()
        self.start(bus=False, ready=False)
        authors.write_text(f"{self.daemon.pid} 3000000 4000000\n")  # d: 3 ms at begin, 7 ms at end
        # After ap_start: the startup recovery's "down" is past, so this stop
        # marker reaches the stand-in supervisor instead of being unlinked.
        self.logged("ap_start bds=", AP_STALL_WATCHDOG)
        (self.ap / "stop").touch()  # the stand-in supervisor exits without ready
        self.logged("ap_worker_exit status=0", AP_STALL_WATCHDOG)
        pattern = (rf"^(\d+) ap_cpu win_ms=(\d+) d={mask}/(\d+)/4 w={mask}/-/- "
                   r"h=late c=late g=late busy0=(\d+) busy1=(\d+)$")
        try:
            wait_for(lambda: re.search(pattern, self.log(), re.M), AP_STALL_WATCHDOG)
        except AssertionError:
            self.fail(f"no ap_cpu failure row:\n{self.log()}")
        row = re.search(pattern, self.log(), re.M)
        self.assertIsNotNone(row)

    def test_ap_row_says_unavailable_without_taskstats(self):
        self.env["WAA_TEST_TASKSTATS"] = "refuse"
        self.start(bus=False)
        self.logged("ap_cpu unavailable why=family", AP_STALL_WATCHDOG)
        self.assertNotIn("busy0=", self.log())

    def test_silent_taskstats_stalls_neither_the_chain_nor_the_row(self):
        # qemu-user's netlink proxy can leave a request unanswered; the row's
        # begin must cost one bounded poll, not the loop (the ARM shard hung
        # here before the poll). The chain still reaches ready.
        self.env["WAA_TEST_TASKSTATS"] = "silent"
        self.start(bus=False)
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        self.logged("ap_cpu unavailable why=family", AP_STALL_WATCHDOG)

    def ts_file(self, text):
        """The TASKSTATS fixture's authors file: "<key> <base> <add>" lines
        author each GET, single-word lines are directives (silent-get,
        wrong-family, slow-family <ms>, trace <path>, cpus <16>, proc ...)."""
        authors = self.root / "taskstats-authors"
        authors.write_text(text)
        self.env["WAA_TEST_TASKSTATS"] = str(authors)
        return authors

    def fail_the_start(self):
        """End the chain through the failure edge: the stand-in supervisor
        stops without a marker, the worker exits, the row is written."""
        self.logged("ap_start bds=", AP_STALL_WATCHDOG)
        (self.ap / "stop").touch()
        self.logged("ap_worker_exit status=", AP_STALL_WATCHDOG)

    def test_late_family_reply_past_the_begin_deadline_is_refused(self):
        # The begin edge has ONE deadline (20 ms) for all of its requests. A
        # family reply that arrives after it is a failure of the edge, never
        # data: the row is unavailable. Before the deadline the code read it
        # (its poll waited 50 ms for the same reply). The fixture queues the
        # reply only after the daemon's poll on the socket has timed out, so
        # it is late by construction, whatever the machine's load.
        self.ts_file("family-after-timeout\nwaa-daemon 1000000 0\n")
        self.start(bus=False, ready=False)
        self.fail_the_start()
        self.logged("ap_cpu unavailable why=family", AP_STALL_WATCHDOG)

    def test_a_reply_queued_past_the_deadline_is_still_read(self):
        # The fixture stops the coordinator right after the family reply is
        # queued in the socket: it runs again only after the begin edge's
        # 20 ms deadline has passed, with the answer already there. A queued
        # answer is still this request's answer and must be read; only the
        # wait for an answer that is not yet there is bounded by the deadline
        # (that refusal stays: test_late_family_reply_past_the_begin_deadline).
        trace = self.root / "ts-trace"
        self.ts_file(f"waa-daemon 1000000 5000000\nstop-on-family\ntrace {trace}\n")
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.start(bus=False, ready=False)
        stat = Path(f"/proc/{self.daemon.pid}/stat")
        wait_for(lambda: stat.exists() and stat.read_text().split()[2] == "T",
                 AP_STALL_WATCHDOG)
        time.sleep(0.1)  # > 20 ms: the begin edge's deadline passes while stopped
        os.kill(self.daemon.pid, signal.SIGCONT)
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        self.logged("ap_cpu win_ms=", AP_STALL_WATCHDOG)

    def test_silent_family_costs_one_deadline(self):
        # Silent at the family lookup: the begin edge must cost its one
        # 20 ms deadline, not a per-request receive timeout and not the loop.
        # Load-independent where it matters: the fixture counts ONE send and
        # the row's timestamp bounds the whole edge against a 5 s deadline.
        trace = self.root / "ts-trace"
        self.ts_file(f"silent-family\ntrace {trace}\n")
        self.start(bus=False, ready=False)
        self.fail_the_start()
        self.logged("ap_cpu unavailable why=family", AP_STALL_WATCHDOG)
        wait_for(lambda: trace.exists() and "send" in trace.read_text(), AP_STALL_WATCHDOG)
        sends = [line for line in trace.read_text().splitlines() if " send " in line]
        self.assertEqual(len(sends), 1, "a silent family lookup must stop the edge at its "
                         "one request\n" + trace.read_text())
        first_us = int(sends[0].split()[0])
        row = re.search(r"^(\d+) ap_cpu unavailable why=family", self.log(), re.M)
        self.assertIsNotNone(row)
        wait_ms = int(row[1]) - first_us / 1000
        print(f"S135B begin edge {wait_ms:.0f} ms", flush=True)
        self.assertLessEqual(wait_ms, 2000, f"the begin edge cost {wait_ms:.0f} ms: one "
                             "20 ms deadline for its request, not a 5 s wait")
        time.sleep(1.5)  # a per-request wait or the loop would have sent again by now
        self.assertEqual(len([l for l in trace.read_text().splitlines() if " send " in l]), 1,
                         "the begin edge kept requesting past its silent family\n"
                         + trace.read_text())

    def test_five_silent_member_queries_cost_one_deadline(self):
        # Silent after a successful begin: the end edge's member GETs must
        # share ONE 30 ms deadline in total, not one wait each. The bound is
        # the coordinator's own time between two of its rows, the
        # ap_checkpoint row and the ap_cpu row.
        trace = self.root / "ts-trace"
        self.ts_file(f"waa-daemon 1000000 5000000\ntrace {trace}\n")
        mask = self.pin_chain_mask()
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.start(bus=False, ready=False)
        wait_for(lambda: (self.ap / "hostapd.child").exists() and (self.ap / "dhcp.child").exists(), AP_STALL_WATCHDOG)
        self.ts_file(f"waa-daemon 1000000 5000000\nsilent-get\ntrace {trace}\n")
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        self.logged("ap_cpu ", AP_STALL_WATCHDOG)
        cpu = re.search(r"^(\d+) (ap_cpu .*)$", self.log(), re.M)
        check = re.search(r"^(\d+) ap_checkpoint ap_ready_ms=", self.log(), re.M)
        self.assertIsNotNone(cpu)
        self.assertIsNotNone(check)
        span = int(cpu[1]) - int(check[1])
        print(f"S135B end edge {span} ms row={cpu[2][:120]}", flush=True)
        # The end edge sent ONE member request (the coordinator's own): the
        # other four stopped at the first failure. Five would be one wait
        # each. Load-independent: the sends are counted by the fixture.
        sends = len([l for l in trace.read_text().splitlines() if " send " in l])
        self.assertLessEqual(sends, 4, f"{sends} netlink requests for the end edge: five silent "
                             "member queries must stop at the first failure")
        # Liveness, not precision: the one 30 ms deadline shared by all five
        # queries cannot come near 5 s, so a deadline raised to 5 s goes red
        # while host load cannot push the row past this bound.
        self.assertLessEqual(span, 4500, f"the end edge cost {span} ms: five silent member "
                             "queries must share one 30 ms deadline, not a 5 s wait")
        # Unknown is not zero: a member whose reply never came prints '-',
        # never a measured-looking 0.
        self.assertRegex(cpu[2], rf"d={mask}/(\d+|-)/- w={mask}/(\d+|-)/- "
                         rf"h={mask}/(\d+|-)/- c={mask}/(\d+|-)/- g=(late|{mask}/(\d+|-)/-)")

    def assert_unavailable_row(self, why):
        self.start(bus=False, ready=False)
        self.fail_the_start()
        self.logged(f"ap_cpu unavailable why={why}", 20)

    def test_taskstats_wrong_family_reply_is_not_data(self):
        self.ts_file("waa-daemon 1000000 0\nwrong-family\n")
        self.assert_unavailable_row("get")

    def test_taskstats_wrong_sequence_reply_is_not_data(self):
        self.ts_file("waa-daemon 1000000 0\nwrong-seq\n")
        self.assert_unavailable_row("get")

    def test_taskstats_wrong_pid_reply_is_not_data(self):
        self.ts_file("waa-daemon 1000000 0\nwrong-pid\n")
        self.assert_unavailable_row("get")

    def test_taskstats_unsupported_version_reply_is_not_data(self):
        self.ts_file("waa-daemon 1000000 0\nbad-version\n")
        self.assert_unavailable_row("get")

    def test_taskstats_truncated_reply_is_not_data(self):
        self.ts_file("waa-daemon 1000000 0\ntruncated\n")
        self.assert_unavailable_row("get")

    def test_taskstats_one_byte_reply_is_not_data(self):
        self.ts_file("waa-daemon 1000000 0\none-byte\n")
        self.assert_unavailable_row("get")

    def test_taskstats_short_stats_reply_is_not_data(self):
        self.ts_file("waa-daemon 1000000 0\nshort-stats\n")
        self.assert_unavailable_row("get")

    def test_a_dead_taskstats_source_writes_no_traffic_on_the_next_start(self):
        # A begin-edge failure turns the wait source off for the rest of this
        # daemon life: the retry's row is unavailable again and the chain
        # touches no netlink socket at all (the fixture traces every send).
        trace = self.root / "ts-trace"
        self.ts_file(f"silent-family\ntrace {trace}\n")
        self.start()
        self.logged("ap_cpu unavailable why=family", AP_STALL_WATCHDOG)
        supervisor = int((self.ap / "worker").read_text())
        os.kill(supervisor, signal.SIGSTOP)
        try:
            (self.ap / "ready").unlink()
            (self.ap / "stop").touch()
            self.logged("ap_retry requires=eligible-dial", AP_STALL_WATCHDOG)
            calls = self.ap / "calls"
            wait_for(lambda: calls.read_text().split().count("down") >= 2, AP_STALL_WATCHDOG)
            time.sleep(0.3)  # that "down" has written its stop
        finally:
            os.kill(supervisor, signal.SIGCONT)
        wait_for(lambda: trace.exists() and "send" in trace.read_text(), AP_STALL_WATCHDOG)

        def ts_sends():
            return len([l for l in trace.read_text().splitlines() if " send " in l])

        sends = ts_sends()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        self.logged("ap_retry remaining=0", AP_STALL_WATCHDOG)
        (self.ap / "ready").touch()
        link.expect(1, 6)
        wait_for(lambda: self.log().count(" ap_cpu unavailable why=family") == 2, AP_STALL_WATCHDOG)
        self.assertEqual(self.log().count(" ap_cpu unavailable why=family"), 2,
                         "the retry must write the unavailable row again\n" + self.log())
        self.assertEqual(ts_sends(), sends,
                         f"the dead source made {ts_sends() - sends} netlink requests on the retry\n"
                         + trace.read_text())

    def test_the_start_after_an_end_edge_failure_writes_its_unavailable_row(self):
        # An end-edge failure turns the wait source off for this daemon life
        # AND completes this start's snapshot (the win_ms row still writes,
        # its waits unknown). The next start's row must be the unavailable
        # row, with no netlink traffic: the begin's dead branch must clear
        # the previous start's snapshot flag, or the next end finds snap
        # still set and writes no row at all.
        trace = self.root / "ts-trace"
        self.ts_file(f"waa-daemon 1000000 5000000\ntrace {trace}\n")
        self.start(ready=False)
        self.logged("ap_start bds=", AP_STALL_WATCHDOG)
        time.sleep(0.5)  # the begin's reads are done: now silence the end edge
        self.ts_file(f"waa-daemon 1000000 5000000\nsilent-get\ntrace {trace}\n")
        (self.ap / "ready").touch()
        self.logged("ap_cpu win_ms=", AP_STALL_WATCHDOG)
        row = re.search(r"^\d+ ap_cpu win_ms=\d+ d=[0-9a-f]+/(?:\d+|-)/-", self.log(), re.M)
        self.assertIsNotNone(row, "the first start's end edge did not fail:\n" + self.log())

        def ts_sends():
            return len([l for l in trace.read_text().splitlines() if " send " in l])

        sends = ts_sends()
        supervisor = int((self.ap / "worker").read_text())
        os.kill(supervisor, signal.SIGSTOP)
        try:
            (self.ap / "ready").unlink()
            (self.ap / "stop").touch()
            self.logged("ap_retry requires=eligible-dial", AP_STALL_WATCHDOG)
            calls = self.ap / "calls"
            wait_for(lambda: calls.read_text().split().count("down") >= 2, AP_STALL_WATCHDOG)
            time.sleep(0.3)  # that "down" has written its stop
            # The test leaves "stop" alone: removing it here took the daemon's
            # stop request away, the supervisor never saw one, and the
            # fixture's "down" returned 0 with the supervisor alive, which the
            # daemon rightly called fatal. "down" clears it at its end, before
            # the retry starts (the retry waits for that cleanup child).
        finally:
            os.kill(supervisor, signal.SIGCONT)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        # The retry starts only after the cleanup child of the first AP has
        # ended; under parallel suites that child alone can take seconds.
        self.logged("ap_retry remaining=0", AP_STALL_WATCHDOG)
        (self.ap / "ready").touch()
        link.expect(1, 6)
        wait_for(lambda: self.log().count(" ap_cpu unavailable why=get") == 1, AP_STALL_WATCHDOG)
        self.assertEqual(self.log().count(" ap_cpu unavailable why=get"), 1,
                         "the start after the dead source must write the unavailable row\n"
                         + self.log())
        self.assertEqual(ts_sends(), sends,
                         f"the dead source made {ts_sends() - sends} netlink requests on the retry\n"
                         + trace.read_text())

    def test_busy_share_needs_both_proc_stat_samples(self):
        # busyN is -1 unless BOTH /proc/stat samples exist: the baseline read
        # must not be discarded (a missing baseline used to become a
        # since-boot busy share, not an unknown).
        self.ts_file("nostat1\nwaa-daemon 1000000 0\n")
        self.start(bus=False, ready=False)
        self.fail_the_start()
        self.logged("ap_cpu ", AP_STALL_WATCHDOG)
        row = re.search(r"^\d+ (ap_cpu win_ms=.*)$", self.log(), re.M)
        self.assertIsNotNone(row)
        self.assertIn("busy0=-1 busy1=-1", row[1], "missing the unknown busy shares\n" + row[1])

    def test_malformed_proc_stat_sample_leaves_busy_unknown(self):
        # A malformed /proc/stat row is not a busy share either.
        self.ts_file("shortstat\nwaa-daemon 1000000 0\n")
        self.start(bus=False, ready=False)
        self.fail_the_start()
        self.logged("ap_cpu ", AP_STALL_WATCHDOG)
        row = re.search(r"^\d+ (ap_cpu win_ms=.*)$", self.log(), re.M)
        self.assertIsNotNone(row)
        self.assertIn("busy0=-1 busy1=-1", row[1])

    def test_a_member_whose_generation_changes_prints_unknown(self):
        # After sampling, the row checks the member's generation (pid and
        # start ticks) again: the fixture serves the worker's stat with a
        # different start tick from the second read on, so the worker it
        # sampled was replaced mid-read.
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.ts_file("waa-daemon 1000000 4000000\n")
        mask = self.pin_chain_mask()
        self.start(bus=False, ready=False)
        ap = str(self.env["WAA_AP"]).encode() + b"\0up\0"

        def worker_pid():
            for entry in Path("/proc").iterdir():
                if not entry.name.isdigit():
                    continue
                try:
                    cmdline = (entry / "cmdline").read_bytes()
                except OSError:
                    continue
                if cmdline.endswith(b"\0") and ap in cmdline:
                    return int(entry.name)
            return 0

        wait_for(worker_pid, AP_STALL_WATCHDOG)
        worker = worker_pid()
        wait_for(lambda: (self.ap / "hostapd.child").exists() and (self.ap / "dhcp.child").exists(), AP_STALL_WATCHDOG)
        born = Path(f"/proc/{worker}/stat").read_text().rsplit(") ", 1)[1].split()[19]
        self.ts_file(f"waa-daemon 1000000 4000000\nproc {worker} {born} {int(born) + 7} 5 3 0 0\n"
                     f"{worker} 0 40000000\n")
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        self.logged("ap_cpu ", AP_STALL_WATCHDOG)
        row = re.search(r"^\d+ (ap_cpu win_ms=.*)$", self.log(), re.M)
        self.assertIsNotNone(row)
        self.assertRegex(row[1], rf"w={mask}/-/-",
                         "the replaced worker must print unknown\n" + row[1])

    def test_the_row_window_ends_at_the_first_ready_observation(self):
        # A held dial must not extend the row's window: the end snapshot is
        # taken at the first ready observation, the row is still written at
        # the publication point, and win_ms is launch-to-first-ready.
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.ts_file("waa-daemon 1000000 5000000\n")
        marker = Path(self.env["WAA_BLM_BOOT"])
        marker.unlink()
        self.block_ap_sleep('[ ! -f "$WAA_BLM_BOOT" ]')
        self.use_clock(stepped=True)  # the window is judged on the driven clock, not machine load
        self.start(bus=False, ready=False)
        self.waiting_ap_sleep()
        self.logged("bca_ready", AP_STALL_WATCHDOG)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        self.shim.hold = True
        marker.touch()
        self.logged(" ap_checkpoint ", AP_STALL_WATCHDOG)
        self.logged("arm_pending", AP_STALL_WATCHDOG)
        start_row = re.search(r"^(\d+) ap_start bds=", self.log(), re.M)
        check_row = re.search(r"^(\d+) ap_checkpoint ap_ready_ms=", self.log(), re.M)
        self.assertIsNotNone(start_row)
        self.assertIsNotNone(check_row)
        launch_to_ready = int(check_row[1]) - int(start_row[1])
        self.advance(5.0)  # the held dial on the driven clock: the old code charged this to the window
        self.shim.hold = False
        link.expect(1, 10)
        self.logged(" ap_cpu ", AP_STALL_WATCHDOG)
        row = re.search(r"^(\d+) (ap_cpu win_ms=(\d+).*)$", self.log(), re.M)
        self.assertIsNotNone(row, self.log())
        win = int(row[3])
        print(f"S135B3 launch_to_ready={launch_to_ready} win_ms={win} row={row[2][:110]}", flush=True)
        self.assertGreaterEqual(win, launch_to_ready,
                                f"win_ms={win} but launch-to-ready was {launch_to_ready}\n" + row[2])
        self.assertLess(win, launch_to_ready + 2500,
                        f"win_ms={win} but launch-to-ready was {launch_to_ready}: the window "
                        "must end at the first ready observation, not charge the held dial\n" + row[2])

    def ready_row(self, authors_fn, pre=""):
        """prepare_guard + the real worker through the ready row: authors_fn
        (worker, hostapd, dhcp, daemon pids) returns the authors text written
        while the worker is held at the publication barrier; pre joins the
        begin's authors (directives the begin itself must see)."""
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        # The begin's authors: only the begin's own GET happens now, and the
        # coordinator's comm is unique, so no assumed member name is needed.
        self.ts_file(f"{pre}waa-daemon 1000000 5000000\n")
        mask = self.pin_chain_mask()
        # Hold the worker at the publication barrier (the mv of ready.tmp,
        # as the identity tests do). The children are journalled by then and
        # the DHCP fallback has settled, so reading the journalled identities
        # here and only then releasing cannot race the row's sampling however
        # the host loads.
        mv = self.root / "bin/mv"
        mv.write_text('''#!/bin/sh
if [ "${1:-}" != "$WAA_AP_RUN/ready.tmp" ]; then exec /bin/mv "$@"; fi
: > "$FIXTURE/at-publication"
while [ ! -f "$FIXTURE/publish-now" ]; do sleep 0.01; done
/bin/mv "$@" || exit
''')
        mv.chmod(0o700)
        self.start(bus=False, ready=False)
        self.addCleanup((self.root / "publish-now").touch)
        wait_for((self.root / "at-publication").exists, AP_STALL_WATCHDOG)
        ap = str(self.env["WAA_AP"]).encode() + b"\0up\0"

        def worker_pid():
            for entry in Path("/proc").iterdir():
                if not entry.name.isdigit():
                    continue
                try:
                    cmdline = (entry / "cmdline").read_bytes()
                except OSError:
                    continue
                if cmdline.endswith(b"\0") and ap in cmdline:
                    return int(entry.name)
            return 0

        wait_for(worker_pid, AP_STALL_WATCHDOG)
        worker = worker_pid()
        hostapd = int((self.ap / "hostapd.child").read_text().split()[0])
        dhcp = int((self.ap / "dhcp.child").read_text().split()[0])
        # Author by the journalled identities, not an assumed name: the row
        # must sample exactly these members.
        self.ts_file(authors_fn(worker, hostapd, dhcp, self.daemon.pid))
        (self.root / "publish-now").touch()
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        self.logged("ap_cpu ", AP_STALL_WATCHDOG)
        row = re.search(r"^(\d+) (ap_cpu win_ms=.*)$", self.log(), re.M)
        self.assertIsNotNone(row, self.log())
        return mask, row[2]

    def born_of(self, pid):
        return Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()[19]

    def test_row_reports_exact_authored_cpu_and_waits(self):
        # The kernel fixture authors every member's CPU ticks (proc lines)
        # and every wait (GET counters): the row must print those exact
        # numbers, so forcing any of them to zero goes red.
        def authors(worker, hostapd, dhcp, daemon):
            return (f"{daemon} 1000000 5000000\n"          # d: begin 1 ms, end 6 ms
                    f"proc {worker} {self.born_of(worker)} {self.born_of(worker)} 4 3 1 2\n"   # w cpu 10 ticks = 100 ms
                    f"proc {hostapd} {self.born_of(hostapd)} {self.born_of(hostapd)} 2 0 0 0\n" # h cpu 20 ms
                    f"proc {dhcp} {self.born_of(dhcp)} {self.born_of(dhcp)} 1 0 0 0\n"          # c cpu 10 ms
                    f"{worker} 40000000 0\n"                 # w wait 40 ms
                    f"{hostapd} 2000000 0\n"                 # h wait 2 ms
                    f"{dhcp} 0 0\n")                          # c wait: a measured 0
        mask, text = self.ready_row(authors)
        self.assertRegex(text, rf"d={mask}/\d+/5 w={mask}/100/40 h={mask}/20/2 c={mask}/10/0 "
                         rf"g=(late|{mask}/\d+/\d+) busy0=\d+ busy1=\d+$",
                         "the row must carry the authored numbers (the real guard may have "
                         "won its journal race)\n" + text)

    def test_busy_share_is_the_exact_proc_stat_delta(self):
        # The kernel fixture authors both /proc/stat samples: cpu0 gains 100
        # busy ticks of 200 (busy0=50), cpu1 gains 30 busy of 80 (busy1=37).
        spec = ("cpus 10 20 30 40 5 0 0 0 0 0 0 0 0 0 0 0\n"
                "cpus2 110 20 30 140 5 0 0 0 30 0 0 50 0 0 0 0\n")
        def authors(worker, hostapd, dhcp, daemon):
            return spec + f"{daemon} 1000000 5000000\n"
        mask, text = self.ready_row(authors, pre=spec)
        self.assertRegex(text, r"busy0=50 busy1=37$", "the busy shares must be the authored "
                         "deltas\n" + text)

    def test_a_member_whose_identity_born_differs_prints_late(self):
        # The identity file's start ticks are checked against the live task:
        # hostapd.child names a pid the fixture serves with other start
        # ticks, so the identity does not hold and the member is late.
        def authors(worker, hostapd, dhcp, daemon):
            return (f"waa-daemon 1000000 5000000\n"
                    f"proc {hostapd} {int(self.born_of(hostapd)) + 3} {int(self.born_of(hostapd)) + 3} 2 0 0 0\n"
                    f"{hostapd} 0 2000000\n")
        mask, text = self.ready_row(authors)
        self.assertIn("h=late", text, "a mismatching identity must read as late\n" + text)

    def test_a_dead_journalled_guard_prints_late(self):
        # guard.child names a dead pid: the row must not sample it. The
        # failure edge samples at once, so the identity cannot be replaced.
        self.ts_file("waa-daemon 1000000 0\n")
        self.start(bus=False, ready=False)
        (self.ap / "guard.child").write_text("1 1\n")
        self.fail_the_start()
        self.logged("ap_cpu ", AP_STALL_WATCHDOG)
        row = re.search(r"^\d+ (ap_cpu win_ms=.*)$", self.log(), re.M)
        self.assertIsNotNone(row)
        self.assertIn("g=late", row[1], "a dead identity must read as late\n" + row[1])

    def test_a_live_journalled_guard_prints_numbers(self):
        # guard.child names a live stand-in process: the row must sample it
        # (its authored wait is 7 ms), so a guard that is always reported
        # late goes red.
        self.ts_file("waa-daemon 1000000 0\n")
        self.start(bus=False, ready=False)
        sleeper = self.launch(["/usr/bin/python3", "-c", "import time; time.sleep(90)", str(self.root)])
        born = self.born_of(sleeper.pid)
        (self.ap / "guard.child").write_text(f"{sleeper.pid} {born}\n")
        self.ts_file(f"waa-daemon 1000000 0\nproc {sleeper.pid} {born} {born} 0 0 0 0\n"
                     f"{sleeper.pid} 7000000 0\n")
        self.fail_the_start()
        self.logged("ap_cpu ", AP_STALL_WATCHDOG)
        row = re.search(r"^\d+ (ap_cpu win_ms=.*)$", self.log(), re.M)
        self.assertIsNotNone(row)
        self.assertRegex(row[1], rf"g=\S+/0/7 ", "a live journaled guard must be sampled\n" + row[1])

    def test_no_netlink_socket_reaches_the_worker_or_survives_the_end(self):
        # The fixture traces the TASKSTATS socketpair's inodes: neither end
        # may appear among the worker's descriptors, and the request end must
        # be gone from the daemon after the row.
        trace = self.root / "ts-trace"
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.ts_file(f"waa-daemon 1000000 5000000\ntrace {trace}\n")
        self.start(bus=False, ready=False)
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        self.logged("ap_cpu ", AP_STALL_WATCHDOG)
        wait_for(lambda: trace.exists() and "netlink-fd" in trace.read_text(), AP_STALL_WATCHDOG)
        inodes = {line.split()[2] for line in trace.read_text().splitlines()
                  if " netlink-fd " in line or " netlink-peer " in line}
        self.assertTrue(inodes)
        worker_links = set()
        for entry in Path("/proc").iterdir():
            if not entry.name.isdigit():
                continue
            try:
                cmdline = (entry / "cmdline").read_bytes()
            except OSError:
                continue
            if cmdline.endswith(b"\0") and str(self.env["WAA_AP"]).encode() + b"\0up\0" in cmdline:
                worker_links = {os.readlink(f"/proc/{entry.name}/fd/{fd}").split("/")[-1]
                                for fd in os.listdir(f"/proc/{entry.name}/fd")}
                break
        self.assertTrue(worker_links, "the worker was not found")
        self.assertFalse({f"socket:[{i}]" for i in inodes} & worker_links,
                         f"the worker inherited the TASKSTATS socketpair: {sorted(worker_links)}")
        fd_inode = next(l.split()[2] for l in trace.read_text().splitlines()
                        if " netlink-fd " in l)
        daemon_links = {os.readlink(f"/proc/{self.daemon.pid}/fd/{fd}").split("/")[-1]
                        for fd in os.listdir(f"/proc/{self.daemon.pid}/fd")}
        self.assertNotIn(f"socket:[{fd_inode}]", daemon_links,
                         "the end left the TASKSTATS socket open")

    def test_guard_child_gone_after_the_orderly_stop(self):
        # ap.sh's cleanup removes guard.child with the session's records.
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.start(bus=False)
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        wait_for(lambda: (self.ap / "guard.child").exists(), AP_STALL_WATCHDOG)
        self.stop_daemon()
        try:
            wait_for(lambda: not (self.ap / "guard.child").exists(), AP_STALL_WATCHDOG)
        except AssertionError:
            self.fail("guard.child survived the orderly down")

    def test_the_first_chain_keeps_the_coordinators_stdin_open(self):
        # The row's begin must never close inherited descriptors: the ARM
        # shard lost the worker's credentials stdin to a close of fd 0 (the
        # zero-initialized state made the close guard close it, and the
        # failed netlink socket left the slot free for the worker's
        # credentials, which ap.c's cleanup then closed). With the bug the
        # begin's own netlink socket occupies fd 0; healthy, fd 0 keeps its
        # inherited target.
        self.start(bus=False, ready=False)
        self.logged("ap_start bds=", AP_STALL_WATCHDOG)
        target = os.readlink(f"/proc/{self.daemon.pid}/fd/0")
        self.assertFalse(target.startswith("socket:"),
                        f"the coordinator's stdin became {target}: the chain's begin closed it")

    def test_ready_marker_on_poll_return_precedes_status(self):
        self.use_clock(stepped=True)
        self.shim.hold = True
        publish = self.ap / "ready-on-poll"
        self.env["WAA_TEST_READY_ON_POLL"] = str(publish)
        self.boot_listener_before_ready()
        link = self.dial_link()
        self.expect_hold(link)
        held = int(re.search(r" hold_write_ms=(\d+)", self.log())[1])
        self.advance(0.001)
        (self.ap / "inspect-checkpoint").touch()
        publish.touch()
        self.shim.save()
        wait_for(lambda: self.shim.lines)
        self.advance(1)  # AP facts are still fresh at exactly 1,000 ms
        self.shim.hold = False
        self.expect_start(link, 6)
        self.stop_daemon()
        checkpoint = (self.ap / "checkpoint-at-status").read_text()
        self.assertIn(f" ap_checkpoint ap_ready_ms={held + 1} dial=1\n", checkpoint)
        self.assertIn(f" ap_snapshot ready_ms={held + 1} ", self.log())
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)

    def test_ready_removed_after_offer_keeps_one_fault_capture(self):
        # ap.sh cleanup removes ready before its supervisor exits. The PTY
        # wakes session_tick, which can see the missing marker before the worker check.
        self.trace_snapshots(0)
        self.start()
        link = self.dial_link()
        self.expect_start(link, 6)
        (self.ap / "ready").unlink()
        link.send(phone.frame(8, phone.pb([(1, 123)])))
        self.logged("ap_retry requires=eligible-dial")
        kinds = [r.split()[0] for r in self.snapshot_syncs() if " begin " in r]
        self.assertEqual(kinds, ["ap-lost", "ap-lost"])  # rolling and first, one capture
        saved = (self.state / "volatile.snap").read_bytes()
        self.assertEqual(saved, (self.state / "volatile.first").read_bytes())
        self.assertRegex(saved, rb"\nap_ready_ms=\d+\n")

    def test_worker_loss_preserves_ready_in_exported_fault(self):
        sys.path.insert(0, str(HERE.parents[2] / "aa-dr/tests/packaging"))
        from test_debug_export import DebugExportTests
        export = DebugExportTests()
        self.addCleanup(export.doCleanups)
        export.setUp()
        self.state = export.base.parent / "waa"
        self.env["WAA_STATE"] = str(self.state)
        self.trace_snapshots(0)
        self.start()
        self.expect_start(self.dial_link(), 6)
        stop = self.ap / "stop"
        stop.touch()
        self.logged("ap_retry requires=eligible-dial")
        first = self.state / "volatile.first"
        fault = first.read_bytes()
        self.assertEqual((self.state / "volatile.snap").read_bytes(), fault)
        wait_for(lambda: not stop.exists())  # down consumed the first worker's stop marker
        (self.ap / "ready-on-up").touch()
        self.hangup()
        self.bca_barrier()
        self.expect_start(self.dial_link(), 10)
        stop.touch()
        # Owner 2026-12-05: a loss after the spent retry is retried, spaced.
        self.logged("ap_retry requires=eligible-dial spaced_ms=30000")
        wait_for(lambda: not stop.exists())  # down follows all captures for this loss
        self.daemon.kill()
        self.daemon.wait(5)
        # The export fixture represents a later boot. The recovery child can
        # still hold the lifetime lock after down unlinks stop and the coordinator dies.
        with (self.state / "lock").open("rb") as lock:
            subprocess.run(["flock", "-w", "6", "0"], stdin=lock, check=True)

        stamps = re.findall(rb"^\d+ ap_checkpoint ap_ready_ms=(\d+) ", self.log().encode(), re.M)
        self.assertEqual(len(stamps), 2)
        self.assertNotEqual(stamps[0], stamps[1])
        with export.archive(export.run_export()) as tar:
            saved_first = tar.extractfile(export.member(tar, "wireless/volatile.first")).read()
            rolling = tar.extractfile(export.member(tar, "wireless/volatile.snap")).read()
        self.assertEqual(saved_first, fault)
        for saved, stamp in zip((saved_first, rolling), stamps):
            self.assertEqual(re.findall(rb"^ap_ready_ms=(\d+)$", saved, re.M), [stamp],
                             "exported snapshot lost its worker's readiness stamp")
            self.assertIn(b"\nevent=ap-lost\n", saved)
            self.assertTrue(saved.endswith(b"[end]\n"))
        self.assertNotIn("offers_stopped", self.log())
        kinds = [r.split()[0] for r in self.snapshot_syncs() if " begin " in r]
        self.assertEqual(kinds, ["ap-lost"] * 3)  # both slots on the first loss, rolling on the retry

    def checkpoint_first_probe(self):
        self.use_clock(stepped=True)
        self.start()
        self.expect_start(self.dial_link(), 6)
        self.hangup()
        self.logged("finish reason=probe")
        self.advance(30)
        self.logged("result=combined")
        snap = (self.state / "volatile.snap").read_text()
        self.assertIn("\nevent=probe\n", snap)
        self.assertRegex(snap, r"\nap_ready_ms=\d+\n")

    @physical_case
    def test_redial_after_probe_checkpoint_precedes_due_live_snapshot(self):
        self.response_clock()
        self.trace_snapshots(1500)
        self.checkpoint_first_probe()
        self.advance(61)
        before = self.snapshot_syncs()
        offset = self.responses.stat().st_size
        dial = self.response_start()
        self.expect_start(self.dial_link(), 6)
        self.response_budget("later offer", dial, 1, offset)
        self.assertEqual(self.snapshot_syncs(), before)

    def check_credentials_at_snapshot_deadline(self, label):
        link = self.dial_link()
        self.expect_start(link, 6)
        before = self.snapshot_syncs()
        self.request_advance(1)
        # Send while a regressed coordinator is inside fsync. On the healthy
        # path the next poll acknowledges this clock step immediately.
        wait_for(lambda: self.clock_applied() or self.snapshot_syncs() != before)
        offset = self.responses.stat().st_size
        sent = self.response_start()
        link.send(phone.frame(2) + phone.frame(7, phone.pb([(3, 0)])))
        link.expect(3, 5)
        self.response_budget(label, sent, 3, offset)
        self.assertEqual(self.snapshot_syncs(), before)

    @physical_case
    def test_live_deadline_crossing_offer_serves_credentials(self):
        self.response_clock()
        self.trace_snapshots(3200)
        self.checkpoint_first_probe()
        self.advance(59)
        self.check_credentials_at_snapshot_deadline("live credential reply")

    @physical_case
    def test_deferred_probe_deadline_crossing_offer_serves_credentials(self):
        self.response_clock()
        self.trace_snapshots(3200)
        self.checkpoint_first_probe()
        self.expect_start(self.dial_link(), 6)
        self.hangup()
        wait_for(lambda: self.log().count("finish reason=probe") == 2)
        self.advance(29)
        self.check_credentials_at_snapshot_deadline("deferred credential reply")

    def test_shutdown_keeps_pending_ready_in_exit_snapshot(self):
        self.start()
        self.logged("sample=ap-ready")
        self.stop_daemon()
        self.assertEqual(self.daemon.returncode, 0)
        snap = (self.state / "volatile.snap").read_text()
        self.assertIn("\nevent=exit\n", snap)
        self.assertRegex(snap, r"\nap_ready_ms=\d+\n")
        self.assertRegex(self.log(), r" ap_snapshot .* result=combined\n")
        self.assertNotIn("pty_write_ms=", self.log())

    def test_pin_fault_captures_pending_ready_before_offer(self):
        self.start()
        self.logged("sample=ap-ready")
        self.shim.pin = "failed"
        self.shim.save()
        first = self.state / "volatile.first"
        wait_for(first.exists)
        self.shim.pin = "ok"
        self.shim.save()
        self.stop_daemon()
        snap = first.read_text()
        self.assertIn("\nevent=pin-failed\n", snap)
        self.assertIn(" pin=failed ", snap)
        self.assertRegex(snap, r"\nap_ready_ms=\d+\n")
        self.assertTrue(snap.endswith("[end]\n"))
        self.assertNotIn("pty_write_ms=", self.log())

    def test_deferred_probe_keeps_pending_ready(self):
        self.checkpoint_first_probe()

    def block_ap_sleep(self, condition):
        sleep = self.root / "bin/sleep"
        # Stock BusyBox 1.19.2 on the 3.0.35 kernel: TERM delivered after
        # fork but before exec is caught. The child went on to sleep 1 s.
        # Hold that disposition until the test supplies the actual edge.
        os.mkfifo(self.root / "timer-block")
        sleep.write_text(f"""#!/bin/sh
if [ "$1" = 1 ] && {{ {condition}; }}; then
    exec 3<> "$FIXTURE/timer-block"
    trap ': > "$FIXTURE/timer-resumed"; exec /bin/sleep 1' TERM
    echo "$$" > "$FIXTURE/waiting-sleep"
    read -r unused <&3
    exit 1
fi
exec /bin/sleep "$@"
""")
        sleep.chmod(0o700)

    def waiting_ap_sleep(self):
        waiting = self.root / "waiting-sleep"
        try:
            wait_for(lambda: waiting.exists() and waiting.stat().st_size, AP_STALL_WATCHDOG)
        except AssertionError:
            self.fail(f"AP worker did not enter its one-second wait\n{self.log()}")
        pid = int(waiting.read_text())
        self.addCleanup(self.kill_fixture_sleep, pid)
        return pid

    def test_stock_marker_wakes_waiting_ap_worker(self):
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.use_clock()
        marker = Path(self.env["WAA_BLM_BOOT"])
        # On the CMU both boot files live in /tmp and share an inotify descriptor.
        self.env["WAA_RADIO_PICK"] = str(marker.with_name("cmutune-radio"))
        wakes = self.root / "inotify-wakes"
        self.env["WAA_TEST_INOTIFY_RETURNS"] = str(wakes)
        marker.unlink()
        self.block_ap_sleep('[ ! -f "$WAA_BLM_BOOT" ]')
        self.start(bus=False, ready=False)
        pid = self.waiting_ap_sleep()
        marker.touch()
        self.logged("starting radio at uptime", AP_STALL_WATCHDOG)
        self.assertFalse((self.root / "timer-resumed").exists(), "marker wake let the timer run its full tick")
        self.assertFalse(Path(f"/proc/{pid}").exists(), "marker wait sleep was not reaped")
        self.logged("reply=listen-ok", AP_STALL_WATCHDOG)
        self.logged("sample=ap-ready", AP_STALL_WATCHDOG)
        self.assertGreater(wakes.stat().st_size, 0, "the fixture saw no inotify wake")
        before = wakes.stat().st_size
        for i in range(16):
            marker.with_name(f"tmp-noise-{i}").write_text("noise")
        self.bca_cmd("signal 16 6 7 104 -")
        self.logged("bca_signal_seen service=16", AP_STALL_WATCHDOG)
        wakes_after_ready = wakes.stat().st_size - before
        self.assertEqual(wakes_after_ready, 0, "/tmp noise woke the ready daemon")
        print(f"ready daemon inotify wakes from 16 /tmp creations={wakes_after_ready}", flush=True)

    def missing_marker_watch_fixture(self):
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.use_clock()
        # Car layout: the selector and marker live beside each other in /tmp.
        tmp = self.root / "cmu-tmp"
        tmp.mkdir()
        wakes = self.root / "inotify-wakes"
        self.env.update(WAA_BLM_BOOT=str(tmp / "blmnms_bootjdg"),
                        WAA_RADIO_PICK=str(tmp / "cmutune-radio"),
                        WAA_TEST_INOTIFY_RETURNS=str(wakes))
        return tmp, wakes

    def tmp_watch_noise(self, tmp, wakes, phase, device, creates=40):
        def sync(device):
            self.bca_cmd(f"signal 16 6 {device} 104 -")
            self.logged(f"bca service=16 status=6 device={device} result=104 source=signal", AP_STALL_WATCHDOG)

        sync(device)
        before = wakes.stat().st_size if wakes.exists() else 0
        for i in range(creates):
            (tmp / f"{phase}-{i}").write_text("noise")
            time.sleep(0.1)
        sync(device + 1)
        count = (wakes.stat().st_size if wakes.exists() else 0) - before
        print(f"TMP_WATCH phase={phase} creates={creates} poll_wakes={count}", flush=True)
        return count

    def test_missing_stock_marker_releases_tmp_watch(self):
        tmp, wakes = self.missing_marker_watch_fixture()
        # Keep the supervisor alive after the timeout row, with its real
        # diagnostics and cleanup still to run.
        release = self.root / "release-preflight-evidence"
        ap = Path(self.env["WAA_AP"])
        evidence = "preflight_evidence() {\n"
        source = ap.read_text()
        self.assertEqual(source.count(evidence), 1)
        ap.write_text(source.replace(evidence, evidence +
                                     '    while [ ! -e "$FIXTURE/release-preflight-evidence" ]; do sleep 0.1; done\n'))
        self.start(bus=False, ready=False)
        self.addCleanup(release.touch)
        self.logged("ap_start bds=", AP_STALL_WATCHDOG)
        self.assertGreater(self.tmp_watch_noise(tmp, wakes, "grace", 10), 0,
                           "fixture did not exercise the shared watch")
        self.logged("after 60 s", 180)
        timed_out = self.tmp_watch_noise(tmp, wakes, "timeout", 12)
        self.assertNotIn("ap_worker_exit", self.log())
        release.touch()
        self.logged("ap_retry requires=eligible-dial", AP_STALL_WATCHDOG)
        exited = self.tmp_watch_noise(tmp, wakes, "exit", 14)
        self.assertEqual((timed_out, exited), (0, 0), "/tmp noise woke the daemon after the worker gave up")

    def test_stock_marker_watch_released_on_early_worker_exit(self):
        tmp, wakes = self.missing_marker_watch_fixture()
        self.block_ap_sleep('[ ! -f "$WAA_BLM_BOOT" ]')
        self.start(bus=False, ready=False)
        sleeper = self.waiting_ap_sleep()
        worker = int((self.ap / "marker.wait").read_text())
        os.kill(worker, signal.SIGKILL)
        self.kill_fixture_sleep(sleeper)
        self.logged("ap_worker_exit", AP_STALL_WATCHDOG)
        self.logged("ap_retry requires=eligible-dial", AP_STALL_WATCHDOG)
        self.assertEqual(self.tmp_watch_noise(tmp, wakes, "early-exit", 10, creates=16), 0,
                         "/tmp noise woke the daemon after early worker exit")

    def test_wlan_carrier_wakes_waiting_ap_worker(self):
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        carrier = self.root / "sys/carrier"
        carrier.write_text("0\n")
        (self.root / "carrier-gated").touch()
        self.block_ap_sleep('read -r link < "$WAA_WLAN_SYS/carrier" && [ "$link" = 0 ]')
        self.start(bus=False, ready=False)
        pid = self.waiting_ap_sleep()
        up = carrier.with_name("carrier-up")
        up.write_text("1\n")
        up.replace(carrier)
        self.logged("ready at uptime", AP_STALL_WATCHDOG)
        self.assertFalse((self.root / "timer-resumed").exists(), "carrier wake let the timer run its full tick")
        self.assertFalse(Path(f"/proc/{pid}").exists(), "carrier wait sleep was not reaped")

    @staticmethod
    def kill_fixture_sleep(pid):
        with contextlib.suppress(ProcessLookupError):
            os.kill(pid, signal.SIGTERM)

    def change_real_ap_at_publication(self, change):
        # Hold proof age steady while the test moves the coordinator across
        # the publication barrier. Dedicated tests step the clock for expiry.
        self.env["WAA_TEST_BOOT_S"] = "100"
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        (self.root / "sys/carrier").write_text("1\n")
        marker = Path(self.env["WAA_BLM_BOOT"])
        marker.unlink()
        # Freeze publication until the coordinator is stopped at the same
        # boundary as the v129s real-worker probe. Keep the guard out until
        # we have exercised admission itself.
        ap = Path(self.env["WAA_AP"])
        guard = '    # In daemon mode this single long-lived native guard performs no periodic forks.'
        source = ap.read_text()
        self.assertEqual(source.count(guard), 1)
        ap.write_text(source.replace(guard, guard +
                                      '\n    while [ ! -f "$FIXTURE/run-guard" ]; do sleep 0.02; done'))
        mv = self.root / "bin/mv"
        mv.write_text('''#!/bin/sh
if [ "${1:-}" != "$WAA_AP_RUN/ready.tmp" ]; then exec /bin/mv "$@"; fi
: > "$FIXTURE/at-publication"
while [ ! -f "$FIXTURE/publish-now" ]; do sleep 0.01; done
awk -v now="$WAA_TEST_BOOT_S.00" 'NR == 2 { $2 = now } { print }' "$1" > "$1.test-clock" &&
    /bin/mv "$1.test-clock" "$1" && /bin/mv "$@" || exit
''' + change + '\n: > "$FIXTURE/publication-changed"\n')
        mv.chmod(0o700)
        self.start(bus=False, ready=False)
        self.addCleanup((self.root / "run-guard").touch)
        self.addCleanup((self.root / "publish-now").touch)
        self.logged("bca_ready", AP_STALL_WATCHDOG)
        link = self.dial_link()
        self.logged("rfcomm source=signal", AP_STALL_WATCHDOG)
        marker.touch()
        self.logged("reply=listen-ok", AP_STALL_WATCHDOG)
        wait_for((self.root / "at-publication").exists, AP_STALL_WATCHDOG)
        self.daemon.send_signal(signal.SIGSTOP)
        try:
            status = Path(f"/proc/{self.daemon.pid}/status")
            wait_for(lambda: re.search(r"^State:\s+T", status.read_text(), re.M), AP_STALL_WATCHDOG)
            (self.root / "publish-now").touch()
            wait_for((self.root / "publication-changed").exists, AP_STALL_WATCHDOG)
        finally:
            self.daemon.send_signal(signal.SIGCONT)
        return link

    def kill_ap_child_at_publication(self, child):
        return self.change_real_ap_at_publication(
            f'read -r pid born < "$WAA_AP_RUN/{child}.child" && kill -KILL "$pid" || exit\n'
            'while read -r _ _ state _ < "/proc/$pid/stat" 2>/dev/null && [ "$state" != Z ]; '
            'do sleep 0.01; done')

    def test_fresh_proof_dhcp_died_at_publication(self):
        link = self.kill_ap_child_at_publication("dhcp")
        wait_for(lambda: "ap_cmd action=status" in self.log() or "pty_write_ms=" in self.log(), AP_STALL_WATCHDOG)
        self.assertRegex(self.log(), r"ap_cmd action=status ms=\d+ rc=1",
                         "DHCP death after publication must trigger failed live status")
        self.expect_hold(link)
        self.assertNotIn("pty_write_ms=", self.log())

    def test_fresh_proof_hostapd_died_at_arm(self):
        link = self.kill_ap_child_at_publication("hostapd")
        wait_for(lambda: "ap_cmd action=status" in self.log() or "pty_write_ms=" in self.log(), AP_STALL_WATCHDOG)
        self.assertRegex(self.log(), r"ap_cmd action=status ms=\d+ rc=1",
                         "hostapd death after publication must trigger failed live status at arm")
        self.expect_hold(link)
        self.assertNotIn("pty_write_ms=", self.log())

    def test_fresh_proof_ipv4_removed_after_publication(self):
        self.use_clock()
        self.env["WAA_TEST_DROP_ADDRESS_AT_PROOF"] = str(self.root / "sys/carrier")
        link = self.change_real_ap_at_publication(":")
        wait_for(lambda: "ap_cmd action=status" in self.log() or "pty_write_ms=" in self.log(), AP_STALL_WATCHDOG)
        self.assertFalse((self.root / "address").exists(), "fixture did not remove IPv4 at proof check")
        self.assertNotIn("source=worker", self.log(), "queued IPv4 removal must reject the proof at arm")
        self.assertRegex(self.log(), r"ap_cmd action=status ms=\d+ rc=1",
                         "queued IPv4 removal must trigger failed live status before arm")
        self.expect_hold(link)
        self.assertNotIn("pty_write_ms=", self.log())

    def check_route_backlog(self, count, source, overflow=False):
        self.use_clock(stepped=True)
        self.env.update(WAA_TEST_ROUTE_BURST_AT_PROOF=str(self.root / "sys/carrier"),
                        WAA_TEST_ROUTE_LINK_COUNT=str(count))
        if overflow:
            self.env["WAA_TEST_ROUTE_OVERFLOW"] = "1"
        self.expect_start(self.change_real_ap_at_publication(":"), AP_STALL_WATCHDOG)
        sources = re.findall(r"ap_ready .*source=(\w+)", self.log())
        status = re.findall(r"ap_cmd action=status ms=\d+ rc=(\d+)", self.log())
        print(f"RTNL links={count} overflow={overflow} admission={sources} status_rc={status}", flush=True)
        self.assertEqual(sources, [source], f"wrong admission path with {count} queued link events")
        self.assertEqual(status, ["0"] if source == "status" else [])

    def test_fresh_proof_drains_four_link_events(self):
        self.check_route_backlog(4, "worker")

    def test_fresh_proof_drains_sixteen_link_events(self):
        self.check_route_backlog(16, "worker")

    def test_fresh_proof_drains_sixty_three_link_events(self):
        self.check_route_backlog(63, "worker")

    def test_fresh_proof_bounds_route_drain(self):
        self.check_route_backlog(65, "status")

    def test_fresh_proof_rejects_route_overflow(self):
        self.check_route_backlog(2, "status", overflow=True)

    def test_fresh_proof_bssid_changed_at_publication(self):
        link = self.change_real_ap_at_publication(
            'printf "%s\\n" 02:10:20:30:40:52 > "$FIXTURE/bssid" && '
            'printf "%s\\n" 02:10:20:30:40:52 > "$WAA_WLAN_SYS/address" || exit')
        phone.check_start_request(self.expect_start(link, AP_STALL_WATCHDOG), dict(ip="192.168.53.1", port=5288))
        link.send(phone.frame(2))
        self.assertEqual(phone.one(link.expect(3, 6), 3, 2), b"02:10:20:30:40:52",
                         "InfoResponse carried the previous BSSID")
        self.assertIn("source=status", self.log())

    def dial_with_ap_proof(self, stamp, dhcp="up", pid_offset=0, born_offset=0):
        sysfs = self.root / "sys"
        sysfs.mkdir()
        (sysfs / "address").write_text("02:11:22:33:44:55\n")
        (sysfs / "carrier").write_text("1\n")
        self.env.update(WAA_TEST_BOOT_S="100", WAA_WLAN_SYS=str(sysfs))

        def start_ticks(pid):
            return int(Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()[19])

        children = [self.launch(["/bin/sleep", "60"]).pid for _ in range(2)]
        identities = " ".join(f"{pid} {start_ticks(pid)}" for pid in children)
        self.start(ready=False)
        (self.ap / "assigned").touch()
        self.logged("reply=listen-ok")
        pid = int((self.ap / "worker").read_text())
        staged = self.ap / "staged"
        staged.write_text(f":1.22 {pid + pid_offset} {start_ticks(pid) + born_offset}\n"
                          f"v2 {stamp} 192.168.53.1 02:11:22:33:44:55 2437 {dhcp} {identities}\n")
        staged.replace(self.ap / "ready")
        return self.dial_link()

    def test_fresh_ap_proof_avoids_status(self):
        self.use_clock(stepped=True)
        self.expect_start(self.dial_with_ap_proof("99.25"), 10)
        calls = (self.ap / "calls").read_text().split()
        self.assertEqual(calls.count("status"), 0, "fresh worker proof repeated by status")
        self.assertIn("source=worker proof_age_ms=750", self.log())

    def test_stale_ap_proof_runs_status(self):
        self.use_clock(stepped=True)
        self.expect_start(self.dial_with_ap_proof("98.99"), 10)
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)
        self.assertIn("source=status", self.log())

    def test_malformed_ap_proof_runs_status(self):
        self.use_clock(stepped=True)
        self.expect_start(self.dial_with_ap_proof("99.75", dhcp="down"), 10)
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)
        self.assertIn("source=status", self.log())

    def test_ap_proof_from_other_worker_runs_status(self):
        self.use_clock(stepped=True)
        self.expect_start(self.dial_with_ap_proof("99.75", pid_offset=1), 10)
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)
        self.assertIn("source=status", self.log())

    def test_ap_proof_with_wrong_worker_start_ticks_runs_status(self):
        self.use_clock(stepped=True)
        self.expect_start(self.dial_with_ap_proof("99.75", born_offset=1), 10)
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)
        self.assertIn("source=status", self.log())

    def test_fresh_ap_proof_rechecks_native_facts_before_start(self):
        self.use_clock(stepped=True)
        self.shim.hold = True
        link = self.dial_with_ap_proof("99.25")
        self.addCleanup(self.resume_wall_clock)
        try:
            wait_for(lambda: self.shim.lines)
            self.assertIn("source=worker proof_age_ms=750", self.log())
            (self.root / "sys/address").write_text("02:11:22:33:44:56\n")
            (self.ap / "different-bssid").touch()
        finally:
            self.shim.hold = False
        wait_for(lambda: "ap-lost-before-offer" in self.log() or "pty_write_ms=" in self.log(), 6)
        self.assertIn("ap-lost-before-offer", self.log(), "fresh proof must be rechecked before StartRequest")
        self.expect_hold(link)
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)
        self.assertNotIn("pty_write_ms=", self.log())

    def test_ap_proof_expiry_preserves_identity_check_at_ack(self):
        self.use_clock(stepped=True)
        self.shim.hold = True
        link = self.dial_with_ap_proof("99.25")
        try:
            wait_for(lambda: self.shim.lines)
            self.assertEqual((self.ap / "calls").read_text().split().count("status"), 0)
            (self.ap / "different-bssid").touch()
            self.advance(0.26)
        finally:
            self.shim.hold = False
            self.shim.save()
            self.run_poll_timeouts()
        self.logged("ap-lost-before-offer")
        self.expect_hold(link)
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 1)
        self.assertNotIn("pty_write_ms=", self.log())

    def test_live_facts_changed_at_ack(self):
        """An arm answered after more than a second (a cold arm: jciAAPA's worker and the receiver's listener
        setup): the AP facts are read again before the offer."""
        self.use_clock(stepped=True)
        self.shim.hold = True
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        wait_for(lambda: self.shim.lines)
        (self.ap / "different-bssid").touch()
        self.advance(1.2)
        self.shim.hold = False
        self.logged("ap-lost-before-offer")
        self.expect_hold(link)
        link.quiet(0.2)
        self.assertIn(" 0 0 ", (self.state / "state").read_text())
        self.assertEqual((self.ap / "calls").read_text().split().count("status"), 2)
        snap = self.state / "volatile.snap"
        wait_for(lambda: snap.exists() and "event=ap-lost-before-offer\n" in snap.read_text())
        self.assertRegex(snap.read_text(), r"\nap_ready_ms=\d+\n")
        self.assertNotIn("pty_write_ms=", self.log())

    def test_hangup_while_held_and_fresh_dial(self):
        self.use_clock(stepped=True)
        self.start(ready=False)
        master, link = self.connect()
        self.expect_hold(link)
        os.close(master)  # Only a kernel HUP. No BCA disconnect event.
        self.logged("offered=0")
        self.assertIn(" 0 0 ", (self.state / "state").read_text())
        self.advance(0.137)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        wait_for(lambda: self.log().count("hold_write_ms=") >= 2)
        link.quiet(0.3)
        self.assertEqual(self.log().count("hold_write_ms="), 2)
        dials = re.findall(r"^\d+ rfcomm .* redial_interval_ms=(-?\d+) dial=(\d+)$",
                           self.log(), re.M)
        self.assertEqual(dials, [("-1", "1"), ("137", "2")])

    def test_held_link_serves_ping_and_counts_later_offer(self):
        self.start(ready=False)
        master, link = self.connect()
        try:
            self.expect_hold(link)
            phone.ping(link, 123)
            self.logged("ap_start bds=")
            (self.ap / "ready").touch()
            link.expect(1, 4)
            link.send(phone.frame(7, phone.pb([(3, -1)])))
            self.logged("finish reason=phone-status failures=1")
            link.quiet(0.2)
        finally:
            os.close(master)
        self.logged("held_link_ms=")

    def test_down_bound_covers_the_supervisors_teardown(self):
        # adv14 B-2: ap.sh "down" waits up to 32 s for the supervisor's teardown at an owner's
        # stop (the slowest teardown, about 22 s).
        # The daemon's bound on "down" must not end it first: a timeout kills the worker's group
        # mid-stop. 30 s here: past the old 24 s bound, inside the 37 s one.
        self.start()
        wait_for(lambda: (self.ap / "worker").exists())
        (self.ap / "down-delay").write_text("30")
        (self.state / "daemon.stop").mkdir()
        self.assertEqual(self.daemon.wait(60), 0)
        log = self.log()
        self.assertNotIn("ap_timeout command=down", log)
        row = next(r for r in log.splitlines() if " ap_cmd action=down " in r)
        fields = dict(f.split("=", 1) for f in row.split()[2:])
        self.assertEqual(fields["rc"], "0", row)
        self.assertGreaterEqual(int(fields["ms"]), 30000, row)

    @physical_case
    def test_failed_down_waits_for_a_teardown_that_holds_its_lock(self):
        """A "down" that gave up ("timed out waiting for supervisor") while the supervisor's teardown still holds
        its session lock: the daemon waits for that cleanup (up to AP_CLEANUP_WAIT_MS) instead of killing the
        worker's group half a second later, which left the address, rules and children behind."""
        self.start()
        wait_for(lambda: (self.ap / "worker").exists())
        (self.ap / "teardown-s").write_text("4")
        (self.ap / "down-fails").touch()
        with self.timing.watch() as watch:
            began = time.monotonic()
            (self.state / "daemon.stop").mkdir()
            self.assertEqual(self.daemon.wait(STALL_SECONDS), 0)
            took = time.monotonic() - began
        self.assertTrue((self.ap / "torn-down").exists(), self.log())
        self.timing.score("AP cleanup completes after worker seconds", took, 4, operator.ge, watch=watch)
        self.assertRegex(self.log(), r"\n\d+ ap_cleanup_wait ms=\d+ exited=1\n")
        self.assertNotIn("ap_child_reap_pending", self.log())

    @physical_case
    def test_failed_down_retires_a_teardown_past_its_wait(self):
        """The wait is bounded: a teardown that still holds its lock after it is retired as before, and the
        whole stop (down, the wait, the retirement, a second down) fits stop_waa.sh's 100 s entry bound."""
        self.start()
        wait_for(lambda: (self.ap / "worker").exists())
        (self.ap / "teardown-s").write_text("1000")
        (self.ap / "down-fails").touch()
        with self.timing.watch() as watch:
            began = time.monotonic()
            (self.state / "daemon.stop").mkdir()
            self.assertEqual(self.daemon.wait(STALL_SECONDS), 0)
            took = time.monotonic() - began
        self.assertFalse((self.ap / "torn-down").exists())
        self.assertRegex(self.log(), r"\n\d+ ap_cleanup_wait ms=\d+ exited=0\n")
        source = (Path(__file__).resolve().parents[2] / "daemon/ap.c").read_text()
        wait = int(re.search(r"AP_CLEANUP_WAIT_MS = (\d+)", source)[1])
        down = int(re.search(r'command\("down", (\d+),', source)[1])
        self.timing.score("AP cleanup retires after grace seconds", took, wait / 1000, operator.ge, watch=watch)
        # ap.c ap_down's worst case, term by term (adv14c opus O3): down and the retirement of its timed-out
        # command, the worker's 0.5 s, the wait, the 0.5 s after it, the worker's retirement, down and its
        # retirement again; a second of margin to stop_waa.sh's 100 s entry
        worst = (down + 500) + 500 + wait + 500 + 500 + (down + 500)
        self.assertLessEqual(worst + 1000, 100000, "down, the wait, retire and down again")

    @physical_case
    def test_stopped_dial_during_ap_cleanup(self):
        self.start()
        wait_for(lambda: (self.ap / "worker").exists())
        (self.ap / "slow-down").touch()
        self.shim.pin = "failed"
        self.shim.save()
        self.logged("offers_stopped")
        link = self.measure_hold(self.connect, label="hold during AP cleanup seconds", limit=2)
        link.quiet(0.3)

    @physical_case
    def test_query_deadline_pending_ack(self):
        self.shim.hold = True
        self.start()
        try:
            # The seven-second bound is on the completed hold write. The
            # fixture's FIFO reader can be descheduled independently. The
            # request-to-hold seconds are the native lane's physical verdict
            # on the query path: a delayed dial handler must not pass.
            link = self.measure_hold(lambda: self.connect(query=True),
                                     label="query hold seconds", limit=7)
            hold = next(row for row in self.log().splitlines() if "hold_write_ms=" in row)
            fields = dict(field.split("=", 1) for field in hold.split()[1:])
            self.assertEqual(fields["source"], "query")
            # The product's own deadline on its own clock: dial seen to hold
            # written. The former host-clock subtraction mixed the test's and
            # the product's clocks (machine time where the row is authored).
            self.assertLess(int(fields["since_seen_ms"]), 7000,
                            "pending-ACK hold write (product deadline, 7000 ms)")
            self.logged("arm_pending")
            link.quiet(5)
            self.shim.hold = False
            link.expect(1, 6)
            link.quiet(0.2)
        except (AssertionError, phone.Fail) as error:
            self.fail(f"{error}\n{self.log()}")

    def test_same_pts_query_redial(self):
        self.use_clock()
        # Reserve both PTYs. The BCA path always names the second. Only its
        # first open resolves to the first slave, so closing its master gives
        # a real HUP while the replacement is already reserved for this test.
        first, first_slave = os.openpty()
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        try:
            self.env["WAA_TEST_FIRST_PTY"] = os.ttyname(first_slave)
            self.start()
            self.bca_cmd(f"state 16 3 7 100 {os.ttyname(slave)}")
            self.bca_barrier()
            self.advance(5)
            phone.Link(first).expect(1, 6)
        finally:
            os.close(first)
            os.close(first_slave)
        self.logged("finish reason=probe")
        self.advance(5)
        phone.Link(master).expect(1, 6)
        self.assertEqual(self.log().count("rfcomm source=query"), 2)
        self.assertEqual(sum(l.startswith("arm ") for l in self.shim.lines), 2)

    def legacy_trial(self, name, decision="-"):
        """Persist the v1.6.8 checkpoint, retirements and next firmware request."""
        self.state.mkdir(mode=0o700, exist_ok=True)
        # v1.6.8 arm_format, with an empty checkpoint at the next start.
        hist = ",".join(["0"] * 65)
        stats = "0/0/0/0/0,0/0/0/0/0"
        identity = f"claim={stats} chipmax=0/0/0/0/0/0"
        (self.state / "radio-arm").write_text(
            f"gen=3 boot=00000000-0000-4000-8000-000000000003 c={name} dec={decision} ask=c side=c last=o "
            f"pend=0 rd=0 ready=0 ub=0 na=0 gp=0 gr=0 s={stats} h={hist} np=0 {identity} "
            f"before={stats} {identity} h={hist} bootclaim=0 peaks=0/0 "
            "tail=0/0/0/0/0/0/0/0/0/1/0/0,0/0/0,0/0/0,0/0/0,0/0/0 legs=- score=1 end\n")
        before = {"n3": [], "n4": ["n3"]}[name]
        if before:
            (self.state / "radio-arm-retired").write_text("".join(f"gen=3 arm={b} why=lost\n" for b in before))
            (self.state / "radio-arm-retired").chmod(0o600)
        fw = {"n3": "tim", "n4": "stock"}[name]
        pos = int(name[1]) - 3
        (self.root / "radio/want").write_text(f"fw={fw} gen=3 seq={pos}\n")
        driver = "stock" if name == "n4" else "diag"
        (self.root / "cmutune-radio").write_text(f"radio_pick driver={driver} reason=armed out=1 fw={fw}\n")
        if driver == "diag" and self.env["WAA_DEBUGFS"] == str(self.root / "no-debugfs"):
            self.legacy_radio_debugfs()

    def legacy_radio_debugfs(self):
        # Stock wl12xx debugfs (radio_session_fixture) has no txdiag_v2.
        debug = self.root / "legacy-debug"
        (debug / "ieee80211/phy0/wl12xx").mkdir(parents=True, exist_ok=True)
        (self.proc.parent / "mounts").write_text(f"none {debug} debugfs rw 0 0\n")
        self.env["WAA_DEBUGFS"] = str(debug)

    def arms(self):
        p = self.ap / "arms"
        return p.read_text().split() if p.exists() else []

    def channels(self):
        p = self.ap / "channels"
        return p.read_text().split() if p.exists() else []

    def test_radio_old_first_through_the_packaged_selector(self):
        self.check_packaged_selector(daemon_first=False)

    def test_daemon_before_the_packaged_selector_waits_for_stock(self):
        self.check_packaged_selector(daemon_first=True)

    def check_packaged_selector(self, daemon_first):
        # tools/build_package.py copies car/radio-pick verbatim into the package.
        # Run the same script with its fixture root and fake hardware only.
        root = self.root / "selector"
        repo = HERE.parents[2]
        packaged = repo / "out/cmutune/radio-pick"
        selector = packaged if packaged.is_file() else repo / "car/radio-pick"
        radio = root / "data_persist/cmu-tune/radio"
        radio.mkdir(parents=True)
        pick = root / "tmp/cmutune-radio"
        pick.parent.mkdir()
        boot = root / "proc/sys/kernel/random/boot_id"
        first, second = [f"00000000-0000-4000-8000-{n:012d}\n" for n in (1, 2)]
        self.env.update(WAA_RADIO_DIR=str(radio), WAA_RADIO_PICK=str(pick), WAA_TEST_BOOT_ID=str(boot))
        fixtures = {
            "data_persist/mx5-aa-dr/guard/waa-on": "",
            "config-mfg/wl1271-nvs.bin": "",
            str(boot.relative_to(root)): first,
            "lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko": "stock\n",
            "data_persist/cmu-tune/radio/wl12xx-diag.ko": "copy\n",
        }
        standins = root / "bin"
        standins.mkdir()
        env = dict(os.environ, CMUTUNE_ROOT=str(root), CMUTUNE_PATH=str(standins))
        shared = repo / "tests/radio_fixture.sh"
        subprocess.run(["sh", "-ec", '. "$1"; radio_fixture_prepare "$2"; radio_fixture_mount_tools "$3"',
                        "radio-fixture", str(shared), str(root), str(standins)], env=env, check=True, timeout=STALL_SECONDS)
        for name, content in fixtures.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
        insmod = standins / "insmod"
        insmod.write_text('#!/bin/sh\n[ "$#" = 1 ] && [ "$1" = "$CMUTUNE_ROOT/data_persist/cmu-tune/radio/wl12xx-diag.ko" ]\n')
        insmod.chmod(0o700)
        pins = [hashlib.md5(data).hexdigest() for data in (b"stock\n", b"copy\n")]
        subprocess.run(["sh", str(selector), "install", *pins], env=env, check=True, timeout=STALL_SECONDS)
        self.legacy_radio_debugfs()
        if daemon_first:
            (self.ap / "blm").unlink()
            (self.ap / "start_wifi_ready").unlink()
            self.start(ready=False)
            time.sleep(0.4)
            self.assertFalse((radio / "want").exists())
            self.assertEqual(self.arms(), [])
            (self.ap / "ready-on-up").touch()
        subprocess.run(["sh", str(selector)], env=env, check=True, timeout=STALL_SECONDS)
        # Calling the selector directly omits start_wifi's successful ready tail.
        (radio / "start-ready").write_text("boot=" + first)
        (self.ap / "blm").touch()
        if not daemon_first:
            self.start()
        self.logged("ap_start bds=")
        self.assertFalse((self.state / "radio-arm").exists())
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.addCleanup(tcp.close)
        self.shim.save("idle", "session-stopped")
        self.logged("finish reason=session-stopped")
        self.assertFalse((radio / "want").exists())
        self.assertEqual((self.arms(), self.channels()), (["a"], ["6"]))

        self.stop_daemon()
        boot.write_text(second)
        # A new boot loses the mount. Exercise the selector after the first
        # session's separate firmware-confirmation contract has succeeded.
        for rel in ("lib/firmware/updates/ti-connectivity", "mount-source", "proc/mounts",
                    "tmp/cmutune-radio", "tmp/cmutune-radio-bind"):
            (root / rel).unlink(missing_ok=True)
        (radio / "confirm").write_text("boot=" + first)
        subprocess.run(["sh", str(selector)], env=env, check=True, timeout=STALL_SECONDS)
        self.shim.restart("fixture-2")
        self.start(bus=False)
        wait_for(lambda: self.arms() == ["a", "a"] and self.channels() == ["6", "6"])
        self.assertIn("fw=stock", pick.read_text())
        self.assertFalse((radio / "want").exists())

    def ap_start_ms(self):
        def stamp(event):
            return int(next(line.split()[0] for line in self.log().splitlines() if f" {event}" in line))
        return stamp("ap_start bds=") - stamp("startup boot=")

    def test_radio_untagged_selector_starts_ap_before_blm(self):
        self.use_clock(stepped=True)
        (self.ap / "blm").unlink()
        (self.ap / "start_wifi_ready").unlink()
        self.start(ready=False)
        self.addCleanup(self.resume_wall_clock)
        if os.environ.get("WAA_TEST_AP_TIMELINE_BASELINE"):
            self.logged("ap_start bds=")
            print(f"published v1.6.4 AP start +{self.ap_start_ms()} ms", flush=True)
            return
        self.advance(.5)
        self.assertEqual(self.arms(), [])
        # Boot 73: daemon at 33.915 s, selector at about 36 s, BLM at 40.875 s.
        # Conservative width bound, including six saturated step columns.
        report = ("radio_pick driver=existing reason=state-unwritable out=2 fw=unknown "
                  "ms=999999/999999/-/999999/999999/999999/-/999999 path_ms=999999 "
                  "cs=1000/200/200/349/99999 cpu1=99999/99999/99999")
        self.assertEqual(len(report) + 2, 182)  # newline and C terminator
        (self.root / "cmutune-radio").write_text(report + "\n")
        self.advance(1.6)
        try:
            self.logged("ap_start bds=", STALL_SECONDS)
        except AssertionError:
            self.advance(3.9)
            (self.ap / "blm").touch()
            self.advance(1)
            self.logged("ap_start bds=")
            self.fail(f"untagged selector waited for BLM: AP start +{self.ap_start_ms()} ms")
        print(f"selector at +2100 ms, AP start +{self.ap_start_ms()} ms, BLM absent", flush=True)
        self.assertLessEqual(self.ap_start_ms(), 2100)

    def test_radio_no_selector_uses_stock_wifi_completion(self):
        self.use_clock(stepped=True)
        (self.ap / "blm").unlink()
        (self.ap / "start_wifi_ready").unlink()
        self.start(ready=False)
        self.addCleanup(self.resume_wall_clock)
        self.advance(2)
        self.assertEqual(self.arms(), [])
        (self.ap / "start_wifi_ready").touch()
        self.advance(2)
        self.logged("ap_start bds=")
        self.assertNotIn("radio_arm_selector_timeout", self.log())

    def test_radio_accepts_transient_stock_wifi_completion(self):
        self.use_clock(stepped=True)
        (self.ap / "blm").unlink()
        marker = self.ap / "start_wifi_ready"
        marker.unlink()
        late = self.root / "late-shim"
        self.env["WAA_DIR"] = str(late)
        self.start(ready=False)
        self.addCleanup(self.resume_wall_clock)
        self.assertEqual(self.arms(), [])
        # The stock service manager can remove the flag before the
        # coordinator sees the event. Queue both operations while it is stopped.
        self.daemon.send_signal(signal.SIGSTOP)
        try:
            wait_for(lambda: os.waitid(os.P_PID, self.daemon.pid, os.WSTOPPED | os.WNOHANG | os.WNOWAIT))
            marker.touch()
            marker.unlink()
            late.symlink_to(self.shim.path, target_is_directory=True)
        finally:
            self.daemon.send_signal(signal.SIGCONT)
        self.logged("ap_start bds=")

    def test_radio_no_selector_or_markers_has_deadline(self):
        self.use_clock(stepped=True)
        (self.ap / "blm").unlink()
        (self.ap / "start_wifi_ready").unlink()
        self.start(ready=False)
        self.addCleanup(self.resume_wall_clock)
        self.advance(59)
        self.assertEqual(self.arms(), [])
        self.advance(2)
        self.logged("radio_arm_selector_timeout", STALL_SECONDS)
        self.logged("ap_start bds=")
        self.advance(120)
        self.assertEqual(self.log().count("radio_arm_selector_timeout"), 1)

    def check_old_trial(self, name, decision="-"):
        # Model the predecessor's pending checkpoint, request and named drops.
        # Even if those files outlive INSTALL, the daemon must never consult them.
        self.legacy_trial(name, decision)
        (self.root / "cmutune-radio").write_text("radio_pick driver=diag reason=armed out=1 fw=stock\n")
        prior = (self.state / "radio-arm").read_bytes()
        want = self.root / "radio/want"
        want.unlink()  # the selector INSTALL clears it before restart
        boot = self.root / "boot-for-upgrade"
        self.env["WAA_TEST_BOOT_ID"] = str(boot)
        for ignition in (1, 2):
            boot.write_text(f"00000000-0000-4000-8000-{ignition:012d}\n")
            if ignition == 2:
                self.shim.restart("next-ignition")
            self.start(bus=ignition == 1)
            wait_for(lambda: len(self.arms()) == ignition)
            self.assertEqual((self.arms()[-1], self.channels()[-1]), ("a", "6"))
            self.stop_daemon()
            self.assertFalse(want.exists(), "retired comparison published a new request")
            self.assertEqual((self.state / "radio-arm").read_bytes(), prior)
            self.assertNotRegex(self.log(), r" radio_(?:trial|verdict|arm_retired) ")

    def test_mid_trial_upgrade_stays_old(self):
        self.check_old_trial("n3")

    def test_selected_n3_upgrade_stays_old(self):
        self.check_old_trial("n3", "n3")

    def test_selected_n4_with_retired_n3_upgrade_stays_old(self):
        self.check_old_trial("n4", "n4")

    def test_parked_upgrade_stays_old(self):
        self.check_old_trial("n4", "old")

    def idle_sco(self):
        # Stock asound.conf.LHD sets SCO capture to hw:1,0. The ALSA
        # hw_params fixture explicitly supplies idle coverage for scoring.
        sco = self.proc.parent / "asound/card1/pcm0c/sub0/hw_params"
        sco.parent.mkdir(parents=True)
        # Linux v3.0 card list format and the stock wl1285q module's card name.
        (self.proc.parent / "asound/cards").write_text(
            " 1 [wl1285qaudio   ]: wl1285q_audio - wl1285q-audio\n")
        sco.write_text("closed\n")
        return sco

    def test_active_resets_and_quiet_link_stays_serviced(self):
        self.start()
        master, link = self.connect()
        link.expect(1, 4)
        link.send(phone.frame(8))
        link.expect(9, 2)
        os.close(master)
        self.logged("finish reason=pty-drop failures=1")
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.bca_cmd(f"signal 16 3 7 100 {os.ttyname(slave)}")
        link = phone.Link(master)
        tcp = self.happy(link)
        os.close(slave)  # the daemon is now the only slave fd owner
        wait_for(lambda: " 0 0 " in (self.state / "state").read_text())
        tcp.close()
        self.logged("finish reason=disconnected")
        link.quiet(0.3)
        # A kept but unread slave would fill the PTY and block these writes.
        os.set_blocking(master, False)
        sent = 0
        deadline = time.monotonic() + 3
        while sent < 131072 and time.monotonic() < deadline:
            if select.select([], [master], [], 0.1)[1]:
                try:
                    sent += os.write(master, b"x" * 4096)
                except BlockingIOError:
                    pass
        self.assertGreaterEqual(sent, 131072)
        link.quiet(0.2)
        self.assertIn("signals=", self.log())
        self.assertEqual(self.log().count("bca_signal_seen"), 1)
        self.assertRegex(self.log(), r"starting_to_active_ms=\d+")
        self.assertIn("sample=active", self.log())
        self.assertIn("sample=end", self.log())

    def test_memory_guards_and_hold(self):
        self.use_clock()
        self.memory(150 * 1024 - 1)
        self.start(ready=False)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        self.logged("memory_block decision=ap free_buf_cache_kib=153599")
        self.assertNotIn("up", (self.ap / "calls").read_text().splitlines())
        self.memory(150 * 1024)
        self.advance(5)
        self.logged("ap_start bds=")
        self.memory(150 * 1024 - 1)
        (self.ap / "ready").touch()
        self.logged("memory_block decision=arm free_buf_cache_kib=153599")
        self.assertFalse(self.shim.lines)
        self.assertFalse(self.shim.listens)
        self.assertNotIn("status", (self.ap / "calls").read_text().splitlines())
        self.memory(150 * 1024)
        # A delayed admission can resume on the held dial.
        self.advance(5)
        wait_for(lambda: self.shim.lines)
        self.happy(link)
        self.memory(100 * 1024)
        self.shim.save()
        self.advance(5)  # Wait for a completed health tick at the exact continuation floor.
        link.quiet(.2)
        self.assertNotIn("end", self.shim.lines)
        self.memory(100 * 1024 - 1)
        self.advance(5)
        self.logged("finish reason=low-memory")
        self.logged("shim_end_ack")
        self.assertEqual(self.shim.lines.count("end"), 1)

    def test_missing_memory_holds_link(self):
        self.use_clock()
        meminfo = self.proc.parent / "meminfo"
        meminfo.write_text("MemFree: 460800 kB\nBuffers: 1 kB\nSwapCached: 999999 kB\n")
        self.start(ready=False)
        self.logged("memory_block decision=ap free_buf_cache_kib=-1")
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        meminfo.unlink()
        self.advance(5)
        link.quiet(.2)
        self.assertFalse(self.shim.lines)
        self.assertNotIn("up", (self.ap / "calls").read_text().splitlines())
        self.assertEqual(self.log().count("memory_block decision=ap"), 1)

    def test_no_adapter_holds_dials(self):
        self.env.update(radio_fixture(self.root))
        self.env["WAA_AP"] = str(HERE.parents[1] / "ap/ap.sh")
        (self.root / "result").write_text("-9997")
        # Keep every preflight probe, as in ap/tests/stock.py.
        (self.root / "bin/sleep").symlink_to("/bin/true")
        self.start(ready=False)
        # -9997 is indeterminate while the BLM starts: retried for the 60 s
        # boot grace before the worker gives up (adv1 C8).
        self.logged("ap_retry requires=eligible-dial", 80)
        self.assertIn("int32 -9997 int32 0", self.log())
        for _ in range(2):
            master, link = self.connect()
            try:
                self.expect_hold(link)
                self.logged("ap_retry requires=eligible-dial spaced_ms=30000", 80)   # no stop: retried 30 s later
                link.quiet(0.25)
            finally:
                os.close(master)
            self.hangup()
        self.assertEqual(self.log().count("adapter unavailable"), 2)
        self.assertEqual(self.log().count("hold_write_ms="), 2)
        self.assertEqual(self.log().count("ap_start bds="), 2)
        self.assertFalse(self.shim.lines)

    def test_spent_radio_retry_keeps_retrying(self):
        """Owner 2026-12-05 ("'항상' 무선"): after the boot's one AP retry is
        spent, a further worker failure, also across a daemon restart, no
        longer suspends offers. The AP is retried 30 s and then 60 s apart on
        the held dial, and the offer goes out once the AP comes up."""
        self.use_clock()
        stop = self.ap / "stop"
        ups = lambda: (self.ap / "calls").read_text().splitlines().count("up")
        self.start(ready=False)
        self.logged("ap_start bds=")
        stop.touch()                                            # failure 1: the retry stays
        self.logged("ap_retry requires=eligible-dial remaining=1")
        wait_for(lambda: not stop.exists())
        self.stop_daemon()                                      # a daemon restart in the same boot
        registrations = self.log().count("bca_ready")
        self.start(bus=False, ready=False)
        wait_for(lambda: self.log().count("bca_ready") > registrations)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.expect_hold(link)
        wait_for(lambda: ups() == 2)                            # the retry, spent
        self.logged("ap_retry remaining=0")
        stop.touch()                                            # failure 2
        self.logged("spaced_ms=30000")
        wait_for(lambda: not stop.exists())
        self.advance(31)
        wait_for(lambda: ups() == 3)
        stop.touch()                                            # failure 3
        self.logged("spaced_ms=60000")
        wait_for(lambda: not stop.exists())
        self.stop_daemon()                                      # restart with the retry spent
        registrations = self.log().count("bca_ready")
        (self.ap / "ready-on-up").touch()                       # the stock network is ready now
        self.start(bus=False, ready=False)
        wait_for(lambda: self.log().count("bca_ready") > registrations)
        m, l = self.connect()
        self.addCleanup(os.close, m)
        wait_for(lambda: ups() == 4)
        self.expect_start(l, 10)
        self.assertNotIn("offers_stopped", self.log())
        self.assertFalse(os.path.lexists(self.state / "disable-next-start"))

    def test_wired_and_wireless_resource_deltas(self):
        self.use_clock(stepped=True)
        synced = self.root / "log-sync-size"
        self.env["WAA_TEST_LOG_SYNC"] = str(synced)
        proc = self.proc.parent
        (proc / "loadavg").write_text("0.11 0.22 0.33 2/10 1234\n")
        self.memory(450 * 1024)
        service = proc / "456"
        service.mkdir()

        def counters(n):
            (proc / "stat").write_text(
                "".join(
                    f"{cpu} {n} 0 10 100 15 0 {n} 0 0 0\n" for cpu in ("cpu", "cpu0")
                )
            )
            fields = ["S"] + ["0"] * 19
            fields[11:13] = [str(2 * n), str(n)]
            fields[19] = "499"
            (service / "stat").write_text(f"456 (aap_service) {' '.join(fields)}\n")

        counters(10)
        stats = self.root / "wlan0/statistics"
        stats.mkdir(parents=True)
        self.env["WAA_WLAN_SYS"] = str(stats.parent)
        for name, value in (("rx_bytes", 5000000000), ("rx_packets", 72), ("rx_dropped", 0),
                            ("tx_bytes", 99), ("tx_packets", 18)):
            (stats / name).write_text(f"{value}\n")
        (proc / "net").mkdir()
        (proc / "net/snmp").write_text("Ip: InReceives\nIp: 101\n"
            "Tcp: RetransSegs Mystery OutSegs InSegs\nTcp: 4 99 75 80\n")
        (proc / "interrupts").write_text(
            "     CPU0 CPU1\n 45: 110 43 GIC 78 wl12xx\n 50: 15 4 GIC uSDHC\n"
            " 61: 56 0 GIC fsl-ehci.1\n 90: 1000 3000 GIC eth0\n")
        (service / "status").write_text("VmRSS: 8000 kB\nVmHWM: 8200 kB\n")
        def task(pid, comm, rss, argv=b""):
            entry = proc / str(pid)
            entry.mkdir()
            (entry / "stat").write_text((service / "stat").read_text().replace(
                "456 (aap_service)", f"{pid} ({comm})"))
            (entry / "cmdline").write_bytes(argv)
            (entry / "status").write_text(f"VmRSS: {rss} kB\n")
        launcher = b"\0".join([b"/jci/sm/sm_svclauncher", b"-l", b"jciAAPA",
                                 b"/jci/aapa/blmjciaapa.so", b"0", b"-a", b""])
        task(457, "L_jciAAPA", 7240, launcher)
        task(458, "sm_svclauncher", 6000, launcher.replace(b"blmjciaapa", b"other"))
        task(459, "hostapd", 1800)
        self.start()
        task(self.daemon.pid, "custom-name", 652)
        self.shim.busy = 1
        self.shim.save()
        self.logged("transport=wired sample=active")
        # One memory row of every watched process at the start (comm.pid:rss/hwm, KiB) and the end; a
        # minute row only for a process whose RSS moved 256 KiB or more since its last written value.
        self.logged("memory transport=wired sample=active kib=")
        self.assertIn("aap_service.456:8000/8200", self.log())
        self.assertIn("jciAAPA.457:7240/-1", self.log())
        def minute(tag):
            # The sample header precedes the per-task reads. Keep the fixture
            # counters stable until the daemon finishes measuring this task.
            self.advance(59)
            self.assertNotIn(f"resources{tag} sample=minute", self.log(),
                             "early minute sample")
            self.advance(1)
            # One task row a minute: the sampled tasks' tick deltas (comm:utime/stime), largest first,
            # tasks without ticks left out (n counts all sampled).
            wait_for(lambda: re.search(f"task{tag} n=\\d+ ticks=aap_service:10/5\n", self.log()))
            rows = [int(row.split()[0]) for row in self.log().splitlines()
                    if f"resources{tag} sample=" in row]
            length = int(synced.read_text()) if synced.exists() else 0
            durable = (self.state / "daemon.log").read_bytes()[:length].decode()
            self.assertIn(f"resources{tag} sample=minute", durable)
            last_sample_row = next(row for row in reversed(self.log().splitlines())
                                   if f" task{tag} " in row)
            self.assertIn(last_sample_row + "\n", durable)
            self.assertEqual(len(rows), 2)
            self.assertEqual(rows[1] - rows[0], 60000)
        counters(15)
        minute(" transport=wired")
        counters(20)
        self.shim.busy = 0
        self.shim.save()
        self.logged("transport=wired sample=end")
        snap = self.state / "volatile.snap"
        before = snap.stat().st_ino if snap.exists() else None
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("resources sample=active")
        self.logged("memory sample=active kib=")
        (service / "status").write_text("VmRSS: 8400 kB\nVmHWM: 8600 kB\n")
        (self.shim.path / "log").write_text("123 state active\n")
        counters(25)
        time.sleep(0.2)
        self.assertEqual(snap.stat().st_ino if snap.exists() else None, before)
        minute("")
        self.assertIn("memory rss_kib=aap_service.456:8400\n", self.log())
        self.assertNotIn("memory transport=wired rss_kib=", self.log())
        # The wired session has ended. The wireless session is still in its first IRQ window.
        self.assertRegex(self.log(), r"irq transport=wired elapsed_ms=\d+ d=-\n")
        self.assertNotIn("irq elapsed_ms=", self.log())
        wait_for(lambda: "123 state active" in snap.read_text())
        counters(30)
        (proc / "net/snmp").write_text("Tcp: InSegs OutSegs\nTcp: 120 121\n")
        (proc / "interrupts").unlink()
        # An end within 10 s of the minute sample writes no counter detail again: this one comes later.
        self.advance(10)
        tcp.close()
        self.logged("finish reason=disconnected")
        self.assertIn("tcp in_segs=120 out_segs=121 retrans_segs=-1", self.log())
        for tag in ("", " transport=wired"):
            self.assertIn(
                f"resources{tag} sample=end load=0.11,0.22,0.33 free_buf_cache_kib=460800",
                self.log(),
            )
            # One cpu row: each CPU line's delta (user,nice,system,idle,iowait,irq,softirq,steal).
            self.assertRegex(self.log(), f"cpu{tag} elapsed_ms=\\d+ cpu=5,0,0,0,0,0,5,0 "
                                         "cpu0=5,0,0,0,0,0,5,0\n")
            self.assertRegex(self.log(), f"task{tag} n=4 ticks=aap_service:10/5\n")
            rss = "8000/8200" if tag else "8400/8600"
            end = next(row for row in self.log().splitlines()
                       if f"memory{tag} sample=end kib=" in row)
            for entry in (f"aap_service.456:{rss}", "hostapd.459:1800/-1", f"waa-daemon.{self.daemon.pid}:652/-1"):
                self.assertIn(entry, end.split("kib=")[1].split(","))

            for expected in (
                "wlan%s rx_bytes=5000000000 rx_packets=72 rx_drops=0 tx_bytes=99 tx_packets=18 tx_drops=-1",
                "tcp%s in_segs=80 out_segs=75 retrans_segs=4",
                "irq%s irq=45 count=153", "irq%s irq=50 count=19",
                "irq%s irq=61 count=56",
            ):
                self.assertIn(expected % tag, self.log())
            self.assertNotIn(f"irq{tag} irq=90", self.log())
            self.assertNotIn("pid=458", self.log())
        self.assertIn("tcp in_segs=120 out_segs=121 retrans_segs=-1", self.log())

    def radio_session_fixture(self, debugfs=True):
        """What the car offers a wireless session to measure (perf-20261122)."""
        proc = self.proc.parent
        (proc / "loadavg").write_text("0.11 0.22 0.33 2/10 1234\n")
        (proc / "net").mkdir()
        # Kernel 3.0 /proc/net/netstat layout: header row, value row; no TCPBacklogDrop here.
        self.netstat = lambda ofo, dack, fr: (proc / "net/netstat").write_text(
            "TcpExt: SyncookiesSent PruneCalled DelayedACKs TCPTimeouts TCPFastRetrans TCPOFOQueue\n"
            f"TcpExt: 0 0 {dack} 1 {fr} {ofo}\nIpExt: InNoRoutes\nIpExt: 0\n")
        self.netstat(10, 100, 2)
        # The receiver's connection (local 192.168.53.1:5288, the phone .100), a
        # listener and another port; the queue fields are hex, as the kernel prints them.
        # Per second the receive queue comes from inet_diag (built into the car's
        # kernel, modules.builtin), one exact lookup of the connection found once in
        # /proc/net/tcp: a 3.0 read of that file walks the whole established hash
        # (131072 buckets, kernel-log.txt of cmu-20261123-f7c4), and doing it each
        # second cost the daemon ~690 ticks a minute on the car (daemon.log task rows).
        # The preload answers the exact lookup for this address pair with the queue
        # from the "diag" file; any other pair gets ENOENT.
        diag = self.root / "diag"
        self.env.update(WAA_TEST_DIAG=str(diag), WAA_TEST_OPENS=str(self.root / "opens"))
        self.tcp = lambda rxq: (diag.write_text(f"192.168.53.1 5288 192.168.53.100 50000 {rxq}\n"), (proc / "net/tcp").write_text(
            "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
            "   0: 0135A8C0:14A8 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 7 1\n"
            f"   1: 0135A8C0:14A8 6435A8C0:C350 01 00000000:{rxq:08X} 00:00000000 00000000     0        0 8 1\n"
            "   2: 0100007F:0035 0100007F:D431 01 00000000:00FFFFFF 00:00000000 00000000     0        0 9 1\n"))
        self.tcp(0)
        # TCP_INFO of that connection: ms since the phone's last data, the RTO count, ms since its last ACK
        self.tcp_info = lambda quiet, retrans, ack: diag.write_text(
            f"192.168.53.1 5288 192.168.53.100 50000 0 {quiet} {retrans} {ack}\n")
        (proc / "interrupts").write_text(
            "     CPU0 CPU1\n 45: 110 43 GIC 78 wl12xx\n 33: 600 0 GIC  VPU_CODEC_IRQ\n")
        wlan = self.root / "wlan0"
        (wlan / "statistics").mkdir(parents=True)
        self.env["WAA_WLAN_SYS"] = str(wlan)
        self.rx = lambda n: (wlan / "statistics/rx_bytes").write_text(f"{n}\n")
        self.rx(1000)
        phy = self.root / "phy0"
        (phy / "device").mkdir(parents=True)
        (phy / "device/bt_coex_state").write_text("1\n")
        (wlan / "phy80211").symlink_to(phy)
        dbg = self.root / "debug"
        state = dbg / "ieee80211/phy0/wl12xx/driver_state"
        state.parent.mkdir(parents=True)
        # wl12xx debugfs.c DRIVER_STATE_PRINT* ("name = value"); an ssid-like
        # line stands for what the file must never pass on. "flags = 0x%lx"
        # is wl->flags (the stock wl12xx.ko's driver_state_read loads wl+0x50
        # for that string, .text 0x15fd8); its bit 11 is set and cleared by
        # wl1271_event_handle on the firmware's soft-gemini sense event
        # (vector bit 22, .text 0xbd2c-0xbd5c: _set_bit/_clear_bit(11, wl+0x50)):
        # the firmware senses Bluetooth activity.
        self.driver_state = lambda ps, flags=0: state.write_text(
            "tx_blocks_available = 120\ntx_queue_count[0] = 1\ntx_queue_count[1] = 0\n"
            f"tx_queue_count[2] = 2\ntx_queue_count[3] = 0\ntx_results_count = 7\nflags = 0x{flags:x}\n"
            f"ap_fw_ps_map = 0x{ps:x}\nap_ps_map = 0x0\nssid = FIXTURE-NETWORK-NAME\n")
        self.driver_state(8)
        sta = dbg / "ieee80211/phy0/netdev:wlan0/stations/7a:11:22:33:44:55"
        sta.mkdir(parents=True)
        # mac80211 debugfs_sta.c (3.0): one flag a line; ht_capa; agg_status per TID.
        (sta / "flags").write_text("AUTH\nASSOC\nAUTHORIZED\nWME\n")
        # debugfs_sta.c (3.0, the stock mac80211.ko lists "last_signal" among the station files):
        # the last received frame's signal, "%d\n" dBm.
        (sta / "last_signal").write_text("-83\n")
        # debugfs_sta.c (3.0) counters, the stock mac80211.ko's file names (the car's iw prints none of them)
        self.sta_counters = lambda *v: [(sta / n).write_text(f"{x}\n") for n, x in zip(
            ("tx_retry_count", "tx_retry_failed", "rx_duplicates", "rx_dropped", "tx_filtered"), v)]
        self.sta_counters(100, 10, 5, 0, 7)
        (sta / "ht_capa").write_text("ht supported\ncap: 0x016e\n\tRX HT20 SGI\n"
                                     "ampdu factor/density: 3/5\nMCS mask: ff 00\nMCS rx highest: 0\n")
        (sta / "agg_status").write_text(
            "next dialog_token: 0x02\nTID\t\tRX active\tDTKN\tSSN\t\tTX\tDTKN\tpending\n" +
            "".join(f"{t:02d}\t\t{int(t == 0)}\t0x01\t0x123\t\t{int(t == 6)}\t0x00\t000\n" for t in range(16)))
        self.env["WAA_DEBUGFS"] = str(dbg)
        if debugfs:
            (proc / "mounts").write_text(f"rootfs / rootfs rw 0 0\nnone {dbg} debugfs rw 0 0\n")
        bin = self.root / "bin"
        bin.mkdir()
        for name in ("busybox", "iw", "hostapd_cli", "ping"):
            (bin / name).symlink_to(HERE.parents[1] / "ap/tests/fake-command.py")
        self.env.update(FIXTURE=str(self.root), PATH=f"{bin}:" + os.environ["PATH"])
        # With FIXTURE set the address fixture is the radio's; this AP is ap.py's.
        (self.root / "address").symlink_to(self.ap / "address")
        # ap.py models the associated station without launching the hostapd process.
        (self.root / "hostapd-state").write_text("ENABLED\n")
        (self.root / "station-list").write_text("7a:11:22:33:44:55\n")

    def wait_for_radio_probe(self, last_row="radio_coex "):
        # The complete low-priority child output is read together at EOF.
        # Its own 50 s alarm bounds a hung helper. Wait for the final row,
        # then judge the complete batch, including earlier station rows.
        start = time.monotonic()
        self.logged(last_row, timeout=STALL_SECONDS)
        print(f"radio probe drained in {time.monotonic() - start:.3f} s", flush=True)

    def test_old_radio_keeps_session_measurements(self):
        self.use_clock(stepped=True)
        self.radio_session_fixture()
        self.diagnostic_radio()
        self.idle_sco()
        (self.root / "cmutune-radio").write_text("radio_pick driver=diag reason=armed out=1 fw=stock\n")
        _, state = self.aac_state()
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.addCleanup(tcp.close)
        self.logged("resources sample=active")
        self.logged("hfp_source exists=1 readable=1 first=closed")
        self.logged("radio_assoc flags=")
        self.bca_cmd("signal 6 3 7 100 -")
        self.logged("bca service=6 status=3")
        self.write_video(state.parent, 1, 0, 1, 30)
        start = int(re.search(r"(?m)^(\d+) resources sample=active", self.log())[1])
        (state.parent / "gaps").write_text(
            f"gaps=1 pid=4242 rseq=1\n1 {start} {start+1000} 1000 1 1 0 100 0 1 0 -\n")
        self.advance(1)
        self.advance(60)
        self.logged("wlfw fx=")
        self.wait_for_radio_probe()
        self.logged("radio_coex bt_coex_state=")
        # gaps.c: completed record first visible at disconnect. The old
        # 132-byte driver node is still identifiable until link_end clears it.
        (state.parent / "gaps").write_text(
            f"gaps=1 pid=4242 rseq=2\n2 {start+1000} {start+2000} 1000 0 0 0 200 0 1 0 - q=0/0/0 z=1,500/320\n")
        tcp.close()
        self.logged("finish reason=disconnected")
        self.logged("fwgate n=")
        for _ in range(60):
            if " music_air " in self.log():
                break
            self.advance(.05)
        log = self.log()
        self.assertIn(f" music_air n=1 at={start+1500} ms=320 end=zero history=n/a why=legacy-132", log)
        self.assertEqual(log.count(" agap r=2 "), 1)
        self.assertRegex(log, r" link kbps=[^\n]* hfp=")
        self.assertIn(" agap r=1 ", log)
        self.assertIn(" video_session transport=wireless sid=1 ended=0 starts=1 frames=30/30", log)
        self.assertNotRegex(log, r" radio_(?:arm|trial|verdict)\b")
        self.assertFalse((self.state / "radio-arm").exists())
        self.assertFalse((self.root / "radio/want").exists())

    def road_radio_rows(self):
        """Supply the storage budget with rows from the real BCA and radio probe."""
        self.use_clock(stepped=True)
        self.radio_session_fixture()
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.addCleanup(self.happy(link).close)
        self.logged("resources sample=active")
        self.bca_cmd("signal 6 3 7 100 -")
        self.logged("bca service=6 status=3")
        self.advance(60)
        self.wait_for_radio_probe()
        self.logged("radio sta=1 ")
        self.logged("radio_ap state=ENABLED ")
        self.logged("radio_phy bands=1 ")
        self.logged("radio_sta li=10 ")
        self.logged("radio_coex bt_coex_state=1")
        self.logged("ap_snapshot ")
        Path(os.environ["WAA_ROAD_RADIO_ROWS"]).write_text(self.log())

    def stack_library(self, library, base=0x40a00000):
        """The stock stack process as the reader of the voice link finds it (calllink.c): the library's
        first mapping in the process's maps and a sparse memory file with an ELF header at that address."""
        (self.proc / "maps").write_text(
            "00008000-00064000 r-xp 00000000 b3:01 1337       /jci/bds/bds\n"
            f"{base:08x}-{base + 0x1c8000:08x} r-xp 00000000 b3:01 4242       {library}\n"
            f"{base + 0x1c8000:08x}-{base + 0x58e000:08x} rw-p 001c8000 b3:01 4242       {library}\n")
        context = base + 0x214ba8
        def poke(at, data):
            with (self.proc / "mem").open("r+b" if (self.proc / "mem").exists() else "w+b") as f:
                f.seek(context + at)
                f.write(data)
        with (self.proc / "mem").open("w+b") as f:
            f.seek(base)
            f.write(b"\x7fELF")
        poke(0x2ec + 7 * 0x230, b"\0")
        return poke, context

    def wireless_seconds(self):
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.addCleanup(self.happy(link).close)
        self.logged("resources sample=active")

    def test_call_link_refuses_another_library(self):
        """The voice-link row (calllink.c) on the wireless second, with the stack's pid of the boot record:
        a library that is not the pinned stock one is never read: one n/a row for the stack process."""
        self.use_clock(stepped=True)
        library = self.root / "other/libbluego.so"
        library.parent.mkdir()
        library.write_bytes(b"another build of the stack")
        poke, _ = self.stack_library(library)
        poke(0x274 + 0x14, b"\x03")
        self.wireless_seconds()
        for _ in range(20):  # the hash is computed by a helper process
            self.advance(1)
            if " call_link " in self.log():
                break
            time.sleep(0.1)
        self.logged("call_link n/a why=hash\n")
        for _ in range(4):
            self.advance(1)
        self.assertEqual(self.log().count(" call_link "), 1, self.log())

    def test_call_link_rows_of_a_call(self):
        """With the stock library (the stock root of the ARM run or MX5DR_STOCK_ROOT): the daemon accepts it
        by the pinned hash and writes the link the stack holds: idle, connected with its tuple, idle again."""
        roots = [Path(root) for flag, root in zip(DAEMON, DAEMON[1:]) if flag == "-L"]
        roots.append(Path(os.environ.get("MX5DR_STOCK_ROOT", "/nonexistent")))
        library = next((r / "jci/lib/libbluego.so" for r in roots if (r / "jci/lib/libbluego.so").exists()), None)
        if not library:
            self.skipTest("SKIP the stock libbluego.so is not on this machine (MX5DR_STOCK_ROOT)")
        self.use_clock(stepped=True)
        poke, context = self.stack_library(library)
        self.wireless_seconds()
        for _ in range(60):
            self.advance(1)
            if " call_link " in self.log():
                break
            time.sleep(0.2)
        self.logged("call_link st=0\n")
        entry = context + 0x2ec + 2 * 0x230
        poke(0x2ec + 2 * 0x230 + 0x1a, bytes([0, 0]))                          # role, mode
        poke(0x274 + 0x16, struct.pack("<HI", 0x0141, entry) + b"\x02")        # handle, entry, eSCO
        poke(0x274 + 0x2c, struct.pack("<HHBxH", 12, 0x60, 2, 0x038d))         # latency, voice, effort, packets
        poke(0x274 + 0x68, bytes([12, 4]))                                    # interval, window
        poke(0x274 + 0x14, b"\x03")
        self.advance(1)
        self.assertEqual(self.log().count(" call_link "), 1, "one look is not journaled")
        self.advance(1)
        self.logged("call_link st=3 lt=2 ti=12 w=4 lat=12 eff=2 pk=038d role=0 mode=0\n")
        for _ in range(5):
            self.advance(1)
        poke(0x274 + 0x14, b"\x00")
        self.advance(1)
        self.advance(1)
        self.logged("call_link st=0\n")
        self.assertEqual([row.split(" ", 1)[1] for row in self.log().splitlines() if " call_link " in row],
                         ["call_link st=0", "call_link st=3 lt=2 ti=12 w=4 lat=12 eff=2 pk=038d role=0 mode=0",
                          "call_link st=0"])

    def test_bthf_call_status_signal_rows_and_privacy(self):
        """The HMI bus CallStatus signal updates call state and logs only the three integers; the two call
        number arrays are never copied or logged."""
        self.use_clock(stepped=True)
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        self.addCleanup(self.happy(link).close)
        self.logged("resources sample=active")
        self.bca_cmd("bthf 0 0 0")
        self.logged("bthf_call state=0 c1=0 c2=0")
        self.bca_cmd("bthf 2 1 0")
        self.logged("bthf_call state=2 c1=1 c2=0")
        self.assertNotIn("SECRET-CALL", self.log())

    def test_wireless_link_rows(self):
        # The car session of 2026-11-22 ran at ~10 fps and its log could not
        # tell a link ceiling from a latency-bound sender or a slow reader.
        self.use_clock(stepped=True)
        self.radio_session_fixture()
        # NA LHD asound.conf maps narrowband and wideband SCO to hw:1,0.
        # The stock kernel's PCM hw_params first line changes on open.
        sco = self.idle_sco()
        self.driver_state(8, 0x80a)  # first sample can be queued at activation
        samples = self.root / "driver-samples"
        samples.touch()
        self.env["WAA_TEST_DRIVER_SAMPLES"] = str(samples)
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("resources sample=active")
        self.logged("hfp_source exists=1 readable=1 first=closed card=ok\n")
        wait_for(lambda: samples.read_text().count("\n") == 1)
        # Once per association, from debugfs: values only, never the address.
        self.logged("radio_assoc flags=AUTH,ASSOC,AUTHORIZED,WME ht=1 htcap=0x016e ampdu=3/5 rxba=0 txba=6")
        # The stock Bluetooth manager's service states (BCA signals): music and
        # messages connected (3), phone book disconnected (0); hands-free as the
        # daemon's activation query found it (3).
        for service, status in ((2, 3), (4, 0), (6, 3)):
            self.bca_cmd(f"signal {service} {status} 7 100 -")
        self.logged("bca service=6 status=3")
        # What the sampler opens: wlan0's rx_bytes each second, the interrupt counts at each power-save
        # sample (one a step of this stepped clock; the map and its freshness), last_signal
        # every 10 s, and the HFP PCM's first line each second. The session opened /proc/net/tcp once to find the
        # connection. driver_state is not among them: the session's worker reads it (fwread.c: a read the
        # driver holds under its mutex never stops the loop), its samples are the ps2= below.
        opens = self.root / "opens"
        sources = (str(self.proc.parent), str(self.root / "wlan0"), str(self.root / "debug"))
        sampled = lambda: [p for p in opens.read_text().splitlines() if p.startswith(sources)]
        self.assertEqual(sum(p.endswith("/net/tcp") for p in sampled()), 1, sampled())
        self.assertEqual(sum(p.endswith("/asound/cards") for p in sampled()), 1, sampled())
        before = len(sampled())
        # Per second in memory: 1, 2 and 3 Mbit/s, then a quiet stretch. Bit 11
        # of the driver's flags (Bluetooth sensed) in the first second only;
        # the second has every other bit of the word. driver_state is read in the
        # first second and again at the minute (10 s later or more): two samples.
        for second, (rx, rxq, ps, flags) in enumerate(((126000, 0x100, 8, 0x80a), (376000, 0x300, 0, 0xf7ff),
                                                       (751000, 0x200, 8, 0)), 1):
            sco.write_text("access: MMAP_INTERLEAVED\n" if second == 2 else "closed\n")
            self.rx(rx)
            self.tcp(rxq)
            self.driver_state(ps, flags)
            self.advance(1)
            wait_for(lambda: samples.read_text().count("\n") == second + 1)
            self.assertNotIn("link kbps=", self.log(), "per-second values written before the minute")
        per_second = sampled()[before:]
        self.assertEqual(sorted(p.rsplit("/", 1)[1] for p in per_second),
                         ["hw_params"] * 3 + ["interrupts"] * 3 + ["last_signal"] + ["maps"] +
                         ["rx_bytes"] * 3 + ["rx_packets"] * 3 + ["stat"] * 3,
                         per_second)  # H9: one /proc/stat read per active second
        # (rx_packets: the session-start window's station sample, one a step of this clock, open for 60 s from
        # the accept; this fixture's station has no other counter; re-checked after the window below)
        # "maps": the voice-link reader looks for the stack's library once per stack process (calllink.c). This
        # fixture's stack has none mapped: one n/a row, and the stack's memory is never opened.
        self.assertEqual(self.log().count(" call_link "), 1)
        self.assertIn(" call_link n/a why=map\n", self.log())
        self.assertFalse(any(p.endswith("/mem") for p in sampled()), sampled())
        # The receive aggregation agreement can start after the association row
        # (car, 2026-11-23: rxba=0 read 11 s before the first video frame): it is
        # read again once a minute and written when it changed.
        agg = self.root / "debug/ieee80211/phy0/netdev:wlan0/stations/7a:11:22:33:44:55/agg_status"
        agg.write_text(agg.read_text().replace("06\t\t0\t0x01", "06\t\t1\t0x01"))
        # The signal with the driver_state samples (every 10 s): one frame's -83 dBm then -40
        # (car, 2026-11-23: the minute's only sample read -83 during video, -40 after it).
        (agg.parent / "last_signal").write_text("-40\n")
        self.sta_counters(160, 13, 8, 0, 9)
        self.tcp(0)
        self.netstat(13, 160, 3)
        (self.proc.parent / "interrupts").write_text(
            "     CPU0 CPU1\n 45: 110 43 GIC 78 wl12xx\n 33: 2400 0 GIC  VPU_CODEC_IRQ\n")
        self.advance(57)
        # cpu_ms: the daemon's own user+system CPU in the minute (getrusage), so its cost is never unseen.
        # The first power-save read is queued at activation. Its result and
        # the next three are consumed on later wakes. Three have the bit set.
        self.logged("link kbps=3000/2000/1000 rxq=768/384 ps=2/2 txq=3/3 bt=1/2 sig=-83/-61/-40/2 n=4 stall=0/0/0 "
                    "sto=0/0 "
                    "ps2=3/4/1/0/0 hfp=1 ofo=3 dack=60 "
                    "to=0 fr=1 prune=0 "
                    "bca=1.3,2.3,4.0,6.3,16.3 sta=60/3/3/0/2 cpu_ms=")
        self.assertRegex(self.log(), r"\n\d+ link kbps=3000/\S+ .* bca=\S+ sta=\S+ cpu_ms=\d+\n")
        # this driver has no fw-statistics files: the chip statistics row says so, the session goes on
        self.logged("wlfw fx=-/-/-/-/- rd=0/0\n")
        self.assertEqual(sum(p.endswith("/net/tcp") for p in sampled()), 1, sampled())
        self.assertEqual(sum(p.endswith("/asound/cards") for p in sampled()), 1, sampled())
        self.assertIn("irq irq=33 count=600 name=GIC  VPU_CODEC_IRQ\n", self.log())
        self.assertNotIn("irq elapsed_ms=", self.log())
        self.logged("radio_assoc flags=AUTH,ASSOC,AUTHORIZED,WME ht=1 htcap=0x016e ampdu=3/5 rxba=0,6 txba=6")
        # Every phase's resources row carries the daemon's own CPU since its start.
        # ... the log writer's stalls since the previous resources row (logw=<n over 50 ms>/<longest ms>) and
        # the SoC temperature where a thermal zone is readable (this host's own, if it has one).
        self.assertRegex(self.log(), r"resources sample=minute .* self_ms=\d+ logw=\d+/\d+"
                                     r"( temp_c=-?\d+ temp_ms=\d+)?\n")
        # The spawned probe (station dump, the channel's noise, round trip, once
        # per AP start the hostapd HT state, the phy and the coexistence switch) after the minute.
        self.wait_for_radio_probe()
        self.logged("radio sta=1 sig=-45 txr=65.0 ina=304 mcs=7 sgi=1 noise=-92 rtt=1.234/62.345/203.456 rx=3/3\n")
        self.logged("radio_ap state=ENABLED olbc=0 num_sta_ht_no_gf=1 num_sta_no_ht=0 num_sta_ht_20_mhz=1 "
                    "olbc_ht=0 ht_op_mode=0x4 channel=6 secondary_channel=0 ieee80211n=1 "
                    "beacon_int=100 dtim_period=2 num_sta=1\n")
        self.logged("radio_phy bands=1 htcap=0x130 gf=1 sgi20=1 stbc=1 ampdu=8191 mcs=0-7 chans=14/14\n")
        self.logged("radio_coex bt_coex_state=1\n")
        # Once per association, from hostapd's STA answer: the listen interval, the capability word, the AID and
        # the flags (U-APSD/QoS needs WMM); never the address, the rates or the counters
        self.logged("radio_sta li=10 cap=0x431 aid=1 flags=AUTH,ASSOC,AUTHORIZED,SHORT_PREAMBLE,WMM\n")
        # The session-start window (daemon/swin.c) closed at 60 s from the accept; its rows go one every 50 ms of
        # this clock. Read again from there: the seconds after it open none of its station counters.
        for _ in range(100):
            if " swin_end " in self.log():
                break
            self.advance(.05)
        self.assertEqual(self.log().count(" swin_end "), 1)
        before = len(sampled())
        self.advance(1)
        self.advance(1)
        window = ("rx_packets", "rx_duplicates", "tx_retry_count", "tx_retry_failed", "tcp")
        self.assertEqual([p for p in sampled()[before:] if p.rsplit("/", 1)[1] in window], [], sampled()[before:])
        # A command that fails says n/a once and is not run again this session.
        (self.root / "station-dump-fails").touch()
        (self.root / "survey-fails").touch()
        (self.root / "ping-fails").touch()
        sco.unlink()
        self.advance(60)
        self.wait_for_radio_probe("radio sta=n/a noise=n/a rtt=n/a\n")
        calls = (self.root / "calls").read_text()
        sco.write_text("closed\n")
        self.advance(60)
        wait_for(lambda: self.log().count(" link kbps=") == 3)
        last = [row for row in self.log().splitlines() if " link kbps=" in row][-1]
        self.assertIn(" hfp=- ", last)  # the readable endpoint cannot fill the uncovered minute
        time.sleep(3)  # a third probe would have run by now
        later = (self.root / "calls").read_text()[len(calls):]
        self.assertNotIn("station dump", later)
        self.assertNotIn("survey dump", later)
        self.assertNotIn("ping", later)
        log = self.log()
        for once in ("radio_ap ", "radio_phy ", "radio_coex ", "radio_sta "):
            self.assertEqual(log.count(once), 1, once)
        self.assertEqual(log.count("radio_assoc "), 2)  # the association, then the one change
        for secret in ("7a:11", "FIXTURE-NETWORK-NAME", "192.168.53.100"):
            self.assertNotIn(secret, log)
        tcp.close()
        self.logged("finish reason=disconnected")
        self.assertRegex(self.log(), r"irq elapsed_ms=\d+ d=33:1800\n")
        # who ended it, as the receiver's connection saw it at the end (this fixture's kernel answers no
        # TCP_INFO: the time since the last data is unknown); the end's last 15 s of the per-second ring
        self.assertRegex(self.log(), r"\n\d+ shim_ended reason=disconnected detail=\S+ quiet_ms=-1 tcp=est\n")
        self.assertRegex(self.log(), r"\n\d+ tcp_end why=disconnected at=\d+ secs=\d+ backoff=-+ ")

    def test_a_driver_holding_its_mutex_never_blocks_the_loop(self):
        # wl12xx's driver_state read (2 Hz) takes the driver's mutex, which a recovery holds for seconds; the loop
        # must still run its timers and process the session's end. The fixture's driver_state is a FIFO nobody
        # writes to, opened without O_NONBLOCK (kernel_fixture.c WAA_TEST_BLOCKING): the read waits as long as
        # the test lets it. Its samples are missing, nothing else is.
        self.use_clock(stepped=True)
        self.radio_session_fixture()
        state = self.root / "debug/ieee80211/phy0/wl12xx/driver_state"
        state.unlink()
        os.mkfifo(state, 0o600)
        self.env["WAA_TEST_BLOCKING"] = str(state)
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("resources sample=active")
        self.advance(60)
        self.logged("link kbps=")
        row = next(r for r in self.log().splitlines() if " link kbps=" in r)
        self.assertNotIn(" ps=", row)   # no driver_state sample arrived
        self.assertNotIn(" ps2=", row)
        self.assertIn(" n=", row)       # the per-second samples went on
        tcp.close()
        self.logged("finish reason=disconnected")

    def test_wireless_debugfs_mounted_for_the_session(self):
        mounts = self.root / "mount-calls"
        self.env["WAA_TEST_MOUNT"] = str(mounts)
        self.radio_session_fixture(debugfs=False)
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("radio_assoc flags=AUTH,ASSOC")
        self.assertEqual(mounts.read_text(), f"mount none {self.root / 'debug'} debugfs\n")
        tcp.close()
        self.logged("finish reason=disconnected")
        wait_for(lambda: "umount" in mounts.read_text())
        self.assertEqual(mounts.read_text().splitlines()[1:], [f"umount {self.root / 'debug'}"])
        self.hangup()
        # Already mounted (the stock system or a previous owner): used, never unmounted.
        (self.proc.parent / "mounts").write_text(f"none {self.root / 'debug'} debugfs rw 0 0\n")
        mounts.write_text("")
        master, link = self.connect(9)
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        wait_for(lambda: self.log().count("radio_assoc ") == 2)
        tcp.close()
        wait_for(lambda: self.log().count("finish reason=disconnected") == 2)
        self.assertEqual(mounts.read_text(), "")

    def test_four_reconnects_in_a_minute_keep_every_session_row(self):
        """Reconnects are common in a car: four wireless sessions within a minute (one every 14 s), each with
        its dial, start and end rows. With the 6 KiB burst of v1.6.4 they overran the writer's credit and the
        detail rows yielded (counted on a later row); the first drive (cmu-20261124) lost 70 of them after
        three sessions in two minutes. The 33 KiB burst (the sustained 56 B/s unchanged) keeps every row of
        four. The rows a session is read for (projection_activated, tcp_accepted, the stream and vwin rows,
        shim_ended, finish) are never the ones dropped."""
        self.use_clock(stepped=True)
        self.radio_session_fixture()
        self.start()
        for n in range(1, 5):
            master, link = self.connect(7 + n)
            self.addCleanup(os.close, master)
            tcp = self.happy(link)
            wait_for(lambda: self.log().count("projection_activated ") == n)
            tcp.close()
            wait_for(lambda: self.log().count("finish reason=disconnected") == n)
            self.hangup()
            self.advance(14)
        log = self.log()
        rows = [r.split(" ", 1)[1] for r in log.splitlines()]
        for kind in ("projection_activated ", "tcp_accepted source=starting", "shim_ended ", "stream ", "vwin ",
                     "video_session ", "link ", "resources sample=end", "finish reason=disconnected"):
            self.assertEqual(sum(r.startswith(kind) for r in rows), 4, kind)
        # every AP status call of a dial says how long it took (checklist S3), not only a slow or failed one
        status = [r for r in rows if r.startswith("ap_cmd action=status ")]
        self.assertGreaterEqual(len(status), 4, status)
        self.assertTrue(all(re.fullmatch(r"ap_cmd action=status ms=\d+ rc=0", r) for r in status), status)
        times = [int(r.split()[0]) for r in log.splitlines() if " finish " in r]
        self.assertLess(times[-1] - times[0], 60000)
        # only chatty rows (bca) may have gone, and each loss is counted on a later row
        marks = [i for i, r in enumerate(rows) if r.startswith("log_rate_limited detail=")]
        self.assertTrue(all(any(r.startswith("log_rate_limited dropped=") for r in rows[i:]) for i in marks))
        counted = sum(int(re.search(r" bulk=(\d+)", r)[1]) for r in rows if r.startswith("log_rate_limited dropped="))
        written = sum(r.split()[0] in ("wlan", "tcp", "irq", "memory", "cpu", "task") for r in rows)
        print(f"four reconnects: {len(log)} bytes, detail rows written {written}, counted as dropped {counted}",
              file=sys.stderr)
        self.assertEqual(counted, 0)  # nothing yielded (test_storage's priority tests cover the yielding)
        self.assertNotIn(" log_rate_limited ", log)

    def test_wireless_debugfs_mount_failure(self):
        # A mount that fails: n/a once, no umount, the session goes on.
        mounts = self.root / "mount-calls"
        self.env["WAA_TEST_MOUNT"] = str(mounts)
        Path(str(mounts) + ".fail").touch()
        self.radio_session_fixture(debugfs=False)
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("radio debugfs=n/a errno=1")
        tcp.close()
        self.logged("finish reason=disconnected")
        self.assertFalse(mounts.exists())
        self.assertNotIn("radio_assoc", self.log())

    def test_blocked_first_write(self):
        self.start(ready=False)
        master, slave = os.openpty()
        self.addCleanup(os.close, slave)
        self.addCleanup(os.close, master)
        self.bca_cmd(f"signal 16 3 7 100 {os.ttyname(slave)}")
        self.logged("rfcomm")
        self.expect_hold(phone.Link(master))
        # Kernel output flow control gives every write EAGAIN until resumed.
        # Filling the flip buffers instead would race the line discipline.
        wait_for(lambda: not termios.tcgetattr(slave)[3] & termios.ICANON)
        self.logged("ap_start bds=")
        termios.tcflow(slave, termios.TCOOFF)
        (self.ap / "ready").touch()
        self.logged("shim=armed")
        time.sleep(0.3)
        self.assertNotIn("pty_write_ms=", self.log())
        self.shim.save("idle", "usb-aa-attach", 0x2001)
        self.logged("finish reason=usb-aa-attach")
        self.assertIn(" 0 0 ", (self.state / "state").read_text())

        self.hangup()
        self.shim.hold = True
        master2, slave2 = os.openpty()
        self.addCleanup(os.close, master2)
        self.addCleanup(os.close, slave2)
        self.bca_cmd(f"signal 16 3 7 100 {os.ttyname(slave2)}")
        wait_for(lambda: self.shim.lines.count("arm bca:7 192.168.53.1 5288") == 2)
        termios.tcflow(slave2, termios.TCOOFF)
        self.shim.hold = False
        wait_for(lambda: self.log().count("shim=armed") == 2)
        link = phone.Link(master2)
        link.quiet(0.25)
        resume_ms = time.monotonic_ns() // 1000000
        termios.tcflow(slave2, termios.TCOON)
        link.expect(1, 2)
        self.logged("pty_write_ms=")
        row = next(row for row in self.log().splitlines() if "pty_write_ms=" in row)
        fields = dict(s.split("=", 1) for s in row.split()[1:])
        written = int(fields["pty_write_ms"])
        self.assertGreaterEqual(written, resume_ms)
        self.assertEqual(written - int(fields["bca_observed_ms"]), int(fields["first_frame_ms"]))

    def test_held_offer_timer_starts_at_pty_write(self):
        self.start(ready=False)
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        self.bca_cmd(f"signal 16 3 7 100 {os.ttyname(slave)}")
        link = phone.Link(master)
        self.expect_hold(link)
        self.logged("ap_start bds=")
        termios.tcflow(slave, termios.TCOOFF)
        (self.ap / "ready").touch()
        self.logged("shim=armed")
        link.quiet(9.3)
        self.assertNotIn("pty_write_ms=", self.log())
        termios.tcflow(slave, termios.TCOON)
        self.happy(link)
        self.assertNotIn("finish reason=phone-silent", self.log())

    def test_stopped_offers_keep_connected_pty(self):
        self.start()
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.bca_cmd(f"signal 16 3 7 100 {os.ttyname(slave)}")
        link = phone.Link(master)
        link.expect(1, 4)
        os.close(slave)
        self.shim.pin = "failed"
        self.shim.save()
        self.logged("offers_stopped reason=pin-failed")
        link.quiet(0.5)
        self.hangup()
        self.assertIsNone(self.daemon.poll())

    def test_release_wait_keeps_reading_and_new_dial_recovers_ap(self):
        self.start()
        master, slave = os.openpty()
        self.bca_cmd(f"signal 16 3 7 100 {os.ttyname(slave)}")
        link = phone.Link(master)
        tcp = self.happy(link)
        os.close(slave)
        self.shim.hold = True
        try:
            (self.ap / "ready").unlink()
            (self.ap / "stop").touch()
            wait_for(lambda: "end" in self.shim.lines, 8)
            os.set_blocking(master, False)
            total = 0
            until = time.monotonic() + 2
            while total < 65536 and time.monotonic() < until:
                if select.select([], [master], [], 0.1)[1]:
                    try:
                        total += os.write(master, b"x" * 4096)
                    except BlockingIOError:
                        pass
            self.assertGreaterEqual(total, 65536, self.log())
            link.quiet(0.1)
        finally:
            self.shim.hold = False
            os.close(master)
        self.logged("shim_end_ack")
        tcp.close()
        m2, l2 = self.connect()
        self.addCleanup(os.close, m2)
        self.expect_hold(l2)
        wait_for(lambda: (self.ap / "calls").read_text().split().count("up") == 2)
        (self.ap / "ready").touch()
        self.happy(l2)
        self.assertEqual((self.ap / "calls").read_text().splitlines().count("up"), 2)

    def test_pre_active_limit(self):
        self.use_clock()
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        link.expect(1, 4)
        link.send(phone.frame(2))
        link.expect(3, 2)
        self.advance(74)
        self.assertNotIn("finish reason=tcp-timeout", self.log())
        self.advance(7)
        self.assertIn("finish reason=tcp-timeout failures=1", self.log())
        self.assertRegex(self.log(), r"finish reason=tcp-timeout .* credentials_written=1 connect_status_seen=0\b")
        link.quiet(0.2)

    def test_invalid_state_and_credentials(self):
        self.state.mkdir(mode=0o700)
        (self.state / "state").write_text("truncated")
        self.start()
        self.assertEqual((self.state / "state.bad").read_text(), "truncated")
        self.logged("state_invalid")
        self.stop_daemon()
        (self.state / "credentials").write_text("broken")
        self.start(bus=False)
        self.daemon.wait(5)
        self.assertNotEqual(self.daemon.returncode, 0)
        self.logged("credentials-unavailable")
        self.assertEqual((self.state / "credentials").read_text(), "broken")
        self.assertFalse(os.path.lexists(self.state / "disable-next-start"))   # this boot only

    @physical_case
    def test_restart_holds_during_recovery_fence(self):
        self.shim.hold = True
        self.start()
        m, _ = self.connect()
        try:
            wait_for(lambda: self.shim.lines)
            self.daemon.kill()
            self.daemon.wait(3)
        finally:
            os.close(m)
        # The control thread still owns the arm. Until it returns the
        # published snapshot is still idle and the recovery end is in the FIFO.
        self.assertEqual(self.shim.state, "idle")
        self.start(bus=False)
        link = self.measure_hold(lambda: self.connect(query=True), label="orphan recovery hold seconds", limit=7)
        link.quiet(9)  # the old synchronous recovery abandoned the orphan at 8 s
        self.shim.hold = False
        self.logged("recovered")
        link.expect(1, 5)
        link.quiet(0.3)

    def test_restart_recovers_orphan(self):
        self.start()
        creds = (self.state / "credentials").read_bytes()
        m, link = self.connect()
        try:
            link.expect(1, 4)
            self.daemon.kill()
            self.daemon.wait(3)
            self.start(bus=False)
            self.logged("recovered")
            wait_for(lambda: self.shim.state == "idle")
            self.assertEqual((self.state / "credentials").read_bytes(), creds)
            self.assertEqual((self.state / "credentials").stat().st_mode & 0o777, 0o600)
        finally:
            os.close(m)


    def test_radio_worker_cadence_and_replies(self):
        step = self.root / "radio-step"
        os.mkfifo(step)
        self.env["WAA_TEST_RADIO_STEP"] = str(step)
        work, tcp = self.diagnostic_projection(stepped=False)

        def worker_wait():
            return struct.unpack_from("=II", work.read_bytes(), 4)

        # Acknowledge each elapsed wait at the worker's next poll, after its real
        # socket send. The final fwgate row counts the replies the parent took.
        radio_waits = []
        wait_for(lambda: worker_wait()[1] == 1)
        with os.fdopen(os.open(step, os.O_RDWR | os.O_NONBLOCK), "wb", buffering=0) as permit:
            for tick in range(13):
                wait_for(lambda: worker_wait()[1] == tick + 1)
                radio_waits.append(worker_wait()[0])
                if tick < 12:
                    permit.write(b"+")
        self.assertEqual(radio_waits[1:], [500] * 12, "radio worker requested waits (ms)")
        self.assertTrue(0 < radio_waits[0] <= 500, radio_waits)
        tcp.close()
        self.logged("fwgate n=")
        replies = int(re.search(r"fwgate n=(\d+)/", self.log())[1])
        self.assertGreaterEqual(replies, 12, "radio replies collected")
        print(f"radio worker waits_ms={radio_waits} replies={replies}", flush=True)


def no_fixture_leftovers():
    """Suite-level check: no process of this run's fixture roots is alive."""
    left = sorted({pid for root in FIXTURE_ROOTS for pid in fixture_processes(root)})
    for pid in left:
        with contextlib.suppress(OSError):
            print("FAIL fixture process left:", Path(f"/proc/{pid}/cmdline").read_bytes().replace(b"\0", b" ")
                  .decode(errors="replace")[:160], file=sys.stderr)
    return not left


if __name__ == "__main__":
    result = unittest.main(
        verbosity=2, argv=[sys.argv[0], *os.environ.get("WAA_TESTS", "").split()], exit=False
    ).result
    sys.exit(not (result.wasSuccessful() and no_fixture_leftovers()))
