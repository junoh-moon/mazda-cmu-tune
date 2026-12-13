"""Media cases of the receiver gate (SPEC.md, aac3): the stock aap_service with the product AAC adapter (waa/aacfix:
slot repair, the offer guard with the self-test marker, the AAC-only advert, the playback paths) preloaded, the REAL
media player (host_stubs.c -DWAA_REAL_PLAYER: only its D-Bus link to the audio manager is replaced), and a fake phone
that streams to the media sink it is offered, one or two sessions per aap_service process (client.c mode derived2:
the client stops and restarts the transport after the phone's drop, as jciAAPA does).

The client hands aap_service the installer's derived attribute file at its car path
(/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml, client.c mode "derived"), as the shim does in an aac start.
The cases are the table CASES below; each session asserts the media sinks of the discovery response (the guidance
sink always PCM 16 kHz mono on channel 5), the receiver's own row for the codec the phone set up (ADSINK_CB "Setup
callback for StreamType=AAP_AUDIO_STREAM_MEDIA. CodecType=<n>"), the tone out of the real player (ALSA stand-in
file) and the adapter's state. "-oem" cases preload oem-aa-mod 0.10.0's libpatch-aap_service.so after the adapter,
with its libpatch.conf beside it, as on the owner's car (its use_protocol_v1_6 makes the receiver request GAL 1.6).
Message ids and framing: the public Android Auto protocol descriptions (aasdk): frame header (channel,
flags, length); ChannelOpenRequest 0x0007 {1 priority, 2 channel}; media Setup 0x8000 {1 codec},
Config 0x8003 (receiver), Start 0x8001 {1 session, 2 config index}, codec configuration 0x0001, data 0x0000
(u64 timestamp + payload), Ack 0x8004 (receiver).
"""
import array
from contextlib import ExitStack, nullcontext
import math
import operator
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
sys.path.append(str(HERE.parent / "blm"))  # last: blm/gate.py must not shadow receiver/gate.py (run() imports it)
from audio_drive import FLOORS, Playback, check_stop_records
from physical_timing import STALL_SECONDS, Attempt, physical_attempts
from phone import pb  # noqa: E402  (waa/tests/blm/phone.py)
from stream_derive import derive  # noqa: E402

AACFIX = HERE.parent.parent / "aacfix"
ASOUND = ('pcm.androidautoMainAudio { type file slave.pcm "null" file "/tmp/out_player.raw" format "raw" }\n'
          'pcm.null { type null }\n')


class Link:
    def __init__(self, peer, tls, incoming, outgoing):
        self.peer, self.tls, self.incoming, self.outgoing = peer, tls, incoming, outgoing
        self.buffer = b""
        self.config = None
        self.opened = {}

    def send(self, channel, flags, message):
        self.tls.write(message)
        body = self.outgoing.read()
        self.peer.sendall(struct.pack(">BBH", channel, flags, len(body)) + body)

    def pump(self, seconds):
        deadline = time.monotonic() + seconds
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                return
            self.peer.settimeout(left)
            try:
                data = self.peer.recv(65536)
            except socket.timeout:
                return
            if not data:
                raise EOFError("receiver closed")
            self.buffer += data
            while len(self.buffer) >= 4:
                channel, flags, length = struct.unpack(">BBH", self.buffer[:4])
                extra = 4 if (flags & 3) == 1 else 0  # a first fragment carries the total size
                if len(self.buffer) < 4 + extra + length:
                    break
                body = self.buffer[4 + extra:4 + extra + length]
                self.buffer = self.buffer[4 + extra + length:]
                if flags & 8:
                    self.incoming.write(body)
                    body = self.tls.read()
                msg = int.from_bytes(body[:2], "big")
                if channel == 0 and msg == 0x000b:  # PingRequest -> PingResponse
                    self.send(0, 0x0b, struct.pack(">H", 0x000c) + body[2:])
                elif msg == 0x8003:
                    self.config = body[2:]
                elif msg == 0x0008:
                    self.opened[channel] = body[2:]


def tone(raw):
    """(seconds of non-zero audio, zero-crossing frequency) of s16le stereo 48 kHz."""
    a = array.array("h")
    a.frombytes(raw[:len(raw) // 4 * 4])
    left = [x for x in a[0::2] if x]
    if len(left) < 4800:
        return len(left) / 48000, 0
    zc = sum(1 for i in range(1, len(left)) if (left[i - 1] < 0) != (left[i] < 0))
    return len(left) / 48000, zc / 2 / (len(left) / 48000)


def aac_fixture(name="tone-1khz-48k-stereo.aac"):
    """(AudioSpecificConfig, [raw access units]) of an aacfix gate fixture (default the 1 kHz tone)."""
    import importlib.util  # the aacfix gate's own parser, one place (its module name is taken here: gate)
    spec = importlib.util.spec_from_file_location("aacfix_gate", HERE.parent / "aacfix/gate.py")
    aacfix_gate = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(aacfix_gate)
    asc, raw, _ = aacfix_gate.adts_frames((HERE.parent / "aacfix" / name).read_bytes())
    return asc, raw


def pcm_frames():
    pcm = array.array("h", [int(8000 * math.sin(2 * math.pi * 1000 * i / 48000)) for i in range(48000 * 3)
                            for _ in (0, 1)]).tobytes()
    return [pcm[i:i + 8192] for i in range(0, len(pcm), 8192)]  # the owner's phone: 8192-byte PCM frames


def stream_to(link, channel, codec, asc, units, step=None, restart=None):
    """Open the channel, Setup(codec), Start, then the media: AAC (configuration + units) or PCM frames; restart:
    a Stop (0x8002), a Start again and these units (a pause and resume on the phone)."""
    link.pump(0.5)
    link.send(channel, 0x0f, struct.pack(">H", 7) + pb((1, 0), (2, channel)))  # ChannelOpenRequest
    link.pump(2)
    link.send(channel, 0x0b, struct.pack(">H", 0x8000) + pb((1, codec)))  # Setup
    link.pump(3)
    if link.config is None:
        raise RuntimeError(f"no media Config on channel {channel} after Setup({codec})")
    link.send(channel, 0x0b, struct.pack(">H", 0x8001) + pb((1, 1), (2, 0)))  # Start
    link.pump(1.5)
    if asc is not None:
        link.send(channel, 0x0b, struct.pack(">H", 0x0001) + asc)
    stamp = int(time.time() * 1e6)
    step = step or (21333 if asc is not None else 42667)
    for index, frame in enumerate(units):
        link.send(channel, 0x0b, struct.pack(">HQ", 0x0000, stamp + index * step) + frame)
        link.pump(step / 1e6)
    if restart:
        link.pump(1)
        link.send(channel, 0x0b, struct.pack(">H", 0x8002))  # Stop
        link.pump(1.5)
        link.send(channel, 0x0b, struct.pack(">H", 0x8001) + pb((1, 2), (2, 0)))  # Start
        link.pump(1.5)
        for index, frame in enumerate(restart):
            link.send(channel, 0x0b, struct.pack(">HQ", 0x0000, stamp + index * step) + frame)
            link.pump(step / 1e6)
    link.pump(4)


def play_script(link, channel, codec, ops, step=21333, drive=None):
    """Open the channel, Setup(codec), Start, then ops: ("u", [units]) paced step us apart; ("gap", s): nothing for
    s seconds; ("burst", [units]): sent at once; ("restart",): a Stop (0x8002) and a Start (the phone's pause)."""
    link.pump(0.5)
    link.send(channel, 0x0f, struct.pack(">H", 7) + pb((1, 0), (2, channel)))  # ChannelOpenRequest
    link.pump(2)
    link.send(channel, 0x0b, struct.pack(">H", 0x8000) + pb((1, codec)))  # Setup
    link.pump(3)
    if link.config is None:
        raise RuntimeError(f"no media Config on channel {channel} after Setup({codec})")
    session = 1
    if drive:
        drive.start()
    link.send(channel, 0x0b, struct.pack(">H", 0x8001) + pb((1, session), (2, 0)))  # Start
    link.pump(1.5)
    stamp, index = int(time.time() * 1e6), 0
    for op in ops:
        if op[0] in ("u", "burst"):
            # Pace each run from its first unit so send and wake-up costs do not accumulate.
            due = time.monotonic()
            tail_units = op[1][-6:]
            for frame in op[1]:
                actual = time.monotonic()
                if drive and drive.physical:
                    drive.offered()
                link.send(channel, 0x0b, struct.pack(">HQ", 0x0000, stamp + index * step) + frame)
                index += 1
                if op[0] == "u":
                    if drive and drive.physical and actual - due >= step / 1e6:
                        due = actual  # resume cadence after a late offer
                    due += step / 1e6
                    link.pump(due - time.monotonic())
        elif op[0] == "gap":
            if drive and drive.physical:
                before = drive.capture.stat().st_size if drive.capture.exists() else 0
            link.pump(op[1])
            if drive and drive.physical:
                after = drive.capture.stat().st_size if drive.capture.exists() else 0
                drive.planned_gaps.append((before, after))
        elif op[0] == "restart":
            if drive and not drive.physical:
                drive.wait_for_tone(link)
            link.pump(1)
            held = None
            if drive and drive.script == "x3" and not drive.physical:
                # Queue one more tail after the quota check. Hold a real
                # PCM write at the sink until the stock rescue Stop enters.
                work = drive.capture.parent
                (work / "held-tail").unlink(missing_ok=True)
                (work / "hold-tail").touch()
                for frame in tail_units:
                    link.send(channel, 0x0b, struct.pack(">HQ", 0, stamp + index * step) + frame)
                    index += 1
                until = time.monotonic() + STALL_SECONDS
                while not (work / "held-tail").exists():
                    assert time.monotonic() < until, f"Start {session}: no known PCM tail queued at Stop"
                    link.pump(.025)
                held = (work / "held-tail").read_bytes()
                offset = drive.capture.stat().st_size
            stop_at = time.monotonic()
            link.send(channel, 0x0b, struct.pack(">H", 0x8002))  # Stop
            if drive:
                if drive.physical:
                    link.pump(1.5)
                deadline = time.monotonic() + STALL_SECONDS
                stop_state = drive.capture.parent / "waa-aac/state"
                while int(state(stop_state).get("ls_n", 0)) < session:
                    if time.monotonic() >= deadline:
                        raise AssertionError(f"Stop {session} completion watchdog")
                    link.pump(.05)
                stopped = state(stop_state)
                drive.stops.append((stop_at, time.monotonic(), int(stopped["ls_stop"])))
                drive.first_units.append([])
                if held is not None:
                    actual = drive.capture.read_bytes()[offset:offset + len(held)]
                    assert actual == held, f"Stop {session}: lost {len(held)//4} queued device frames"
                    print(f"Stop {session} queued tail delivered {len(held)//4} frames", flush=True)
                drive.start()
            else:
                link.pump(1.5)
            session += 1
            link.send(channel, 0x0b, struct.pack(">H", 0x8001) + pb((1, session), (2, 0)))  # Start
            link.pump(1.5)
    if drive and not drive.physical:
        drive.wait_for_tone(link)
    link.pump(4)
    if drive and drive.physical:
        drive.end = time.monotonic()


def bands(raw):
    """Seconds of the capture per tone (the aacfix gate's bands: a about 1 kHz, b about 1.5 kHz, z zero)."""
    import importlib.util
    spec = importlib.util.spec_from_file_location("aacfix_gate", HERE.parent / "aacfix/gate.py")
    g = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(g)
    return g.bands(raw)


def state(path):
    return dict(kv.split("=", 1) for kv in path.read_text().split()) if path.exists() else {}


MEDIA48 = [((1, 48000), (2, 16), (3, 2))]
GUIDE = [(5, "PCM", [((1, 16000), (2, 16), (3, 1))])]
PASS = "pass ms=1900 bytes=576000 build=gate\n"


def aac_only(st, sw):
    return st.get("offer") == "aac" and st.get("advert") == "aac" and st.get("armed") == "1" and sw[:1] == ["aac-only"]


# (label, preload, marker, sessions): each session (sinks the discovery must list, what the phone sends,
# check of (tone seconds, tone Hz, state, chswap words) -> bool [functional: counts, bytes, content, rows],
# floors judged on captured amounts, what the check means). A floor is about a quantity that
# shrinks when the machine starves the chain inside a capture window (tone seconds, captured seconds);
# the check stays mandatory in both modes, a floor is scored (physical lane judges); a floor tuple
# ending in True is the product's own record and is functional, judged in both modes.
T = lambda sec, hz, st, sw, cap: sec  # the tone seconds of the player's output
CAP = lambda band: (lambda sec, hz, st, sw, cap: cap.get(band, 0))
OWNF = lambda key, limit, compare, functional=False: (f"own {key}", lambda sec, hz, st, sw, cap: int(st.get("own_" + key, 0)), limit, compare, functional)
# That the own path decoded anything and that its first decode happened are
# the product's records, checked unconditionally in both modes; the amounts
# over the capture window move with the machine's speed (starve the chain and
# less is decoded, or the first decode is late): scored floors. The flags in
# OWN stay functional.
OWN = lambda st: st.get("path") == "own" and st.get("switch") == "0" and st.get("verdict") == "-" \
    and st.get("own_rebuild") == "0"
OWN_FLOORS = [OWNF("pcm", 100000, operator.gt), OWNF("first_ms", 3000, operator.lt),
              ("own decode acknowledged", lambda sec, hz, st, sw, cap: int(st.get("own_pcm", 0)), 0, operator.gt, True),
              ("own first decode present", lambda sec, hz, st, sw, cap: int(st.get("own_first_ms", -1)), 0, operator.ge, True)]
OWN2 = lambda st: st.get("path") == "own" and st.get("switch") == "0" and st.get("switch_why") == "-" \
    and st.get("verdict") == "-" and st.get("verdict_why") == "-" and st.get("own_rebuild") == "0"
CASES = [
    ("aac-only", "plain", PASS, [
        ([(4, "AAC_LC")], "aac-raw", lambda sec, hz, st, sw, cap: 900 < hz < 1060 and aac_only(st, sw)
         and OWN(st) and st.get("defaulted") == "1",
         OWN_FLOORS + [("device nonzero frames", lambda sec, hz, st, sw, cap: int(st.get("dev_nz", 0)), 0, operator.gt, True),
                       ("tone seconds", T, 1.0, operator.gt)],
         "AAC-only advert; the phone's raw units (no configuration) decoded by the own path at 48 kHz")]),
    ("aac-only-cfg", "plain", PASS, [
        ([(4, "AAC_LC")], "aac-cfg", lambda sec, hz, st, sw, cap: 900 < hz < 1060 and aac_only(st, sw)
         and OWN(st) and st.get("configs") == "1",
         OWN_FLOORS + [("tone seconds", T, 1.0, operator.gt)], "the same with a codec configuration")]),
    ("aac-only-oem", "oem", PASS, [
        ([(4, "AAC_LC")], "aac-raw", lambda sec, hz, st, sw, cap: 900 < hz < 1060 and aac_only(st, sw)
         and OWN(st), OWN_FLOORS + [("tone seconds", T, 1.0, operator.gt)],
         "with oem-aa-mod after the adapter, as on the owner's car")]),
    ("pcm-into-aac", "plain", PASS, [
        ([(4, "AAC_LC")], "pcm-into-aac", lambda sec, hz, st, sw, cap: 900 < hz < 1150 and aac_only(st, sw)
         and st.get("path") == "pcm" and st.get("oversize") == "0",
         [("rescued units", lambda sec, hz, st, sw, cap: int(st.get("rescued", 0)), 30, operator.gt),
          ("rescue acknowledged", lambda sec, hz, st, sw, cap: int(st.get("rescued", 0)), 0, operator.gt, True),
          ("tone seconds", T, 1.0, operator.gt)],
         "a phone that sets up PCM on the AAC-only sink: played through the rescue PCM player")]),
    ("cannot-build", "nochain", PASS, [
        ([(4, "AAC_LC")], "aac-raw", lambda sec, hz, st, sw, cap: st.get("offer") == "aac" and sw[:1] == ["pcm-only"]
         and st.get("advert") == "pcm" and st.get("verdict") == "aac-dead" and st.get("verdict_why") == "own-build"
         and int(st.get("own_rebuild", 0)) >= 1 and st.get("switch") == "0",
         [],
         "the own pipeline cannot be built: tried again at once, verdict own-build at the 2nd failure (the stock AAC "
         "player is never fed)")]),
    ("verdict", "noout", PASS, [
        ([(4, "AAC_LC")], "aac-raw6", lambda sec, hz, st, sw, cap: st.get("verdict") == "aac-dead"
         and st.get("verdict_why") == "own-noout" and int(st.get("own_rebuild", 0)) >= 1 and st.get("advert") == "pcm"
         and sw[:1] == ["pcm-only"] and st.get("sess") == "1",
         [],
         "a decoder that never outputs: rebuilt, verdict own-noout at the 2nd failure, PCM only for later sessions"),
        ([(4, "PCM")], "pcm", lambda sec, hz, st, sw, cap: 900 < hz < 1150 and st.get("advert") == "pcm"
         and st.get("sess") == "2" and st.get("path") == "none" and st.get("own_first_ms") == "-1"
         and st.get("verdict") == "aac-dead",
         [("tone seconds", T, 1.0, operator.gt)],
         "the next session of the same process lists PCM only (channel 4) and PCM plays; nothing of session 1's path "
         "is shown for it, the verdict stays for the process")]),
    ("bus-error", "buserr", PASS, [
        ([(4, "AAC_LC")], "aac-raw6", lambda sec, hz, st, sw, cap: st.get("path") == "own"
         and st.get("verdict") == "aac-dead" and st.get("verdict_why") == "own-error"
         and int(st.get("own_rebuild", 0)) >= 3,
         [("captured a seconds", CAP("a"), 4.0, operator.ge)],
         "a bus error after 100 buffers of every own pipeline: rebuilt, the music keeps coming back; verdict own-error "
         "at the 4th failure")]),
    ("not-routed", "zero", PASS, [
        ([(4, "AAC_LC")], "aac-raw3", lambda sec, hz, st, sw, cap: st.get("verdict") == "aac-dead"
         and st.get("verdict_why") == "not-routed" and st.get("dev_nz") == "0" and st.get("own_rebuild") == "0",
         [],
         "audible music decoded while the media device gets only zeros: verdict not-routed")]),
    ("stop-start", "plain", PASS, [
        ([(4, "AAC_LC")], "aac-stop-start", lambda sec, hz, st, sw, cap: aac_only(st, sw) and OWN2(st)
         and st.get("starts") == "2",
         [],
         "a Stop and Start mid-stream on the own path: 1 kHz before, 1.5 kHz after, both heard")]),
    ("pause-early", "plain", PASS, [
        ([(4, "AAC_LC")], "pause-early", lambda sec, hz, st, sw, cap: OWN2(st),
         [], "a pause 1 s after the start: both tones heard")]),
    ("mute-x3", "plain", PASS, [
        ([(4, "AAC_LC")], "x3", lambda sec, hz, st, sw, cap: OWN2(st) and st.get("starts") == "4",
         [("captured a seconds", CAP("a"), 1.0, operator.ge), ("captured b seconds", CAP("b"), 1.5, operator.ge)],
         "Stop/Start three times, alternating tones")]),
    ("three-then-gap", "plain", PASS, [
        ([(4, "AAC_LC")], "three-gap", lambda sec, hz, st, sw, cap: OWN2(st),
         [], "three units, 6 s without media, then the rest: nothing judged")]),
    ("first-start-5", "plain", PASS, [
        ([(4, "AAC_LC")], "five", lambda sec, hz, st, sw, cap: OWN2(st),
         [], "a first Start of 5 units, a Stop, then the rest")]),
    ("gap-burst", "plain", PASS, [
        ([(4, "AAC_LC")], "burst188", lambda sec, hz, st, sw, cap: OWN2(st),
         [("own queue max units", lambda sec, hz, st, sw, cap: int(st.get("own_q_max", 999)), 141, operator.le, True)],
         "a 4 s gap, then 188 units at once: no failure, sound resumes")]),
    ("quiet", "plain", PASS, [
        ([(4, "AAC_LC")], "quiet", lambda sec, hz, st, sw, cap: OWN2(st),
         [("own decoded bytes", lambda sec, hz, st, sw, cap: int(st.get("own_pcm", 0)), 800000, operator.gt),
          ("own decode acknowledged", lambda sec, hz, st, sw, cap: int(st.get("own_pcm", 0)), 0, operator.gt, True)],
         "6 s of music at -95 dBFS: no verdict of any kind")]),
    ("silence", "plain", PASS, [
        ([(4, "AAC_LC")], "silence9", lambda sec, hz, st, sw, cap: OWN2(st) and st.get("own_nz") == "0",
         [], "9 s of encoded digital silence: no verdict")]),
    ("two-sessions", "plain", PASS, [
        ([(4, "AAC_LC")], "aac-raw", lambda sec, hz, st, sw, cap: OWN(st),
         OWN_FLOORS + [("tone seconds", T, 1.0, operator.gt)], "session 1: the own path"),
        ([(4, "AAC_LC")], "aac-raw", lambda sec, hz, st, sw, cap: 900 < hz < 1060 and st.get("path") == "own"
         and st.get("advert") == "aac" and st.get("sess") == "2",
         [("tone seconds", T, 1.0, operator.gt)],
         "session 2 of the same process: AAC only again, the own path again")]),
    ("no-selftest", "plain", None, [
        ([(4, "PCM")], "pcm", lambda sec, hz, st, sw, cap: 900 < hz < 1150 and st.get("offer") == "stock"
         and st.get("offer_why") == "selftest" and st.get("advert") == "stock" and not sw,
         [("tone seconds", T, 1.0, operator.gt)],
         "no self-test marker: the live (stock) attribute file, PCM media only, PCM plays")]),
]


def run(args, work, output):
    """The media cases (CASES); raises on the first failure."""
    from gate import child, private_queue, wait_log
    from peer import authenticate, client_hello, connect, discovery, version_request
    import stream
    prefix = args.cc[:-3] if args.cc.endswith("gcc") else args.cc
    subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work}", f"CROSS_COMPILE={prefix}"], check=True)
    flags = [args.cc, "-std=gnu99", "-Wall", "-Wextra", "-Werror", "-O1"]
    subprocess.run(flags + ["-shared", "-fPIC", "-DWAA_REAL_PLAYER", str(HERE / "host_stubs.c"),
                            "-o", str(work / "host_stubs_player.so"), "-ldl", "-lpthread"], check=True)
    subprocess.run(flags + ["-shared", "-fPIC", str(HERE.parent / "aacfix/alsa_pace.c"),
                            "-o", str(work / "alsa_pace.so"), "-ldl", "-lpthread"], check=True)
    subprocess.run(flags + ["-shared", "-fPIC", str(HERE / "codec_trace.c"),
                            "-o", str(work / "codec_trace.so"), "-ldl"], check=True)
    subprocess.run(flags + ["-shared", "-fPIC", str(HERE / "stop_trace.c"),
                            "-o", str(work / "stop_trace.so"), "-ldl"], check=True)
    (work / "data").mkdir(exist_ok=True)
    (work / "data/asound.conf").write_text(ASOUND)
    waa = work / "waa"
    waa.mkdir(exist_ok=True)
    live = work / "media-live.xml"
    live.write_text(stream.fixture_text(args.stock / "etc/aap_system_attributes_UCP.xml"))
    derive(live, "aac", waa / "aap-ucp.aac.xml")
    asc, units = aac_fixture()
    _, units_b = aac_fixture("tone-1500hz-48k-stereo.aac")
    _, sil = aac_fixture("silence-48k-stereo.aac")
    _, quiet = aac_fixture("quiet-95db-48k-stereo.aac")
    pcm = pcm_frames()
    libs = "/jci/lib:/usr/lib/imx-mm/audio-codec:/usr/lib/imx-mm/parser:/usr/lib:/lib"
    # The oem library and the fault builds are needed by the attempt pass too
    # (floor-bearing cases run there), not only by the full shared pass.
    oem = work / "oem"
    oem.mkdir(exist_ok=True)
    shutil.copy(Path(args.oem_pkg) / "libpatch-aap_service.so", oem / "libpatch-aap_service.so")
    shutil.copy(Path(args.oem_pkg) / "resources/libpatch.conf", oem / "libpatch.conf")
    # the own decode path's fault build (Makefile OWN_CHAIN): a chain that cannot be built
    subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work / 'nochain'}", f"CROSS_COMPILE={prefix}",
                    "OWN_CHAIN=aacparse ! nosuchdecoder ! audioresample"], check=True)
    shutil.copy(work / "nochain/libwaa-aacfix.so", work / "libwaa-aacfix-nochain.so")
    for name, chain in (("noout", "aacparse ! beepdec ! audioresample ! identity drop-probability=1.0"),
                        ("buserr", "aacparse ! beepdec ! identity error-after=100 ! audioresample")):
        subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work / name}", f"CROSS_COMPILE={prefix}",
                        f"OWN_CHAIN={chain}"], check=True)  # one that never outputs; a bus error after 100 buffers
        shutil.copy(work / name / "libwaa-aacfix.so", work / f"libwaa-aacfix-{name}.so")
    preloads = {"plain": "/tmp/libwaa-aacfix.so:/tmp/host_stubs_player.so:/tmp/alsa_pace.so",
                "nochain": "/tmp/libwaa-aacfix-nochain.so:/tmp/host_stubs_player.so:/tmp/alsa_pace.so",
                "noout": "/tmp/libwaa-aacfix-noout.so:/tmp/host_stubs_player.so:/tmp/alsa_pace.so",
                "buserr": "/tmp/libwaa-aacfix-buserr.so:/tmp/host_stubs_player.so:/tmp/alsa_pace.so",
                # the zeroing stand-in in front of the adapter: its snd_pcm_writei hook sees the zeros
                "zero": "/tmp/alsa_pace.so:/tmp/libwaa-aacfix.so:/tmp/host_stubs_player.so",
                "oem": "/tmp/libwaa-aacfix.so:/tmp/oem/libpatch-aap_service.so:/tmp/host_stubs_player.so:/tmp/alsa_pace.so"}
    for name, pre in preloads.items():  # proot's qemu -E overrides LD_LIBRARY_PATH: set it inside the guest
        (work / f"env_{name}.sh").write_text(f"export HOME=/tmp LD_LIBRARY_PATH={libs} LD_PRELOAD={pre} "
                                             "WAA_CAPTURE=/tmp/capture.raw" + (" WAA_ZERO_MEDIA=1" if name == "zero" else "")
                                             + "\n"
                                             'exec "$@"\n')
    # GStreamer's plugin registry (HOME=/tmp) once, before the receiver's first session needs it: under qemu-user
    # its build takes longer than the phone's first exchange may wait
    (work / "env_gst.sh").write_text(f"export HOME=/tmp LD_LIBRARY_PATH={libs}\nexec \"$@\"\n")
    r = subprocess.run([args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", "/dev/null", "-q",
                        args.qemu, "/bin/sh", "/tmp/env_gst.sh", "/usr/bin/gst-inspect-0.10", "aacparse"],
                       env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True, timeout=900)
    if "aacparse" not in r.stdout:
        raise RuntimeError(f"GStreamer registry: {r.stdout[-500:]} {r.stderr[-500:]}")
    def exercise(label, kind, marker, sessions, attempt=None):
        case = output / (f"{label}-timed-{attempt.number}" if attempt else label)
        (work / "device-writes").unlink(missing_ok=True)
        (work / "codec-events").unlink(missing_ok=True)
        (work / "media-stop-windows").unlink(missing_ok=True)
        case.mkdir()
        (waa / "aac-selftest").unlink(missing_ok=True)
        if marker:
            (waa / "aac-selftest").write_text(marker)
        for p in (work / "waa-aac").glob("*") if (work / "waa-aac").exists() else ():
            p.unlink()
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        setup_script = work / f"env_{kind}.sh"
        # The paced (FLOORS) cases run with the instrumented environment in
        # both passes, so the product's own Stop record is checked in both
        # modes. Other attempt cases (floors only) need no instrument.
        if any(send in FLOORS for _, send, *_ in sessions):
            setup_script = work / "env_timed.sh"
            for leaf in ("rescue-stops", "hold-tail", "held-tail"):
                (work / leaf).unlink(missing_ok=True)
            setup_script.write_text(("export WAA_TEST_TAIL=1\n" if label == "mute-x3" else "") +
                                    ("export WAA_DEVICE_TRACE=/tmp/device-writes\n" if attempt else "") +
                                    (work / f"env_{kind}.sh").read_text().replace(
                                        "/tmp/host_stubs_player.so", "/tmp/codec_trace.so:/tmp/host_stubs_player.so"))
            setup_script.write_text(setup_script.read_text().replace(
                "LD_PRELOAD=", "LD_PRELOAD=/tmp/stop_trace.so:"))
        arm = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", f"{work}/dev:/dev",
               "-b", "/dev/null", "-b", "/dev/urandom", "-b", f"{work}/data:/data",
               "-b", f"{waa}:/data_persist/mx5-aa-dr/waa",
               "-b", f"{live}:/etc/aap_system_attributes_UCP.xml",  # the live file (stock offer) with the fixture PKI
               "-q", args.qemu]
        with ExitStack() as stack:
            env = {"PATH": os.defpath, "LC_ALL": "C", "WAA_REQUEST_Q": stack.enter_context(private_queue()),
                   "WAA_EVENT_Q": stack.enter_context(private_queue())}
            service_log, client_log = case / "service.log", case / "client.log"
            service = stack.enter_context(child(arm + ["/bin/sh", f"/tmp/{setup_script.name}", "/usr/bin/aap_service",
                                                       "disable_hm"], env, service_log))
            wait_log(service, service_log, "waiting for thread exit")
            client_env = dict(env, QEMU_SET_ENV="LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib,LD_PRELOAD=/tmp/host_stubs.so")
            client = stack.enter_context(child(arm + ["/tmp/receiver_client", str(port),
                                                      "derived2" if len(sessions) > 1 else "derived"],
                                               client_env, client_log))
            wait_log(client, client_log, "attributes 0\n")
            wait_log(service, service_log, f"IPaddress=127.0.0.1, Port no={port},")
            for n, (want, send, check, floors, what) in enumerate(sessions, 1):
                (work / "out_player.raw").unlink(missing_ok=True)
                (work / "capture.raw").unlink(missing_ok=True)
                peer = connect(port, 30)
                try:
                    peer.settimeout(60)  # the real players are built when the session starts: seconds under qemu
                    version_request(peer, 6 if kind == "oem" else 5)  # oem-aa-mod advertises GAL 1.6
                    hello = client_hello(peer)
                    wait_log(client, client_log, "start transport 2 result 0\n" if n == 1 else "restart transport 2 result 0\n")
                    tls, incoming, outgoing, auth = authenticate(peer, hello, work)
                    if auth != b"\x08\x00":
                        raise ValueError(f"{label}/{n}: expected successful AuthComplete, got {auth.hex()}")
                    response = discovery(peer, tls, incoming, outgoing)
                    (case / f"ServiceDiscoveryResponse.{n}.pb").write_bytes(response)
                    _, sinks = stream.services(response)
                    fps = [rate for _, codec, _, _, rate in sinks if codec == "H264_BP"]
                    want_fps = "FPS_30" if marker == PASS else "FPS_60"
                    if fps != [[want_fps]]:
                        raise RuntimeError(f"{label}/{n}: video frame rates {fps}, expected [[{want_fps}]]")
                    media = [(ch, c) for ch, c, s, a, _ in sinks if s == "MEDIA"]
                    audio = [a for ch, c, s, a, _ in sinks if s == "MEDIA"]
                    guidance = [(ch, c, a) for ch, c, s, a, _ in sinks if s == "GUIDANCE"]
                    if media != want or any(a != MEDIA48 for a in audio) or guidance != GUIDE:
                        raise RuntimeError(f"{label}/{n}: media sinks {media} {audio}, guidance {guidance}; want {want}")
                    link = Link(peer, tls, incoming, outgoing)
                    ch = want[0][0]
                    drive = Playback(work, send, bool(attempt)) if send in FLOORS else None
                    with attempt.watch() if attempt else nullcontext() as watch:
                        if send == "pcm":
                            stream_to(link, ch, 1, None, pcm[:60])
                        elif send == "aac-cfg":
                            stream_to(link, ch, 2, asc, units)
                        elif send == "aac-raw":  # Google's phone on an AAC-only sink: no codec-config message
                            stream_to(link, ch, 2, None, units, step=21333)
                        elif send == "pcm-into-aac":  # a phone that sets up PCM on the AAC-only sink
                            stream_to(link, ch, 1, None, pcm[:60])
                        elif send == "aac-stop-start":  # the phone pauses mid-stream and resumes (distinct tones)
                            play_script(link, ch, 2, [("u", units[:70]), ("restart",), ("u", units_b)], drive=drive)
                        elif send == "pause-early":
                            play_script(link, ch, 2, [("u", units[:47]), ("restart",), ("u", units_b)], drive=drive)
                        elif send == "x3":
                            play_script(link, ch, 2, [("u", units[:40]), ("restart",), ("u", units_b[:40]), ("restart",),
                                                      ("u", units[40:80]), ("restart",), ("u", units_b[40:])], drive=drive)
                        elif send == "three-gap":
                            play_script(link, ch, 2, [("u", units[:3]), ("gap", 6), ("u", units[3:])], drive=drive)
                        elif send == "five":
                            play_script(link, ch, 2, [("u", units[:5]), ("restart",), ("u", units)], drive=drive)
                        elif send == "gap4":
                            play_script(link, ch, 2, [("u", units[:20]), ("gap", 4), ("u", units[20:])])
                        elif send == "silence":
                            play_script(link, ch, 2, [("u", sil + sil)])
                        elif send == "silence9":
                            play_script(link, ch, 2, [("u", sil * 3)])
                        elif send == "aac-raw3":
                            play_script(link, ch, 2, [("u", units * 3)])
                        elif send == "aac-raw6":
                            play_script(link, ch, 2, [("u", units * 6)])
                        elif send == "burst188":
                            play_script(link, ch, 2, [("u", units[:20]), ("gap", 4), ("burst", (units * 2)[20:208]),
                                                      ("u", units)], drive=drive)
                        elif send == "quiet":
                            play_script(link, ch, 2, [("u", quiet)])
                finally:
                    peer.close()  # the phone's drop (one per session; the client restarts the transport)
                if n < len(sessions):
                    wait_log(client, client_log, "stop result 0\n")
                log = service_log.read_text(errors="replace")
                setup = f"Setup callback for StreamType=AAP_AUDIO_STREAM_MEDIA. CodecType={1 if send in ('pcm', 'pcm-into-aac') else 2}"
                if setup not in log:
                    raise RuntimeError(f"{label}/{n}: the receiver did not log {setup!r}")
                st = state(work / "waa-aac/state")
                sw = (work / "waa-aac/chswap").read_text().split() if (work / "waa-aac/chswap").exists() else []
                out = (work / "out_player.raw").read_bytes() if (work / "out_player.raw").exists() else b""
                (case / f"out_player.{n}.raw").write_bytes(out)
                (case / f"state.{n}").write_text(" ".join(f"{k}={v}" for k, v in st.items()) + "\n")
                capture = work / "capture.raw"
                raw = capture.read_bytes() if capture.exists() else None
                cap = bands(raw) if raw is not None else {}
                sec, hz = tone(out)
                keys = ("offer", "offer_why", "advert", "path", "own_units", "own_pcm", "own_first_ms", "own_err",
                        "rescued", "switch", "verdict", "wrapped", "defaulted", "oversize", "playing", "slot_moved",
                        "gen", "sess", "switch_why", "verdict_why", "win_units", "win_out", "resc_ok", "resc_wait",
                        "own_drop", "own_cpu_ms", "first_write_ms", "own_aff", "own_rebuild", "own_nz", "dev_nz",
                        "own_q_max", "stop_ms_max", "own_sched", "own_skip")
                summary = " ".join(f"{k}={st.get(k)}" for k in keys if k in st)
                if send == "silence9":
                    # The content check is functional; the captured length is a
                    # physical floor (it shrinks when the machine starves the
                    # chain inside the capture window). The message says which
                    # half failed: no capture, or non-zero bytes in it.
                    data = raw or b""
                    nonzero = len(data) - data.count(0)
                    first = len(data) - len(data.lstrip(b"\0")) if nonzero else -1
                    assert raw and not nonzero, (
                        f"{label}/{n}: encoded silence at routed device: capture "
                        f"{'file missing' if raw is None else f'{len(data)} bytes'}, {nonzero} non-zero bytes, "
                        f"the first at byte {first}; {summary}")
                    floors = floors + [("silence captured frames", len(raw) // 4, 4800, operator.ge)]
                if drive and attempt:
                    drive.physical_result(label, attempt, watch, raw or b"", bands)
                if not check(sec, hz, st, sw, cap):
                    raise RuntimeError(f"{label}/{n}: {what}: NOT met: media {media}, {sec:.2f} s at {hz:.0f} Hz, capture {cap}, "
                                       f"chswap {sw}, {summary}")
                if drive and not attempt and drive.stops:
                    check_stop_records(f"{label}/{n}", drive)
                # The functional check is mandatory in both modes; the amount
                # floors are scored: not-judged beside them in shared mode,
                # judged in the lane. A floor whose tuple carries a trailing
                # True is itself functional: a product record (a count or a
                # bound) that must hold in both modes.
                scorer = attempt if attempt is not None else Attempt(1, False)
                for floor in floors:
                    what, value, limit, compare, *functional = floor
                    measured = value(sec, hz, st, sw, cap) if callable(value) else value
                    if functional and functional[0]:
                        assert compare(measured, limit), \
                            f"{label}/{n} {what}: {measured} not {compare.__name__} {limit}"
                        continue
                    scorer.score(f"{label}/{n} {what}", measured, limit, compare,
                                 watch=watch if attempt is not None else None)
                print(f"PASS {label}/{n} video {want_fps}: {what}: media {media}, guidance PCM ch5; the tone {sec:.2f} s at {hz:.0f} Hz; "
                      f"capture {cap}; "
                      f"{summary}; chswap {' '.join(sw[:1])}", flush=True)

    for label, kind, marker, sessions in CASES:
        # Every session carries its floor list (empty when F-only); paced
        # FLOORS cases and floor-bearing cases are both judged in the lane
        # attempt pass.
        floored = any(send in FLOORS for _, send, *_ in sessions) or any(session[3] for session in sessions)
        if not args.physical_only:
            exercise(label, kind, marker, sessions)
        if floored:
            def measure(attempt):
                exercise(label, kind, marker, sessions, attempt)
            physical_attempts(measure)
