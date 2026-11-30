"""Isolated stock-network command fixture shared by AP and daemon tests."""

import os
import time
from pathlib import Path


def kernel_one():
    """A sysctl file of the running kernel whose value is 1."""
    for name in ("tcp_sack", "tcp_window_scaling", "tcp_moderate_rcvbuf", "tcp_timestamps"):
        path = Path("/proc/sys/net/ipv4") / name
        try:
            if path.read_text().strip() == "1":
                return path
        except OSError:
            pass
    raise AssertionError("no kernel sysctl reading 1 found to stand for wlan0's disable_ipv6")


def radio_fixture(d):
    for name in ("ap", "var", "sys", "net", "bin"):
        (d / name).mkdir(mode=0o700, exist_ok=True)
    # As on the car: no start_network_ready / start_wifi_ready. The stock
    # service manager deletes them when the scripts exit; only the BLM's boot
    # file (below) stays. v1.6.0's fixture created both, so no test saw the
    # AP start wait for them forever.
    (d / "sys/flags").write_text("0x1003\n")
    (d / "sys/address").write_text("02:10:20:30:40:50\n")
    (d / "mode").write_text("0")
    (d / "rules").write_text("")
    (d / "net/udp").touch()
    (d / "var/blmnms_bootjdg").touch()
    # As on the car: IPv6 is loaded and the stock script has switched it off
    # on wlan0, so the setting file exists, reads 1, and is a KERNEL sysctl
    # file, not a regular one (a shell "read" of such a file returns failure
    # with the value in hand; v1.6.1 died there). A link to a real sysctl of
    # this kernel that reads 1 stands for it. v1.6.1's fixture had no such
    # file at all, so the check never ran in any test or in the VM.
    v6 = d / "procsys/net/ipv6/conf/wlan0/disable_ipv6"
    v6.parent.mkdir(parents=True, exist_ok=True)
    if not v6.is_symlink() and not v6.exists():
        v6.symlink_to(kernel_one())
    for name in (
        "busybox",
        "iptables",
        "ip",
        "iw",
        "dbus-send",
        "pidof",
        "hostapd_cli",
        "hostapd",
        "udhcpd",
        "dmesg",
        "ping",
    ):
        (d / "bin" / name).symlink_to(Path(__file__).with_name("fake-command.py"))
    return dict(
        os.environ,
        FIXTURE=str(d),
        PATH=f"{d}/bin:" + os.environ["PATH"],
        WAA_AP_CHECK_SECONDS="4",
        WAA_AP_RUN=str(d / "ap"),
        WAA_VAR_RUN=str(d / "var"),
        WAA_BLM_BOOT=str(d / "var/blmnms_bootjdg"),
        WAA_WLAN_SYS=str(d / "sys"),
        WAA_PROC_NET=str(d / "net"),
        WAA_PROC_SYS=str(d / "procsys"),
        WAA_DEBUGFS=str(d / "no-debugfs"),  # a wireless session never mounts the host's
    )


def wait_worker(worker, predicate, label, timeout=120):
    deadline = time.monotonic() + timeout
    while worker.poll() is None:
        if predicate():
            return
        if time.monotonic() >= deadline:
            raise AssertionError("timed out waiting for " + label)
        time.sleep(0.05)
    raise AssertionError(f"AP worker exited {worker.returncode} waiting for {label}")


def probe_clock(d, ap, drive_sleeps=False):
    """Run the shipped controller with a private /proc/uptime input."""
    copy = d / "probe" / "ap.sh"
    copy.parent.mkdir()
    (copy.parent / "lib.sh").symlink_to(ap.with_name("lib.sh"))
    source = ap.read_text()
    assert source.count("< /proc/uptime") == 1, "probe uptime input changed"
    source = source.replace("< /proc/uptime", '< "$FIXTURE/probe-uptime"')
    if drive_sleeps:
        # ash can dispatch sleep internally. Route this shell's waits through
        # the same uptime device as the mocked radio and flash operations.
        head, body = source.split("\n", 1)
        source = head + '\nsleep() { "$FIXTURE/bin/clock-sleep" "$@"; }\n' + body
        (d / "bin/clock-sleep").symlink_to(Path(__file__).with_name("clock_sleep.py"))
    copy.write_text(source)
    copy.chmod(0o700)
    return copy
