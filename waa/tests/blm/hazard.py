"""L6 (opt-in): how long can a session stop keep the BLM worker blocked?

jciAAPA answers the service manager's ping on its single worker thread (30 s, reset_board=yes).
RaceAap::StopSession retries aap_stop_session every second while it returns 0x104, and
libaap_interface returns 0x104 only when aap_service gave no reply within 6 s
(aap_send_reqmsg_and_await_resp: timed wait 0x1770 ms, OSAL timeout 0x9501 -> 0x104).
Each case stops a session and reports, from the BLM's own log, the time between
"StopSession: AAP session stop" and "aap_stop_session returns", together with the worst
outstanding-ping age seen by the independent watchdog in peer_stubs."""
import json
import os
import re
import signal
import socket
import time

from chain import level2, ping_ack, free_port, PHONE_MAC
from peer import version_request, client_hello, authenticate, discovery


def _connect(port, rcvbuf=None):
    deadline = time.monotonic() + 5
    while True:
        s = socket.socket()
        if rcvbuf:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        s.settimeout(3)
        try:
            s.connect(("127.0.0.1", port))
            return s
        except ConnectionRefusedError:
            s.close()
            if time.monotonic() > deadline:
                raise
            time.sleep(0.05)


def _stop_metrics(r, mark):
    t = r.text("blm")[mark:]
    a = re.search(r"StopSession: AAP session stop  @(\d+)", t)
    b = re.search(r"StopSession: aap_stop_session returns (\d+)  @(\d+)", t)
    ages = [int(x) for x in re.findall(r"^PEER ping-outstanding age=(\d+)ms", t, re.M)]
    lats = [int(x) for x in re.findall(r"^PEER ping done=\d+ lat=(-?\d+)ms", t, re.M)]
    return {
        "stop_ms": int(b.group(2)) - int(a.group(1)) if a and b else None,
        "stop_result": int(b.group(1)) if b else None,
        "worst_ping_ms": max(ages + lats + [0]),
    }


def _arm(r, port):
    r.wait_state(lambda s: s["ready"] == "1", "ready", 30)
    st = r.ctl(f"arm {PHONE_MAC} 127.0.0.1 {port} hazard")
    if st["last_cmd"] != "arm-ok":
        raise r.Fail(f"L6 arm refused {st}")


def _active(r, port, rcvbuf=None):
    _arm(r, port)
    peer = _connect(port, rcvbuf)
    version_request(peer)
    tls, incoming, outgoing, _ = authenticate(peer, client_hello(peer), r.rig.tmp)
    discovery(peer, tls, incoming, outgoing)
    r.wait_state(lambda s: s["state"] == "active", "active")
    return peer


def _finish(r, mark, timeout=90):
    r.wait("blm", r"StopSession: aap_stop_session returns", timeout, mark)
    r.wait_state(lambda s: s["state"] == "idle", "idle", timeout)
    time.sleep(1)
    m = _stop_metrics(r, mark)
    ping_ack(r, 20)
    return m


def level6(args, work, b, shim, report, Rig, preload, guest_env, Fail, ok, Run, start_stack):
    results = {}
    r = Run(args, work, b, shim, report, Rig, preload, guest_env, Fail, "chain-hazard")
    with r.stack:
        from fixture_pki import create_pki
        create_pki(r.rig.tmp, args.stock / "etc/aap_system_attributes_UCP.xml")
        r.svc_bus, r.hmi_bus, r.service, r.blm = start_stack(
            r, args, ["waa"], [(r.rig.tmp / "fixture.xml", "/etc/aap_system_attributes_UCP.xml")])
        level2(r, ok)
        port = free_port()

        # 1: phone silent but connected (no FIN): stop 1 s into the silence
        peer = _active(r, port)
        time.sleep(1)
        mark = len(r.text("blm"))
        r.ctl("end")
        results["1 wireless: silent open socket"] = _finish(r, mark)
        peer.close()

        # 5: phone vanishes mid-TLS (ClientHello received, never answered), stop while starting
        _arm(r, port)
        peer = _connect(port)
        version_request(peer)
        client_hello(peer)
        time.sleep(1)
        mark = len(r.text("blm"))
        r.ctl("end")
        results["5 wireless: phone silent mid-TLS"] = _finish(r, mark)
        peer.close()

        # 2: phone stops reading (tiny receive buffer) and answering: whatever the receiver sends piles up
        peer = _active(r, port, rcvbuf=1024)
        mark = len(r.text("blm"))
        t0 = time.monotonic()
        while time.monotonic() - t0 < 12 and r.state().get("state") != "idle":
            ss = os.popen(f"ss -tn 'sport = :{port}' 2>/dev/null").read()
            time.sleep(0.5)
        sendq = max([int(x) for x in re.findall(r"ESTAB\s+\d+\s+(\d+)", ss)] + [0])
        self_ended = r.state().get("state") == "idle"
        if not self_ended:
            r.ctl("end")
        res = _finish(r, mark)
        d = re.search(r"eCurStatus=AAP_SESSION_STATE_DISCONNECTED, iStatus=(\d+)  @(\d+)", r.text("blm")[mark:])
        res["receiver_send_queue_bytes"] = sendq
        res["receiver_ended_itself"] = self_ended
        if d:
            res["receiver_disconnect_detail"] = hex(int(d.group(1)))
        results["2 wireless: phone stopped reading and answering"] = res
        peer.close()

        # 3: receiver frozen (SIGSTOP) while the BLM stops a Wi-Fi session, released after 20 s
        peer = _active(r, port)
        mark = len(r.text("blm"))
        os.killpg(r.service.pid, signal.SIGSTOP)
        try:
            r.ctl("end")
            time.sleep(20)
        finally:
            os.killpg(r.service.pid, signal.SIGCONT)
        res = _finish(r, mark, 120)
        res["frozen_ms"] = 20000
        results["3 wireless: receiver frozen 20 s during stop"] = res
        peer.close()
        time.sleep(3)

        # 4: wired baseline: receiver frozen while the BLM starts and then stops a USB session
        r.wait_state(lambda s: s["ready"] == "1" or s["wired_busy"] == "0", "settled", 60)
        mark = len(r.text("blm"))
        os.killpg(r.service.pid, signal.SIGSTOP)
        try:
            r.peer("usb-aa-attach")
            time.sleep(1)
            r.peer("usb-aa-detach")
            time.sleep(20)
        finally:
            os.killpg(r.service.pid, signal.SIGCONT)
        r.wait("blm", r"StopSession: aap_stop_session returns", 120, mark)
        time.sleep(2)
        res = _stop_metrics(r, mark)
        ping_ack(r, 30)
        res["frozen_ms"] = 20000
        results["4 wired baseline: receiver frozen 20 s during start+stop"] = res
    (report / "L6-stop-hazard.json").write_text(json.dumps(results, indent=1))
    for k, v in results.items():
        print(f"L6 {k}: {v}", flush=True)
    worst_wifi = max(v["worst_ping_ms"] for k, v in results.items() if k[0] in "125")
    ok("L6", f"stop-hazard measured (see L6-stop-hazard.json); worst worker block, wireless-only cases "
       f"1/2/5: {worst_wifi} ms; frozen receiver: wireless "
       f"{results['3 wireless: receiver frozen 20 s during stop']['worst_ping_ms']} ms vs wired "
       f"{results['4 wired baseline: receiver frozen 20 s during start+stop']['worst_ping_ms']} ms")
