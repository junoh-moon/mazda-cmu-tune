"""Joined product-path gate. Only the daemon writes shim commands."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import runpy
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import tty
import time

HERE = Path(__file__).resolve().parent
TESTS = HERE.parent
WAA = TESTS.parent
sys.path[:0] = [str(TESTS / name) for name in ("blm", "wpp")] + [str(WAA / "ap/tests")]
# The two upstream gate.py files share a name. Execute the BLM one with its
# normal entry-point import ordering so 'gate' denotes the receiver helpers.
blm = runpy.run_path(str(TESTS / "blm/gate.py"))
import chain
import gateprofile  # adv1 A9: stock or car profile (WAA_PROFILE), phone model
import fake_phone as wpp
import peer
import stream  # receiver gate's discovery parser: the media sinks the fake phone received
from fixture_pki import create_pki
from phone import Phone
from radio_fixture import radio_fixture


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def wait_for(fn, label, seconds=10, r=None):
    """With the trial r: at the deadline, one extension if a stock D-Bus reply race was credited
    (chain.Run.race_extension); never a retry, anything else fails."""
    until, extended = time.monotonic() + seconds, False
    while True:
        while time.monotonic() < until:
            result = fn()
            if result:
                return result
            time.sleep(0.025)
        extra = 0 if extended or r is None else r.race_extension(label)
        if not extra:
            tail = r.logs_only()[-2000:] if r is not None and hasattr(r, "logs_only") else ""
            raise AssertionError("timeout waiting for " + label + ("\n" + tail if tail else ""))
        extended, until = True, time.monotonic() + extra


def terminate(proc):
    if proc.poll() is None:
        proc.terminate()
    try:
        proc.wait(timeout=12)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    for stream in (proc.stdout, proc.stdin):
        if stream:
            stream.close()


class Trial(chain.Run):
    def start_bus(self, name):
        if name not in self.buses:
            # Let dbus-daemon bind port zero and report its live endpoint.
            conf = self.rig.root / f"{name}.conf"
            conf.write_text(chain.BUS_CONF.format(port=0))
            log = self.report / f"{self.rig.root.name}-{name}-bus.log"
            bus = self.stack.enter_context(chain.child(
                ["dbus-daemon", "--nofork", "--print-address=1", f"--config-file={conf}"],
                {"PATH": os.defpath}, log))

            def address():
                output = log.read_text()
                if bus.poll() is not None:
                    raise self.Fail(f"{name} bus exited {bus.returncode}: {output}")
                line, newline, _ = output.partition("\n")
                return line if newline and line.startswith("tcp:") else None

            self.buses[name] = wait_for(address, f"{name} bus address")
        return self.buses[name]

    def launch(self, cmd, **kw):
        proc = subprocess.Popen(cmd, **kw)
        self.stack.callback(terminate, proc)
        return proc

    def setup(self, args, product, cold):
        self.buses = {}
        self.hmi_bus = self.start_bus("hmi")
        self.svc_bus = self.start_bus("service")
        # BCA stand-in (bca_fixture.py): like fake_bca, plus the device handle in QueryConnectStatus, which
        # the daemon's activation fallback (adv1 B11) checks for the phone's connected Handsfree peer
        self.bca = self.launch(["/usr/bin/python3", HERE / "bca_fixture.py", self.hmi_bus], stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, text=True)
        require(self.bca.stdout.readline().startswith("ready "), "BCA name acquisition")
        # (svc, entry ms, (id, state, device, result) as the stand-in replied, reply ms); CLOCK_MONOTONIC
        self.bca_queries = []
        self.bca_states = []   # (svc, ms, connStatus, device, status) once the stand-in's row is in force

        def bca_reader():
            for line in self.bca.stdout:
                m = re.match(r"query (\d+) @(\d+) reply=(-?\d+),(-?\d+),(-?\d+),(-?\d+) at=(\d+)", line)
                if m:
                    self.bca_queries.append((int(m[1]), int(m[2]), tuple(int(m[i]) for i in range(3, 7)), int(m[7])))
                m = re.match(r"state (\d+) @(\d+) (-?\d+) (-?\d+) (-?\d+)", line)
                if m:
                    self.bca_states.append(tuple(int(m[i]) for i in range(1, 6)))
        threading.Thread(target=bca_reader, daemon=True).start()
        # BCA's table as on the car: the phone's Handsfree link (stock profile 1) is connected with the
        # offered device 7 and BDS's status 100; the AA serial service (16) is configured, not connected
        self.bca.stdin.write("state 1 3 7 100 -\nstate 16 6 0 0 -\n")
        self.bca.stdin.flush()
        self.radio = self.rig.root / "radio"
        self.radio.mkdir()
        env = radio_fixture(self.radio)
        if cold:
            (self.radio / "var/blmnms_bootjdg").unlink()
        self.private = self.radio / "private"
        self.private.mkdir(mode=0o700)
        (self.private / "udp").symlink_to(self.radio / "net/udp")
        procdir = self.radio / "proc"
        (procdir / "123").mkdir(parents=True)
        (procdir / "123/cmdline").write_bytes(b"/jci/bds/bds\0-configFilePath\0/private/bds.xml\0")
        self.identity(100)
        for leaf in ("stat", "loadavg", "meminfo"):
            (procdir / leaf).symlink_to(Path("/proc") / leaf)

        (self.radio / "guard-mode").write_text("0")
        nms = self.launch(["/usr/bin/python3", TESTS / "daemon/nms.py", self.svc_bus, self.radio],
                          stdout=subprocess.PIPE, text=True)
        require(nms.stdout.readline().startswith(":"), "NMS name acquisition")
        script = WAA / "ap/ap.sh"
        wrapper = self.radio / "ap.sh"
        guard = '"$WAA_GUARD" --ap-guard'
        prefix = shlex.join([args.qemu, "-L", str(args.stock), "-E",
                             "LD_PRELOAD=" + str(product / "arm/radio-fixture.so")])
        src = script.read_text()
        require(src.count(guard) == 1, "guard launcher changed")
        wrapper.write_text(src.replace(guard, prefix + " " + guard))
        wrapper.chmod(0o700)
        (self.radio / "lib.sh").symlink_to(script.with_name("lib.sh"))
        # Route the AP shell's stock dbus-send invocation to the private service bus.
        bus_cmd = self.radio / "bin/dbus-send"
        bus_cmd.unlink()
        bus_cmd.write_text('#!/bin/sh\nexport DBUS_SYSTEM_BUS_ADDRESS="$WAA_SERVICE_BUS"\nexec /usr/bin/dbus-send "$@"\n')
        bus_cmd.chmod(0o700)
        self.env = dict(env, WAA_AP_IP=args.ap_ip, WAA_STATE=str(self.private),
                        WAA_PROC=str(procdir), WAA_BDS_XML="/private/bds.xml", WAA_AP=str(wrapper),
                        WAA_HMI_BUS=self.hmi_bus, WAA_SERVICE_BUS=self.svc_bus,
                        WAA_DIR=str(self.rig.tmp / "waa"))
        self.env["WAA_FIXTURE_ADDR"] = str(self.radio / "address")
        # the daemon held up 40 ms right after each act the shim reacts to (credentials written, activation sent;
        # radio-fixture.so): shim_evidence's order holds only if the daemon stamps such a row before the act
        self.env["WAA_TEST_EVIDENCE_DELAY_MS"] = "40"
        self.daemon_cmd = [args.qemu, "-L", args.stock, "-E",
                           "LD_PRELOAD=" + str(product / "arm/radio-fixture.so"), product / "arm/waa-daemon"]

    def identity(self, start):
        (self.radio / "proc/123/stat").write_text("123 (bds) S 1 " + "0 " * 17 + str(start) + " 0\n")

    def stock(self, args, pin_failed=False):
        create_pki(self.rig.tmp, gateprofile.attributes_xml(args.stock))
        binds = [(self.rig.tmp / "fixture.xml", "/etc/aap_system_attributes_UCP.xml")]
        if getattr(self, "stream", False):  # stream mode aac: the installer's derivation of the live file
            sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
            from stream_derive import derive
            d = self.rig.dp / "mx5-aa-dr/waa"
            d.mkdir(parents=True, exist_ok=True)
            d.chmod(0o700)
            fx = self.rig.tmp / "fixture.xml"  # ElementTree writes no final newline; the car's /etc file has one
            if not fx.read_bytes().endswith(b"\n"):
                fx.write_bytes(fx.read_bytes() + b"\n")
            derive(fx, "aac", d / "aap-ucp.aac.xml")
            if not getattr(self, "repair", False):  # the repair already wrote aac for this next start
                (d / "stream-mode").write_text("aac\n")
                (d / "stream-mode").chmod(0o600)
        if getattr(self, "real_preload", False):
            # the ACTUAL adapter from the ARM build, first in aap_service's LD_PRELOAD as INSTALL writes it
            p = self.rig.dp / "mx5-aa-dr/waa"
            p.mkdir(parents=True, exist_ok=True)
            shutil.copy2(args.aacfix, p / "libwaa-aacfix.so")
            self.service_preload_extra = "/data_persist/mx5-aa-dr/waa/libwaa-aacfix.so"
        if pin_failed:
            altered = self.rig.root / "libaap_interface.so"
            altered.write_bytes((args.stock / "usr/lib/libaap_interface.so").read_bytes() + b"\0")
            binds.append((altered, "/usr/lib/libaap_interface.so"))
        _, _, self.service, self.blm = chain.start_stack(self, args, chain.CHAINS["product"], binds)
        chain.level2(self, lambda *a: None, pin_fail=pin_failed)

    def logs_only(self):
        return "".join(p.read_text() for name in ("daemon.log.1", "daemon.log")
                       if (p := self.private / name).exists())

    def logged(self, pattern, offset=0, seconds=10):
        return wait_for(lambda: re.search(pattern, self.logs_only()[offset:], re.M), pattern, seconds, self)

    def bca_state(self, line):
        self.bca.stdin.write(line + "\n")
        self.bca.stdin.flush()

    def wait_for_row(self, pattern, offset, seconds):
        return wait_for(lambda: re.search(pattern, self.logs_only()[offset:], re.M), pattern, seconds, self)

    def drive_hf_timeouts(self):
        with self.hf_clock.open("r+b") as f:
            f.seek(8)
            f.write((3).to_bytes(4, sys.byteorder))  # START_TIMEOUT_CLOCK
        wait_for(lambda: int.from_bytes(self.hf_clock.read_bytes()[8:], sys.byteorder) == 2,
                 "coordinator acknowledged the Handsfree timeout clock", 10)

    def start_daemon(self):
        self.daemon = self.launch(self.daemon_cmd, env=self.env)
        self.logged("bca_ready")

    def dial(self):
        master, slave = os.openpty()
        self.stack.callback(os.close, slave)
        if self.fault == "early-offer":
            # Negative relay control. Deliver the offer while BCA still owns
            # both PTY ends, before the daemon can possibly have armed.
            tty.setraw(slave)
            os.write(slave, wpp.frame(1, wpp.pb([(1, self.env["WAA_AP_IP"]), (2, 5288)])))
        self.bca.stdin.write(f"signal 16 3 7 0 {os.ttyname(slave)}\n")
        self.bca.stdin.flush()
        return master


def check_order(ack, written, received):
    # The phone can read the bytes while QEMU is descheduled between write() and clock_gettime().
    require(ack <= min(written, received),
            f"StartRequest precedes arm-ok: ack={ack} write_sample={written} decoded={received}")


def check_hold(frame):
    require(frame == (9, b""), "missing complete empty hold")


def endpoint(payload, ip):
    fields = wpp.parse_pb(payload)
    wpp.check_start_request(fields, dict(ip=ip, port=5288))
    return wpp.one(fields, 1, 2).decode(), wpp.one(fields, 2, 0)


def build_product(args, work, fault):
    product = work / ("product-" + (fault or "normal"))
    cc = args.cross + "gcc"
    sysroot = subprocess.check_output([cc, "-print-sysroot"], text=True).strip()
    command = ["make", "-s", "-C", WAA, f"BUILD={product}", f"ARM_CC={cc}", f"ARM_SYSROOT={sysroot}"]
    if fault in ("missing-hold", "wrong-port", "cached-handsfree", "cached-on-start", "no-wake-on-start"):
        product.mkdir()
        files = [*sorted((WAA / "daemon").glob("*.c")), WAA / "shim/sha256.c",
                 *(WAA / "wpp" / f for f in ("wpp_proto.c", "wpp_hu.c", "wpp_pty.c"))]
        if fault == "cached-on-start":  # adv5/adv6 codex-a: reuse the last positive answer when start is present
            original = WAA / "daemon/main.c"
            before = "    d.handsfree = handsfree_peer(fields);"
            after = ("    static dbus_int32_t previous[4];\n"
                     "    if (s->btstart == 1 && !strcmp(d.handsfree, \"qualified\"))\n"
                     "        memcpy(fields, previous, sizeof previous);\n"
                     "    else {\n        d.handsfree = handsfree_peer(fields);\n"
                     "        memcpy(previous, fields, sizeof previous);\n    }")
        elif fault == "no-wake-on-start":  # adv6 codex-a: the owned start waits for the ordinary poll
            original = WAA / "daemon/main.c"
            before = "        d.btstart_seen = 1;\n        activation_edge(d.connected_at);"
            after = "        d.btstart_seen = 1; /* no wake on the owned start */"
        elif fault == "cached-handsfree":
            original = WAA / "daemon/main.c"
            before = "    d.handsfree = handsfree_peer(fields);\n    bca_handsfree_row(fields, 1, 0);"
            after = ("    if (strcmp(d.handsfree, \"qualified\")) {\n        d.handsfree = handsfree_peer(fields);\n"
                     "        bca_handsfree_row(fields, 1, 0);\n    }")
        elif fault == "missing-hold":
            # Preserve the daemon's successful-write log, suppress only the four PTY bytes.
            original = WAA / "daemon/main.c"
            before = "ssize_t n = write(d.pty, out, len);\n    if (n > 0)"
            after = "ssize_t n = (ssize_t)len;\n    if (n > 0)"
        else:
            original = WAA / "wpp/wpp_hu.c"
            before = "m.port = h->port;\n    m.has_port"
            after = "m.port = (uint16_t)(h->port + 1);\n    m.has_port"
        if original.parent == WAA / "daemon":  # the variant includes the daemon's own headers by name
            for header in (WAA / "daemon").glob("*.h"):
                (product / header.name).symlink_to(header)
        source = original.read_text()
        require(source.count(before) == 1, "control patch no longer matches " + str(original))
        variant = product / original.name
        variant.write_text(source.replace(before, after))
        files[files.index(original)] = variant
        command.append("DAEMON_SRC=" + " ".join(map(str, files)))
    subprocess.run(command + [product / "arm/waa-daemon", product / "arm/radio-fixture.so",
                              product / "fake_bca"], check=True)
    return product


class Actor(wpp.AppPhone):
    def __init__(self, r):
        self.r = r
        self.dm = len(r.logs_only())
        self.bm = len(r.text("blm")) if "blm" in r.logs else 0
        self.sm = len(r.text("service")) if "service" in r.logs else 0
        self.shim_mark = len(chain.shim_log(r))
        super().__init__(r.dial)
        r.stack.callback(self.close)

    def credentials(self):
        r = self.r
        msg = self.recv(10, "offer")
        if msg == (9, b""):
            msg = self.recv(15, "held offer")
        received = time.monotonic_ns() // 1000000
        require(msg and msg[0] == 1 and len(self.dials) == 1, "expected one dial to reach StartRequest")
        self.endpoint = endpoint(msg[1], r.env["WAA_AP_IP"])
        st = r.state()
        require(st.get("state") == "armed" and st["last_cmd"] == "arm-ok" and st["serial"] == "WAA-BCA7"
                and st["why"] == "busy" and st["retired"] == st["overflow"] == "0",
                "StartRequest without matching arm-ok")
        armed = re.search(r"^(\d+) cmd -> arm-ok$",
                          chain.shim_log(r)[self.shim_mark:], re.M)
        require(armed, "missing real shim arm-ok")
        written = int(r.logged(r"pty_write_ms=(\d+)", self.dm)[1])
        check_order(int(armed[1]), written, received)
        # Each scenario starts a fresh BLM and keeps its listener throughout.
        updates = re.findall(r"^IPC update-info ip=(\S+) port=(\d+)", r.text("blm"), re.M)
        require(updates == [(r.env["WAA_AP_IP"], "5288")], f"expected one listener update, saw {updates}")
        self.arm_gen = st["gen"]
        config = (r.radio / "ap/hostapd.conf").read_text().splitlines()
        ap = dict(line.split("=", 1) for line in config)
        wpp.handshake(self, dict(ssid=ap["ssid"], key=ap["wpa_passphrase"], bssid="02:10:20:30:40:50"))
        self.send(wpp.frame(6, wpp.pb([(1, 0)])))
        self.offer_budget = written - int(self.dials[0] * 1000)

    def session(self):
        self.credentials()
        r = self.r
        if r.hf_plan == "never":
            r.drive_hf_timeouts()  # E7 measures the entire interval from CONNECTED on this clock.
        elif hasattr(r, "hf_clock"):
            # The offer uses wall time shared with the shim. After that
            # exchange, give each CONNECTED pass a single sampled time.
            with r.hf_clock.open("r+b") as f:
                f.seek(8)
                f.write((4).to_bytes(4, sys.byteorder))
        connect_begin = time.monotonic_ns() // 1000000
        sock = socket.create_connection(self.endpoint, timeout=5)
        r.stack.callback(sock.close)
        peer.version_request(sock)
        version_received = time.monotonic_ns() // 1000000
        r.wait("service", r"new status=0X303", 8, self.sm)
        r.wait("blm", r"^IPC devinfo transport=2 serial=WAA-BCA7", 8, self.bm)
        r.wait("blm", "StartSession: aap_start_session returns 0", 8, self.bm)
        accepted = int(r.logged(r"^(\d+) tcp_accepted source=starting", self.dm)[1])
        paused = getattr(r, "hf_plan", None) == "daemon-pause"
        if paused:  # adv4 codex-a: the daemon is descheduled through TLS, discovery and the video setup
            os.kill(r.daemon.pid, signal.SIGSTOP)
        tls, incoming, outgoing, auth = peer.authenticate(sock, peer.client_hello(sock), r.rig.tmp)
        require(auth == b"\x08\x00", "AuthComplete failed")
        self.discovery = peer.discovery(sock, tls, incoming, outgoing)
        r.wait_state(lambda s: s["state"] == "active", "receiver active")
        phone = Phone(sock, tls, incoming, outgoing)
        if paused:  # the BLM's sink setup and StartBtConnection happen before the daemon sees CONNECTED
            phone.open_channel(1)
            phone.video_setup(1)
            r.wait("blm", "ReceiveVideoSinkSetup: Receive VideoSinkSetup callback", 10, self.bm)
            r.wait_state(lambda s: s.get("btstart") == "1", "btstart=1 while the daemon is stopped", 5)
            time.sleep(0.5)
            os.kill(r.daemon.pid, signal.SIGCONT)
        # the daemon's connected evidence; activation (and its `resources ... sample=active`) follows the
        # pairing step (adv1 B11: receiver CONNECTED is not activation)
        connected = int(r.logged(r"^(\d+) tcp_accepted source=active starting_to_active_ms=\d+", self.dm)[1])
        if paused:  # the case this scenario exists for: the owned stock start predates the daemon's CONNECTED
            starts = re.findall(r"^\d+ ev @(\d+) bt-signal a=0x2 b=0x1\b",
                                (r.rig.tmp / "waa/log").read_text(errors="replace"), re.M)
            require(starts and int(starts[-1]) < (connected & 0xffffffff),
                    f"daemon pause: StartBtConnection {starts[-1:]} not before the daemon's CONNECTED @{connected}")
            print(f"DAEMON PAUSE StartBtConnection @{starts[-1]} < daemon CONNECTED @{connected}", flush=True)
        def drop():
            phone.stop = True
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            sock.close()
            phone.t.join(3)
            require(not phone.t.is_alive(), "phone reader still running")
        r.stack.callback(drop)
        plan = getattr(r, "hf_plan", None)
        late = plan in ("late-video", "late-video-slow", "hf-withdrawn", "hf-recovers")
        if late and r.fault == "early-fallback":  # today's daemon behaviour, played by the gate: true at +2 s
            def early():
                time.sleep(max(0, (connected + FIRST_CHECK_MS) / 1000 - time.monotonic()))
                r.dbus(r.hmi_bus, "BTPairingResult", "boolean:true")
            threading.Thread(target=early, daemon=True).start()
        if plan == "late-video-slow":  # adv6 codex-a: video at CONNECTED + 3.6 s while a slow query is in flight
            time.sleep(max(0, (connected + LATE_VIDEO_MS) / 1000 - time.monotonic()))
        elif late:
            # adv6 codex-a: anchor the stimuli just after an independently observed ordinary poll (the stand-in's
            # record), so that more than 600 ms remain before the next one: only a wake on the owned
            # StartBtConnection can then send within the allowance. E10 withdraws Handsfree just after the
            # SECOND positive poll, so the last answer before the start is positive.
            try:
                poll = observed_poll(r, connected, 2 if plan in ("hf-withdrawn", "hf-recovers") else 1)
            except AssertionError:  # the daemon keeps polling once a second while the start is missing
                raise AssertionError("late video: the daemon stopped polling Handsfree before the start")
            if plan in ("hf-withdrawn", "hf-recovers"):
                if plan == "hf-withdrawn":
                    r.drive_hf_timeouts()
                n = len(r.bca_states)
                r.bca_state("state 1 6 0 104 -")
                wait_for(lambda: any(x[0] == 1 and x[2] == 6 for x in r.bca_states[n:]), "BCA row withdrawn", 5)
            time.sleep(max(0, (poll + VIDEO_AFTER_POLL_MS) / 1000 - time.monotonic()))
        # A phone that sends its in-session pairing request (the stock profile, GAL 1.5): the daemon checks on
        # the BLM's StartBtConnection itself, so for this order (the phone's request seen before the daemon's
        # check: the stock exchange owns the answer) the daemon is held from before the video setup until the
        # request reached the shim (pairreq=1, activation()). The other order (the daemon's fallback first,
        # then the request) is the car profile's late request after the fallback.
        if not paused and not gateprofile.phone_skips_pairing():
            os.kill(r.daemon.pid, signal.SIGSTOP)
            r.daemon_held = True
            pid = r.daemon.pid
            r.stack.callback(lambda: getattr(r, "daemon_held", False) and os.kill(pid, signal.SIGCONT))
        if not paused:
            phone.open_channel(1)
            phone.video_setup(1)
        try:
            r.wait("blm", "ReceiveVideoSinkSetup: Receive VideoSinkSetup callback", 10, self.bm)
        except Exception:
            if late:
                raise AssertionError("late video: no video-sink setup in the BLM (activation came before it)")
            raise
        phone.open_channel(9)
        activation(r, phone, self.bm, self.dm, connected, connect_begin)
        dial = int(self.dials[0] * 1000)
        print(f"QEMU dial_to_start_write_ms={self.offer_budget} "
              f"dial_to_observed_accept_ms={accepted - dial} "
              f"accept_bracket_ms={connect_begin - dial}..{version_received - dial}", flush=True)
        return drop


FALLBACK_WAIT_S = 20  # the daemon's activation fallback (adv1 B11) must arrive within this


# Daemon numbers this gate depends on (codex23 REPORT "Log contract for the joined gate"; adjust after a change):
FIRST_CHECK_MS = 2000       # the first check without the BLM's StartBtConnection: CONNECTED + 2 s (upper bound)
RECHECK_MS = 1000           # later checks every second while the peer is unconfirmed
ACTIVATION_DEADLINE_MS = 15000  # CONNECTED + 15 s: activation-timeout
EXTENDED_DEADLINE_MS = 30000  # moved once to CONNECTED + 30 s while the BLM's StartBtConnection is missing
SLACK_MS = 600              # scheduling slack under qemu for the daemon's 100 ms tick


LATE_VIDEO_MS = 3600  # adv3 codex-a's late-video peer opens channel 1 at CONNECTED + 3.6 s
VIDEO_AFTER_POLL_MS = 200  # video Setup this long after an observed ordinary poll's reply (next poll ~1 s later)
REPLY_SEND_MS = 150   # deciding reply -> sent row: same daemon pass (reply, row, shim reread, send); see activation()


def observed_poll(r, connected, n):
    """Reply time of the n-th qualifying service-1 poll the stand-in answered after CONNECTED + 2 s."""
    def polls():
        return [at for svc, entry, reply, at in r.bca_queries
                if svc == 1 and entry >= connected + FIRST_CHECK_MS - SLACK_MS and reply == (1, 3, 7, 100)]
    wait_for(lambda: len(polls()) >= n, f"ordinary Handsfree poll {n}", FIRST_CHECK_MS / 1000 + n + 5)
    return polls()[n - 1]


def stalled_ok(r, mark, dm, sent_ms):
    """A send after the 15 s cutoff is right only when the stock libdbus reply race (E11 injects its outcome)
    held the BLM in this attempt (a positively classified block dump since mark), the daemon moved its cutoff
    once (activation_extend) and the send came before the moved cutoff."""
    return (bool(chain.race_dumps(r.text("blm")[mark:])) and sent_ms < EXTENDED_DEADLINE_MS and
            r.logs_only()[dm:].count("activation_extend reason=no-btstart") == 1)


def stock_order(r, mark, dm, attempt_ms):
    """adv3 codex-a: the fallback answers the BLM's own StartBtConnection, so the stock order must hold:
    video sink setup (BLM) <= StartBtConnection (shim bt-signal a=0x2, btstart=1) <= activation_fallback
    sent (daemon) <= activation (shim) <= projection_activated (daemon). One CLOCK_MONOTONIC throughout.
    The attempt is identified on the shim's own clock: its TCP-accept status event (`status a=0x303`) after
    the gate's pre-connect time attempt_ms. The daemon's CONNECTED row is NOT a lower bound: a correct stock
    edge can precede the daemon's observation (adv4 codex-a: daemon descheduled during TLS)."""
    blm = r.text("blm")[mark:]
    log = "".join((r.rig.tmp / "waa" / f).read_text(errors="replace") for f in ("log.1", "log")
                  if (r.rig.tmp / "waa" / f).is_file())
    daemon = r.logs_only()[dm:]
    sink = re.search(r"ReceiveVideoSinkSetup: Receive VideoSinkSetup callback\s+@(-?\d+)", blm)
    floor = attempt_ms & 0xffffffff
    accepts = [int(t) for t in re.findall(r"^\d+ ev @(\d+) status a=0x303\b", log, re.M) if int(t) >= floor]
    if not accepts:
        raise AssertionError(f"stock order: no shim TCP-accept event for this attempt (after @{floor})")
    since = accepts[0]  # this attempt's events (a scenario can hold several sessions)
    start = [t for t in re.findall(r"^\d+ ev @(\d+) bt-signal a=0x2 b=0x1\b", log, re.M) if int(t) >= since]
    sent = re.search(r"^(\d+) activation_fallback sent=1 ", daemon, re.M)
    act = [t for t in re.findall(r"^\d+ ev @(\d+) activated a=0x1\b", log, re.M) if int(t) >= since]
    proj = re.search(r"^(\d+) projection_activated ", daemon, re.M)
    order = [("BLM video sink setup", int(sink[1]) & 0xffffffff if sink else None),  # signed on the ARM BLM
             ("shim StartBtConnection", int(start[0]) if start else None),
             ("daemon fallback sent", int(sent[1]) & 0xffffffff if sent else None),
             ("shim activated", int(act[0]) if act else None),
             ("daemon projection_activated", int(proj[1]) & 0xffffffff if proj else None)]
    times = [t for _, t in order]
    if None in times or times != sorted(times) or r.state().get("btstart") != "1":
        raise AssertionError(f"stock order sink -> StartBtConnection -> fallback -> activation broken: {order}, "
                             f"btstart={r.state().get('btstart')}")
    print("STOCK ORDER " + " <= ".join(f"{n}@{t}" for n, t in order), flush=True)


def shim_evidence(r, dm):
    """adv3 opus-b R5: the REAL shim's evidence rows a diagnosis of this car-profile session depends on,
    and that shim and daemon stamp the same CLOCK_MONOTONIC (ordering across the two logs, not values).
    Ring events print their own event time (`ev @<ms low 32 bits> name a= b=`)."""
    log = "".join((r.rig.tmp / "waa" / f).read_text(errors="replace") for f in ("log.1", "log")
                  if (r.rig.tmp / "waa" / f).is_file())
    daemon = r.logs_only()[dm:]

    def ev(name, a=None):
        rx = rf"^\d+ ev @(\d+) {name} a=(?:{a if a else r'0x[0-9a-f]+|0'})\b"
        return [int(m) for m in re.findall(rx, log, re.M)]

    def drow(rx):
        m = re.search(rx, daemon, re.M)
        return int(m[1]) & 0xffffffff if m else None
    checks = [
        ("pinned", bool(re.search(r"^\d+ pinned blm bias=0x[0-9a-f]+ iface bias=0x[0-9a-f]+ ", log, re.M))),
        ("receiver-request", bool(ev("receiver-request", "0")) and
         bool(re.search(r"receiver request on the worker -> 0 \(\d+ ms\)", log))),
        ("bt-signal", bool(ev("bt-signal"))),
        ("pairing-request", bool(ev("pairing-request", "0x1"))),
        ("activated", bool(ev("activated", "0x1"))),
    ]
    for name, present in checks:
        if not present:
            raise AssertionError(f"shim evidence row missing: {name}")
    accepted, connected = ev("status", "0x303"), ev("status", "0x302")
    written = drow(r"^(\d+) credential_written ")
    starting = drow(r"^(\d+) tcp_accepted source=starting")
    active = drow(r"^(\d+) tcp_accepted source=active ")
    sent = drow(r"^(\d+) activation_fallback sent=1 ")
    projected = drow(r"^(\d+) projection_activated ")
    activated = ev("activated", "0x1")[-1]
    order = [("credential_written", written), ("shim status 0x303", accepted[-1] if accepted else None),
             ("tcp_accepted starting", starting), ("shim status 0x302", connected[-1] if connected else None),
             ("tcp_accepted active", active), ("activation_fallback sent", sent), ("shim activated", activated),
             ("projection_activated", projected)]
    times = [t for _, t in order]
    if None in times or times != sorted(times):
        raise AssertionError(f"shim and daemon clocks out of order: {order}")
    print("SHIM EVIDENCE pinned, receiver-request, bt-signal, pairing-request, activated present; one clock: "
          + " <= ".join(f"{n}@{t}" for n, t in order), flush=True)


def activation(r, phone, mark, dm, connected, attempt_ms):
    """adv1 A8/B11. The phone sends the in-session pairing request (GAL 1.5) or skips it (GAL 1.6, bonded
    car: the car profile). BTPairingResult calls are counted at the BLM (`AAPA_BTPairingResult_svc: called`).
    With a request seen before the daemon's check only BCA (stand-in: this gate) answers and the daemon must not
    send its fallback; without one the gate never answers, and the daemon's fallback must come on the BLM's
    StartBtConnection (no grace after CONNECTED), after a Handsfree-peer query and before activation, exactly once. Either way activation must be seen on both sides: the shim's
    activated=1 and the daemon's projection_activated row followed by its `resources ... sample=active`."""
    calls = lambda: len(re.findall(r"AAPA_BTPairingResult_svc: called", r.text("blm")[mark:]))
    daemon = lambda: r.logs_only()[dm:]
    st = r.state()
    # A phone that skips the initial request (GAL 1.6, bonded) may meet a session the daemon already
    # activated: codex D23 sends right after the BLM's StartBtConnection once Handsfree qualified, which can
    # precede this reading when video came late. Everything is then proven from the logs below (one result
    # at the BLM, the daemon's sent row after a Handsfree query, the stock order). A phone that sends the
    # request must find the session unactivated; pairreq=1 is never allowed here.
    skips_initial = not getattr(phone, "pairing_seen", False) and gateprofile.phone_skips_pairing()
    require(st.get("state") == "active" and st.get("pairreq") == "0" and
            (st.get("activated") == "0" or skips_initial), f"before the pairing step: {st}")
    if phone.bt_pairing_request(9, chain.PHONE_MAC):
        r.wait("blm", "RequestBTPairing: Requesting BTPairing", 10, mark)
        r.wait_state(lambda s: s.get("pairreq") == "1", "pairreq=1", 5)
        if getattr(r, "daemon_held", False):  # the request is seen: the daemon's check may run now
            r.daemon_held = False
            os.kill(r.daemon.pid, signal.SIGCONT)
        require(r.dbus(r.hmi_bus, "BTPairingResult", "boolean:true").returncode == 0, "BCA pairing answer")
        r.wait("blm", "ActivateAapSession: Notify BT Connection Complete", 10, mark)
        r.wait_state(lambda s: s.get("activated") == "1" and s.get("pairreq") == "1", "activated=1 pairreq=1", 5)
        act = r.logged(r"^(\d+) projection_activated connected_ms=(\d+)", dm)
        r.logged(r"resources sample=active load=[\d.]+,", int(act.start()) + dm)
        time.sleep(1)
        require(calls() == 1 and "activation_fallback" not in daemon(),
                f"the daemon sent its activation fallback although the phone's pairing request was answered "
                f"({calls()} BTPairingResult calls)")
        print(f"ACTIVATION {gateprofile.name()} GAL 1.{gateprofile.HU['minor']}: pairing request -> BCA answer -> "
              f"activated=1 pairreq=1, projection_activated connected_ms={act[2]}, no daemon fallback", flush=True)
        return
    # The Handsfree peer as BCA reports it to the daemon's checks (r.hf_plan, set by the scenario):
    #   None   connected to the offered device from the start: sent on the BLM's StartBtConnection
    #   late   not connected at the first check, connected 1.2 s after the first skip: sent on a recheck
    #   never  not connected, later connected to another device: skips with both reasons, activation-timeout
    plan = getattr(r, "hf_plan", None)
    rows = lambda rx: re.findall(rx, daemon(), re.M)
    fallback_rx = r"^(\d+) activation_fallback (sent|skipped)=(\S+) connected_ms=(\d+) service=(-?\d+) " \
                  r"state=(-?\d+) device=(-?\d+) result=(-?\d+)"
    if plan == "late":
        r.wait_for_row(r"^\d+ activation_fallback skipped=not-connected ", dm, FIRST_CHECK_MS / 1000 + 5)
        time.sleep(1.2)
        r.bca_state("state 1 3 7 100 -")
    if plan in ("hf-withdrawn", "hf-recovers"):
        withdrawn = max(t for svc, t, *_ in r.bca_states if svc == 1)
        # after the owned StartBtConnection the daemon must ask again and skip on the withdrawn answer
        r.wait_for_row(r"^\d+ activation_fallback (?:skipped=not-connected|sent=)", dm, 10)
        require(not rows(r"^\d+ activation_fallback sent="),
                "Handsfree withdrawn before video: the daemon sent its fallback without a qualifying answer")
        if plan == "hf-withdrawn":
            end = r.wait_for_row(r"^(\d+) activation_timeout btstart=1 handsfree=not-connected pairreq=0\b", dm,
                                 45)  # hang watchdog; only coordinator poll expirations count
            at = int(end[1]) - connected
            require(not rows(r"^\d+ activation_fallback sent=") and calls() == 0,
                    "Handsfree withdrawn before video: the daemon sent its fallback without a qualifying answer")
            require(any(svc == 1 and t >= withdrawn and reply[1] == 6 for svc, t, reply, _ in r.bca_queries),
                    "no withdrawn Handsfree reply after the fixture changed state")
            require(ACTIVATION_DEADLINE_MS <= at <= ACTIVATION_DEADLINE_MS + SLACK_MS,
                    f"Handsfree activation timeout at CONNECTED+{at} ms, expected "
                    f"{ACTIVATION_DEADLINE_MS}..{ACTIVATION_DEADLINE_MS + SLACK_MS} ms")
            with r.hf_clock.open("r+b") as f:
                f.seek(8)
                f.write(bytes(4))
            print(f"ACTIVATION {gateprofile.name()}: Handsfree withdrawn before video -> no fallback, "
                  f"activation_timeout btstart=1 handsfree=not-connected at CONNECTED+{at} ms", flush=True)
            return
        # J4b: restore only after an independent negative sample taken AFTER the owned StartBtConnection
        shim = lambda: "".join((r.rig.tmp / "waa" / f).read_text(errors="replace") for f in ("log.1", "log")
                               if (r.rig.tmp / "waa" / f).is_file())
        owned = lambda: [int(t) for t in re.findall(r"^\d+ ev @(\d+) bt-signal a=0x2 b=0x1\b", shim(), re.M)
                         if int(t) >= (connected & 0xffffffff) + FIRST_CHECK_MS]
        wait_for(lambda: owned() and any(svc == 1 and (entry & 0xffffffff) >= owned()[0] and reply[1] == 6
                                         for svc, entry, reply, _ in r.bca_queries),
                 "a negative Handsfree sample after the owned StartBtConnection", 5)
        r.bca_state("state 1 3 7 100 -")  # the link comes back on the same attempt: the positive control
    if plan == "never":
        r.wait_for_row(r"^\d+ activation_fallback skipped=not-connected ", dm, FIRST_CHECK_MS / 1000 + 5)
        time.sleep(3)
        r.bca_state("state 1 3 9 100 -")  # Handsfree connected, but to another phone
        end = r.wait_for_row(r"^(\d+) finish reason=activation-timeout ", dm, 45)  # host hang watchdog
        at = int(end[1]) - connected
        reasons = {m[2] for m in rows(fallback_rx) if m[1] == "skipped"}
        require(ACTIVATION_DEADLINE_MS <= at <= ACTIVATION_DEADLINE_MS + SLACK_MS and
                reasons == {"not-connected", "other-handle"} and not rows(r"activation_fallback sent=") and
                calls() == 0, f"Handsfree never usable: finish at CONNECTED+{at} ms, skip reasons {reasons}, "
                f"{calls()} BTPairingResult calls; rows {rows(fallback_rx)}")
        print(f"ACTIVATION {gateprofile.name()}: Handsfree never usable -> skipped={sorted(reasons)} -> "
              f"activation-timeout at CONNECTED+{at} ms, no BTPairingResult", flush=True)
        return
    deadline = time.monotonic() + (ACTIVATION_DEADLINE_MS + 1000) / 1000
    while time.monotonic() < deadline and not rows(r"^\d+ activation_fallback sent=") and \
            not rows(r"^\d+ finish reason="):
        time.sleep(0.1)
    sent = [m for m in rows(fallback_rx) if m[1] == "sent"]
    if not sent or sent[0][2] != "1":
        st = r.state()
        raise AssertionError(
            f"MISSING DAEMON FALLBACK (adv1 B11): {gateprofile.name()} profile, GAL 1.{gateprofile.HU['minor']}: "
            f"the phone skipped the pairing request, the session is connected (state={st.get('state')}, "
            f"activated={st.get('activated')}, pairreq={st.get('pairreq')}); Handsfree queries {r.bca_queries}; "
            f"daemon rows: {rows(r'^\d+ (?:activation_fallback|finish reason=).*$')[-6:]}; "
            "the gate does not send BTPairingResult")
    fb = sent[0]
    sent_at, sent_ms = int(fb[0]), int(fb[3])
    skips = [m for m in rows(fallback_rx) if m[1] == "skipped"]
    # adv5/adv6 codex-a: the deciding Handsfree answer is judged from the BCA stand-in's own record, not the
    # daemon's row. It is the last service-1 REPLY before the send: qualifying (service 1, connected 3, the
    # offered device 7, BDS 100), after CONNECTED and after the last skip, and at most REPLY_SEND_MS
    # before the sent row. The daemon sends in the same pass as that reply (log row, final shim reread, send):
    # measured 1-10 ms under qemu, so 150 ms leaves a wide margin for scheduling under load while staying
    # well below the 200 ms anchor after an ordinary poll, which a cached answer cannot beat. The query may
    # have been SAMPLED before the owned StartBtConnection (in flight when it came); the final shim reread
    # sees the start, and the stock order below still holds.
    last_skip = max((int(m[0]) for m in skips), default=0)
    replies = sorted((at, entry, reply) for svc, entry, reply, at in r.bca_queries if svc == 1 and at <= sent_at)
    deciding = replies[-1] if replies else None
    hf = [deciding[1]] if deciding else []
    if not (len(sent) == 1 and deciding and deciding[2] == (1, 3, 7, 100) and fb[4:] == ("1", "3", "7", "100") and
            deciding[0] >= max(connected, last_skip) and sent_at - deciding[0] <= REPLY_SEND_MS):
        print(f"deciding reply {deciding}, sent row {fb}, {len(sent)} sent rows, last skip @{last_skip}, "
              f"queries {r.bca_queries}", flush=True)
        raise AssertionError("fallback without a qualifying Handsfree reply immediately before the send")
    shim_log = lambda: "".join((r.rig.tmp / "waa" / f).read_text(errors="replace") for f in ("log.1", "log")
                               if (r.rig.tmp / "waa" / f).is_file())
    if plan is None:  # the video setup's StartBtConnection, before CONNECTED + 2 s: sent on it, no grace
        owned = [int(t) for t in re.findall(r"^\d+ ev @(\d+) bt-signal a=0x2 b=0x1\b", shim_log(), re.M)
                 if int(t) >= (connected & 0xffffffff)]
        lag = (sent_at & 0xffffffff) - owned[0] if owned else None
        # the stock stall (E11, or the libdbus reply race itself in any case) gives the start only after about
        # 25 s; until then every check skips for the missing start, and the send must still follow that start
        # promptly, within the extended cutoff
        stalled = stalled_ok(r, mark, dm, sent_ms) and all(m[2] == "btstart" for m in skips)
        require((stalled or not skips and sent_ms < FIRST_CHECK_MS) and lag is not None and 0 <= lag <= SLACK_MS,
                f"fallback at CONNECTED+{sent_ms} ms, {lag} ms after the owned StartBtConnection (want at most "
                f"{SLACK_MS}, before the +{FIRST_CHECK_MS} ms upper bound), skips {skips}")
        print(f"FALLBACK on the stock start: CONNECTED+{sent_ms} ms, {lag} ms after StartBtConnection", flush=True)
    elif plan == "daemon-pause":  # the start predates the daemon's CONNECTED: its first look sends
        require(not skips and sent_ms <= SLACK_MS,
                f"fallback at CONNECTED+{sent_ms} ms (the start was already set: want at most {SLACK_MS}), "
                f"skips {skips}")
    elif plan == "hf-recovers":
        require(skips and sent_ms < ACTIVATION_DEADLINE_MS,
                f"Handsfree recovery: sent at CONNECTED+{sent_ms} ms, skips {skips}")
    elif plan in ("late-video", "late-video-slow"):  # the daemon waits for btstart, then sends promptly on it
        log = "".join((r.rig.tmp / "waa" / f).read_text(errors="replace") for f in ("log.1", "log")
                      if (r.rig.tmp / "waa" / f).is_file())
        owned = [int(t) for t in re.findall(r"^\d+ ev @(\d+) bt-signal a=0x2 b=0x1\b", log, re.M)
                 if int(t) >= (connected & 0xffffffff) + FIRST_CHECK_MS]
        lag = (sent_at & 0xffffffff) - owned[0] if owned else None
        if not (sent_ms < ACTIVATION_DEADLINE_MS and lag is not None and 0 <= lag <= SLACK_MS):
            print(f"late video: sent at CONNECTED+{sent_ms} ms, {lag} ms after the owned StartBtConnection "
                  f"(codex D23: promptly on that edge), skips {skips}", flush=True)
            raise AssertionError("late video: the fallback did not follow the owned StartBtConnection promptly")
        print(f"LATE VIDEO fallback {lag} ms after the BLM's StartBtConnection (CONNECTED+{sent_ms} ms)", flush=True)
    else:  # late: at least one not-connected skip, then a one-second recheck sends
        first_skip = int(skips[0][3]) if skips else -1
        require(skips and all(m[2] == "not-connected" for m in skips) and
                0 <= first_skip <= FIRST_CHECK_MS + SLACK_MS and
                sent_ms >= first_skip + RECHECK_MS and (sent_ms < ACTIVATION_DEADLINE_MS or stalled_ok(r, mark, dm, sent_ms)),
                f"late Handsfree: skips {skips}, sent at CONNECTED+{sent_ms} ms")
    r.wait("blm", "ActivateAapSession: Notify BT Connection Complete", 10, mark)
    r.wait_state(lambda s: s.get("activated") == "1" and s.get("pairreq") == "0", "activated=1 pairreq=0", 5)
    act = r.logged(r"^(\d+) projection_activated connected_ms=(\d+)", dm)
    require(int(act[1]) >= sent_at, f"activation row before the fallback row: {act[0]} / {fb[0]}")
    r.logged(r"resources sample=active load=[\d.]+,", int(act.start()) + dm)
    time.sleep(1)
    require(calls() == 1 and len(re.findall(r"activation_fallback sent=1", daemon())) == 1,
            f"the daemon's fallback reached jciAAPA {calls()} times")
    print(f"ACTIVATION {gateprofile.name()} GAL 1.{gateprofile.HU['minor']}: no pairing request -> Handsfree "
          f"check @{hf[0] - connected} ms -> daemon fallback connected_ms={sent_ms} -> projection_activated "
          f"connected_ms={act[2]} (activated=1 pairreq=0)", flush=True)
    # adv2 J3: Gearhead skips only the initial request; a late one after the fallback must be harmless
    lm = len((r.rig.tmp / "waa/log").read_text(errors="replace"))
    m2 = len(r.text("blm"))
    dm2 = len(r.logs_only())
    require(phone.bt_pairing_request(9, chain.PHONE_MAC), "the phone model skipped a non-initial pairing request")
    r.wait("blm", "RequestBTPairing: Requesting BTPairing", 10, m2)
    r.wait_state(lambda s: s.get("pairreq") == "1" and s.get("activated") == "1" and s.get("state") == "active",
                 "pairreq=1 after the late request", 5)
    # adv4 codex-a finding 4: BCA answers that request too; a second positive result leaves the session
    # active with one activation (a second negative would end projection: connect-mode-mtp)
    require(r.dbus(r.hmi_bus, "BTPairingResult", "boolean:true").returncode == 0, "BCA answer to the late request")
    time.sleep(3)
    st = r.state()
    log = (r.rig.tmp / "waa/log").read_text(errors="replace")[lm:]
    blm = r.text("blm")[m2:]
    require(re.search(r" bt-signal a=0x[12] ", log) and st.get("state") == "active" and calls() == 2 and
            st.get("activated") == "1" and "finish reason=" not in r.logs_only()[dm2:] and
            "SwitchConnectMode" not in blm and "ActivateAapSession: Notify BT Connection Complete" not in blm,
            f"late pairing request after the fallback: {st}, {calls()} BTPairingResult calls; "
            f"daemon {r.logs_only()[dm2:][-800:]}")
    print("ACTIVATION late pairing request after the fallback: handed to BCA, its positive answer kept the "
          "session (one activation, two results)", flush=True)
    if plan is None:
        shim_evidence(r, dm)
    stock_order(r, mark, dm, attempt_ms)


# The v3 state lines the real preload publishes (waa/tests/aacfix gate, fault builds and receiver gate).
# This harness has no media player, so the lines stand in for what the preload observed; the audio path
# itself is proved by the aacfix and receiver gates with the stock library under qemu.
V3_HEALTHY = ("aacfix=1 gen=30 sess=1 offer=aac offer_why=- advert=aac path=own own_units=142 own_pcm=573440 "
              "own_first_ms=122 own_err=0 own_wait=0 rescued=140 resc_ok=140 resc_wait=0 own_drop=0 own_cpu_ms=1234 "
              "first_write_ms=150 switch=0 switch_why=- verdict=- verdict_why=- win_units=0 win_out=0 "
              "own_rebuild=0 stop_ms_max=612 dev_nz=140 own_nz=142 xrun=0 own_q_max=2 "
              "own_sched=2/16>other own_aff=0x3 verdict_ms=0\n")
# OWN_CHAIN="aacparse ! beepdec ! audioresample ! identity drop-probability=1.0": one rebuild, then
# the second pipeline fails before any PCM (win_units >= 141, win_out 0) and the process verdicts.
V3_NOOUT = ("aacfix=1 gen=30 sess=1 offer=aac offer_why=- advert=pcm path=own own_units=235 own_pcm=0 "
            "own_first_ms=-1 own_err=1 own_wait=0 rescued=0 resc_ok=0 resc_wait=0 own_drop=0 own_cpu_ms=100 "
            "first_write_ms=-1 switch=0 switch_why=- verdict=aac-dead verdict_why=own-noout "
            "win_units=235 win_out=0 own_rebuild=1 stop_ms_max=612 dev_nz=0 own_nz=235 xrun=0 own_q_max=141 "
            "own_sched=2/16>other>fail own_aff=0x3 verdict_ms=12345\n")
V3_PCM = ("aacfix=1 gen=30 sess=1 offer=aac offer_why=- advert=aac path=pcm own_units=0 own_pcm=0 "
          "own_first_ms=-1 own_err=0 own_wait=0 rescued=71 resc_ok=71 resc_wait=0 own_drop=0 own_cpu_ms=0 "
          "first_write_ms=-1 switch=0 switch_why=- verdict=- verdict_why=- win_units=0 win_out=0 "
          "own_rebuild=0 stop_ms_max=612 dev_nz=0 own_nz=0 xrun=0 own_q_max=0 "
          "own_sched=2/16>other own_aff=0x3 verdict_ms=0\n")


# E11: the BLM call that the stock libdbus reply race stalled in both gate failures of 2026-12-06 (an AddMatch
# of a vehicle-data callback registered at session start, libjcidbus+0x8630); blocktrace.h WAA_BT_STALL_MATCH
STALL_RULE = "Veh_V_ActlEng"
STALL_MS = 25000  # libdbus's default reply timeout, the length of the race's stall


def exercise(r, args, product, scenario):
    cold = scenario == "E3"
    r.variant = scenario
    if scenario == "E11-stock-stall":
        # The outcome of the stock libdbus 1.6.4 reply race made deterministic: the BLM worker waits 25 s in
        # that AddMatch while its dispatch thread reads the reply. On the car the same stock code can do this
        # (stalls/NOTES.md); without our daemon the session simply continues after 25 s. Expected: the
        # wireless session survives it like a wired one (same phone link, activation after the stall).
        os.environ["WAA_BT_STALL_MATCH"] = STALL_RULE
        r.stack.callback(os.environ.pop, "WAA_BT_STALL_MATCH", None)
        # pinned: a shorter stall would end before the 15 s cutoff and prove nothing about the extension
        saved = os.environ.get("WAA_BT_STALL_MS")
        os.environ["WAA_BT_STALL_MS"] = str(STALL_MS)
        r.stack.callback(lambda: os.environ.pop("WAA_BT_STALL_MS", None) if saved is None else
                         os.environ.__setitem__("WAA_BT_STALL_MS", saved))
        r.races_before = len(chain.RACES)
        scenario = "E1"
    r.selftest_fail = scenario == "E2-aac-fail"
    r.repair = scenario == "E2-aac-repair"  # INSTALL settled on timeout; the daemon's boot re-run repairs it
    r.stream = scenario.startswith("E2-aac") and not r.selftest_fail  # aac-only advert with the REAL preload
    if r.stream or r.selftest_fail:
        require(args.aacfix.is_file(), "MX5DR_ARM_BUILD/waa/libwaa-aacfix.so is missing")
        r.real_preload = True
        scenario = "E2"
    r.setup(args, product, cold or r.fault == "early-offer")
    if r.stream or r.selftest_fail:
        # A later daemon rule reads the live aap_service pid; this harness runs it under qemu, so the
        # fixture state publishes pid=30 and the same value is injected after setup creates r.env.
        r.env["WAA_AAP_PID"] = "30"
        # the strike file lives in the installer directory on the car; the stock rootfs is read-only
        # here, so point the daemon at the writable dynamic-persist fixture directory instead.
        d = r.rig.dp / "mx5-aa-dr/waa"
        d.mkdir(parents=True, exist_ok=True)
        r.env["WAA_AAC_STRIKE"] = str(d / "aac-strike")
    if r.selftest_fail:
        # the installer's self-test failed on this unit: marker of this build, mode stock, live adverts
        d = r.rig.dp / "mx5-aa-dr/waa"
        d.mkdir(parents=True, exist_ok=True)
        build = hashlib.sha256((product / "arm/waa-daemon").read_bytes()).hexdigest()[:12]
        (d / "aac-selftest").write_text(f"fail why=error ms=860 build={build}\n")
        (d / "aac-selftest").chmod(0o600)
        (d / "stream-mode").write_text("stock\nwhy=selftest-error\n")
        (d / "stream-mode").chmod(0o600)
        a = r.rig.tmp / "waa-aac"
        a.mkdir(exist_ok=True, mode=0o700)
        a.chmod(0o700)
        r.env["WAA_STREAM_MODE"] = str(d / "stream-mode")
        r.env["WAA_SELFTEST"] = str(d / "aac-selftest")
    if r.stream:
        # The marker of this build keeps the daemon's start-time self-test re-run off. The preload
        # publishes its own offer state; only the post-discovery state lines below stand in for media
        # (this harness has no real player, so the audio path itself is proved by waa/tests/receiver).
        d = r.rig.dp / "mx5-aa-dr/waa"
        d.mkdir(parents=True, exist_ok=True)
        mode = d / "stream-mode"
        build = hashlib.sha256((product / "arm/waa-daemon").read_bytes()).hexdigest()[:12]
        (d / "aac-selftest").write_text(f"pass ms=1 bytes=1 build={build}\n")
        (d / "aac-selftest").chmod(0o600)
        a = r.rig.tmp / "waa-aac"
        a.mkdir(exist_ok=True, mode=0o700)
        a.chmod(0o700)  # state.c refuses a directory that is not private to this uid
        r.env["WAA_STREAM_MODE"] = str(mode)
        r.env["WAA_SELFTEST"] = str(d / "aac-selftest")
        r.env["WAA_AAC_DIR"] = str(a)
        if r.repair:
            # INSTALL's timeout decision: stock mode, a timeout marker of this build, but the derived
            # files are kept (D3). The daemon re-runs the test at boot and writes mode aac for NEXT start.
            (d / "aac-selftest").write_text(f"fail why=timeout ms=17000 build={build}\n")
            (d / "aac-selftest").chmod(0o600)
            mode.write_text("stock\nwhy=selftest-timeout\n")  # INSTALL's settled mode, before the boot repair
            mode.chmod(0o600)
            r.env["WAA_SELFTEST_BOOT_MS"] = "0"
            # The boot re-run executes the real payload script with the stock ash. Give it a fast pass
            # stand-in under a private payload dir; the installer's marker/mode paths stay the same.
            payload = r.rig.tmp / "selftest-payload"
            payload.mkdir(exist_ok=True)
            (payload / "aac-selftest.sh").write_text('#!/bin/sh\necho "pass ms=1 bytes=1"\nexit 0\n')
            (payload / "aac-selftest.aac").write_bytes(b"placeholder AAC clip")
            r.env["WAA_PAYLOAD_DIR"] = str(payload)
    if r.repair:
        # The shim decides the attribute file once per aap_service lifetime. To prove what the NEXT
        # start is offered, let the daemon's boot repair finish BEFORE the receiver starts.
        r.start_daemon()
        r.logged(r"stream_selftest_result pass .* next=aac", seconds=15)
        require(mode.read_text() == "aac\n", "the repair pass did not write mode aac: " + mode.read_text())
        print("STREAM E2-aac-repair: boot re-run passed, mode aac for next start", flush=True)
    if not cold:
        r.stock(args, scenario == "E5a")
    if scenario in ("E7-no-hf", "E10-hf-withdrawn"):
        r.hf_clock = r.private / "clock-input"
        r.hf_clock.write_bytes(bytes(12))
        r.env["WAA_TEST_CLOCK"] = str(r.hf_clock)
    if not r.repair:
        r.start_daemon()
    if not cold and scenario != "E5a" and r.fault != "early-offer":
        r.logged("ap stations=0", seconds=20)
    if scenario in ("E1", "E2") and not r.fault:
        r.wait_state(lambda s: s.get("last_cmd") == "listen-ok", "boot listener before dial")
        updates = re.findall(r"^IPC update-info ip=(\S+) port=(\d+)", r.text("blm"), re.M)
        require(updates == [(r.env["WAA_AP_IP"], "5288")], f"pre-dial receiver updates: {updates}")
        print(f"BEFORE DIAL {scenario} gen={r.state()['gen']} receiver_updates=1", flush=True)
    r.hf_plan = {"E7-late-hf": "late", "E7-no-hf": "never", "E8-late-video": "late-video",
                 "E9-daemon-pause": "daemon-pause", "E10-hf-withdrawn": "hf-withdrawn",
                 "E10-hf-recovers": "hf-recovers", "E8-slow-bca": "late-video-slow"}.get(scenario)
    if r.hf_plan == "late-video-slow":  # adv6 codex-a: a responsive but slow BCA, Handsfree connected throughout
        r.bca_state("hold 1 250 450")
    if r.hf_plan in ("late", "never"):  # BCA's Handsfree row before the attempt: failed (BDS status 104)
        r.bca_state("state 1 6 0 104 -")
    if r.variant == "E2-aac-wired":
        # A wired Android Auto session in a wireless-enabled aac start is judged by the same rules.
        a = r.rig.tmp / "waa-aac"
        r.peer("usb-aa-attach")
        r.wait_state(lambda s: s.get("wired_busy") == "1", "wired session up", 10)
        r.logged("transport=wired sample=active")
        (a / "state").write_text(
            "aacfix=1 gen=30 sess=1 offer=aac offer_why=- advert=aac path=pcm own_units=0 own_pcm=0 "
            "own_first_ms=-1 own_err=0 own_wait=0 rescued=71 resc_ok=71 resc_wait=0 own_drop=0 own_cpu_ms=0 "
            "first_write_ms=-1 switch=0 switch_why=- verdict=- verdict_ms=0\n")
        r.peer("usb-aa-detach")
        r.wait_state(lambda s: s.get("wired_busy") == "0", "wired session ended", 10)
        mode = r.rig.dp / "mx5-aa-dr/waa/stream-mode"
        r.logged("sample=end session=wired")  # the session end's stream-aac3 row: the mode and stream-aac are written
        # SPEC2: one wired session is neither a wireless connection miss nor a phone-pcm vote.
        require(mode.read_text() == "aac\n", "a wired session lowered the mode: " + mode.read_text())
        require("stream-aac gen=30 sess=1 advert=aac path=pcm own_units=0 own_pcm=0 own_skip=0 own_first_ms=-1 "
                "own_err=0 own_wait=0 rescued=71 resc_ok=71 resc_wait=0 switch=0 switch_why=- verdict=- "
                "verdict_why=- offer_why=- session=wired" in r.logs_only(),
                "no wired stream-aac row:\n" + r.logs_only()[-1500:])
        print("STREAM E2-aac-wired: rescued PCM on a wired session judged, mode aac, session=wired row", flush=True)
        return
    actor = Actor(r)
    if cold:
        check_hold(actor.recv(7, "hold"))
        r.stock(args)
        actor.quiet(max(0, actor.dials[0] + 12.5 - time.monotonic()))
        (r.radio / "var/blmnms_bootjdg").touch()
    if scenario == "E5a":
        check_hold(actor.recv(7, "hold"))
        actor.quiet(1)
        logs = r.logs_only()
        require(logs.count("offers_stopped reason=pin-failed") == 1 and "pty_write_ms=" not in logs
                and "hold_write_ms=" in logs, "pin-failed hold diagnostics")
        return
    if scenario == "E5b":
        actor.credentials()
        end = int(r.logged(r"^(\d+) finish reason=tcp-timeout failures=1 stopped=0", actor.dm, 82)[1])
        # codex23: a first successful ConnectStatus (type 6, value 0) starts a 40 s deadline (32 s socket
        # sequence + 8 s handoff); with credentials written and no status the ceiling is 80 s from the offer
        joined = int(r.logged(r"^(\d+) wpp=PHONE_STATUS type=6 value=0", actor.dm)[1])
        offered = int(r.logged(r"^(\d+) wpp=START_SENT", actor.dm)[1])
        require(40000 <= end - joined <= 40000 + SLACK_MS and end - offered <= 80000 + SLACK_MS,
                f"no-accept deadline: {end - joined} ms after ConnectStatus, {end - offered} ms after the offer")
        print(f"E5b tcp-timeout {end - joined} ms after ConnectStatus 0 (deadline 40000 ms)", flush=True)
        actor.quiet(0.2)
        require("tcp_accepted" not in r.logs_only() and "wpp=CREDENTIALS_SENT" in r.logs_only(),
                "missing no-TCP evidence")
        return
    if scenario == "E6-armed":
        actor.credentials()
    else:
        drop = actor.session()
    if r.variant == "E11-stock-stall":
        end = re.search(r"^PEER injected-stall end fd=\d+ ms=(\d+)", r.text("blm"), re.M)
        require(end, "E11: the injected 25 s worker stall did not run (rule not seen at session start)")
        require(len(chain.RACES) > r.races_before, "E11: the stall was not classified as the stock race")
        require(int(end[1]) == STALL_MS, f"E11: the stall ran {end[1]} ms, not the pinned {STALL_MS} ms")
        # the stall must cross the original cutoff, and the daemon must move it exactly once
        daemon = r.logs_only()[actor.dm:]
        ext = re.findall(r"^\d+ activation_extend reason=no-btstart connected_ms=(\d+)", daemon, re.M)
        sent = re.search(r"^\d+ activation_fallback sent=1 connected_ms=(\d+)", daemon, re.M)
        # the row is on the daemon's own CONNECTED clock; a late daemon start or a descheduled daemon only
        # delays it, so no fixed upper bound: after the original cutoff and before the send
        require(len(ext) == 1 and sent and ACTIVATION_DEADLINE_MS <= int(ext[0]) <= int(sent[1]) < EXTENDED_DEADLINE_MS and
                "activation_timeout" not in daemon,
                f"E11: want one activation_extend after the 15 s cutoff and the send after it, got extend {ext}, "
                f"sent {sent and sent[1]}")
        print(f"STOCK-STALL survived: worker stalled {end[1]} ms at session start, same phone link activated",
              flush=True)
    if scenario == "E2":
        mode = r.rig.dp / "mx5-aa-dr/waa/stream-mode"
        if r.variant == "E2-aac-fail":
            _, sinks = stream.services(actor.discovery)
            media = [(ch, c) for ch, c, s, a, _ in sinks if s == "MEDIA"]
            require(media == [(4, "PCM")], f"a failed self-test must advertise PCM only: {media}")
            build = hashlib.sha256((product / "arm/waa-daemon").read_bytes()).hexdigest()[:12]
            require(f"stream_selftest fail why=error ms=860 build={build}" in r.logs_only(),
                    "no selftest-fail start row:\n" + r.logs_only()[-1500:])
            # INSTALL does not derive an AAC file when the marker failed: the receiver parses the live
            # file and the preload is never asked for a derived one (offer_why stays "-"). The
            # derived-file refusal (offer_why=selftest) is covered by the stream fixture and the
            # receiver gate's no-selftest case.
            state_file = r.rig.tmp / "waa-aac/state"
            st = state_file.read_text() if state_file.exists() else "(no state)"
            require(mode.read_text() == "stock\nwhy=selftest-error\n", "the self-test decision was lifted")
            print(f"STREAM E2-aac-fail: PCM advert, preload {st.strip()}", flush=True)
        if r.stream:
            # The fake phone received the preload's real AAC-only discovery (ONE media sink, AAC-LC).
            _, sinks = stream.services(actor.discovery)
            media = [(ch, c) for ch, c, s, a, _ in sinks if s == "MEDIA"]
            require(media == [(4, "AAC_LC")], f"the real preload did not advertise one AAC-LC sink: {media}")
            sw = (r.rig.tmp / "waa-aac/chswap").read_text().split()
            require(sw[:1] == ["aac-only"], f"the real preload did not patch the codec list: {sw}")
            print(f"DISCOVERY E2-aac: one media sink {media}, chswap {' '.join(sw[:2])}", flush=True)
        if r.variant == "E2-aac-noout":
            # The aacfix gate's fault build (OWN_CHAIN="aacparse ! beepdec ! audioresample ! identity
            # drop-probability=1.0") rebuilds once, then fails before any PCM. The daemon records one
            # strike within 2 s and leaves this session up; mode stays aac.
            (r.rig.tmp / "waa-aac/state").write_text(V3_NOOUT)
            wait_for(lambda: "stream_verdict why=own-noout first_why=- strike=1 at=12345" in r.logs_only()[actor.dm:], 2)
            require(mode.read_text() == "aac\n", "the first strike lowered the mode: " + mode.read_text())
            require(re.search(r"stream_verdict why=own-noout first_why=- strike=1 at=12345 session=wireless", r.logs_only()[actor.dm:]),
                    "no stream_verdict row:\n" + r.logs_only()[actor.dm:][-1500:])
            require("shim_ended" not in r.logs_only()[actor.dm:], "the verdict ended the session")
            print("STREAM E2-aac-noout: one rebuild, own-noout, strike 1, mode aac, session still up", flush=True)
        drop()
        if r.variant == "E2-aac":
            # A strike from another boot must be cleared by a healthy v3 session (141 units, half the
            # eligible PCM, a rescue accept, no verdict). Publish after the drop so the preload's
            # deinit cannot overwrite the line before the daemon's session-end read.
            strike = r.rig.dp / "mx5-aa-dr/waa/aac-strike"
            strike.write_text("n=1 boot=boot-0 pcm=0\n")
            (r.rig.tmp / "waa-aac/state").write_text(V3_HEALTHY)
        if r.variant == "E2-aac-pcm":
            (r.rig.tmp / "waa-aac/state").write_text(V3_PCM)
        r.logged(r"shim_ended reason=disconnected", actor.dm)
        r.logged("resources sample=end", actor.dm)
        r.wait_state(lambda s: s["ready"] == "1", "cleanup confirmed")
        actor.quiet(0.5)
        actor.close()
        if r.variant == "E2-aac":
            require("stream_strike cleared" in r.logs_only()[actor.dm:], "a healthy v3 session did not clear the strike")
            require(not (r.rig.dp / "mx5-aa-dr/waa/aac-strike").exists(), "the strike file survived health")
        if r.variant == "E2-aac-noout":
            require(mode.read_text() == "aac\n", "the session's end changed the first-strike mode")
            verdict_rows = [line for line in r.logs_only().splitlines() if "stream_verdict" in line]
            require("stream_verdict why=own-noout first_why=- strike=1 at=12345 session=wireless win_units=235 win_out=0" in r.logs_only(),
                    "no wireless verdict row (found {}):\n{}".format(
                        verdict_rows, "\n".join(verdict_rows) + r.logs_only()[-800:]))
            require("stream-aac gen=30 sess=1 advert=pcm path=own own_units=235 own_pcm=0 own_skip=0 own_first_ms=-1 "
                    "own_err=1 own_wait=0 rescued=0 resc_ok=0 resc_wait=0 switch=0 switch_why=- "
                    "verdict=aac-dead verdict_why=own-noout offer_why=- session=wireless" in r.logs_only(),
                    "no wireless verdict stream-aac row:\n" + r.logs_only()[-1500:])
            require("stream-aac2 gen=30 sess=1 verdict_ms=12345 own_drop=0 own_cpu_ms=100 first_write_ms=-1 "
                    "win_units=235 win_out=0 xrun=0 own_q_max=141 own_rebuild=1 stop_ms_max=612 dev_nz=0 "
                    "own_nz=235 own_sched=2/16>other>fail own_aff=0x3 idle_err=0 session=wireless" in r.logs_only(),
                    "no verdict stream-aac2 row with own_rebuild:\n" + r.logs_only()[-1500:])
        second = Actor(r)
        drop2 = second.session()
        require(second.arm_gen == actor.arm_gen, "BLM generation changed between E2 sessions")
        if r.stream:
            st = r.state()
            require((st.get("xml"), st.get("stream"), st.get("xml_why")) == ("derived", "aac", "ok"),
                    f"stream mode not applied: {st}")
            if r.repair:
                # The mode row alone is not the repair: assert what the SHIM offers the next start.
                _, sinks = stream.services(second.discovery)
                media = [(ch, c) for ch, c, s, a, _ in sinks if s == "MEDIA"]
                require(media == [(4, "AAC_LC")], f"the repaired next start did not offer AAC: {media}")
                require((r.rig.dp / "mx5-aa-dr/waa/aap-ucp.aac.xml").is_file(),
                        "the derived file was removed before the next start")
                print(f"STREAM E2-aac-repair: next start xml=derived stream=aac, media sink {media}", flush=True)
            if r.variant == "E2-aac":
                row = r.logged(r"^\d+ stream mode=aac xml=derived media=aac aac_frames=142 aac_err=0 aac_starts=- "
                               r"playing=- next=aac why=- own_fail=- misses=0 aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 "
                               r"gap1000=0 gap_max=0 gap_at=- push_wait=- wait_run=-$", actor.dm)
                require("stream-aac gen=30 sess=1 advert=aac path=own own_units=142 own_pcm=573440 own_skip=0 "
                        "own_first_ms=122 own_err=0 own_wait=0 rescued=140 resc_ok=140 resc_wait=0 switch=0 "
                        "switch_why=- verdict=- verdict_why=- offer_why=- session=wireless" in r.logs_only(),
                        "no real own-path stream-aac row:\n" + r.logs_only()[-1500:])
                require("stream-aac2 gen=30 sess=1 verdict_ms=0 own_drop=0 own_cpu_ms=1234 first_write_ms=150 "
                        "win_units=0 win_out=0 xrun=0 own_q_max=2 own_rebuild=0 stop_ms_max=612 dev_nz=140 "
                        "own_nz=142 own_sched=2/16>other own_aff=0x3 idle_err=0 session=wireless" in r.logs_only(),
                        "no real own-path measurement row with the SPEC3 keys:\n" + r.logs_only()[-1500:])
                print(f"STREAM E2-aac: real preload v3 advert and healthy line, strike cleared; daemon row: "
                      f"{row[0].split(' ', 1)[1]}", flush=True)
            if r.variant == "E2-aac-noout":
                # The same failing build on a second boot: a fresh strike file makes this verdict strike 2.
                (r.rig.dp / "mx5-aa-dr/waa/aac-strike").write_text("n=1 boot=boot-0 pcm=0 why=own-noout\n")
                (r.rig.tmp / "waa-aac/strike-recorded").unlink(missing_ok=True)
                (r.rig.tmp / "waa-aac/state").write_text(
                    V3_NOOUT.replace("sess=1", "sess=2").replace("verdict_ms=12345", "verdict_ms=12346"))
                wait_for(lambda: mode.read_text() == "stock\nwhy=aac-dead\n", 3)
                # The rename is visible while the daemon still syncs the
                # directory. Wait for its separate verdict publication.
                r.logged(r"stream_verdict why=own-noout first_why=own-noout strike=2 at=12346 session=wireless", second.dm)
                print("STREAM E2-aac-noout: second boot, strike 2 -> stock why=aac-dead", flush=True)
            if r.variant == "E2-aac-pcm":
                # Second wireless session with PCM at the AAC sink: two in a row settle on phone-pcm.
                (r.rig.tmp / "waa-aac/state").write_text(V3_PCM.replace("sess=1", "sess=2"))
                (r.rig.tmp / "waa-aac/state").write_text(
                    V3_PCM.replace("sess=1", "sess=2").replace("rescued=71 resc_ok=71", "rescued=142 resc_ok=142"))
                drop2()
                # the mode write happens just before the session's stream row, so wait for that row
                r.logged(r"stream mode=aac xml=derived media=pcm .* next=stock why=phone-pcm", second.dm)
                require(mode.read_text() == "stock\nwhy=phone-pcm\n",
                        "two wireless PCM sessions did not settle on phone-pcm: " + mode.read_text())
                print("STREAM E2-aac-pcm: two wireless PCM sessions -> stock why=phone-pcm", flush=True)
            if r.variant == "E2-aac":
                require(mode.read_text() == "aac\n", "stream-mode changed")
            if r.variant == "E2-aac-noout":
                require(mode.read_text() == "stock\nwhy=aac-dead\n", "the second-boot mode changed")
            if r.variant == "E2-aac-pcm":
                require(mode.read_text() == "stock\nwhy=phone-pcm\n", "phone-pcm mode changed")
    if scenario == "E3":
        require(actor.link.received == [9, 1, 3], "unexpected held-link frame sequence")
        require(r.logs_only().count("hold_write_ms=") == 1 and "offer_after_hold_ms=" in r.logs_only(),
                "cold link hold count")
    if scenario == "E4":
        mark = len(r.text("blm"))
        r.peer("usb-aa-attach")
        r.logged("shim_ended reason=usb-aa-attach", actor.dm)
        r.wait("blm", "IPC devinfo transport=1 serial=USBAOA0001", 12, mark)
        r.wait("service", "Checking AOA mode with serial ID = USBAOA0001", 12, actor.sm)
        r.wait("blm", "eCurStatus=0, iStatus=294", 12, mark)
        log = r.text("blm")[mark:]
        require(log.index("Clear the connected DeviceInfo") < log.index("Serial=USBAOA0001"),
                "USB stored before wireless cleanup")
        r.peer("usb-aa-detach")
        chain.ping_ack(r)
        wait_for(lambda: len(re.findall(r"^PEER ping done=", r.text("blm"), re.M)) >= 20, "20 pings", r=r)
        healthy, stats = chain.l5_check(r.text("blm"))
        if not healthy:  # a credited stock race inside the window: not measured, the scenario repeats
            chain.race_overlap(r, r.text("blm"), f"{scenario} L5")
        require(healthy, stats)
        actor.quiet(0.5)
        print("L5", stats)
    if scenario == "E5c":
        r.identity(101)
        r.logged("offers_stopped reason=bds-restarted", actor.dm)
        r.logged("finish reason=quiesce", actor.dm)
        r.logged("bds_restarted scope=this_boot", actor.dm)
        wait_for(lambda: not (r.radio / "ap/ready").exists(), "AP release", r=r)
        # Owner 2026-12-05: a bds restart stops offers for this boot only (no file).
        require(not (r.private / "bt-fail").exists() and not (r.private / "disable-next-start").exists(),
                "no cross-boot latch after a bds restart")
        actor.quiet(0.3)
    if scenario.startswith("E6"):
        before = r.state()
        require(before["state"] == ("armed" if scenario == "E6-armed" else "active"),
                f"wrong state before ServiceTerm: {before}")
        radio_pids = {}
        for label in ("hostapd", "dhcp"):
            pid, born = (r.radio / "ap" / (label + ".child")).read_text().split()
            radio_pids[pid] = born
        mark = len(r.text("blm"))
        r.peer("stop")
        r.wait("blm", "ServiceTerm: Terminating AAPA Service", 15, mark)
        r.wait("blm", "aap_destroy_session returns 0", 20, mark)
        final = r.wait_state(lambda s: s.get("retired") == "1", "retired generation", 5)
        require(final["gen"] == before["gen"] and final["why"] == "retired"
                and final["ready"] == "0" and final["state"] == "idle"
                and final["last_end"] == "service-stop"
                and int(final["ended"]) == int(before["ended"]) + 1,
                f"bad retirement: {before} -> {final}")
        decision = r.logged(r"shim-retired reason=(service-stop|fifo-loss|shim-restarted)", actor.dm)
        require(r.daemon.wait(12) == 0, "daemon shutdown")
        r.logged(r"finish reason=(service-stop|fifo-loss|shim-restarted) failures=0 stopped=0", actor.dm)
        for leaf in ("ready", "session", "request", "hostapd.child", "dhcp.child", "stop",
                     "station.mac", "address.owned", "hostapd.conf", "dhcp.conf", "leases", "udhcpd.pid"):
            require(not (r.radio / "ap" / leaf).exists(), "residual AP " + leaf)
        for pid, born in radio_pids.items():
            stat = Path("/proc") / pid / "stat"
            try:
                fields = stat.read_text().rsplit(")", 1)[1].split()
            except FileNotFoundError:
                continue
            require(fields[19] != born, "residual radio child " + pid)
        require(not (r.radio / "address").exists() and not (r.radio / "rules").read_text(),
                "residual AP address or firewall rules")
        with socket.socket() as probe:
            probe.settimeout(1)
            require(probe.connect_ex(actor.endpoint) != 0, "stock TCP listener survived ServiceTerm")

        print(f"CLEANUP {scenario} gen={final['gen']} observed={decision[1]} "
              f"ended={final['ended']} last_end={final['last_end']}", flush=True)
        try:
            rc = r.blm.wait(8)  # includes blm_host's 3 s linger after ServiceTerm returns
        except subprocess.TimeoutExpired:
            extra = r.race_extension("BLM exit after ServiceTerm")
            try:
                rc = r.blm.wait(extra) if extra else None
            except subprocess.TimeoutExpired:
                rc = None
        if rc is None:
            # Our guarantee first: a process that has not exited still holds a live, retired control
            # thread (a fresh reply), so a shim hang cannot hide behind a stock UnInit hang.
            (r.report / f"{scenario}-threads.txt").write_text(chain.host_threads(r.blm.pid))
            fd = os.open(r.rig.tmp / "waa/ctl", os.O_WRONLY | os.O_NONBLOCK)
            try:
                require(os.write(fd, b"status\n") == 7, "incomplete retirement probe")
            finally:
                os.close(fd)
            r.wait_state(lambda s: s["gen"] == final["gen"] and s["retired"] == "1"
                         and s["ready"] == "0" and s["last_cmd"] == "status"
                         and int(s["cmd_seq"]) == int(final["cmd_seq"]) + 1,
                         "status from the live retired shim", 2, measure=True)
        log = r.text("blm")[mark:]
        try:  # the retirement above (final) was observed before any teardown fault could follow it
            stock = chain.stock_teardown(log, rc, True)
        except chain.TeardownFault as exc:  # the teardown from the stop on, without the settings dumps
            tail = "\n".join(line for line in log.splitlines()
                              if not re.search(r"ReceiveDeviceSettings: (Device\[|settingsBuf=)", line))
            raise AssertionError(f"{exc} rc={rc}: {tail[-6000:]}")
        print(f"BLM {scenario} stock={stock}", flush=True)


def product_env(preloads, **extra):
    extra.pop("MALLOC_CHECK_", None)
    extra.pop("MALLOC_PERTURB_", None)
    return blm["guest_env"](preloads, **extra)


def main():
    parser = argparse.ArgumentParser()
    for name in ("stock", "libpatch", "mx5dr"):
        parser.add_argument("--" + name, required=True, type=Path)
    for name in ("qemu", "proot", "cross"):
        parser.add_argument("--" + name, required=True)
    scenarios = ["E1", "E2", "E2-aac", "E2-aac-noout", "E2-aac-pcm", "E2-aac-wired", "E2-aac-fail", "E2-aac-repair", "E3", "E4", "E5a", "E5b", "E5c",
                 "E6-armed", "E6", "E7-late-hf", "E7-no-hf", "E8-late-video", "E8-slow-bca", "E9-daemon-pause",
                 "E10-hf-withdrawn", "E10-hf-recovers", "E11-stock-stall"]
    parser.add_argument("--scenarios", nargs="+", choices=scenarios, default=scenarios)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--negative-controls", action="store_true")
    args = parser.parse_args()
    # the real preload from the same ARM build as the daemon (MX5DR_ARM_BUILD/waa), not a stand-in
    args.aacfix = Path(args.mx5dr).parent / "waa/libwaa-aacfix.so"
    if gateprofile.car() and gateprofile.missing():
        print(f"FAIL car profile inputs missing in WAA_CAR_PROFILE={os.environ.get('WAA_CAR_PROFILE', '')}: "
              f"{gateprofile.missing()} (WAA_PROFILE=stock runs the stock profile only)", file=sys.stderr)
        raise SystemExit(1)
    print(f"profile {gateprofile.name()}", flush=True)
    # A live kernel-assigned UDP port gives concurrent runs distinct /24
    # gateways, including across checkouts. Stock receives its usual TCP port.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as lease, tempfile.TemporaryDirectory(prefix="waa-e2e-") as tmp:
        lease.bind(("127.0.0.1", 0))
        number = lease.getsockname()[1]
        args.ap_ip = f"127.{number >> 8}.{number & 255}.1"
        with socket.socket() as probe:
            try:
                probe.bind((args.ap_ip, 5288))
            except OSError as exc:
                holders = subprocess.check_output(["ss", "-tanp", "sport = :5288"], text=True)
                print(f"SKIP receiver endpoint {args.ap_ip}:5288 unavailable: {exc}\n{holders}", file=sys.stderr)
                raise SystemExit(77)
        print(f"receiver endpoint {args.ap_ip}:5288 pid={os.getpid()}", flush=True)
        work = Path(tmp)
        report = args.output / gateprofile.name() if args.output else work  # one directory per profile
        report.mkdir(exist_ok=True, parents=True)
        b, shim = blm["build"](args, work)
        # E7 (Handsfree peer late / never usable) exercises the daemon's activation fallback: car profile only
        chosen = [n for n in args.scenarios if gateprofile.car() or not n.startswith(("E7", "E8", "E9", "E10", "E11")) or n in sys.argv]
        cases = [(name, None, None) for name in chosen]
        if args.negative_controls:
            cases = [("E1", "early-offer", "StartRequest without matching arm-ok"),
                     ("E1", "wrong-port", "StartRequest port 5289"),
                     ("E3", "missing-hold", "missing complete empty hold")]
            if gateprofile.car():  # a shim that drops its activation evidence row (blm mutation 48)
                cases.append(("E1", "shim-silent-activation", "shim evidence row missing: activated"))
                # today's daemon order played by the gate: BTPairingResult(true) at +2 s before the late video
                cases.append(("E8-late-video", "early-fallback",
                              "late video: no video-sink setup in the BLM (activation came before it)"))
                # adv5 codex-a's mutant: the daemon reuses its last positive Handsfree answer at the stock start
                cases.append(("E10-hf-withdrawn", "cached-handsfree",  # never asks again once qualified
                              "late video: the daemon stopped polling Handsfree before the start"))
                # adv6 codex-a's mutants: reuse the last positive answer on the owned start; no wake on it
                cases.append(("E10-hf-withdrawn", "cached-on-start",
                              "Handsfree withdrawn before video: the daemon sent its fallback without a qualifying answer"))
                cases.append(("E8-late-video", "no-wake-on-start",
                              "late video: the fallback did not follow the owned StartBtConnection promptly"))
        normal = build_product(args, work, None)
        for name, passed in chain.teardown_selftest().items():  # teardown classifier controls
            if args.negative_controls:
                print(f"{'CAUGHT' if passed else 'MISSED'} checker {name}", flush=True)
            require(passed, "teardown classifier control missed: " + name)
        for scenario, fault, expected in cases:
            name = fault or scenario
            product = build_product(args, work, fault) if fault in (
                "missing-hold", "wrong-port", "cached-handsfree", "cached-on-start", "no-wake-on-start") else normal
            started = time.monotonic()
            case_shim = shim
            if fault == "shim-silent-activation":
                (work / "m48").mkdir(exist_ok=True)
                _, case_shim = blm["build"](args, work / "m48", 48)
            for attempt in (name, name + "-repeat"):
                try:
                    run_case(args, work, b, case_shim, report, product, scenario, fault, expected, attempt)
                    break
                except chain.StockRaceOverlap as exc:
                    if attempt != name:
                        raise AssertionError(f"{exc} (again in the repeat: the measurement could not be taken)")
                    print(f"NOT-MEASURED {exc}; repeating {name} once as {name}-repeat (both logs kept)", flush=True)
            print(f"PASS {name} elapsed_s={time.monotonic() - started:.1f}", flush=True)
        print(f"stock-dbus-reply-race observed={len(chain.RACES)} (worker stalled 25 s, recovered)", flush=True)
        print(chain.teardown_summary(), flush=True)


def run_case(args, work, b, shim, report, product, scenario, fault, expected, name):
    print("==", name, flush=True)
    r = Trial(args, work, b, shim, report, blm["Rig"], blm["preload"], product_env, blm["Fail"], name)
    r.fault = fault
    def deadline(signum, frame):
        raise TimeoutError(name + " exceeded 175 seconds")
    signal.signal(signal.SIGALRM, deadline)
    with r.stack:
        signal.alarm(175)  # 115 s of scenario plus one 30 s stock-race extension and its 6 s grace
        try:
            exercise(r, args, product, scenario)
        except (AssertionError, wpp.Fail) as exc:
            if expected != str(exc):
                raise
            print(f"CONTROL {fault} rejected: {exc}", flush=True)
        else:
            require(not fault, "control survived: " + name)
        finally:
            signal.alarm(0)
            if hasattr(r, "daemon"):
                terminate(r.daemon)
            if hasattr(r, "private"):
                (report / f"{name}-daemon.log").write_text(r.logs_only())
            # adv3 opus-b R5: what SAVE LOGS carries besides the daemon log (shim log and state, snapshots)
            if hasattr(r, "rig"):
                keep = [(r.rig.tmp / "waa" / f, "shim-" + f) for f in ("log.1", "log", "state")]
                if hasattr(r, "private"):
                    keep += [(r.private / f, f) for f in ("volatile.first", "volatile.snap", ".bds-snapshot")]
                for src, dst in keep:
                    if src.is_file():
                        shutil.copy(src, report / f"{name}-{dst}")


if __name__ == "__main__":
    main()
