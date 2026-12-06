"""The session-start window's own cost (daemon/swin.c): storage_fixture's swinbench mode runs one window of
600 samples against a station directory and the fixture's socket answer, and the window's swin_end row reports
what its samples spent (cpu=<sum us>/<max us> wall=<max us>, the first sample included) and, apart, the accept's
one lookup of the connection in /proc/net/tcp (find=<found>:<cpu us>/<wall us>; the car's table is far larger
than this fixture's, so its cost there is the car log's to show). run_arm.sh runs it under qemu-arm with the car's
libc: the per-sample microseconds back the CPU estimate in README "Session-start window".

    python3 swin_cost.py <fixture command...>
"""

from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile


def measure(command, root):
    root = Path(root)
    proc, dbg = root / "proc", root / "debug"
    (proc / "net").mkdir(parents=True, exist_ok=True)
    (proc / "net/tcp").write_text(
        "  sl  local_address rem_address   st tx_queue rx_queue\n"
        "   1: 0135A8C0:14A8 6435A8C0:C350 01 00000000:00000000 00:00000000 00000000 0 0 8 1\n")
    (proc / "net/netstat").write_text("TcpExt: TCPDSACKOldSent TCPDSACKOfoSent TCPTimeouts TCPDSACKRecv\n"
                                      "TcpExt: 4 0 10 2\n")
    (proc / "mounts").write_text(f"none {dbg} debugfs rw 0 0\n")
    sta = dbg / "ieee80211/phy0/netdev:wlan0/stations/7a:11:22:33:44:55"
    sta.mkdir(parents=True, exist_ok=True)
    (sta / "flags").write_text("AUTH\nASSOC\nAUTHORIZED\nWME\n")
    for name, value in (("rx_packets", 123456), ("rx_duplicates", 789), ("tx_retry_count", 54321),
                        ("tx_retry_failed", 67)):
        (sta / name).write_text(f"{value}\n")
    (root / "wlan/statistics").mkdir(parents=True, exist_ok=True)
    (root / "aac").mkdir(mode=0o700, exist_ok=True)
    env = dict(os.environ, WAA_PROC=str(proc), WAA_WLAN_SYS=str(root / "wlan"), WAA_DIR=str(root / "shim"),
               WAA_AP_RUN=str(root / "ap"), WAA_OEM_KEEP=str(root / "oem-keep"), WAA_AAC_DIR=str(root / "aac"),
               FIXTURE_DIAG="1")
    command = [str(Path(c).resolve()) if os.path.exists(c) else c for c in command]  # it runs in root
    run = subprocess.run([*command, "swinbench", "-"], cwd=root, env=env, capture_output=True, text=True,
                         timeout=600)
    if run.returncode:
        log = root / "daemon.log"
        raise AssertionError(f"swinbench exited {run.returncode}: {run.stdout}{run.stderr}"
                             f"{log.read_text()[-2000:] if log.exists() else '(no daemon.log)'}")
    rows = (root / "daemon.log").read_text().splitlines()
    end = [r for r in rows if " swin_end " in r]
    if len(end) != 1:
        raise AssertionError(f"swin_end rows: {end}")
    fields = dict(w.split("=", 1) for w in end[0].split()[2:] if "=" in w)
    filled, due = map(int, fields["slots"].split("/"))
    cpu_sum, cpu_max = map(int, fields["cpu"].split("/"))
    found, find = fields["find"].split(":")
    find_cpu, find_wall = map(int, find.split("/"))
    return {"rows": rows, "end": fields, "slots": filled, "due": due, "cpu_sum": cpu_sum, "cpu_max": cpu_max,
            "wall_max": int(fields["wall"]), "mean": cpu_sum / filled if filled else 0, "found": int(found),
            "find_cpu": find_cpu, "find_wall": find_wall}


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        got = measure(sys.argv[1:], tmp)
    print(f"swin sample: {got['slots']}/{got['due']} slots, cpu mean {got['mean']:.0f} us, max {got['cpu_max']} us, "
          f"wall max {got['wall_max']} us, station {got['end']['b']}; the accept's lookup "
          f"cpu {got['find_cpu']} us, wall {got['find_wall']} us")
    assert got["slots"] == got["due"] == 600, got["end"]
    assert got["found"] == 1, got["end"]
    assert re.fullmatch(r"on:\d+|off:(cpu|wall|share)@\d+", got["end"]["b"]), got["end"]
