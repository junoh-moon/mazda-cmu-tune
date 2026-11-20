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


def scripted(fixture):
    """Pop the next scripted answer, if a script file exists."""
    path = d / fixture
    if not path.exists():
        return None
    lines = path.read_text().splitlines()
    if not lines:
        return None
    path.write_text("".join(line + "\n" for line in lines[1:]))
    return lines[0]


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
    if scripted("owner-script") == "absent":
        print("Error org.freedesktop.DBus.Error.NameHasNoOwner: no owner", file=sys.stderr)
        sys.exit(1)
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
    step = scripted("blm-script")
    if step == "fail":
        sys.exit(1)
    if step == "slow":  # what "busybox timeout -t 2 -s KILL" leaves of a late reply
        time.sleep(2)
        sys.exit(137)
    if step:
        result, mode = step.split()
    else:
        result = (d / "result").read_text() if (d / "result").exists() else "0"
        mode = (d / "mode").read_text()
    print(f"method return\n   int32 {result}\n   int32 " + mode)
elif name == "pidof":
    sys.exit(0 if (d / "other-daemon").exists() else 1)
elif name == "hostapd_cli":
    assert args == ["-p", str(d / "ap/control"), "-i", "wlan0", "status"]
    if (d / "no-beacon").exists():
        sys.exit(1)
    state = (d / "hostapd-state").read_text().strip() if (d / "hostapd-state").exists() else "ENABLED"
    print(f"state={state}\nfreq=2437\nchannel=6\nbssid[0]=02:10:20:30:40:50", flush=True)
    if state == "COUNTRY_UPDATE":
        (d / "country-status-read").touch()
elif name == "hostapd":
    assert args == [str(d / "ap/hostapd.conf")]
    (d / "hostapd-stdin").write_text(os.readlink("/proc/self/fd/0"))
    if (d / "fail-hostapd").exists():
        sys.exit(42)
    if (d / "hostapd-state").exists():  # never enabled: exit during readiness
        while not (d / "country-status-read").exists():
            time.sleep(.025)
        sys.exit(3)
    (d / "kind").write_text("AP")
    (d / "sys/address").write_text("02:10:20:30:40:51\n")
    ctrl = d / "ap/control"
    ctrl.mkdir(exist_ok=True)
    endpoint = ctrl / "wlan0"
    endpoint.unlink(missing_ok=True)
    # Like the stock 2.6 build: silent stdout; AP-STA-* only to ATTACHed monitors.
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
        s.bind(str(endpoint))
        while True:
            msg, peer = s.recvfrom(64)
            if msg == b"ATTACH":
                s.sendto(b"OK\n", peer)
                if (d / "sta-event").exists():
                    s.sendto(b"<3>" + (d / "sta-event").read_bytes().strip(), peer)
            elif msg == b"STATUS":
                stations = (
                    (d / "stations").read_text().strip()
                    if (d / "stations").exists()
                    else "0"
                )
                s.sendto(
                    f"num_sta[0]={stations}\nstate=ENABLED\nfreq=2437\nchannel=6\nbssid[0]=02:10:20:30:40:50\n".encode(),
                    peer,
                )
elif name == "dmesg":
    if (d / "dmesg").exists():
        print((d / "dmesg").read_text(), end="")
elif name == "udhcpd":
    assert args == ["-f", str(d / "ap/dhcp.conf")]
    if (d / "fail-dhcp").exists():
        sys.exit(1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    inode = os.fstat(s.fileno()).st_ino
    (d / "net/udp").write_text("0: 00000000:0043 0 07 0 0 0 0 0 %d\n" % inode)
    # Like udhcpd -f: runs until stopped (ap.sh sends TERM). The old fixed
    # 90 s lifetime ended every longer harness session (adv2 E7).
    while (d / "net").is_dir():  # also ends with the test's temporary directory
        time.sleep(1)
else:
    sys.exit(2)
