"""Exercise real OEM entry points under bounded, per-run Linux fixtures."""
import argparse
from contextlib import contextmanager, ExitStack
import ctypes
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET

from fixture_pki import create_pki
from peer import authenticate, client_hello, connect, discovery, version_request

HERE = Path(__file__).resolve().parent
sys.path.append(str(HERE.parent))
from blm.phone import Phone, pb
from stream import services


@contextmanager
def private_queue():
    libc = ctypes.CDLL(None, use_errno=True)
    queue = libc.msgget(0, 0o600)
    if queue < 0:
        raise OSError(ctypes.get_errno(), "msgget IPC_PRIVATE")
    try:
        yield str(queue)
    finally:
        if libc.msgctl(queue, 0, None) != 0:
            raise OSError(ctypes.get_errno(), "remove fixture queue")


@contextmanager
def child(command, env, log):
    with log.open("wb") as out:
        proc = subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL, stdout=out,
                                stderr=subprocess.STDOUT, start_new_session=True)
        try:
            yield proc
        finally:
            try:
                os.killpg(proc.pid, signal.SIGTERM)
                proc.wait(timeout=1)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait(timeout=2)


def wait_log(proc, log, marker):
    deadline = time.monotonic() + 120
    while time.monotonic() < deadline:
        if marker in log.read_text(errors="replace"):
            return
        if proc.poll() is not None:
            break
        time.sleep(0.025)
    raise RuntimeError(f"{log.name} missing {marker!r}\n{log.read_text(errors='replace')[-1800:]}")


def varint(data, pos):
    value = 0
    for shift in range(0, 70, 7):
        byte = data[pos]
        pos += 1
        value |= (byte & 127) << shift
        if byte < 128:
            return value, pos
    raise ValueError("invalid protobuf varint")


def fields(data):
    pos = 0
    while pos < len(data):
        tag, pos = varint(data, pos)
        wire = tag & 7
        if wire not in (0, 2) or tag < 8:
            raise ValueError(f"unexpected discovery field {tag}")
        value, pos = varint(data, pos)
        if wire == 2:
            end = pos + value
            if end > len(data):
                raise ValueError("truncated discovery field")
            value, pos = data[pos:end], end
        yield tag >> 3, value


def check_services(response, navigation):
    endpoints = {}
    for number, message in fields(response):
        if number == 1:
            service = dict(fields(message))
            channel = service.pop(1)
            if channel in endpoints:
                raise ValueError(f"duplicate channel {channel}")
            endpoints[channel] = service
    if (8 in endpoints and 8 in endpoints[8]) != navigation:
        raise ValueError("navigation channel does not match subscription")
    bluetooth = dict(fields(endpoints[9][6]))
    if bluetooth.get(1) != b"02:00:00:00:00:02":
        raise ValueError("Bluetooth address missing from channel 9")
    wifi = {channel: dict(fields(service[14])) for channel, service in endpoints.items()
            if 14 in service}
    expected = {14: {1: b"02:00:00:00:00:01"}} if navigation else {}
    if wifi != expected:
        raise ValueError(f"unexpected WifiProjection endpoints {wifi}")
    print(f"channels={sorted(endpoints)} Bluetooth=9 WifiProjection={list(wifi)}", flush=True)


def check_rejection(auth, mode, log, process):
    if mode == "expired":
        expected = -24
        reasons = ["certificate has expired"]
    else:
        expected = -3
        reasons = ["self signed certificate in certificate chain", "unable to get local issuer certificate",
                   "unable to verify the first certificate"]
    expected_wire_status = expected & 0xffffffff
    if auth[:1] != b"\x08" or varint(auth, 1)[0] & 0xffffffff != expected_wire_status:
        raise ValueError(f"expected certificate status {expected}, got {auth.hex()}")
    wait_log(process, log, "Verify returned:")
    output = log.read_text(errors="replace")
    for reason in reasons:
        if "Verify returned: " + reason in output:
            print(f"fixture identity rejected ({expected}, {reason})")
            return
    raise ValueError("unexpected certificate verification error")


def video_start(phone, response, service_log):
    channel, = [ch for ch, codec, *_ in services(response)[1] if codec == "H264_BP"]
    phone.open_channel(channel)
    phone.video_setup(channel)
    phone.send(channel, 0x8001, pb((1, 1), (2, 0)))  # Start
    # SPS, PPS and first IDR from a synthetic 16x16 black libx264 baseline stream.
    sets = bytes.fromhex("00000001 6742c00ad91ec044000003000400000300f03c489920 00000001 68cb83cb20")
    idr = bytes.fromhex("000001 6588840af2628000a7be")
    expected = []
    for msg, body, payload in ((1, sets, sets), (0, (33333).to_bytes(8, "big") + idr, idr)):
        phone.send(channel, msg, body)
        phone.expect(channel, 0x8004)  # stock acknowledges after the player takes the input
        expected.append(payload.hex())
        pushes = [line.split(" data=")[-1] for line in service_log.read_text(errors="replace").splitlines()
                  if line.startswith("vplayer push ")]
        if pushes != expected:
            raise RuntimeError(f"video message {msg}: player pushes {pushes}, expected {expected}")
    print(f"PASS stock video: before first IDR, one SPS+PPS push ({len(sets)} bytes); "
          f"after first IDR, two pushes total (IDR {len(idr)} bytes), both byte-exact", flush=True)


def run_case(args, work, output, mode):
    navigation = mode == "usb"
    case = output / mode
    case.mkdir()
    xml = ET.parse(work / "baseline.xml")
    if mode == "stock-ca":
        xml.find("./head_unit/root_cert_file").text = "/etc/androidauto/ca.pem"
    if navigation:
        xml.find(".//navigation/subscribe").text = "TRUE"
    xml.write(work / "fixture.xml")
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    # /dev contains only an empty USB bus plus null and urandom. /tmp is private.
    arm = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp",
           "-b", f"{work}/dev:/dev", "-b", "/dev/null", "-b", "/dev/urandom",
           "-q", args.qemu]
    with ExitStack() as stack:
        env = {"PATH": os.defpath, "LC_ALL": "C", "WAA_REQUEST_Q": stack.enter_context(private_queue()),
               "WAA_EVENT_Q": stack.enter_context(private_queue()),
               "QEMU_SET_ENV": "LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib,LD_PRELOAD=/tmp/host_stubs.so"}
        if mode == "video":
            env["QEMU_SET_ENV"] += ":/tmp/vplayer_stub.so"
        service_log = case / "service.log"
        client_log = case / "client.log"
        service = stack.enter_context(child(arm + ["/usr/bin/aap_service", "disable_hm"], env, service_log))
        wait_log(service, service_log, "waiting for thread exit")
        client = stack.enter_context(child(arm + ["/tmp/receiver_client", str(port), mode], env, client_log))
        wait_log(client, client_log, "attributes 0\n")
        wait_log(service, service_log, f"IPaddress=127.0.0.1, Port no={port},")
        with connect(port, 3) as peer:
            version_request(peer)
            hello = client_hello(peer)
            wait_log(client, client_log, "start transport 2 result 0\n")
            if mode != "stock":
                tls, incoming, outgoing, auth = authenticate(peer, hello, work)
                if mode in ("expired", "stock-ca"):
                    check_rejection(auth, mode, service_log, service)
                else:
                    if auth != b"\x08\x00":
                        raise ValueError(f"expected successful AuthComplete, got {auth.hex()}")
                    wait_log(service, service_log, "Verify returned: ok")
                    response = discovery(peer, tls, incoming, outgoing)
                    (case / "ServiceDiscoveryResponse.pb").write_bytes(response)
                    check_services(response, navigation)
                    wait_log(client, client_log, "status 0x302 detail 0\n")
                    if mode == "video":
                        phone = Phone(peer, tls, incoming, outgoing)
                        try:
                            video_start(phone, response, service_log)
                        finally:
                            phone.stop = True
        if mode in ("reconnect", "usb"):
            wait_log(client, client_log, "status 0 detail 0\n")
            if mode == "reconnect":
                with connect(port, 3) as peer:
                    version_request(peer)
                    wait_log(client, client_log, "restart transport 2 result 0\n")
            else:
                wait_log(service, service_log, "Device is not in AOAP mode")
                wait_log(client, client_log, "status 0 detail 0x126\n")
        events = client_log.read_text(errors="replace").splitlines()
        statuses = [row for row in events if row.startswith("status ")]
        required = ["status 0x303 detail 0"]
        if mode in ("usb", "reconnect"):
            required += ["status 0x301 detail 0", "status 0x302 detail 0",
                         "status 0x300 detail 0x118", "status 0 detail 0"]
            required += ["status 0x303 detail 0"] if mode == "reconnect" else ["status 0 detail 0x126"]
            required_calls = ["stop result 0", "restart transport 2 result 0" if mode == "reconnect"
                              else "start transport 1 result 0"]
            if any(call not in events for call in required_calls):
                raise RuntimeError(f"missing lifecycle call in {events}")
        if statuses[:len(required)] != required:
            raise RuntimeError(f"unexpected callback sequence {statuses}")
        print(f"PASS {mode} " + " -> ".join(statuses[:len(required)]), flush=True)


def stream_session(args, work, output, label, text):
    """One stream-mode session (stream.py): the fixture XML as given, TLS, discovery."""
    case = output / label
    case.mkdir()
    (work / "fixture.xml").write_text(text)
    (case / "attributes.xml").write_text(text)
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    arm = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp",
           "-b", f"{work}/dev:/dev", "-b", "/dev/null", "-b", "/dev/urandom", "-q", args.qemu]
    with ExitStack() as stack:
        env = {"PATH": os.defpath, "LC_ALL": "C", "WAA_REQUEST_Q": stack.enter_context(private_queue()),
               "WAA_EVENT_Q": stack.enter_context(private_queue()),
               "QEMU_SET_ENV": "LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib,LD_PRELOAD=/tmp/host_stubs.so"}
        service_log, client_log = case / "service.log", case / "client.log"
        service = stack.enter_context(child(arm + ["/usr/bin/aap_service", "disable_hm"], env, service_log))
        wait_log(service, service_log, "waiting for thread exit")
        client = stack.enter_context(child(arm + ["/tmp/receiver_client", str(port), "fixture"], env, client_log))
        wait_log(client, client_log, "attributes 0\n")
        wait_log(service, service_log, f"IPaddress=127.0.0.1, Port no={port},")
        with connect(port, 3) as peer:
            version_request(peer)
            hello = client_hello(peer)
            wait_log(client, client_log, "start transport 2 result 0\n")
            tls, incoming, outgoing, auth = authenticate(peer, hello, work)
            if auth != b"\x08\x00":
                raise ValueError(f"{label}: expected successful AuthComplete, got {auth.hex()}")
            response = discovery(peer, tls, incoming, outgoing)
        (case / "ServiceDiscoveryResponse.pb").write_bytes(response)
        return response, service_log.read_text(errors="replace")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("stock", type=Path)
    for name in ("qemu", "proot", "cc"):
        parser.add_argument(name)
    parser.add_argument("--output", type=Path, help="create a new directory for logs and decrypted discovery")
    parser.add_argument("--oem-xml", required=True, help="oem-aa-mod 0.10.0's aap_system_attributes_UCP.xml")
    parser.add_argument("--oem-pkg", required=True, help="oem-aa-mod 0.10.0's package folder (libpatch-aap_service.so)")
    parser.add_argument("--media-only", action="store_true", help="development: the media cases only (not the gate)")
    parser.add_argument("--physical-only", action="store_true", help="run the six paced media cases")
    args = parser.parse_args()
    args.stock = args.stock.resolve()
    with tempfile.TemporaryDirectory(prefix="waa-receiver-") as name:
        work = Path(name)
        output = args.output or work / "logs"
        output.mkdir(mode=0o700)
        (work / "dev/bus/usb/001").mkdir(parents=True)
        flags = [args.cc, "-std=gnu99", "-Wall", "-Wextra", "-Werror", "-O1"]
        subprocess.run(flags + ["-shared", "-fPIC", str(HERE / "host_stubs.c"),
                                "-o", str(work / "host_stubs.so")], check=True)
        lib = args.stock / "usr/lib"
        subprocess.run(flags + [str(HERE / "client.c"), "-o", str(work / "receiver_client"), f"-L{lib}",
                                "-Wl,--no-as-needed", "-laap_interface", "-ldl", "-lm",
                                str(args.stock / "lib/libpthread.so.0"), "-lrt",
                                f"-Wl,-rpath-link,{lib}:{args.stock}/lib"], check=True)
        create_pki(work, args.stock / "etc/aap_system_attributes.xml")
        (work / "fixture.xml").rename(work / "baseline.xml")
        if not (args.media_only or args.physical_only):
            subprocess.run(flags + ["-shared", "-fPIC", str(HERE.parent / "vwin/vplayer_stub.c"),
                                    "-o", str(work / "vplayer_stub.so")], check=True)
            for mode in ("stock", "stock-ca", "reconnect", "usb", "expired", "video"):
                run_case(args, work, output, mode)
            import stream
            stream.run(args, work, output, lambda label, text: stream_session(args, work, output, label, text))
        import media
        media.run(args, work, output)


if __name__ == "__main__":
    def terminate(signum, _frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, terminate)
    main()
