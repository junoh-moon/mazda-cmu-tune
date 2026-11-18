"""Exercise the product event loop with private bus, real PTYs and the shim file contract."""

import contextlib
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "wpp"))
import fake_phone as phone

sys.path.insert(0, str(HERE.parents[1] / "ap/tests"))
from radio_fixture import radio_fixture

DAEMON = sys.argv[1:]
del sys.argv[1:]


def wait_for(fn, timeout=6):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if fn():
            return
        time.sleep(0.025)
    raise AssertionError(f"timed out waiting for {fn}")


class Shim:
    def __init__(self, path):
        self.path = path
        self.serial = "-"
        self.generation = None
        self.state = "idle"
        self.pin = "ok"
        self.reply = "-"
        self.ended = self.seq = self.cmd = 0
        self.reason = "-"
        self.busy = self.teardown = 0
        self.refuse = False
        self.hold = False
        self.path.mkdir(mode=0o700)
        os.mkfifo(path / "ctl", 0o600)
        self.fd = os.open(path / "ctl", os.O_RDWR | os.O_NONBLOCK)
        self.listener = self.peer = None
        self.lines = []
        self.lock = threading.RLock()
        self.save()
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.run)
        self.thread.start()

    def save(self, state=None):
        with self.lock:
            if state == "idle" and self.state != "idle":
                self.ended += 1
                self.reason = "disconnected"
                self.serial = "-"
            self.state = state or self.state
            self.seq += 1
            tmp = self.path / "tmp"
            generation = f"gen={self.generation} " if self.generation else ""
            tmp.write_text(
                f"{generation}seq={self.seq} state={self.state} pin={self.pin} wired_busy={self.busy} teardown={self.teardown} "
                f"serial={self.serial} ended={self.ended} last_end={self.reason} "
                f"last_detail=0x118 cmd_seq={self.cmd} last_cmd={self.reply}\n"
            )
            tmp.chmod(0o600)
            tmp.replace(self.path / "state")

    def run(self):
        buf = b""
        while not self.stop.is_set():
            readers = [
                fd for fd in [self.fd, self.listener, self.peer] if fd is not None
            ]
            ready = select.select(readers, [], [], 0.03)[0]
            if self.listener is not None and self.listener in ready:
                self.peer, _ = self.listener.accept()
                self.save("starting")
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
                self.lines.append(line)
                while self.hold and not self.stop.wait(0.02):
                    pass
                with self.lock:
                    self.cmd += 1
                    if line.startswith("arm "):
                        if self.refuse:
                            self.reply = "arm-refused:wired-session"
                            self.save()
                        else:
                            self.serial = "WAA-BCA" + line.split()[1].split(":")[1]
                            self.listener = socket.socket()
                            self.listener.bind(("127.0.0.1", 0))
                            self.listener.listen(1)
                            self.tcp = self.listener.getsockname()
                            self.reply = "arm-ok"
                            self.save("armed")
                    elif line == "end":
                        self.close_tcp()
                        self.reply = "end"
                        self.save("idle")
                    else:
                        raise ValueError(line)

    def close_tcp(self):
        for sock in (self.peer, self.listener):
            if sock is not None:
                sock.close()
        self.peer = self.listener = None

    def close(self):
        self.stop.set()
        self.thread.join(2)
        self.close_tcp()
        os.close(self.fd)


class Trial(unittest.TestCase):
    def setUp(self):
        self.tmp = self.enterContext(tempfile.TemporaryDirectory(prefix="waa-d-"))
        self.root = Path(self.tmp)
        self.ap = self.root / "ap"
        self.ap.mkdir(mode=0o700)
        self.state = self.root / "private"
        self.shim = Shim(self.root / "shim")
        self.addCleanup(self.shim.close)
        self.addr = "unix:path=" + str(self.root / "bus")
        self.proc = self.root / "proc/123"
        self.proc.mkdir(parents=True)
        self.identity(100)
        (self.proc / "cmdline").write_bytes(
            b"/jci/bds/bds\0-configFilePath\0/private/bds.xml\0"
        )
        self.env = dict(
            os.environ,
            WAA_STATE=str(self.state),
            WAA_DIR=str(self.shim.path),
            WAA_HMI_BUS=self.addr,
            WAA_PROC=str(self.proc.parent),
            WAA_BDS_XML="/private/bds.xml",
            WAA_AP=str(HERE / "ap.py"),
            WAA_AP_RUN=str(self.ap),
        )
        self.daemon = None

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
            [str(HERE.parents[1] / "build/fake_bca"), self.addr],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )
        self.assertTrue(self.bca.stdout.readline().startswith("ready "))

    def bca_cmd(self, line):
        self.bca.stdin.write(line + "\n")
        self.bca.stdin.flush()

    def start(self, bus=True, ready=True):
        if ready:
            (self.ap / "ready").touch()
        if bus:
            self.bus()
        self.daemon = subprocess.Popen(DAEMON, env=self.env)
        self.addCleanup(self.stop_daemon)
        if bus:
            self.logged("bca_ready")

    def log(self):
        p = self.state / "daemon.log"
        return p.read_text() if p.exists() else ""

    def logged(self, token):
        try:
            wait_for(lambda: token in self.log())
        except AssertionError:
            self.fail(f"missing {token}\n{self.log()}")

    def stop_daemon(self):
        if self.daemon and self.daemon.poll() is None:
            self.daemon.terminate()
            self.daemon.wait(10)

    def connect(self, device=7, query=False):
        master, slave = os.openpty()
        self.addCleanup(os.close, slave)
        path = os.ttyname(slave)
        if query:
            self.bca_cmd(f"state 16 3 0 {path}")
        else:
            self.bca_cmd(f"signal 16 3 {device} 0 {path}")
        return master, phone.Link(master)

    def hangup(self):
        self.bca_cmd("signal 16 6 7 0 -")

    def happy(self, link):
        ssid, key = (self.state / "credentials").read_text().splitlines()
        ap = dict(
            ssid=ssid, key=key, ip="192.168.53.1", port=5288, bssid="02:11:22:33:44:55"
        )
        phone.check_start_request(link.expect(1, 4), ap)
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

    def test_late_ap_arm_ack_then_second_session_and_sigterm(self):
        self.start(ready=False)
        master, link = self.connect()
        with contextlib.ExitStack() as close:
            close.callback(os.close, master)
            self.logged("rfcomm")
            link.quiet(0.2)
            self.assertFalse(self.shim.lines)
            self.shim.hold = True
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

    def test_disabled_refused_probe_and_drop(self):
        self.shim.pin = "failed"
        self.shim.save()
        self.start()
        master, link = self.connect()
        self.logged("pin-failed")
        link.quiet(0.1)
        os.close(master)
        self.assertFalse(self.shim.lines)
        self.hangup()
        self.shim.pin = "ok"
        self.shim.save()
        self.shim.refuse = True
        master, link = self.connect()
        self.logged("arm-refused:wired-session")
        link.quiet(0.1)
        os.close(master)
        self.hangup()
        self.shim.refuse = False
        master, link = self.connect()
        link.expect(1, 4)
        os.close(master)
        self.logged("probe")
        wait_for(lambda: self.shim.state == "idle")
        self.hangup()
        master, link = self.connect()
        link.expect(1, 4)
        link.send(phone.frame(2))
        link.expect(3, 2)
        os.close(master)
        self.logged("pty-drop")

    def test_breaker_survives_daemon_restart(self):
        self.start()
        self.shim.refuse = True
        for n in range(1, 4):
            master, _ = self.connect()
            self.logged(f"failures={n}")
            os.close(master)
            self.hangup()
        self.daemon.wait(8)
        before = len(self.shim.lines)
        self.start(bus=False)
        self.daemon.wait(5)
        self.assertEqual(len(self.shim.lines), before)
        self.assertIn("arm-refused:wired-session", (self.state / "state").read_text())

    def test_real_ap_script_and_native_guard(self):
        # Keep stock commands and kernel interfaces inside the existing fixtures.
        # The AP and daemon share the real worker, live status output and journal.
        self.env.update(radio_fixture(self.root))
        self.state.mkdir(mode=0o700)
        (self.state / "udp").symlink_to(self.root / "net/udp")
        wrapper = self.root / "guarded-ap"
        wrapper.write_text(
            '#!/bin/sh\nexport WAA_GUARD="$TEST_GUARD"\nexec "$TEST_AP" "$@"\n'
        )
        wrapper.chmod(0o700)
        self.env.update(
            WAA_AP=str(wrapper),
            TEST_GUARD=str(HERE.parents[1] / "build/test_guard"),
            TEST_AP=str(HERE.parents[1] / "ap/ap.sh"),
        )
        self.start(ready=False)
        wait_for(lambda: (self.ap / "ready").exists(), 9)
        # Keep the system idle for a complete native guard cycle.
        calls = (self.root / "calls").read_bytes()
        time.sleep(4.5)
        self.assertEqual((self.root / "calls").read_bytes(), calls)
        master, link = self.connect()
        try:
            phone.check_start_request(
                link.expect(1, 6), dict(ip="192.168.53.1", port=5288)
            )
            self.logged("first_frame_ms=")
            print(
                "parked fixture",
                next(
                    row for row in self.log().splitlines() if "first_frame_ms=" in row
                ),
            )
            self.logged("bssid=02:10:20:30:40:50")
            self.stop_daemon()
            self.assertEqual(self.daemon.returncode, 0)
            self.assertEqual((self.root / "rules").read_text(), "")
            self.assertFalse((self.root / "address").exists())
            self.assertFalse((self.ap / "request").exists())
            self.assertEqual(self.shim.state, "idle")
        finally:
            os.close(master)

    def test_ap_disappears_during_arm(self):
        self.start()
        self.shim.hold = True
        master, link = self.connect()
        try:
            wait_for(lambda: self.shim.lines)
            (self.ap / "ready").unlink()
            self.shim.hold = False
            wait_for(lambda: self.shim.state == "idle" and "end" in self.shim.lines)
            link.quiet(0.15)
        finally:
            os.close(master)
            self.shim.hold = False

    def test_wired_busy_no_arm_and_log_rotation(self):
        self.shim.busy = 1
        self.shim.save()
        self.state.mkdir(mode=0o700)
        (self.state / "daemon.log").write_bytes(b"x" * 32760)
        self.start()
        master, link = self.connect()
        try:
            self.logged("wired-session")
            link.quiet(0.15)
            self.assertFalse(self.shim.lines)
            self.assertTrue((self.state / "daemon.log.1").exists())
            self.assertLess((self.state / "daemon.log").stat().st_size, 32768)
        finally:
            os.close(master)

    def test_shim_process_changed(self):
        self.shim.generation = "test-boot-1"
        self.shim.save()
        self.start()
        master, link = self.connect()
        try:
            link.expect(1, 4)
            self.shim.generation = "test-boot-2"
            self.shim.save("idle")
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
            self.logged("teardown-wait")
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
            link.quiet(0.1)
            wait_for(lambda: "ap-late" in self.log(), 13)
            self.assertEqual((self.ap / "calls").read_text(), calls)
            self.assertFalse(self.shim.lines)
        finally:
            os.close(master)

    def test_bus_late_initial_query_bds_restart(self):
        self.start(bus=False)
        self.logged("hmi_unavailable")
        self.bus()
        master, link = self.connect(query=True)
        try:
            link.expect(1, 6)
            self.identity(101)
            self.daemon.wait(8)
        finally:
            os.close(master)
        self.logged("bds-restarted")
        self.assertFalse((self.ap / "worker").exists())
        self.assertEqual(self.shim.state, "idle")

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


if __name__ == "__main__":
    unittest.main(verbosity=2)
