"""Loopback-only peer for the stock receiver acceptance gate."""
import socket
import struct
import ssl
import time


def read_exact(peer, size):
    chunks = bytearray()
    while len(chunks) < size:
        data = peer.recv(size - len(chunks))
        if not data:
            raise EOFError("receiver closed the projection socket")
        chunks.extend(data)
    return bytes(chunks)


def connect(port, timeout):
    deadline = time.monotonic() + timeout
    while True:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=3)
        except ConnectionRefusedError:
            if time.monotonic() >= deadline:
                raise RuntimeError("stock TCP listener did not appear") from None
            time.sleep(0.05)


def version_request(peer, minor=5):
    """The receiver's VersionRequest: 1.5 (stock), 1.6 with oem-aa-mod's aap_service library
    (use_protocol_v1_6; the phone below still answers 1.5)."""
    header = struct.unpack(">BBH", read_exact(peer, 4))
    if header != (0, 3, 6):
        raise ValueError(f"unexpected VersionRequest header {header}")
    request = struct.unpack(">HHH", read_exact(peer, 6))
    if request != (1, 1, minor):
        raise ValueError(f"unexpected VersionRequest payload {request}")
    print(f"VersionRequest 1.{minor}", flush=True)


def client_hello(peer):
    # Phone accepts projection version 1.5.
    peer.sendall(struct.pack(">BBHHHHH", 0, 3, 8, 2, 1, 5, 0))
    channel, flags, size = struct.unpack(">BBH", read_exact(peer, 4))
    body = read_exact(peer, size)
    if (channel, flags) != (0, 3) or body[:2] != b"\0\x03":
        raise ValueError(f"unexpected TLS frame {channel} {flags} {body[:4].hex()}")
    record = body[2:]
    if (len(record) < 11 or record[0] != 22 or record[1] != 3
            or int.from_bytes(record[3:5], "big") + 5 != len(record)
            or record[5] != 1 or int.from_bytes(record[6:9], "big") + 9 != len(record)):
        raise ValueError("expected one complete TLS ClientHello")
    print(f"ClientHello record={len(record)} legacy_version={record[9:11].hex()}", flush=True)
    return record


def frame(peer):
    channel, flags, length = struct.unpack(">BBH", read_exact(peer, 4))
    if channel != 0 or flags not in (3, 11):
        raise ValueError(f"expected complete control frame, got {channel=} {flags=}")
    return flags, read_exact(peer, length)


def send_frame(peer, flags, body):
    peer.sendall(struct.pack(">BBH", 0, flags, len(body)) + body)


def authenticate(peer, hello, work):
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.maximum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(work / "phone.pem", work / "phone.key")
    context.load_verify_locations(cafile=str(work / "ca.pem"))
    context.verify_mode = ssl.CERT_REQUIRED
    incoming, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
    session = context.wrap_bio(incoming, outgoing, server_side=True)
    incoming.write(hello)
    while True:
        try:
            session.do_handshake()
            complete = True
        except ssl.SSLWantReadError:
            complete = False
        if outgoing.pending:
            send_frame(peer, 3, b"\x00\x03" + outgoing.read())
        if complete:
            break
        flags, body = frame(peer)
        if flags != 3 or body[:2] != b"\x00\x03":
            raise ValueError("expected receiver TLS handshake records")
        incoming.write(body[2:])
    if session.getpeercert(binary_form=True) != ssl.PEM_cert_to_DER_cert(
            (work / "receiver.pem").read_text()):
        raise ValueError("expected the receiver identity generated for this run")
    print(f"{session.version()} {session.cipher()[0]}, phone verified fixture receiver", flush=True)
    flags, auth = frame(peer)
    if flags != 3 or auth[:2] != bytes.fromhex("0004"):
        raise ValueError(f"expected AuthComplete, got {auth.hex()}")
    return session, incoming, outgoing, auth[2:]


def discovery(peer, session, incoming, outgoing):
    session.write(bytes.fromhex("0005"))  # ServiceDiscoveryRequest, empty optional strings
    send_frame(peer, 11, outgoing.read())
    for _ in range(8):
        flags, encrypted = frame(peer)
        if flags != 11:
            raise ValueError("expected encrypted control message")
        incoming.write(encrypted)
        response = session.read()
        if response[:2] != bytes.fromhex("000b"):
            break
        session.write(bytes.fromhex("000c") + response[2:])
        send_frame(peer, 11, outgoing.read())
    if response[:2] != b"\x00\x06":
        raise ValueError(f"unexpected control response {response[:2].hex()}")
    print(f"ServiceDiscoveryResponse {len(response)-2} bytes", flush=True)
    return response[2:]
