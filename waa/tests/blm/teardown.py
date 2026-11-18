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
    _order(r, r"DevMgrDisabledCapCb called", r"ReceiveSessionStatus : eCurStatus=768", mark, "a")
    if re.search(r"NotifyDeviceNotResponding", _after(r, mark)):
        raise Fail("L4a: the BLM took the device-not-responding path")
    _wireless_stops_marked_wifi(r, mark, PSEUDO, "a")
    _ready(r)
    ping_ack(r)
    ok("L4", "a: socket drop -> fake DisabledCap before 0x300/0x118 -> StopSession (IPC: transport 2) -> "
       "status 0 -> Deactivate; no not-responding path")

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

    # h (R2): a USB AA attach lands between the shim's accept decision (0x303) and its fake attach:
    # the peer fires it synchronously from inside the BLM's own status callback for 0x303
    _ready(r)
    st = r.ctl(f"arm 02:00:00:00:00:0a 127.0.0.1 {port} Fixture phone")
    if st["last_cmd"] != "arm-ok":
        raise Fail(f"L4h: arm refused {st}")
    mark = len(r.text("blm"))
    r.peer("on-log eCurStatus=UNKNOWN, usb-aa-attach")
    peer = connect(port, 5)  # the TCP accept (0x303) is enough; the receiver never answers this phone
    r.wait("blm", r"PEER on-log fired in SessionStatusCb: usb-aa-attach", 15, mark)
    _idle(r, "usb-aa-attach")
    r.wait("blm", r"StartSession: AAP session start : .*Serial=USBAOA0001", 20, mark)
    r.wait("blm", r"IPC devinfo transport=1 serial=USBAOA0001", 10, mark)
    time.sleep(1.5)
    t = _after(r, mark)
    if re.search(r"Serial=WAA-|^IPC devinfo transport=2|DeviceType=0x0b01f.*57414101", t, re.M):
        raise Fail("L4h: the fake device reached the BLM after the USB attach won\n" + t[-3000:])
    if r.state()["teardown"] != "0":
        raise Fail(f"L4h: a teardown is owed for an attempt that never reached the BLM: {r.state()}")
    peer.close()
    r.peer("usb-aa-detach")
    _ready(r)
    ping_ack(r)
    ok("L4", "h: USB AA attach inside the BLM's 0x303 status callback (between the accept decision and the "
       "fake attach) -> no fake device reaches the BLM, no teardown owed, USB start (IPC transport 1)")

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
    if int(st["ended"]) - ended0 != 8 or st["overflow"] != "0" or st["retired"] != "0":
        raise Fail(f"L4: expected 8 ended wireless attempts, no hold overflow, not retired, state {st}")
    recs = settings_records(all_)
    if not recs or len(recs) != 10:
        raise Fail(f"L4: SerialID_AA no longer has ten records: {recs}")
    ok("L4", "no CDRP call or devmgr lookup with the pseudo identity, every wireless stop accepted, 8 wireless "
       "attempts ended, SerialID_AA still ten records")
