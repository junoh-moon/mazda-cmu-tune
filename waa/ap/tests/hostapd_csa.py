"""The car's hostapd 2.6 and the switch sender with the announcement in the beacon (qemu-user).

The stock hostapd runs the files lib.sh writes with nl80211_standin.c preloaded: a stand-in for the
kernel's nl80211 that logs every beacon the driver is handed (README "Channel switch probe").
1. Its control socket takes `SET vendor_elements 2503000105` (a non-vendor element ID) and
   `UPDATE_BEACON`, and the next beacon's tail ends with the element; it also goes into the probe
   responses' extra elements, not into association responses. Emptying it takes it out again.
2. The real sender (daemon/chsw.c built for the car, the same stand-in for its kernel) against
   that hostapd: the element is in the beacon before command 103; the stand-in's firmware
   completes only then (command 88 to hostapd and to the sender); hostapd follows the event
   (STATUS freq 2412, channel 1) and the beacon is rebuilt without the element, its DS and HT
   channel the new one. With command 103 and no element in the beacon (v1.6.4's case, here a
   control socket that answers OK and changes nothing) nothing completes and nothing more is sent.
3. hostapd 2.6 sets ieee80211n from the event (HT20: 1); a file with ieee80211n=0 gets it set back
   by the sender (ht=2) and its beacon has no HT elements after the rebuild.
"""
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

qemu, stock, cc = sys.argv[1:]
here = Path(__file__).resolve().parent
waa = here.parents[1]
shell = [qemu, "-L", stock, stock + "/bin/busybox", "sh"]


def build(tmp):
    standin, sender = tmp / "standin.so", tmp / "chsw-sender"
    subprocess.run([cc, "-std=gnu99", "-O2", "-Wall", "-Wextra", "-Werror", "-fPIC", "-shared",
                    str(here / "nl80211_standin.c"), "-ldl", "-o", str(standin)], check=True, timeout=120)
    main = tmp / "sender_main.c"
    main.write_text('#include "chsw.h"\nint main(int argc, char **argv) { return ch_switch_probe(argc, argv); }\n')
    subprocess.run([cc, "-std=c99", "-Os", "-Wall", "-Wextra", "-Werror", "-mcpu=cortex-a9", "-marm",
                    "-I", str(waa / "daemon"), str(waa / "daemon/chsw.c"), str(main), "-lrt", "-o", str(sender)],
                   check=True, timeout=120)
    return standin, sender


class Hostapd:
    def __init__(self, d, conf, standin, log):
        self.d, self.log = d, log
        self.p = subprocess.Popen([qemu, "-E", f"LD_PRELOAD={standin}", "-E", f"STANDIN_LOG={log}",
                                   "-E", "STANDIN_FREQ=2412", "-L", stock, stock + "/usr/sbin/hostapd", str(conf)],
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.path = str(d / "control/wlan0")
        self.cli = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        (d / "cli").unlink(missing_ok=True)
        self.cli.bind(str(d / "cli"))
        self.cli.settimeout(3)
        deadline = time.monotonic() + 30
        while True:
            assert self.p.poll() is None, (self.p.stdout.read(), log.read_text())
            try:
                if "state=ENABLED" in self.ask("STATUS"):
                    break
            except OSError:
                pass
            assert time.monotonic() < deadline, log.read_text()
            time.sleep(0.2)

    def ask(self, cmd):
        self.cli.sendto(cmd.encode(), self.path)
        return self.cli.recv(8192).decode()

    def status(self):
        return dict(line.split("=", 1) for line in self.ask("STATUS").splitlines() if "=" in line)

    def stop(self):
        self.cli.close()
        self.p.send_signal(signal.SIGTERM)
        self.p.wait(15)


def beacons(log):
    """Each START_AP / SET_BEACON the driver was handed, as dicts of hex fields, in order."""
    out = []
    for line in log.read_text().splitlines():
        if line.startswith(("start_ap", "set_beacon")):
            words = line.split()
            out.append(dict(w.split("=", 1) for w in words[1:]) | {"kind": words[0]})
    return out


def elements(hexs):
    b, i, out = bytes.fromhex(hexs), 0, []
    while i + 2 <= len(b):
        out.append((b[i], b[i + 2:i + 2 + b[i + 1]].hex()))
        i += 2 + b[i + 1]
    return out


def head_channel(head):
    # 24-byte header, 8 timestamp, 2 interval, 2 capability, then elements: DS parameter set (3)
    return dict(elements(head[72:]))[3]


def sender(d, standin, binary, log, hostapd_pid, freq="2412", count="5"):
    r = subprocess.run([qemu, "-E", f"LD_PRELOAD={standin}", "-E", f"STANDIN_LOG={log}",
                        "-E", f"STANDIN_HOSTAPD={hostapd_pid}", "-L", stock, str(binary), "--ch-switch-probe",
                        "wlan0", freq, count, str(d / "control/wlan0"), "-", "-"],
                       capture_output=True, text=True, timeout=30)
    assert r.returncode == 0 and r.stdout.startswith("chsw "), r
    return dict(w.split("=", 1) for w in r.stdout.split()[1:])


# A short directory: hostapd's control socket path must fit sun_path (108 bytes).
with tempfile.TemporaryDirectory(prefix="waa-csa-", dir="/tmp") as tmp:
    d = Path(tmp)
    standin, binary = build(d)
    subprocess.run(shell + ["-c", '. "$1" && s=$2 ssid=AA key=12345678 channel=6 && write_configs plain && '
                            'cp "$s/hostapd.conf" "$s/plain.conf" && write_configs tuned', "sh",
                            str(waa / "ap/lib.sh"), tmp], check=True, timeout=25)
    tuned = d / "hostapd.conf"
    assert f"ctrl_interface={d}/control\n" in tuned.read_text()

    # 1. The element through the control socket, into the beacon tail and probe responses.
    log = d / "nl.log"
    h = Hostapd(d, tuned, standin, log)
    try:
        first = beacons(log)
        assert [b["kind"] for b in first] == ["start_ap"], first
        assert head_channel(first[0]["head"]) == "06" and "2503" not in first[0]["tail"], first
        assert h.ask("SET vendor_elements 2503000105") == "OK\n"
        assert h.ask("UPDATE_BEACON") == "OK\n"
        b = beacons(log)[-1]
        assert b["kind"] == "set_beacon" and elements(b["tail"])[-1] == (37, "000105"), b
        assert b.get("ies") == "2503000105" and b.get("probe_ies") == "2503000105", b
        assert "assoc_ies" not in b, b
        assert h.ask("SET vendor_elements ") == "OK\n" and h.ask("UPDATE_BEACON") == "OK\n"
        b = beacons(log)[-1]
        assert 37 not in [e for e, _ in elements(b["tail"])] and "ies" not in b, b
        assert b["tail"] == first[0]["tail"], (b, first)

        # 2. No control socket: nothing is sent at all.
        r = subprocess.run([qemu, "-E", f"LD_PRELOAD={standin}", "-E", f"STANDIN_LOG={d / 'other.log'}",
                             "-L", stock, str(binary), "--ch-switch-probe", "wlan0", "2412", "5",
                             str(d / "control/missing"), "-", "-"], capture_output=True, text=True, timeout=30)
        assert r.stdout.startswith("chsw setup=") and " set=-2 " in r.stdout and " sent=0 " in r.stdout, r

        # v1.6.4's case: command 103 while the beacon has no element (a control socket that answers
        # OK and changes nothing). The stand-in's firmware stays armed: no completion, nothing after.
        fake = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        (d / "fakectl").mkdir()
        fake.bind(str(d / "fakectl/wlan0"))
        answers = {"STATUS": "state=ENABLED\nfreq=2437\nchannel=6\nieee80211n=1\n"}
        seen = []

        def serve():
            while True:
                try:
                    msg, peer = fake.recvfrom(4096)
                except OSError:
                    return
                seen.append(msg.decode())
                fake.sendto(answers.get(msg.decode(), "OK\n").encode(), peer)

        import threading
        threading.Thread(target=serve, daemon=True).start()
        r = subprocess.run([qemu, "-E", f"LD_PRELOAD={standin}", "-E", f"STANDIN_LOG={log}",
                            "-E", f"STANDIN_HOSTAPD={h.p.pid}", "-L", stock, str(binary), "--ch-switch-probe",
                            "wlan0", "2412", "5", str(d / "fakectl/wlan0"), "-", "-"],
                           capture_output=True, text=True, timeout=30)
        fake.close()
        c = dict(w.split("=", 1) for w in r.stdout.split()[1:])
        assert (c["set"], c["update"], c["sent"], c["req"], c["event"], c["clear"]) == ("1", "1", "1", "0", "0", "-2"), r
        assert "ap_ch_switch freq=2412 count=5 type=1 element=0" in log.read_text()
        assert [m for m in seen if m not in ("STATUS", "ATTACH")] == ["SET vendor_elements 2503000105", "UPDATE_BEACON"], seen
        assert h.status()["freq"] == "2437"
        log.write_text("")

        # The sequence against the stock hostapd.
        c = sender(d, standin, binary, log, h.p.pid)
        assert (c["setup"], c["set"], c["update"], c["sent"], c["req"], c["event"], c["event_freq"], c["clear"],
                c["ht"], c["hostapd_freq"]) == ("0", "1", "1", "1", "0", "1", "2412", "1", "1", "2412"), c
        lines = log.read_text().splitlines()
        switch = [i for i, line in enumerate(lines) if line.startswith("ap_ch_switch ")]
        assert len(switch) == 1 and lines[switch[0]] == "ap_ch_switch freq=2412 count=5 type=1 element=1", lines
        before = [line for line in lines[:switch[0]] if line.startswith("set_beacon")]
        after = [line for line in lines[switch[0]:] if line.startswith("set_beacon")]
        assert before and "2503000105" in before[-1], before
        assert len(after) == 1, after
        b = dict(w.split("=", 1) for w in after[0].split()[1:])
        assert 37 not in [e for e, _ in elements(b["tail"])], b
        assert head_channel(b["head"]) == "01", b
        ht_op = dict(elements(b["tail"]))[61]
        assert ht_op[:2] == "01", ht_op  # HT operation: primary channel 1
        s = h.status()
        assert (s["freq"], s["channel"], s["ieee80211n"], s["state"]) == ("2412", "1", "1", "ENABLED"), s
    finally:
        h.stop()

    # 3. ieee80211n from the event, set back.
    plain_n0 = d / "n0.conf"
    plain_n0.write_text("".join(line + "\n" for line in (d / "plain.conf").read_text().splitlines()
                                if not line.startswith(("ieee80211n=", "ht_capab="))) + "ieee80211n=0\n")
    log.write_text("")
    h = Hostapd(d, plain_n0, standin, log)
    try:
        start = beacons(log)[0]
        assert 45 not in [e for e, _ in elements(start["tail"])], start  # no HT capabilities
        c = sender(d, standin, binary, log, h.p.pid)
        assert (c["event"], c["clear"], c["ht"], c["hostapd_freq"]) == ("1", "1", "2", "2412"), c
        s = h.status()
        assert (s["freq"], s["ieee80211n"]) == ("2412", "0"), s
        b = beacons(log)[-1]
        assert not {45, 61} & {e for e, _ in elements(b["tail"])} and head_channel(b["head"]) == "01", b
    finally:
        h.stop()
print("PASS stock hostapd 2.6 puts vendor_elements 2503000105 into the beacon tail and probe responses (not"
      " association responses) and takes it out; the sender's beacon-first switch completes against it, the"
      " beacon rebuilt on channel 1 without the element; ieee80211n from the event is set back")
