"""L2-L5: the BLM service running with the shim, the real aap_service and real libaap_interface."""
from contextlib import ExitStack
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import time

from gate import private_queue, child  # Codex receiver helpers (sys.path set by gate.py)
import gateprofile  # noqa: E402  (installs the phone model into peer before anyone imports from it)

PSEUDO = "WAA-BCA10"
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
        self.races = {}  # block-dump position -> description, credited once each

    def start_bus(self, name):
        """dbus-daemon binds port zero and reports its live address (no probe-then-bind race)."""
        conf = self.rig.root / f"{name}.conf"
        conf.write_text(BUS_CONF.format(port=0))
        log = self.report / f"{self.rig.root.name}-{name}-bus.log"
        bus = self.stack.enter_context(child(["dbus-daemon", "--nofork", "--print-address=1", f"--config-file={conf}"],
                                             {"PATH": os.defpath}, log))
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            line, newline, _ = log.read_text().partition("\n")
            if newline and line.startswith("tcp:"):
                return line
            if bus.poll() is not None:
                break
            time.sleep(0.05)
        raise self.Fail(f"{name} bus did not start: {log.read_text()[-500:]}")

    def text(self, key):
        return self.logs[key].read_text(errors="replace")

    def race_extension(self, what):
        """A waiting step whose deadline expired may extend it ONCE by the stock libdbus reply timeout
        (+ margin), and only if the BLM log shows a block dump positively classified as the stock
        libdbus reply race that has not been credited yet. Returns the extra seconds or 0."""
        if "blm" not in self.logs:
            return 0
        # the capture dumps a stall from 5 s of ping age: give a stall that began just before the
        # deadline time to be dumped, then credit the first dump not credited yet
        grace = time.monotonic() + 6
        while True:
            for pos, why in race_dumps(self.text("blm")):
                if pos not in self.races:
                    self.races[pos] = why
                    RACES.append(why)
                    print(f"STOCK-RACE {what}: deadline extended {RACE_EXTENSION_S} s once: {why}", flush=True)
                    return RACE_EXTENSION_S
            if time.monotonic() > grace:
                return 0
            time.sleep(0.2)

    def wait(self, key, pattern, timeout=20, after=0, measure=False):
        deadline = time.monotonic() + timeout
        rx = re.compile(pattern, re.M)
        extended = False
        while True:
            while time.monotonic() < deadline:
                t = self.text(key)
                m = rx.search(t, after)
                if m:
                    return m
                time.sleep(0.05)
            if measure:  # a deadline of our own code: never extended; a race makes it "not measured"
                race_overlap(self, self.text("blm"), f"wait /{pattern[:40]}/", True) if "blm" in self.logs else None
            extra = 0 if extended or measure else self.race_extension(f"wait /{pattern[:40]}/")
            if not extra:
                break
            extended = True
            deadline = time.monotonic() + extra
        raise self.Fail(f"{key}: timed out waiting for /{pattern}/\n...{self.text(key)[-2500:]}")

    def state(self):
        p = self.rig.tmp / "waa/state"
        if not p.exists():
            return {}
        return dict(kv.split("=", 1) for kv in p.read_text().split())

    def wait_state(self, cond, what, timeout=20, measure=False):
        deadline = time.monotonic() + timeout
        extended = False
        while True:
            while time.monotonic() < deadline:
                s = self.state()
                if s and cond(s):
                    return s
                time.sleep(0.05)
            if measure:
                race_overlap(self, self.text("blm"), f"state {what}", True) if "blm" in self.logs else None
            extra = 0 if extended or measure else self.race_extension(f"state {what}")
            if not extra:
                break
            extended = True
            deadline = time.monotonic() + extra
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
        # one call, never resent: at its deadline it may wait once more for a credited stock race
        timeout = int(os.environ.get("WAA_EXP_DBUS_TIMEOUT", "20"))  # experiments may extend
        cmd = ["dbus-send", f"--bus={bus}", "--type=method_call", "--print-reply",
               f"--reply-timeout={(timeout + RACE_EXTENSION_S) * 1000}", "--dest=com.jci.aapa",
               "/com/jci/aapa", f"com.jci.aapa.{member}", *a]
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            out, err = proc.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            extra = self.race_extension(f"dbus {member}")
            try:
                if not extra:
                    raise
                out, err = proc.communicate(timeout=extra)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.communicate()
                raise
        return subprocess.CompletedProcess(cmd, proc.returncode, out, err)


def start_stack(r, args, names, binds=(), verifier="valid"):
    """dbus x2, aap_service, BLM host. Returns bus addresses."""
    st = r.stack
    q1 = st.enter_context(private_queue())
    q2 = st.enter_context(private_queue())
    svc_bus, hmi_bus = r.start_bus("service"), r.start_bus("hmi")
    if "waa" in names and verifier:
        # Pin the stock pair, even when the service will subsequently map the altered test file.
        st.enter_context(r.rig.verifier(case=verifier))
    base = r.rig.cmd(list(binds))
    tag = r.rig.root.name
    r.logs["service"] = r.report / f"{tag}-aap_service.log"
    env = r.guest_env(gateprofile.service_preloads("/data_persist/host_stubs.so",
                                                  getattr(r, "service_preload_extra", "")),
                      WAA_REQUEST_Q=q1, WAA_EVENT_Q=q2)
    service = st.enter_context(child(base + ["/usr/bin/aap_service", "disable_hm"], env, r.logs["service"]))
    r.wait("service", "waiting for thread exit")
    r.logs["blm"] = r.report / f"{tag}-blm.log"
    extra = {"WAA_PEER_SETTINGS_FAIL": "com.jci.settings.aapa.aapconn"} if getattr(r, "settings_fail", False) else {}
    for k in ("WAA_PEER_ONLOG", "WAA_BT_PROVOKE", "WAA_BT_PROVOKE_DISPATCH", "WAA_BT_PROVOKE_AFTER_SEND",
              "WAA_BT_STALL_MATCH", "WAA_BT_STALL_MS"):  # experiments only (stalls investigation)
        if os.environ.get(k):
            extra[k] = os.environ[k]
    env = r.guest_env(r.preload(names + ["peers", "msgq"]), WAA_REQUEST_Q=q1, WAA_EVENT_Q=q2, WAA_PEERS=1, **extra,
                      JCI_SERVICE_BUS=svc_bus, JCI_HMI_BUS=hmi_bus, MALLOC_CHECK_=3, MALLOC_PERTURB_=165)
    # oem-aa-mod's libpatch initialises (reads libpatch.conf, its hooks' state) only in a process whose argv[0]
    # basename is sm_svclauncher (libpatch-blmjciaapa.so 0x2df0..0x2e84); chains that need its filter run the
    # launcher stand-in under that name
    host = "/data_persist/sm_svclauncher" if getattr(r, "as_launcher", False) else "/data_persist/blm_host"
    if host != "/data_persist/blm_host":
        shutil.copy(r.rig.dp / "blm_host", r.rig.dp / "sm_svclauncher")
    blm = st.enter_context(child(base + [host, "run"], env, r.logs["blm"]))
    return svc_bus, hmi_bus, service, blm


def shim_log(r):
    p = r.rig.tmp / "waa/log"
    return p.read_text(errors="replace") if p.exists() else ""


def ping_ack(r, timeout=8):
    """A ping posted now must be completed by the BLM worker (G2: after every teardown)."""
    mark = len(r.text("blm"))
    r.peer("ping-mark")
    want = int(r.wait("blm", r"PEER ping-mark want=(\d+)", 5, mark).group(1))
    deadline, extended = time.monotonic() + timeout, False
    while True:
        while time.monotonic() < deadline:
            done = [int(x) for x in re.findall(r"PEER ping done=(\d+)", r.text("blm")[mark:], re.M)]
            if done and max(done) >= want:
                return
            time.sleep(0.05)
        extra = 0 if extended else r.race_extension(f"ping {want}")
        if not extra:
            break
        extended, deadline = True, time.monotonic() + extra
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


_RACE_DUMP = """PEER block-dump begin (worker ping outstanding 5 s) worker=0 service=100 threads=9
PEER block tid=200 role=other d=0 op=dbus_bus_add_match obj=0x1 arg=0x2 owner=0 from libjcidbus.so+0x1 (x)
PEER block tid=200 role=other d=1 op=dbus_pending_call_block obj=0x3 arg=0 owner=0 from libdbus-1.so.3+0x2 (x)
PEER block tid=200 role=other d=2 op=poll obj=0x61a8 arg=0x7 owner=0 from libdbus-1.so.3+0x1c7e0 (?)
PEER block   fd=7 socket:[1] local 1 -> 2 st=1 tx=0 rx=0; peer 2 -> 1 st=1 tx=0 rx=0
PEER block   io fd=7 @10 tid=200 sendmsg 252 from libdbus-1.so.3+0x22798 (?)
PEER block   io fd=7 @11 tid=100 recvmsg/read 72 from libdbus-1.so.3+0x22844 (?)
PEER block-dump end
"""


def race_selftest():
    """Negative controls for the stock-race classifier: only the exact signature is credited."""
    no_reader = _RACE_DUMP.replace("tid=100 recvmsg/read 72", "tid=200 recvmsg/read 72")
    read_before = _RACE_DUMP.replace("@10 tid=200 sendmsg", "@12 tid=200 sendmsg").split("\n")
    read_before[5], read_before[6] = read_before[6], read_before[5]
    mutex_hang = re.sub(r"op=dbus_pending_call_block.*\n.*op=poll[^\n]*",
                        "op=pthread_mutex_lock obj=0x9 arg=0 owner=200 from peer_stubs.so+0x1 (x)", _RACE_DUMP)
    return {
        "stock race signature credited": bool(race_dumps(_RACE_DUMP)),
        "credited with negative stamps (32-bit ms after 24.8 days of uptime)": bool(race_dumps(
            _RACE_DUMP.replace("@10 ", "@-1797467296 ").replace("@11 ", "@-1797467295 "))),
        "no other thread read the reply": not race_dumps(no_reader),
        "reply read only before the request": not race_dumps("\n".join(read_before)),
        "worker hung on a mutex (not libdbus)": not race_dumps(mutex_hang),
        "zero-byte read by another thread": not race_dumps(_RACE_DUMP.replace("recvmsg/read 72", "recvmsg/read 0")),
        "no dump": not race_dumps(""),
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


RACE_EXTENSION_S = 30  # the stock libdbus default reply timeout (25 s) + margin
RACES = []             # every credited stock race of this gate run (printed in the summary)


class TeardownFault(Exception):
    """A teardown result that is not a clean exit and not positively the stock conn_poll double free."""


TEARDOWNS = {"abort": 0, "crash": 0, "hang": 0, "silent": 0}  # stock double free, by appearance


def stock_teardown(text, rc, retired):
    """Classify the BLM's ServiceTerm -> UnInit result; shared by the BLM gate and the joined gate.
    text: the BLM log from the stop request on; rc: exit status, or None if the process still runs;
    retired: True if the shim's retirement was observed (it happens in ServiceRun's SM_SVC_IsRunning,
    before ServiceTerm), None if no shim is loaded, False if it was not observed.
    The stock fault (stalls/NOTES.md): ServiceRun destroys the D-Bus conn_poll through a local copy of
    Dbus's pointer, Dbus::UnInit destroys it again after HMIEventHandler UnInit; glibc then aborts
    ("double free or corruption", or free(0xa5a5a5a5) under MALLOC_PERTURB_), the process faults in
    free <- MEM_Free, hangs, or exits cleanly. Accepted as that fault only on a positive signature:
    aap_destroy_session returned, nothing faulted before it, no libwaa frame in any crash record, the
    shim retired (if loaded), "HMIEventHandler UnInit out" was logged, then the peer stubs' report of the
    second JCIDBUS_destroy_conn_poll of the same pointer, and only then the fault or hang. An allocator
    report must name a pointer whose second destroy began before it, or come between some second destroy
    and its "returned" line, or after it if it never returned (it frees the stale object's inner pointer
    first, so the abort happened inside the stock call). Any other glibc heap report (no pointer named, e.g.
    "free(): corrupted unsorted chunks") counts once some repeated destroy began before it. Two later appearances of the same fault: glibc's
    pthread_mutex_lock owner assertion inside a repeated destroy (it locks the mutex of the object it
    already freed), and a SIGSEGV inside libc's allocator entered from malloc/free after the repeated free
    (the next allocation on the corrupted heap, also in blm_host's linger after ServiceTerm). The exit
    status is PRoot's and reads 0 for a guest killed by a signal: a clean end needs blm_host's exit line,
    and an exit()/_exit() call (recorded by the peer stubs) from anything but blm_host is a fault.
    Returns "clean" or "stock-double-free:<abort|crash|hang>"; raises TeardownFault otherwise."""
    d = text.find("aap_destroy_session returns 0")
    if d < 0:
        raise TeardownFault("teardown: aap_destroy_session never returned")
    f = re.search(r"^PEER crash signal|glibc detected \*\*\*|^[^\n]*: Assertion `[^\n]*' failed\.$", text, re.M)
    if f and f.start() < d:
        raise TeardownFault("teardown: fault before aap_destroy_session returned")
    for call in re.finditer(r"^PEER (_?exit)\((-?\d+)\) from (\S+)", text, re.M):
        if not re.fullmatch(r"/data_persist/(?:blm_host|sm_svclauncher)\+0x[0-9a-f]+", call[3]):
            raise TeardownFault(f"teardown: {call[1]}({call[2]}) called from {call[3]}")
    df = re.search(r"^PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=(0x[0-9a-fA-F]+) again", text, re.M)
    if not f and rc is not None:
        # rc is PRoot's status: 0 also for a guest killed by a signal once any of its threads had exited,
        # so only blm_host's own last line after "ServiceTerm -> 0" proves the clean end
        if rc == 0 and "ServiceTerm -> 0" in text[d:] and "blm_host exit" in text[d:]:
            if df:
                TEARDOWNS["silent"] += 1
            return "clean"
        raise TeardownFault(f"teardown: the process ended (PRoot rc={rc}) without blm_host's exit line, "
                            "a crash record or an exit call")
    if retired is False:
        raise TeardownFault("teardown: fault or hang without the shim's retirement observed first")
    u = text.find("HMIEventHandler UnInit out", d)
    if u < 0 or (f and f.start() < u):
        raise TeardownFault("teardown: fault or hang after destroy but before HMIEventHandler UnInit out")
    if not df or df.start() < u or (f and f.start() < df.start()):
        raise TeardownFault("teardown: fault or hang after UnInit not preceded by the second "
                            "JCIDBUS_destroy_conn_poll of the same pointer (not the stock double free)")
    # The stock second destroy frees the stale object's inner pointer (+0x1a4) before the object itself, so
    # a report for another address is that free only while a second destroy has not returned yet. The
    # teardown can destroy more than one conn_poll pointer twice: every repeated destroy opens a window.
    windows = []
    for again in re.finditer(r"^PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=(0x[0-9a-fA-F]+) again", text, re.M):
        ret = re.search(rf"^PEER stock-double-free JCIDBUS_destroy_conn_poll ptr={again[1]} returned",
                        text[again.end():], re.M)
        windows.append((again.start(), again.end() + ret.start() if ret else len(text), int(again[1], 16)))
    abort = None
    for report in re.finditer(r"glibc detected \*\*\*[^\n]*", text):
        address = re.search(r": double free or corruption \([^)]+\): (0x[0-9a-fA-F]+) \*\*\*", report[0])
        # any other glibc heap report (e2e r3 E6-armed: "free(): corrupted unsorted chunks" right after the
        # repeated destroy returned) is the heap that repeated free corrupted, caught by a later free, like
        # the SIGSEGV in malloc below: only after a repeated destroy of the same pointer began
        if not (any(start < report.start() and (int(address[1], 16) == ptr or report.start() < end)
                    for start, end, ptr in windows) if address else
                any(start < report.start() for start, _, _ in windows)):
            raise TeardownFault("teardown: allocator report does not identify the repeated free")
        if abort is None:
            abort = report.start()
    for report in re.finditer(r"^[^\n]*: Assertion `[^\n]*' failed\.$", text, re.M):
        # the repeated destroy locks the mutex inside the object it already freed (owner perturbed): only
        # inside a repeated destroy that has not returned
        if not (report[0].endswith(": __pthread_mutex_lock: Assertion `mutex->__data.__owner == 0' failed.")
                and any(start < report.start() < end for start, end, _ in windows)):
            raise TeardownFault("teardown: assertion report is not the repeated destroy's mutex lock")
        if abort is None or report.start() < abort:
            abort = report.start()
    for rec in re.finditer(r"^PEER crash signal (\d+)[^\n]*\n((?:PEER crash (?!signal)[^\n]*\n?)*)", text, re.M):
        # qemu-user may deliver glibc's SIGABRT to a different thread.
        if rec[1] == "6" and abort is not None and abort < rec.start():
            continue
        if "libwaa" in rec[2]:
            raise TeardownFault("teardown: a crash record names the shim (libwaa)")
        # SIGSEGV in free <- MEM_Free (the repeated free itself), or inside the allocator entered from
        # its own entry point (the next allocation on the heap the repeated free corrupted)
        if not (rec[1] == "11"
                and (re.search(r"^PEER crash pc=.* /[^ ]*/libc\.so[^ ]* \((?:c?free)\)$", rec[2], re.M)
                     and re.search(r"^PEER crash lr=.* /[^ ]*/libjcicommon\.so[^ ]* \(MEM_Free\)$", rec[2], re.M)
                     or re.search(r"^PEER crash pc=.* /[^ ]*/libc\.so[^ ]* \([^)]*\)$", rec[2], re.M)
                     and re.search(r"^PEER crash lr=.* /[^ ]*/libc\.so[^ ]* \((?:__libc_)?(?:malloc|calloc|realloc|"
                                   r"memalign|free|cfree)\)$", rec[2], re.M))):
            raise TeardownFault("teardown: crash outside the recorded stock allocator stack")
    kind = "abort" if abort is not None else "crash" if f else "hang"
    if kind == "hang" and "ServiceTerm ->" in text[df.start():]:
        raise TeardownFault("teardown: ServiceTerm returned, yet the process did not exit")
    TEARDOWNS[kind] += 1
    return "stock-double-free:" + kind


def teardown_summary():
    n = TEARDOWNS["abort"] + TEARDOWNS["crash"] + TEARDOWNS["hang"]
    return (f"stock-teardown-double-free observed={n} (abort={TEARDOWNS['abort']} crash={TEARDOWNS['crash']} "
            f"hang={TEARDOWNS['hang']}; also logged before {TEARDOWNS['silent']} clean exits)")


_TD = ("PEER stop requested  @1\nServiceRun -> 0\nPEER conn_poll destroy ptr=0x25488 from blmjciaapa.so+0x61c40  @2\n"
       "LOG 5 ServiceTerm: Terminating AAPA Service  @3\nLOG 5 UnInit: aap_destroy_session returns 0  @4\n"
       "LOG 6 UnInit: ANDROIDAUTO : HMIEventHandler UnInit out   @5\n"
       "PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=0x25488 again from blmjciaapa.so+0x6effc (first @2)  @6\n")
_ABORT = "*** glibc detected *** /data_persist/blm_host: double free or corruption (!prev): 0x00025488 ***\n" \
         "PEER crash signal 6 addr=0x1\nPEER crash pc=0x1 /lib/libpthread.so.0+0xb5ec (pthread_cond_wait)\n"
_SEGV = "PEER crash signal 11 addr=0x171b4d\nPEER crash pc=0x1 /lib/libc.so.6+0x69f54 (cfree)\n" \
        "PEER crash lr=0x2 /jci/lib/libjcicommon.so+0xcc1c (MEM_Free)\n"
_RET = "PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=0x25488 returned  @7\n"
_OTHER = _ABORT.replace("(!prev): 0x00025488", "(out): 0x0001f0a8")  # a stale inner pointer of the freed object
_TWO = _TD + _RET + "PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=0x25490 again from blmjciaapa.so+0x6effc " \
    "(first @3)  @8\n"  # a second conn_poll pointer destroyed twice, after the first one's repeat returned
_RET2 = "PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=0x25490 returned  @9\n"
# The heap the repeated destroy corrupted faults in the next allocation (any thread, also after ServiceTerm).
_TERM = "LOG 6 ServiceTerm: Terminating AAPA Service END  @8\nServiceTerm -> 0\n"
_MSEGV = "PEER crash signal 11 addr=0xfa1\nPEER crash pc=0x1 /lib/libc.so.6+0x100 (?)\n" \
         "PEER crash lr=0x2 /lib/libc.so.6+0x200 (__libc_malloc)\n"
# The repeated destroy locks a mutex inside the freed (MALLOC_PERTURB_) object: glibc's assertion aborts.
_MUTEX = "blm_host: pthread_mutex_lock.c:62: __pthread_mutex_lock: Assertion `mutex->__data.__owner == 0' failed.\n" \
         "PEER crash signal 6 addr=0x1\nPEER crash pc=0x1 /lib/libc.so.6+0x300 (nanosleep)\n"
# e2e r3 (k-dbusrace-r3-e71ce58c, E6-armed stock profile), excerpt: glibc names a corrupted chunk, not a pointer
_R3 = ("PEER stop requested  @1972774991\nPEER ctl 'stop' -> 0\n"
       "PEER conn_poll destroy ptr=0x25018 from blmjciaapa.so+0x61c40  @1972775106\nServiceRun -> 0\n"
       "LOG 5 ServiceTerm: Terminating AAPA Service  @1972775107\n"
       "LOG 5 UnInit: aap_destroy_session returns 0  @1972775136\n"
       "LOG 6 UnInit: ANDROIDAUTO : HMIEventHandler UnInit out   @1972775138\n"
       "PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=0x25018 again from blmjciaapa.so+0x6effc "
       "(first @1972775106)  @1972775139\n"
       "PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=0x25018 returned  @1972775139\n"
       "*** glibc detected *** /data_persist/blm_host: free(): corrupted unsorted chunks: 0x000287f0 ***\n"
       "PEER crash signal 6 addr=0x2a40\nPEER crash pc=0x40a745ec /lib/libpthread.so.0+0xb5ec (pthread_cond_wait)\n"
       "PEER crash lr=0x40a776b0 /lib/libpthread.so.0+0xe6b0 (?)\n")
_SILENT = _TD + _RET + _TERM  # the process ended in the linger: no crash record, no exit call, no "blm_host exit"


def teardown_selftest():
    """Controls for stock_teardown: the three stock appearances pass, everything else fails."""
    def fails(text, rc, retired):
        try:
            stock_teardown(text, rc, retired)
        except TeardownFault:
            return True
        return False
    saved = dict(TEARDOWNS)
    try:
        return {
            "stock abort after UnInit out accepted": stock_teardown(_TD + _ABORT, 134, True) == "stock-double-free:abort",
            "stock SIGSEGV in free <- MEM_Free accepted": stock_teardown(_TD + _SEGV, 0, True) == "stock-double-free:crash",
            "stock hang after the second destroy accepted": stock_teardown(_TD, None, True) == "stock-double-free:hang",
            "unrelated crash after the second destroy fails": fails(
                _TD + _SEGV.replace("(cfree)", "(poll)"), 0, True),
            "heap corruption report after the second destroy accepted": stock_teardown(
                _TD + _ABORT.replace("double free or corruption (!prev)", "malloc(): memory corruption"),
                134, True) == "stock-double-free:abort",
            "r3 corrupted unsorted chunks after the repeated destroy returned accepted": stock_teardown(
                _R3, 0, True) == "stock-double-free:abort",
            "r3 corrupted unsorted chunks without the repeated destroy fails": fails(
                "".join(l + "\n" for l in _R3.splitlines() if "stock-double-free" not in l), 0, True),
            "heap corruption report before the repeated destroy fails": fails(
                _R3.replace("PEER stock-double-free", "*** glibc detected *** /data_persist/blm_host: free(): "
                            "corrupted unsorted chunks: 0x000287f0 ***\nPEER stock-double-free", 1), 0, True),
            "allocator abort for a different pointer after the second destroy returned fails": fails(
                _TD + _RET + _ABORT.replace("0x00025488", "0x12345"), 134, True),
            "stock abort for an inner pointer inside the second destroy accepted": stock_teardown(
                _TD + _OTHER, 134, True) == "stock-double-free:abort",
            "allocator report for an inner pointer after the second destroy returned fails": fails(
                _TD + _RET + _OTHER, 134, True),
            "allocator report for another pointer before the second destroy fails": fails(
                _TD.replace("PEER stock-double-free", _OTHER + "PEER stock-double-free"), 134, True),
            "stock abort for an inner pointer inside a later repeated destroy accepted": stock_teardown(
                _TWO + _OTHER, 134, True) == "stock-double-free:abort",
            "allocator report for an inner pointer after both repeated destroys returned fails": fails(
                _TWO + _RET2 + _OTHER, 134, True),
            "stock abort for the later repeated pointer itself accepted": stock_teardown(
                _TWO + _ABORT.replace("0x00025488", "0x00025490"), 134, True) == "stock-double-free:abort",
            "allocator report between one repeat's return and the next repeat fails": fails(
                _TD + _RET + _OTHER + _TWO[len(_TD + _RET):], 134, True),
            "fault before destroy fails": fails(_SEGV + _TD, 0, True),
            "fault with a libwaa frame fails": fails(_TD + _SEGV.replace("libjcicommon.so+0xcc1c (MEM_Free)",
                                                                         "libwaa-jciaapa.so+0x1234 (?)"), 0, True),
            "hang before retirement fails": fails(_TD, None, False),
            "SIGABRT delivered to a shim thread after the glibc report accepted": stock_teardown(
                _TD + _ABORT.replace("libpthread.so.0+0xb5ec (pthread_cond_wait)", "libwaa-jciaapa.so+0x99 (?)"),
                134, True) == "stock-double-free:abort",
            "fault after destroy, before UnInit out fails": fails(
                _TD.replace("LOG 6 UnInit: ANDROIDAUTO", _SEGV + "LOG 6 UnInit: ANDROIDAUTO"), 0, True),
            "fault without the second destroy fails": fails(_TD.split("PEER stock-double-free")[0] + _SEGV, 0, True),
            "unclassified clean-looking exit fails": fails(_TD, 1, True),
            # PRoot reports 0 for a guest killed by a signal once any thread exited: rc 0 alone proves nothing
            "rc 0 without blm_host exit fails": fails(_SILENT, 0, True),
            "rc 0 after ServiceTerm with an exit() call from the shim fails": fails(
                _SILENT + "PEER exit(0) from /data_persist/waa/libwaa-jciaapa.so+0x10 (?)\nblm_host exit\n", 0, True),
            "rc 0 after ServiceTerm with an exit() call from stock code fails": fails(
                _SILENT + "PEER exit(0) from /jci/lib/libjcicommon.so+0x10 (?)\n", 0, True),
            "clean exit with blm_host's own _exit accepted": stock_teardown(
                _SILENT + "blm_host exit\nPEER _exit(0) from /data_persist/blm_host+0x10 (main)\n", 0, True) == "clean",
            "stock SIGSEGV in malloc after the repeated free accepted": stock_teardown(
                _SILENT + _MSEGV, 0, True) == "stock-double-free:crash",
            "SIGSEGV in malloc called from the shim fails": fails(
                _SILENT + _MSEGV.replace("/lib/libc.so.6+0x200 (__libc_malloc)", "/data_persist/waa/libwaa-jciaapa.so+0x9 (?)"),
                0, True),
            "SIGSEGV in malloc before the repeated destroy fails": fails(
                _TD.split("PEER stock-double-free")[0] + _MSEGV + _TD[_TD.find("PEER stock-double-free"):], 0, True),
            "SIGSEGV outside libc with a malloc lr fails": fails(
                _SILENT + _MSEGV.replace("/lib/libc.so.6+0x100 (?)", "/jci/lib/libjcicommon.so+0x100 (?)"), 0, True),
            "stock mutex assertion inside the repeated destroy accepted": stock_teardown(
                _TD + _MUTEX, 0, True) == "stock-double-free:abort",
            "mutex assertion after the repeated destroy returned fails": fails(_TD + _RET + _MUTEX, 0, True),
            "other assertion inside the repeated destroy fails": fails(
                _TD + _MUTEX.replace("__pthread_mutex_lock: Assertion `mutex->__data.__owner == 0'",
                                     "__pthread_mutex_unlock_usercnt: Assertion `type == PTHREAD_MUTEX_ERRORCHECK_NP'"),
                0, True),
            "signal record other than SIGSEGV/SIGABRT after the repeated free fails": fails(
                _SILENT + "PEER crash signal 13 addr=0x1\nPEER crash pc=0x1 /lib/libc.so.6+0x100 (send)\n", 0, True),
        }
    finally:
        TEARDOWNS.update(saved)


class StockRaceOverlap(Exception):
    """A credited stock race overlapped a timing measurement of our own code: that instance is
    'not measured (stock race)' and the measurement is repeated once (both logs kept)."""


def race_overlap(r, text, what, new_only=False):
    """Raise StockRaceOverlap if the text (the measurement window) holds a positively classified
    stock race dump (new_only: one no waiting step has credited yet); the measurement is then not taken."""
    hits = [h for h in race_dumps(text) if not (new_only and h[0] in r.races)]
    if hits:
        for pos, why in hits:
            if pos not in r.races:
                r.races[pos] = why
                RACES.append(why)
        raise StockRaceOverlap(f"{what}: not measured (stock race): {hits[0][1]}")


def race_dumps(text):
    """(position, description) of every block dump in the text that is positively the stock race."""
    out = []
    for m in re.finditer(r"PEER block-dump begin", text):
        end = text.find("PEER block-dump end", m.start())
        why = dbus_reply_race(text[m.start():end + 19 if end >= 0 else len(text)])
        if why:
            out.append((m.start(), why))
    return out


def dbus_reply_race(text):
    """Classify the worker stall captured by peer_stubs' block dump (waa/tests/blm/blocktrace.h): the
    worker sits in libdbus's own poll inside dbus_pending_call_block, and the I/O ring shows that after
    the worker's last send on that socket another thread of the process read from it. That is the stock
    libdbus 1.6.4 race (another thread read the reply; the blocked caller only notices at the 25 s
    default reply timeout). Returns a description, or None if the dump does not show exactly this."""
    d = text.rfind("PEER block-dump begin")
    if d < 0:
        return None
    dump = text[d:text.find("PEER block-dump end", d)]
    # the worker if known; before its first ping the worker's tid is not known yet: then any thread
    # whose recorded stack is dbus_pending_call_block -> poll
    m = re.search(r"PEER block tid=(\d+) role=worker d=\d+ op=poll obj=0x[0-9a-f]+ arg=(0x[0-9a-f]+)", dump)
    if not m:
        p = re.search(r"PEER block tid=(\d+) role=\w+ d=\d+ op=dbus_pending_call_block .*\n"
                      r"PEER block tid=\1 role=\w+ d=\d+ op=poll obj=0x[0-9a-f]+ arg=(0x[0-9a-f]+)", dump)
        m = p
    if not m or "op=dbus_pending_call_block" not in dump:
        return None
    worker, fd = m.group(1), int(m.group(2), 16)
    io = re.findall(rf"PEER block   io fd={fd} @(-?\d+) tid=(\d+) (\S+) (-?\d+)", dump)
    sends = [i for i, e in enumerate(io) if e[1] == worker and e[2] == "sendmsg"]
    if not sends:
        return None
    after = [e for e in io[sends[-1] + 1:] if e[1] != worker and e[2] == "recvmsg/read" and int(e[3]) > 0]
    if not after:
        return None
    sock = re.search(rf"PEER block   fd={fd} socket:\S+ (local .*)", dump)
    caller = re.search(rf"tid={worker} role=\w+ d=0 op=(\S+) .* from (\S+)", dump)
    return (f"stock libdbus reply race: the worker (tid {worker}) blocks in dbus_pending_call_block's poll on fd "
            f"{fd} ({caller.group(1)} from {caller.group(2)}); thread {after[0][1]} read {after[0][3]} bytes "
            f"from that socket at @{after[0][0]} after the worker's request; kernel queues: "
            f"{sock.group(1) if sock else '?'}; libdbus resumes the worker only at its 25 s reply timeout")


def rm_init_stall(text):
    """Classify (never retry) the BLM worker stalling inside the stock RM consumer's init: the RM
    dispatch thread has started polling, the worker never reached RM_CONS_AddNewConsumerConnection, and
    no shim hook had been called yet (no devmgr / CDRP registration reached the peers)."""
    i = text.rfind("rm_cons_ipc_dispatch_thr:")
    if i < 0 or "RM_CONS_AddNewConsumerConnection" in text[i:]:
        return None
    hooks = re.search(r"PEER (devmgr register|cdrp device-signal)", text)
    race = dbus_reply_race(text)
    return ("L2: BLM worker stalled inside the stock RM consumer init (dispatch thread polling, no "
            "RM_CONS_AddNewConsumerConnection); shim hooks called before it: "
            + ("YES - investigate" if hooks else "none") + "; "
            + (race or "block dump does not show the libdbus reply race (cause not established)"))


def level2(r, ok, pin_fail=False, stock=False, self_pin=False):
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
    st = r.wait_state(lambda s: s["pin"] == "ok" and s["ready"] == "1" and s.get("aap_session") == "1",
                      "ready with the AAP session published (aap_session=1)", 30)
    source = "self" if self_pin else "daemon"
    reason = " fallback=no verifier record," if self_pin else ""
    act = re.search(rf"pinned .*verifier={source}{reason} files=2 hashing (\d+) ms, stock_wait_ms=(\d+)",
                    (r.rig.tmp / "waa/log").read_text())
    if not act:
        raise Fail("L2: no verifier hashing time and stock thread wait in the shim log")
    # E2-aac-repair lets the daemon repair before the receiver starts, so this start must be derived.
    want = (("derived", "aac", "ok") if getattr(r, "stream", False) else
            ("stock", "stock", "mode-stock") if getattr(r, "selftest_fail", False) else
            ("stock", "stock", "mode-absent"))
    if (st.get("xml"), st.get("stream"), st.get("xml_why")) != want:
        raise Fail(f"L2: H12 decision {st.get('xml')}/{st.get('stream')}/{st.get('xml_why')}, expected {want}")
    row = "create-session xml=%s mode=%s why=%s" % want
    if shim_log(r).count(row) != 1:
        raise Fail(f"L2: expected exactly one '{row}' row in the shim log")
    ok("L2", f"BLM service running: worker + AapProc up, aap_create_session=0, devmgr mirror table and CDRP "
       f"device callback wrapped (seen at the peers), settings ready; shim ready=1 gen={st['gen']}; "
       f"stock thread wait {act.group(2)} ms, {source} hashing {act.group(1)} ms (qemu)")


def level3(r, ok, levels):
    from peer import connect, version_request, client_hello, authenticate, discovery
    Fail = r.Fail
    port = free_port()
    r.port = port
    st = r.ctl(f"arm bca:10 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok" or st["state"] != "armed" or st["serial"] != PSEUDO:
        raise Fail(f"L3 arm refused: {st}\n{shim_log(r)}")
    r.wait("service", rf"IPaddress=127.0.0.1, Port no={port},", 20)
    mark = len(r.text("blm"))
    peer = connect(port, 5)
    version_request(peer)  # aap_service started a type-2 session on our socket
    r.wait("blm", rf"Store the connected DeviceInfo: .*Serial={PSEUDO}", 10, mark)
    r.wait("blm", rf"IPC devinfo transport=2 serial={PSEUDO}", 10, mark)
    # adv6 fable-a: the listener request carries no Wi-Fi/credential fields (the stock receiver would log them)
    updates = re.findall(r"^IPC update-info .* wifi=(\w+)$", r.text("blm"), re.M)
    if not updates or set(updates) != {"zero"}:
        raise r.Fail(f"L3: the listener request's Wi-Fi block is not all zero: {updates}")
    r.wait("blm", r"StartSession: aap_start_session returns 0", 15, mark)
    ok("L3", "a: arm -> aap_update_info listener -> TCP accept -> fake devmgr attach -> BLM StoreDeviceInfo/"
       f"StartSession -> start request at the IPC boundary carries transport 2 -> VersionRequest 1.{gateprofile.HU['minor']}")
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
    level3_activation(r, ok, phone, mark)
    return peer, port


ACTIVATION_WAIT_S = 6  # how long the gate watches a connected session without the pairing request


def late_pairing_request(r, ok, phone, mark, before):
    """adv2 J3: Gearhead skips only the INITIAL request; a later pass sends it. After the fallback activated the
    session, the BLM must hand the late request to BCA (its BTPairingRequest/StartBtConnection signal, logged
    by the shim as bt-signal) and the session must stay up (fable-a T2 on the real BLM)."""
    Fail = r.Fail
    m2 = len(r.text("blm"))
    lm = len((r.rig.tmp / "waa/log").read_text(errors="replace"))
    if not phone.bt_pairing_request(9, PHONE_MAC):
        raise Fail("L3d late: the phone model skipped a non-initial pairing request")
    r.wait("blm", r"RequestBTPairing: Requesting BTPairing", 15, m2)
    st = r.wait_state(lambda s: s.get("pairreq") == "1", "pairreq=1 after the late request", 5)
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and not re.search(
            r" bt-signal a=0x[12] ", (r.rig.tmp / "waa/log").read_text(errors="replace")[lm:]):
        time.sleep(0.1)
    log = (r.rig.tmp / "waa/log").read_text(errors="replace")[lm:]
    time.sleep(3)
    st = r.state()
    text = r.text("blm")[m2:]
    if not re.search(r" bt-signal a=0x[12] ", log) or st.get("state") != "active" or st.get("activated") != "1" or \
            st.get("ended") != before.get("ended") or "SwitchConnectMode" in text or "DeactivateAapSession" in text:
        raise Fail(f"L3d late: after the late pairing request: {st}\nshim log: {log[-1500:]}\nBLM: {text[-2000:]}")
    ok("L3", "d late (adv2 J3): a pairing request after the fallback's activation is handed to BCA (bt-signal), "
       "pairreq=1, the session stays active and activated, no SwitchConnectMode/Deactivate")


def level3_activation(r, ok, phone, mark):
    """d: activation. The phone sends the in-session pairing request unless it skips it (GAL >= 1.6 with a
    bonded car); BCA (stand-in: the gate) answers jciAAPA's AAPA_BTPairingRequest with BTPairingResult(true).
    The shim publishes pairreq/activated (A8): receiver CONNECTED (state=active) is not activation."""
    Fail = r.Fail
    # v3.5: the BLM's StartBtConnection after the video sink setup is latched for the attempt (btstart=1)
    st = r.wait_state(lambda s: s.get("btstart") == "1", "btstart=1 after the video sink setup", 5)
    if st.get("state") != "active" or st.get("activated") != "0" or st.get("pairreq") != "0":
        raise Fail(f"L3d: before the pairing step: {st}")
    if phone.bt_pairing_request(9, PHONE_MAC):
        r.wait("blm", r"RequestBTPairing: Requesting BTPairing", 15, mark)
        r.wait_state(lambda s: s.get("pairreq") == "1", "pairreq=1", 5)
        rep = r.dbus(r.hmi_bus, "BTPairingResult", "boolean:true")  # BCA stand-in
        if rep.returncode:
            raise Fail(f"L3d: BTPairingResult call failed: {rep.stderr}")
        r.wait("blm", r"ActivateAapSession: Notify BT Connection Complete", 15, mark)
        st = r.wait_state(lambda s: s.get("activated") == "1", "activated=1", 5)
        ok("L3", f"d ({gateprofile.name()} profile, GAL 1.{gateprofile.HU['minor']}): in-session BluetoothPairingRequest "
           "-> pairreq=1 -> AAPA_BTPairingRequest; BCA stand-in BTPairingResult(true) -> ActivateAapSession -> "
           "activated=1")
        return
    # the phone skipped the request: the car's case (adv1 fable-b F1)
    time.sleep(ACTIVATION_WAIT_S)
    st = r.state()
    text = r.text("blm")[mark:]
    stuck = st.get("state") == "active" and st.get("activated") == "0" and st.get("pairreq") == "0" and \
        "Notify BT Connection Complete" not in text and "RequestBTPairing" not in text
    if not stuck:
        raise Fail(f"L3d car: expected a connected, unactivated session without a pairing request: {st}")
    if os.environ.get("WAA_HARNESS_FALLBACK", "1") != "1":
        raise Fail(f"L3d ({gateprofile.name()} profile, GAL 1.{gateprofile.HU['minor']}): the phone skipped the "
                   f"pairing request; the session is connected (state=active) and never activated after "
                   f"{ACTIVATION_WAIT_S} s: no projection (activated=0 pairreq=0)")
    # This gate runs no daemon: it sends the fallback itself to prove the shim side (pairreq/activated).
    # The daemon's own fallback (adv1 B11: window, Handsfree check, once) is covered by the joined gate.
    print("FALLBACK sent by this gate (no daemon here; the daemon's fallback is covered by the joined gate's "
          "car profile)", flush=True)
    rep = r.dbus(r.hmi_bus, "BTPairingResult", "boolean:true")
    if rep.returncode:
        raise Fail(f"L3d fallback: BTPairingResult call failed: {rep.stderr}")
    r.wait("blm", r"ActivateAapSession: Notify BT Connection Complete", 15, mark)
    st = r.wait_state(lambda s: s.get("activated") == "1" and s.get("pairreq") == "0", "activated=1 pairreq=0", 5)
    late_pairing_request(r, ok, phone, mark, st)
    ok("L3", f"d ({gateprofile.name()} profile, GAL 1.{gateprofile.HU['minor']}): the phone skipped the pairing "
       f"request; connected and unactivated for {ACTIVATION_WAIT_S} s (activated=0 pairreq=0); fallback "
       "BTPairingResult(true) [sent by this gate; the daemon's is covered by the joined gate] -> ActivateAapSession "
       "-> activated=1")


def shutdown(r, ok, label, port=None):
    """S3: the BLM's real shutdown (ServiceRun ends -> ServiceTerm -> UnInit -> destroy) under a tight
    loop of control-thread activity. MALLOC_CHECK_/MALLOC_PERTURB_ are set for the BLM process."""
    import threading
    stop = threading.Event()
    sent = [0, 0]
    # R1: `arm` (which touches the live session and runs one IPC) is issued throughout ServiceTerm;
    # from idle it is cycled with `end` so that arms keep passing the readiness check.
    # The arm reuses this generation's own endpoint (the one its listener was requested for), never a
    # fixed port another worktree could be using.
    cycle = [f"arm bca:12 127.0.0.1 {port} shutdown phone\n".encode(), b"status\n"] if port \
        else [b"status\n"]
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
    # What our code must guarantee at the stop is asserted first; the teardown result is classified
    # last (stock_teardown), never instead of these checks.
    aborted = re.search(r"^PEER crash signal|glibc detected", text, re.M) is not None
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
    try:
        res = stock_teardown(text, r.blm.poll(), None if label == "absent" else True)
    except TeardownFault as e:
        raise Fail_(r, f"shutdown {label}: {e}\n{text[-3000:]}")
    how = "clean exit 0" if res == "clean" else \
        f"then the stock conn_poll double free ({res.split(':')[1]}; positively identified, also without the shim)"
    t0 = re.search(r"ServiceTerm: Terminating AAPA Service  @(-?\d+)", text)
    d = re.search(r"aap_destroy_session returns 0  @(-?\d+)", text)
    label = f"{label} (ServiceTerm -> destroy {(int(d.group(1)) - int(t0.group(1))) & 0xffffffff} ms)" if t0 and d else label
    who = "absent" if label.startswith("absent") else "the shim " + label
    extra = "" if c0 is None or c1 is None else f", shim answered {c1 - c0} commands after destroy"
    ok("L4", f"shutdown with {who}: ServiceRun -> ServiceTerm -> UnInit -> aap_destroy_session, {how}; "
       f"MALLOC_CHECK_=3/MALLOC_PERTURB_=165, {sent[0]} control commands ({sent[1]} arm) sent{extra}, "
       "no fault in the shim" + ("" if label.startswith("absent") else ", retired with ready=0 after the boundary"))


def _service_stop(r, mark, timeout=60):
    """ms from the stop request to ServiceTerm's start and to aap_destroy_session (BLM log clock)."""
    t = r.wait("blm", r"aap_destroy_session returns 0  @(-?\d+)", timeout, mark)
    text = r.text("blm")[mark:]
    stop = re.search(r"PEER stop requested  @(-?\d+)", text)
    term = re.search(r"ServiceTerm: Terminating AAPA Service  @(-?\d+)", text)
    # the ARM BLM's 32-bit ms stamps go negative after 24.8 days of host uptime: differences modulo 2^32
    return ((int(term.group(1)) - int(stop.group(1))) & 0xffffffff if term and stop else None,
            (int(t.group(1)) - int(stop.group(1))) & 0xffffffff if stop else None)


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
    """F1b residual (v3.4: the request runs on jciAAPA's worker): the generation's cold listener request is
    RUNNING on the worker (its IPC left the BLM, the receiver is frozen) when the service stop arrives;
    retirement waits for it (it uses the session) and the delay is measured. A request the worker has not
    started is withdrawn at the stop instead (unit test a1_request_on_worker)."""
    import signal
    freeze = 3.0
    port = free_port()
    os.killpg(r.service.pid, signal.SIGSTOP)
    try:
        before = len(r.text("blm"))
        fd = os.open(r.rig.tmp / "waa/ctl", os.O_WRONLY | os.O_NONBLOCK)
        os.write(fd, f"listen 127.0.0.1 {port}\n".encode())
        os.close(fd)
        r.wait("blm", r"^IPC update-info ", 5, before)  # the worker runs it now
        time.sleep(0.5)
        mark = len(r.text("blm"))
        r.peer("stop")
        time.sleep(freeze)
    finally:
        os.killpg(r.service.pid, signal.SIGCONT)
    to_term, to_destroy = _service_stop(r, mark)
    race_overlap(r, r.text("blm")[mark:], "coldlisten stop timing")
    st = r.state()
    text = r.text("blm")[mark:]
    if st.get("retired") != "1" or st.get("last_cmd") != "listen-ok" or \
            re.search(r"PEER crash (pc|lr)=\S+ \S*libwaa", text) or to_destroy is None:
        raise Fail_(r, f"coldlisten: {st} term {to_term} destroy {to_destroy}")
    ok("L4", f"stop while the cold listener request runs on jciAAPA's worker with the receiver frozen {freeze:.0f} s "
       f"(stop 0.5 s after its IPC left): stop -> ServiceTerm {to_term} ms, stop -> aap_destroy_session "
       f"{to_destroy} ms (SM stop budget 5002 ms); the request completed (listen-ok) before retirement, no fault")


def Fail_(r, msg):
    return r.Fail(msg)


CHAINS = {"shim-only": ["waa"], "product": ["waa", "mx5dr", "libpatch"]}


def run_chain(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok):
    only = os.environ.get("WAA_ONLY_CHAIN")  # debugging aid: run one named chain
    if only:
        names = {"wired-no-daemon": CHAINS["product"], "pin-race": CHAINS["product"],
                 "shutdown-stock": [], "shutdown-stock-product": ["mx5dr", "libpatch"], "pin-fail": ["waa"],
                 "product": ["waa", "mx5dr", "libpatch"], "recover-product": ["waa", "mx5dr", "libpatch"]}.get(only, ["waa"])
        return run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, only, names)
    if gateprofile.car():  # adv1 A9: the product chain in the owner's car configuration
        print("== chain product (car profile): LD_PRELOAD waa : mx5dr : libpatch : peer stubs : msgq stubs", flush=True)
        return run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, "product-car",
                       CHAINS["product"])
    for label, names in CHAINS.items():
        if not any(l in levels for l in ("L2", "L3", "L4", "L5")):
            break
        print(f"== chain {label}: LD_PRELOAD {' : '.join(names)} : peer stubs : msgq stubs", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, label, names)
        if not any(l in levels for l in ("L3", "L4", "L5", "L6")):
            break  # L2 alone: one chain is enough
    if "L2" in levels:
        print("== chain stream: stream-mode aac, the installer's derived attribute file, product preloads", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, "stream", CHAINS["product"])
        for label in ("pin-race", "wired-no-daemon"):
            print(f"== chain {label}", flush=True)
            run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, label, CHAINS["product"])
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
        print("== chain collide: the shim's receiver request next to the BLM's own (A1)", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, "collide", ["waa"])
        print("== chain recover: recovery after the ping watchdog's end (CONTROL.md v3.7), shim only", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, "recover", ["waa"])
        print("== chain recover-product: the same with oem-aa-mod's PLAY filter on (the car's libpatch.conf)", flush=True)
        run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, "recover-product",
                CHAINS["product"])
    if "L6" in levels:
        from hazard import level6
        try:
            level6(args, work, b, shim, report, Rig, preload, guest_env, Fail, ok, Run, start_stack)
        except StockRaceOverlap as e:
            print(f"NOT-MEASURED {e}; repeating L6 once for the measurement", flush=True)
            import hazard
            hazard.NAME = "chain-hazard-repeat"
            try:
                level6(args, work, b, shim, report, Rig, preload, guest_env, Fail, ok, Run, start_stack)
            except StockRaceOverlap as e2:
                raise Fail(f"{e2} (again in the repeat: the measurement could not be taken)")


def run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, label, names):
    """One chain; if a stock race overlapped one of our timing measurements, the chain is repeated
    once for that measurement under its own log directory (chain-<label>-repeat); both logs are kept."""
    try:
        return _run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, label, names, "")
    except StockRaceOverlap as e:
        print(f"NOT-MEASURED {e}; repeating chain {label} once for the measurement", flush=True)
    try:
        return _run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, label, names,
                        "-repeat")
    except StockRaceOverlap as e:
        raise Fail(f"{e} (again in the repeat: the measurement could not be taken)")


def _run_one(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok, label, names, suffix):
    r = Run(args, work, b, shim, report, Rig, preload, guest_env, Fail, "chain-" + label + suffix)
    with r.stack:
        from fixture_pki import create_pki
        create_pki(r.rig.tmp, gateprofile.attributes_xml(args.stock))
        binds = [(r.rig.tmp / "fixture.xml", "/etc/aap_system_attributes_UCP.xml")]
        r.stream = label in ("stream", "wired-no-daemon")
        if r.stream:  # H12: the installer's derivation of the live (bound) file, mode aac (CONTROL.md v3.6)
            import sys as _sys
            _sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
            from stream_derive import derive
            d = r.rig.dp / "mx5-aa-dr/waa"
            d.mkdir(parents=True, exist_ok=True)
            d.chmod(0o700)
            fx = r.rig.tmp / "fixture.xml"  # ElementTree writes no final newline; the car's /etc file has one
            if not fx.read_bytes().endswith(b"\n"):
                fx.write_bytes(fx.read_bytes() + b"\n")
            derive(fx, "aac", d / "aap-ucp.aac.xml")
            (d / "stream-mode").write_text("aac\n")
            (d / "stream-mode").chmod(0o600)
        if label == "pin-fail":
            altered = r.rig.root / "libaap_interface.so"
            altered.write_bytes((args.stock / "usr/lib/libaap_interface.so").read_bytes() + b"\0")
            binds.append((altered, "/usr/lib/libaap_interface.so"))
        r.settings_fail = label == "shutdown-noinit"
        if label == "recover-product":  # libpatch reads its conf when it is loaded
            from recover import install_block_conf
            install_block_conf(r)
            r.as_launcher = True
        verifier = {"wired-no-daemon": None, "pin-race": "racing"}.get(label, "valid")
        r.svc_bus, r.hmi_bus, r.service, r.blm = start_stack(r, args, names, binds, verifier)
        if label == "shutdown-noinit":
            return stop_without_init(r, ok)
        level2(r, ok, pin_fail=label == "pin-fail", stock="waa" not in names,
               self_pin=label in ("wired-no-daemon", "pin-race"))
        if label == "wired-no-daemon":
            r.peer("usb-aa-attach")
            r.wait("blm", r"IPC devinfo transport=1 ", 15)
            r.wait_state(lambda s: s["wired_busy"] == "1", "wired session up")
            r.peer("usb-aa-detach")
            r.wait_state(lambda s: s["wired_busy"] == "0", "wired session ended")
            return ok("L2", "daemon absent: derived AAC XML, wired transport 1, USB attach and detach")
        if label == "pin-race":
            ready = r.rig.tmp / "waa-receiver-pin/ready"
            gen = r.state()["gen"]
            if ready.exists():
                raise Fail("L2 pin-race: verifier published before the receiver pinned itself")
            # Keep the token queued even if the child was descheduled between its
            # mid-hash marker and opening the FIFO. The publication has a deadline.
            gate = r.stack.enter_context((r.rig.tmp / "resume-hash").open("r+b", buffering=0))
            gate.write(b"1")
            r.logs["coordinator"] = r.rig.dp / "pin-daemon/daemon.log"
            r.wait("coordinator", rf"listen_ready gen={re.escape(gen)}")
            deadline = time.monotonic() + 15
            while not ready.is_file() and time.monotonic() < deadline:
                time.sleep(.02)
            if not ready.is_file() or "offers_stopped reason=pin-failed" in r.text("coordinator") or r.state()["pin"] != "ok":
                raise Fail("L2 pin-race: late publication or a pin-failed stop")
            return ok("L2", "receiver ready while daemon verifier was mid-hash; late publication, pin=ok, no pin-failed stop")
        if os.environ.get("WAA_NEG_HANG") and label == "shim-only":
            # gate negative control: a genuine 40 s worker hang (mutex, not libdbus) must fail the
            # waiting step; it must not be credited as the stock race nor extended
            n = len(RACES)
            r.peer("hang-worker 40000")
            try:
                ping_ack(r, 8)
            except Exception as e:
                raise Fail(f"negative control: genuine worker hang failed the gate ({str(e)[:120]})"
                           + ("" if len(RACES) == n else " but was WRONGLY credited as the stock race"))
            return
        if label == "shutdown-coldlisten":
            return stop_during_cold_listen(r, ok)
        if label == "collide":
            from collide import collide
            return collide(r, ok)
        if label.startswith("recover"):
            from recover import recover
            return recover(r, ok, product=label == "recover-product")
        if label == "pin-fail":
            return
        if label == "stream":
            return level2_stream(r, ok)
        if label.startswith("shutdown-stock"):
            shutdown(r, ok, "absent")
            return
        if label.startswith("shutdown-"):
            from peer import connect, version_request
            port = free_port()
            st = r.ctl(f"arm bca:10 127.0.0.1 {port} Fixture phone")
            if st["last_cmd"] != "arm-ok":
                raise Fail(f"shutdown: arm refused {st}")
            if label == "shutdown-active":
                peer, port = level3_min(r, port)
                r.wait_state(lambda s: s["state"] == "active", "active")
            shutdown(r, ok, label.split("-")[1], port)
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
                race_overlap(r, r.text("blm"), f"L5 ({label})")
                raise Fail(f"L5 ({label}): {msg}")
            ok("L5", f"{label}: {msg} (budget {PING_BUDGET_MS} ms; SM ping timeout 30000 ms); every teardown "
               "followed by an acknowledged ping")
        if "L4" in levels:
            shutdown(r, ok, "idle", port)


def level2_stream(r, ok):
    """The receiver, given the derived file by the shim through oem-aa-mod's own aap_create_session hook
    (libpatch-blmjciaapa.so is preloaded after the shim in this chain), advertises what that file says:
    video FPS_30 plus PCM and AAC_LC media sinks."""
    import sys as _sys
    _sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "receiver"))
    from peer import connect, version_request, client_hello, authenticate, discovery
    import stream as rstream
    port = free_port()
    st = r.ctl(f"arm bca:10 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok":
        raise r.Fail(f"stream chain: arm refused {st}")
    peer = connect(port, 5)
    version_request(peer)
    tls, incoming, outgoing, auth = authenticate(peer, client_hello(peer), r.rig.tmp)
    response = discovery(peer, tls, incoming, outgoing)
    raw, sinks = rstream.services(response)
    what = rstream.check("L2 stream chain", "aac", sinks, raw, None)
    bad = [l for l in r.text("service").splitlines() if "Failed to get the config from XML" in l or "Invalid tag" in l]
    if bad:
        raise r.Fail(f"L2 stream chain: the receiver rejected the derived file: {bad[:2]}")
    ok("L2", f"stream chain (shim : aa-dr : libpatch): stream-mode aac -> H12 hands the derived file on through "
       f"oem-aa-mod's hook; the stock receiver advertises {what}; no XML error; xml=derived in the state, one log row")
    peer.close()


def level3_min(r, port):
    from peer import connect, version_request, client_hello, authenticate, discovery
    peer = connect(port, 5)
    version_request(peer)
    tls, incoming, outgoing, auth = authenticate(peer, client_hello(peer), r.rig.tmp)
    discovery(peer, tls, incoming, outgoing)
    return peer, port
