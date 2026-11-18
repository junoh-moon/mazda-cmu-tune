"""The full guard loop must ignore packet counters and relinquish on a real change."""

import os
from pathlib import Path
import socket
import subprocess
import sys
import time
import tempfile

for change, reason in [
    ("changed", "filter table changed"),
    ("new-owner", "NMS owner or mode"),
]:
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
            (d / "session").touch()
            (d / "unknown").touch()
            with subprocess.Popen(
                [
                    sys.argv[1],
                    "--ap-guard",
                    root,
                    ":1.22",
                    "02:10:20:30:40:50",
                    "2437",
                    str(os.getpid()),
                ],
                cwd=d,
                stderr=subprocess.PIPE,
            ) as p:
                try:
                    for sample in range(4):
                        buf, peer = ap.recvfrom(32)
                        assert buf == b"STATUS"
                        if sample == 1:
                            continue  # one STATUS datagram is lost
                        (d / "unknown").unlink(missing_ok=True)
                        ap.sendto(
                            f"num_sta[0]={0 if sample == 3 else sample}\nstate=ENABLED\nfreq=2437\nbssid[0]=02:10:20:30:40:50\n".encode(),
                            peer,
                        )
                    (d / change).touch()
                    if change == "changed":
                        # The edit can race the current sample; answer a subsequent STATUS if needed.
                        ap.settimeout(0.2)
                        deadline = time.monotonic() + 6
                        while p.poll() is None and time.monotonic() < deadline:
                            try:
                                _, peer = ap.recvfrom(32)
                                ap.sendto(
                                    b"state=ENABLED\nfreq=2437\nbssid[0]=02:10:20:30:40:50\n",
                                    peer,
                                )
                            except TimeoutError:
                                pass
                    _, err = p.communicate(timeout=6)
                    assert b"stations=0 change=baseline" in err, err
                    assert b"stations=2 change=join" in err and b"stations=0 change=leave" in err, err
                    assert p.returncode == 1 and reason.encode() in err, err
                finally:
                    if p.poll() is None:
                        p.kill()
print(
    "PASS native guard: hostapd datagram, DHCP inode, counter changes, firewall edit and NMS takeover"
)

# A definite radio mismatch releases immediately; three consecutive missing
# STATUS replies release only on the third sample (each creates a fresh peer).
for lose_replies in (False, True):
    with tempfile.TemporaryDirectory(prefix="waa-g-") as root:
        d = Path(root)
        (d / "control").mkdir()
        (d / "session").touch()
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as ap, socket.socket(
            socket.AF_INET, socket.SOCK_DGRAM
        ) as dhcp:
            inode = os.fstat(dhcp.fileno()).st_ino
            (d / "udp").write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {inode}\n")
            ap.bind(str(d / "control/wlan0"))
            ap.settimeout(6)
            with subprocess.Popen(
                [
                    sys.argv[1],
                    "--ap-guard",
                    root,
                    ":1.22",
                    "02:10:20:30:40:50",
                    "2437",
                    str(os.getpid()),
                ],
                cwd=d,
                stderr=subprocess.PIPE,
            ) as p:
                try:
                    peers = set()
                    for _ in range(3 if lose_replies else 1):
                        msg, peer = ap.recvfrom(32)
                        assert msg == b"STATUS" and peer not in peers
                        peers.add(peer)
                        if not lose_replies:
                            ap.sendto(b"state=DISABLED\n", peer)
                    _, err = p.communicate(timeout=2)
                    reason = (
                        b"hostapd unknown limit" if lose_replies else b"hostapd STATUS"
                    )
                    assert p.returncode == 1 and reason in err, err
                finally:
                    if p.poll() is None:
                        p.kill()
print("PASS native guard consecutive unknown limit and definite mismatch")
