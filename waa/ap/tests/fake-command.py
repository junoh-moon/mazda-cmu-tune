#!/usr/bin/env python3
import os, sys, time, socket
from pathlib import Path

d = Path(os.environ["FIXTURE"])
name = Path(sys.argv[0]).name
args = sys.argv[1:]
cmd = " ".join(args)
with (d / "calls").open("a") as out:
    print(name, cmd, file=out)
if name == "busybox":
    assert args[:5] == ["timeout", "-t", "2", "-s", "KILL"]
    os.execvp(args[5], args[5:])
elif name == "iptables":
    p = d / "rules"
    rules = p.read_text().splitlines()
    rule = " ".join(args[1:])
    if args[0] == "-S":
        print("-P INPUT DROP")
    elif args[0] == "-C":
        sys.exit(0 if rule in rules else 1)
    elif args[0] == "-A":
        p.write_text("".join(r + "\n" for r in rules + [rule]))
    elif args[0] == "-D" and (d / "block-delete").exists():
        sys.exit(2)
    elif args[0] == "-D":
        rules.remove(rule)
        p.write_text("".join(r + "\n" for r in rules))
    else:
        sys.exit(2)
elif name == "ip":
    address = d / "address"
    if "add" in args:
        address.touch()
    elif "del" in args:
        address.unlink()
    elif "address" in args:
        (d / "sys/address").write_text(args[-1] + "\n")
    elif "addr" in args and address.exists():
        print("5: wlan0    inet 192.168.53.1/24 scope global wlan0")
elif name == "iw":
    print("Interface wlan0\n  type managed")
elif name == "dbus-send" and "org.freedesktop.DBus.GetNameOwner" in args:
    print(
        'method return\n   string ":'
        + ((d / "owner").read_text() if (d / "owner").exists() else "1.22")
        + '"'
    )
elif name == "dbus-send":
    assert os.environ["DBUS_SYSTEM_BUS_ADDRESS"] == "unix:path=/tmp/dbus_service_socket"
    assert args == [
        "--system",
        "--print-reply",
        "--reply-timeout=1000",
        "--dest=com.jci.blm_nms",
        "/com/jci/blm_nms",
        "com.jci.blm_nms.WIFI_GetMode",
        "int32:100",
    ]
    print("method return\n   int32 0\n   int32 " + (d / "mode").read_text())
elif name == "pidof":
    sys.exit(1)
elif name == "hostapd_cli":
    if (d / "no-beacon").exists():
        sys.exit(1)
    print("state=ENABLED\nfreq=2437\nchannel=6\nbssid[0]=02:10:20:30:40:50")
elif name == "hostapd":
    (d / "sys/address").write_text("02:10:20:30:40:51\n")
    time.sleep(90)
elif name == "udhcpd":
    if (d / "fail-dhcp").exists():
        sys.exit(1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    inode = os.fstat(s.fileno()).st_ino
    (d / "net/udp").write_text("0: 00000000:0043 0 07 0 0 0 0 0 %d\n" % inode)
    time.sleep(90)
else:
    sys.exit(2)
