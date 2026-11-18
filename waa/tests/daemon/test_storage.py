"""Accelerated CMU-shaped ten-hour capture and crash points on the real writer."""
import collections
import hashlib
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest

FIXTURE = Path(sys.argv.pop()).resolve()


class Storage(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.env = dict(os.environ, WAA_PROC=str(self.root / "proc"),
                        WAA_WLAN_SYS=str(self.root / "wlan"), WAA_DIR=str(self.root / "shim"),
                        WAA_AP_RUN=str(self.root / "ap"))

    def run_fixture(self, action, value="-", cut=None):
        env = self.env.copy()
        if cut:
            env["CUT"] = cut
        rc = subprocess.run([FIXTURE, action, value], cwd=self.root, env=env).returncode
        self.assertEqual(rc, -signal.SIGKILL if cut else 0)

    def test_two_boots_and_snapshot_publication(self):
        snap = self.root / "volatile.snap"
        older = self.root / "volatile.snap.1"
        self.run_fixture("snapshot", "new")
        new = snap.read_bytes()
        self.assertTrue(new.endswith(b"[end]\n"))
        for cut in ("partial", "before-sync", "after-sync", "before-rename", "after-rename",
                    "before-dir-sync", "after-dir-sync"):
            self.run_fixture("snapshot", "old")
            old = snap.read_bytes()
            self.run_fixture("snapshot", "new", cut)
            self.assertIn(snap.read_bytes(), (old, new), cut)
        self.run_fixture("snapshot", "new")
        inode = snap.stat().st_ino
        self.run_fixture("snapshot", "new")
        self.assertEqual(snap.stat().st_ino, inode, "unchanged snapshot was rewritten")
        self.run_fixture("rotate", "fixture-boot")
        self.assertFalse(older.exists())
        self.run_fixture("rotate", "next-boot", "after-rename")
        self.assertEqual(older.read_bytes(), new)
        self.run_fixture("rotate", "next-boot")
        self.assertEqual(older.read_bytes(), new)

    def test_only_the_exported_closed_segment_can_be_reclaimed(self):
        old = self.root / 'daemon.log.1'
        old.write_bytes(b'sealed first drive')
        active = self.root / 'daemon.log'
        active.write_bytes(b'still active')
        for payload, survives in ((b'different', True), (old.read_bytes(), False)):
            digest = hashlib.sha256(payload).hexdigest()
            (self.root / 'export.verified').write_text(
                'mx5dr-wireless-export-v1\nmx5dr-logs-test.tar\n' + 'a' * 64 + '\n'
                + digest + '  daemon.log.1\n')
            self.run_fixture('reclaim')
            self.assertEqual(old.exists(), survives)
        self.assertEqual(active.read_bytes(), b'still active')

    def test_upgrade_keeps_both_legacy_logs_and_their_unused_capacity(self):
        old, active = self.root / "daemon.log.1", self.root / "daemon.log"
        old.write_bytes(b"a" * 32768)
        active.write_bytes(b"b" * 32768)
        for _ in range(3):
            self.run_fixture("burst")
        self.assertEqual(old.read_bytes(), b"a" * 32768)
        self.assertTrue(active.read_bytes().startswith(b"b" * 32768))
        self.assertGreater(active.stat().st_size, 1280 * 1024)
        self.assertNotIn(b"log_capacity_reached", active.read_bytes())
        self.assertLessEqual(active.stat().st_size + old.stat().st_size, 2560 * 1024)

    def test_ten_hours_and_saturation_preserve_unexported_logs(self):
        proc = self.root / "proc"
        (proc / "net").mkdir(parents=True)
        (proc / "loadavg").write_text("1.20 1.30 1.40\n")
        (proc / "meminfo").write_text("MemFree: 120000 kB\nBuffers: 2000 kB\nCached: 320000 kB\n")
        (proc / "net/snmp").write_text("Tcp: InSegs OutSegs RetransSegs\nTcp: 12345678 23456789 12345\n")
        (proc / "stat").write_text("".join(f"{cpu} 1000 1 20 12345 0 0 43 0\n"
                                            for cpu in ("cpu", "cpu0", "cpu1")))
        (proc / "interrupts").write_text("           CPU0 CPU1\n" + "".join(
            f"{i}: 120000 230000 GIC {name}\n" for i, name in enumerate(
                ("wl12xx", "sdio", "usb-ehci", "uSDHC", "mmc", "ci_hdrc"), 31)))
        stats = self.root / "wlan/statistics"
        stats.mkdir(parents=True)
        for counter in ("rx_bytes", "rx_packets", "rx_dropped", "tx_bytes", "tx_packets", "tx_dropped"):
            (stats / counter).write_text("1234567890\n")
        # Four application processes and eight kernel workers. Duplicate
        # aap_service models the daemon's memory/task row at a stable fixture PID.
        for pid, comm in enumerate(("aap_service", "L_jciAAPA", "hostapd", "aap_service",
                                    "wl12xx", "sdio", "ksoftirqd/0", "ksoftirqd/1",
                                    "irq/wl12xx", "ksdioirqd", "wl12xx_wq", "sdio_worker"), 100):
            task = proc / str(pid)
            task.mkdir()
            (task / "stat").write_text(f"{pid} ({comm}) S " + "1000 " * 19 + "\n")
            (task / "cmdline").write_bytes(b"/jci/sm/sm_svclauncher\0-l\0jciAAPA\0/jci/aapa/blmjciaapa.so\0")
            (task / "status").write_text("VmRSS: 10000 kB\nVmHWM: 11000 kB\n")
        self.run_fixture("retention")
        current, closed = self.root / "daemon.log", self.root / "daemon.log.1"
        history = closed.read_bytes() + current.read_bytes()
        self.assertIn(b"first_session_row", history)
        self.assertIn(b"last_session_row", history)
        self.assertEqual(history.count(b"sample=minute"), 600)
        costs = collections.Counter()
        for row in history.splitlines(keepends=True):
            costs[row.split()[1].decode()] += len(row)
        print("simulated 10h bytes by row", sorted(costs.items()), "total", len(history), flush=True)
        digest = hashlib.sha256(closed.read_bytes()).digest()
        for _ in range(5):
            self.run_fixture("burst")
        self.assertIn(b"log_rate_limited", current.read_bytes())
        self.assertEqual(digest, hashlib.sha256(closed.read_bytes()).digest())
        self.assertLessEqual(current.stat().st_size, 1280 * 1024)
        self.assertEqual(current.read_bytes().count(b"log_capacity_reached"), 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
