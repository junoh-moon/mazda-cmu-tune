"""L2-L5: the BLM service running with the shim, the real aap_service and real libaap_interface."""
from contextlib import ExitStack
import os
from pathlib import Path
import re
import socket
import subprocess
import time

from gate import private_queue, child  # Codex receiver helpers (sys.path set by gate.py)

PSEUDO = "WAA-02000000000a"
PHONE_MAC = "02:00:00:00:00:0a"

BUS_CONF = """<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><apparmor mode="disabled"/><listen>tcp:host=127.0.0.1,port={port}</listen>
<auth>ANONYMOUS</auth><allow_anonymous/>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/>
<allow own="*"/><allow user="*"/></policy></busconfig>
"""


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Run:
    def __init__(self, args, work, b, shim, report, Rig, preload, guest_env, Fail, name):
        self.Fail, self.report = Fail, report
        self.rig = Rig(args, work, name, b, shim)
        self.preload, self.guest_env = preload, guest_env
        self.stack = ExitStack()
        self.logs = {}

    def start_bus(self, name):
        port = free_port()
        conf = self.rig.root / f"{name}.conf"
        conf.write_text(BUS_CONF.format(port=port))
        log = self.report / f"{self.rig.root.name}-{name}-bus.log"
        self.stack.enter_context(child(["dbus-daemon", "--nofork", f"--config-file={conf}"],
                                       {"PATH": os.defpath}, log))
        addr = f"tcp:host=127.0.0.1,port={port}"
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            try:
                socket.create_connection(("127.0.0.1", port), timeout=1).close()
                return addr
            except OSError:
                time.sleep(0.05)
        raise self.Fail(f"{name} bus did not start")

    def text(self, key):
        return self.logs[key].read_text(errors="replace")

    def wait(self, key, pattern, timeout=20, after=0):
        deadline = time.monotonic() + timeout
        rx = re.compile(pattern, re.M)
        while time.monotonic() < deadline:
            t = self.text(key)
            m = rx.search(t, after)
            if m:
                return m
            time.sleep(0.05)
        raise self.Fail(f"{key}: timed out waiting for /{pattern}/\n...{self.text(key)[-2500:]}")

    def state(self):
        p = self.rig.tmp / "waa/state"
        if not p.exists():
            return {}
        return dict(kv.split("=", 1) for kv in p.read_text().split())

    def wait_state(self, cond, what, timeout=20):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            s = self.state()
            if s and cond(s):
                return s
            time.sleep(0.05)
        raise self.Fail(f"shim state never became {what}: {self.state()}\n"
                        f"{(self.rig.tmp / 'waa/log').read_text(errors='replace')[-2500:] if (self.rig.tmp / 'waa/log').exists() else ''}")

    def ctl(self, line):
        before = int(self.state().get("cmd_seq", "0"))
        with open(self.rig.tmp / "waa/ctl", "w") as f:
            f.write(line + "\n")
        return self.wait_state(lambda s: int(s["cmd_seq"]) > before, f"reply to {line!r}")

    def peer(self, line):
        with open(self.rig.tmp / "peer.ctl", "w") as f:
            f.write(line + "\n")

    def dbus(self, bus, member, *a):
        cmd = ["dbus-send", f"--bus={bus}", "--type=method_call", "--print-reply", "--dest=com.jci.aapa",
               "/com/jci/aapa", f"com.jci.aapa.{member}", *a]
        return subprocess.run(cmd, capture_output=True, text=True, timeout=20)


def start_stack(r, args, names, binds=()):
    """dbus x2, aap_service, BLM host. Returns bus addresses."""
    st = r.stack
    q1 = st.enter_context(private_queue())
    q2 = st.enter_context(private_queue())
    svc_bus, hmi_bus = r.start_bus("service"), r.start_bus("hmi")
    base = r.rig.cmd(list(binds))
    tag = r.rig.root.name
    r.logs["service"] = r.report / f"{tag}-aap_service.log"
    env = r.guest_env("/data_persist/host_stubs.so", WAA_REQUEST_Q=q1, WAA_EVENT_Q=q2)
    service = st.enter_context(child(base + ["/usr/bin/aap_service", "disable_hm"], env, r.logs["service"]))
    r.wait("service", "waiting for thread exit")
    r.logs["blm"] = r.report / f"{tag}-blm.log"
    extra = {"WAA_PEER_SETTINGS_FAIL": "com.jci.settings.aapa.aapconn"} if getattr(r, "settings_fail", False) else {}
    env = r.guest_env(r.preload(names + ["peers", "msgq"]), WAA_REQUEST_Q=q1, WAA_EVENT_Q=q2, WAA_PEERS=1, **extra,
                      JCI_SERVICE_BUS=svc_bus, JCI_HMI_BUS=hmi_bus, MALLOC_CHECK_=3, MALLOC_PERTURB_=165)
    blm = st.enter_context(child(base + ["/data_persist/blm_host", "run"], env, r.logs["blm"]))
    return svc_bus, hmi_bus, service, blm


def shim_log(r):
    p = r.rig.tmp / "waa/log"
    return p.read_text(errors="replace") if p.exists() else ""


def ping_ack(r, timeout=8):
    """A ping posted now must be completed by the BLM worker (G2: after every teardown)."""
    mark = len(r.text("blm"))
    r.peer("ping-mark")
    want = int(r.wait("blm", r"PEER ping-mark want=(\d+)", 5, mark).group(1))
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        done = [int(x) for x in re.findall(r"PEER ping done=(\d+)", r.text("blm")[mark:], re.M)]
        if done and max(done) >= want:
            return
        time.sleep(0.05)
    raise r.Fail(f"L5: ping {want} not acknowledged by the BLM worker within {timeout} s")


PING_BUDGET_MS = 2000  # conservative bound, far below jciAAPA's 30 s SM ping timeout


def l5_check(text):
    """Returns (ok, message) for one BLM transcript."""
    lats = [int(x) for x in re.findall(r"PEER ping done=\d+ lat=(-?\d+)ms", text, re.M)]
    ages = [int(x) for x in re.findall(r"PEER ping-outstanding age=(\d+)ms", text, re.M)]
    if len(lats) < 20:
        return False, f"only {len(lats)} ping samples"
    if min(lats) < 0:
        return False, "a ping completed that was never posted (correlation broken)"
    worst = max(lats + ages)
    if worst > PING_BUDGET_MS:
        return False, f"BLM worker blocked {worst} ms (budget {PING_BUDGET_MS} ms)"
    return True, f"{len(lats)} pings, worst completion {max(lats)} ms, worst outstanding age {max(ages or [0])} ms"


def l5_selftest():
    """Negative controls for the L5 checker itself."""
    good = "".join(f"PEER ping done={i} lat=12ms max=12ms\n" for i in range(1, 40))
    return {
        "no samples": not l5_check("")[0],
        "one stale sample": not l5_check("PEER ping done=1 lat=10ms max=10ms\n")[0],
        "outstanding ping never completed": not l5_check(good + "PEER ping-outstanding age=2500ms posted=41\n")[0],
        "slow completion": not l5_check(good + "PEER ping done=40 lat=2600ms max=2600ms\n")[0],
        "good transcript accepted": l5_check(good)[0],
    }


def settings_records(text):
    """Last SerialID_AA value the BLM wrote, as a list of 5-field records."""
    vals = re.findall(r"PEER settings SerialID_AA=(.*)\|end$", text, re.M)
    if not vals:
        return None
    f = vals[-1].split(",")
    return [tuple(f[i:i + 5]) for i in range(0, len(f) - 4, 5)]


SEED = [("PAIREDUSB00000001", "0017", "0001", "0001", "0001")] + [("", "0000", "0000", "0000", "0000")] * 9


def host_threads(root):
    """Host view of a process tree: per thread its name, wchan and current syscall line."""
    out, todo = [], [root]
    while todo:
        pid = todo.pop()
        try:
            todo += [int(c) for t in os.listdir(f"/proc/{pid}/task")
                     for c in open(f"/proc/{pid}/task/{t}/children").read().split()]
            for t in sorted(os.listdir(f"/proc/{pid}/task"), key=int):
                b = f"/proc/{pid}/task/{t}/"
                rd = lambda n: open(b + n).read().strip() if os.path.exists(b + n) else "?"
                out.append(f"{pid}/{t} {rd('comm')} wchan={rd('wchan')} syscall={rd('syscall')}")
        except OSError:
            continue
    return "\n".join(out) + "\n"


def rm_init_stall(text):
    """Classify (never retry) the BLM worker stalling inside the stock RM consumer's init: the RM
    dispatch thread has started polling, the worker never reached RM_CONS_AddNewConsumerConnection, and
    no shim hook had been called yet (no devmgr / CDRP registration reached the peers)."""
    i = text.rfind("rm_cons_ipc_dispatch_thr:")
    if i < 0 or "RM_CONS_AddNewConsumerConnection" in text[i:]:
        return None
    hooks = re.search(r"PEER (devmgr register|cdrp device-signal)", text)
    return ("L2: BLM worker stalled inside the stock RM consumer init (dispatch thread polling, no "
            "RM_CONS_AddNewConsumerConnection); shim hooks called before it: "
            + ("YES - investigate" if hooks else "none") + " (cause not established, see jciaapa/DESIGN.md §8)")


def level2(r, ok, pin_fail=False, stock=False):
    Fail = r.Fail
    r.wait("blm", r"^LOG \d ServiceRun: AAPA running", 60)
    r.wait("blm", r"aap_create_session returns 0", 90)
    r.wait("blm", r"SendSetAttribute: method in", 60)
    for _ in range(50):
        try:
            rep = r.dbus(r.hmi_bus, "SetVehicleBtMacAddress", "string:02:00:00:00:00:02", "uint32:17")
        except subprocess.TimeoutExpired:
            why = rm_init_stall(r.text("blm"))
            if why:  # evidence for the next occurrence: where every host thread of the BLM process waits
                (r.report / f"{r.rig.root.name}-rm-stall-threads.txt").write_text(host_threads(r.blm.pid))
            raise Fail(why or "L2: SetVehicleBtMacAddress got no reply in 20 s")
        if rep.returncode == 0:
            break
        time.sleep(0.2)
    else:
        raise Fail(f"SetVehicleBtMacAddress failed: {rep.stderr}")
    m = r.wait("blm", r"PEER devmgr mirror table .* owner=(\S+)\+(0x[0-9a-f]+|0)$", 60)
    c = r.wait("blm", r"PEER cdrp device-signal enable=1 cb=\S+ owner=(\S+)\+(0x[0-9a-f]+|0)$", 30)
    r.wait("blm", r"RegisterProcess: eDevMgrRegisterProcess success", 30)
    r.wait("blm", r"ReceiveDeviceSettings: Get DeviceSettings success", 30)
    if pin_fail or stock:
        # the BLM's own callbacks must reach the peers untouched (BLM 0x72334 / 0x721c4)
        if (m.group(1), int(m.group(2), 16), c.group(1), int(c.group(2), 16)) != \
                ("blmjciaapa.so", 0x72334, "blmjciaapa.so", 0x721c4):
            raise Fail(f"L2 failed pin: callbacks substituted: {m.group(0)} / {c.group(0)}")
        if stock:
            return
        st = r.state()
        if st.get("pin") != "failed" or (r.rig.tmp / "waa/ctl").exists():
            raise Fail(f"L2 failed pin: expected pin=failed and no FIFO, state {st}")
        ok("L2", "failed-pin service init: BLM mirror-ctl table (0x72334) and CDRP callback (0x721c4) reach "
           "the peers untouched; pin=failed; no control FIFO")
        return
    if m.group(1) != "libwaa-jciaapa.so" or c.group(1) != "libwaa-jciaapa.so":
        raise Fail(f"L2: registrations not wrapped: {m.group(0)} / {c.group(0)}")
    st = r.wait_state(lambda s: s["pin"] == "ok" and s["ready"] == "1", "ready", 30)
    # R5: the synchronous cost the first H1/H7 call adds to the BLM's init path (pthread_once: find
    # objects, hash both files, resolve, directory/log/FIFO/pipe setup, control-thread creation)
    act = re.search(r"pinned .*\(hashing (\d+) ms, activation (\d+) ms\)", (r.rig.tmp / "waa/log").read_text())
    if not act:
        raise Fail("L2: no activation timing in the shim log")
    ok("L2", f"BLM service running: worker + AapProc up, aap_create_session=0, devmgr mirror table and CDRP "
       f"device callback wrapped (seen at the peers), settings ready; shim ready=1 gen={st['gen']}; "
       f"synchronous activation on the BLM init thread {act.group(2)} ms (hashing {act.group(1)} ms, qemu)")


def level3(r, ok, levels):
    from peer import connect, version_request, client_hello, authenticate, discovery
    Fail = r.Fail
    port = free_port()
    r.port = port
    st = r.ctl(f"arm {PHONE_MAC} 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok" or st["state"] != "armed" or st["serial"] != PSEUDO:
        raise Fail(f"L3 arm refused: {st}\n{shim_log(r)}")
    r.wait("service", rf"IPaddress=127.0.0.1, Port no={port},", 20)
    mark = len(r.text("blm"))
    peer = connect(port, 5)
    version_request(peer)  # aap_service started a type-2 session on our socket
    r.wait("blm", rf"Store the connected DeviceInfo: .*Serial={PSEUDO}", 10, mark)
    r.wait("blm", rf"IPC devinfo transport=2 serial={PSEUDO}", 10, mark)
    r.wait("blm", r"StartSession: aap_start_session returns 0", 15, mark)
    ok("L3", "a: arm -> aap_update_info listener -> TCP accept -> fake devmgr attach -> BLM StoreDeviceInfo/"
       "StartSession -> start request at the IPC boundary carries transport 2 -> VersionRequest 1.5")
    hello = client_hello(peer)
    tls, incoming, outgoing, auth = authenticate(peer, hello, r.rig.tmp)
    if auth != b"\x08\x00":
        raise Fail(f"L3: AuthComplete not success: {auth.hex()}")
    discovery(peer, tls, incoming, outgoing)
    r.wait("blm", r"is connected", 20, mark)
    r.wait_state(lambda s: s["state"] == "active", "active")
    r.wait("blm", r"SelectConnectMode: Known device is connected", 10, mark)
    r.wait("blm", r"AddDeviceSettings: Device\[\d\]:serialId=" + PSEUDO, 10, mark)
    deadline = time.monotonic() + 10
    recs = None
    while time.monotonic() < deadline:
        recs = settings_records(r.text("blm")[mark:])
        if recs and any(x[0] == PSEUDO for x in recs):
            break
        time.sleep(0.1)
    if not recs or len(recs) != 10 or SEED[0] not in recs or sum(1 for x in recs if x[0] == PSEUDO) != 1:
        raise Fail(f"L3 settings round trip: {recs}")
    others = [x for x in recs if x[0] not in (PSEUDO, SEED[0][0])]
    if others != [SEED[1]] * 8 or [x for x in recs if x[0] == PSEUDO][0][1] != f"{len(PSEUDO):04d}":
        raise Fail(f"L3 settings: unaffected records changed: {recs}")
    if "FAKE-HANDLE-LEAK" in r.text("blm"):
        raise Fail("L3: the fake devmgr handle reached the devmgr peer")
    ok("L3", "b: TLS (fixture identities) + discovery -> BLM 0x302 path, SelectConnectMode via H2 (no "
       "first-connect dialog, fake handle never at the devmgr peer); SerialID_AA round trip: 10 records, "
       "the previously paired USB phone and 8 empty records unchanged, one pseudo-serial record added")
    from phone import Phone
    phone = Phone(peer, tls, incoming, outgoing)
    phone.open_channel(1)
    phone.video_setup(1)
    r.wait("blm", r"ReceiveVideoSinkSetup: Receive VideoSinkSetup callback", 15, mark)
    ok("L3", "c: phone opens the video channel + media setup -> AAP_PROJECTION_SETUP -> BLM "
       "ReceiveVideoSinkSetup -> StartBTConnection")
    phone.open_channel(9)
    phone.bt_pairing_request(9, PHONE_MAC)
    r.wait("blm", r"RequestBTPairing: Requesting BTPairing", 15, mark)
    rep = r.dbus(r.hmi_bus, "BTPairingResult", "boolean:true")  # BCA stand-in
    if rep.returncode:
        raise Fail(f"L3d: BTPairingResult call failed: {rep.stderr}")
    r.wait("blm", r"ActivateAapSession: Notify BT Connection Complete", 15, mark)
    ok("L3", "d: in-session BluetoothPairingRequest -> AAPA_BTPairingRequest; BCA stand-in "
       "BTPairingResult(true) -> ActivateAapSession (BT connection complete)")
    return peer, port


def shutdown(r, ok, label):
    """S3: the BLM's real shutdown (ServiceRun ends -> ServiceTerm -> UnInit -> destroy) under a tight
    loop of control-thread activity. MALLOC_CHECK_/MALLOC_PERTURB_ are set for the BLM process."""
    import threading
    stop = threading.Event()
    sent = [0, 0]
    # R1: `arm` (which touches the live session and runs one IPC) is issued throughout ServiceTerm;
    # from idle it is cycled with `end` so that arms keep passing the readiness check.
    cycle = [b"arm 02:00:00:00:00:0c 127.0.0.1 5299 shutdown phone\n", b"status\n"]
    if label.startswith("idle"):
        cycle.insert(1, b"end\n")

    def spam():
        i = 0
        while not stop.is_set():
            try:
                fd = os.open(r.rig.tmp / "waa/ctl", os.O_WRONLY | os.O_NONBLOCK)
                os.write(fd, cycle[i % len(cycle)])
                os.close(fd)
                sent[0] += 1
                sent[1] += cycle[i % len(cycle)].startswith(b"arm")
                i += 1
            except OSError:
                pass
            time.sleep(0.002)
    t = threading.Thread(target=spam, daemon=True)
    t.start()
    mark = len(r.text("blm"))
    time.sleep(0.5)
    r.peer("stop")
    r.wait("blm", r"^ServiceRun -> ", 20, mark)
    # The shim-relevant boundary is the session's destruction. After it, the stock BLM's own UnInit
    # (AudioManager / VehicleDataManager) intermittently aborts (free(0xa5a5a5a5)) or hangs under
    # MALLOC_PERTURB_; the same happens with no shim preloaded (shutdown-stock chains).
    r.wait("blm", r"aap_destroy_session returns 0", 60, mark)
    def cmd_seq():
        try:
            return int(dict(kv.split("=", 1) for kv in (r.rig.tmp / "waa/state").read_text().split())["cmd_seq"])
        except (OSError, KeyError, ValueError):
            return None
    c0 = cmd_seq()
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline and r.blm.poll() is None and \
            not re.search(r"^ServiceTerm -> |glibc detected", r.text("blm")[mark:], re.M):
        time.sleep(0.05)
    time.sleep(2.5)  # keep the control thread busy after destroy (blm_host lingers 3 s after ServiceTerm)
    c1 = cmd_seq()
    stop.set()
    t.join()
    text = r.text("blm")[mark:]
    destroyed = re.search(r"aap_destroy_session returns 0", text)
    # The stock post-destroy abort (free(0xa5a5a5a5) under MALLOC_PERTURB_) raises SIGABRT, which qemu
    # can deliver to any thread, including the shim's control thread: crash lines that follow that
    # glibc report are the stock abort's. A shim fault is a crash before it, or any other glibc report.
    g = re.search(r"glibc detected", text)
    stock_abort = g and g.start() > destroyed.start() and re.search(
        r"glibc detected \*\*\* \S+: free\(\): invalid pointer: 0xa5a5a5a5", text[g.start():g.start() + 200])
    own = text[:g.start()] if stock_abort else text
    if re.search(r"PEER crash (pc|lr)=\S+ \S*libwaa", own, re.M) or (g and not stock_abort):
        raise Fail_(r, f"shutdown {label}: fault in the shim or before destroy\n{text[-3000:]}")
    aborted = "glibc detected" in text
    if label != "absent":
        st = dict(kv.split("=", 1) for kv in (r.rig.tmp / "waa/state").read_text().split())
        if st.get("ready") != "0" or st.get("retired") != "1" or st.get("why") != "retired":
            raise Fail_(r, f"shutdown {label}: after the boundary the shim must be retired with ready=0: {st}")
        if st.get("last_cmd") not in ("arm-refused:retired", "status", "end"):
            raise Fail_(r, f"shutdown {label}: a command after retirement was not refused: {st}")
        if re.search(r"PEER .*(attach|detach).*WAA-|Serial=WAA-", text[text.find("ServiceTerm: Terminating"):], re.M) \
                and label.startswith("idle"):
            raise Fail_(r, f"shutdown {label}: a fake device callback reached the retiring BLM\n{text[-3000:]}")
    if label != "absent" and not aborted and (c0 is None or c1 is None or c1 <= c0):
        raise Fail_(r, f"shutdown {label}: the shim stopped answering after destroy ({c0} -> {c1})")
    deadline = time.monotonic() + 10
    while r.blm.poll() is None and time.monotonic() < deadline:
        time.sleep(0.05)
    text = r.text("blm")[mark:]
    if "blm_host exit" in text and r.blm.returncode == 0 and "glibc detected" not in text:
        how = "clean exit 0"
    elif "glibc detected" in text:
        how = "then a stock UnInit abort after destroy (BLM defect, also without the shim)"
    else:
        how = "then a stock UnInit hang after destroy (BLM defect, also without the shim)"
    t0 = re.search(r"ServiceTerm: Terminating AAPA Service  @(\d+)", text)
    d = re.search(r"aap_destroy_session returns 0  @(\d+)", text)
    label = f"{label} (ServiceTerm -> destroy {int(d.group(1)) - int(t0.group(1))} ms)" if t0 and d else label
    who = "absent" if label.startswith("absent") else "the shim " + label
    extra = "" if c0 is None or c1 is None else f", shim answered {c1 - c0} commands after destroy"
    ok("L4", f"shutdown with {who}: ServiceRun -> ServiceTerm -> UnInit -> aap_destroy_session, {how}; "
       f"MALLOC_CHECK_=3/MALLOC_PERTURB_=165, {sent[0]} control commands ({sent[1]} arm) sent{extra}, "
       "no fault in the shim" + ("" if label.startswith("absent") else ", retired with ready=0 after the boundary"))


def _service_stop(r, mark, timeout=60):
    """ms from the stop request to ServiceTerm's start and to aap_destroy_session (BLM log clock)."""
    t = r.wait("blm", r"aap_destroy_session returns 0  @(\d+)", timeout, mark)
    text = r.text("blm")[mark:]
    stop = re.search(r"PEER stop requested  @(\d+)", text)
    term = re.search(r"ServiceTerm: Terminating AAPA Service  @(\d+)", text)
    return (int(term.group(1)) - int(stop.group(1)) if term and stop else None,
            int(t.group(1)) - int(stop.group(1)) if stop else None)


def stop_without_init(r, ok):
    """F1a: the connection manager never finishes its Init (the settings connection fails), so
    ACM::UnInit will skip its RM unsubscribe; the stop must still close admission (SM_SVC_IsRunning=0)."""
    r.wait("blm", r"ServiceRun: AAPA running", 60)
    r.wait("blm", r"SendSetAttribute: method in", 60)
    for _ in range(50):  # BCA's vehicle BT address lets the BLM run its function-class init
        if r.dbus(r.hmi_bus, "SetVehicleBtMacAddress", "string:02:00:00:00:00:02", "uint32:17").returncode == 0:
            break
        time.sleep(0.2)
    r.wait("blm", r"PEER settings connect com.jci.settings.aapa.aapconn", 60)
    time.sleep(1)
    st = r.wait_state(lambda s: s["pin"] == "ok", "pinned", 30)
    if st["ready"] != "0" or st["why"] not in ("no-cdrp-registration", "blm-init"):
        raise Fail_(r, f"noinit: the shim must not be ready: {st}")
    mark = len(r.text("blm"))
    r.peer("stop")
    r.wait("blm", r"ServiceTerm -> ", 60, mark)
    st = r.state()
    text = r.text("blm")[mark:]
    if st.get("retired") != "1" or re.search(r"PEER crash (pc|lr)=\S+ \S*libwaa", text):
        raise Fail_(r, f"noinit: the stop did not retire the shim: {st}")
    ok("L4", f"shutdown with the manager's Init never completed (settings connection refused): ServiceRun's "
       f"SM_SVC_IsRunning=0 retired the shim (why={st['why']}), no fault")


def stop_during_cold_listen(r, ok):
    """F1b residual: the generation's cold listener request is outstanding (receiver frozen) when the
    service stop arrives; the stop waits for it (session safety) and the delay is measured."""
    import signal
    freeze = 3.0
    port = free_port()
    os.killpg(r.service.pid, signal.SIGSTOP)
    try:
        fd = os.open(r.rig.tmp / "waa/ctl", os.O_WRONLY | os.O_NONBLOCK)
        os.write(fd, f"listen 127.0.0.1 {port}\n".encode())
        os.close(fd)
        time.sleep(0.5)
        mark = len(r.text("blm"))
        r.peer("stop")
        time.sleep(freeze)
    finally:
        os.killpg(r.service.pid, signal.SIGCONT)
    to_term, to_destroy = _service_stop(r, mark)
    st = r.state()
    text = r.text("blm")[mark:]
    if st.get("retired") != "1" or st.get("last_cmd") != "listen-ok" or \
            re.search(r"PEER crash (pc|lr)=\S+ \S*libwaa", text) or to_destroy is None:
        raise Fail_(r, f"coldlisten: {st} term {to_term} destroy {to_destroy}")
    ok("L4", f"stop during the cold listener request with the receiver frozen {freeze:.0f} s (+0.5 s before the "
       f"stop): stop -> ServiceTerm {to_term} ms, stop -> aap_destroy_session {to_destroy} ms (SM stop budget "
       f"5002 ms); the request completed (listen-ok) before retirement, no fault")


def Fail_(r, msg):
    return r.Fail(msg)


CHAINS = {"shim-only": ["waa"], "product": ["waa", "mx5dr", "libpatch"]}


def run_chain(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok):
    only = os.environ.get("WAA_ONLY_CHAIN")  # debugging aid: run one named chain
    if only:
        names = {"shutdown-stock": [], "shutdown-stock-product": ["mx5dr", "libpatch"], "pin-fail": ["waa"],
                 "product": ["waa", "mx5dr", "libpatch"]}.get(only, ["waa"])
        return run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, only, names)
    for label, names in CHAINS.items():
        if not any(l in levels for l in ("L2", "L3", "L4", "L5")):
            break
        print(f"== chain {label}: LD_PRELOAD {' : '.join(names)} : peer stubs : msgq stubs", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, label, names)
        if not any(l in levels for l in ("L3", "L4", "L5", "L6")):
            break  # L2 alone: one chain is enough
    if "L2" in levels:
        print("== chain pin-fail: altered libaap_interface.so", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, "pin-fail", ["waa"])
    if "L4" in levels:
        print("== chain shutdown-stock: no shim (baseline for the shutdown checks)", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, "shutdown-stock", [])
        print("== chain shutdown-stock-product: aa-dr : libpatch, no shim (baseline)", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, "shutdown-stock-product",
                ["mx5dr", "libpatch"])
        for variant in ("armed", "active", "noinit", "coldlisten"):
            print(f"== chain shutdown-{variant}", flush=True)
            run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok,
                    "shutdown-" + variant, ["waa"])
    if "L6" in levels:
        from hazard import level6
        level6(args, work, b, shim, report, Rig, preload, guest_env, Fail, ok, Run, start_stack)


def run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, label, names):
    r = Run(args, work, b, shim, report, Rig, preload, guest_env, Fail, "chain-" + label)
    with r.stack:
        from fixture_pki import create_pki
        create_pki(r.rig.tmp, args.stock / "etc/aap_system_attributes_UCP.xml")
        binds = [(r.rig.tmp / "fixture.xml", "/etc/aap_system_attributes_UCP.xml")]
        if label == "pin-fail":
            altered = r.rig.root / "libaap_interface.so"
            altered.write_bytes((args.stock / "usr/lib/libaap_interface.so").read_bytes() + b"\0")
            binds.append((altered, "/usr/lib/libaap_interface.so"))
        r.settings_fail = label == "shutdown-noinit"
        r.svc_bus, r.hmi_bus, r.service, r.blm = start_stack(r, args, names, binds)
        if label == "shutdown-noinit":
            return stop_without_init(r, ok)
        level2(r, ok, pin_fail=label == "pin-fail", stock="waa" not in names)
        if label == "shutdown-coldlisten":
            return stop_during_cold_listen(r, ok)
        if label == "pin-fail":
            return
        if label.startswith("shutdown-stock"):
            shutdown(r, ok, "absent")
            return
        if label.startswith("shutdown-"):
            from peer import connect, version_request
            port = free_port()
            st = r.ctl(f"arm {PHONE_MAC} 127.0.0.1 {port} Fixture phone")
            if st["last_cmd"] != "arm-ok":
                raise Fail(f"shutdown: arm refused {st}")
            if label == "shutdown-active":
                peer, port = level3_min(r, port)
                r.wait_state(lambda s: s["state"] == "active", "active")
            shutdown(r, ok, label.split("-")[1])
            return
        if not any(l in levels for l in ("L3", "L4", "L5")):
            return
        peer, port = level3(r, ok, levels)
        if "L4" in levels:
            from teardown import level4_inside
            level4_inside(r, ok, peer, port)
        if "L5" in levels:
            good, msg = l5_check(r.text("blm"))
            if not good:
                raise Fail(f"L5 ({label}): {msg}")
            ok("L5", f"{label}: {msg} (budget {PING_BUDGET_MS} ms; SM ping timeout 30000 ms); every teardown "
               "followed by an acknowledged ping")
        if "L4" in levels:
            shutdown(r, ok, "idle")


def level3_min(r, port):
    from peer import connect, version_request, client_hello, authenticate, discovery
    peer = connect(port, 5)
    version_request(peer)
    tls, incoming, outgoing, auth = authenticate(peer, client_hello(peer), r.rig.tmp)
    discovery(peer, tls, incoming, outgoing)
    return peer, port
