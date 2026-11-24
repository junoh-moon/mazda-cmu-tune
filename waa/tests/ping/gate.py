"""ping gate: the ping timeout patch (waa/aacfix/ping.c, built into libwaa-aacfix.so by its Makefile) in the STOCK
aap_service (NA 74.00.324A) under qemu-user, with a fixture phone over TLS (waa/tests/receiver: the ARM client, the
host stubs, the fixture identities; waa/tests/blm/phone.py: the phone, which answers PingRequests unless told to hold
them; waa/tests/vwin/gate.py: the command line, the environment and the mode directory of a start).

The stock receiver sends a PingRequest every 700 ms from service discovery on and ends the session with status
detail 0x10f when timeout/700+1 requests are unanswered or when one answer is older than the timeout (3000 ms stock;
10000 ms patched). Its Wi-Fi transport also ends the session (detail 0x118) when nothing at all arrives for 5 s (the
socket's receive timeout, WiFiAccessory::prepare_device; not patched). The end is read from the ARM client's status
callback (`status 0x300 detail <..>`).

  U1  no preload, every answer held 4.2 s then all sent at once: ends 0x10f after 5 unanswered requests, before the
      4.2 s are over
  U2  no preload, one answer sent 3.5 s late (all others at once): ends 0x10f when that answer arrives
  P   preload: state "timeout=10000"; then on ONE session, in order
      P1  as U1: the session continues (no end 2 s after the answers)
      P2  as U2: the session continues
      P3  no answer from then on, while the phone keeps the link busy (its own PingRequest each second): ends 0x10f
          after 15 unanswered requests, 9.8..11.5 s after the first
  Q   preload: no answer and nothing else from the phone: ends 0x118 (the receive timeout, not the ping check),
      4.8..6.0 s after the phone's last message
  M   preload, aap_service copy whose timeout literal says 3001 instead of 3000 (another build): nothing patched,
      state "mismatch"; as U1: ends 0x10f after 5 unanswered requests
"""
import argparse
from contextlib import ExitStack
import importlib.util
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
PING_END, READ_END = "status 0x300 detail 0x10f", "status 0x300 detail 0x118"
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
    parser.add_argument("--cases", default="U1,U2,P,Q,M")
    args = parser.parse_args()
    args.stock = Path(args.stock).resolve()
    cases = args.cases.split(",")
    failures = []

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
            check("P state", (got["state"] or "").split()[:1] == ["timeout=10000"], f"{got['state']!r}")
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
        if "Q" in cases:
            def silent(phone, log, out):
                wait_ping(phone, len(phone.pings))
                phone.hold = EVERY
                time.sleep(0.1)  # the answer to that request is out
                last = phone.sent
                end = ended(log, last + 8, READ_END)
                out["Q"] = (None if end is None else end - last, len(phone.held),
                            PING_END in log.read_text(errors="replace"))
            got = session(args, work, output, "Q", True, silent)
            after, held, ping_end = got["Q"]
            check("Q", after is not None and 4.8 <= after <= 6.0 and not ping_end,
                  f"no answer and nothing else: {READ_END} {secs(after)} after the phone's last message (want "
                  f"4.8..6.0, the receive timeout), {held} unanswered, ping check ended it: {ping_end}; "
                  f"state {got['state']!r}")
        if "M" in cases:
            copy = work / "aap_service.other-build"
            data = bytearray((args.stock / "usr/bin/aap_service").read_bytes())
            if data[LITERAL_AT:LITERAL_AT + 4] != (3000).to_bytes(4, "little"):
                raise Fail("the stock aap_service does not hold the 3000 ms literal at 0x3c7e8")
            data[LITERAL_AT:LITERAL_AT + 4] = (3001).to_bytes(4, "little")
            copy.write_bytes(data)
            copy.chmod(0o755)
            got = session(args, work, output, "M", True, burst, binary=copy)
            after, held = got["burst"]
            check("M", after is not None and held == 5 and (got["state"] or "").split()[:1] == ["mismatch"],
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
