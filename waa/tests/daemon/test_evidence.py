"""Daemon-harness evidence gates kept apart from test_daemon.py (adv2 E7).

Runs the product daemon with the real ap.sh and native guard, as
test_daemon.Trial.prepare_guard does, and checks the guard's network rows
reach daemon.log: the first AP-subnet neighbour, the receiver rule's packet
count (first non-zero and at release), and a DHCP server that does not end
a long session by itself.
"""

import os
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_daemon  # takes the daemon command line from sys.argv

wait_for = test_daemon.wait_for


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
        self.logged("ap arp_first ip=192.168.53.100 flags=0x2", 35)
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


if __name__ == "__main__":
    suite = unittest.TestLoader().loadTestsFromNames(
        [f"{Evidence.__name__}.{name}" for name in Evidence.__dict__ if name.startswith("test_")],
        sys.modules[__name__])
    sys.exit(not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful())
