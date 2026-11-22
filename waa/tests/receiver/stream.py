"""Stream-mode cases of the receiver gate: what the STOCK receiver advertises for the attribute file the
shim hands on (waa/shim/CONTROL.md "Stream mode").

For each base attribute XML (the stock UCP file and oem-aa-mod 0.10.0's UCP file, which the owner's car
runs: aa-dr/private-data/vehicle-logs/cmu-20261025 jci/sm/sm.conf preloads oem-aa-mod), the base itself
(stock) and the installer's own derivation (aac; waa/tests/stream_derive.py runs aa-dr/packaging/common.sh
waa_derive) go through the real aap_service: TLS with fixture identities, then ServiceDiscoveryResponse.
Asserted per case: no XML error in the receiver's log; video FPS_60 in both; the media sinks: PCM
48 kHz/16/2 on MEDIA only (stock) or also AAC_LC 48 kHz/16/2 on MEDIA (aac); every service of the stock
case byte-identical in the aac case (the AAC sink is the only addition). The derived file itself differs
from the live file in the header line and the media type line only (the video settings byte for byte).

The credentials are pointed at the run's fixture identities by a text substitution of three element
values (an ElementTree rewrite of oem-aa-mod's file is not what the car parses); the derivation then
reads that file as the live file, exactly as on the car.
"""
from contextlib import ExitStack
import os
from pathlib import Path
import re
import socket
import struct
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from stream_derive import derive  # noqa: E402

# Field numbers: the public Android Auto protocol descriptions (aasdk/openauto .proto files).
CODEC = {1: "PCM", 2: "AAC_LC", 3: "H264_BP", 4: "AAC_LC_ADTS"}
FPS = {1: "FPS_60", 2: "FPS_30"}
STREAM = {1: "GUIDANCE", 2: "SYSTEM", 3: "MEDIA", 4: "TELEPHONY"}


def _varint(data, pos):
    value = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        value |= (byte & 127) << shift
        if byte < 128:
            return value, pos
        shift += 7


def _fields(data):
    pos = 0
    while pos < len(data):
        tag, pos = _varint(data, pos)
        wire, number = tag & 7, tag >> 3
        if wire == 0:
            value, pos = _varint(data, pos)
        elif wire == 1:
            value, pos = struct.unpack_from("<Q", data, pos)[0], pos + 8
        elif wire == 5:
            value, pos = struct.unpack_from("<I", data, pos)[0], pos + 4
        elif wire == 2:
            size, pos = _varint(data, pos)
            value, pos = data[pos:pos + size], pos + size
        else:
            raise ValueError(f"wire type {wire}")
        yield number, value


def services(response):
    """{channel: raw service bytes} and [(channel, codec, stream, audio configs, video fps list)]."""
    raw, sinks = {}, []
    for number, service in _fields(response):
        if number != 1:
            continue
        items = list(_fields(service))
        channel = next(v for n, v in items if n == 1)
        raw[channel] = service
        for n, sink in items:
            if n != 3:
                continue
            codec = stream = None
            audio, fps = [], []
            for k, v in _fields(sink):
                if k == 1:
                    codec = CODEC.get(v, v)
                elif k == 2:
                    stream = STREAM.get(v, v)
                elif k == 3:
                    audio.append(tuple(sorted(dict(_fields(v)).items())))
                elif k == 4:
                    fps.append(FPS.get(dict(_fields(v)).get(2), None))
            sinks.append((channel, codec, stream, audio, fps))
    return raw, sinks


def fixture_text(base):
    text = Path(base).read_text()
    for tag, name in (("root_cert_file", "ca.pem"), ("client_cert_file", "receiver.pem"),
                      ("private_key_file", "receiver.key")):
        text, n = re.subn(f"<{tag}>[^<]*</{tag}>", f"<{tag}>/tmp/{name}</{tag}>", text)
        if n != 1:
            raise ValueError(f"{base}: {tag} occurs {n} times")
    return text


PCM_MEDIA = ("PCM", "MEDIA", [((1, 48000), (2, 16), (3, 2))])
AAC_MEDIA = ("AAC_LC", "MEDIA", [((1, 48000), (2, 16), (3, 2))])


def check(label, mode, sinks, raw, stock_raw):
    media = sorted((c, s, a) for _, c, s, a, _ in sinks if s == "MEDIA")
    video = [f for _, c, _, _, f in sinks if c == "H264_BP"]
    want_fps = "FPS_60"
    want_media = sorted([PCM_MEDIA] + ([AAC_MEDIA] if mode == "aac" else []))
    if video != [[want_fps]]:
        raise RuntimeError(f"{label}: video frame rates {video}, expected [[{want_fps}]]")
    if media != want_media:
        raise RuntimeError(f"{label}: media sinks {media}, expected {want_media}")
    if stock_raw is not None:
        extra = sorted(set(raw) - set(stock_raw))
        changed = sorted(c for c in raw if c in stock_raw and raw[c] != stock_raw[c])
        gone = sorted(set(stock_raw) - set(raw))
        aac_ch = [c for c, k, s, *_ in sinks if k == "AAC_LC"]
        if gone or changed or extra != (aac_ch if mode == "aac" else []):
            raise RuntimeError(f"{label}: services differ from stock beyond the stream mode: "
                               f"changed {changed} added {extra} removed {gone}")
    return (f"video {want_fps}, media "
            + " + ".join(f"{c} ch{ch}" for ch, c, s, *_ in sinks if s == "MEDIA"))


def run(args, work, output, run_session):
    """run_session(label, fixture_xml_text) -> (ServiceDiscoveryResponse bytes, receiver log text)."""
    bases = {"stock-ucp": args.stock / "etc/aap_system_attributes_UCP.xml",
             "oem-aa-mod-ucp": Path(args.oem_xml)}
    for name, base in bases.items():
        live = work / f"{name}.live.xml"
        live.write_text(fixture_text(base))
        stock_raw = None
        for mode in ("stock", "aac"):
            label = f"stream-{name}-{mode}"
            if mode == "stock":
                text = live.read_text()
            else:
                text = derive(live, mode, work / f"{label}.xml").read_text()
                if text.count("<!-- waa-derived mode=" + mode + " ") != 1:
                    raise RuntimeError(f"{label}: the derived file has no header")
                a, b = live.read_text().splitlines(), text.splitlines()
                b = [x for x in b if not x.startswith("<!-- waa-derived ")]
                diff = [(x, y) for x, y in zip(a, b) if x != y]
                if len(a) != len(b) or len(diff) != 1 or diff[0][1].strip() != "<type>AAC_LC_48KHZ_2</type>":
                    raise RuntimeError(f"{label}: the derived file differs beyond the media type: {diff[:3]}")
            response, log = run_session(label, text)
            bad = [l for l in log.splitlines() if "Failed to get the config from XML" in l or "Invalid tag" in l]
            if bad:
                raise RuntimeError(f"{label}: the receiver rejected the attribute file: {bad[:3]}")
            raw, sinks = services(response)
            what = check(label, mode, sinks, raw, stock_raw)
            if mode == "stock":
                stock_raw = raw
            print(f"PASS {label} {what}; no XML error; other services identical to stock", flush=True)
