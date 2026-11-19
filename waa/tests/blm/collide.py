"""A1 (adv1 fable-a F1): the shim's own receiver request must never be a second requester next to the
BLM worker's synchronous requests (libaap_interface answers a concurrent request with 0x109 at once).
The listener request now runs on jciAAPA's worker (SM_SVC_HandlePing job). Real blmjciaapa.so,
libaap_interface.so and aap_service; the receiver is frozen with SIGSTOP where a case needs a long reply.
Cases (fable-a's reproductions, kept as gate cases):
  a  receiver frozen 3 s, `listen`, USB AA attach 0.5 s later  -> both succeed after the thaw
  b  reverse order: USB AA attach first (its start waits on the frozen receiver), `listen` 0.3 s later
     -> no `listen-refused:update-info-0x109`, the wired start succeeds
  c  no freeze, USB AA attach then `listen` at 12 offsets 0..80 ms -> no request fails
  d  cost: receiver frozen 8 s (longer than libaap_interface's 6 s reply wait) during `listen`:
     the worker is blocked for that request, measured as the worst service-ping latency"""
import os
import re
import signal
import time

from chain import free_port, l5_check


def _send(r, line):
    before = int(r.state().get("cmd_seq", "0"))
    fd = os.open(r.rig.tmp / "waa/ctl", os.O_WRONLY | os.O_NONBLOCK)
    os.write(fd, (line + "\n").encode())
    os.close(fd)
    return before


def _reply(r, before, timeout=15):
    return r.wait_state(lambda s: int(s["cmd_seq"]) > before, "command reply", timeout)["last_cmd"]


def _results(text):
    cert = re.findall(r"aap_set_cert_verification_time returns (\d+)", text)
    start = re.findall(r"aap_start_session returns (\d+)", text)
    return cert, start


def _settled(r, reply):
    """`listen-refused:worker-busy` is the designed answer while the worker is still inside the BLM's own
    request (the shim's request waits its turn instead of colliding); the daemon retries it."""
    if reply != "listen-refused:worker-busy":
        return reply, ""
    again = _reply(r, _send(r, f"listen 127.0.0.1 {free_port()}"))
    return again, " (first reply worker-busy while the worker served the BLM's start; the retry: " + again + ")"


def _detach(r):
    r.peer("usb-aa-detach")
    r.wait_state(lambda s: s["ready"] == "1", "ready after the USB phone left", 20)


def _pings(text):
    lats = [int(x) for x in re.findall(r"PEER ping done=\d+ lat=(-?\d+)ms", text, re.M)]
    ages = [int(x) for x in re.findall(r"PEER ping-outstanding age=(\d+)ms", text, re.M)]
    return max(lats + ages or [0])


def collide(r, ok):
    Fail = r.Fail
    sid = r.service.pid
    # a: listen in flight on the worker, then the BLM's own start
    mark = len(r.text("blm"))
    os.killpg(sid, signal.SIGSTOP)
    try:
        b = _send(r, f"listen 127.0.0.1 {free_port()}")
        time.sleep(0.5)
        r.peer("usb-aa-attach")
        time.sleep(2.2)
    finally:
        os.killpg(sid, signal.SIGCONT)
    reply, note = _settled(r, _reply(r, b))
    r.wait("blm", r"aap_start_session returns \d+", 20, mark)
    text = r.text("blm")[mark:]
    cert, start = _results(text)
    if reply != "listen-ok" or cert[-1:] != ["0"] or start[-1:] != ["0"] or "Interface busy" in text:
        raise Fail(f"A1 a: listen {reply}, set_cert {cert}, start {start}\n{text[-2500:]}")
    _detach(r)
    ok("L4", "A1 a: `listen` sent with the receiver frozen 3 s, USB AA attach 0.5 s later: the BLM's "
       f"set_cert_verification_time and aap_start_session return 0 (no 0x109; fable-a collide.py), listen-ok{note}")

    # b: the BLM's start first, then listen
    mark = len(r.text("blm"))
    os.killpg(sid, signal.SIGSTOP)
    try:
        r.peer("usb-aa-attach")
        r.wait("blm", r"StartSession: call TIME_GetDatetime", 10, mark)
        time.sleep(0.3)
        b = _send(r, f"listen 127.0.0.1 {free_port()}")
        time.sleep(2.0)
    finally:
        os.killpg(sid, signal.SIGCONT)
    reply, note = _settled(r, _reply(r, b))
    r.wait("blm", r"aap_start_session returns \d+", 20, mark)
    text = r.text("blm")[mark:]
    cert, start = _results(text)
    if reply != "listen-ok" or start[-1:] != ["0"] or "Interface busy" in text:
        raise Fail(f"A1 b: listen {reply}, set_cert {cert}, start {start}\n{text[-2500:]}")
    _detach(r)
    ok("L4", "A1 b: reverse order (the BLM's start waits on the frozen receiver, `listen` 0.3 s later): no "
       f"listen-refused:update-info-0x109, aap_start_session returns 0, listen-ok{note}")

    # c: 12 offsets, healthy receiver
    rows = []
    for delay_ms in (0, 8, 16, 24, 30, 36, 42, 48, 54, 60, 70, 80):
        mark = len(r.text("blm"))
        r.peer("usb-aa-attach")
        time.sleep(delay_ms / 1000)
        b = _send(r, f"listen 127.0.0.1 {free_port()}")
        reply = _reply(r, b)
        r.wait("blm", r"aap_start_session returns \d+", 20, mark)
        text = r.text("blm")[mark:]
        cert, start = _results(text)
        rows.append((delay_ms, reply, cert[-1:], start[-1:]))
        if reply != "listen-ok" or cert[-1:] != ["0"] or start[-1:] != ["0"] or "Interface busy" in text:
            raise Fail(f"A1 c: offset {delay_ms} ms: listen {reply}, set_cert {cert}, start {start}\n{text[-2500:]}")
        _detach(r)
    ok("L4", f"A1 c: USB AA attach then `listen` at 12 offsets 0-80 ms (healthy receiver): every listen-ok, every "
       f"wired start and set_cert 0 (fable-a collide2.py)")

    # d: cost on the worker with a receiver that does not answer
    mark = len(r.text("blm"))
    os.killpg(sid, signal.SIGSTOP)
    try:
        b = _send(r, f"listen 127.0.0.1 {free_port()}")
        time.sleep(8.0)
    finally:
        os.killpg(sid, signal.SIGCONT)
    reply = _reply(r, b)
    time.sleep(3)
    text = r.text("blm")[mark:]
    worst = _pings(text)
    log = (r.rig.tmp / "waa/log").read_text(errors="replace")
    req = re.findall(r"receiver request \S+ on the worker -> (-?\d+) \((\d+) ms\)", log)
    if not reply.startswith("listen-refused:update-info") or worst > 8000 or not req:
        raise Fail(f"A1 d: listen {reply}, worst ping {worst} ms, requests {req}")
    ok("L4", f"A1 d: receiver frozen 8 s during `listen`: {reply} after {req[-1][1]} ms on the worker; worst "
       f"service-ping latency {worst} ms (budget 30000 ms; the same bound as any stock request on that worker)")
