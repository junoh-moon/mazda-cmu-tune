"""Minimal phone-side AAP steps after service discovery (test only): open service channels, set up
the video sink, send the in-session Bluetooth pairing request. Framing as in waa/tests/receiver/peer.py:
[channel u8][flags u8][length u16 BE] + TLS record carrying [message id u16 BE][protobuf].
flags: 1 first | 2 last | 4 control message on a service channel | 8 encrypted."""
import queue
import struct
import threading
import time

from peer import read_exact


def varint(v):
    out = bytearray()
    while True:
        b = v & 0x7f
        v >>= 7
        out.append(b | (0x80 if v else 0))
        if not v:
            return bytes(out)


def pb(*fields):
    out = bytearray()
    for num, value in fields:
        if isinstance(value, int):
            out += varint(num << 3) + varint(value)
        else:
            out += varint(num << 3 | 2) + varint(len(value)) + value
    return bytes(out)


class Phone:
    """A reader thread answers the head unit's pings (as a phone does) and queues everything else.
    hold > 0 keeps that many next PingRequests unanswered (bodies in held, for the caller to answer or not);
    pings lists (monotonic time, held) of every PingRequest received; sent is the monotonic time of the last message
    sent (waa/tests/ping)."""

    def __init__(self, sock, tls, incoming, outgoing):
        self.sock, self.tls, self.incoming, self.outgoing = sock, tls, incoming, outgoing
        self.seen = []  # (channel, message id) received
        self.lock = threading.Lock()
        self.q = queue.Queue()
        self.stop = False
        self.ping_changed = threading.Condition()
        self.hold, self.held, self.pings, self.sent = 0, [], [], None
        self.t = threading.Thread(target=self._reader, daemon=True)
        self.t.start()

    def _reader(self):
        while not self.stop:
            try:
                c, m, body = self.recv()
            except Exception as e:  # socket closed or test over
                self.q.put(e)
                return
            if c == 0 and m == 0x000b:  # PingRequest -> PingResponse
                with self.ping_changed:
                    held = self.hold > 0
                    self.pings.append((time.monotonic(), held))
                    if held:
                        self.hold -= 1
                        self.held.append(body)
                    else:
                        self.send(0, 0x000c, body)
                    self.ping_changed.notify_all()
                continue
            self.q.put((c, m, body))

    def send(self, channel, msg_id, body, control=False):
        with self.lock:
            self.tls.write(struct.pack(">H", msg_id) + body)
            record = self.outgoing.read()
            flags = 8 | 3 | (4 if control else 0)
            self.sock.sendall(struct.pack(">BBH", channel, flags, len(record)) + record)
            self.sent = time.monotonic()

    def recv(self):
        channel, flags, length = struct.unpack(">BBH", read_exact(self.sock, 4))
        if flags & 3 != 3:
            raise ValueError(f"fragmented frame flags={flags:#x} on channel {channel}")
        body = read_exact(self.sock, length)
        if not flags & 8:
            return channel, struct.unpack(">H", body[:2])[0], body[2:]
        with self.lock:
            self.incoming.write(body)
            plain = self.tls.read()
        msg = struct.unpack(">H", plain[:2])[0]
        self.seen.append((channel, msg))
        return channel, msg, plain[2:]

    def expect(self, channel, msg_id, timeout=10):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                item = self.q.get(timeout=0.2)
            except queue.Empty:
                continue
            if isinstance(item, Exception):
                raise ValueError(f"phone link closed waiting for {msg_id:#x}: {item}")
            if item[:2] == (channel, msg_id):
                return item[2]
        raise ValueError(f"no message {msg_id:#x} on channel {channel}; saw {self.seen[-10:]}")

    def open_channel(self, channel):
        self.send(channel, 0x0007, pb((1, 0), (2, channel)), control=True)  # ChannelOpenRequest
        return self.expect(channel, 0x0008)                                     # ChannelOpenResponse

    def video_setup(self, channel, codec=3):
        self.send(channel, 0x8000, pb((1, codec)))   # media Setup (H.264 BP)
        return self.expect(channel, 0x8003)          # media Config

    def bt_pairing_request(self, channel, phone_mac, method=2):  # 2 = numeric comparison
        """Returns False when the phone model skips the request. Gearhead 17.9 (rph.java:1063-1077) bypasses only
        the INITIAL request of a session (flag not yet set), on a wireless connection with head unit minor >= 6 and
        a bonded car; any later request is sent."""
        import gateprofile
        initial = not getattr(self, "pairing_seen", False)
        self.pairing_seen = True
        if initial and gateprofile.phone_skips_pairing():
            print(f"PHONE skips the in-session pairing request (head unit 1.{gateprofile.HU['minor']}, bonded)", flush=True)
            return False
        self.send(channel, 0x8001, pb((1, phone_mac.encode()), (2, method)))  # BluetoothPairingRequest
        return True
