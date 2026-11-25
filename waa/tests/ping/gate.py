"""ping gate: the ping and receive timeout patches (waa/aacfix/ping.c, built into libwaa-aacfix.so by its Makefile) in the STOCK
aap_service (NA 74.00.324A) under qemu-user, with a fixture phone over TLS (waa/tests/receiver: the ARM client, the
host stubs, the fixture identities; waa/tests/blm/phone.py: the phone, which answers PingRequests unless told to hold
them; waa/tests/vwin/gate.py: the command line, the environment and the mode directory of a start).

The stock receiver sends a PingRequest every 700 ms from service discovery on and ends the session with status
detail 0x10f when timeout/700+1 requests are unanswered or when one answer is older than the timeout (3000 ms stock;
10000 ms patched). Its Wi-Fi transport also ends the session (detail 0x118) when nothing at all arrives for 5 s (the
socket's receive timeout, WiFiAccessory::prepare_device; 14000 ms patched, a backstop behind the ping check). The end
is read from the ARM client's status callback (`status 0x300 detail <..>`).

  U1  no preload, every answer held 4.2 s then all sent at once: ends 0x10f after 5 unanswered requests, before the
      4.2 s are over
  U2  no preload, one answer sent 3.5 s late (all others at once): ends 0x10f when that answer arrives
  P   preload: state "timeout=10000 recv=14000"; then on ONE session, in order
      P1  as U1: the session continues (no end 2 s after the answers)
      P2  as U2: the session continues
      P3  no answer from then on, while the phone keeps the link busy (its own PingRequest each second): ends 0x10f
          after 15 unanswered requests, 9.8..11.5 s after the first
  Q   preload: on ONE session, in order
      Q1  nothing at all from the phone (answers held) for 6 s, then the held answers: the session continues (no end
          2 s after them; the stock 5 s receive timeout would have ended it with 0x118)
      Q2  then nothing for good: ends 0x10f (the ping check, not the receive timeout), 9.8..11.5 s after the first
          unanswered request and less than 14 s after the phone's last message; no 0x118. The receive timeout must
          leave at least 1 s behind the ping check's latest end allowed here: 11.5 s after the first unanswered
          request plus up to 0.7 s between the phone's last message and that request (12.2 s)
  R   preload, aap_service copy whose receive timeout literal says 5001 instead of 5000 (another build): the ping
      timeout patched, the receive timeout not, state "timeout=10000 recv=mismatch"; nothing at all from the phone:
      ends 0x118, 4.8..6.0 s after the phone's last message (as a build with only the ping patch)
  M   preload, aap_service copy whose timeout literal says 3001 instead of 3000 (another build): the ping timeout
      not patched, the receive timeout patched, state "mismatch at=0x3c6b4 recv=14000"; as U1: ends 0x10f after 5
      unanswered requests
"""
import argparse
from contextlib import ExitStack
import importlib.util
import re
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
TESTS = HERE.parent
sys.path[:0] = [str(TESTS / "receiver"), str(TESTS / "blm")]
from fixture_pki import create_pki  # noqa: E402
from gate import child, wait_log  # noqa: E402  (receiver/gate.py)
from peer import authenticate, client_hello, connect, discovery, version_request  # noqa: E402
from phone import Phone, pb  # noqa: E402

_spec = importlib.util.spec_from_file_location("vwin_gate", TESTS / "vwin/gate.py")
vwin = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(vwin)

AACFIX = TESTS.parent / "aacfix"
LITERAL_AT = 0x3c7e8 - 0x8000  # file offset of the 3000 ms literal (ControllerCallbacks::serviceDiscoveryRequestCallback)
RECV_LITERAL_AT = 0x32660 - 0x8000  # file offset of the 5000 ms literal (WiFiAccessory::prepare_device)
PING_END, READ_END, ANY_END = "status 0x300 detail 0x10f", "status 0x300 detail 0x118", "status 0x300 detail "
EVERY = 10 ** 6                # hold: every next request


class Fail(Exception):
    pass


def state(work):
    p = work / "waa-aac/ping"
    return p.read_text() if p.exists() else None


def ended(client_log, until, end=PING_END):
    """monotonic time the client logged the end, polled until `until`; None when it did not."""
    while True:
        if end in client_log.read_text(errors="replace"):
            return time.monotonic()
        if time.monotonic() >= until:
            return None
        time.sleep(0.02)


def wait_ping(phone, after, timeout=3):
    """the index of the first request received after index `after` (waits for it)"""
    deadline = time.monotonic() + timeout
    while len(phone.pings) <= after:
        if time.monotonic() > deadline:
            raise Fail(f"no PingRequest within {timeout} s (received {len(phone.pings)})")
        time.sleep(0.01)
    return after


def held_burst(phone, log, seconds):
    """every answer held `seconds` from the next request on, then all sent at once. Returns (end time or None,
    requests held, the first held request's time)."""
    start = wait_ping(phone, len(phone.pings))  # in step with the receiver: hold from the request after this one
    phone.hold = EVERY
    first = wait_ping(phone, start + 1)
    t0 = phone.pings[first][0]
    end = ended(log, t0 + seconds)
    phone.hold = 0
    held = list(phone.held)
    phone.held.clear()
    if end is None:
        for body in held:
            phone.send(0, 0x000c, body)
    return end, len(held), t0


def late_one(phone, log, seconds):
    """one answer sent `seconds` after its request, every other answered at once. Returns (end time or None, the
    moment the late answer was sent)."""
    start = wait_ping(phone, len(phone.pings))
    phone.hold = 1
    first = wait_ping(phone, start + 1)
    t0 = phone.pings[first][0]
    end = ended(log, t0 + seconds)
    sent = None
    if end is None:
        phone.send(0, 0x000c, phone.held.pop())
        sent = time.monotonic()
    return end, sent


def session(args, work, output, name, preload, steps, binary=None):
    """One session up to discovery and the phone; then steps(phone, client_log, out). Returns out."""
    case = output / name
    case.mkdir()
    vwin.set_mode(work, None)  # no video-window: the video window patch stays out of these starts
    shutil.rmtree(work / "waa-aac", ignore_errors=True)
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    arm = vwin.arm_cmd(args, work, binary)
    out = {}
    with ExitStack() as stack:
        env = vwin.env_for(stack, preload)
        service_log, client_log = case / "service.log", case / "client.log"
        service = stack.enter_context(child(arm + ["/usr/bin/aap_service", "disable_hm"], env, service_log))
        wait_log(service, service_log, "waiting for thread exit")
        out["state"] = state(work)
        client = stack.enter_context(child(arm + ["/tmp/receiver_client", str(port), "ping"], env, client_log))
        wait_log(client, client_log, "attributes 0\n")
        wait_log(service, service_log, f"IPaddress=127.0.0.1, Port no={port},")
        with connect(port, 3) as peer:
            version_request(peer)
            hello = client_hello(peer)
            wait_log(client, client_log, "start transport 2 result 0\n")
            tls, incoming, outgoing, auth = authenticate(peer, hello, work)
            if auth != b"\x08\x00":
                raise Fail(f"{name}: expected successful AuthComplete, got {auth.hex()}")
            discovery(peer, tls, incoming, outgoing)
            phone = Phone(peer, tls, incoming, outgoing)
            try:
                steps(phone, client_log, out)
            finally:
                phone.stop = True
    return out


def main():
    parser = argparse.ArgumentParser()
    for name in ("stock", "qemu", "proot", "cross"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--cases", default="U1,U2,P,Q,R,M")
    args = parser.parse_args()
    args.stock = Path(args.stock).resolve()
    cases = args.cases.split(",")
    failures = []

    def other_build(name, at, stock, other):
        """an aap_service copy whose 32-bit literal at file offset `at` says `other` instead of `stock`"""
        copy = work / f"aap_service.{name}"
        data = bytearray((args.stock / "usr/bin/aap_service").read_bytes())
        if data[at:at + 4] != stock.to_bytes(4, "little"):
            raise Fail(f"the stock aap_service does not hold the {stock} ms literal at {at + 0x8000:#x}")
        data[at:at + 4] = other.to_bytes(4, "little")
        copy.write_bytes(data)
        copy.chmod(0o755)
        return copy

    def check(label, ok, detail):
        print(f"{'PASS' if ok else 'FAIL'} {label}: {detail}", flush=True)
        if not ok:
            failures.append(label)

    with tempfile.TemporaryDirectory(prefix="waa-ping-") as name:
        work = Path(name)
        output = args.output or work / "logs"
        output.mkdir(mode=0o700)
        (work / "dev/bus/usb/001").mkdir(parents=True)
        cc = args.cross + "gcc"
        flags = [cc, "-std=gnu99", "-Wall", "-Wextra", "-Werror", "-O1"]
        subprocess.run(flags + ["-shared", "-fPIC", str(TESTS / "receiver/host_stubs.c"),
                                "-o", str(work / "host_stubs.so")], check=True)
        subprocess.run(flags + ["-shared", "-fPIC", str(TESTS / "vwin/vplayer_stub.c"),
                                "-o", str(work / "vplayer_stub.so")], check=True)
        lib = args.stock / "usr/lib"
        subprocess.run(flags + [str(TESTS / "receiver/client.c"), "-o", str(work / "receiver_client"), f"-L{lib}",
                                "-Wl,--no-as-needed", "-laap_interface", "-ldl", "-lm",
                                str(args.stock / "lib/libpthread.so.0"), "-lrt",
                                f"-Wl,-rpath-link,{lib}:{args.stock}/lib"], check=True)
        subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work}", f"CROSS_COMPILE={args.cross}"], check=True)
        create_pki(work, args.stock / "etc/aap_system_attributes.xml")

        def burst(phone, log, out):
            end, held, t0 = held_burst(phone, log, 4.2)
            out["burst"] = (None if end is None else end - t0, held)

        def secs(t):
            return "none" if t is None else f"{t:.2f} s"

        if "U1" in cases:
            got = session(args, work, output, "U1", False, burst)
            after, held = got["burst"]
            check("U1", after is not None and held == 5 and got["state"] is None,
                  f"answers held 4.2 s: {PING_END} {secs(after)} after the first held request, {held} held; "
                  f"state {got['state']!r}")
        if "U2" in cases:
            def late(phone, log, out):
                end, sent = late_one(phone, log, 3.5)
                out["late"] = None if end is not None else ended(log, sent + 2)
                out["after"] = None if out["late"] is None else out["late"] - sent
            got = session(args, work, output, "U2", False, late)
            check("U2", got["after"] is not None and got["after"] < 1.0,
                  f"one answer 3.5 s late: {PING_END} {secs(got['after'])} after it was sent")
        if "P" in cases:
            def steps(phone, log, out):
                end, held, _ = held_burst(phone, log, 4.2)
                out["P1"] = (end or ended(log, time.monotonic() + 2), held)
                if out["P1"][0] is not None:
                    return
                end, sent = late_one(phone, log, 3.5)
                out["P2"] = end or ended(log, sent + 2)
                if out["P2"] is not None:
                    return
                start = wait_ping(phone, len(phone.pings))
                phone.hold = EVERY
                first = wait_ping(phone, start + 1)
                t0 = phone.pings[first][0]
                end = None
                while end is None and time.monotonic() < t0 + 14:
                    phone.send(0, 0x000b, pb((1, int(time.time() * 1e6))))  # the phone's own PingRequest
                    end = ended(log, min(time.monotonic() + 1, t0 + 14))
                out["P3"] = (None if end is None else end - t0, len(phone.held))
            got = session(args, work, output, "P", True, steps)
            check("P state", (got["state"] or "").split()[:2] == ["timeout=10000", "recv=14000"], f"{got['state']!r}")
            end, held = got["P1"]
            check("P1", end is None and held >= 6, f"answers held 4.2 s ({held} requests), then sent at once: "
                  f"{'no end within 2 s' if end is None else 'ended'}")
            if "P2" in got:
                check("P2", got["P2"] is None,
                      f"one answer 3.5 s late: {'no end within 2 s' if got['P2'] is None else 'ended'}")
            if "P3" in got:
                after, held = got["P3"]
                check("P3", after is not None and 9.8 <= after <= 11.5 and held == 15,
                      f"no answer, the phone's own ping each second: {PING_END} {secs(after)} after the first "
                      f"unanswered request (want 9.8..11.5), {held} unanswered (want 15)")
        def quiet(phone, log):
            """the phone answers nothing and sends nothing from the next request on; returns the moment of its last
            message (the answer to the request before)"""
            wait_ping(phone, len(phone.pings))
            phone.hold = EVERY
            time.sleep(0.1)  # the answer to that request is out
            return phone.sent

        def detail(log):
            text = log.read_text(errors="replace")
            return [e[-5:] for e in (PING_END, READ_END) if e in text]

        if "Q" in cases:
            def stall(phone, log, out):
                last = quiet(phone, log)
                end = ended(log, last + 6, ANY_END)
                phone.hold = 0
                held = list(phone.held)
                phone.held.clear()
                if end is None:
                    for body in held:
                        phone.send(0, 0x000c, body)
                    end = ended(log, time.monotonic() + 2, ANY_END)
                out["Q1"] = (None if end is None else end - last, len(held), detail(log))
                if end is not None:
                    return
                last = quiet(phone, log)
                first = len(phone.pings)
                wait_ping(phone, first)
                t0 = phone.pings[first][0]
                end = ended(log, last + 16, ANY_END)
                out["Q2"] = (None if end is None else end - t0, None if end is None else end - last,
                             len(phone.held), detail(log))
            got = session(args, work, output, "Q", True, stall)
            check("Q state", (got["state"] or "").split()[:2] == ["timeout=10000", "recv=14000"], f"{got['state']!r}")
            after, held, ends = got["Q1"]
            check("Q1", after is None and held >= 7,
                  f"nothing from the phone for 6 s ({held} requests held), then the held answers: "
                  f"{'no end within 2 s' if after is None else f'ended {ends} {secs(after)} after its last message'}")
            if "Q2" in got:
                after, quiet_for, held, ends = got["Q2"]
                check("Q2", after is not None and 9.8 <= after <= 11.5 and quiet_for < 14 and ends == ["0x10f"],
                      f"then nothing for good: ended {ends} {secs(after)} after the first unanswered request (want "
                      f"0x10f, the ping check, 9.8..11.5), {secs(quiet_for)} after the phone's last message (want "
                      f"< 14, before the receive timeout), {held} unanswered")
            recv = re.search(r"\brecv=(\d+)\b", got["state"] or "")
            check("Q margin", recv is not None and 11.5 + 0.7 + 1.0 <= int(recv[1]) / 1000,
                  f"receive timeout {recv[1] if recv else None} ms: the ping check's latest end here (11.5 s after the "
                  f"first unanswered request, up to 0.7 s after the last message) plus 1 s must come before it")
        if "R" in cases:
            copy = other_build("recv-other-build", RECV_LITERAL_AT, 5000, 5001)

            def silent(phone, log, out):
                last = quiet(phone, log)
                end = ended(log, last + 8, ANY_END)
                out["R"] = (None if end is None else end - last, len(phone.held), detail(log))
            got = session(args, work, output, "R", True, silent, binary=copy)
            after, held, ends = got["R"]
            check("R", after is not None and 4.8 <= after <= 6.0 and ends == ["0x118"]
                  and (got["state"] or "").split()[:2] == ["timeout=10000", "recv=mismatch"],
                  f"literal 5000 -> 5001, nothing from the phone: ended {ends} {secs(after)} after its last message "
                  f"(want 0x118, the stock receive timeout, 4.8..6.0), {held} unanswered; state {got['state']!r}")
        if "M" in cases:
            copy = other_build("other-build", LITERAL_AT, 3000, 3001)
            got = session(args, work, output, "M", True, burst, binary=copy)
            after, held = got["burst"]
            check("M", after is not None and held == 5
                  and (got["state"] or "").split()[:3] == ["mismatch", "at=0x3c6b4", "recv=14000"],
                  f"literal 3000 -> 3001, answers held 4.2 s: {PING_END} {secs(after)} after the first held "
                  f"request, {held} held; state {got['state']!r}")
    if failures:
        print(f"PING FAIL {' '.join(failures)}")
        return 1
    print("PING PASS")
    return 0


if __name__ == "__main__":
    def terminate(signum, _frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, terminate)
    sys.exit(main())
