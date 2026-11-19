"""Accelerated CMU-shaped ten-hour capture and crash points on the real writer."""
import collections
import hashlib
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import unittest

FIXTURE = Path(sys.argv.pop()).resolve()


def body(snapshot):
    """Snapshot bytes without the clock anchor row, which changes per write."""
    return re.sub(rb"\nclock mono_ms=-?\d+ realtime_ms=-?\d+ boottime_ms=-?\d+\n", b"\n", snapshot)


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
        new = body(snap.read_bytes())
        self.assertTrue(new.endswith(b"[end]\n"))
        for cut in ("partial", "before-sync", "after-sync", "before-rename", "after-rename",
                    "before-dir-sync", "after-dir-sync"):
            self.run_fixture("snapshot", "old")
            old = body(snap.read_bytes())
            self.run_fixture("snapshot", "new", cut)
            self.assertIn(body(snap.read_bytes()), (old, new), cut)
        self.run_fixture("snapshot", "new")
        inode = snap.stat().st_ino
        self.run_fixture("snapshot", "new")
        self.assertEqual(snap.stat().st_ino, inode, "unchanged snapshot was rewritten")
        self.run_fixture("rotate", "fixture-boot")
        self.assertFalse(older.exists())
        self.run_fixture("rotate", "next-boot", "after-rename")
        self.assertEqual(body(older.read_bytes()), new)
        self.run_fixture("rotate", "next-boot")
        self.assertEqual(body(older.read_bytes()), new)

    def test_snapshot_carries_filtered_oem_and_kernel_tails(self):
        # adv1 C3: the stock hostapd's own lines exist only in the OEM log and
        # the radio driver's only in the kernel ring.
        key, phone = "0123456789abcdef0123456789abcdef", "6a:11:22:33:44:55"
        filler = "00:00:01.000 GUI_SCHEDMAINT[204] Info (x.c:1 f) " + "z" * 60 + "\n"
        oem = self.root / "running_log"
        oem.write_text(
            "partial line from the previous segment\n"
            f"00:00:02.000 hostapd[900] Info (: ) wlan0: STA {phone} IEEE 802.11: associated\n"
            "00:00:02.100 BDS[1494] Info (bds.c:1 f) serialPort AA Wireless connected\n"
            f"00:00:02.200 hostapd[900] Info (: ) wpa_passphrase={key}\n"
            "00:16:02.300 BCA[2210] Info (bca.c:16 f) unrelated state change\n"
            "00:16:03.000 kernel[] Error (: ) [ 1423.898182] hub 2-0:1.0: hub_events state 7\n"
            "00:16:03.100 kernel[] Info (: ) [ 1424.000000] wlcore: down\n"
            + filler * 9000
            + "00:00:59.000 BLM_AAPA[777] Info (a.c:1 f) newest projection line\n")
        self.assertGreater(oem.stat().st_size, 512 * 1024)
        klog = self.root / "klog"
        klog.write_text("<6>[   12.300000] wlcore: firmware booted\n"
                        "<3>[   13.000000] hub 2-0:1.0: hub_events state 7\n"
                        f"<4>[   14.000000] cfg80211: deauth from {phone.upper()}\n")
        self.env.update(WAA_OEM_LOG=str(oem), WAA_KLOG_FILE=str(klog))
        self.run_fixture("snapshot", "incident")
        snap = (self.root / "volatile.snap").read_text()
        oem_part = snap[snap.index("[oem]\n"):snap.index("[kernel]\n")]
        kernel_part = snap[snap.index("[kernel]\n"):snap.index("[decisions]\n")]
        self.assertRegex(snap, r"\nclock mono_ms=\d+ realtime_ms=\d+ boottime_ms=\d+\n")
        self.assertIn("hostapd[900] Info (: ) wlan0: STA xx:xx:xx:xx:xx:xx IEEE 802.11: associated", oem_part)
        self.assertIn("AA Wireless connected", oem_part)
        self.assertIn("newest projection line", oem_part)
        self.assertIn("wlcore: down", oem_part)
        self.assertIn("matched_lines=4 redacted_lines=1", oem_part)
        for absent in ("GUI_SCHEDMAINT", "unrelated state", "partial line", "hub_events", key):
            self.assertNotIn(absent, snap)
        self.assertIn("wlcore: firmware booted", kernel_part)
        self.assertIn("deauth from xx:xx:xx:xx:xx:xx", kernel_part)
        self.assertNotIn("hub_events", kernel_part)
        self.assertNotIn(phone, snap.lower())
        # A dense log stays inside the section budget and keeps the newest lines.
        oem.write_text("".join(f"00:00:{i % 60:02}.000 BLM_AAPA[777] Info (a.c:1 f) line {i}\n"
                               for i in range(20000)))
        self.run_fixture("snapshot", "dense")
        snap = (self.root / "volatile.snap").read_text()
        oem_part = snap[snap.index("[oem]\n"):snap.index("[kernel]\n")]
        self.assertLessEqual(len(oem_part.encode()), 16384 + 64)
        self.assertIn("line 19999\n", oem_part)
        self.assertLessEqual(len(snap.encode()), 65536)

    def test_credentials_mix_hwrng_and_separate_ssid_draw(self):
        # adv1 C6 (opus-a F3): key = SHA-256 over urandom and the hardware RNG,
        # SSID suffix = SHA-256 over separate urandom bytes.
        urandom, hwrng = bytes(range(1, 37)), bytes(range(100, 132))
        (self.root / "urandom").write_bytes(urandom)
        (self.root / "hwrng").write_bytes(hwrng)
        self.env.update(WAA_URANDOM=str(self.root / "urandom"), WAA_HWRNG=str(self.root / "hwrng"))
        out = subprocess.run([FIXTURE, "credentials", "-"], cwd=self.root, env=self.env,
                             capture_output=True, text=True, check=True).stdout.split()
        key = hashlib.sha256(b"waa-key\0" + urandom[:20] + hwrng).hexdigest()[:32]
        ssid = "Mazda-AA-" + hashlib.sha256(b"waa-ssid\0" + urandom[20:]).hexdigest()[:8]
        self.assertEqual(out, [ssid, key])
        self.assertIn("credentials_generated hwrng_bytes=32", (self.root / "daemon.log").read_text())
        self.assertEqual((self.root / "credentials").read_text(), f"{ssid}\n{key}\n")
        # Without a hardware RNG the key still comes from urandom alone.
        (self.root / "credentials").unlink()
        self.env["WAA_HWRNG"] = str(self.root / "absent")
        out = subprocess.run([FIXTURE, "credentials", "-"], cwd=self.root, env=self.env,
                             capture_output=True, text=True, check=True).stdout.split()
        self.assertEqual(out[1], hashlib.sha256(b"waa-key\0" + urandom[:20]).hexdigest()[:32])
        self.assertIn("credentials_generated hwrng_bytes=-1", (self.root / "daemon.log").read_text())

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

    def test_reclaimed_legacy_segment_keeps_the_combined_cap(self):
        # codex-b #6: a legacy 32 KiB sealed log let the active one grow to
        # ~2.47 MiB; a verified export reclaims the small segment, the large
        # log rotates into the sealed slot and the next one must take the rest.
        old, active = self.root / "daemon.log.1", self.root / "daemon.log"
        active.write_bytes(b"b" * 2588299)
        self.run_fixture("burst")
        self.assertEqual(old.stat().st_size, 2588299)
        self.assertLessEqual(active.stat().st_size + old.stat().st_size, 2560 * 1024)
        self.assertEqual(active.read_bytes().count(b"log_capacity_reached"), 1)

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
