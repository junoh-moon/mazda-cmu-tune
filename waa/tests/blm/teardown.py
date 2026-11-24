"""L4 teardown/fallback inside the running L3 rig. Assertions read the BLM's own log, the peer
libraries and the AAP IPC boundary (IPC lines printed by peer_stubs' msgsnd tap), never the shim's
diagnostic log."""
import re
import time

from chain import PSEUDO, ping_ack, settings_records
from peer import connect, version_request, client_hello, authenticate, discovery


def _idle(r, reason, timeout=30):
    return r.wait_state(lambda s: s["state"] == "idle" and s["last_end"] == reason, f"idle/{reason}", timeout)


def _ready(r, timeout=20):
    return r.wait_state(lambda s: s["ready"] == "1", "ready=1", timeout)


def _after(r, mark):
    return r.text("blm")[mark:]


def _order(r, first, second, mark, what):
    t = _after(r, mark)
    a, b = re.search(first, t, re.M), re.search(second, t, re.M)
    if not a or not b or a.start() > b.start():
        raise r.Fail(f"L4 {what}: expected /{first}/ before /{second}/\n{t[-3000:]}")
    return a, b


def dispatch_latency(text):
    """Per accepted connection: ms from the BLM's 0x303 status callback to its EnabledCap for the fake
    device (the dispatcher's added latency included); accepts with an injected event are skipped."""
    out = []
    for m in re.finditer(r"SessionStatusCb: eCurStatus=UNKNOWN, iStatus=0  @(\d+)", text):
        rest = text[m.end():m.end() + 20000]
        if "PEER on-log fired" in rest[:rest.find("DevMgrEnabledCapCb called") + 1 or None]:
            continue
        e = re.search(r"DevMgrEnabledCapCb called  @(\d+)", rest)
        if e:
            out.append(int(e.group(1)) - int(m.group(1)))
    out.sort()
    return f"median {out[len(out) // 2]} ms, max {out[-1]} ms over {len(out)}" if out else "not measured"


def _start(r, port, label, key="02:00:00:00:00:0a", auth=False):
    _ready(r)
    st = r.ctl(f"arm {key} 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok":
        raise r.Fail(f"L4 {label}: arm refused {st}")
    mark = len(r.text("blm"))
    peer = connect(port, 5)
    version_request(peer)
    r.wait_state(lambda s: s["state"] in ("starting", "active"), "starting")
    r.wait("blm", r"StartSession: aap_start_session returns 0", 15, mark)
    if auth:
        tls, incoming, outgoing, _ = authenticate(peer, client_hello(peer), r.rig.tmp)
        discovery(peer, tls, incoming, outgoing)
        r.wait_state(lambda s: s["state"] == "active", "active")
    return peer, mark


def _wireless_stops_marked_wifi(r, mark, serial, what):
    """G3: every stop's device-connection-status request for this session, as it leaves the BLM
    process, carries transport 2 and the session's serial."""
    rows = re.findall(rf"IPC devconn status=(0x10[01]) transport=(\d+) serial={re.escape(serial)}$", _after(r, mark), re.M)
    if not rows or any(t != "2" for _, t in rows):
        raise r.Fail(f"L4 {what}: device-connection-status for {serial} at the IPC boundary: {rows}")


def level4_inside(r, ok, peer, port):
    Fail = r.Fail
    ended0 = int(r.state()["ended"])
    st = r.ctl("arm 02:00:00:00:00:0b 127.0.0.1 5288 other phone")
    if st["last_cmd"] != "arm-refused:busy" or st["state"] != "active" or st["ready"] != "0":
        raise Fail(f"L4: a second arm during an active session must be refused: {st}")

    # f: BCA reports a failed BT hand-off -> SwitchConnectMode(MTP) -> CDRP with the pseudo serial
    mark = len(r.text("blm"))
    rep = r.dbus(r.hmi_bus, "BTPairingResult", "boolean:false")
    if rep.returncode:
        raise Fail(f"L4f: BTPairingResult call failed {rep.stderr}")
    _idle(r, "connect-mode-mtp")
    r.wait("blm", r"ReceiveSessionStatus : eCurStatus=0,", 20, mark)
    _wireless_stops_marked_wifi(r, mark, PSEUDO, "f")
    peer.close()
    _ready(r)
    ping_ack(r)
    ok("L4", "f: BT hand-off failure -> SwitchConnectMode(MTP) -> no CDRP call reaches the peer, wireless "
       "ended as a cable pull (stop request at the IPC boundary: transport 2, pseudo serial)")

    # a: authenticated socket drop (walk-away)
    peer, mark = _start(r, port, "a", auth=True)
    peer.close()
    st = _idle(r, "disconnected")
    if st["last_detail"] != "0x118":
        raise Fail(f"L4a: expected 0x300/0x118, got {st}")
    r.wait("blm", r"ReceiveSessionStatus : eCurStatus=0,", 20, mark)
    d, st0 = _order(r, r"DevMgrDisabledCapCb called  @(\d+)", r"SessionStatusCb: eCurStatus=AAP_SESSION_STATE_DISCONNECTED, iStatus=\d+  @(\d+)",
                    mark, "a")
    gap_a = int(st0.group(1)) - int(d.group(1))
    _order(r, r"DevMgrDisabledCapCb called", r"ReceiveSessionStatus : eCurStatus=768", mark, "a")
    if re.search(r"NotifyDeviceNotResponding", _after(r, mark)):
        raise Fail("L4a: the BLM took the device-not-responding path")
    _wireless_stops_marked_wifi(r, mark, PSEUDO, "a")
    _ready(r)
    ping_ack(r)
    ok("L4", "a: socket drop -> fake DisabledCap before 0x300/0x118 -> StopSession (IPC: transport 2) -> "
       f"status 0 -> Deactivate; no not-responding path; detach post -> forwarded 0x300 {gap_a} ms")

    # b: daemon key bca:3 and daemon 'end'
    peer, mark = _start(r, port, "b", key="bca:3")
    r.wait("blm", r"Store the connected DeviceInfo: .*Serial=WAA-BCA3", 10, mark)
    r.wait("blm", r"IPC devinfo transport=2 serial=WAA-BCA3", 10, mark)
    r.ctl("end")
    _idle(r, "control")
    r.wait("blm", r"ReceiveSessionStatus : eCurStatus=0,", 20, mark)
    _wireless_stops_marked_wifi(r, mark, "WAA-BCA3", "b")
    peer.close()
    _ready(r)
    ping_ack(r)
    ok("L4", "b: arm with bca:3 (pseudo serial WAA-BCA3), daemon 'end' during the start -> stop accepted "
       "(transport 2) -> status 0")

    # clock: a wall-clock jump during a start must not fire a shim timer (S4)
    peer, mark = _start(r, port, "clock")
    r.peer("clock-jump 86400")
    time.sleep(2.5)
    st = r.state()
    if st["state"] not in ("starting", "active"):
        raise Fail(f"L4 clock: a wall-clock jump ended the session: {st}")
    r.ctl("end")
    _idle(r, "control")
    peer.close()
    _ready(r)
    ping_ack(r)
    ok("L4", "clock: time() jumped +1 day during a start -> no shim timer fired (monotonic clock)")

    # c: USB MTP attach x2 + CDRP type-4 during Wi-Fi: held, replayed after the old session's end
    peer, mark = _start(r, port, "c")
    r.peer("usb-mtp-attach")
    r.peer("usb-mtp-attach")
    r.peer("cdrp 4 USBMTP0001")
    r.wait("blm", r"PEER cdrp inject type=4", 10, mark)
    time.sleep(1.5)
    t = _after(r, mark)
    if "DeviceType=0x05019" in t or "Store the connected MTP DeviceInfo" in t:
        raise Fail("L4c: an MTP event reached the BLM during the Wi-Fi session\n" + t[-2000:])
    m2 = len(r.text("blm"))
    r.ctl("end")
    _idle(r, "control")
    r.wait("blm", r"Store the connected MTP DeviceInfo", 20, m2)
    clear, store = _order(r, r"Clear the connected DeviceInfo", r"ReceiveDevMgrEnabledCap : DeviceType=0x05019", m2, "c")
    t = _after(r, m2)
    if len(re.findall(r"ReceiveDevMgrEnabledCap : DeviceType=0x05019", t)) != 2:
        raise Fail("L4c: both held MTP attaches must reach the BLM after the session")
    if re.search(r"Clear the connected DeviceInfo", t[store.end():]):
        raise Fail("L4c: the successor record was cleared after it was stored\n" + t[-3000:])
    peer.close()
    r.peer("cdrp 0 USBMTP0001")
    r.peer("usb-mtp-detach")
    _ready(r)
    ping_ack(r)
    ok("L4", "c: two USB MTP attaches + CDRP type-4 held during Wi-Fi; after 'end' the old session's "
       "ClearDeviceInfo precedes the successor's store and the MTP record is not cleared afterwards")

    # d: USB AA attach during Wi-Fi: USB wins, after the old session's terminal status
    peer, mark = _start(r, port, "d")
    r.peer("usb-aa-attach")
    _idle(r, "usb-aa-attach")
    r.wait("blm", r"Serial=USBAOA0001", 20, mark)
    clear, store = _order(r, r"Clear the connected DeviceInfo", r"Store the connected DeviceInfo: .*Serial=USBAOA0001",
                          mark, "d")
    t = _after(r, mark)
    r.wait("blm", r"IPC devinfo transport=1 serial=USBAOA0001", 10, mark)
    r.wait("blm", r"eCurStatus=0, iStatus=294", 20, mark)
    t = _after(r, mark)
    usb_end = re.search(r"eCurStatus=0, iStatus=294", t)
    if re.search(r"Clear the connected DeviceInfo", t[store.end():usb_end.start()]):
        raise Fail("L4d: the USB record was cleared before the USB session's own end\n" + t[-3000:])
    peer.close()
    r.peer("usb-aa-detach")
    _ready(r)
    ping_ack(r)
    ok("L4", "d: USB AA attach during Wi-Fi -> wireless ended; the old session's ClearDeviceInfo precedes "
       "the USB store; USB start (IPC transport 1) keeps its record until its own terminal status")

    # e: an AA phone that leaves while its attach is held: both events vanish
    peer, mark = _start(r, port, "e")
    with open(r.rig.tmp / "peer.ctl", "w") as f:
        f.write("usb-aa-attach\nusb-aa-detach\n")
    _idle(r, "usb-aa-attach")
    _ready(r)
    time.sleep(1)
    if "Serial=USBAOA0001" in _after(r, mark):
        raise Fail("L4e: a departed AA phone's held attach reached the BLM")
    peer.close()
    ping_ack(r)
    ok("L4", "e: AA phone attached and removed while held -> neither event reaches the BLM")

    # h (R2): a USB AA attach and the TCP accept (0x303) race; both orders happen on the car and the USB
    # attach wins either way (CONTROL.md "A USB AA attach always wins"). The shim queues its fake attach
    # under its lock before the stock status callback runs, and its dispatcher can deliver it at once, so
    # the gate fixes each order itself instead of leaving it to the scheduler.
    # h1: the attach lands between the accept decision and the fake attach's delivery. The delivery slot is
    # held by an MTP attach whose BLM callback sleeps 3 s; the USB attach is fired from inside the BLM's own
    # 0x303 status callback, inside that hold. Nothing of the attempt may reach the BLM.
    _ready(r)
    st = r.ctl(f"arm 02:00:00:00:00:0a 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok":
        raise Fail(f"L4h1: arm refused {st}")
    mark = len(r.text("blm"))
    for cmd in ("on-log eCurStatus=UNKNOWN, usb-aa-attach", "on-log DevMgrEnabledCapCb sleep 3000"):
        r.peer(cmd)
        # the peer's FIFO reader arms it asynchronously: wait for its acknowledgement
        r.wait("blm", rf"^PEER ctl '{re.escape(cmd)}' -> 0", 5, mark)
    r.peer("usb-mtp-attach")  # delivered at once (nothing held while armed); its BLM callback holds the slot
    r.wait("blm", r"^PEER sleep 3000 ms begin", 10, mark)
    peer = connect(port, 5)  # the TCP accept (0x303) is enough; the receiver never answers this phone
    r.wait("blm", r"PEER on-log fired in SessionStatusCb: usb-aa-attach", 15, mark)
    r.wait("blm", r"^PEER sleep 3000 ms end", 10, mark)
    t = _after(r, mark)
    if t.find("PEER on-log fired in SessionStatusCb: usb-aa-attach") > t.find("PEER sleep 3000 ms end"):
        raise Fail("L4h1: the accept came after the MTP delivery released the slot (order not established)\n"
                   + t[-3000:])
    _idle(r, "usb-aa-attach")
    r.wait("blm", r"StartSession: AAP session start : .*Serial=USBAOA0001", 20, mark)
    r.wait("blm", r"IPC devinfo transport=1 serial=USBAOA0001", 10, mark)
    time.sleep(1.5)
    t = _after(r, mark)
    if re.search(r"Serial=WAA-|^IPC devinfo transport=2|DeviceType=0x0b01f.*57414101", t, re.M):
        raise Fail("L4h1: the fake device reached the BLM after the USB attach won\n" + t[-3000:])
    if r.state()["teardown"] != "0":
        raise Fail(f"L4h1: a teardown is owed for an attempt that never reached the BLM: {r.state()}")
    peer.close()
    r.peer("usb-aa-detach")
    r.peer("usb-mtp-detach")
    _ready(r)
    ping_ack(r)
    ok("L4", "h1: USB AA attach inside the BLM's 0x303 status callback while the fake attach waits for the "
       "delivery slot (held 3 s by an MTP attach's BLM callback) -> no fake device reaches the BLM, no teardown "
       "owed, USB start (IPC transport 1)")

    # h2: the other order: the fake attach is delivered first and the USB attach arrives from inside the BLM's
    # callback for it. The attempt reached the BLM: it ends as a cable pull, the old session's ClearDeviceInfo
    # precedes the USB store, and the USB start follows (as d, but before the receiver's CONNECTED).
    _ready(r)
    st = r.ctl(f"arm 02:00:00:00:00:0a 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok":
        raise Fail(f"L4h2: arm refused {st}")
    mark = len(r.text("blm"))
    r.peer("on-log DevMgrEnabledCapCb usb-aa-attach")
    r.wait("blm", r"^PEER ctl 'on-log DevMgrEnabledCapCb usb-aa-attach' -> 0", 5, mark)
    peer = connect(port, 5)
    version_request(peer)
    r.wait("blm", r"PEER on-log fired in DevMgrEnabledCapCb: usb-aa-attach", 15, mark)
    _idle(r, "usb-aa-attach")
    r.wait("blm", r"StartSession: AAP session start : .*Serial=USBAOA0001", 25, mark)
    r.wait("blm", r"IPC devinfo transport=1 serial=USBAOA0001", 10, mark)
    _order(r, r"Store the connected DeviceInfo: .*Serial=WAA-", r"Store the connected DeviceInfo: .*Serial=USBAOA0001",
           mark, "h2")
    _order(r, r"Clear the connected DeviceInfo", r"Store the connected DeviceInfo: .*Serial=USBAOA0001", mark, "h2")
    peer.close()
    r.peer("usb-aa-detach")
    _ready(r)
    ping_ack(r)
    ok("L4", "h2: fake attach delivered first, USB AA attach from inside the BLM's callback for it -> wireless "
       "ended (usb-aa-attach), the old session's ClearDeviceInfo precedes the USB store, USB start (IPC "
       "transport 1)")

    # i (T2): the fake attach is delivered by the dispatcher; a 3 s delay between the receiver's TCP
    # accept and the start (the BLM's own callback for the fake attach sleeps) must still start
    _ready(r)
    st = r.ctl(f"arm 02:00:00:00:00:0a 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok":
        raise Fail(f"L4i: arm refused {st}")
    mark = len(r.text("blm"))
    r.peer("on-log DevMgrEnabledCapCb sleep 3000")
    # the peer's FIFO reader arms it asynchronously: wait for its acknowledgement before the phone connects
    r.wait("blm", r"^PEER ctl 'on-log DevMgrEnabledCapCb sleep 3000' -> 0", 5, mark)
    peer = connect(port, 8)
    peer.settimeout(10)  # the phone waits for the receiver's version reply across the delay
    version_request(peer)
    r.wait("blm", r"PEER on-log fired in DevMgrEnabledCapCb: sleep 3000", 5, mark)
    r.wait("blm", r"StartSession: aap_start_session returns 0", 15, mark)
    r.ctl("end")
    _idle(r, "control")
    r.wait("blm", r"ReceiveSessionStatus : eCurStatus=0,", 20, mark)
    peer.close()
    _ready(r)
    ping_ack(r)
    ok("L4", "i: 3 s between the receiver's TCP accept and the BLM's start -> the phone's VersionRequest is "
       "still answered (no receiver timeout in that interval)")

    # j (T3): an MTP device whose attach already reached the BLM leaves while its CDRP store is held:
    # the departure must reach the BLM, after the store
    mark = len(r.text("blm"))
    r.peer("usb-mtp-attach")
    r.wait("blm", r"ReceiveDevMgrEnabledCap : DeviceType=0x05019", 10, mark)
    peer, m2 = _start(r, port, "j")
    r.peer("cdrp 4 USBMTP0001")
    r.peer("usb-mtp-detach")
    time.sleep(1)
    if "DeviceType=0x05019, DetachType" in _after(r, m2):
        raise Fail("L4j: the MTP departure reached the BLM during the Wi-Fi session")
    r.ctl("end")
    _idle(r, "control")
    r.wait("blm", r"ReceiveDevMgrDisabledCap : DeviceType=0x05019", 20, m2)
    _order(r, r"Clear the connected DeviceInfo", r"ReceiveDevMgrDisabledCap : DeviceType=0x05019", m2, "j")
    peer.close()
    r.peer("cdrp 0 USBMTP0001")
    _ready(r)
    ping_ack(r)
    ok("L4", "j: MTP attach delivered, then its CDRP store held and the device removed during Wi-Fi -> the "
       "departure reaches the BLM after the old session's ClearDeviceInfo (not swallowed)")

    # g: idle USB AA attach takes the stock path
    mark = len(r.text("blm"))
    r.peer("usb-aa-attach")
    r.wait("blm", r"StartSession: AAP session start : DevName=USB phone.*Serial=USBAOA0001", 20, mark)
    r.wait("blm", r"IPC devinfo transport=1 serial=USBAOA0001", 10, mark)
    r.peer("usb-aa-detach")
    time.sleep(2)
    ping_ack(r)
    ok("L4", "g: idle USB AA attach -> stock StartSession, IPC transport 1")

    all_ = r.text("blm")
    if re.search(r"PEER cdrp (set|confirm) .*serial=WAA-", all_, re.M):
        raise Fail("L4: the pseudo serial reached the CDRP peer")
    if "FAKE-HANDLE-LEAK" in all_:
        raise Fail("L4: the fake devmgr handle reached the devmgr peer")
    bad, serial = [], None
    for line in all_.splitlines():  # every stop of a wireless session must be accepted
        m = re.search(r"IPC devconn status=\S+ transport=\d+ serial=(\S+)", line)
        if m:
            serial = m.group(1)
        m = re.search(r"LOG \d StopSession: aap_stop_session returns (\d+)", line)
        if m and serial and serial.startswith("WAA-") and m.group(1) != "0":
            bad.append((serial, m.group(1)))
    if bad:
        raise Fail(f"L4: a wireless stop failed in the BLM: {bad}")
    st = r.state()
    if int(st["ended"]) - ended0 != 11 or st["overflow"] != "0" or st["retired"] != "0":
        raise Fail(f"L4: expected 11 ended wireless attempts, no hold overflow, not retired, state {st}")
    recs = settings_records(all_)
    if not recs or len(recs) != 10:
        raise Fail(f"L4: SerialID_AA no longer has ten records: {recs}")
    # T1: one listener for the whole chain, created by the first arm's IPC; every later arm (sessions,
    # ends, USB sessions in between) was local admission and the same listener kept accepting
    svc = r.text("service")
    created = len(re.findall(r"TCP listener created successfully", svc))
    updates = re.findall(r"IPC update-info ip=(\S+) port=(\d+)", all_)
    accepts = len(re.findall(r"eCurStatus=UNKNOWN", all_))
    if created != 1 or len(updates) != 1:
        raise Fail(f"L4 T1: expected one listener and one update-info IPC, got {created} / {updates}")
    lat = dispatch_latency(all_)
    ok("L4", f"T1: {accepts} TCP accepts on one receiver listener created by the single update-info IPC of this "
       f"chain; T2: 0x303 -> fake attach in the BLM {lat}")
    ok("L4", "no CDRP call or devmgr lookup with the pseudo identity, every wireless stop accepted, 11 wireless "
       "attempts ended, SerialID_AA still ten records")
