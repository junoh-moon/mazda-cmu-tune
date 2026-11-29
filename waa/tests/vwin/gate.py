"""vwin gate: the video window patch (waa/aacfix/vwin.c, built into libwaa-aacfix.so by its Makefile) in the
STOCK aap_service (NA 74.00.324A) under qemu-user, with a fixture phone over TLS (waa/tests/receiver: the ARM
client, the host stubs, the fixture identities; waa/tests/blm/phone.py: the channel and media messages).

The window is the max_unacked field (2) of the media Config (0x8003) that the receiver sends in answer to the
phone's Setup (0x8000) on a media channel; the phone may keep at most that many unacknowledged frames in flight.
The gate reads the decrypted bytes the stock receiver sends to the fake phone.

Full sessions (TLS, discovery, video channel 1 and the audio channels opened, Setup on each):
  U  no preload (the stock receiver)            video Config max_unacked=4 (the reference bytes of every answer)
  P  preload, video-window "8"                  video Config max_unacked=8, every other field and every other
                                                answer (discovery, channel opens, audio Configs) byte-identical
                                                to U; state "window=8"; the phone sends 8 frames without waiting
                                                and gets 8 acknowledgements (no 9th frame needed)
  D  preload, video-window "8", installer's derived XML
                                                video FPS_60; the same Config and 8 acknowledgements as P
  S  preload, video-window "stock"              byte-identical to U; state "stock why=stock"
  A  preload, no video-window file              byte-identical to U; state "stock why=absent"
  M  preload, video-window "8", aap_service copy with the immediate at 0x400a0 changed from 4 to 5 (another
     build): nothing patched (the Config says 5, the copy's own value); state "mismatch"
Start-only cases (the constructor's decision, read from the state after the receiver is up):
  F  file modes and contents that must read as stock: group-writable, a symlink, 3, 13, "8x", empty, 70 bytes
  X  the preload in a process that is not aap_service (BusyBox true): no state written
Video frames reach the stand-in player (vplayer_stub.c: the stock VideoDataWorkItem acknowledges a frame
after the player took it); the stand-in's call lines are counted.
"""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
TESTS = HERE.parent
sys.path[:0] = [str(TESTS / "receiver"), str(TESTS / "blm")]
from fixture_pki import create_pki  # noqa: E402
from gate import child, fields, private_queue, wait_log  # noqa: E402  (receiver/gate.py)
from peer import authenticate, client_hello, connect, discovery, version_request  # noqa: E402
from phone import Phone, pb  # noqa: E402
from stream import fixture_text, services  # noqa: E402
from stream_derive import derive  # noqa: E402

AACFIX = TESTS.parent / "aacfix"
WINDOW_AT = 0x400a0 - 0x8000  # file offset of `mov r3,#4` in CCVideoSink::cc_videosink_init (EXEC, base 0x8000)
VIDEO = 1                     # the stock receiver's video channel (H.264 BP sink)
STOCK_WINDOW = 4


class Fail(Exception):
    pass


def decode(data):
    """protobuf -> [(field, value)] (receiver/gate.py fields: varint and length-delimited only, as the Config and Ack
    use); a malformed message fails the case, not the gate."""
    try:
        return list(fields(data))
    except (ValueError, IndexError) as e:
        raise Fail(f"malformed message {data.hex()}: {e}") from None


def media_channels(response):
    """{channel: codec} of every media sink in the ServiceDiscoveryResponse."""
    sinks = {}
    for number, service in decode(response):
        if number != 1:
            continue
        items = decode(service)
        channel = next(v for n, v in items if n == 1)
        for n, sink in items:
            if n == 3:
                sinks[channel] = dict(decode(sink)).get(1)
    return sinks


def arm_cmd(args, work, binary=None):
    cmd = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", f"{work}/dev:/dev",
           "-b", "/dev/null", "-b", "/dev/urandom", "-b", f"{work}/persist:/data_persist"]
    if binary:
        cmd += ["-b", f"{binary}:/usr/bin/aap_service"]
    return cmd + ["-q", args.qemu]


def set_mode(work, text, mode=0o600):
    d = work / "persist/mx5-aa-dr/waa"
    shutil.rmtree(work / "persist", ignore_errors=True)
    d.mkdir(parents=True, mode=0o700)
    if text is not None:
        (d / "video-window").write_bytes(text)
        os.chmod(d / "video-window", mode)
    return d / "video-window"


def env_for(stack, preload):
    libs = "/tmp/host_stubs.so:/tmp/vplayer_stub.so" + (":/tmp/libwaa-aacfix.so" if preload else "")
    return {"PATH": os.defpath, "LC_ALL": "C", "WAA_REQUEST_Q": stack.enter_context(private_queue()),
            "WAA_EVENT_Q": stack.enter_context(private_queue()),
            "QEMU_SET_ENV": f"LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib,LD_PRELOAD={libs}"}


def state(work):
    p = work / "waa-aac/vwin"
    return p.read_text() if p.exists() else None


def session(args, work, output, name, preload, mode, binary=None, frames=0, fps=60):
    """One full session. Returns the answers the phone received, in order, plus the acknowledgements."""
    case = output / name
    case.mkdir()
    set_mode(work, mode)
    shutil.rmtree(work / "waa-aac", ignore_errors=True)
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    arm = arm_cmd(args, work, binary)
    out = {}
    with ExitStack() as stack:
        env = env_for(stack, preload)
        service_log, client_log = case / "service.log", case / "client.log"
        service = stack.enter_context(child(arm + ["/usr/bin/aap_service", "disable_hm"], env, service_log))
        wait_log(service, service_log, "waiting for thread exit")
        out["state"] = state(work)
        client = stack.enter_context(child(arm + ["/tmp/receiver_client", str(port), "fixture"], env, client_log))
        wait_log(client, client_log, "attributes 0\n")
        wait_log(service, service_log, f"IPaddress=127.0.0.1, Port no={port},")
        with connect(port, 3) as peer:
            version_request(peer)
            hello = client_hello(peer)
            wait_log(client, client_log, "start transport 2 result 0\n")
            tls, incoming, outgoing, auth = authenticate(peer, hello, work)
            if auth != b"\x08\x00":
                raise Fail(f"{name}: expected successful AuthComplete, got {auth.hex()}")
            out["discovery"] = discovery(peer, tls, incoming, outgoing)
            sinks = media_channels(out["discovery"])
            if sinks.get(VIDEO) != 3:
                raise Fail(f"{name}: no H.264 sink on channel {VIDEO}: {sinks}")
            phone = Phone(peer, tls, incoming, outgoing)
            try:
                for channel in sorted(sinks):
                    out[f"open{channel}"] = phone.open_channel(channel)
                    out[f"config{channel}"] = phone.video_setup(channel, codec=sinks[channel])
                if frames:
                    out["acks"] = stream_video(phone, frames, fps)
            finally:
                phone.stop = True
        out["vplayer"] = [x for x in service_log.read_text(errors="replace").splitlines() if x.startswith("vplayer ")]
    (case / "answers.txt").write_text("".join(f"{k} {v.hex() if isinstance(v, bytes) else v}\n" for k, v in out.items()))
    return out


def stream_video(phone, count, fps):
    """Start the video stream, send `count` frames back to back (no wait for an ack), then wait for the
    acknowledgements. Returns ({session: acks summed}, ack messages) after 1.5 quiet seconds; never sends frame
    count+1. The stock receiver acknowledges the codec configuration too, with session 0 (its first Ack
    08001001), and each frame with the Start's session 1 (08011001)."""
    phone.send(VIDEO, 0x8001, pb((1, 1), (2, 0)))  # Start{session 1, configuration 0}
    phone.send(VIDEO, 0x0001, bytes.fromhex("000000016742c01e") + bytes(24))  # codec configuration (SPS-like)
    stamp = int(time.time() * 1e6)
    for i in range(count):
        phone.send(VIDEO, 0x0000, struct.pack(">Q", stamp + round(i * 1_000_000 / fps)) + b"\x00\x00\x00\x01\x65" + bytes([i]) * 1500)
    acked, messages, deadline, last = {}, [], time.monotonic() + 30, None
    while time.monotonic() < deadline:
        try:
            item = phone.q.get(timeout=0.2)
        except Exception:  # queue.Empty
            if last and time.monotonic() - last > 1.5:
                break
            continue
        if isinstance(item, Exception):
            raise Fail(f"phone link closed while waiting for acknowledgements: {item}")
        if item[:2] == (VIDEO, 0x8004):
            ack = dict(decode(item[2]))
            messages.append(item[2].hex())
            acked[ack.get(1, 0)] = acked.get(ack.get(1, 0), 0) + ack.get(2, 0)
            last = time.monotonic()
    return acked, messages


def config_fields(answer):
    return decode(answer)


def check_same(name, got, ref, skip=()):
    for key in ref:
        if key in ("state", "vplayer", "acks") or key in skip:
            continue
        if got.get(key) != ref[key]:
            raise Fail(f"{name}: {key} differs from the stock receiver: {got.get(key)!r} vs {ref[key]!r}")


def start_only(args, work, name, preload_into, mode_bytes=None, mode=0o600, link=False):
    """Start the receiver (or another ARM program) with the preload; return the state it published."""
    target = set_mode(work, mode_bytes, mode)
    if link:
        (work / "persist/real").write_bytes(b"8\n")
        os.chmod(work / "persist/real", 0o600)
        target.symlink_to("/data_persist/real")  # a valid "8" behind the link (the guest's path)
    shutil.rmtree(work / "waa-aac", ignore_errors=True)
    case = Path(tempfile.mkdtemp(dir=work, prefix=name + "-"))
    with ExitStack() as stack:
        env = env_for(stack, True)
        log = case / "log"
        if preload_into == "aap_service":
            proc = stack.enter_context(child(arm_cmd(args, work) + ["/usr/bin/aap_service", "disable_hm"], env, log))
            wait_log(proc, log, "waiting for thread exit")
        else:
            subprocess.run(arm_cmd(args, work) + ["/bin/true"], env=env, timeout=60, check=True)
    return state(work)


def main():
    parser = argparse.ArgumentParser()
    for name in ("stock", "qemu", "proot", "cross"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--cases", default="UPDSAMFX")
    args = parser.parse_args()
    args.stock = Path(args.stock).resolve()
    failures = []

    def check(label, ok, detail):
        print(f"{'PASS' if ok else 'FAIL'} {label}: {detail}", flush=True)
        if not ok:
            failures.append(label)

    with tempfile.TemporaryDirectory(prefix="waa-vwin-") as name:
        work = Path(name)
        output = args.output or work / "logs"
        output.mkdir(mode=0o700)
        (work / "dev/bus/usb/001").mkdir(parents=True)
        cc = args.cross + "gcc"
        flags = [cc, "-std=gnu99", "-Wall", "-Wextra", "-Werror", "-O1"]
        subprocess.run(flags + ["-shared", "-fPIC", str(TESTS / "receiver/host_stubs.c"),
                                "-o", str(work / "host_stubs.so")], check=True)
        subprocess.run(flags + ["-shared", "-fPIC", str(HERE / "vplayer_stub.c"),
                                "-o", str(work / "vplayer_stub.so")], check=True)
        lib = args.stock / "usr/lib"
        subprocess.run(flags + [str(TESTS / "receiver/client.c"), "-o", str(work / "receiver_client"), f"-L{lib}",
                                "-Wl,--no-as-needed", "-laap_interface", "-ldl", "-lm",
                                str(args.stock / "lib/libpthread.so.0"), "-lrt",
                                f"-Wl,-rpath-link,{lib}:{args.stock}/lib"], check=True)
        subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work}", f"CROSS_COMPILE={args.cross}"], check=True)
        create_pki(work, args.stock / "etc/aap_system_attributes.xml")
        ref = session(args, work, output, "U", False, None)
        cfg = dict(config_fields(ref[f"config{VIDEO}"]))
        check("U", cfg.get(2) == STOCK_WINDOW and ref["state"] is None,
              f"stock video Config {ref[f'config{VIDEO}'].hex()} max_unacked={cfg.get(2)} state={ref['state']!r}; "
              + " ".join(f"{k}={ref[k].hex()}" for k in sorted(ref) if k.startswith("config")))
        if "P" in args.cases:
            got = session(args, work, output, "P", True, b"8\n", frames=8)
            fields = config_fields(got[f"config{VIDEO}"])
            want = [(n, 8 if n == 2 else v) for n, v in config_fields(ref[f"config{VIDEO}"])]
            check("P config", fields == want,
                  f"video Config {ref[f'config{VIDEO}'].hex()} -> {got[f'config{VIDEO}'].hex()} fields {fields}")
            try:
                check_same("P", got, ref, skip=(f"config{VIDEO}",))
                check("P others", True, "discovery, channel opens and every audio Config byte-identical to U")
            except Fail as e:
                check("P others", False, str(e))
            check("P state", (got["state"] or "").split()[:1] == ["window=8"], f"{got['state']!r}")
            acked, messages = got["acks"]
            pushes = sum(1 for x in got["vplayer"] if x.startswith("vplayer push"))
            check("P frames", acked == {0: 1, 1: 8} and pushes == 9,
                  f"codec configuration + 8 frames sent back to back, acknowledged per session {acked} in "
                  f"{len(messages)} Ack(s) {messages}; "
                  f"stand-in pushes {pushes}, calls {sorted(set(x.split()[1] for x in got['vplayer']))}")
        if "D" in args.cases:
            fixture = work / "fixture.xml"
            original = fixture.read_bytes()
            live = work / "factory.xml"
            live.write_text(fixture_text(args.stock / "etc/aap_system_attributes.xml"))
            try:
                derive(live, "aac", fixture)
                got = session(args, work, output, "D", True, b"8\n", frames=8, fps=60)
            finally:
                fixture.write_bytes(original)
            _, sinks = services(got["discovery"])
            fps = [f for ch, _, _, _, f in sinks if ch == VIDEO]
            cfg = dict(config_fields(got[f"config{VIDEO}"]))
            acked, _ = got["acks"]
            check("D", fps == [["FPS_60"]] and cfg.get(2) == 8 and acked == {0: 1, 1: 8},
                  f"discovery={fps}, max_unacked={cfg.get(2)}, acknowledgements={acked}")
        for label, mode, why in (("S", b"stock\n", "stock"), ("A", None, "absent")):
            if label not in args.cases:
                continue
            got = session(args, work, output, label, True, mode)
            try:
                check_same(label, got, ref)
                same = True
            except Fail as e:
                same, detail = False, str(e)
            check(label, same and (got["state"] or "").split()[:2] == ["stock", f"why={why}"],
                  f"video Config {got[f'config{VIDEO}'].hex()}, all answers identical to U: {same}"
                  f"{'' if same else ' ' + detail}; state {got['state']!r}")
        if "M" in args.cases:
            copy = work / "aap_service.other-build"
            data = bytearray((args.stock / "usr/bin/aap_service").read_bytes())
            if data[WINDOW_AT:WINDOW_AT + 8] != bytes.fromhex("0430a0e31c3081e5"):
                raise Fail("the stock aap_service does not hold mov r3,#4; str r3,[r1,#28] at 0x400a0")
            data[WINDOW_AT] = 5
            copy.write_bytes(data)
            copy.chmod(0o755)
            got = session(args, work, output, "M", True, b"8\n", binary=copy)
            m = dict(config_fields(got[f"config{VIDEO}"]))
            check("M", m.get(2) == 5 and (got["state"] or "").split()[:1] == ["mismatch"],
                  f"one byte changed (0x400a0: 04 -> 05): video Config {got[f'config{VIDEO}'].hex()} "
                  f"max_unacked={m.get(2)}; state {got['state']!r}")
        if "F" in args.cases:
            for label, text, mode, link, want in (
                    ("F 8 written by the installer", b"8\n", 0o600, False, "window=8"),
                    ("F group-writable", b"8\n", 0o620, False, "stock why=invalid"),
                    ("F symlink", None, 0o600, True, "stock why=invalid"),
                    ("F 3 (below the stock 4)", b"3\n", 0o600, False, "stock why=invalid"),
                    ("F 13 (above 12)", b"13\n", 0o600, False, "stock why=invalid"),
                    ("F 8x", b"8x\n", 0o600, False, "stock why=invalid"),
                    ("F empty", b"", 0o600, False, "stock why=invalid"),
                    ("F 70 bytes", b"8\n" + b"#" * 68, 0o600, False, "stock why=invalid")):
                got = start_only(args, work, "F", "aap_service", text, mode, link)
                check(label, (got or "").startswith(want + " ") or (got or "").strip() == want, f"state {got!r}")
        if "X" in args.cases:
            got = start_only(args, work, "X", "true", b"8\n")
            check("X", got is None, f"BusyBox true with the preload: state {got!r}")
    if failures:
        print(f"VWIN FAIL {' '.join(failures)}")
        return 1
    print("VWIN PASS")
    return 0


if __name__ == "__main__":
    def terminate(signum, _frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, terminate)
    sys.exit(main())
