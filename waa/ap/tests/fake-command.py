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


def stations():
    """Associated peers, one address a line (the phone, while it is joined)."""
    p = d / "station-list"
    return p.read_text().split() if p.exists() else []


def set_stations(peers):
    (d / "station-list").write_text("".join(p + "\n" for p in peers))


def tuned():
    """The AP configuration in force carries the tuned lines (lib.sh tuned_config)."""
    conf = d / "ap/hostapd.conf"
    return conf.exists() and "dtim_period=1" in conf.read_text().splitlines()


def uapsd():
    """The configuration in force carries the U-APSD arm's line (lib.sh uapsd_config)."""
    conf = d / "ap/hostapd.conf"
    return conf.exists() and "uapsd_advertisement_enabled=1" in conf.read_text().splitlines()


def channel1():
    """The configuration in force starts on channel 1 (challenger N1)."""
    conf = d / "ap/hostapd.conf"
    return conf.exists() and "channel=1" in conf.read_text().splitlines()


def refused():
    """What a radio that refuses the tuned lines (refuse-tuned), the U-APSD line (refuse-uapsd) or channel 1
    (refuse-ch1) does: "exit", or the state it stays in."""
    for name, has in (("refuse-uapsd", uapsd), ("refuse-ch1", channel1), ("refuse-tuned", tuned)):
        p = d / name
        if p.exists() and has():
            return p.read_text().strip()
    return None


if name == "busybox":
    assert args[0] == "timeout" and args[1] == "-t" and args[2].isdigit() and args[3:5] == ["-s", "KILL"], args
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
    if args[:1] == ["route"]:
        # ap.sh's one route call (the rto_min floor). Anything else is new to this
        # stand-in and must fail loudly (AGENTS.md, stand-ins).
        if args[1:2] != ["change"]:
            sys.exit("fake ip: unexpected route call: " + cmd)
        if (d / "route-change-fails").exists():
            print("RTNETLINK answers: No such process", file=sys.stderr)
            sys.exit(2)
    elif "add" in args:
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
    if args[:4] == ["dev", "wlan0", "station", "dump"]:
        if (d / "station-dump-fails").exists():
            sys.exit(1)
        # iw 0.9.21 (the car's /usr/sbin/iw, its format strings): these fields only,
        # no rx bitrate, retries or failures; MCS and "short GI" follow the rate.
        for peer in stations():
            print(f"Station {peer} (on wlan0)\n\tinactive time:\t304 ms\n\trx bytes:\t18816\n"
                  "\trx packets:\t75\n\ttx bytes:\t5386\n\ttx packets:\t21\n\tsignal:  \t-45 dBm\n"
                  "\ttx bitrate:\t65.0 MBit/s MCS 7 short GI")
    elif args[:4] == ["dev", "wlan0", "station", "del"]:
        if (d / "station-del-fails").exists():
            sys.exit(1)
        set_stations([p for p in stations() if p != args[4]])
    elif args[-2:] == ["type", "managed"]:
        # The car on 2026-11-22: a station still attached when the type changes
        # makes the driver send REMOVE_PEER for a stopped AP role; the firmware
        # hangs (kernel-log.txt 1064.91 s of that upload, these two lines).
        if stations():
            with (d / "dmesg").open("a") as k:
                k.write("[ 1064.912786] wl12xx: ERROR failed to initiate cmd remove peer\n"
                        "[ 1064.914055] wl12xx: Hardware recovery in progress. FW ver: Rev 7.3.10.0.142\n")
            set_stations([])
        (d / "kind").write_text("managed")
    elif args == ["phy"]:
        # The chsw preflight reads the regulatory frequencies before it
        # decides whether enough uptime budget remains to launch the sender.
        if "PROBE_PREFLIGHT_CS" in os.environ:
            cs = int(os.environ["PROBE_PREFLIGHT_CS"])
            (d / "probe-uptime").write_text(f"{100 + cs // 100}.{cs % 100:02} 0.00\n")

        if (d / "stop-at-phy").exists():  # a stop request while radio_reg reads the phy
            (d / "ap/stop").touch()
        # iw 0.9.21 layout (its format strings) for the wl12xx band object
        # (radio-codex/REPORT.md: HT20, greenfield, SGI-20, RX STBC 1, MCS 0-7;
        # 2.4 GHz only). Channels: wl12xx.ko's table has 1-14, none disabled
        # (.data+0x9c..0x270, max 25 dBm); the stock cfg80211.ko world table
        # (.rodata+0x60, the only one: no CRDA answers) caps them at 20 dBm and
        # marks 12-13 (rule 2457-2482, flags 0x180) and 14 (2474-2494, 0x181)
        # passive scanning and no IBSS. Printed as iw's info.c does: " (%.1f dBm)",
        # then the flags in one " (a, b)".
        chans = "".join(f"\t\t\t* {2407 + 5 * c} MHz [{c}] (20.0 dBm)"
                        + (" (passive scanning, no IBSS)" if c > 11 else "") + "\n"
                        for c in range(1, 14)) + "\t\t\t* 2484 MHz [14] (20.0 dBm) (passive scanning, no IBSS)\n"
        print("Wiphy phy0\n\tBand 1:\n\t\tCapabilities: 0x130\n\t\t\tHT20\n\t\t\tStatic SM Power Save\n"
              "\t\t\tRX Greenfield\n\t\t\tRX HT20 SGI\n\t\t\tRX STBC 1-stream\n\t\t\tMax AMSDU length: 3839 bytes\n"
              "\t\t\tNo DSSS/CCK HT40\n\t\tMaximum RX AMPDU length 8191 bytes (exponent: 0x000)\n"
              "\t\tMinimum RX AMPDU time spacing: No restriction (0x00)\n"
              "\t\tHT TX/RX MCS rate indexes supported: 0-7\n\t\tFrequencies:\n" + chans +
              "\t\tBitrates (non-HT):\n\t\t\t* 1.0 Mbps\n\t\t\t* 54.0 Mbps\n"
              "\tSupported interface modes:\n\t\t * IBSS\n\t\t * managed\n\t\t * AP\n", end="")
    elif args == ["reg", "get"]:
        if (d / "reg-fails").exists():
            sys.exit(1)
        # iw 0.9.21 reg.c ("country %s:", "\t(%d - %d @ %d), (", ", %d)", ", %s") over the
        # stock cfg80211.ko world table (.rodata+0x60: five rules, gain 600 mBi, 2000 mBm,
        # flags 0, 0x180, 0x181, 0x180, 0x180); the car's boot asks CRDA, which is absent
        # (kernel-log.txt of cmu-20261122-slhx: "Calling CRDA to update world regulatory domain").
        print("country 00:\n\t(2402 - 2472 @ 40), (6, 20)\n\t(2457 - 2482 @ 20), (6, 20), PASSIVE-SCAN, NO-IBSS\n"
              "\t(2474 - 2494 @ 20), (6, 20), NO-OFDM, PASSIVE-SCAN, NO-IBSS\n"
              "\t(5170 - 5250 @ 40), (6, 20), PASSIVE-SCAN, NO-IBSS\n\t(5735 - 5835 @ 40), (6, 20), PASSIVE-SCAN, NO-IBSS")
    elif args == ["dev", "wlan0", "survey", "dump"]:
        if (d / "survey-fails").exists():
            sys.exit(1)
        # iw 0.9.21 ("Survey data from %s", "\tfrequency:\t%u MHz", "\tnoise:\t\t%d dBm"):
        # wl12xx.ko's wl1271_op_get_survey answers index 0 only, the current channel and its noise.
        print("Survey data from wlan0\n\tfrequency:\t2437 MHz\n\tnoise:\t\t-92 dBm")
    elif args == ["dev", "wlan0", "scan"]:
        # One scan before hostapd (ap.sh radio_scan). The output is iw-scan.txt (or a test's
        # own text in "scan-output"): iw 0.9.21's stock format, see that file's evidence note
        # in tests/offline.sh. "scan-fails": iw's error exit; "scan-hangs": what the
        # 3 s "busybox timeout -s KILL" leaves (exit 137, nothing printed).
        if (d / "scan-fails").exists():
            print("command failed: Device or resource busy (-16)", file=sys.stderr)
            sys.exit(2)
        if (d / "scan-hangs").exists():
            if os.environ.get("FAKE_SCAN_SLEEP"):  # under the car's real timeout applet
                time.sleep(float(os.environ["FAKE_SCAN_SLEEP"]))
            sys.exit(137)
        (d / "scan-started").touch()
        if (d / "state/ap-tuned-try").exists():  # the try mark is on flash while the scan runs
            (d / "scan-mark-seen").touch()
        if (d / "scan-takes-owner").exists():  # the stock side takes wlan0 while the scan runs
            what = (d / "scan-takes-owner").read_text().strip()
            if what == "nms":
                (d / "mode").write_text("1")  # WIFI_GetMode: NMS has wlan0 as a station
            else:
                (d / "other-daemon").touch()  # a wpa_supplicant, hostapd or udhcpd appears
        if (d / "scan-sleep").exists():  # a slow scan inside its bound (its seconds)
            time.sleep(float((d / "scan-sleep").read_text()))
        if (d / "scan-waits-stop").exists():  # a scan in progress while "down" asks the worker to stop
            deadline = time.monotonic() + 3
            while not (d / "ap/stop").exists() and time.monotonic() < deadline:
                time.sleep(.02)
        out = d / "scan-output"
        print((out if out.exists() else Path(__file__).resolve().with_name("iw-scan.txt")).read_text(), end="")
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
elif name == "hostapd_cli" and args[4:] == ["deauthenticate", "ff:ff:ff:ff:ff:ff"]:
    assert args[:4] == ["-p", str(d / "ap/control"), "-i", "wlan0"], args
    if (d / "deauth-fails").exists():
        sys.exit(255)  # hostapd_cli 2.6 cannot reach the control socket
    # hostapd 2.6 DEAUTHENTICATE with the broadcast address: a deauth frame to
    # all, then every station freed (hostapd_free_stas); the reply is "OK".
    if not (d / "phone-stays").exists():
        set_stations([])
    print("OK")
elif name == "hostapd_cli" and args[4:] == ["all_sta"]:
    assert args[:4] == ["-p", str(d / "ap/control"), "-i", "wlan0"], args
    # hostapd 2.6's STA answer per station (format strings of the car's /usr/sbin/hostapd: the address line, then
    # "flags=" with [AUTH][ASSOC][AUTHORIZED][SHORT_PREAMBLE][WMM], "aid=%d", "capability=0x%x", "listen_interval=%d",
    # "supported_rates=", "timeout_next=%s", the counters)
    for mac in stations():
        print(f"{mac}\nflags=[AUTH][ASSOC][AUTHORIZED][SHORT_PREAMBLE][WMM]\naid=1\ncapability=0x431\n"
              "listen_interval=10\nsupported_rates=82 84 8b 96 0c 12 18 24 30 48 60 6c\ntimeout_next=NULLFUNC POLL\n"
              "rx_packets=1200\ntx_packets=900\nrx_bytes=40000\ntx_bytes=80000\ninactive_msec=40\nconnected_time=12")
elif name == "hostapd_cli":
    assert args == ["-p", str(d / "ap/control"), "-i", "wlan0", "status"]
    if (d / "no-beacon").exists() or (d / "fail-hostapd").exists():
        sys.exit(1)
    state = (d / "hostapd-state").read_text().strip() if (d / "hostapd-state").exists() else "ENABLED"
    state = refused() or state
    # After a channel switch hostapd 2.6 takes the frequency of the kernel's
    # CH_SWITCH_NOTIFY (hostapd_event_ch_switch): the fixture's "freq" file.
    # (else the channel of the configuration in force, as hostapd 2.6 reports it)
    conf = d / "ap/hostapd.conf"
    chan = next((int(l[8:]) for l in conf.read_text().splitlines() if l.startswith("channel=")), 6) if conf.exists() else 6
    freq = int((d / "freq").read_text()) if (d / "freq").exists() else 2407 + 5 * chan
    bssid = (d / "bssid").read_text().strip() if (d / "bssid").exists() else "02:10:20:30:40:50"
    # hostapd 2.6's STATUS fields in its own order (format strings of the car's
    # /usr/sbin/hostapd); the ssid line is there so a test sees it never logged.
    print(f"state={state}\nphy=phy0\nfreq={freq}\nnum_sta_non_erp=0\nnum_sta_no_short_slot_time=0\n"
          "num_sta_no_short_preamble=0\nolbc=0\nnum_sta_ht_no_gf=1\nnum_sta_no_ht=0\nnum_sta_ht_20_mhz=1\n"
          "num_sta_ht40_intolerant=0\nolbc_ht=0\nht_op_mode=0x4\ncac_time_seconds=0\n"
          f"cac_time_left_seconds=N/A\nchannel={(freq - 2407) // 5}\nsecondary_channel=0\nieee80211n=1\nieee80211ac=0\n"
          f"beacon_int=100\ndtim_period={1 if tuned() else 2}\nbss[0]=wlan0\nbssid[0]={bssid}\n"
          "ssid[0]=FIXTURE-NETWORK-NAME\n"
          f"num_sta[0]={len(stations())}", flush=True)
    if (d / "stop-on-status").exists():  # a stop request while the worker waits for ENABLED
        (d / "ap/stop").touch()
    if state == "COUNTRY_UPDATE":
        (d / "country-status-read").touch()
elif name == "hostapd":
    assert args == [str(d / "ap/hostapd.conf")]
    (d / "hostapd-stdin").write_text(os.readlink("/proc/self/fd/0"))
    with (d / "hostapd-configs").open("a") as out:
        print(("tuned" if tuned() else "plain") + ("+uapsd" if uapsd() else "") + ("+ch1" if channel1() else ""),
              file=out)
    if refused() == "exit":
        # The car's /usr/sbin/hostapd (2.6) under qemu-user, 2026-11-22: a start
        # that fails after the configuration is read exits 1 and prints nothing.
        sys.exit(1)
    if (d / "fail-hostapd").exists():
        sys.exit(42)
    if (d / "hostapd-state").exists():  # never enabled: exit during readiness
        while not (d / "country-status-read").exists():
            time.sleep(.025)
        sys.exit(3)
    if (d / "stop-at-hostapd").exists():  # a stop request right after hostapd's journal
        (d / "ap/stop").touch()
    if (d / "stop-on-term").exists():
        # A stop request (TURN OFF, SAVE LOGS) that arrives while this hostapd is being stopped.
        import signal
        signal.signal(signal.SIGTERM, lambda *_: ((d / "ap/stop").touch(), os._exit(0)))
    if (d / "hostapd-exit-delay").exists():
        # A hostapd that needs this long after TERM (driver teardown on the car).
        import signal
        delay = float((d / "hostapd-exit-delay").read_text())
        signal.signal(signal.SIGTERM, lambda *_: (time.sleep(delay), os._exit(0)))
    # hostapd 2.6 exits without removing its stations (radio-claude/REPORT.md):
    # TERM here leaves station-list as it is.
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
                channel = 1 if channel1() else 6
                s.sendto(
                    f"num_sta[0]={stations}\nstate=ENABLED\nfreq={2407 + 5 * channel}\n"
                    f"channel={channel}\nbssid[0]=02:10:20:30:40:50\n".encode(),
                    peer,
                )
elif name == "ping":
    # Three pings a minute (hy4, fps-20261123): ten woke a dozing phone for ten seconds at every
    # minute boundary and took air from the video; three keep min/avg/max and the loss.
    assert args[:5] == ["-q", "-c", "3", "-w", "4"] and len(args) == 6, args
    if (d / "ping-fails").exists():
        sys.exit(2)  # no statistics at all (e.g. no raw socket)
    # BusyBox 1.19.2 ping -q (the car's /bin/busybox format strings): a header,
    # the statistics, and the round trip only when a reply came back.
    got = 0 if (d / "phone-silent").exists() else 3
    print(f"PING {args[5]} ({args[5]}): 56 data bytes\n\n--- {args[5]} ping statistics ---\n"
          f"3 packets transmitted, {got} packets received, {(3 - got) * 100 // 3}% packet loss")
    if got:
        print("round-trip min/avg/max = 1.234/62.345/203.456 ms")
    sys.exit(0 if got else 1)
elif name == "dmesg":
    if (d / "dmesg").exists():
        print((d / "dmesg").read_text(), end="")
elif name == "udhcpd":
    assert args == ["-f", str(d / "ap/dhcp.conf")]
    if (d / "fail-dhcp").exists():
        sys.exit(1)
    if (d / "dhcp-exit-delay").exists():  # a DHCP daemon that needs this long after TERM
        import signal
        delay = float((d / "dhcp-exit-delay").read_text())
        signal.signal(signal.SIGTERM, lambda *_: (time.sleep(delay), os._exit(0)))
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
