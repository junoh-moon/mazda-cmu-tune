#!/usr/bin/env python3
import os, sys, time, socket
from pathlib import Path

d = Path(os.environ["FIXTURE"])
name = Path(sys.argv[0]).name
args = sys.argv[1:]
cmd = " ".join(args)
with (d / "calls").open("a") as out:
    print(name, cmd, file=out)
if name == "dbus-send":
    address = "unix:path=/tmp/dbus_service_socket"
    if args[:1] == ["--address=" + address]:
        args = args[1:]
    elif args[:1] == ["--system"] and os.getenv("DBUS_SYSTEM_BUS_ADDRESS") == address:
        args = args[1:]
    else:
        sys.exit("wrong BLM bus address")
if name == "busybox":
    assert args[:5] == ["timeout", "-t", "2", "-s", "KILL"]
    os.execvp(args[5], args[5:])
elif name == "iptables":
    p = d / "rules"
    rules = p.read_text().splitlines()
    rule = " ".join(args[1:])
    if args[0] == "-S":
        print(
            "-P INPUT "
            + ((d / "policy").read_text() if (d / "policy").exists() else "DROP")
        )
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
        address.write_text(args[args.index("add") + 1])
    elif "del" in args:
        address.unlink()
    elif args[:4] == ["link", "set", "wlan0", "down"]:
        (d / "sys/flags").write_text("0x1002\n")
    elif args[:4] == ["link", "set", "wlan0", "up"]:
        (d / "sys/flags").write_text("0x1003\n")
    elif "address" in args:
        (d / "sys/address").write_text(args[-1] + "\n")
    elif "addr" in args and address.exists():
        print("5: wlan0    inet", address.read_text() or "192.168.53.1/24", "scope global wlan0")
elif name == "iw":
    if args[-2:] == ["type", "managed"]:
        (d / "kind").write_text("managed")
    else:
        print(
            "Interface wlan0\n  type "
            + ((d / "kind").read_text() if (d / "kind").exists() else "managed")
        )
elif name == "dbus-send" and "org.freedesktop.DBus.GetNameOwner" in args:
    assert args == ["--print-reply", "--reply-timeout=1000", "--dest=org.freedesktop.DBus",
                    "/org/freedesktop/DBus", "org.freedesktop.DBus.GetNameOwner", "string:com.jci.blm_nms"]
    print(
        'method return\n   string ":'
        + ((d / "owner").read_text() if (d / "owner").exists() else "1.22")
        + '"'
    )
elif name == "dbus-send":
    if (d / "nms-timeout").exists():
        (d / "nms-timeout").unlink()
        sys.exit(1)
    assert args == [
        "--print-reply",
        "--reply-timeout=1000",
        "--dest=com.jci.blm_nms",
        "/com/jci/blm_nms",
        "com.jci.blm_nms.WIFI_GetMode",
        "int32:100",
    ]
    result = (d / "result").read_text() if (d / "result").exists() else "0"
    print(f"method return\n   int32 {result}\n   int32 " + (d / "mode").read_text())
elif name == "pidof":
    sys.exit(0 if (d / "other-daemon").exists() else 1)
elif name == "hostapd_cli":
    assert args == ["-p", str(d / "ap/control"), "-i", "wlan0", "status"]
    if (d / "no-beacon").exists():
        sys.exit(1)
    print("state=ENABLED\nfreq=2437\nchannel=6\nbssid[0]=02:10:20:30:40:50")
elif name == "hostapd":
    assert args == [str(d / "ap/hostapd.conf")]
    if (d / "fail-hostapd").exists():
        sys.exit(42)
    (d / "kind").write_text("AP")
    (d / "sys/address").write_text("02:10:20:30:40:51\n")
    ctrl = d / "ap/control"
    ctrl.mkdir(exist_ok=True)
    endpoint = ctrl / "wlan0"
    endpoint.unlink(missing_ok=True)
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
        s.bind(str(endpoint))
        while True:
            msg, peer = s.recvfrom(64)
            if msg == b"STATUS":
                stations = (
                    (d / "stations").read_text().strip()
                    if (d / "stations").exists()
                    else "0"
                )
                s.sendto(
                    f"num_sta[0]={stations}\nstate=ENABLED\nfreq=2437\nchannel=6\nbssid[0]=02:10:20:30:40:50\n".encode(),
                    peer,
                )
elif name == "udhcpd":
    assert args == ["-f", str(d / "ap/dhcp.conf")]
    if (d / "fail-dhcp").exists():
        sys.exit(1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    inode = os.fstat(s.fileno()).st_ino
    (d / "net/udp").write_text("0: 00000000:0043 0 07 0 0 0 0 0 %d\n" % inode)
    time.sleep(90)
else:
    sys.exit(2)
