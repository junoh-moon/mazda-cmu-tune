"""The full guard loop must ignore packet counters and relinquish on a real change."""
import os
from pathlib import Path
import socket
import subprocess
import sys
import time
import tempfile

for change, reason in [("changed", "filter table changed"), ("new-owner", "NMS owner or mode")]:
    with tempfile.TemporaryDirectory(prefix="waa-g-") as root:
        d = Path(root)
        (d / "control").mkdir()
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as ap, socket.socket(
            socket.AF_INET, socket.SOCK_DGRAM
        ) as dhcp:
            inode = os.fstat(dhcp.fileno()).st_ino
            (d / "udp").write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {inode}\n")
            ap.bind(str(d / "control/wlan0"))
            ap.settimeout(6)
            with subprocess.Popen([sys.argv[1], "--ap-guard", root, ":1.7", "02:11:22:33:44:55",
                                   "2437", str(os.getpid())], cwd=d, stderr=subprocess.PIPE) as p:
                try:
                    for _ in range(2):
                        buf, peer = ap.recvfrom(32)
                        assert buf == b"STATUS"
                        ap.sendto(b"state=ENABLED\nfreq=2437\nbssid[0]=02:11:22:33:44:55\n", peer)
                    (d / change).touch()
                    if change == "changed":
                        # The edit can race the current sample; answer a subsequent STATUS if needed.
                        ap.settimeout(.2)
                        deadline = time.monotonic() + 6
                        while p.poll() is None and time.monotonic() < deadline:
                            try:
                                _, peer = ap.recvfrom(32)
                                ap.sendto(b"state=ENABLED\nfreq=2437\nbssid[0]=02:11:22:33:44:55\n", peer)
                            except TimeoutError:
                                pass
                    _, err = p.communicate(timeout=6)
                    assert p.returncode == 1 and reason.encode() in err, err
                finally:
                    if p.poll() is None:
                        p.kill()
print("PASS native guard: hostapd datagram, DHCP inode, counter changes, firewall edit and NMS takeover")
