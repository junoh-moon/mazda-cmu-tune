"""L6 (opt-in): how long can a session stop keep the BLM worker blocked?

jciAAPA answers the service manager's ping on its single worker thread (30 s, reset_board=yes).
RaceAap::StopSession retries aap_stop_session every second while it returns 0x104, and
libaap_interface returns 0x104 only when aap_service gave no reply within 6 s
(aap_send_reqmsg_and_await_resp: timed wait 0x1770 ms, OSAL timeout 0x9501 -> 0x104).
Each case stops a session and reports, from the BLM's own log, the time between
"StopSession: AAP session stop" and "aap_stop_session returns", together with the worst
outstanding-ping age seen by the independent watchdog in peer_stubs.

What is and is not measured: the watchdog reports an outstanding ping only from 1 s of age, and
completed pings with their latency; "worst_ping_ms" is the largest of those, or None when neither
occurred (meaning: below the 1 s reporting threshold, not zero). Send-queue sizes are the peak over all
`ss` samples of the receiver-side socket; None means no sample showed the connection.
Acceptance bounds (R8): Wi-Fi-only cases (1, 2, 5, 6) must stop within 1.5 s with result 0 and keep
every worker ping below 2 s (SM ping budget 30 s); frozen-receiver cases must not block the worker
longer than the freeze plus 2 s, and the Wi-Fi case no longer than the wired baseline plus 2 s."""
import json
import os
import re
import signal
import socket
import time

from chain import level2, ping_ack, free_port, race_overlap
from peer import version_request, client_hello, authenticate, discovery, send_frame


NAME = "chain-hazard"  # the repeat after a stock race overlap runs as chain-hazard-repeat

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
    a = re.search(r"StopSession: AAP session stop  @(-?\d+)", t)
    b = re.search(r"StopSession: aap_stop_session returns (\d+)  @(-?\d+)", t)
    ages = [int(x) for x in re.findall(r"PEER ping-outstanding age=(\d+)ms", t, re.M)]
    lats = [int(x) for x in re.findall(r"PEER ping done=\d+ lat=(-?\d+)ms", t, re.M)]
    return {
        "stop_ms": (int(b.group(2)) - int(a.group(1))) & 0xffffffff if a and b else None,
        "stop_result": int(b.group(1)) if b else None,
        "worst_ping_ms": max(ages + lats) if ages + lats else None,
        "pings_completed": len(lats),
    }


def _sendq(port):
    """Receiver-side Send-Q of the phone connection, or None when ss shows no such connection."""
    ss = os.popen(f"ss -tn 'sport = :{port}' 2>/dev/null").read()
    q = [int(x) for x in re.findall(r"ESTAB\s+\d+\s+(\d+)", ss)]
    return max(q) if q else None


def _sock(port):
    """Receiver-side socket memory: queued bytes (skmem w) and send-buffer size (skmem tb), or None."""
    ss = os.popen(f"ss -tmn 'sport = :{port}' 2>/dev/null").read()
    m = re.search(r"skmem:\(r\d+,rb\d+,t\d+,tb(\d+),f\d+,w(\d+)", ss)
    return {"queued": int(m.group(2)), "sndbuf": int(m.group(1))} if m else None


def _peak(samples):
    m = [x for x in samples if x is not None]
    return {"peak_bytes": max(m) if m else None, "samples": len(samples), "samples_with_connection": len(m)}


def _arm(r, port):
    r.wait_state(lambda s: s["ready"] == "1", "ready", 30)
    st = r.ctl(f"arm bca:10 127.0.0.1 {port} hazard")
    if st["last_cmd"] != "arm-ok":
        raise r.Fail(f"L6 arm refused {st}")


def _active(r, port, rcvbuf=None, keep=False):
    _arm(r, port)
    peer = _connect(port, rcvbuf)
    version_request(peer)
    tls, incoming, outgoing, _ = authenticate(peer, client_hello(peer), r.rig.tmp)
    discovery(peer, tls, incoming, outgoing)
    r.wait_state(lambda s: s["state"] == "active", "active")
    return (peer, tls, outgoing) if keep else peer


def _finish(r, mark, timeout=90):
    r.wait("blm", r"StopSession: aap_stop_session returns", timeout, mark)
    r.wait_state(lambda s: s["state"] == "idle", "idle", timeout)
    time.sleep(1)
    m = _stop_metrics(r, mark)
    ping_ack(r, 20)
    return m


def level6(args, work, b, shim, report, Rig, preload, guest_env, Fail, ok, Run, start_stack):
    results = {}
    r = Run(args, work, b, shim, report, Rig, preload, guest_env, Fail, NAME)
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
        t0, samples = time.monotonic(), []
        while time.monotonic() - t0 < 12 and r.state().get("state") != "idle":
            samples.append(_sendq(port))
            time.sleep(0.5)
        self_ended = r.state().get("state") == "idle"
        if not self_ended:
            r.ctl("end")
        res = _finish(r, mark)
        d = re.search(r"eCurStatus=AAP_SESSION_STATE_DISCONNECTED, iStatus=(\d+)  @(-?\d+)", r.text("blm")[mark:])
        res["receiver_send_queue"] = _peak(samples)
        res["receiver_ended_itself"] = self_ended
        if d:
            res["receiver_disconnect_detail"] = hex(int(d.group(1)))
        results["2 wireless: phone stopped reading and answering"] = res
        peer.close()

        # 6: receiver writer blocked on a full TCP send buffer when the stop arrives. The phone floods
        # ping requests (each answered by the receiver) and reads nothing; its receive buffer is tiny.
        # The receiver ends a phone that does not answer its own pings after a few seconds (case 2),
        # so the flood is short and the stop follows as soon as the send queue stops growing. On the
        # loopback the kernel autotunes the receiver's send buffer to MBs, so the buffer is normally
        # not full when the stop arrives (reported as send_buffer_full; filling it needs root for
        # net.ipv4.tcp_wmem). The case still measures a stop with a large queue towards the phone.
        peer, tls, outgoing = _active(r, port, rcvbuf=1024, keep=True)
        peer.settimeout(0.05)
        t0, samples, sent, flat, reset, mem, stalled = time.monotonic(), [], 0, 0, False, [], False
        while time.monotonic() - t0 < 2.5 and flat < 3 and not reset:
            try:
                for _ in range(32):
                    tls.write(bytes.fromhex("000b") + b"\x08" + bytes([sent & 0x7f]))
                    send_frame(peer, 11, outgoing.read())
                    sent += 1
            except (socket.timeout, BlockingIOError):
                stalled = True  # the receiver stopped reading the phone
            except (ConnectionResetError, BrokenPipeError):
                reset = True
            mem.append(_sock(port))
            q = _sendq(port)
            flat = flat + 1 if q and samples and samples[-1] == q else 0
            samples.append(q)
        flood_ms = int((time.monotonic() - t0) * 1000)
        mark = len(r.text("blm"))
        self_ended = reset or r.state().get("state") == "idle"
        if not self_ended:
            r.ctl("end")
        res = _finish(r, mark)
        res["receiver_send_queue"] = _peak(samples)
        res["send_queue_flat"] = flat >= 3  # unchanged over the last three samples while still flooding
        res["phone_to_receiver_stalled"] = stalled
        mm = [x for x in mem if x]
        peak = max(mm, key=lambda x: x["queued"]) if mm else None
        res["receiver_socket_peak"] = peak
        # the writer can only block in its select when the socket's send buffer is full
        res["send_buffer_full"] = None if not peak else peak["queued"] >= 0.9 * peak["sndbuf"]
        res["receiver_ended_itself"] = self_ended
        res["flood_ms"] = flood_ms
        res["ping_requests_sent"] = sent
        results["6 wireless: receiver writer on a full send buffer during stop"] = res
        peer.close()

        # 3: receiver frozen (SIGSTOP) while the BLM stops a Wi-Fi session, released after 20 s
        peer = _active(r, port)
        mark = len(r.text("blm"))
        os.killpg(r.service.pid, signal.SIGSTOP)
        try:
            r.ctl("end")
            time.sleep(20)
            cleanup_while_frozen = r.state().get("cleanup")
        finally:
            os.killpg(r.service.pid, signal.SIGCONT)
        res = _finish(r, mark, 120)
        res["frozen_ms"] = 20000
        res["cleanup_while_frozen"] = cleanup_while_frozen
        results["3 wireless: receiver frozen 20 s during stop"] = res
        peer.close()
        time.sleep(3)

        # T1: after that (unconfirmed) teardown the same listener still accepts; the arm does no IPC
        _arm(r, port)
        peer = _connect(port)
        version_request(peer)
        r.wait_state(lambda s: s["state"] in ("starting", "active"), "starting", 30)
        r.ctl("end")
        r.wait_state(lambda s: s["state"] == "idle", "idle", 30)
        peer.close()
        blm = r.text("blm")
        ipc = len(re.findall(r"IPC update-info ", blm))
        made = len(re.findall(r"TCP listener created successfully", r.text("service")))
        if ipc != 1 or made != 1 or cleanup_while_frozen != "unconfirmed":
            raise Fail(f"L6 T1: listener IPC {ipc}, listeners {made}, cleanup while frozen {cleanup_while_frozen}")
        ok("L6", "T1: after an unconfirmed teardown (receiver frozen 20 s) the single listener of this chain "
           "accepts again; one update-info IPC for the whole chain")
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
    race_overlap(r, r.text("blm"), "L6 stop/ping timing")
    (report / "L6-stop-hazard.json").write_text(json.dumps(results, indent=1))
    for k, v in results.items():
        print(f"L6 {k}: {v}", flush=True)
    bad = []
    for k, v in results.items():
        w = v["worst_ping_ms"] or 0  # None: below the 1 s reporting threshold
        if k[0] in "1256" and (v["stop_result"] != 0 or v["stop_ms"] is None or v["stop_ms"] > 1500 or w > 2000):
            bad.append(k)
        if k[0] in "34" and w > v["frozen_ms"] + 2000:
            bad.append(k)
    w3 = results["3 wireless: receiver frozen 20 s during stop"]["worst_ping_ms"] or 0
    w4 = results["4 wired baseline: receiver frozen 20 s during start+stop"]["worst_ping_ms"] or 0
    if w3 > w4 + 2000:
        bad.append("3 vs 4")
    if bad:
        raise Fail(f"L6: acceptance bound exceeded in {bad}")
    full = results["6 wireless: receiver writer on a full send buffer during stop"]
    worst_wifi = max((v["worst_ping_ms"] or 0) for k, v in results.items() if k[0] in "1256")
    ok("L6", f"stop-hazard within bounds (see L6-stop-hazard.json); worst worker block, Wi-Fi-only cases "
       f"1/2/5/6: {worst_wifi or '<1000'} ms; case 6 send buffer full={full['send_buffer_full']} "
       f"(peak Send-Q {full['receiver_send_queue']['peak_bytes']} B, socket {full['receiver_socket_peak']}), "
       f"stop {full['stop_ms']} ms; frozen receiver: "
       f"wireless {w3} ms vs wired {w4} ms")
