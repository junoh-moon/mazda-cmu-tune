#!/usr/bin/env python3
"""Fake Android Auto phone for the WPP head-unit tests (WPP_SPEC.md).

Its protobuf/WPP codec is written from scratch here and shares no code or tables with the C side,
so it is an independent cross-check of the C encoder and decoder.

  fake_phone.py vectors
      Prints golden frames ("name hex") encoded by this codec; the Makefile diffs them against the
      same frames from the C encoder (tests/wpp/vectors.c).
  fake_phone.py e2e --scenario NAME [--] DEMO_CMD...
      Opens a PTY pair, runs DEMO_CMD --pty <slave> ..., plays the phone side on the master and
      asserts the phone's timeouts (spec §3.1: first frame within 12 s; InfoResponse within 3 s;
      StartResponse within 3 s). Exit 0 = pass. The 12 s are measured from the demo's own
      CLOCK_MONOTONIC connection time (its "connected ... t_mono_ms=" line; Python's
      time.monotonic() is the same clock), and late-AP scenarios make the AP ready explicitly
      ("ap-up" on the demo's stdin), so the result does not depend on scheduling.
"""
import os
import queue
import threading
import re
import select
import shlex
import subprocess
import sys
import time

# ---- timeouts the phone enforces (spec §3.1, §3.3); seconds ----
FIRST_MESSAGE_TIMEOUT = 12.0      # wpp_first_message_timeout_ms
INFO_RESPONSE_TIMEOUT = 3.0       # wifi_info_response_timeout_millis
START_RESPONSE_TIMEOUT = 3.0      # wifi_start_response_timeout
PING_RESPONSE_TIMEOUT = 1.0       # pings every 1 s (spec §3.1 step 2)
STARTUP_TIMEOUT = 20.0            # test harness only: process start (qemu) until "connected"
MAX_LEN = 1024

AP = dict(ssid='MZD-AA', key='pa ss word~1', bssid='02:1a:11:0d:0a:03',
          ip='192.168.53.1', port=5288)

# ---------------- codec (independent implementation) ----------------


def uvarint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def pb(fields):
    """fields: list of (number, value); int -> varint (negative: 64-bit two's complement),
    str/bytes -> length-delimited, list -> nested message, ('f32', int) -> fixed32."""
    out = bytearray()
    for num, val in fields:
        if isinstance(val, bool):
            raise TypeError('bool')
        if isinstance(val, int):
            out += uvarint(num << 3) + uvarint(val & 0xFFFFFFFFFFFFFFFF)
        elif isinstance(val, tuple) and val[0] == 'f32':
            out += uvarint((num << 3) | 5) + (val[1] & 0xFFFFFFFF).to_bytes(4, 'little')
        else:
            if isinstance(val, str):
                val = val.encode('latin-1')
            elif isinstance(val, list):
                val = pb(val)
            out += uvarint((num << 3) | 2) + uvarint(len(val)) + bytes(val)
    return bytes(out)


def frame(mtype, payload=b''):
    assert len(payload) <= 0xFFFF
    return len(payload).to_bytes(2, 'big') + mtype.to_bytes(2, 'big') + payload


def parse_pb(data):
    """Returns {field: [values]}; varints as unsigned ints, LEN as bytes. Raises on malformed data."""
    fields = {}
    i = 0

    def rv():
        nonlocal i
        shift = val = 0
        while True:
            if i >= len(data) or shift > 63:
                raise ValueError('bad varint')
            b = data[i]
            i += 1
            val |= (b & 0x7F) << shift
            shift += 7
            if not b & 0x80:
                return val
    while i < len(data):
        key = rv()
        num, wt = key >> 3, key & 7
        if num == 0:
            raise ValueError('field 0')
        if wt == 0:
            v = rv()
        elif wt == 2:
            n = rv()
            if i + n > len(data):
                raise ValueError('short LEN')
            v = data[i:i + n]
            i += n
        elif wt in (1, 5):
            n = 8 if wt == 1 else 4
            if i + n > len(data):
                raise ValueError('short fixed')
            v = data[i:i + n]
            i += n
        else:
            raise ValueError('wire type %d not expected from the head unit' % wt)
        fields.setdefault(num, []).append((wt, v))
    return fields


def s32(v):
    v &= 0xFFFFFFFF
    return v - (1 << 32) if v & 0x80000000 else v


def s64(v):
    return v - (1 << 64) if v & (1 << 63) else v


def one(fields, num, wt):
    vals = [v for w, v in fields.get(num, []) if w == wt]
    return vals[-1] if vals else None


TYPE_NAMES = {1: 'StartRequest', 2: 'InfoRequest', 3: 'InfoResponse', 4: 'VersionRequest',
              5: 'VersionResponse', 6: 'ConnectStatus', 7: 'StartResponse', 8: 'PingRequest',
              9: 'PingResponse', 10: 'ConnectionRejection', 11: 'SetupInfo'}

# ---------------- golden vectors ----------------


def vectors():
    v = []
    v.append(('start_request', frame(1, pb([(1, '192.168.53.1'), (2, 5288)]))))
    v.append(('info_response', frame(3, pb([(1, 'MZD'), (2, 'password1'), (3, '02:00:00:00:00:01'),
                                            (4, 8), (5, 0)]))))
    v.append(('start_response_m6', frame(7, pb([(3, -6)]))))
    v.append(('start_response_ok', frame(7, pb([(1, '192.168.53.1'), (2, 5288), (3, 0)]))))
    v.append(('ping_response_300', frame(9, pb([(1, 300)]))))
    v.append(('ping_response_big', frame(9, pb([(1, 1700000000123)]))))
    v.append(('ping_response_neg', frame(9, pb([(1, -1)]))))
    v.append(('ping_request_big', frame(8, pb([(1, 1700000000123)]))))
    v.append(('version_request_1_7', frame(4, pb([(1, 1), (2, 7), (4, 2437)]))))
    v.append(('version_request_full', frame(4, pb([(1, 1), (2, 7), (3, 2), (4, 2412), (4, 5180),
                                                   (5, [(1, 'Mazda'), (6, 'CMU [AAR]')])]))))
    v.append(('info_request', frame(2)))
    v.append(('connect_status_m11', frame(6, pb([(1, -11)]))))
    v.append(('version_response', frame(5, pb([(1, 1), (2, 7), (4, -8), (5, 0)]))))
    for name, b in v:
        print(name, b.hex())


# ---------------- PTY phone ----------------

class Fail(Exception):
    pass


class ReceiveTimeout(Fail):
    pass


def check(cond, msg):
    if not cond:
        raise Fail(msg)


class Link:
    def __init__(self, fd):
        self.fd = fd
        self.buf = b''
        self.received = []  # every frame type seen, in order
        self.last_sent = b""
        self.last_received_size = 0

    def send(self, data, bytewise=False):
        if bytewise:
            for i in range(len(data)):
                os.write(self.fd, data[i:i + 1])
        else:
            os.write(self.fd, data)
        self.last_sent = data[:4]

    def pop_frame(self):
        if len(self.buf) < 4:
            return None
        n = int.from_bytes(self.buf[:2], 'big')
        t = int.from_bytes(self.buf[2:4], 'big')
        check(n <= MAX_LEN, 'oversized HU frame')
        if len(self.buf) < 4 + n:
            return None
        p, self.buf = self.buf[4:4 + n], self.buf[4 + n:]
        self.received.append(t)
        self.last_received_size = n
        return t, p

    def recv(self, timeout, what):
        """Next complete frame within the caller's deadline."""
        deadline = time.monotonic() + timeout
        while True:
            message = self.pop_frame()
            if message is not None:
                check(message[0] not in (4, 10, 11), 'unexpected HU type %s' % message[0])
                return message
            left = deadline - time.monotonic()
            if left <= 0:
                raise ReceiveTimeout('timeout waiting for %s (%.1f s)' % (what, timeout))
            r, _, _ = select.select([self.fd], [], [], left)
            if r:
                try:
                    data = os.read(self.fd, 4096)
                except OSError as e:
                    raise Fail('link read failed while waiting for %s: %s' % (what, e))
                check(data, 'link closed while waiting for %s' % what)
                self.buf += data

    def expect(self, mtype, timeout, what=None):
        t, p = self.recv(timeout, what or TYPE_NAMES[mtype])
        check(t == mtype, 'expected %s, got type %d %s' % (TYPE_NAMES[mtype], t, p.hex()))
        return parse_pb(p)

    def wait_closed(self, timeout):
        """The head unit closes its end: the master then reads EOF or EIO."""
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            check(left > 0, 'head unit did not close the link within %.1f s' % timeout)
            r, _, _ = select.select([self.fd], [], [], left)
            if r:
                try:
                    if not os.read(self.fd, 4096):
                        return
                except OSError:
                    return

    def quiet(self, seconds):
        r, _, _ = select.select([self.fd], [], [], seconds)
        check(not r and not self.buf, 'unexpected output from the head unit')


class AppPhone:
    """RFCOMM reader with the app's dispatch deadline, independent of the test driver."""
    def __init__(self, dial, first_timeout=FIRST_MESSAGE_TIMEOUT, connected_at=None):
        self.dial = dial
        self.timeout = first_timeout
        self.dials = []
        self.messages = queue.Queue()
        self.lock = threading.Lock()
        self.redial(connected_at)
        self.stop_read, self.stop_write = os.pipe()
        self.reader = threading.Thread(target=self._run)
        self.reader.start()

    def redial(self, connected_at=None):
        self.dials.append(time.monotonic() if connected_at is None else connected_at)
        self.link = Link(self.dial())
        self.deadline = self.dials[-1] + self.timeout

    def _run(self):
        try:
            while True:
                timeout = None if self.deadline is None else max(0, self.deadline - time.monotonic())
                ready = select.select([self.stop_read, self.link.fd], [], [], timeout)[0]
                if self.stop_read in ready:
                    return
                if self.deadline is not None and time.monotonic() >= self.deadline:
                    with self.lock:
                        os.close(self.link.fd)
                        self.link.fd = -1
                        self.redial()
                    continue
                data = os.read(self.link.fd, 4096)
                check(data, 'RFCOMM closed')
                self.link.buf += data
                while (message := self.link.pop_frame()) is not None:
                    if message[0] in TYPE_NAMES:
                        self.deadline = None
                        self.messages.put(message)
        except Exception as exc:
            self.messages.put(exc)

    def close(self):
        if self.stop_write >= 0:
            os.write(self.stop_write, b'x')
            self.reader.join()
            if self.link.fd >= 0:
                os.close(self.link.fd)
            os.close(self.stop_read)
            os.close(self.stop_write)
            self.stop_write = -1

    def recv(self, seconds, what):
        try:
            message = self.messages.get(timeout=seconds)
        except queue.Empty:
            return None
        if isinstance(message, Exception):
            raise Fail('reading ' + what) from message
        return message

    def expect(self, mtype, timeout, what=None):
        message = self.recv(timeout, what or TYPE_NAMES[mtype])
        check(message is not None and message[0] == mtype, 'expected ' + TYPE_NAMES[mtype])
        return parse_pb(message[1])

    def send(self, data):
        with self.lock:
            self.link.send(data)

    def quiet(self, seconds):
        check(self.recv(seconds, 'quiet interval') is None, 'unexpected HU frame')


def app_timer_scenario(name):
    import tty
    slaves = []
    def dial():
        master, slave = os.openpty()
        tty.setraw(slave)
        slaves.append(slave)
        return master

    interval = 0.12
    actor = AppPhone(dial, interval)
    try:
        if name == 'no-hold-redial':
            # Neither an unknown complete frame nor a partial known frame cancels the timer.
            os.write(slaves[0], frame(42) + frame(9)[:3])
            time.sleep(interval * 1.5)  # harness is busy while the phone timer fires
            check(len(actor.dials) == 2, 'missing immediate re-dial')
            check(interval <= actor.dials[1] - actor.dials[0] < interval * 1.5, 're-dial interval')
            poller = select.poll()
            poller.register(slaves[0], select.POLLHUP)
            check(bool(poller.poll(0)), 'old PTY still open')
            os.write(slaves[1], frame(9))
            actor.expect(9, interval)
        else:
            os.write(slaves[0], frame(9))
            actor.expect(9, interval)
            actor.quiet(interval * 5)
            check(len(actor.dials) == 1, 'held phone re-dialed')
            if name == 'hold-late-offer':
                os.write(slaves[0], frame(1, pb([(1, AP['ip']), (2, AP['port'])])))
                check_start_request(actor.expect(1, interval), AP)
        print('PASS e2e %s [app] (%d dial(s))' % (name, len(actor.dials)))
        return 0
    finally:
        actor.close()
        for slave in slaves:
            os.close(slave)


def check_start_request(f, ap):
    ip = one(f, 1, 2)
    check(ip is not None and ip.decode() == ap['ip'], 'StartRequest ip %r' % ip)
    check(re.fullmatch(r'(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})', ip.decode()), 'ip not dotted IPv4')
    check(one(f, 2, 0) == ap['port'], 'StartRequest port %r' % one(f, 2, 0))
    check(3 not in f, 'StartRequest reason should be omitted (spec §2.2)')


def check_info_response(f, ap):
    check(one(f, 1, 2) == ap['ssid'].encode('latin-1'), 'ssid %r' % one(f, 1, 2))
    check(one(f, 2, 2) == ap['key'].encode('latin-1'), 'key %r' % one(f, 2, 2))
    bssid = one(f, 3, 2).decode()
    check(re.fullmatch(r'([0-9a-f]{2}:){5}[0-9a-f]{2}', bssid), 'bssid %r' % bssid)
    check(bssid not in ('00:00:00:00:00:00', 'ff:ff:ff:ff:ff:ff') and bssid == ap['bssid'], 'bssid value %r' % bssid)
    check(s32(one(f, 4, 0)) == 8, 'security_mode must be WPA2_PERSONAL (8)')
    check(one(f, 5, 0) == 0, 'access_point_type must be STATIC (0)')


def first_frame(link, t_connect):
    while True:
        message = link.recv(max(0, t_connect + FIRST_MESSAGE_TIMEOUT - time.monotonic()), 'the first known WPP frame')
        check(message is not None, 'phone first-frame timer expired')
        t, p = message
        if t in TYPE_NAMES:
            break
    dt = time.monotonic() - t_connect
    check(dt < FIRST_MESSAGE_TIMEOUT, 'first frame after %.2f s' % dt)
    return t, p, dt


def handshake(link, ap):
    """What the app does after a head-unit StartRequest in a cold legacy exchange (spec rev 2 §3.1,
    D5): InfoRequest, then StartResponse{0}; no pings, no phone StartRequest. ConnectStatus follows
    once the phone has joined the AP (sent by the caller)."""
    link.send(frame(2) + frame(7, pb([(3, 0)])))
    check_info_response(link.expect(3, INFO_RESPONSE_TIMEOUT), ap)


def handshake_reordered(link, ap):
    """Tolerance only: StartResponse before InfoRequest in one write (a field trace shows this order),
    unknown fields, a duplicate of both, the InfoRequest byte by byte."""
    sresp = frame(7, pb([(3, 0), (9, 'future field'), (12, ('f32', 7))]))
    link.send(sresp + frame(2))
    check_info_response(link.expect(3, INFO_RESPONSE_TIMEOUT), ap)
    link.send(sresp)
    link.send(frame(2), bytewise=True)
    check_info_response(link.expect(3, INFO_RESPONSE_TIMEOUT), ap)


def ping(link, ts, bytewise=False):
    link.send(frame(8, pb([(1, ts)])), bytewise)
    f = link.expect(9, PING_RESPONSE_TIMEOUT)
    check(s64(one(f, 1, 0)) == ts, 'ping echo %r != %r' % (one(f, 1, 0), ts))


def phone_start(link, ap, want_status):
    link.send(frame(1))
    f = link.expect(7, START_RESPONSE_TIMEOUT)
    check(s32(one(f, 3, 0)) == want_status, 'StartResponse status %r' % one(f, 3, 0))
    if want_status == 0:
        check(one(f, 1, 2) == ap['ip'].encode() and one(f, 2, 0) == ap['port'], 'StartResponse ip/port')
    else:
        check(1 not in f and 2 not in f, 'StartResponse -6 must not carry ip/port')


# ---- scenarios that model the app (Gearhead 17.9, spec rev 2) ----

def scenario_legacy(link, t_connect, ap, ctl):
    """Cold legacy exchange: StartRequest, InfoRequest, StartResponse, credentials, ConnectStatus."""
    t, p, dt = first_frame(link, t_connect)
    check(t == 1, 'first frame must be StartRequest, got %d' % t)
    check_start_request(parse_pb(p), ap)
    handshake(link, ap)
    link.send(frame(6, pb([(1, 0)])))               # ConnectStatus: phone joined the AP
    link.quiet(0.2)                                 # RFCOMM stays open; nothing more from the HU
    return dt, ['START_SENT', 'CREDENTIALS_SENT msg=InfoResponse(3) value=1',
                'PHONE_STATUS msg=StartResponse(7) value=0', 'PHONE_STATUS msg=ConnectStatus(6) value=0',
                'DISCONNECTED']


def scenario_late_ap(link, t_connect, ap, ctl):
    link.quiet(0.3)                                 # AP down: nothing legal to send
    ctl('ap-up')
    t, p, dt = first_frame(link, t_connect)
    check(t == 1, 'first frame must be StartRequest, got %d' % t)
    check_start_request(parse_pb(p), ap)
    handshake(link, ap)
    return dt, ['WAITING_FOR_AP', 'START_SENT', 'DISCONNECTED']


def scenario_reoffer(link, t_connect, ap, ctl):
    """The session ended (user left AA) but RFCOMM stayed open; the head unit re-offers with a fresh
    StartRequest and the phone answers again (spec rev 2 §6, §9c)."""
    dt = scenario_legacy(link, t_connect, ap, ctl)[0]
    ctl('offer')
    check_start_request(link.expect(1, FIRST_MESSAGE_TIMEOUT, 'the re-offered StartRequest'), ap)
    handshake(link, ap)
    link.send(frame(6, pb([(1, 0)])))
    link.quiet(0.2)
    return dt, ['START_SENT', 'CREDENTIALS_SENT msg=InfoResponse(3) value=2', 'DISCONNECTED']


# ---- tolerance scenarios: behaviour the app does not show in a cold exchange; they only stress the HU ----

def scenario_tolerate_reordered(link, t_connect, ap, ctl):
    t, p, dt = first_frame(link, t_connect)
    check_start_request(parse_pb(p), ap)
    handshake_reordered(link, ap)
    return dt, ['CREDENTIALS_SENT msg=InfoResponse(3) value=2', 'PHONE_STATUS msg=StartResponse(7) value=0']


def scenario_tolerate_pings(link, t_connect, ap, ctl):
    t, p, dt = first_frame(link, t_connect)
    check_start_request(parse_pb(p), ap)
    ping(link, 0x0d0a1113)                          # raw mode: CR, LF, DC1, DC3 inside the frame
    handshake(link, ap)
    ping(link, -5, bytewise=True)
    return dt, ['CREDENTIALS_SENT msg=InfoResponse(3) value=1']


def scenario_tolerate_phone_start(link, t_connect, ap, ctl):
    t, p, dt = first_frame(link, t_connect)
    check_start_request(parse_pb(p), ap)
    handshake(link, ap)
    link.send(frame(42, b'\x08\x01\x7d\x01\x02\x03\x04'))  # unknown type: ignored
    phone_start(link, ap, 0)
    return dt, ['PHONE_REQUESTED_START msg=StartRequest(1) value=0', 'UNKNOWN_MESSAGE msg=?(42)']


def scenario_tolerate_phone_start_ap_down(link, t_connect, ap, ctl):
    phone_start(link, ap, -6)                       # before the AP is up: -6, no ip/port
    link.quiet(0.1)
    ctl('ap-up')
    t, p, dt = first_frame(link, t_connect)
    check(t == 1, 'first frame after the AP must be StartRequest, got %d' % t)
    handshake(link, ap)
    return dt, ['WAITING_FOR_AP', 'PHONE_REQUESTED_START msg=StartRequest(1) value=-6', 'START_SENT']


def scenario_tolerate_version_response(link, t_connect, ap, ctl):
    t, p, dt = first_frame(link, t_connect)
    check_start_request(parse_pb(p), ap)
    # unsolicited VersionResponse -8 (as after a 2.4 GHz channel list): logged, link and flow kept
    link.send(frame(5, pb([(1, 1), (2, 7), (3, 'R58M12345'), (4, -8), (6, [(1, 'id')])])))
    handshake(link, ap)
    return dt, ['PHONE_STATUS msg=VersionResponse(5) value=-8', 'CREDENTIALS_SENT msg=InfoResponse(3) value=1']


def scenario_probe(link, t_connect, ap, ctl):
    return 0.0, ['DISCONNECTED']                    # connect and close at once, no data read or sent


def scenario_oversize(link, t_connect, ap, ctl):
    first_frame(link, t_connect)
    link.send(b'\x04\x01\x00\x02')                  # len 1025
    link.wait_closed(3.0)                            # fatal: the head unit drops the link
    return 0.0, ['PROTOCOL_ERROR value=1', 'START_SENT']


# name: (function, demo options, demo exit code, kind); kind 'app' = models the app, 'tolerance' = stress only
SCENARIOS = {
    'legacy': (scenario_legacy, [], 0, 'app'),
    'late-ap': (scenario_late_ap, ['--ap-on-stdin'], 0, 'app'),
    'reoffer': (scenario_reoffer, ['--offer-on-stdin'], 0, 'app'),
    'probe': (scenario_probe, [], 0, 'app'),
    'tolerate-reordered': (scenario_tolerate_reordered, [], 0, 'tolerance'),
    'tolerate-pings': (scenario_tolerate_pings, [], 0, 'tolerance'),
    'tolerate-phone-start': (scenario_tolerate_phone_start, [], 0, 'tolerance'),
    'tolerate-phone-start-ap-down': (scenario_tolerate_phone_start_ap_down, ['--ap-on-stdin'], 0, 'tolerance'),
    'tolerate-version-response': (scenario_tolerate_version_response, [], 0, 'tolerance'),
    'oversize': (scenario_oversize, [], 2, 'tolerance'),
}


def read_line(fd, timeout):
    deadline = time.monotonic() + timeout
    line = b''
    while not line.endswith(b'\n'):
        left = deadline - time.monotonic()
        if left <= 0:
            raise Fail('demo did not start within %.0f s' % timeout)
        r, _, _ = select.select([fd], [], [], left)
        if r:
            c = os.read(fd, 1)
            if not c:
                raise Fail('demo exited before connecting')
            line += c
    return line.decode()


def e2e(name, cmd):
    fn, extra, want_rc, kind = SCENARIOS[name]
    ap = dict(AP)
    master, slave = os.openpty()  # left cooked on purpose: the demo must make it raw
    path = os.ttyname(slave)
    argv = cmd + ['--pty', path, '--ssid', ap['ssid'], '--key', ap['key'], '--bssid', ap['bssid'].upper(),
                  '--ip', ap['ip'], '--port', str(ap['port']), '--max-ms', '30000'] + extra
    proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def ctl(cmd):
        proc.stdin.write(cmd.encode() + b'\n')
        proc.stdin.flush()

    actor = None
    redial_slaves = []
    def dial():
        nonlocal master
        if master >= 0:
            fd, master = master, -1
            return fd
        # The single-link demo has no HU on the re-dial. Such a re-dial
        # fails the scenario even if its original exchange later completes.
        fd, other = os.openpty()
        redial_slaves.append(other)
        return fd

    out = ''
    try:
        first = read_line(proc.stdout.fileno(), STARTUP_TIMEOUT)
        out += first
        m = re.match(r'connected .* t_mono_ms=(\d+)$', first.strip())
        check(m, 'demo said %r' % first)
        t_connect = int(m.group(1)) / 1000.0   # the demo's CLOCK_MONOTONIC = time.monotonic()
        check(t_connect <= time.monotonic(), 'demo clock is not this clock')
        os.close(slave)
        slave = -1
        if kind == 'app':
            actor = AppPhone(dial, connected_at=t_connect)
            dt, want = fn(actor, t_connect, ap, ctl)
            check(len(actor.dials) == 1, 'phone re-dialed during the demo exchange')
            actor.close()
        else:
            dt, want = fn(Link(master), t_connect, ap, ctl)
            os.close(master)
            master = -1
        rest, _ = proc.communicate(timeout=STARTUP_TIMEOUT)
        out += rest.decode(errors='replace')
        check(proc.returncode == want_rc, 'demo exit %r, want %d' % (proc.returncode, want_rc))
        for w in want:
            check(re.search(r'^event t=\d+ ' + re.escape(w) + r'(\s|$)', out, re.M), 'missing event line: %s' % w)
        check('FIRST_FRAME_LATE' not in out and 'IDLE_TIMEOUT' not in out, 'unexpected timeout event')
        print('PASS e2e %s [%s] (first frame %.0f ms)' % (name, kind, dt * 1000))
        return 0
    except (Fail, ValueError, subprocess.TimeoutExpired) as e:
        print('FAIL e2e %s: %s' % (name, e))
        print('--- demo output ---\n' + out)
        return 1
    finally:
        if actor is not None:
            actor.close()
        for fd in (master, slave, *redial_slaves):
            if fd >= 0:
                os.close(fd)
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def main():
    a = sys.argv[1:]
    if a[:1] == ['vectors']:
        vectors()
        return 0
    if a[:1] == ['e2e'] and len(a) >= 3 and a[1] == '--scenario':
        timers = ['hold-late-offer', 'hold-long-quiet', 'no-hold-redial']
        names = list(SCENARIOS) + timers if a[2] == 'all' else [a[2]]
        cmd = a[3:]
        if cmd[:1] == ['--']:
            cmd = cmd[1:]
        if len(cmd) == 1:
            cmd = shlex.split(cmd[0])
        rc = 0
        for n in names:
            rc |= app_timer_scenario(n) if n in timers else e2e(n, cmd)
        print('e2e: %d scenarios, %s' % (len(names), 'all passed' if rc == 0 else 'FAILED'))
        return rc
    print(__doc__)
    return 2


if __name__ == '__main__':
    sys.exit(main())
