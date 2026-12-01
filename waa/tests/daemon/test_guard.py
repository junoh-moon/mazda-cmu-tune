"""The full guard loop must ignore packet counters and relinquish on a real change."""

import os
from pathlib import Path
import signal
import select
import socket
import subprocess
import sys
import time
import tempfile


class Hostapd:
    """Like the stock hostapd 2.6 build: nothing on stdout, an OK to ATTACH and
    AP-STA-* events only on the attached control socket."""

    def __init__(self, sock):
        self.sock, self.monitors = sock, []

    def recv(self):
        while True:
            msg, peer = self.sock.recvfrom(64)
            if msg == b"ATTACH":
                self.monitors.append(peer)
                self.sock.sendto(b"OK\n", peer)
                continue
            return msg, peer

    def event(self, text):
        for peer in self.monitors:
            self.sock.sendto(b"<3>" + text.encode(), peer)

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
                ap = Hostapd(ap)
                try:
                    for sample in range(4):
                        buf, peer = ap.recv()
                        assert buf == b"STATUS"
                        if sample == 1:
                            continue  # one STATUS datagram is lost
                        (d / "unknown").unlink(missing_ok=True)
                        ap.sock.sendto(
                            f"num_sta[0]={0 if sample == 3 else sample}\nstate=ENABLED\nfreq=2437\nbssid[0]=02:10:20:30:40:50\n".encode(),
                            peer,
                        )
                    (d / change).touch()
                    if change == "changed":
                        # The edit can race the current sample; answer a subsequent STATUS if needed.
                        ap.sock.settimeout(0.2)
                        deadline = time.monotonic() + 6
                        while p.poll() is None and time.monotonic() < deadline:
                            try:
                                _, peer = ap.recv()
                                ap.sock.sendto(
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

# S135: the guard journals its own identity (pid and start ticks) beside its
# start, as the worker journals hostapd and the DHCP child; the daemon's
# ap_cpu row reads it. The write is unconditional at entry, before any look.
with tempfile.TemporaryDirectory(prefix="waa-g-") as root:
    d = Path(root)
    with subprocess.Popen(
        [sys.argv[1], "--ap-guard", root, ":1.22", "02:10:20:30:40:50", "2437", str(os.getpid())],
        cwd=d,
        stderr=subprocess.PIPE,
    ) as p:
        deadline = time.monotonic() + 5
        while not (d / "guard.child").exists() and time.monotonic() < deadline:
            time.sleep(0.02)
        identity = (d / "guard.child").read_text().split()
        assert int(identity[0]) == p.pid, identity
        born = Path(f"/proc/{p.pid}/stat").read_text().rsplit(") ", 1)[1].split()[19]
        assert int(identity[1]) == int(born), (identity, born)
        p.kill()
        p.wait(5)
print("PASS guard journals guard.child before its first look")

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
                ap = Hostapd(ap)
                try:
                    peers = set()
                    for _ in range(3 if lose_replies else 1):
                        msg, peer = ap.recv()
                        assert msg == b"STATUS" and peer not in peers
                        peers.add(peer)
                        if not lose_replies:
                            ap.sock.sendto(b"state=DISABLED\n", peer)
                    _, err = p.communicate(timeout=2)
                    reason = (
                        b"hostapd unknown limit" if lose_replies else b"hostapd STATUS"
                    )
                    assert p.returncode == 1 and reason in err, err
                finally:
                    if p.poll() is None:
                        p.kill()
print("PASS native guard consecutive unknown limit and definite mismatch")


def guard(root, **kw):
    return subprocess.Popen(
        [sys.argv[1], "--ap-guard", root, ":1.22", "02:10:20:30:40:50", "2437", str(os.getpid())],
        cwd=root, stderr=subprocess.PIPE, **kw)


STATUS = b"num_sta[0]=1\nstate=ENABLED\nfreq=2437\nbssid[0]=02:10:20:30:40:50\n"
PHONE = "6a:11:22:33:44:55"

# adv1 C2: station events from the attached control socket (rate-limited, no
# MAC), the first AP-subnet neighbour, and the receiver rule's packet count.
with tempfile.TemporaryDirectory(prefix="waa-g-") as root:
    d = Path(root)
    (d / "control").mkdir()
    (d / "session").touch()
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock, socket.socket(
        socket.AF_INET, socket.SOCK_DGRAM
    ) as dhcp:
        inode = os.fstat(dhcp.fileno()).st_ino
        (d / "udp").write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {inode}\n")
        sock.bind(str(d / "control/wlan0"))
        sock.settimeout(6)
        ap = Hostapd(sock)
        (d / "dhcp.log").write_text("".join(f"udhcpd: sending OFFER of 192.168.53.{100 + i % 6}\n"
                                            for i in range(4000)) + "newest dhcp line\n")
        dhcp_size = (d / "dhcp.log").stat().st_size
        with guard(root) as p:
            try:
                _, peer = ap.recv()
                assert ap.monitors, "no ATTACH before the first STATUS"
                ap.sock.sendto(STATUS, peer)
                ap.event("AP-STA-POSSIBLE-PSK-MISMATCH " + PHONE)
                ap.event("AP-STA-CONNECTED " + PHONE)
                for i in range(12):
                    ap.event("AP-STA-DISCONNECTED " + PHONE)
                ap.event("AP-STA-CONNECTED 02:99:88:77:66:55")
                (d / "arp").write_text(
                    "IP address       HW type     Flags       HW address            Mask     Device\n"
                    f"10.0.0.7         0x1         0x2         {PHONE}     *        eth0\n"
                    f"192.168.53.100   0x1         0x2         {PHONE}     *        wlan0\n")
                (d / "syn").touch()
                _, peer = ap.recv()
                ap.sock.sendto(STATUS, peer)
                _, peer = ap.recv()
                ap.sock.sendto(STATUS, peer)
                (d / "stop").touch()
                _, err = p.communicate(timeout=8)
                capped = (d / "dhcp.log").read_text()
            finally:
                if p.poll() is None:
                    p.kill()
    text = err.decode()
    assert p.returncode == 0, text
    assert "sta event=psk-mismatch sta=1 suppressed=0" in text, text
    assert "sta event=connected sta=1 suppressed=0" in text, text
    assert text.count("sta event=") == 8, text  # burst bound
    assert "sta_summary connected=2 disconnected=12 psk_mismatch=1 rejected=0 ap_disabled=0 suppressed=7 stations=2 events=attached" in text, text
    assert "arp_first seen=1 flags=0x2" in text and text.count("arp_first") == 1, text
    assert "192.168.53.100" not in text and "10.0.0.7" not in text and "arp_first ip=" not in text, text
    assert "receiver_rule packets=3 at=first-nonzero" in text, text
    assert "receiver_rule packets=3 at=release" in text, text
    assert PHONE not in text and "6a:11" not in text, text
    # adv1 C5: the child's log on the RAM disk is capped in place.
    assert capped.startswith(f"waa-ap: discarded_bytes={dhcp_size - len(capped) + len(capped.splitlines()[0]) + 1}\n"), capped[:80]
    assert capped.endswith("newest dhcp line\n") and len(capped) <= 16 * 1024 + 64, len(capped)
    assert "child_log_capped file=dhcp.log discarded_bytes=" in text, text
print("PASS native guard: attached hostapd events without MACs, ARP first neighbour, receiver rule counter")

# adv1 C2/B6: the guard stops by itself when its owner's pipe has no reader,
# with SIGPIPE ignored as the daemon passes it on.
def owner_gone(writable):
    with tempfile.TemporaryDirectory(prefix="waa-g-") as root:
        d = Path(root)
        state = d if writable else d / "persist"
        if not writable:
            state.mkdir(mode=0o500)
        (d / "control").mkdir()
        (d / "session").touch()
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock, socket.socket(
            socket.AF_INET, socket.SOCK_DGRAM
        ) as dhcp:
            inode = os.fstat(dhcp.fileno()).st_ino
            (d / "udp").write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {inode}\n")
            sock.bind(str(d / "control/wlan0"))
            sock.settimeout(6)
            ap = Hostapd(sock)
            # adv3 D5: another boot's record is dropped at guard start, this boot's kept.
            boot = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
            if writable:
                (d / "daemon.died").write_text(f"daemon_gone boot=0ld-b00t mono_ms=1\ndaemon_gone boot={boot} mono_ms=2\n")
            with guard(root, preexec_fn=lambda: signal.signal(signal.SIGPIPE, signal.SIG_IGN),
                       env=dict(os.environ, WAA_STATE=str(state))) as p:
                try:
                    _, peer = ap.recv()
                    ap.sock.sendto(STATUS, peer)
                    _, peer = ap.recv()  # first loop sample: the guard is running
                    ap.sock.sendto(STATUS, peer)
                    time.sleep(0.3)
                    p.stderr.close()
                    p.wait(timeout=3)
                finally:
                    if p.poll() is None:
                        p.kill()
                        p.wait()
                        raise AssertionError("guard kept running without its owner")
            assert p.returncode == 1, p.returncode
            # adv2 E6: a durable record, since the release row went to a dead pipe.
            if not writable:
                assert not (state / "daemon.died").exists()
                assert (d / "archives-kept").read_text() == "daemon-gone\n"
                return
            died = (d / "daemon.died").read_text()
            assert "0ld-b00t" not in died and died.startswith(f"daemon_gone boot={boot} mono_ms=2\n"), died
            assert died.count("\n") == 2 and died.splitlines()[1].startswith(f"daemon_gone boot={boot} mono_ms="), died
            # adv4 E2: the guard also keeps the OEM archives around the death.
            assert (d / "archives-kept").read_text() == "daemon-gone\n"


# adv5 codex-b 2b: a state directory that refuses file creation (read-only or
# full persist) must not cost the archive keep.
for writable in (True, False):
    owner_gone(writable)
print("PASS native guard stops when its owner is gone and leaves daemon.died")


# adv5 E11: the supervisor's parent-death trap touches stop; a guard that
# sees stop before the pipe error must still record the death and keep the
# archives. Stop is present from the start, so the stop branch comes first
# deterministically; a living owner keeps it an orderly stop.
def stop_first(owner_alive):
    with tempfile.TemporaryDirectory(prefix="waa-g-") as root:
        d = Path(root)
        (d / "control").mkdir()
        (d / "session").touch()
        (d / "stop").touch()
        r, w = os.pipe()
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock, socket.socket(
            socket.AF_INET, socket.SOCK_DGRAM
        ) as dhcp:
            inode = os.fstat(dhcp.fileno()).st_ino
            (d / "udp").write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {inode}\n")
            sock.bind(str(d / "control/wlan0"))
            p = subprocess.Popen(
                [sys.argv[1], "--ap-guard", root, ":1.22", "02:10:20:30:40:50", "2437", str(os.getpid())],
                cwd=root, stderr=w, env=dict(os.environ, WAA_STATE=root),
                preexec_fn=lambda: signal.signal(signal.SIGPIPE, signal.SIG_IGN))
            os.close(w)
            if not owner_alive:
                os.close(r)
            try:
                p.wait(timeout=8)  # the first loop pass finds stop
            finally:
                if p.poll() is None:
                    p.kill()
                    p.wait()
            err = b""
            if owner_alive:
                with os.fdopen(r, "rb") as f:
                    err = f.read()
        if owner_alive:
            assert p.returncode == 0, (p.returncode, err)
            assert not (d / "daemon.died").exists() and not (d / "archives-kept").exists()
            assert b"guard releasing AP" not in err, err
        else:
            assert p.returncode == 1, p.returncode
            died = (d / "daemon.died").read_text()
            assert died.count("\n") == 1 and died.startswith("daemon_gone boot="), died
            assert (d / "archives-kept").read_text() == "daemon-gone\n"


for owner_alive in (False, True):
    stop_first(owner_alive)
print("PASS native guard records a death seen through stop first; a living owner's stop stays orderly")


# An INSTALL can replace the payload in the same boot and leave an old marker on the RAM disk.
# The guard still checks the configured frequency.
with tempfile.TemporaryDirectory(prefix="waa-g-") as root:
    d = Path(root)
    (d / "control").mkdir()
    (d / "session").touch()
    (d / "chsw.freq").write_text("2412\n")
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock, socket.socket(
        socket.AF_INET, socket.SOCK_DGRAM
    ) as dhcp:
        inode = os.fstat(dhcp.fileno()).st_ino
        (d / "udp").write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {inode}\n")
        sock.bind(str(d / "control/wlan0"))
        sock.settimeout(6)
        ap = Hostapd(sock)
        with guard(root) as p:
            _, peer = ap.recv()
            ap.sock.sendto(STATUS, peer)
            _, peer = ap.recv()  # first loop sample
            ap.sock.sendto(STATUS, peer)
            (d / "wake").touch()
            _, peer = ap.recv()
            ap.sock.sendto(STATUS.replace(b"freq=2437", b"freq=2412"), peer)
            try:
                _, err = p.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                (d / "stop").touch()
                _, err = p.communicate(timeout=8)
    text = err.decode()
    assert p.returncode == 1 and "hostapd STATUS" in text, (p.returncode, text)
print("PASS native guard rejects a frequency mismatch despite a stale chsw.freq")

# The guard watches the fast process's lifetime alongside the AP events.
# Its replacement must own the UDP inode with the journaled pid/start ticks:
# a journal with wrong ticks is never adopted, and the right ticks do not make
# a process without the port-67 socket ready.
with tempfile.TemporaryDirectory(prefix="waa-dhcp-g-") as root:
    d = Path(root)
    (d / "control").mkdir()
    os.mkfifo(d / "dhcp.life", 0o600)
    life = os.open(d / "dhcp.life", os.O_RDWR)
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as endpoint, socket.socket(
            socket.AF_INET, socket.SOCK_DGRAM
        ) as initial, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as stock:
            endpoint.bind(str(d / "control/wlan0"))
            endpoint.settimeout(2)
            ap = Hostapd(endpoint)
            old_inode = os.fstat(initial.fileno()).st_ino
            stock_inode = os.fstat(stock.fileno()).st_ino
            table = d / "udp"
            table.write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {old_inode}\n")
            env = dict(os.environ, WAA_DHCP_FAST="yes")
            with guard(root, env=env, stdout=subprocess.PIPE) as native, subprocess.Popen(
                [sys.executable, "-c", "import signal; signal.pause()"],
                pass_fds=(stock.fileno(),),
            ) as replacement:
                try:
                    _, peer = ap.recv()
                    endpoint.sendto(STATUS, peer)
                    os.close(life)
                    life = -1
                    assert select.select([native.stdout], [], [], 2)[0], (
                        "guard did not request fallback when the DHCP lifetime FIFO closed"
                    )
                    assert native.stdout.readline() == b"fallback hup\n", (
                        "the fallback request must name the FIFO hang-up"
                    )
                    ticks = Path(f"/proc/{replacement.pid}/stat").read_text().rsplit(") ", 1)[1].split()[19]
                    stock.close()
                    initial.close()
                    child = d / "dhcp.child.tmp"

                    def journal(pid, born):
                        # The rename is the guard's IN_MOVED_TO wake; the STATUS
                        # request of that pass arrives after the replacement
                        # check has run, so the answer ends the sample.
                        child.write_text(f"{pid} {born}\n")
                        child.replace(d / "dhcp.child")
                        _, peer = ap.recv()
                        endpoint.sendto(STATUS, peer)

                    # Wrong start ticks must not adopt the replacement even
                    # though the table names a socket it owns.
                    table.write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {stock_inode}\n")
                    journal(replacement.pid, int(ticks) + 1)
                    assert not select.select([native.stdout], [], [], 0.3)[0], (
                        "guard adopted a replacement with wrong start ticks"
                    )
                    # The right ticks adopt it, but the old inode names no socket
                    # of the replacement: still not ready.
                    table.write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {old_inode}\n")
                    journal(replacement.pid, ticks)
                    assert not select.select([native.stdout], [], [], 0.3)[0], (
                        "guard called a replacement ready without its socket"
                    )
                    # Both right: the journaled process owns the socket the
                    # table names, and ready arrives without the deadline.
                    table.write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {stock_inode}\n")
                    journal(replacement.pid, ticks)
                    assert select.select([native.stdout], [], [], 2)[0], (
                        "guard did not accept the live journal and socket"
                    )
                    assert native.stdout.readline() == b"ready\n"
                    replacement.kill()
                    replacement.wait()
                    (d / "session").touch()
                    # One STATUS may already be in flight on the old sample.
                    try:
                        _, peer = ap.recv()
                        endpoint.sendto(STATUS, peer)
                    except TimeoutError:
                        pass
                    _, err = native.communicate(timeout=4)
                    assert native.returncode == 1 and b"DHCP socket" in err, err
                finally:
                    if native.poll() is None:
                        native.kill()
                    if replacement.poll() is None:
                        replacement.kill()
    finally:
        if life >= 0:
            os.close(life)
print("PASS native guard adopts only a journal with live ticks and its socket")


# One unreadable DHCP socket sample must not replace a healthy fast child:
# master tolerates the same three consecutive misses. A gone socket still
# replaces the child at once.
with tempfile.TemporaryDirectory(prefix="waa-dhcp-t-") as root:
    d = Path(root)
    (d / "control").mkdir()
    os.mkfifo(d / "dhcp.life", 0o600)
    life = os.open(d / "dhcp.life", os.O_RDWR)
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as endpoint, socket.socket(
            socket.AF_INET, socket.SOCK_DGRAM
        ) as dhcp:
            endpoint.bind(str(d / "control/wlan0"))
            endpoint.settimeout(8)
            ap = Hostapd(endpoint)
            (d / "udp").write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {os.fstat(dhcp.fileno()).st_ino}\n")
            env = dict(os.environ, WAA_DHCP_FAST="yes")
            with guard(root, env=env, stdout=subprocess.PIPE) as native:
                try:
                    _, peer = ap.recv()  # the main loop's first, healthy pass
                    endpoint.sendto(STATUS, peer)
                    hidden = d / "udp.hidden"

                    def sample():
                        # A dhcp.child rename wakes the guard at once; its STATUS
                        # request ends the pass that read the table.
                        (d / "dhcp.child.tmp").write_text("1 1\n")
                        (d / "dhcp.child.tmp").replace(d / "dhcp.child")
                        _, peer = ap.recv()
                        endpoint.sendto(STATUS, peer)

                    (d / "udp").rename(hidden)
                    sample()  # an unreadable sample: one miss, no fallback
                    hidden.rename(d / "udp")
                    sample()  # healthy again: the streak resets
                    sample()
                    assert not select.select([native.stdout], [], [], 0.3)[0], (
                        "one unreadable socket sample replaced the native child"
                    )
                    # Two more hidden passes after the tolerated one: the second
                    # and the third consecutive miss. The fallback request comes
                    # on the third, not before.
                    (d / "udp").rename(hidden)
                    sample()
                    sample()
                    assert not select.select([native.stdout], [], [], 0.3)[0], (
                        "the second unreadable socket sample replaced the native child"
                    )
                    sample()  # the third consecutive miss: fallback
                    assert select.select([native.stdout], [], [], 2)[0], (
                        "the third unreadable socket sample did not replace the native child"
                    )
                    assert native.stdout.readline() == b"fallback unknown\n", (
                        "the fallback request must name the unknown streak"
                    )
                    out, err = native.communicate(timeout=8)
                finally:
                    if native.poll() is None:
                        (d / "stop").touch()
                        try:
                            native.wait(4)
                        except subprocess.TimeoutExpired:
                            native.kill()
                            native.wait()
        assert native.returncode == 1 and b"DHCP fallback timeout" in err and b"DHCP sample unknown" in err, (native.returncode, err)
    finally:
        os.close(life)
print("PASS native guard tolerates unreadable samples and falls back on the third")

with tempfile.TemporaryDirectory(prefix="waa-dhcp-t-") as root:
    d = Path(root)
    (d / "control").mkdir()
    os.mkfifo(d / "dhcp.life", 0o600)
    life = os.open(d / "dhcp.life", os.O_RDWR)
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as endpoint, socket.socket(
            socket.AF_INET, socket.SOCK_DGRAM
        ) as dhcp:
            endpoint.bind(str(d / "control/wlan0"))
            endpoint.settimeout(8)
            ap = Hostapd(endpoint)
            (d / "udp").write_text(f"0: 00000000:0043 0 07 0 0 0 0 0 {os.fstat(dhcp.fileno()).st_ino}\n")
            env = dict(os.environ, WAA_DHCP_FAST="yes")
            with guard(root, env=env, stdout=subprocess.PIPE) as native:
                _, peer = ap.recv()
                endpoint.sendto(STATUS, peer)
                # No port-67 row at all: the socket is definitely gone.
                (d / "udp").write_text("")
                (d / "dhcp.child.tmp").write_text("1 1\n")
                (d / "dhcp.child.tmp").replace(d / "dhcp.child")
                _, peer = ap.recv()
                endpoint.sendto(STATUS, peer)
                assert select.select([native.stdout], [], [], 2)[0], (
                    "a gone DHCP socket did not replace the native child"
                )
                assert native.stdout.readline() == b"fallback socket\n", (
                    "the fallback request must name the gone socket"
                )
                out, err = native.communicate(timeout=8)
            assert native.returncode == 1 and b"DHCP fallback timeout" in err, (native.returncode, err)
    finally:
        os.close(life)
print("PASS native guard replaces the child at once when its socket is gone")
