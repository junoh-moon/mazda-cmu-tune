"""Daemon-harness evidence gates kept apart from test_daemon.py (adv2 E7).

Runs the product daemon with the real ap.sh and native guard, as
test_daemon.Trial.prepare_guard does, and checks the guard's network rows
reach daemon.log: the first AP-subnet neighbour, the receiver rule's packet
count (first non-zero and at release), and a DHCP server that does not end
a long session by itself.
"""

import os
import struct
import time
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_daemon  # takes the daemon command line from sys.argv

wait_for = test_daemon.wait_for


def finished(path, data):
    """A stock log segment as the keeper may take it: last written seconds ago.
    The stock log daemon writes a segment under its final name while it is
    still compressing (adv7 opus-a F2, codex-a 1)."""
    path.write_bytes(data)
    old = time.time() - 10
    os.utime(path, (old, old))
    # ... and committed: the stock daemon advances count.bin (its next number,
    # four bytes little endian) only after the compressor succeeded.
    count = path.parent / "count.bin"
    n = int(path.name[4:8]) + 1
    if not count.exists() or int.from_bytes(count.read_bytes(), "little") < n:
        count.write_bytes(n.to_bytes(4, "little"))


class Evidence(test_daemon.Trial):
    def test_guard_network_rows_in_the_daemon_harness(self):
        self.prepare_guard()
        # The kernel substitutes read FIXTURE/net/arp and FIXTURE/syn, not
        # files relative to the guard's cwd (the daemon state directory).
        (self.root / "net/arp").write_text(
            "IP address       HW type     Flags       HW address            Mask     Device\n"
            "192.168.53.100   0x1         0x2         6a:11:22:33:44:55     *        wlan0\n")
        (self.root / "syn").touch()
        self.start(bus=False, ready=False)
        self.logged("bca_ready")
        wait_for(lambda: (self.root / "guard-samples").exists(), 12)
        (self.root / "guard-error").unlink()
        # Bound observation generously across the real guard’s 16 s sample period.
        self.logged("ap arp_first seen=1 flags=0x2", 35)
        self.logged("ap receiver_rule packets=3 at=first-nonzero", 35)
        self.assertNotIn("6a:11:22", self.log())
        # The fake udhcpd used to exit after 90 s; it now lives until stopped.
        # One more guard sample (16 s later) checks the DHCP socket again.
        samples = self.root / "guard-samples"
        seen = len(samples.read_text().splitlines())
        wait_for(lambda: len(samples.read_text().splitlines()) >= seen + 1, 35)
        dhcp_pid = int((self.root / "ap/dhcp.child").read_text().split()[0])
        os.kill(dhcp_pid, 0)
        self.assertNotIn("guard releasing AP: DHCP socket", self.log())
        (self.root / "guard-mode").write_text("1")
        self.logged("guard releasing AP: NMS owner or mode", 35)
        self.logged("ap receiver_rule packets=3 at=release")


    # adv3 D1: volatile.first takes the caller's decision, not a reason name.
    def oem_with_receiver_line(self, error):
        oem = self.root / "running_log"
        oem.write_text(f"00:20:00.000 Std[] Info (: ) ERR::AAP_SESSION::40::{error} "
                       "fixture-certificate-subject\n")
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(self.root / "absent"),
                        WAA_OEM_KEEP=str(self.root / "oem-keep"))
        return oem

    def rotate_and_stop(self, oem, cert_time):
        # The daemon logs finish before it publishes the first-failure snapshot.
        first_path = self.state / "volatile.first"
        wait_for(first_path.exists)
        # The OEM segment rotates (16-60 s early in a boot), then an orderly stop.
        oem.write_text("00:21:00.000 BLM_AAPA[1] Info (a.c:1 f) later segment\n")
        (self.state / "daemon.stop").mkdir()
        self.assertEqual(self.daemon.wait(15), 0)
        first = first_path.read_text()
        reason = f"00:20:00.000 Std[] Info ERR::AAP_SESSION::40:: cert_time={cert_time}"
        self.assertIn(reason, first.splitlines())
        self.assertNotIn("fixture-certificate-subject", first)
        self.assertNotIn(reason, (self.state / "volatile.snap").read_text().splitlines())
        return first

    def test_first_failure_receiver_disconnect(self):
        # claude-b F1 / codex-b history 1: receiver error, TCP closed before
        # activation: the charged end is named "disconnected" by the shim.
        oem = self.oem_with_receiver_line("certificate is not yet valid")
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        self.bca_cmd("state 1 6 0 104 -")  # Handsfree not connected: the gate rechecks every second
        m, link = self.connect()
        self.addCleanup(os.close, m)
        ssid, key = (self.state / "credentials").read_text().splitlines()
        ap = dict(ssid=ssid, key=key, ip="192.168.53.1", port=5288, bssid="02:11:22:33:44:55")
        test_daemon.phone.check_start_request(link.expect(1, 4), ap)
        test_daemon.phone.handshake(link, ap)
        link.send(test_daemon.phone.frame(6, test_daemon.phone.pb([(1, 0)])))
        tcp = test_daemon.socket.create_connection(self.shim.tcp, timeout=2)
        self.logged("tcp_accepted source=starting")
        tcp.close()
        self.logged("finish reason=disconnected failures=1")
        first = self.rotate_and_stop(oem, "not_yet_valid")
        self.assertIn("event=disconnected\n", first)

    def test_first_failure_after_recoverable_ap_unavailable(self):
        # codex-b history 2: a recoverable pre-offer incident does not take the
        # slot; the later charged offered failure does.
        # The OEM verifier prints this reason for the expired fixture identity (tests/receiver/gate.py).
        oem = self.oem_with_receiver_line("Verify returned: certificate has expired")
        self.start(ready=False)
        self.logged("ap_start bds=")
        (self.ap / "stop").touch()
        self.logged("ap-unavailable")
        self.assertFalse((self.state / "volatile.first").exists())
        (self.ap / "stop").unlink(missing_ok=True)
        (self.ap / "ready-on-up").touch()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        first_frame = link.recv(20, "hold or offer")
        if first_frame == (9, b""):
            first_frame = link.recv(20, "offer")
        self.assertEqual(first_frame[0], 1)
        link.send(test_daemon.phone.frame(2))
        link.expect(3, 2)
        link.send(test_daemon.phone.frame(6, test_daemon.phone.pb([(1, -11)])))
        self.logged("finish reason=phone-status")
        first = self.rotate_and_stop(oem, "expired")
        self.assertIn("event=phone-status\n", first)

    def test_disconnect_after_activation_is_not_a_failure(self):
        # The same "disconnected" after activation is the normal end.
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        tcp = self.happy(link)
        tcp.close()
        self.logged("finish reason=disconnected")
        snap = self.state / "volatile.snap"
        wait_for(lambda: snap.exists() and "\nevent=disconnected\n" in snap.read_text())
        self.assertRegex(snap.read_text(), r"\nap_ready_ms=\d+\n")
        self.assertFalse((self.state / "volatile.first").exists())


    # Owner 2026-11-21: during a wireless start every archived stock segment
    # is kept on flash (adv4 E2: also for failures the daemon never sees).
    def archives(self, count=4, size=30000):
        logs = self.root / "running"
        logs.mkdir()
        (logs / "log").write_text("00:30:00.000 BLM_AAPA[1] Info (a.c:1 f) live\n")
        for i in range(1, count + 1):
            finished(logs / f"log_{i:04}.tar.gz", bytes([i]) * size)
        keep = self.root / "oem-keep"
        self.env.update(WAA_OEM_LOG=str(logs / "log"), WAA_OEM_KEEP=str(keep),
                        WAA_KLOG_FILE=str(self.root / "absent"))
        return keep

    def kept(self, keep):
        """Segment names kept, in kept order; each copy holds the ring's bytes."""
        boot = (self.state / "state").read_text().split()[0]
        names = []
        for p in sorted(keep.iterdir()):
            if p.name.startswith("."):
                continue
            seq, b, segment = p.name.split(".", 2)
            self.assertEqual((len(seq), b), (6, boot), p.name)
            ring = self.root / "running" / segment
            if ring.exists():
                self.assertEqual(p.read_bytes(), ring.read_bytes(), p.name)
            names.append(segment)
        return names

    def test_keeps_the_ring_during_the_start_and_at_a_stop(self):
        # The segments from before the daemon started, each new one at a
        # later look while the ring drops old ones, and the last one at the
        # SAVE LOGS stop; nothing twice.
        keep = self.archives()
        self.use_clock(stepped=True)
        self.start()
        self.logged("oem_keep why=tick kept=log_0001.tar.gz:30000,log_0002.tar.gz:30000,"
                    "log_0003.tar.gz:30000,log_0004.tar.gz:30000 skipped=none")
        self.assertEqual(self.kept(keep), [f"log_{i:04}.tar.gz" for i in range(1, 5)])
        logs = self.root / "running"
        (logs / "log_0001.tar.gz").unlink()
        finished(logs / "log_0005.tar.gz", b"\x05" * 20000)
        self.advance(15)
        time.sleep(.5)
        self.assertEqual(self.log().count(" oem_keep "), 1, "a look within 30 s")
        self.advance(15)
        self.logged("oem_keep why=tick kept=log_0005.tar.gz:20000 skipped=none kept_bytes=20000 "
                    "total_bytes=140000 files=5")
        self.advance(30)
        time.sleep(.5)
        self.assertEqual(self.log().count(" oem_keep "), 2, "nothing new, no row")
        finished(logs / "log_0006.tar.gz", b"\x06" * 10000)
        (self.state / "daemon.stop").touch()
        self.offset += 5000  # the stop exits before acknowledging the step
        with self.clock.open("r+b") as f:
            f.write(struct.pack("=I", self.offset))
        (self.shim.path / ".clock").touch()
        (self.shim.path / ".clock").replace(self.shim.path / "clock")
        self.assertEqual(self.daemon.wait(20), 0)
        self.assertIn("oem_keep why=stop kept=log_0006.tar.gz:10000 skipped=none", self.log())
        self.assertEqual(self.kept(keep), [f"log_{i:04}.tar.gz" for i in range(1, 7)])
        self.assertLess(self.log().index("exit reason=stop-marker"), self.log().index("oem_keep why=stop"))

    def test_a_stalled_flash_write_does_not_move_the_activation_gate(self):
        # Each keeper write stalls 4 s (flash on this unit can stall for
        # seconds); the activation check on the stock start (btstart is set
        # at CONNECTED here) and its 1 s rechecks keep their time while the
        # copy is in flight.
        keep = self.archives(count=3, size=10000)
        self.env["WAA_TEST_KEEP_STALL_MS"] = "4000"
        self.shim.activated = self.shim.pairreq = 0
        self.start()
        self.bca_cmd("state 1 6 0 104 -")  # Handsfree not connected: the gate rechecks every second
        m, link = self.connect()
        self.addCleanup(os.close, m)
        self.happy(link)
        try:
            wait_for(lambda: self.log().count("activation_fallback skipped=") >= 2, 6)
        except AssertionError:
            self.fail(self.log())
        rows = self.log().splitlines()
        gate = [int(r.split("connected_ms=")[1].split()[0]) for r in rows if "activation_fallback skipped=" in r]
        # A copy in this loop would put the first row at +4 s or later.
        self.assertTrue(0 <= gate[0] < 500 and 1000 <= gate[1] < 1500, gate)
        self.assertNotIn(" oem_keep ", self.log(), "the copy is still stalled")
        self.logged("oem_keep why=tick kept=log_0001.tar.gz:10000,log_0002.tar.gz:10000,log_0003.tar.gz:10000", 20)
        self.assertEqual(self.kept(keep), ["log_0001.tar.gz", "log_0002.tar.gz", "log_0003.tar.gz"])

    def test_no_dial_takes_a_look(self):
        keep = self.archives()
        self.env["WAA_NO_DIAL_MS"] = "1500"
        self.start()
        self.logged("oem_keep why=tick kept=")
        finished(self.root / "running" / "log_0005.tar.gz", b"\x05" * 30000)
        self.logged("no_dial_archives after_ms=", 10)
        self.logged("oem_keep why=no-dial kept=log_0005.tar.gz:30000 skipped=none")
        # adv5 opus-b (b): the row says what BCA showed (no service-16 row).
        self.assertRegex(self.log(), r" no_dial_archives after_ms=\d+ bca16_tried=0 last16=none handsfree=\d+/\d+ wired=0\n")
        self.assertEqual(self.kept(keep), [f"log_{i:04}.tar.gz" for i in range(1, 6)])
        self.assertFalse((self.state / "volatile.first").exists())
        self.assertEqual((self.state / "state").read_text().split()[1], "0")  # no failure charged
        time.sleep(2)
        self.assertEqual(self.log().count("no_dial_archives"), 1)
        self.assertEqual(self.log().count("oem_keep why=no-dial"), 1)

    def test_no_dial_default_is_two_minutes(self):
        # adv5 codex-b control 3: the shipping default, no override. Nothing
        # at AP-ready +119,999 ms, the look at +120,000 ms.
        self.archives()
        self.use_clock(stepped=True)
        self.start()
        self.logged("sample=ap-ready")
        rows = self.log().splitlines()
        start = int(rows[0].split()[0])
        ready = int(next(r for r in rows if "sample=ap-ready" in r).split()[0])
        self.advance((ready - start + 119999) / 1000)
        time.sleep(0.5)
        self.assertNotIn("no_dial_archives", self.log())
        self.assertNotIn("why=no-dial", self.log())
        snap = self.state / "volatile.snap"
        self.assertFalse(snap.exists())
        self.advance(0.001)
        self.logged("oem_keep why=no-dial kept=")
        self.assertRegex(self.log(), r" no_dial_archives after_ms=120000 ")
        self.assertTrue(snap.exists(), "no complete no-dial snapshot at 120000 ms")
        saved = snap.read_text()
        for row in ("event=no-dial", f"ap_ready_ms={ready}", "[oem]", "[kernel]", "[decisions]"):
            self.assertIn(f"\n{row}\n", saved)
        self.assertTrue(saved.endswith("[end]\n"))
        self.assertFalse((self.state / "volatile.first").exists())

    def test_no_dial_row_on_the_cars_idle_query_and_a_wired_session(self):
        # adv6 fable-b (c): on the car the first idle query writes service 16
        # status 6 device 0 result 103 (BCA's start-event reset); that is not
        # a try. A cable or dongle session in this daemon's life is named, so
        # the row does not read as a refusal.
        self.archives()
        self.env["WAA_NO_DIAL_MS"] = "8000"
        self.start()
        self.bca_cmd("state 16 6 0 103 -")
        self.logged("bca service=16 status=6 device=0 result=103 source=query", 8)
        self.shim.busy = 1
        self.shim.save()
        self.logged("transport=wired sample=active")
        self.shim.busy = 0
        self.shim.save()
        self.logged("transport=wired sample=end")
        self.logged("no_dial_archives after_ms=", 12)
        self.assertRegex(self.log(), r" no_dial_archives after_ms=\d+ bca16_tried=0 last16=6 handsfree=\d+/\d+ wired=1\n")
        self.logged("oem_keep why=no-dial kept=")

    def test_no_dial_row_carries_the_service_16_rows_it_saw(self):
        # adv5 opus-b (b): the phone tried and failed but no dial was
        # accepted: the row must not read as if nothing happened. The stock
        # failure signal: FAILED (7), device 0, failure code 104 (adv6c).
        self.archives()
        self.env["WAA_NO_DIAL_MS"] = "2500"
        self.start()
        self.bca_cmd("signal 16 7 0 104 -")
        self.logged("bca service=16 status=7 device=0 result=104 source=signal")
        self.logged("no_dial_archives after_ms=", 10)
        self.assertRegex(self.log(), r" no_dial_archives after_ms=\d+ bca16_tried=1 last16=7 handsfree=\d+/\d+ wired=0\n")
        self.logged("oem_keep why=no-dial kept=")

    def test_no_dial_row_counts_a_failure_seen_only_by_the_query(self):
        # adv6c fable-b: a failed connect BCA does not signal leaves status 6,
        # device 0 and the failure code in its table; only the result tells
        # it from the never-tried row (103).
        self.archives()
        self.env["WAA_NO_DIAL_MS"] = "8000"
        self.start()
        self.bca_cmd("state 16 6 0 104 -")
        self.logged("bca service=16 status=6 device=0 result=104 source=query", 8)
        self.logged("no_dial_archives after_ms=", 12)
        self.assertRegex(self.log(), r" no_dial_archives after_ms=\d+ bca16_tried=1 last16=6 handsfree=\d+/\d+ wired=0\n")
        self.assertNotIn("bca_idle service=16", self.log())

    def test_a_dial_before_the_timer_takes_no_no_dial_look(self):
        keep = self.archives()
        self.env["WAA_NO_DIAL_MS"] = "3000"
        self.start()
        m, link = self.connect()
        self.addCleanup(os.close, m)
        link.expect(1, 4)
        time.sleep(4)
        self.assertNotIn("no_dial_archives", self.log())
        self.assertNotIn("why=no-dial", self.log())
        self.assertEqual(len(self.kept(keep)), 4)  # the ordinary looks still keep

    def test_daemon_death_keeps_the_archives(self):
        keep = self.archives()
        self.prepare_guard()
        self.start(bus=False, ready=False)
        self.logged("bca_ready")
        self.logged("oem_keep why=tick kept=")
        wait_for(lambda: (self.root / "guard-samples").exists(), 12)
        (self.root / "guard-error").unlink()
        # A segment the daemon's next look (30 s) would have kept.
        finished(self.root / "running" / "log_0005.tar.gz", b"\x05" * 30000)
        self.daemon.kill()
        self.daemon.wait(5)
        wait_for(lambda: (self.state / "daemon.died").exists(), 20)
        wait_for(lambda: " oem_keep why=daemon-gone " in self.log(), 20)
        self.assertIn(" oem_keep why=daemon-gone kept=log_0005.tar.gz:30000 skipped=none", self.log())
        # adv5 codex-b control 4: the copies hold the OEM bytes, not just the names.
        self.assertEqual(self.kept(keep), [f"log_{i:04}.tar.gz" for i in range(1, 6)])

    def test_a_refused_start_still_keeps_the_ring(self):
        # Car boot 109 (2026-12-05): the launcher refused the daemon and the
        # ring dropped log_0000-0010 (900 s) before SAVE LOGS. The launcher
        # now runs this keeper instead: the same looks, no daemon, no rows
        # (the save's receipt binds daemon.log), until a stop marker.
        keep = self.archives(count=3)
        self.state.mkdir(mode=0o700)
        boot = "6f0cc61d-98aa-4653-b2b4-02d507da91ab"
        (self.root / "boot_id").write_text(boot + "\n")
        env = dict(self.env, WAA_BOOT_ID=str(self.root / "boot_id"))
        keeper = test_daemon.subprocess.Popen(test_daemon.DAEMON + ["--oem-keep"], env=env)
        self.addCleanup(lambda: keeper.poll() is not None or (keeper.kill(), keeper.wait()))
        ring = self.root / "running"

        def kept():
            names = sorted(p.name for p in keep.iterdir() if not p.name.startswith(".")) if keep.exists() else []
            for name in names:
                seq, b, segment = name.split(".", 2)
                self.assertEqual((len(seq), b), (6, boot), name)
                if (ring / segment).exists():
                    self.assertEqual((keep / name).read_bytes(), (ring / segment).read_bytes(), name)
            return [name.split(".", 2)[2] for name in names]

        wait_for(lambda: len(kept()) == 3, 10)
        (ring / "log_0001.tar.gz").unlink()
        finished(ring / "log_0004.tar.gz", b"\x04" * 20000)
        wait_for(lambda: len(kept()) == 4, 10)
        self.assertEqual(kept(), [f"log_{i:04}.tar.gz" for i in range(1, 5)])
        self.assertIsNone(keeper.poll())
        (self.state / "daemon.stop").touch()
        self.assertEqual(keeper.wait(10), 0)
        self.assertEqual(sorted(p.name for p in self.state.iterdir()), ["daemon.stop"])
        # Without the stock ring (not a CMU) there is nothing to keep.
        (self.state / "daemon.stop").unlink()
        env["WAA_OEM_LOG"] = str(self.root / "absent/log")
        self.assertEqual(test_daemon.subprocess.run(test_daemon.DAEMON + ["--oem-keep"], env=env,
                                                    timeout=10).returncode, 0)


if __name__ == "__main__":
    suite = unittest.TestLoader().loadTestsFromNames(
        [f"{Evidence.__name__}.{name}" for name in Evidence.__dict__ if name.startswith("test_")],
        sys.modules[__name__])
    ok = unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful()
    sys.exit(not (ok and test_daemon.no_fixture_leftovers()))
