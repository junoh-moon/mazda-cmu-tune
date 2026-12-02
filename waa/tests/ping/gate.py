"""ping gate: the ping and receive timeout patches (waa/aacfix/ping.c, built into libwaa-aacfix.so by its Makefile) in the STOCK
aap_service (NA 74.00.324A) under qemu-user, with a fixture phone over TLS (waa/tests/receiver: the ARM client, the
host stubs, the fixture identities; waa/tests/blm/phone.py: the phone, which answers PingRequests unless told to hold
them; waa/tests/vwin/gate.py: the command line, the environment and the mode directory of a start).

The stock receiver sends a PingRequest every 700 ms from service discovery on and ends the session with status
detail 0x10f when timeout/700+1 requests are unanswered or when one answer is older than the timeout (3000 ms stock;
10000 ms patched). Its Wi-Fi transport also ends the session (detail 0x118) when nothing at all arrives for 5 s (the
socket's receive timeout, WiFiAccessory::prepare_device; 14000 ms patched, a backstop behind the ping check). The end
is read from the ARM client's status callback (`status 0x300 detail <..>`).

  U1  no preload, answers held until the end: ends 0x10f after 5 unanswered requests, before 4.2 s
  U2  no preload, one answer sent 3.5 s late (all others at once): ends 0x10f when that answer arrives
  P   preload: state "timeout=10000 recv=14000"; then on ONE session, in order
      P1  hold all answers 4.2 s and release them: the session continues (no end 2 s after the answers)
      P2  as U2: the session continues
      P3  no answer from then on, while the phone keeps the link busy (its own PingRequest on each receiver ping): ends 0x10f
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
import operator
import select
import re
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
TESTS = HERE.parent
sys.path[:0] = [str(TESTS / "receiver"), str(TESTS / "blm")]
sys.path.append(str(TESTS.parent / "ap/tests"))
from physical_timing import STALL_SECONDS, physical_attempts  # noqa: E402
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
EVERY = 10 ** 6                # hold: every next request


class Fail(Exception):
    pass


class PingPhone(Phone):
    """After the terminal callback, drain requests already sent on loopback."""
    def __init__(self, peer, tls, incoming, outgoing, wake):
        self.wake = wake
        self.keep_busy = False
        self.keepalives = 0
        super().__init__(peer, tls, incoming, outgoing)

    def recv(self):
        ready, _, _ = select.select([self.sock, self.wake[0]], [], [], STALL_SECONDS)
        if self.sock in ready:
            message = super().recv()
            if self.keep_busy and message[:2] == (0, 0x000b):
                self.send(0, 0x000b, pb((1, int(time.time() * 1e6))))
                self.keepalives += 1
            return message
        if not ready:
            raise TimeoutError("phone reader stalled")
        raise EOFError("terminal callback and no pending frame")

    def drain(self):
        self.wake[1].sendall(b"!")  # reader drains socket frames before taking this wakeup
        self.t.join(STALL_SECONDS)
        if self.t.is_alive():
            raise Fail("phone reader stalled draining the terminal requests")


def state(work):
    p = work / "waa-aac/ping"
    return p.read_text() if p.exists() else None


def ended(client_log, until):
    """Status and CLOCK_MONOTONIC stamp at the ARM client callback."""
    while True:
        record = re.search(r"status 0x300 detail (0x[0-9a-f]+) mono=(\d+\.\d+)\n",
                           client_log.read_text(errors="replace"))
        if record:
            return record[1], float(record[2])
        if time.monotonic() >= until:
            return None
        time.sleep(0.02)


def hold(phone, count):
    """Arm immediately after an answered ping. Capture the *actual* first held request."""
    with phone.ping_changed:
        before = len(phone.pings)
        if not phone.ping_changed.wait_for(lambda: len(phone.pings) > before, STALL_SECONDS):
            raise Fail("no answered ping before hold")
        first = len(phone.pings)
        last_sent = phone.sent
        phone.hold = count
        if not phone.ping_changed.wait_for(lambda: len(phone.pings) > first, STALL_SECONDS):
            raise Fail("no held ping")
        first_at, held = phone.pings[first]
        if not held:
            raise Fail("first request after hold was answered")
        return last_sent, first_at


def release(phone):
    with phone.ping_changed:
        phone.hold = 0
        for body in phone.held:
            phone.send(0, 0x000c, body)
        count = len(phone.held)
        phone.held.clear()
        return count


def timed_answers(phone, count, seconds, *, quiet=False):
    # The reader keeps answering unheld pings while the stimulus thread
    # withholds and releases the selected answers. A late verdict observer
    # cannot extend the silence. Record delivery in case the sender itself
    # was stopped while the live stock receiver's timers kept running.
    last, first = hold(phone, count)
    due = (last if quiet else first) + seconds
    result = {}

    def deliver():
        time.sleep(max(0, due - time.monotonic()))
        with phone.ping_changed:
            result["held"] = len(phone.held)
            result["previous_answer"] = phone.sent
            result["begin"] = time.monotonic()
            try:
                release(phone)
            except OSError as error:
                result["error"] = error
            result["complete"] = time.monotonic()

    sender = threading.Thread(target=deliver)
    sender.start()
    sender.join(STALL_SECONDS)
    if sender.is_alive():
        raise Fail("answer sender stalled")
    if "held" not in result or not result["held"]:
        raise Fail("no answer held for timed delivery")
    return first, due, result


def terminal(phone, log, attempt, busy=False):
    phone.keep_busy = busy
    with attempt.watch() as watch:
        last, first = hold(phone, EVERY)
        end = ended(log, time.monotonic() + STALL_SECONDS)
    if not end:
        raise Fail("no terminal status at the ARM client")
    # The callback and the phone read different sockets. Count the complete
    # pending input, including requests queued before the callback ran.
    phone.drain()
    if busy and not phone.keepalives:
        raise Fail("no phone keepalive sent during the busy-link case")
    reasons = set(re.findall(r"status 0x300 detail (0x[0-9a-f]+)", log.read_text(errors="replace")))
    if reasons != {end[0]}:
        raise Fail(f"mixed terminal status details: {sorted(reasons)}")
    return end[0], end[1] - first, end[1] - last, len(phone.held), watch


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
            wake = [stack.enter_context(s) for s in socket.socketpair()]
            peer.settimeout(STALL_SECONDS)
            phone = PingPhone(peer, tls, incoming, outgoing, wake)
            try:
                steps(phone, client_log, out)
            finally:
                phone.stop = True
                phone.drain()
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
        subprocess.run(flags + ["-DWAA_PING_TEST", str(TESTS / "receiver/client.c"), "-o", str(work / "receiver_client"), f"-L{lib}",
                                "-Wl,--no-as-needed", "-laap_interface", "-ldl", "-lm",
                                str(args.stock / "lib/libpthread.so.0"), "-lrt",
                                f"-Wl,-rpath-link,{lib}:{args.stock}/lib"], check=True)
        subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work}", f"CROSS_COMPILE={args.cross}"], check=True)
        create_pki(work, args.stock / "etc/aap_system_attributes.xml")

        def run(name, preload, expected_state, phases, binary=None):
            def measure(attempt):
                next_phase = 0
                while next_phase < len(phases):
                    def steps(phone, log, out):
                        nonlocal next_phase
                        st = out["state"]
                        words = st.split()[:len(expected_state)] if st and expected_state else st
                        check(name + " state", words == expected_state, f"{st!r}")
                        if name == "Q":
                            recv = re.search(r"\brecv=(\d+)\b", st or "")
                            check("Q margin", recv is not None and 11.5 + 0.7 + 1 <= int(recv[1]) / 1000, f"{st!r}")
                        while next_phase < len(phases):
                            phase = phases[next_phase]
                            next_phase += 1
                            if phase(phone, log, attempt) is False:
                                break

                    label = name if attempt.number == 1 else f"{name}-{attempt.number}"
                    if next_phase:
                        label += f"-phase{next_phase + 1}"
                        print(f"{name}: starting a fresh session for phase {next_phase + 1}", flush=True)
                    session(args, work, output, label, preload, steps, binary)
            physical_attempts(measure)

        def bound(attempt, watch, label, value, low, high):
            attempt.score(label + " seconds", value, low, operator.ge, watch=watch)
            attempt.score(label + " seconds", value, high, operator.le, watch=watch)

        def stock_timeout(name):
            def withheld(phone, log, attempt):
                reason, elapsed, _, count, watch = terminal(phone, log, attempt)
                check(name, reason == "0x10f" and count == 5, f"end {reason}, {count} unanswered (want 5)")
                attempt.score(name + " seconds from first unanswered", elapsed, 4.2, operator.lt, watch=watch)
            return withheld

        def pulse(name, count, seconds, *, quiet=False, min_count=None):
            def withhold_then_answer(phone, log, attempt):
                with attempt.watch() as watch:
                    first, due, delivery = timed_answers(phone, count, seconds, quiet=quiet)
                    begin = delivery["begin"]
                    expect_end = name == "U2"
                    # U2 owes an end. Surviving pulses get the original 2 s
                    # follow-up. Socket failure needs its terminal diagnosis.
                    until = time.monotonic() + (STALL_SECONDS if expect_end or "error" in delivery else 2)
                    end = ended(log, until)
                if min_count is not None:
                    attempt.score(name + " requests in burst", delivery["held"], min_count, operator.ge, watch=watch)
                # The planned stimulus never reached this receiver. A stop
                # after 'due' can leave *healthy* firmware silent until its
                # own timeout, or make P2's answer older than the patched
                # ten-second limit. Grade the missed delivery as physical.
                # Later phases still run, starting a fresh receiver.
                if end and end[1] > due:
                    reason, stamp = end
                    ping_expired = reason == "0x10f" and stamp - first >= (3. if expect_end else 9.8)
                    recv_expired = (reason == "0x118" and
                                    stamp - delivery["previous_answer"] >= (5. if expect_end else 14.))
                    before_delivery = stamp < (begin if expect_end else delivery["complete"])
                    stale_reply = name == "P2" and reason == "0x10f" and begin - first >= 10.
                    if (ping_expired or recv_expired) and (before_delivery or stale_reply):
                        attempt.score(name + " delayed stimulus seconds", delivery["complete"] - due, 0.,
                                      operator.le, watch=watch, detail=f"end {reason} during late stimulus")
                        return False
                if "error" in delivery and not end:
                    raise Fail(f"{name} answer delivery: {delivery['error']}")
                if expect_end:
                    ok = end is not None and end[0] == "0x10f" and end[1] >= begin
                    check(name, ok, f"end {end}, late answer at {begin:.3f}")
                    if ok:
                        attempt.score("U2 seconds from late answer", end[1] - begin, 1., operator.lt, watch=watch)
                else:
                    check(name, end is None, f"{delivery['held']} held then replied, end {end}")
                return end is None
            return withhold_then_answer

        patched = ["timeout=10000", "recv=14000"]
        if "U1" in cases:
            run("U1", False, None, [stock_timeout("U1")])
        if "U2" in cases:
            run("U2", False, None, [pulse("U2", 1, 3.5)])
        if "P" in cases:
            def busy(phone, log, attempt):
                reason, elapsed, _, count, watch = terminal(phone, log, attempt, busy=True)
                check("P3", reason == "0x10f" and count == 15, f"end {reason}, {count} unanswered (want 15)")
                bound(attempt, watch, "P3 from first unanswered", elapsed, 9.8, 11.5)

            run("P", True, patched, [pulse("P1", EVERY, 4.2, min_count=6), pulse("P2", 1, 3.5), busy])
        if "Q" in cases:
            def silent(phone, log, attempt):
                reason, elapsed, quiet_for, count, watch = terminal(phone, log, attempt)
                check("Q2", reason == "0x10f", f"end {reason}, {count} unanswered")
                bound(attempt, watch, "Q2 from first unanswered", elapsed, 9.8, 11.5)
                attempt.score("Q2 seconds from last answer", quiet_for, 14., operator.lt, watch=watch)

            run("Q", True, patched, [pulse("Q1", EVERY, 6., quiet=True, min_count=7), silent])
        if "R" in cases:
            copy = other_build("recv-other-build", RECV_LITERAL_AT, 5000, 5001)

            def receive_timeout(phone, log, attempt):
                reason, _, quiet_for, count, watch = terminal(phone, log, attempt)
                check("R", reason == "0x118", f"end {reason}, {count} unanswered")
                bound(attempt, watch, "R from last answer", quiet_for, 4.8, 6.)

            run("R", True, ["timeout=10000", "recv=mismatch"], [receive_timeout], copy)
        if "M" in cases:
            copy = other_build("other-build", LITERAL_AT, 3000, 3001)
            run("M", True, ["mismatch", "at=0x3c6b4", "recv=14000"], [stock_timeout("M")], copy)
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
