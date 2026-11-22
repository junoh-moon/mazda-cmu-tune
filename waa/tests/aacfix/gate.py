"""aacfix gate: the product adapter (waa/aacfix, built by its Makefile) in front of the STOCK media player
(libaap_adplayer.so, GStreamer 0.10, the Freescale AAC decoder) under qemu-user on the stock rootfs.

Cases (the decoded audio goes to the ALSA stand-in, a raw file; a tone near 1 kHz must come out; its zero-crossing estimate reads about 1.09 kHz on the decoded output):
  A  raw access units, no adapter          -> no tone (the stock failure this adapter exists for)
  B  raw access units, adapter             -> the tone; state: configs=1, wrapped=all units, playing, no error,
                                              the first audio after the Start stamped (unit_ms)
  B4 raw access units, Stop, Start, no more audio, adapter -> no first audio for the latest Start
  C  ADTS frames, no adapter               -> the tone (the decoder itself works)
  D  ADTS frames, adapter                  -> the tone; frames passed as they came (adts=all, wrapped=0)
  E  raw access units without the codec configuration, adapter -> framed with the advertised format (AAC-LC,
     48 kHz, 2 channels: the receiver's only AAC media sink, AAC_LC_48KHZ_2), the tone, counted defaulted=1
     (open-headunit, which has real AAC sessions, starts its decoder from the advertised format the same way)
  E2 a 44.1 kHz AAC-LC configuration (12 10) + the units -> the configuration wins over the default: asc=1210,
     defaulted=0, every unit wrapped (the ADTS header carries its rate; the decoded samples are the same)
  E3 an HE-AAC configuration (object type 5: 2b 10) + the units -> not taken (bad_config=1), units passed raw
     and counted no_config, nothing defaulted: no LC header is put on audio that is not LC
  F  config + one 2-byte access unit that parses like a configuration + units, adapter -> the 2-byte
     unit is wrapped (configs=1): only the first buffer after a start can be the configuration
  P  PCM, with and without the adapter     -> the same bytes as far as both played; the adapter counts nothing
     but the PCM media player, its pushes and their bytes. This is a stock-mode start (wireless on, the
     adapter preloaded, one PCM media player): the adapter must be transparent there
  G  raw access units with two known arrival gaps (about 0.7 s and 1.3 s), adapter -> both measured
  H  raw access units, a Stop/Start pause, adapter -> the pause is not an arrival gap
  Q  PCM with a known arrival gap (about 1.1 s), adapter -> measured on the PCM media player
  M  aac-mode start as the stock receiver builds it: a PCM and an AAC media player on ONE configuration block
     (its codec word ends as AAC), 8192-byte PCM frames pushed to the PCM player (the owner's Galaxy S25,
     2026-11-23). Without the adapter: silence, the car's own rows (the stock library's one activation slot per
     stream holds the AAC player, started last: "AudioActive. IsPlayed=0", "Active request denay"). With the
     adapter: the tone (its slot repair puts the played player in the slot before the activation), nothing taken
     or wrapped, counted as PCM media, armed=1 slot_moved=1
  M2 the same block, PCM built first, the phone's AAC (ADTS frames) to the AAC player: the tone with and without
     the adapter, slot_moved=0 (the AAC player already holds the slot)
  M3 the block with the AAC player built first, ADTS frames to it: silence without the adapter (the mirror of M),
     the tone with it, slot_moved=1
  M4 AAC built first, PCM to the PCM player (built last): the tone with and without the adapter, slot_moved=0
  L  one PCM media player, the audio manager's AudioActive BEFORE the play request: the stock library recovers
     (it moves the slot's player to PLAYING even when it was not played yet), the tone without the adapter
  M5 as M, AudioActive before play: silence without the adapter; with it the tone, as in L: the repair moves the
     slot and, because the other player was already activated, activates the played one (reactivated=1)
  O  the offer guard with the slot repair armed (xmlopen.c maps the stock library like aap_service): the
     installer's derived attribute file at its car path opens as itself, twice, and the state says offer=aac
     armed=1 first=pcm (chswap leaves an executable that is not aap_service alone: "skip why=exe"); the unarmed
     guard (the live file opened instead) is in S
  K  as B (raw units + configuration) and K2 as M (PCM to the PCM player of two on one block), with oem-aa-mod
     0.10.0's libpatch-aap_service.so preloaded after the adapter as on the owner's car (its push_buffer,
     sem_timedwait and snd_pcm_* hooks; its libpatch.conf beside it): the tone, the same counts
  S  host_slots.c: the adapter built for the host in front of standin.c, a player object at a fixed address
     (a replacement player at the same address, which the qemu allocator does not reproduce), and the offer
     guard unarmed
Arrival gaps are checked against the driver's own clock, not against the planned sleeps: the driver records
CLOCK_MONOTONIC just before and after each push (pushes.txt), and the adapter reads the same clock inside the
push, so every gap the adapter can have measured lies in a known interval (plus 1 ms for its truncation to
ms). Counts and the longest gap must fall inside the intervals these bounds allow, whatever the host's load;
byte totals are exact. The adapter publishes its state at most about once a second (unchanged), so the state
read after a case holds the counts up to some push: every check is made over the arrivals it counts.
The driver overwrites its buffer right after each push (as aap_service frees its work item): B decoding
the tone pins that the stock push copies the bytes before it returns (the adapter's copy is on its stack).
Fixture: tone-1khz-48k-stereo.aac, our own 1 kHz sine (ffmpeg 6.1.1:
  ffmpeg -f lavfi -i sine=frequency=1000:sample_rate=48000:duration=3 -ac 2 -c:a aac -profile:a aac_low
         -b:a 128k -f adts tone-1khz-48k-stereo.aac).
"""
import argparse
import array
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
AACFIX = HERE.parent.parent / "aacfix"
AACFIX_SOURCES = sorted(p.name for p in AACFIX.glob("*.c"))  # the library's sources (its Makefile builds them all)
ARM = ["-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror", "-march=armv7-a", "-mfpu=neon",
       "-mfloat-abi=softfp", "-marm"]
ASOUND = ('pcm.androidautoMainAudio { type file slave.pcm "null" file "/tmp/out.raw" format "raw" }\n'
          'pcm.null { type null }\n')


def adts_frames(data):
    """ADTS stream -> (AudioSpecificConfig, [raw access units], [ADTS frames])."""
    raw, adts, pos, asc = [], [], 0, None
    while pos + 7 <= len(data):
        if data[pos] != 0xFF or data[pos + 1] & 0xF0 != 0xF0:
            raise ValueError(f"no ADTS sync at {pos}")
        head = 7 if data[pos + 1] & 1 else 9
        length = ((data[pos + 3] & 3) << 11) | (data[pos + 4] << 3) | (data[pos + 5] >> 5)
        if asc is None:
            profile, sfi = (data[pos + 2] >> 6) + 1, (data[pos + 2] >> 2) & 15
            ch = ((data[pos + 2] & 1) << 2) | (data[pos + 3] >> 6)
            asc = ((profile << 11) | (sfi << 7) | (ch << 3)).to_bytes(2, "big")
        raw.append(data[pos + head:pos + length])
        adts.append(data[pos:pos + length])
        pos += length
    return asc, raw, adts


def records(path, items):
    path.write_bytes(b"".join(struct.pack("<I", len(x)) + x for x in items))
    return path


def tone(raw):
    """(seconds of non-zero audio, dominant frequency) of s16le stereo 48 kHz."""
    a = array.array("h")
    a.frombytes(raw[:len(raw) // 4 * 4])
    left = [x for x in a[0::2] if x]
    if len(left) < 4800:
        return len(left) / 48000, 0
    zc = sum(1 for i in range(1, len(left)) if (left[i - 1] < 0) != (left[i] < 0))
    return len(left) / 48000, zc / 2 / (len(left) / 48000)


def state(work):
    p = work / "waa-aac/state"
    if not p.exists():
        return {}
    return dict(kv.split("=", 1) for kv in p.read_text().split())


GAP_SHORT, GAP_LONG = 200, 1000  # the adapter's two gap classes (waa/aacfix/README.md)


def pushes(work):
    """pushes.txt -> segments (split at each Stop/Start) of (before_us, after_us, size)."""
    segs = [[]]
    for line in (work / "pushes.txt").read_text().splitlines():
        w = line.split()
        if w[0] == "r":
            segs.append([])
        else:
            segs[-1].append((int(w[1]), int(w[2]), int(w[3])))
    return segs


def measured(segs, config_first, n):
    """The first n arrivals the adapter measured (a configuration is none), per segment: the adapter publishes
    at most about once a second, so its state holds the counts up to some push; n = its arrival count."""
    out, left = [], n
    for seg, cfg in zip(segs, config_first):
        m = (seg[1:] if cfg else seg)[:max(left, 0)]
        left -= len(m)
        out.append(m)
    return out


def gap_check(segs, st, config_first, n):
    """What the adapter's gap fields may be, from the driver's clock, over the first n arrivals.
    config_first[i]: segment i starts with a codec configuration (taken by the adapter, not an arrival).
    Returns (failures, summary)."""
    ivs, lo_sum, hi_sum = [], 0, 0
    for m in measured(segs, config_first, n):
        for a, b in zip(m, m[1:]):
            ivs.append(((b[0] - a[1]) / 1000 - 1, (b[1] - a[0]) / 1000 + 1, b))
        if len(m) > 1:
            lo_sum += (m[-1][0] - m[0][1]) / 1000 - 1
            hi_sum += (m[-1][1] - m[0][0]) / 1000 + 1
    got = {k: int(st.get(k, -1)) for k in ("gap200", "gap1000", "gap_max", "gap_at", "audio_ms")}
    if not ivs:
        return [f"no measured intervals in the first {n} arrivals: {got}"], ""
    bad = []
    for key, t in (("gap200", GAP_SHORT), ("gap1000", GAP_LONG)):
        least, most = sum(lo >= t for lo, _, _ in ivs), sum(hi >= t for _, hi, _ in ivs)
        if not least <= got[key] <= most:
            bad.append(f"{key}={got[key]} outside {least}..{most}")
    top_lo, top_hi = max(lo for lo, _, _ in ivs), max(hi for _, hi, _ in ivs)
    if not top_lo <= got["gap_max"] <= top_hi:
        bad.append(f"gap_max={got['gap_max']} outside {top_lo:.1f}..{top_hi:.1f}")
    if not any(lo <= got["gap_max"] <= hi and b[0] // 1000 <= got["gap_at"] <= b[1] // 1000 for lo, hi, b in ivs):
        bad.append(f"gap_at={got['gap_at']} is not the arrival that ended a gap of {got['gap_max']} ms")
    if not lo_sum <= got["audio_ms"] <= hi_sum:
        bad.append(f"audio_ms={got['audio_ms']} outside {lo_sum:.0f}..{hi_sum:.0f}")
    lows = sorted(lo for lo, _, _ in ivs)
    return bad, (f"{n} arrivals published of {sum(len(x) for x in measured(segs, config_first, 10**9))}, "
                 f"{len(ivs)} intervals, driver-side longest {top_lo:.0f}..{top_hi:.0f} ms, next longest "
                 f"{lows[-2] if len(lows) > 1 else 0:.0f} ms, median {lows[len(lows) // 2]:.1f} ms; adapter {got}")


def sent(segs, config_first, n):
    """Payload bytes of the first n arrivals."""
    return sum(x[2] for m in measured(segs, config_first, n) for x in m)


def pause(ms):
    return struct.pack("<II", 0xFFFFFFFC, ms)


def host_slots(work, report):
    """host_slots.c: the adapter built for the host in front of standin.c (a fixed player address)."""
    host = work / "host"
    (host / "state").mkdir(parents=True, exist_ok=True)
    (host / "state").chmod(0o700)  # the adapter publishes only into a private directory
    flags = ["-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror"]
    subprocess.run(["cc", *flags, "-fPIC", "-shared", "-o", str(host / "libaap_adplayer.so"), str(HERE / "standin.c")],
                   check=True)
    for d in ("waa", "etc"):
        (host / d).mkdir(exist_ok=True)
    (host / "waa/aap-ucp.aac.xml").write_text("DERIVED\n")
    (host / "etc/aap_system_attributes_UCP.xml").write_text("LIVE\n")
    subprocess.run(["cc", *flags, "-fPIC", "-shared", f'-DWAA_AAC_DIR="{host / "state"}"',
                    f'-DWAA_STREAM_DIR="{host / "waa"}"', f'-DWAA_ETC_DIR="{host / "etc"}"', "-o",
                    str(host / "libwaa-aacfix.so"), *[str(AACFIX / c) for c in AACFIX_SOURCES], "-ldl",
                    "-lpthread"], check=True)
    subprocess.run(["cc", *flags, "-rdynamic", "-o", str(host / "host_slots"), str(HERE / "host_slots.c"),
                    f"-L{host}", "-laap_adplayer", f"-Wl,-rpath,{host}", "-ldl"], check=True)
    r = subprocess.run([str(host / "host_slots"), str(host / "state"), str(host / "waa/aap-ucp.aac.xml"),
                        str(host / "etc/aap_system_attributes_UCP.xml")], capture_output=True, text=True, timeout=60,
                       env={"PATH": "/usr/bin:/bin", "LD_PRELOAD": str(host / "libwaa-aacfix.so")})
    (report / "S_host_slots.log").write_text(r.stdout + r.stderr)
    return r.returncode == 0 and "SLOTS PASS" in r.stdout, r.stdout + r.stderr


def run_case(args, work, report, name, frames, codec, adapter, extra=(), oem=False):
    for p in (work / "out.raw", work / "waa-aac/state", work / "pushes.txt"):
        if p.exists():
            p.unlink()
    pre = "/tmp/alsa_pace.so" + (":/tmp/libwaa-aacfix.so" if adapter else "") + (":/tmp/oem/libpatch-aap_service.so" if oem else "")
    libs = "/jci/lib:/usr/lib/imx-mm/audio-codec:/usr/lib/imx-mm/parser:/usr/lib:/lib"
    (work / "env.sh").write_text(f"export HOME=/tmp LD_LIBRARY_PATH={libs} LD_PRELOAD={pre}\nexec \"$@\"\n")
    cmd = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", f"{work}/data:/data",
           "-b", "/dev/null", "-b", "/dev/urandom", "-q", args.qemu, "/bin/sh", "/tmp/env.sh", "/tmp/player",
           f"/tmp/{frames.name}", "androidautoMainAudio", str(codec), *extra]
    r = subprocess.run(cmd, env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True, timeout=300,
                       start_new_session=True)
    (report / f"{name}.log").write_text(r.stdout + r.stderr)
    if "TEST stop" not in r.stdout:
        raise RuntimeError(f"{name}: the player did not finish (rc={r.returncode})\n{r.stdout[-1500:]}")
    out = (work / "out.raw").read_bytes() if (work / "out.raw").exists() else b""
    return out, state(work), r.stdout


def main():
    ap = argparse.ArgumentParser()
    for n in ("stock", "qemu", "proot", "cross", "oem"):
        ap.add_argument("--" + n, required=True)
    ap.add_argument("--output", type=Path)
    args = ap.parse_args()
    args.stock = Path(args.stock).resolve()
    with tempfile.TemporaryDirectory(prefix="waa-aacfix-") as name:
        work = Path(name)
        report = args.output or work / "report"
        report.mkdir(parents=True, exist_ok=True)
        (work / "data").mkdir()
        (work / "data/asound.conf").write_text(ASOUND)
        (work / "oem").mkdir()  # the library and its configuration side by side, as on the car
        shutil.copy(Path(args.oem) / "libpatch-aap_service.so", work / "oem/libpatch-aap_service.so")
        shutil.copy(Path(args.oem) / "resources/libpatch.conf", work / "oem/libpatch.conf")
        cc = args.cross + "gcc"
        subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work}", f"CROSS_COMPILE={args.cross}"], check=True)
        subprocess.run([cc, *ARM, "-fPIC", "-shared", "-o", str(work / "alsa_pace.so"), str(HERE / "alsa_pace.c"),
                        "-ldl"], check=True)
        lib = args.stock / "usr/lib"
        subprocess.run([cc, *ARM, "-o", str(work / "player"), str(HERE / "player.c"), f"-L{lib}",
                        f"-L{args.stock}/jci/lib", "-Wl,--no-as-needed", "-laap_adplayer",
                        # the libraries aap_service links for the player (its NEEDED list)
                        *[str(lib / n) for n in ("libgstreamer-0.10.so.0", "libgstbase-0.10.so.0",
                                                 "libgstapp-0.10.so.0", "libgobject-2.0.so.0", "libglib-2.0.so.0",
                                                 "libgthread-2.0.so.0", "libgmodule-2.0.so.0", "libasound.so.2")],
                        "-Wl,--allow-shlib-undefined",
                        f"-Wl,-rpath-link,{lib}:{args.stock}/lib:{args.stock}/jci/lib"], check=True)
        subprocess.run([cc, *ARM, "-o", str(work / "xmlopen"), str(HERE / "xmlopen.c"), f"-L{lib}",
                        f"-L{args.stock}/jci/lib", "-Wl,--no-as-needed", "-laap_adplayer",
                        *[str(lib / n) for n in ("libgstreamer-0.10.so.0", "libgstbase-0.10.so.0",
                                                 "libgstapp-0.10.so.0", "libgobject-2.0.so.0", "libglib-2.0.so.0",
                                                 "libgthread-2.0.so.0", "libgmodule-2.0.so.0", "libasound.so.2")],
                        "-Wl,--allow-shlib-undefined",
                        f"-Wl,-rpath-link,{lib}:{args.stock}/lib:{args.stock}/jci/lib"], check=True)
        asc, raw, adts = adts_frames((HERE / "tone-1khz-48k-stereo.aac").read_bytes())
        print(f"fixture: {len(raw)} access units, AudioSpecificConfig {asc.hex()}", flush=True)
        f_raw = records(work / "raw.frames", [asc] + raw)
        f_adts = records(work / "adts.frames", adts)
        f_nocfg = records(work / "nocfg.frames", raw)
        f_cfg441 = records(work / "cfg441.frames", [bytes.fromhex("1210")] + raw)
        f_he = records(work / "he.frames", [bytes.fromhex("2b10")] + raw[:40])
        f_two = records(work / "two.frames", [asc, asc] + raw[:20])
        f_resume = work / "resume.frames"  # the configuration once, then a Stop/Start without it
        f_resume.write_bytes(records(work / "resume1.frames", [asc] + raw[:70]).read_bytes() + struct.pack("<I", 0xFFFFFFFF)
                             + records(work / "resume2.frames", raw[70:]).read_bytes())
        pcm = array.array("h", [int(8000 * math.sin(2 * math.pi * 440 * i / 48000)) for i in range(48000 * 2)
                                for _ in (0, 1)]).tobytes()
        f_pcm = records(work / "pcm.frames", [pcm[i:i + 4096] for i in range(0, len(pcm), 4096)])
        fails = []

        def need(cond, what):
            print(("PASS " if cond else "FAIL ") + what, flush=True)
            if not cond:
                fails.append(what)

        ok, text = host_slots(work, report)
        need(ok, "S the adapter's player slots on the host (standin.c, fixed player address):\n" + text.strip())
        # O: the offer guard, armed
        (work / "waa").mkdir()
        (work / "waa/aap-ucp.aac.xml").write_text("DERIVED\n")
        for p in (work / "waa-aac/state", work / "waa-aac/chswap"):
            if p.exists():
                p.unlink()
        libs = "/jci/lib:/usr/lib:/lib"
        (work / "env.sh").write_text(f"export HOME=/tmp LD_LIBRARY_PATH={libs} LD_PRELOAD=/tmp/libwaa-aacfix.so\n"
                                     'exec "$@"\n')
        r = subprocess.run([args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp",
                            "-b", f"{work}/waa:/data_persist/mx5-aa-dr/waa", "-b", "/dev/null", "-q", args.qemu,
                            "/bin/sh", "/tmp/env.sh", "/tmp/xmlopen", "/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml"],
                           env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True, timeout=120,
                           start_new_session=True)
        (report / "O_offer_armed.log").write_text(r.stdout + r.stderr)
        st = state(work)
        sw = (work / "waa-aac/chswap").read_text().split() if (work / "waa-aac/chswap").exists() else []
        need(r.stdout.count("TEST xml DERIVED") == 2 and st.get("offer") == "aac" and st.get("first") == "pcm"
             and st.get("armed") == "1" and sw[:2] == ["skip", "why=exe"],
             f"O the derived attribute file with the slot repair armed: opened as itself twice, offer=aac first=pcm, "
             f"chswap {sw}: {r.stdout.strip()} {st}")
        n = len(raw)
        out, st, _ = run_case(args, work, report, "A_raw_stock", f_raw, 1, False)
        sec, hz = tone(out)
        need(sec < 0.5 and not st, f"A raw units, stock player: no tone ({sec:.2f} s at {hz:.0f} Hz), no adapter state")
        out, st, _ = run_case(args, work, report, "B_raw_aacfix", f_raw, 1, True)
        sec, hz = tone(out)
        need(sec > 1.5 and 900 < hz < 1150, f"B raw units + aacfix: the tone ({sec:.2f} s at {hz:.0f} Hz)")
        need(int(st.get("unit_ms", 0)) >= int(st.get("start_ms", 1)) > 0,
             f"B the first audio after the Start is stamped (unit_ms after start_ms): {st}")
        need(st.get("configs") == "1" and st.get("wrapped") == str(n) and st.get("push_fail") == "0"
             and st.get("errors") == "0" and int(st.get("playing", 0)) >= 1 and st.get("starts") == "1"
             and st.get("aac_players") == "1" and st.get("resolved") == "1" and st.get("no_config") == "0"
             and st.get("asc") == asc.hex() and st.get("defaulted") == "0",
             f"B state: one start, config taken ({asc.hex()}), {n} units wrapped, PLAYING seen, no error: {st}")
        # The stock receiver hands the phone's configuration to the player once (its pending work item is
        # dropped after the first Start), so a resumed stream may come without it: the adapter keeps the
        # player's last valid configuration. Checked on the adapter's counts, not on the sound: in this
        # harness the stock player's own Stop/Start resumes only partly with ANY input (ADTS frames and no
        # adapter: 1.01 s of the 2.5 s; PCM: 272640 of 384000 bytes), and after its bus error fewer units
        # reach the push at all (120 of 142 here).
        out, st, _ = run_case(args, work, report, "K_raw_aacfix_oem", f_raw, 1, True, oem=True)
        sec, hz = tone(out)
        need(sec > 1.5 and 900 < hz < 1150 and st.get("configs") == "1" and st.get("wrapped") == str(n)
             and st.get("push_fail") == "0" and st.get("errors") == "0" and int(st.get("playing", 0)) >= 1,
             f"K raw units + aacfix + oem-aa-mod (car order): the tone ({sec:.2f} s at {hz:.0f} Hz): {st}")
        out, st, _ = run_case(args, work, report, "B2_resume_aacfix", f_resume, 1, True)
        need(st.get("starts") == "2" and st.get("configs") == "1" and st.get("bad_config") == "0"
             and st.get("no_config") == "0" and int(st.get("wrapped", 0)) > 70,
             f"B2 Stop/Start without a new configuration: the units after it are wrapped with the kept one "
             f"(70 before it), none passes raw: {st}")
        # After a Stop the stock push answers -2 until the audio manager has activated the player again: it
        # keeps the buffer for later (its bufferingGstBuf list). That is the stock player's ordinary bridge,
        # not a failed push.
        f_late = work / "late.frames"
        f_late.write_bytes(records(work / "late1.frames", [asc] + raw[:70]).read_bytes() + struct.pack("<I", 0xFFFFFFFE)
                           + records(work / "late2.frames", raw[70:80]).read_bytes() + struct.pack("<I", 0xFFFFFFFD)
                           + records(work / "late3.frames", raw[80:]).read_bytes())
        out, st, _ = run_case(args, work, report, "B3_late_active_aacfix", f_late, 1, True)
        need(st.get("starts") == "2" and st.get("push_fail") == "0" and st.get("no_config") == "0"
             and int(st.get("wrapped", 0)) > 70 and int(st.get("push_wait", 0)) > 0 and st.get("wait_run") == "0",
             f"B3 data before the audio manager's activation after a Stop/Start: kept for later by the stock "
             f"push, not counted as a failed push but in push_wait, the run ended by later accepted pushes: {st}")
        # A Start with no audio after music: the latest Start has no first audio (the daemon owes no PLAYING)
        f_empty = work / "empty.frames"
        f_empty.write_bytes(records(work / "empty1.frames", [asc] + raw[:40]).read_bytes() + struct.pack("<I", 0xFFFFFFFF))
        out, st, _ = run_case(args, work, report, "B4_empty_start_aacfix", f_empty, 1, True)
        need(st.get("starts") == "2" and st.get("unit_ms") == "0" and int(st.get("start_ms", 0)) > 0,
             f"B4 music, Stop, then a Start with no audio: no first audio for the latest Start: {st}")
        out, st, _ = run_case(args, work, report, "C_adts_stock", f_adts, 1, False)
        sec, hz = tone(out)
        need(sec > 1.5 and 900 < hz < 1150, f"C ADTS frames, stock player: the tone ({sec:.2f} s at {hz:.0f} Hz)")
        out, st, _ = run_case(args, work, report, "D_adts_aacfix", f_adts, 1, True)
        sec, hz = tone(out)
        need(sec > 1.5 and 900 < hz < 1150 and st.get("adts") == str(n) and st.get("wrapped") == "0"
             and int(st.get("unit_ms", 0)) >= int(st.get("start_ms", 1)) > 0,
             f"D ADTS frames + aacfix: passed as they came, the tone ({sec:.2f} s at {hz:.0f} Hz): {st}")
        out, st, _ = run_case(args, work, report, "E_noconfig_aacfix", f_nocfg, 1, True)
        sec, hz = tone(out)
        need(sec > 1.5 and 900 < hz < 1150 and st.get("wrapped") == str(n) and st.get("defaulted") == "1"
             and st.get("no_config") == "0" and st.get("bad_config") == "0" and st.get("configs") == "0"
             and st.get("asc") == "-",
             f"E no codec configuration: framed with the advertised AAC-LC 48 kHz stereo, the tone ({sec:.2f} s at "
             f"{hz:.0f} Hz), defaulted=1: {st}")
        out, st, _ = run_case(args, work, report, "E2_cfg441_aacfix", f_cfg441, 1, True)
        sec, hz = tone(out)
        need(sec > 1.5 and st.get("configs") == "1" and st.get("asc") == "1210" and st.get("defaulted") == "0"
             and st.get("wrapped") == str(n),
             f"E2 a 44.1 kHz configuration wins over the default (asc=1210), every unit wrapped, sound "
             f"({sec:.2f} s): {st}")
        out, st, _ = run_case(args, work, report, "E3_he_aacfix", f_he, 1, True)
        need(st.get("bad_config") == "1" and st.get("configs") == "0" and st.get("wrapped") == "0"
             and st.get("defaulted") == "0" and st.get("no_config") == "40",
             f"E3 an HE-AAC configuration is not taken and nothing is framed as LC: 40 units passed raw: {st}")
        out, st, _ = run_case(args, work, report, "F_twobyte_aacfix", f_two, 1, True)
        need(st.get("configs") == "1" and st.get("wrapped") == "21",
             f"F a 2-byte unit after the configuration is wrapped, not taken as configuration: {st}")
        plain, st0, _ = run_case(args, work, report, "P_pcm_stock", f_pcm, 3, False)
        fixed, st1, _ = run_case(args, work, report, "P_pcm_aacfix", f_pcm, 3, True)
        n1 = int(st1.get("pcm_media_pushes", 0))
        p_bytes = sent(pushes(work), [False], n1)
        # The player stops 2 s after its last push, on the wall clock: whether the sink has written its last
        # 10 ms period by then differs from run to run, with or without the adapter (MacBook, 24 runs at
        # eight at once: 357120 or 359040 bytes on either side, never a differing byte). So: every byte both
        # runs played is the same, and only that tail (under 0.1 s) may be missing from one of them.
        short = min(len(plain), len(fixed))
        need(short > 48000 * 4 and plain[:short] == fixed[:short] and abs(len(plain) - len(fixed)) < 19200
             and st1.get("wrapped", "0") == "0" and st1.get("aac_players", "0") == "0"
             and st1.get("pcm_media_players", "1") == "1" and int(st1.get("pcm_media_pushes", 0)) > 0
             and st1.get("pcm_bytes") == str(p_bytes) and st1.get("aac_bytes") == "0"
             and st1.get("armed") == "1" and st1.get("slot_moved") == "0" and st1.get("pcm_starts") == "1",
             f"P PCM: every byte played with and without aacfix is the same ({len(plain)} and {len(fixed)} bytes, "
             f"first difference at {next((k for k, (x, y) in enumerate(zip(plain, fixed)) if x != y), -1)}), "
             f"nothing counted but the PCM media player, its pushes and their {p_bytes} bytes; the slot repair armed "
             f"and idle (one media player): {st1}")
        # M: the phone's PCM media in an aac-mode start (two media players on one configuration block)
        pcm8 = [pcm[i:i + 8192] for i in range(0, len(pcm), 8192)]
        f_pcm8 = records(work / "pcm8.frames", pcm8)
        plain, _, log0 = run_case(args, work, report, "M_shared_stock", f_pcm8, 3, False, ("0xa03", "shared"))
        fixed, st, _ = run_case(args, work, report, "M_shared_aacfix", f_pcm8, 3, True, ("0xa03", "shared"))
        segs = pushes(work)
        n = int(st.get("pcm_media_pushes", 0))
        sec0, _ = tone(plain)
        sec, hz = tone(fixed)
        need(sec0 < 0.5 and "AudioActive. IsPlayed=0" in log0 and "Active request denay" in log0,
             f"M without the adapter: silence ({sec0:.2f} s) and the car's rows (IsPlayed=0, Active request denay)")
        need(sec > 1.5 and 380 < hz < 520 and n > 0
             and st.get("pcm_bytes") == str(sent(segs, [False], n)) and st.get("aac_players") == "1"
             and st.get("pcm_media_players") == "1" and st.get("starts") == "0" and st.get("wrapped") == "0"
             and st.get("configs") == "0" and st.get("no_config") == "0" and st.get("bad_config") == "0"
             and st.get("adts") == "0" and st.get("armed") == "1" and st.get("slot_moved") == "1"
             and st.get("pcm_starts") == "1" and st.get("reactivated") == "0",
             f"M PCM media in an aac-mode start (two players, one block) with the adapter: the tone ({sec:.2f} s at "
             f"{hz:.0f} Hz), nothing taken or wrapped, counted as PCM media, the slot moved once: {st}")

        fixed, st, _ = run_case(args, work, report, "K2_shared_aacfix_oem", f_pcm8, 3, True, ("0xa03", "shared"), oem=True)
        sec, hz = tone(fixed)
        need(sec > 1.5 and 380 < hz < 520 and st.get("slot_moved") == "1" and st.get("wrapped") == "0"
             and int(st.get("pcm_media_pushes", 0)) > 0,
             f"K2 PCM to the PCM player of two on one block + aacfix + oem-aa-mod (car order): the tone "
             f"({sec:.2f} s at {hz:.0f} Hz): {st}")

        def pair(label, frames, codec, extra, stock_sound, moved, react="0", lo=900, hi=1150):
            plain, _, _ = run_case(args, work, report, f"{label}_stock", frames, codec, False, extra)
            fixed, st, _ = run_case(args, work, report, f"{label}_aacfix", frames, codec, True, extra)
            s0, h0 = tone(plain)
            s1, h1 = tone(fixed)
            heard0 = s0 > 1.5 and lo < h0 < hi
            need(heard0 == stock_sound and (stock_sound or s0 < 0.5),
                 f"{label} without the adapter: {'the tone' if stock_sound else 'silence'} ({s0:.2f} s at {h0:.0f} Hz)")
            need(s1 > 1.5 and lo < h1 < hi and st.get("armed") == "1" and st.get("slot_moved") == moved
                 and st.get("reactivated") == react,
                 f"{label} with the adapter: the tone ({s1:.2f} s at {h1:.0f} Hz), slot_moved={moved} "
                 f"reactivated={react}: {st}")

        pair("M2", f_adts, 1, ("0xa03", "shared-before"), True, "0")
        pair("M3", f_adts, 1, ("0xa03", "shared"), False, "1")
        pair("M4", f_pcm, 3, ("0xa03", "shared-before"), True, "0", lo=380, hi=520)
        out, _, _ = run_case(args, work, report, "L_late_stock", f_pcm, 3, False, ("0xa03", "alone", "late"))
        sec, hz = tone(out)
        need(sec > 1.5 and 380 < hz < 520, f"L one player, AudioActive before play, no adapter: the stock library "
             f"recovers, the tone ({sec:.2f} s at {hz:.0f} Hz)")
        pair("M5", f_pcm, 3, ("0xa03", "shared", "late"), False, "1", react="1", lo=380, hi=520)
        # G: two known arrival gaps in one AAC stream. The pauses are 700 ms (a gap over 200 ms only) and
        # 1300 ms (over both classes); the checks use the driver's own clock (gap_check).
        f_gap = work / "gap.frames"
        f_gap.write_bytes(records(work / "gap1.frames", [asc] + raw[:49]).read_bytes() + pause(700)
                          + records(work / "gap2.frames", raw[49:90]).read_bytes() + pause(1300)
                          + records(work / "gap3.frames", raw[90:120]).read_bytes())
        out, st, _ = run_case(args, work, report, "G_gaps_aacfix", f_gap, 1, True)
        segs = pushes(work)
        n = int(st.get("wrapped", 0))
        bad, summary = gap_check(segs, st, [True], n)
        # the push that ends a gap of a second or more always publishes (a second since the last publication)
        need(not bad and n > 90 and st.get("aac_bytes") == str(sent(segs, [True], n))
             and st.get("pcm_bytes") == "0" and int(st.get("gap1000", 0)) >= 1 and int(st.get("gap200", 0)) >= 2
             and int(st.get("gap_max", 0)) >= 1300,
             f"G two arrival gaps (0.7 s, 1.3 s): counted in their classes, the longest and when it ended, "
             f"the payload bytes of the wrapped units: {bad} {summary}")
        # H: a Stop/Start pause (the driver's restart: 0.3 s, Stop, 0.3 s, Start, 0.1 s, AudioActive) between
        # two runs of units; the first push after the Start is followed by the usual 21 ms, not 200 ms
        f_pause = work / "pause.frames"
        f_pause.write_bytes(records(work / "pause1.frames", [asc] + raw[:60]).read_bytes() + struct.pack("<I", 0xFFFFFFFF)
                            + pause(21) + records(work / "pause2.frames", raw[60:120]).read_bytes())
        out, st, _ = run_case(args, work, report, "H_pause_aacfix", f_pause, 1, True)
        segs = pushes(work)
        n = int(st.get("wrapped", 0))
        bad, summary = gap_check(segs, st, [True, False], n)
        across = (segs[1][0][0] - segs[0][-1][1]) / 1000 - 1  # the pause, had it been counted
        # the Start publishes, and the 60 units after it take over a second: the state holds some of them
        need(not bad and len(segs) == 2 and n > 60 and across >= 600 and int(st.get("gap_max", 0)) < across
             and st.get("starts") == "2" and st.get("aac_bytes") == str(sent(segs, [True, False], n)),
             f"H a Stop/Start pause of at least {across:.0f} ms between arrivals is not a gap (the Start starts "
             f"the measurement again): {bad} {summary}")
        # Q: PCM media with a known arrival gap of 1.1 s
        chunks = [pcm[i:i + 4096] for i in range(0, len(pcm), 4096)]
        f_pgap = work / "pgap.frames"
        f_pgap.write_bytes(pause(21) + records(work / "pgap1.frames", chunks[:20]).read_bytes() + pause(1100)
                           + records(work / "pgap2.frames", chunks[20:60]).read_bytes())
        out, st, _ = run_case(args, work, report, "Q_pcm_gap_aacfix", f_pgap, 3, True)
        segs = pushes(work)
        n = int(st.get("pcm_media_pushes", 0))
        bad, summary = gap_check(segs, st, [False], n)
        need(not bad and n > 20 and st.get("pcm_bytes") == str(sent(segs, [False], n))
             and st.get("aac_bytes") == "0" and int(st.get("gap1000", 0)) >= 1 and int(st.get("gap_max", 0)) >= 1100,
             f"Q PCM media with a 1.1 s arrival gap: measured on the PCM media player, with the payload bytes: "
             f"{bad} {summary}")
        if fails:
            print(f"FAIL aacfix gate: {len(fails)} case(s)", flush=True)
            return 1
        print("PASS aacfix gate: S O A B K B2 B3 B4 C D E E2 E3 F P M K2 M2 M3 M4 L M5 G H Q", flush=True)
        return 0


if __name__ == "__main__":
    sys.exit(main())
