"""Isolated stock-network command fixture shared by AP and daemon tests."""

import os
import time
from pathlib import Path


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
    )


def wait_worker(worker, predicate, label, timeout=30):
    deadline = time.monotonic() + timeout
    while worker.poll() is None:
        if predicate():
            return
        if time.monotonic() >= deadline:
            raise AssertionError("timed out waiting for " + label)
        time.sleep(0.05)
    raise AssertionError(f"AP worker exited {worker.returncode} waiting for {label}")
