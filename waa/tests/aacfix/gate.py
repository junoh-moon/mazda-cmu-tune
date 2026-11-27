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
  F  units before any configuration, then the configuration, units, the configuration again mid-stream, units,
     adapter -> both configurations taken wherever they come (configs=2), never pushed as audio; every unit
     wrapped (the first ones with the advertised default, defaulted=1): no AAC-LC access unit begins with the
     five bits of object type 2, 5 or 29 (Fable F3)
  P  PCM, with and without the adapter     -> the same bytes as far as both played; the adapter counts nothing
     but the PCM media player, its pushes and their bytes, and the non-zero frames its sink writes to the media
     device (dev_nz, first_write_ms: the device evidence of a PCM session). This is a stock-mode start (wireless on,
     the adapter preloaded, one PCM media player): the adapter must be transparent there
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
     guard (the live file opened instead) is in S. Then pushes to players the adapter never saw constructed: those
     to the media stream (0xa03) are counted unknown_media_pushes, those to guidance (0xa02) are not
  K  as B (raw units + configuration) and K2 as M (PCM to the PCM player of two on one block), with oem-aa-mod
     0.10.0's libpatch-aap_service.so preloaded after the adapter as on the owner's car (its push_buffer,
     sem_timedwait and snd_pcm_* hooks; its libpatch.conf beside it): the tone, the same counts
  S  host_slots.c: the adapter built for the host in front of standin.c, a player object at a fixed address
     (a replacement player at the same address, which the qemu allocator does not reproduce), the offer
     guard unarmed, and a thread cancelled inside the state write (no lock left behind: Fable F5)
  PH host_patch.c: waa_patch (chswap.c), the patch sequence chswap.c, vwin.c and ping.c share, on a page of the test's own:
     RWX refused -> nothing changed; R+X refused -> the stock words back; patched -> R+X again; words in two
     pages -> nothing done (the failure paths the qemu gates cannot reach)
  VH host_video.c: vidmon.c (with state.c, the state writer) built for the host (AddressSanitizer) in front of vstandin.c, the arrival hook and the
     display probe on two threads: a publication stalled in a slow state directory holds up neither the display
     probe nor the arrival hook nor play and deinit (the hooks only wake a publisher thread, which writes the file;
     the session's end with its last frames reaches the file after the stall: hy4 F4); without the thread (its
     creation fails) play and deinit publish themselves with a try-lock; the publisher runs SCHED_OTHER whatever
     the thread that made it, uses at most 16 KiB of its 64 KiB stack, replaces a video.tmp left behind; a child
     forked during a stalled write runs the hooks without waiting; without the thread the frames publish nothing
     (pub=edges, Codex P1) and a thread cancelled in a publication leaves no lock (Fable F5); a play without a
     frame is published with every daemon key and its deinit keeps starts=1 (Codex V1); a refused play is no start;
     the probe count is the session's own sink's; framedrop FALSE on the factory "vpudec" only, a decoder without
     the property untouched, the outcome on the session's record (vdrop=off, miss, -); ten long gaps (9 fields each, the push's timestamp unread):
     written whole with the car's 4096-byte line, and nothing written (no cut line, no write past the buffer) when
     built with a smaller line buffer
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
  W37..W47 the playout cushion (cushion_cases; README "Playout cushion"): the device capture matched sample for sample
     against a reference decode of a pink-noise fixture: gaps covered by a full cushion, a gap longer than the reserve
     (one silence), a 4 s gap (the newest second, drops counted exactly, bounded delay), today's direct push against
     the cushion on a start in real time, a Stop, phone clock drift, no device clock (the fallback), a TIGHT Start
     (the oldest units dropped, faded in), TIGHT to WIDE at a gap, WIDE back to TIGHT (and a gap while shrinking)
  V  H.264 messages through the STOCK video push (libaap_vdplayer.so: aap_plat_vplayer_process_data ->
     its PLT call of gst_media_video_player_appsrc_push_buffer -> appsrc), with and without the adapter
     (vplayer.c: the stock init needs the i.MX decoder and sink, so its appsrc feeds a filesink registered
     as "mfw_v4lsink", the stock display sink's factory name) -> the same bytes and return codes; the
     adapter's video state (waa/aacfix/vidmon.c) counts exactly the frames that arrived and reached the
     display sink's pad, their bytes, key frames and the largest frame, places the pauses the driver made
     among the worst gaps (each at least as long as the sleep: timing is a lower bound only, the gate may
     run loaded), resets the gap clock at a play, ends the record at a deinit and starts the next one at
     the next frame, and carries every key the daemon reads (waa/daemon/video.c video_keys)
"""
import argparse
import array
import math
import os
import re
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time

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


def bands(raw, rate=48000):
    """Seconds of the capture (s16le stereo, appended writes of every player) per tone: 'a' about 1 kHz (1000 Hz on the
    own path, 1089 Hz on the stock path's 44.1 kHz), 'b' about 1.5 kHz (1500 / 1633 Hz), 'z' all-zero, 'o' other;
    from the zero crossings of each 0.1 s block of the left channel."""
    a = array.array("h")
    a.frombytes(raw[:len(raw) // 4 * 4])
    left, blk, out = a[0::2], rate // 10, {"a": 0.0, "b": 0.0, "z": 0.0, "o": 0.0}
    for i in range(0, len(left) - blk + 1, blk):
        x = left[i:i + blk]
        if not any(x):
            out["z"] += 0.1
            continue
        hz = sum(1 for j in range(1, blk) if (x[j - 1] < 0) != (x[j] < 0)) * 5
        out["a" if 900 <= hz <= 1150 else "b" if 1400 <= hz <= 1700 else "o"] += 0.1
    return {k: round(v, 1) for k, v in out.items()}



def adts_wrap(units, sfi=3, ch=2):
    """Raw AAC-LC units with the adapter's own 7-byte ADTS header (aacfix.c: MPEG-4, no CRC, fullness 0x7ff)."""
    out = []
    for u in units:
        n = len(u) + 7
        out.append(bytes([0xFF, 0xF1, (1 << 6) | (sfi << 2) | ((ch & 4) >> 2), ((ch & 3) << 6) | (n >> 11),
                          (n >> 3) & 0xFF, ((n & 7) << 5) | 0x1F, 0xFC]) + u)
    return b"".join(out)


def ref_decode(args, work, units, name):
    """The decoded PCM of `units` (raw AAC-LC, in order, from a fresh decoder): the own path's chain (aacfix.c
    WAA_OWN_CHAIN and its caps) run by the rootfs's gst-launch under qemu on the units framed exactly as the adapter
    frames them, with a private registry of the four plugins (as aac-selftest.sh). The reference the cushion cases
    compare the device capture with, sample for sample."""
    d = work / f"ref-{name}"
    (d / "plugins").mkdir(parents=True, exist_ok=True)
    (d / "in.aac").write_bytes(adts_wrap(units))
    (work / "ref.sh").write_text(
        f"d=/tmp/ref-{name}\n"
        "for p in libgstcoreelements libgstaudioparsers libgstaudioresample libmfw_gst_beep; do\n"
        "  ln -sf /usr/lib/gstreamer-0.10/$p.so $d/plugins/$p.so; done\n"
        "GST_PLUGIN_SYSTEM_PATH=$d/plugins GST_PLUGIN_PATH= GST_REGISTRY=$d/registry.bin HOME=$d "
        "LD_LIBRARY_PATH=/usr/lib/imx-mm/audio-codec:/usr/lib/imx-mm/parser:/usr/lib:/lib "
        "/usr/bin/gst-launch-0.10 --gst-disable-registry-fork filesrc location=$d/in.aac ! aacparse ! beepdec ! "
        "audioresample ! 'audio/x-raw-int,rate=48000,width=16,depth=16,channels=2,signed=true,endianness=1234' ! "
        "filesink location=$d/out.raw\n")
    r = subprocess.run([args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", "/dev",
                        "-b", "/proc", "-q", args.qemu, "/bin/sh", "/tmp/ref.sh"], env={"PATH": "/usr/bin:/bin"},
                       capture_output=True, text=True, timeout=300, start_new_session=True)
    out = (d / "out.raw").read_bytes() if (d / "out.raw").exists() else b""
    if len(out) < len(units) * 4096 * 9 // 10:
        raise RuntimeError(f"reference decode {name}: {len(out)} bytes\n{r.stdout[-800:]}{r.stderr[-800:]}")
    return out


def content(cap, ref, least=256):
    """Where the sound at the device came from, sample for sample: the capture (s16le stereo frames, appended writes)
    against the reference decode. Returns the maximal runs in which the capture equals the reference exactly,
    [(capture frame, reference frame, frames)], at least `least` frames long, in capture order. Found by the
    reference's 2-frame keys (keys that occur twice are not used: a noise fixture has none), then extended by
    comparison, so a run ends exactly where a frame differs (a joint, a crossfade, silence)."""
    zero = bytes(8)
    idx = {}
    for p in range(len(ref) // 4 - 1):
        k = ref[4 * p:4 * p + 8]
        if k != zero:
            idx[k] = -1 if k in idx else p
    ncap, nref, segs, q = len(cap) // 4, len(ref) // 4, [], 0
    while q < ncap - 1:
        p = idx.get(cap[4 * q:4 * q + 8], -1)
        if p < 0:
            q += 1
            continue
        n, step = 2, 4096
        while step:
            if q + n + step <= ncap and p + n + step <= nref and \
                    cap[4 * (q + n):4 * (q + n + step)] == ref[4 * (p + n):4 * (p + n + step)]:
                n += step
            else:
                step //= 2
        if n >= least:
            segs.append((q, p, n))
        q += n
    return segs


def holes(cap, segs):
    """Between consecutive runs of content(): (all-zero frames in the capture between them, other frames between
    them, the reference frames skipped: negative when content repeats)."""
    out = []
    for (q0, p0, n0), (q1, p1, _) in zip(segs, segs[1:]):
        mid = cap[4 * (q0 + n0):4 * q1]
        z = sum(1 for i in range(0, len(mid), 4) if mid[i:i + 4] == b"\0\0\0\0")
        out.append((z, (q1 - q0 - n0) - z, p1 - (p0 + n0)))
    return out


def device_times(work):
    """writes.log (alsa_pace.c) -> [(frames written before this write, its frames, us after it, non-zero)]."""
    out, total = [], 0
    p = work / "writes.log"
    for line in (p.read_text().splitlines() if p.exists() else []):
        t, n, nz = (int(x) for x in line.split())
        out.append((total, n, t, nz))
        total += n
    return out


def frame_time(dev, frame):
    """CLOCK_MONOTONIC us at which the device took capture frame `frame` (the end of the write that held it)."""
    import bisect
    i = bisect.bisect_right([d[0] for d in dev], frame) - 1
    return dev[i][2] if 0 <= i < len(dev) else -1

def script(path, ops):
    """Frames for player.c from ops: ("u", [units]) paced 21.3 ms apart; ("gap", ms): the pause after the unit before
    it is ms long; ("burst", n): the next n units without a pause; ("restart",): a Stop and a Start (with
    AudioActive); ("restart-withheld",): a Stop and a Start without it (the stock push refuses until the next)."""
    out = []
    for op in ops:
        if op[0] == "u":
            out += [struct.pack("<I", len(x)) + x for x in op[1]]
        elif op[0] == "gap":
            out.insert(len(out) - 1, struct.pack("<II", 0xFFFFFFFC, op[1]))
        elif op[0] == "burst":
            out.append(struct.pack("<II", 0xFFFFFFFB, op[1]))
        elif op[0] == "restart":
            out.append(struct.pack("<I", 0xFFFFFFFF))
        elif op[0] == "restart-withheld":  # Stop and Start, the activation withheld until the next restart
            out.append(struct.pack("<I", 0xFFFFFFFE))
        elif op[0] == "activate":  # the audio manager's AudioActive now (after a restart-withheld)
            out.append(struct.pack("<I", 0xFFFFFFFD))
        elif op[0] == "stop":  # a Stop with no Start after it
            out.append(struct.pack("<I", 0xFFFFFFFA))
        elif op[0] == "race-restart":  # two Stops at once (session thread and work thread), then a Start (activated)
            out.append(struct.pack("<I", 0xFFFFFFF9))
        elif op[0] == "race-session-end":  # two Stops at once, the deinit, a new session's player (played, activated)
            out.append(struct.pack("<I", 0xFFFFFFF7))
        elif op[0] == "period":  # from now on the pushes come op[1] us apart (a phone clock against the device's)
            out.append(struct.pack("<II", 0xFFFFFFF6, op[1]))
    path.write_bytes(b"".join(out))
    return path


def host_sched(work, report):
    """host_sched.c: own_sched.c's rule for the own decode thread's policy (a real-time one goes back to SCHED_OTHER)."""
    host = work / "hosts"
    host.mkdir(parents=True, exist_ok=True)
    subprocess.run(["cc", "-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror", "-o", str(host / "host_sched"),
                    str(HERE / "host_sched.c"), str(AACFIX / "own_sched.c"), "-lpthread"], check=True)
    r = subprocess.run([str(host / "host_sched")], capture_output=True, text=True, timeout=60)
    (report / "SC_host_sched.log").write_text(r.stdout + r.stderr)
    return r.returncode == 0 and "SCHED PASS" in r.stdout, r.stdout + r.stderr


# the longest each string value can be (aacfix.c): verdict aac-unknown-player, offer_why slot-unarmed, asc 5 bytes hex
# own_sched "<before>><after>[>fail]": other/99>other/99>fail (own_sched.c shows a priority as 0..99; host case SC)
STATE_STR = {"offer": 5, "first": 3, "asc": 10, "advert": 5, "path": 5, "verdict": 18, "switch_why": 9,
             "verdict_why": 14, "advert_req": 5, "offer_why": 12, "own_sched": 22, "own_fail": 9}
# the measurement keys appended last (meas17 P1-P4), in this order: existing fixtures compare the line's prefix
STATE_TAIL = ["pi", "stops", "act_ms", "act_max", "own_rx", "ls_n", "ls_dur", "ls_act", "ls_stop", "ls_units", "ls_nz0",
              "ls_nz", "ls_dev", "ls_wait", "cu_max", "cu_min", "cu_drop", "cu_rep", "cu_sil", "cu_sil_ms", "cu_pre",
              "cu_fb", "ls_cmax", "ls_cmin", "ls_cdrop", "ls_crep", "ls_csil", "ls_csil_ms", "ls_cpre", "ls_cfb",
              "ag200", "ag300", "ag500", "ag700", "ag1000", "ag2000", "zr200", "zr300", "zr500", "zr700", "zr1000",
              "zr2000", "cu_lvl", "ls_clvl", "cu_mode", "cu_wide", "cu_wide_ms", "cu_sdrop", "cu_kdrop", "cu_dly"]
# what the daemon reads besides waa/daemon/stream.c keys[] (its fields and words), and SPEC2's keys for it
STATE_DAEMON = ["start_ms", "playing_ms", "gap_max", "gap_at", "unit_ms", "wait_run", "armed", "offer", "first", "asc",
                "advert", "path", "verdict", "playing", "gen", "sess", "resc_ok", "resc_wait", "own_drop", "own_cpu_ms",
                "first_write_ms", "switch_why", "verdict_why", "win_units", "win_out", "advert_req", "own_rebuild",
                "stop_ms_max", "dev_nz", "own_nz", "own_nz0", "own_q_max", "xrun", "own_skip", "own_fail"]


def state_width():
    """(longest line, longest daemon part, missing daemon keys, longest value, its key, the line's last keys) of
    aacfix.c's state line with every value at its widest: counts saturate at 7 digits (U7), 64-bit values at 10 (L10,
    -1 at least), pids have at most 7 digits (pid_max 4194304)."""
    src = (AACFIX / "aacfix.c").read_text()
    a = src.index('"aacfix=1 pid=%d')
    fmt = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', src[a:src.index('\\n",', a) + 4])).replace("\\n", "")
    daemon_src = (HERE.parent.parent / "daemon/stream.c").read_text()
    keys = re.findall(r'"([a-z_0-9]+)"', daemon_src[daemon_src.index("keys[] = {"):daemon_src.index("};", daemon_src.index("keys[] = {"))])
    # ... and every key the daemon reads by name outside that list (a key the preload does not print reads as absent)
    want = set(keys) | set(STATE_DAEMON) | set(re.findall(r'\bfield\(\w+, "([a-z_0-9]+)"', daemon_src))
    total, part, seen, widest, order = 0, 0, set(), (0, ""), []
    for tok in fmt.split():
        k, v = tok.split("=", 1)
        w = (STATE_STR[k] if v == "%s" else 7 if k in ("pid", "gen") else 1 if v == "%d" else 7 if v == "%u"
             else 10 if v in ("%lld", "0x%x") else len(v))
        total += len(k) + 2 + w
        widest = max(widest, (w, k))
        seen.add(k)
        order.append(k)
        if want <= seen and not part:
            part = total
    return total, part or total, sorted(want - seen), widest[0], widest[1], order[-len(STATE_TAIL):]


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


def gap_records(work):
    """The preload's arrival-gap file (waa/aacfix/gaps.c), each record decoded with the daemon rows' reader."""
    sys.path.insert(0, str(HERE.parents[1] / "tests/daemon"))
    import agap
    p = work / "waa-aac/gaps"
    out = []
    for line in p.read_text().splitlines()[1:] if p.exists() else ():
        w = line.split()
        out.append(dict(start=int(w[1]), end=int(w[2]), ms=int(w[3]), n=tuple(int(x) for x in w[4:7]), l=int(w[7]),
                        ov=int(w[8]), gaps=agap.decode_list("" if w[11] == "-" else w[11], int(w[1]), int(w[9]))))
    return out


def sent(segs, config_first, n):
    """Payload bytes of the first n arrivals."""
    return sum(x[2] for m in measured(segs, config_first, n) for x in m)


def pause(ms):
    return struct.pack("<II", 0xFFFFFFFC, ms)


def selftest(args, work, report, need):
    """T: the payload's decoder self-test (waa/aacfix/aac-selftest.sh, SPEC.md "Interface") on the stock rootfs with
    the stock BusyBox ash: the shipped clip passes; a corrupt clip, a decoder that hangs (a stub gst-launch that sleeps),
    and a missing plugin fail with their reason, the hang within the script's own 15 s bound; the private directory
    keeps nothing it created."""
    t = work / "selftest"
    t.mkdir()
    shutil.copy(AACFIX / "aac-selftest.sh", t / "aac-selftest.sh")
    shutil.copy(AACFIX / "aac-selftest.aac", t / "aac-selftest.aac")
    (t / "bad.aac").write_bytes(bytes((i * 37 + 11) % 251 for i in range(50000)))
    (t / "hang.sh").write_text("#!/bin/sh\nexec sleep 60\n")  # a decoder that never ends
    (t / "hang.sh").chmod(0o755)
    (t / "noplugins").mkdir()
    cases = (("T1", "aac-selftest.aac", "", r"^pass ms=\d+ bytes=(\d+)$", 0),
             ("T2", "bad.aac", "", r"^fail why=(error|eos|short) ms=\d+$", 1),
             ("T3", "aac-selftest.aac", "GST_LAUNCH=/tmp/selftest/hang.sh", r"^fail why=timeout ms=(\d+)$", 1),
             ("T4", "aac-selftest.aac", "GST_PLUGIN_DIR=/tmp/selftest/noplugins", r"^fail why=missing ms=\d+$", 1))
    import re
    for label, clip, seam, want, code in cases:
        run_dir = t / "run"
        (work / "st.sh").write_text(f"export PATH=/usr/bin:/bin:/usr/sbin:/sbin {seam}\n"
                                    f"/bin/sh /tmp/selftest/aac-selftest.sh /tmp/selftest/{clip} /tmp/selftest/run\n"
                                    "echo \"exit=$?\"\n")
        t0 = time.monotonic()
        r = subprocess.run([args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", "/dev",
                            "-b", "/proc", "-q", args.qemu, "/bin/sh", "/tmp/st.sh"], env={"PATH": "/usr/bin:/bin"},
                           capture_output=True, text=True, timeout=300, start_new_session=True)
        wall = time.monotonic() - t0
        (report / f"{label}_selftest.log").write_text(r.stdout + r.stderr)
        lines = r.stdout.strip().splitlines()
        rc = int(lines.pop()[5:]) if lines and lines[-1].startswith("exit=") else -1
        m = re.match(want, lines[0]) if len(lines) == 1 else None
        left = sorted(p.name for p in run_dir.iterdir()) if run_dir.exists() else []
        ok = m is not None and rc == code and not left
        if label == "T1":
            ok = ok and int(m.group(1)) >= 518400
        if label == "T3":
            ok = ok and 14000 <= int(m.group(1)) <= 17000 and wall < 60
        need(ok, f"{label} self-test {clip} {seam or '(stock tools)'}: exit {rc}, {lines}, "
                 f"{wall:.1f} s under qemu, left in the directory: {left}")


def installer_selftest(args, work, report, need):
    """The payload script through the real installer path (aa-dr/packaging/common.sh waa_selftest_run)
    on the stock rootfs and its BusyBox ash: a shipped clip passes, a corrupt clip fails, and when the
    installer's hard bound cuts the script the marker says timeout and NO decoder child survives."""
    t = work / "installer-selftest"
    (t / "payload/waa").mkdir(parents=True)
    (t / "guestroot/data_persist/mx5-aa-dr").mkdir(parents=True)
    (t / "guestroot/.mx5dr-fixture").write_text("fixture\n")
    (t / "payload/common.sh").write_bytes((HERE.parents[2] / "aa-dr/packaging/common.sh").read_bytes())
    for name in ("aac-selftest.sh", "aac-selftest.aac"):
        (t / "payload/waa" / name).write_bytes((AACFIX / name).read_bytes())
    (t / "payload/waa/waa-daemon").write_text("fixture daemon for the marker build id\n")
    (t / "payload/mx5dr-sha256").write_bytes((with_sha_helper(args, work) / "mx5dr-sha256").read_bytes())
    (t / "payload/waa/aacfix-installer-hang.sh").write_text("#!/bin/sh\nsleep 61 &\nwait\n")
    (t / "payload/waa/aacfix-installer-hang.sh").chmod(0o755)
    wrapper = t / "wrapper.sh"
    wrapper.write_text(
        'export PATH=/usr/bin:/bin:/usr/sbin:/sbin\n'
        'export MX5DR_FIXTURE_ROOT=/tmp/guestroot\n'
        'HERE=/tmp/payload\n'
        '. "$HERE/common.sh"\n'
        'set +e\n'
        'waa_selftest_run\n'
        'echo "selftest_rc=$?"\n'
        'echo "marker=$(cat /tmp/guestroot/data_persist/mx5-aa-dr/waa/aac-selftest 2>/dev/null)"\n'
        'echo "default=$WAA_STREAM_DEFAULT why=$WAA_STREAM_WHY"\n')
    def run(label, clip=None, limit=None, hang=False):
        marker = t / "guestroot/data_persist/mx5-aa-dr/waa/aac-selftest"
        marker.unlink(missing_ok=True)
        if clip == "bad":
            (t / "payload/waa/aac-selftest.aac").write_bytes(bytes((i * 37 + 11) % 251 for i in range(50000)))
        else:
            (t / "payload/waa/aac-selftest.aac").write_bytes((AACFIX / "aac-selftest.aac").read_bytes())
        env = {"PATH": "/usr/bin:/bin"}
        if hang:
            env.update(GST_LAUNCH="/tmp/payload/waa/aacfix-installer-hang.sh")
        if limit:
            env.update(MX5DR_FIXTURE_SELFTEST_LIMIT=str(limit))
        log = report / (label + "_installer.log")
        # A file, not a pipe: a surviving decoder child must not keep the caller waiting for EOF.
        with log.open("w") as out:
            subprocess.run([args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{t}:/tmp",
                            "-b", "/dev", "-b", "/proc", "-q", args.qemu, "/bin/sh", "/tmp/wrapper.sh"],
                           env=env, stdout=out, stderr=subprocess.STDOUT, timeout=120, start_new_session=True)
        text = log.read_text()
        # the decoder child is a bare "sleep 61" under qemu, not the stub's path: look for it too
        survivors = subprocess.run(["pgrep", "-af", "sleep 61"], capture_output=True,
                                   text=True).stdout.strip()
        return text, survivors

    text, survivors = run("T5_installer_pass")
    need("pass ms=" in text and "bytes=581632" in text and "selftest_rc=0" in text and
         "default=aac" in text and not survivors,
         f"T5 the shipped clip through the installer on the stock BusyBox: {text.strip()} {survivors}")
    text, survivors = run("T6_installer_fail", clip="bad")
    need("fail why=error ms=" in text and "default=stock why=selftest-error" in text and not survivors,
         f"T6 a corrupt clip through the installer: {text.strip()} {survivors}")
    text, survivors = run("T7_installer_hardbound", limit=1, hang=True)
    need("fail why=timeout ms=1000" in text and "default=stock why=selftest-timeout" in text and not survivors,
         f"T7 the hard bound cuts the script: marker timeout, no decoder child left: {text.strip()} "
         f"survivors={survivors}")


def with_sha_helper(args, work):
    """The static ARM hash helper the installer uses when the stock BusyBox has no sha256sum applet."""
    out = work / "installer-sha"
    out.mkdir(exist_ok=True)
    sysroot = str(Path(args.cross).parent.parent / (Path(args.cross).name.rstrip("-") + "/sysroot"))
    subprocess.run(["make", "-s", "-C", str(HERE.parents[2] / "aa-dr"), "BUILD=" + str(out),
                    "ARM_PREFIX=" + args.cross, "ARM_SYSROOT=" + sysroot, str(out / "mx5dr-sha256")],
                   check=True, stdout=subprocess.DEVNULL)
    return out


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
                    f"-L{host}", "-laap_adplayer", f"-Wl,-rpath,{host}", "-ldl", "-lpthread"], check=True)
    r = subprocess.run([str(host / "host_slots"), str(host / "state"), str(host / "waa/aap-ucp.aac.xml"),
                        str(host / "etc/aap_system_attributes_UCP.xml")], capture_output=True, text=True, timeout=60,
                       env={"PATH": "/usr/bin:/bin", "LD_PRELOAD": str(host / "libwaa-aacfix.so")})
    (report / "S_host_slots.log").write_text(r.stdout + r.stderr)
    return r.returncode == 0 and "SLOTS PASS" in r.stdout, r.stdout + r.stderr


def host_pace(work, report):
    """host_pace.c: alsa_pace.c paces a handle address reused with another rate at the new rate (adv17b codex P2)."""
    host = work / "hostpace"
    host.mkdir(parents=True, exist_ok=True)
    flags = ["-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror"]
    subprocess.run(["cc", *flags, "-fPIC", "-shared", "-DBACKEND", "-o", str(host / "libasound.so"),
                    str(HERE / "host_pace.c")], check=True)
    subprocess.run(["cc", *flags, "-o", str(host / "host_pace"), str(HERE / "host_pace.c"), f"-L{host}", "-lasound",
                    f"-Wl,-rpath,{host}"], check=True)
    subprocess.run(["cc", "-std=gnu99", "-O1", "-fPIC", "-shared", "-o", str(host / "alsa_pace.so"),
                    str(HERE / "alsa_pace.c"), "-ldl", "-lpthread"], check=True)
    r = subprocess.run([str(host / "host_pace")], capture_output=True, text=True, timeout=60,
                       env={"PATH": "/usr/bin:/bin", "LD_PRELOAD": str(host / "alsa_pace.so")})
    (report / "AP_host_pace.log").write_text(r.stdout + r.stderr)
    return r.returncode == 0 and "PACE PASS" in r.stdout, r.stdout + r.stderr


def host_cush(work, report, case=None):
    """host_cush.c: the playout cushion's state machine (aacfix.c included) on a simulated clock, in front of a model of
    the stock chain and of the gate's device (no ring) or the car's dmix (128 ms / 32 ms): W42's drift and W40's
    start in real time, deterministically (the qemu cases' timing is the host's)."""
    host = work / "hostcush"
    (host / "state").mkdir(parents=True, exist_ok=True)
    (host / "state").chmod(0o700)
    subprocess.run(["cc", "-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror", f'-DWAA_AAC_DIR="{host / "state"}"',
                    "-o", str(host / "host_cush"), str(HERE / "host_cush.c"),
                    *[str(AACFIX / c) for c in AACFIX_SOURCES if c != "aacfix.c"], "-ldl", "-lpthread"], check=True)
    cmd = [str(host / "host_cush")]
    if case:
        cmd.append(case)
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120 if case else 360, env={"PATH": "/usr/bin:/bin"})
    (report / "CU_host_cush.log").write_text(r.stdout + r.stderr)
    return r.returncode == 0 and (case is not None or "CUSH PASS" in r.stdout), r.stdout + r.stderr


def host_patch(work, report):
    """host_patch.c: the patch sequence chswap.c, vwin.c and ping.c share, with mprotect failing on request."""
    host = work / "hostp"
    host.mkdir(parents=True, exist_ok=True)
    recv = re.search(r"\b(0x[0-9a-f]{8})u /\* movw r1,", (AACFIX / "ping.c").read_text())  # the receive timeout word
    subprocess.run(["cc", "-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address",
                    f"-DWAA_RECV_WORD={recv[1] if recv else 'missing'}u", "-o", str(host / "host_patch"), str(HERE / "host_patch.c"), str(AACFIX / "chswap.c"), str(AACFIX / "state.c"), "-ldl",
                    "-lpthread"], check=True)
    r = subprocess.run([str(host / "host_patch")], capture_output=True, text=True, timeout=60,
                       env={"PATH": "/usr/bin:/bin", "ASAN_OPTIONS": "detect_leaks=0"})
    (report / "PH_host_patch.log").write_text(r.stdout + r.stderr)
    return r.returncode == 0 and "PATCH PASS" in r.stdout, r.stdout + r.stderr


def host_video(work, report):
    """host_video.c: vidmon.c built for the host (AddressSanitizer) in front of vstandin.c, two threads."""
    host = work / "hostv"
    (host / "state").mkdir(parents=True, exist_ok=True)
    (host / "state").chmod(0o700)
    flags = ["-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address", "-fno-omit-frame-pointer"]
    subprocess.run(["cc", *flags, "-fPIC", "-shared", "-o", str(host / "libvstandin.so"), str(HERE / "vstandin.c")],
                   check=True)
    ok, text = True, ""
    # the car's line buffer, then a smaller one (the line of ten extreme gaps does not fit: nothing is written), then
    # without the publisher thread (its creation fails)
    for name, extra, arg in (("host_video", [], []), ("host_video_small", ["-DVIDMON_LINE=1024"], ["small"]),
                             ("host_video_nothread", [], ["nothread"])):
        for f in (host / "state").iterdir():
            f.unlink()
        subprocess.run(["cc", *flags, f'-DWAA_AAC_DIR="{host / "state"}"', *extra, "-o", str(host / name),
                        str(HERE / "host_video.c"), str(AACFIX / "vidmon.c"), str(AACFIX / "state.c"),
                        f"-L{host}", "-lvstandin",
                        f"-Wl,-rpath,{host}", "-ldl", "-lpthread"], check=True)
        r = subprocess.run([str(host / name), str(host / "state"), *arg], capture_output=True, text=True,
                           timeout=60, env={"PATH": "/usr/bin:/bin", "ASAN_OPTIONS": "detect_leaks=0"})
        (report / f"VH_{name}.log").write_text(r.stdout + r.stderr)
        ok = ok and r.returncode == 0 and "VIDEO PASS" in r.stdout
        text += f"{name}:\n" + r.stdout + r.stderr[-3000:]
        # the lines host_video shows (a play without a frame, Codex V1): every key the daemon reads, the four
        # per-second lists of 64 numbers each (waa/daemon/video.c read_state, list)
        keys = daemon_video_keys()
        for out in (x for x in r.stdout.splitlines() if x.startswith("line ")):
            st = state_text_of(out.split(": ", 1)[1])
            whole = bool(keys) and all(k in st for k in keys) and all(
                re.fullmatch(r"\d+(,\d+){63}", st.get(k, "")) for k in ("fin", "fout", "kib", "fmax"))
            ok = ok and whole
            text += f"{'ok' if whole else 'FAIL'} every daemon key and four 64-second lists: {out[:60]}\n"
    return ok, text


def run_group(cmd, timeout):
    """cmd in its own session; at the timeout its WHOLE process group is killed (proot and the qemu player under it)
    and the output so far is returned with returncode "timeout"."""
    p = subprocess.Popen(cmd, env={"PATH": "/usr/bin:/bin"}, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                         start_new_session=True)
    try:
        out, err = p.communicate(timeout=timeout)
        return subprocess.CompletedProcess(cmd, p.returncode, out, err)
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, 9)
        out, err = p.communicate()
        return subprocess.CompletedProcess(cmd, "timeout", out, err)


def run_case(args, work, report, name, frames, codec, adapter, extra=(), oem=False, lib="libwaa-aacfix.so", env=""):
    for p in (work / "out.raw", work / "waa-aac/state", work / "pushes.txt", work / "capture.raw", work / "appsrc.log",
              work / "writes.log"):
        if p.exists():
            p.unlink()
    pre = "/tmp/alsa_pace.so" + (f":/tmp/{lib}" if adapter else "") + (":/tmp/oem/libpatch-aap_service.so" if oem else "")
    libs = "/jci/lib:/usr/lib/imx-mm/audio-codec:/usr/lib/imx-mm/parser:/usr/lib:/lib"
    (work / "env.sh").write_text(f"export HOME=/tmp LD_LIBRARY_PATH={libs} LD_PRELOAD={pre} "
                                 f"WAA_CAPTURE=/tmp/capture.raw WAA_APPSRC_LOG=/tmp/appsrc.log WAA_WRITES_LOG=/tmp/writes.log "
                                 f"{env}\nexec \"$@\"\n")
    cmd = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", f"{work}/data:/data",
           "-b", f"{work}/waa:/data_persist/mx5-aa-dr/waa",
           "-b", "/dev/null", "-b", "/dev/urandom", "-q", args.qemu, "/bin/sh", "/tmp/env.sh", "/tmp/player",
           f"/tmp/{frames.name}", "androidautoMainAudio", str(codec), *extra]
    r = run_group(cmd, 300)
    (report / f"{name}.log").write_text(r.stdout + r.stderr)
    if r.returncode == "timeout":
        raise RuntimeError(f"{name}: the player HUNG (no exit within 300 s; its whole process group killed)\n"
                           f"{r.stdout[-1500:]}")
    if "TEST stop" not in r.stdout:
        raise RuntimeError(f"{name}: the player did not finish (rc={r.returncode})\n{r.stdout[-1500:]}")
    out = (work / "out.raw").read_bytes() if (work / "out.raw").exists() else b""
    return out, state(work), r.stdout


def nal(kind, size, tag, start=b"\0\0\0\1"):
    """An H.264 message of `size` bytes: Annex B start code, NAL header `kind`, then filler."""
    head = start + bytes([kind])
    return head + bytes([tag & 0xFF]) * (size - len(head))


def video_case(args, work, report, need):
    PLAY, DEINIT, COPY, WAIT = 0xFFFFFFFF, 0xFFFFFFFE, 0xFFFFFFFD, 0xFFFFFFFC
    seq = [(nal(0x67, 40000, 1), 0)]  # SPS first: a key frame of at least 32 KiB
    seq += [(nal(0x41, 3000 + i, 2), 33) for i in range(29)]
    seq += [(nal(0x65, 50000, 3), 600)]  # an IDR after a 600 ms pause
    seq += [(nal(0x41, 2000 + i, 4), 33) for i in range(19)]
    seq += [(b"\0\0\0\1\x09\xf0" + nal(0x41, 2019, 4), 33)]  # access unit delimiter, then a P slice
    seq += [(nal(0x41, 4000, 5), 300)]
    seq += [(nal(0x41, 2100 + i, 6), 33) for i in range(10)]
    seq += [(nal(0x41, 4100, 7), 150)]
    seq += [(nal(0x41, 2200 + i, 8), 33) for i in range(10)]
    seq += [(PLAY, 0), (nal(0x41, 4200, 9), 700)]  # after a play: no gap
    seq += [(nal(0x41, 2300 + i, 10), 33) for i in range(5)]
    first = [m for m, _ in seq if not isinstance(m, int)]
    # the display side has drained; the deinit's record is the publisher thread's: it reaches the file within 1 s
    seq += [(DEINIT, 1500), (COPY, 1000)]
    seq += [(nal(0x41, 2400 + i, 11), 33) for i in range(4)] + [(nal(0x65, 2500, 12, b"\0\0\1"), 33)]
    second = [m for m, _ in seq[len(first) + 3:]]
    # the session's end as the stock receiver makes it: the deinit has the record published (within a second
    # the preload publishes only at the first frame of the next second); the driver stays 1 s before it ends
    seq += [(DEINIT, 1500), (WAIT, 1000)]
    path = work / "video.records"
    path.write_bytes(b"".join(struct.pack("<II", m, ms) if isinstance(m, int) else
                              struct.pack("<II", len(m), ms) + m for m, ms in seq))
    libs = "/jci/lib:/usr/lib:/lib"
    runs = {}
    for name, adapter in (("V_video_stock", False), ("V_video_aacfix", True)):
        for p in (work / "video.out", work / "video.sid1", work / "waa-aac/video"):
            if p.exists():
                p.unlink()
        pre = "/tmp/libwaa-aacfix.so" if adapter else ""
        (work / "env.sh").write_text(f"export HOME=/tmp LD_LIBRARY_PATH={libs} LD_PRELOAD={pre}\nexec \"$@\"\n")
        # /proc: the stock library's logger (libjcicommon) reads /proc/<pid>/status once per thread and
        # aborts without it
        cmd = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", "/dev/null",
               "-b", "/dev/urandom", "-b", "/proc", "-q", args.qemu, "/bin/sh", "/tmp/env.sh", "/tmp/vplayer",
               "/tmp/video.records", "/tmp/video.out", "/tmp/video.sid1"]
        r = run_group(cmd, 300)
        (report / f"{name}.log").write_text(r.stdout + r.stderr)
        if "TEST stop" not in r.stdout:
            raise RuntimeError(f"{name}: the driver did not finish (rc={r.returncode})\n{r.stdout[-1500:]}")
        out = (work / "video.out").read_bytes() if (work / "video.out").exists() else b""
        tests = [x for x in r.stdout.splitlines() if x.startswith("TEST")]
        sid1 = state_text(work / "video.sid1")
        runs[name] = (out, tests, sid1, state_text(work / "waa-aac/video"))
    (plain, t0, s0, e0), (fixed, t1, s1, e1) = runs["V_video_stock"], runs["V_video_aacfix"]
    sent = b"".join(first + second)
    need(plain == sent and fixed == sent and t0 == t1 and "TEST pushed=%d failed=0" % len(first + second) in t1
         and t1.count("TEST play rc=1") == 1 and t1.count("TEST deinit rc=1") == 2 and not s0 and not e0,
         f"V the stock video push delivers the same {len(sent)} bytes and return codes with and without the "
         f"adapter ({len(plain)} / {len(fixed)} bytes; {t0} / {t1}); no video state without it")
    keys = daemon_video_keys()
    need(keys and all(k in s1 for k in keys) and all(k in e1 for k in keys),
         f"V the state carries every key the daemon reads ({keys}): {sorted(s1)}")
    num = lambda st, k: int(st.get(k, -1))
    need(s1.get("vidmon") == "1" and s1.get("resolved") == "1" and s1.get("pub") == "thread" and num(s1, "sid") == 1 and num(s1, "ended") == 1
         and num(s1, "frames") == len(first) and num(s1, "bytes") == sum(map(len, first))
         and num(s1, "keys") == 2 and num(s1, "frame_max") == 50000 and num(s1, "starts") == 0
         and num(s1, "fails") == 0 and num(s1, "probe") == 1 and num(s1, "out") == len(first)
         and s1.get("vdrop") == "-",
         f"V session 1 at its deinit: {len(first)} frames in and at the display sink, {sum(map(len, first))} "
         f"bytes, 2 key frames, largest 50000, no start (the driver's play has no player: the stock play refuses "
         f"it, rc=1; a play the stock takes counts, host case VH), no failed push, no decoder made (vdrop=-: the stand-in pipeline has none; the real one is waa/tests/vpudec): {s1}")
    oworst = [list(map(int, w.split("/"))) for w in s1.get("oworst", "-").split(",") if w != "-"]
    need(num(s1, "out_max") >= 450 and oworst and oworst[0][1] == num(s1, "out_max") and len(oworst) <= 10
         and num(s1, "out_gap500") <= num(s1, "out_gap250") <= num(s1, "out_gap100") and num(s1, "out_gap100") >= 1,
         f"V the display side sees the 600 ms pause too (decoupled by the appsrc queue: at least 450 ms): "
         f"{s1.get('out_max')} {s1.get('oworst')}")
    worst = [list(map(int, w.split("/"))) for w in s1.get("worst", "-").split(",") if w != "-"]
    by_size = {w[2]: w for w in worst}
    a, b, c = by_size.get(50000), by_size.get(4000), by_size.get(4100)
    # at/gap/size/before_frames/before_kib/after_frames/after_kib/key/quiet (nine fields: the push's timestamp is
    # the receiver's own dequeue time, not the phone's, and not kept)
    need(a is not None and a[1] >= 600 and 1 <= a[3] <= 30 and a[5] >= 1 and a[6] >= 49 and a[7] == 1
         and a[8] >= 29 * 33 + 600 and b is not None and b[1] >= 300 and b[7] == 0
         and c is not None and all(len(w) == 9 for w in worst)
         and c[1] >= 150 and 4200 not in by_size and num(s1, "gap_max") >= 600
         and num(s1, "gap500") >= 1 and num(s1, "gap250") >= 2 and num(s1, "gap100") >= 3
         and len(worst) <= 10 and worst == sorted(worst, key=lambda w: -w[1]),
         f"V the pauses are among the worst gaps (the IDR after 600 ms: key, quiet since the 40 KB key "
         f"frame, the second before and after it), the frame after a play is not a gap: {s1.get('worst')}")
    bursts = [list(map(int, x.split("/"))) for x in s1.get("burst", "").split(",") if x]
    top = max(bursts, key=lambda x: x[3]) if bursts else None
    need(len(bursts) == 2 and all(len(x) == 5 for x in bursts) and top and top[3] >= 49 and top[2] >= 1
         and top[4] < 500 and top[0] - top[1] // 60000 in (0, 1),
         f"V the busiest 500 ms holds the 50000-byte IDR (minute/at/frames/kib/arrive_ms): {bursts}")
    fps = [int(x) for x in s1.get("fin", "").split(",") if x]
    fout = [int(x) for x in s1.get("fout", "").split(",") if x]
    kib = [int(x) for x in s1.get("kib", "").split(",") if x]
    fmax = [int(x) for x in s1.get("fmax", "").split(",") if x]
    total = sum(map(len, first))
    need(len(fps) == len(kib) == len(fmax) == len(fout) == 64 and sum(fps) == len(first) == sum(fout)
         and total / 1024 <= sum(kib) <= total / 1024 + 16 and max(fmax) == 49,
         f"V the per-second ring of session 1 holds all its frames (in {fps}, out {fout}, kib {kib}, fmax {fmax})")
    need(num(e1, "sid") == 2 and num(e1, "ended") == 1 and num(e1, "frames") == 5 and num(e1, "keys") == 1
         and num(e1, "bytes") == sum(map(len, second)) and num(e1, "starts") == 0 and num(e1, "out") == 5,
         f"V after the deinit the next frames start session 2, published by its own deinit (5 frames, one key frame behind a 3-byte start "
         f"code): {e1}")


def state_text(p):
    return state_text_of(p.read_text()) if p.exists() else {}


def state_text_of(text):
    return dict(kv.split("=", 1) for kv in text.split() if "=" in kv)


def daemon_video_keys():
    """Every key waa/daemon/video.c reads from the video state (its video_keys[])."""
    src = HERE.parent.parent / "daemon/video.c"
    keys = re.search(r"video_keys\[\] = \{([^}]*)\}", src.read_text() if src.exists() else "")
    return re.findall(r'"([a-z_0-9]+)"', keys[1]) if keys else []


def main():
    ap = argparse.ArgumentParser()
    for n in ("stock", "qemu", "proot", "cross", "oem"):
        ap.add_argument("--" + n, required=True)
    ap.add_argument("--output", type=Path)
    # an investigation run: only these cushion cases (W37..W47), --repeat times, each repetition's numbers on stdout
    # (and the merged timeline around a failure); --trace: the cushion case runs the trace build (make CU_TRACE=1)
    ap.add_argument("--only", type=lambda s: [c for c in s.split(",") if c])
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("--trace", action="store_true")
    args = ap.parse_args()
    if args.only and not set(args.only) <= {f"W{i}" for i in range(37, 48)}:
        ap.error(f"--only selects among the cushion cases W37..W47: {args.only}")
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
        # the own decode path's fault builds (Makefile OWN_CHAIN, COLD_MS): a chain that cannot be built, one that never
        # outputs, a slow decoder (30 ms per unit against 21.3 ms of audio), one whose every pipeline posts a bus
        # ERROR after 100 buffers, and a cold decoder (its streaming thread stalls 5 s at its first buffer)
        for name, var in (("nochain", "OWN_CHAIN=aacparse ! nosuchdecoder ! audioresample"),
                          ("noout", "OWN_CHAIN=aacparse ! beepdec ! audioresample ! identity drop-probability=1.0"),
                          ("slow", "OWN_CHAIN=aacparse ! beepdec ! identity sleep-time=30000 ! audioresample"),
                          ("buserr", "OWN_CHAIN=aacparse ! beepdec ! identity error-after=100 ! audioresample"),
                          ("buserr5", "OWN_CHAIN=aacparse ! beepdec ! identity error-after=5 ! audioresample"),
                          ("buserr1500", "OWN_CHAIN=aacparse ! beepdec ! identity error-after=1500 ! audioresample"),
                          ("stallcycle", "STALL_AFTER=100"), ("transient", "FAIL_FIRST=2"),
                          ("refuse100", "REFUSE_AFTER=100"), ("nocushion", "NO_CUSHION=1"),
                          ("shortclean", ["CLEAN_MS=8000", "SHRINK_MS=400"]),
                          ("cold", "COLD_MS=5000")):
            subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work / name}", f"CROSS_COMPILE={args.cross}",
                            *(var if isinstance(var, list) else [var])], check=True)
            shutil.copy(work / name / "libwaa-aacfix.so", work / f"libwaa-aacfix-{name}.so")
        subprocess.run([cc, *ARM, "-fPIC", "-shared", "-o", str(work / "alsa_pace.so"), str(HERE / "alsa_pace.c"),
                        "-ldl", "-lpthread"], check=True)
        lib = args.stock / "usr/lib"
        subprocess.run([cc, *ARM, "-o", str(work / "player"), str(HERE / "player.c"), f"-L{lib}",
                        f"-L{args.stock}/jci/lib", "-Wl,--no-as-needed", "-laap_adplayer", "-lpthread", "-ldl",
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
        subprocess.run([cc, *ARM, "-o", str(work / "vplayer"), str(HERE / "vplayer.c"), f"-L{lib}",
                        f"-L{args.stock}/jci/lib", "-Wl,--no-as-needed", "-laap_vdplayer",
                        *[str(lib / n) for n in ("libgstreamer-0.10.so.0", "libgstapp-0.10.so.0",
                                                 "libgobject-2.0.so.0", "libglib-2.0.so.0")],
                        "-Wl,--allow-shlib-undefined",
                        f"-Wl,-rpath-link,{lib}:{args.stock}/lib:{args.stock}/jci/lib"], check=True)
        asc, raw, adts = adts_frames((HERE / "tone-1khz-48k-stereo.aac").read_bytes())
        print(f"fixture: {len(raw)} access units, AudioSpecificConfig {asc.hex()}", flush=True)
        f_raw = records(work / "raw.frames", [asc] + raw)
        f_adts = records(work / "adts.frames", adts)
        f_nocfg = records(work / "nocfg.frames", raw)
        f_cfg441 = records(work / "cfg441.frames", [bytes.fromhex("1210")] + raw)
        f_he = records(work / "he.frames", [bytes.fromhex("2b10")] + raw[:40])
        f_two = records(work / "two.frames", raw[:10] + [asc] + raw[10:20] + [asc] + raw[20:40])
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

        if args.only:
            return cushion_only(args, work, report)

        ok, text = host_slots(work, report)
        need(ok, "S the adapter's player slots on the host (standin.c, fixed player address):\n" + text.strip())
        ok, text = host_video(work, report)
        need(ok, "VH the video measurement on the host (vstandin.c, two threads):\n" + text.strip())
        selftest(args, work, report, need)
        ok, text = host_sched(work, report)
        need(ok, "SC the own decode thread's scheduling (host, interposed pthread calls):\n" + text.strip())
        longest, daemon_part, missing, value, value_key, tail = state_width()
        need(longest <= 4088 and not missing and value <= 23 and tail == STATE_TAIL,
             f"SW the state line at its widest: {longest} bytes (SPEC3: at most 4088, the daemon reads 4096); every "
             f"key the daemon reads present (within the first {daemon_part} bytes); missing {missing}; the longest "
             f"value {value} characters ({value_key}; the daemon rejects 24 or more); the line ends with {tail}")
        installer_selftest(args, work, report, need)
        ok, text = host_patch(work, report)
        need(ok, "PH the patch sequence of chswap.c, vwin.c and ping.c on the host (mprotect failing on request):\n"
             + text.strip())
        cushion_checks(need)
        ok, text = host_pace(work, report)
        need(ok, "AP the test device paces a reused handle address at its new rate (host):\n" + text.strip())
        ok, text = host_cush(work, report)
        need(ok, "CU the playout cushion's state machine on a simulated clock (host):\n" + text.strip())
        # O: the offer guard, armed, on a unit whose own decoder self-test passed (SPEC.md "Interface")
        (work / "waa").mkdir()
        (work / "waa/aap-ucp.aac.xml").write_text("DERIVED\n")
        (work / "waa/aac-selftest").write_text("pass ms=1900 bytes=576000 build=gate\n")
        for p in (work / "waa-aac/state", work / "waa-aac/chswap"):
            if p.exists():
                p.unlink()
        libs = "/jci/lib:/usr/lib:/lib"
        (work / "env.sh").write_text(f"export HOME=/tmp LD_LIBRARY_PATH={libs} LD_PRELOAD=/tmp/libwaa-aacfix.so\n"
                                     'exec "$@"\n')
        r = subprocess.run([args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp",
                            "-b", f"{work}/waa:/data_persist/mx5-aa-dr/waa", "-b", "/dev/null", "-q", args.qemu,
                            "/bin/sh", "/tmp/env.sh", "/tmp/xmlopen", "/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml",
                            "unknown"],
                           env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True, timeout=120,
                           start_new_session=True)
        (report / "O_offer_armed.log").write_text(r.stdout + r.stderr)
        st = state(work)
        sw = (work / "waa-aac/chswap").read_text().split() if (work / "waa-aac/chswap").exists() else []
        need(r.stdout.count("TEST xml DERIVED") == 2 and st.get("offer") == "aac" and st.get("first") == "pcm"
             and st.get("armed") == "1" and sw[:2] == ["skip", "why=exe"] and st.get("advert") == "stock"
             and st.get("offer_why") == "-",
             f"O the derived attribute file with the slot repair armed and the self-test passed: opened as itself "
             f"twice, offer=aac first=pcm, advert=stock (not aap_service: nothing to patch), chswap {sw}: "
             f"{r.stdout.strip()} {st}")
        need("TEST unknown pushes answered -2" in r.stdout and st.get("unknown_media_pushes") == "4"
             and st.get("aac_players") == "0" and st.get("pcm_media_pushes") == "0" and st.get("no_config") == "0",
             f"O pushes to players whose construction the adapter never saw, in an AAC offer: the 4 to the media "
             f"stream counted (unknown_media_pushes), the 3 to guidance not, nothing else counted, the stock push's "
             f"answers unchanged (hy4 R5): {st}")
        # O2/O3: no AAC offer without this unit's passed self-test: the live file is opened (SPEC.md "Interface")
        live = (args.stock / "etc/aap_system_attributes_UCP.xml").read_text().splitlines()[0]
        for label, marker in (("O2", None), ("O3", "fail why=eos ms=900 build=gate\n"), ("O4", "passed\n")):
            for p in (work / "waa-aac/state", work / "waa-aac/chswap", work / "waa/aac-selftest"):
                if p.exists():
                    p.unlink()
            if marker:
                (work / "waa/aac-selftest").write_text(marker)
            r = subprocess.run([args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp",
                                "-b", f"{work}/waa:/data_persist/mx5-aa-dr/waa", "-b", "/dev/null", "-q", args.qemu,
                                "/bin/sh", "/tmp/env.sh", "/tmp/xmlopen", "/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml"],
                               env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True, timeout=120,
                               start_new_session=True)
            (report / f"{label}_offer_selftest.log").write_text(r.stdout + r.stderr)
            st = state(work)
            need(r.stdout.count("TEST xml " + live) == 2 and st.get("offer") == "stock"
                 and st.get("offer_why") == "selftest" and st.get("advert") == "stock"
                 and not (work / "waa-aac/chswap").exists(),
                 f"{label} self-test marker {marker!r}: the live attribute file opened instead (twice), offer=stock "
                 f"offer_why=selftest, nothing patched: {r.stdout.strip()[:200]} {st}")
        (work / "waa/aac-selftest").write_text("pass ms=1900 bytes=576000 build=gate\n")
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
        # the whole 3 s clip at the stock decoder's 44.1 kHz is 2.76 s of 48 kHz-counted samples: with the device paced at
        # its own rate (alsa_pace.c) all of it plays (2.74 s); paced at 48 kHz the device ran 8.8 % fast and 1.7-2.1 s did
        need(sec > 2.5 and 900 < hz < 1150, f"C ADTS frames, stock player: the whole tone ({sec:.2f} s at {hz:.0f} Hz)")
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
        need(st.get("configs") == "2" and st.get("wrapped") == "40" and st.get("defaulted") == "1"
             and st.get("no_config") == "0" and st.get("bad_config") == "0" and st.get("asc") == asc.hex(),
             f"F a configuration after units and again mid-stream: both taken, never pushed, all 40 units wrapped "
             f"(the first 10 with the advertised default): {st}")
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
             and st1.get("armed") == "1" and st1.get("slot_moved") == "0" and st1.get("pcm_starts") == "1"
             and int(st1.get("dev_nz", -1)) > 0 and 0 <= int(st1.get("first_write_ms", -1)) < 3000
             and int(st1.get("xrun", -1)) >= 0 and st1.get("stops") == "0" and st1.get("ls_n") == "0",
             f"P PCM: every byte played with and without aacfix is the same ({len(plain)} and {len(fixed)} bytes, "
             f"first difference at {next((k for k, (x, y) in enumerate(zip(plain, fixed)) if x != y), -1)}), "
             f"nothing counted but the PCM media player, its pushes and their {p_bytes} bytes, and its non-zero frames "
             f"at the media device from its first push on (dev_nz, first_write_ms); the slot repair armed and idle "
             f"(one media player): {st1}")
        # The standing-delay correction hands 1008 stereo frames for 64
        # units. Verify that stock plays those hand-offs without padding.
        blocks = [pcm[u * 4096:(u + 1) * 4096] for u in range(90)]
        for u in range(12, 76):
            blocks[u] = blocks[u][:-16 * 4]
        shortened = records(work / "pcm_short.frames", blocks)
        capture, _, _ = run_case(args, work, report, "P_short_pcm_stock", shortened, 3, False)
        need(b"".join(blocks[11:77]) in capture,
             "P stock PCM preserves all 64 shorter hand-offs and their adjoining full units")
        # P2 (Codex F9): the stock PCM media player resumed (Stop, Start) and sent silence: dev_nz belongs to the latest
        # Start (reset at its play), so the earlier tone's device frames are not credited to it
        f_pres = work / "pcm_resume.frames"
        f_pres.write_bytes(records(work / "pres1.frames", [pcm[i:i + 4096] for i in range(0, 48000 * 4 * 3 // 2, 4096)])
                           .read_bytes() + struct.pack("<I", 0xFFFFFFFF)
                           + records(work / "pres2.frames", [bytes(4096)] * 70).read_bytes())
        _, st, _ = run_case(args, work, report, "P2_pcm_resume_aacfix", f_pres, 3, True)
        need(st.get("pcm_starts") == "2" and st.get("dev_nz") == "0" and int(st.get("first_write_ms", -1)) >= 0,
             f"P2 PCM tone, Stop, Start, then silence on the stock PCM media player: dev_nz=0 for the latest Start, the "
             f"session's first write kept: {st}")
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
             and st.get("pcm_starts") == "1" and st.get("reactivated") == "0" and int(st.get("dev_nz", -1)) > 0
             and int(st.get("first_write_ms", -1)) >= 0,
             f"M PCM media in an aac-mode start (two players, one block) with the adapter: the tone ({sec:.2f} s at "
             f"{hz:.0f} Hz), nothing taken or wrapped, counted as PCM media, the slot moved once, its frames at the "
             f"media device counted: {st}")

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
        # W: the playback path of an AAC offer (README "Playback path"; SPEC3.md): one AAC player (the AAC-only advert),
        # the derived file opened first (player.c offer) with the self-test marker "pass". The stock AAC player is never
        # fed: every case checks that no buffer reached its pipeline (alsa_pace.c WAA_APPSRC_LOG)
        (work / "waa/aac-selftest").write_text("pass ms=1900 bytes=576000 build=gate\n")
        _, raw_b, _ = adts_frames((HERE / "tone-1500hz-48k-stereo.aac").read_bytes())
        _, sil, _ = adts_frames((HERE / "silence-48k-stereo.aac").read_bytes())
        _, quiet, _ = adts_frames((HERE / "quiet-95db-48k-stereo.aac").read_bytes())
        offer = ("0xa03", "alone", "offer")

        def wcase(label, ops, lib, what, check, extra=(), env="", pipelines=True):
            frames = script(work / f"{label}.frames", ops)
            out, st, text = run_case(args, work, report, label, frames, 1, True, offer + tuple(extra), lib=lib, env=env)
            sec, hz = tone(out)
            cap = bands((work / "capture.raw").read_bytes()) if (work / "capture.raw").exists() else {}
            pipe = re.search(r"TEST aac pipeline=(\S+)", text)
            log = (work / "appsrc.log").read_text().split() if (work / "appsrc.log").exists() else []
            fed = [int(log[i + 1]) for i in range(0, len(log) - 1, 2) if pipe and log[i] == pipe.group(1)]
            others = sum(1 for i in range(0, len(log) - 1, 2) if not pipe or log[i] != pipe.group(1))
            keys = ("path", "own_units", "own_pcm", "own_first_ms", "own_err", "rescued", "switch", "verdict",
                    "verdict_why", "win_units", "win_out", "own_rebuild", "own_drop", "own_q_max", "resc_ok",
                    "resc_wait", "own_nz", "dev_nz", "first_write_ms", "stop_ms_max", "own_cpu_ms", "own_sched",
                    "own_aff", "sess", "starts", "wrapped", "advert", *STATE_TAIL)
            summary = " ".join(f"{k}={st.get(k)}" for k in keys)
            stops = re.findall(r"stop rc=\d+ ms=(\d+)", text)
            need(check(sec, hz, st, cap) and "TEST deinit rc=0" in text and not fed and (others > 0) == pipelines,
                 f"{label} {what}: {sec:.2f} s at {hz:.0f} Hz; capture {cap}; stop ms {stops}; buffers into the AAC "
                 f"player {len(fed)} {fed[:3]}, into other appsrcs {others}; {summary}")
            return st

        num = lambda st, k: int(st.get(k, -9))
        clean = lambda st: st.get("verdict") == "-" and st.get("verdict_why") == "-" and st.get("switch") == "0"
        own_ok = lambda st: st.get("path") == "own" and clean(st) and st.get("own_rebuild") == "0"
        heard = lambda cap, s: cap.get("a", 0) >= s
        # the finished Start latched at the Stop (meas17 P3); every case ends with the driver's Stop, then its deinit:
        # the deinit adds no Start (ls_n == starts)
        latched = lambda st: num(st, "ls_n") == num(st, "starts") == num(st, "stops") and num(st, "ls_dur") > 0 \
            and num(st, "ls_stop") > 0 and num(st, "ls_act") == num(st, "act_ms")
        wcase("W1_healthy", [("u", raw)], "libwaa-aacfix.so",
              "a healthy track: decoded by the own path at 48 kHz into the rescue PCM player",
              lambda sec, hz, st, cap: own_ok(st) and 900 < hz < 1060 and heard(cap, 2.5)
              and num(st, "own_units") == len(raw) and num(st, "own_pcm") > 400000 and 0 <= num(st, "own_first_ms") < 3000
              and st.get("defaulted") == "1" and st.get("sess") == "1" and st.get("gen") == st.get("pid")
              and num(st, "resc_ok") > 100 and 0 <= num(st, "first_write_ms") < 3000 and num(st, "own_cpu_ms") > 0
              and st.get("own_skip") == "0" and st.get("own_fail") == "-"
              and num(st, "own_nz") >= 100 and num(st, "dev_nz") > 0
              and re.fullmatch(r"(fifo|rr|other|x)/\d+>other/0", st.get("own_sched", "")) is not None
              and st.get("own_aff") not in (None, "0x0")
              and st.get("pi") == "1" and 0 <= num(st, "act_ms") < 3000 and num(st, "act_max") == num(st, "act_ms")
              and num(st, "own_rx") == len(raw) and latched(st) and num(st, "ls_n") == 1
              and num(st, "ls_units") == len(raw) and num(st, "ls_nz") == num(st, "own_nz")
              and num(st, "ls_nz0") == num(st, "own_nz0") and 0 < num(st, "ls_dev") == num(st, "dev_nz")
              and num(st, "ls_wait") == 0)
        wcase("W2_config", [("u", [asc] + raw)], "libwaa-aacfix.so", "configuration + units: the own path",
              lambda sec, hz, st, cap: own_ok(st) and heard(cap, 2.5) and st.get("configs") == "1"
              and st.get("defaulted") == "0")
        wcase("W3_three_then_gap", [("u", raw[:3]), ("u", raw[3:4]), ("gap", 6000), ("u", raw[4:])],
              "libwaa-aacfix.so", "three units, 6 s without media, then the rest: nothing judged",
              lambda sec, hz, st, cap: own_ok(st) and heard(cap, 2.5) and num(st, "own_units") == len(raw))
        # ... and its arrival gaps file (gaps.c, README "Every arrival gap"), finished by the deinit: the 6 s gap
        # in the driver clock's bounds, counted, and the 2 s from the last unit to the driver's Stop as a lower bound
        recs = gap_records(work)
        header = (work / "waa-aac/gaps").read_text().splitlines()[0]
        finished = state(work)
        need(f"closed={finished['sess']}" in header.split() and "live=0/0" in header.split() and f" pid={finished['pid']} " in header,
             "W3 final gap bucket identifies the deinitialized player session")
        segs = pushes(work)
        flat = [x for seg in segs for x in seg]
        ivs = [((b[0] - a[1]) / 1000 - 1, (b[1] - a[0]) / 1000 + 1) for a, b in zip(flat, flat[1:])]
        six = [iv for iv in ivs if iv[1] >= 5000]
        gaps = [g for r in recs for g in r["gaps"]]
        closed = [g for g in gaps if not g[3] and g[1] - g[0] >= 5000]
        need(len(recs) >= 1 and len(six) == 1 and len(closed) == 1 and six[0][0] <= closed[0][1] - closed[0][0] <= six[0][1]
             and sum(r["n"][1] for r in recs) >= 1 and sum(r["n"][2] for r in recs) == 1
             and any(g[3] and 1500 <= g[1] - g[0] <= 3500 for g in gaps),
             f"W3 gaps file: the 6 s gap ({six}) recorded, counted at 200 and 1000 ms, the silence before the Stop a "
             f"lower bound: {recs}")
        wcase("W4_five_stop_start", [("u", raw[:5]), ("restart",), ("u", raw)], "libwaa-aacfix.so",
              "5 units, a Stop, a Start, then the track", lambda sec, hz, st, cap: own_ok(st) and heard(cap, 2.5)
              and st.get("starts") == "2")
        wcase("W5_pause_early", [("u", raw[:47]), ("restart",), ("u", raw_b)], "libwaa-aacfix.so",
              "a pause 1 s after the start, 1 kHz before and 1.5 kHz after: both heard",
              lambda sec, hz, st, cap: own_ok(st) and cap.get("a", 0) >= 0.5 and cap.get("b", 0) >= 2.0
              and num(st, "stop_ms_max") > 0 and latched(st) and num(st, "ls_n") == 2 and num(st, "act_ms") >= 0
              and num(st, "act_max") >= num(st, "act_ms") and num(st, "ls_units") == len(raw_b)
              and num(st, "own_rx") == 47 + len(raw_b) and num(st, "ls_dev") > 0 and num(st, "ls_nz") > 0
              and num(st, "stop_ms_max") >= num(st, "ls_stop"))
        wcase("W6_mute_x3", [("u", raw[:40]), ("restart",), ("u", raw_b[:40]), ("restart",), ("u", raw[40:80]),
                             ("restart",), ("u", raw_b[40:])], "libwaa-aacfix.so",
              "mute three times within 10 s (Stop/Start), the tones alternating: every part heard",
              lambda sec, hz, st, cap: own_ok(st) and cap.get("a", 0) >= 1.0 and cap.get("b", 0) >= 1.5
              and st.get("starts") == "4" and latched(st) and num(st, "ls_units") == len(raw_b) - 40)
        wcase("W7_gap_then_burst", [("u", raw[:20]), ("gap", 4000), ("burst", 188), ("u", (raw * 2)[20:208]),
                                    ("u", raw)], "libwaa-aacfix.so",
              "a 4 s gap, then 188 units at once: no failure, the newest second kept (own_skip), sound resumes",
              lambda sec, hz, st, cap: own_ok(st) and heard(cap, 2.0) and num(st, "own_q_max") <= 141
              and num(st, "own_skip") > 0)
        wcase("W8_cold_decoder", [("u", raw), ("u", raw_b * 2)], "libwaa-aacfix-cold.so",
              "a cold decoder (no PCM for 5 s while 3 s of 1 kHz then 1.5 kHz arrive), then it decodes: no failure, "
              "and what is heard after its first PCM is the newest second (at most about 1.5 s of the stale 1 kHz)",
              lambda sec, hz, st, cap: own_ok(st) and num(st, "own_first_ms") >= 5000 and cap.get("a", 0) <= 1.5
              and cap.get("b", 0) >= 2.0 and num(st, "own_skip") > 0 and num(st, "own_q_max") <= 141)
        wcase("W9_never_outputs", [("u", raw * 8)], "libwaa-aacfix-noout.so",
              "a decoder that never outputs: rebuilt at once, verdict own-noout at the 2nd failure (PCM only for later "
              "sessions); rebuilds go on, at most one per 141 units",
              lambda sec, hz, st, cap: st.get("path") == "own" and st.get("verdict") == "aac-dead"
              and st.get("verdict_why") == "own-noout" and 2 <= num(st, "own_rebuild") <= 1 + 8 * 142 // 141
              and num(st, "win_units") >= 141 and st.get("switch") == "0")
        wcase("W10_cannot_build", [("u", raw * 2)], "libwaa-aacfix-nochain.so",
              "a pipeline that cannot be built: tried again at once, verdict own-build at the 2nd failure, then again "
              "at most once per 141 units",
              lambda sec, hz, st, cap: st.get("verdict") == "aac-dead" and st.get("verdict_why") == "own-build"
              and 1 <= num(st, "own_rebuild") <= 1 + 2 * 142 // 141 and st.get("switch") == "0", pipelines=False)
        wcase("W11_bus_error", [("u", raw * 5)], "libwaa-aacfix-buserr.so",
              "a bus error after 100 buffers of every pipeline: rebuilt, the music keeps coming back; verdict own-error "
              "at the 4th failure (short-lived pipelines)",
              lambda sec, hz, st, cap: st.get("path") == "own" and st.get("verdict") == "aac-dead"
              and st.get("verdict_why") == "own-error" and num(st, "own_rebuild") >= 3 and heard(cap, 4.0)
              and st.get("own_fail") == "own-error")
        wcase("W21_buserr5", [("u", raw * 20)], "libwaa-aacfix-buserr5.so",
              "an error every 5 buffers for 60 s: verdict own-error at the 4th failure, rebuilds bounded (at most "
              "1 + 2840 / 141)",
              lambda sec, hz, st, cap: st.get("verdict") == "aac-dead" and st.get("verdict_why") == "own-error"
              and 4 <= num(st, "own_rebuild") <= 1 + 20 * 142 // 141 and num(st, "own_drop") > 0)
        wcase("W22_stallcycle", [("u", raw * 12)], "libwaa-aacfix-stallcycle.so",
              "every pipeline plays 100 units, then stalls: rebuilt each time, verdict own-stall at the 4th failure",
              lambda sec, hz, st, cap: st.get("verdict") == "aac-dead" and st.get("verdict_why") == "own-stall"
              and 3 <= num(st, "own_rebuild") <= 1 + 12 * 142 // 141 and heard(cap, 4.0))
        wcase("W23_rare_errors", [("u", raw * 25)], "libwaa-aacfix-buserr1500.so",
              "a bus error after 1500 buffers of every pipeline (over 30 s of healthy output each): two rebuilds about "
              "32 s apart, the streak starts again each time: no verdict",
              lambda sec, hz, st, cap: st.get("path") == "own" and clean(st) and num(st, "own_rebuild") == 2
              and st.get("own_fail") == "own-error"
              and heard(cap, 30.0))
        # a long healthy track (76 s, the unmodified library): what must hold on the car. In units, whatever the emulation's
        # speed: every unit fed, at most one dropped (the last, still undecoded when the Stop destroys the pipeline: W1 shows
        # the same), nothing skipped, no rebuild, no refusal;
        # in the capture: the 0.1 s blocks that are not the tone stay within what the 24 junctions of the repeated 3 s
        # clip explain (its encoder priming at each junction: at most two blocks each, 0.2 s). With the driver paced by the
        # clock the server shows 2.3 s, one block per junction; a feed 4 % slower than the device (the old sleep per push)
        # showed 20 s here: 10 ms of the sink's silence about every 0.3 s.
        wcase("W36_long_healthy", [("u", raw * 25)], "libwaa-aacfix.so",
              "76 s of the tone, healthy: no skip, no drop but the last unit, no rebuild; 'o' within the clip junctions",
              lambda sec, hz, st, cap: own_ok(st) and num(st, "own_units") == 25 * len(raw)
              and num(st, "own_rx") == 25 * len(raw) and num(st, "own_drop") <= 1 and num(st, "own_skip") == 0
              and num(st, "resc_wait") == 0 and cap.get("o", 99) <= 0.2 * 25 and heard(cap, 70.0))
        wcase("W24_transient", [("u", raw * 7), ("u", raw_b * 2)], "libwaa-aacfix-transient.so",
              "the first two pipelines never output, then the decoder works: verdict own-noout at the 2nd failure, "
              "and the music returns in the same Start",
              lambda sec, hz, st, cap: st.get("verdict") == "aac-dead" and st.get("verdict_why") == "own-noout"
              and cap.get("b", 0) >= 2.0 and num(st, "own_rebuild") >= 2)
        def late_act(st, before):
            """act_ms of the latest Start against the driver's clock: the play comes 100 ms before the segment's first
            push, the activation after its push number `before` (a 21 ms sleep); the byte is seen at the next decoded
            buffer, so act_ms is an upper bound: at least the pushes' span, at most 1.5 s more"""
            seg = pushes(work)[-1]
            lo = (seg[before - 1][1] - seg[0][0]) / 1000
            return lo <= num(st, "act_ms") <= lo + 1500 and num(st, "ls_act") == num(st, "act_ms") \
                and num(st, "act_max") == num(st, "act_ms")

        wcase("W25_late_activation", [("u", raw[:20]), ("restart-withheld",), ("u", raw * 4), ("activate",),
                                      ("u", raw_b * 2)], "libwaa-aacfix.so",
              "Opus F1 (late12): after a Stop the activation comes 12 s late (568 units refused): no verdict, the music "
              "after the activation is heard and it is the newest (little of the stale 1 kHz)",
              lambda sec, hz, st, cap: own_ok(st) and cap.get("b", 0) >= 4.0 and cap.get("a", 0) <= 2.8
              and num(st, "dev_nz") > 0 and late_act(st, 4 * len(raw)) and latched(st))
        wcase("W26_late_activation_silent", [("u", raw[:20]), ("restart-withheld",), ("u", raw * 2), ("activate",),
                                             ("u", raw_b * 3)], "libwaa-aacfix.so",
              "its control: a late activation (6 s of refusals, under the 470-unit rule), then the media device gets "
              "only zeros: not-routed, judged on the sound pushed since the activation (235 units)",
              lambda sec, hz, st, cap: st.get("verdict") == "aac-dead" and st.get("verdict_why") == "not-routed"
              and num(st, "dev_nz") == 0 and num(st, "win_units") >= 235, env="WAA_ZERO_MEDIA=1")
        wcase("W12_slow_decoder", [("u", raw * 4)], "libwaa-aacfix-slow.so",
              "a decoder slower than the stream (71 %): the queue is bounded by dropping (141), all it decodes is played "
              "(no skip: it is not catching up; the device underruns between its buffers): no failure; every unit "
              "received is in own_rx, fed or not",
              lambda sec, hz, st, cap: own_ok(st) and num(st, "own_drop") > 0 and num(st, "own_q_max") <= 141
              and num(st, "own_skip") == 0 and num(st, "dev_nz") >= 4 * 48000
              and num(st, "own_rx") == 4 * len(raw) > num(st, "own_units"))
        wcase("W13_quiet", [("u", quiet)], "libwaa-aacfix.so",
              "6 s of music at -95 dBFS (decoded to zero): no verdict of any kind",
              lambda sec, hz, st, cap: own_ok(st) and num(st, "own_pcm") > 800000)
        wcase("W14_silence", [("u", sil * 3)], "libwaa-aacfix.so", "9 s of encoded digital silence: no verdict",
              lambda sec, hz, st, cap: own_ok(st) and num(st, "own_pcm") > 1200000 and num(st, "own_nz") == 0)
        wcase("W15_not_routed", [("u", raw * 3)], "libwaa-aacfix.so",
              "audible music decoded while the media device gets nothing but zeros: verdict not-routed",
              lambda sec, hz, st, cap: st.get("verdict") == "aac-dead" and st.get("verdict_why") == "not-routed"
              and num(st, "dev_nz") == 0 and num(st, "win_units") >= 235 and st.get("own_rebuild") == "0",
              env="WAA_ZERO_MEDIA=1")
        wcase("W16_refused_silent", [("u", sil[:20]), ("restart-withheld",), ("u", sil * 10)], "libwaa-aacfix.so",
              "after a Stop the stream is not activated again for 30 s while the phone sends silence: nothing is "
              "handed to the rescue player before its activation (the playout cushion keeps the newest second, the "
              "rest is dropped: own_skip), so the stock push refuses nothing: nothing judged",
              lambda sec, hz, st, cap: own_ok(st) and num(st, "resc_wait") == 0 and num(st, "rescued") <= 20
              and num(st, "own_skip") > 1000 and num(st, "act_ms") == -1 and num(st, "ls_act") == -1
              and num(st, "ls_wait") == num(st, "resc_wait") and latched(st))
        wcase("W17_refused_stop_start", [("u", raw[:40]), ("restart-withheld",), ("u", raw[40:100]), ("restart",),
                                         ("u", raw_b)], "libwaa-aacfix-nocushion.so",
              "R01 (the build without the playout cushion: the cushion hands nothing before the activation, so only its "
              "fallback, today's direct push, fills the stock retry list): "
              "after a Stop the stream is not activated again, so the REAL stock push refuses the rescue player's "
              "buffers and holds them on its retry list; then Stop (rescue first, then the AAC player, on one thread) "
              "and Start with activation: the 1.5 kHz part is heard and no buffer ever enters the AAC player's pipeline",
              lambda sec, hz, st, cap: own_ok(st) and num(st, "resc_wait") > 0 and cap.get("a", 0) >= 0.5
              and cap.get("b", 0) >= 2.0 and st.get("starts") == "3" and latched(st) and num(st, "ls_units") == len(raw_b))
        wcase("W19_refused_music", [("u", raw[:20]), ("restart-withheld",), ("u", raw * 8)], "libwaa-aacfix.so",
              "after a Stop the stream is not activated again while the phone sends 24 s of music: every push of the "
              "Start refused, never activated: 600 units' worth of decoded sound and none at the device: not-routed",
              lambda sec, hz, st, cap: st.get("verdict") == "aac-dead" and st.get("verdict_why") == "not-routed"
              and num(st, "win_units") >= 600 and num(st, "dev_nz") == 0 and st.get("own_rebuild") == "0"
              and num(st, "act_ms") == -1 and num(st, "act_max") >= 0 and latched(st) and num(st, "ls_dev") == 0
              and num(st, "ls_nz0") >= 600)
        wcase("W27_accepted_then_refused", [("u", raw * 8)], "libwaa-aacfix-refuse100.so",
              "hy4 A1: 100 pushes accepted, then every push refused (as the stock push: 40 ms each) for 20 s of audible "
              "music in the same Start, the device having played the first ones: no verdict",
              lambda sec, hz, st, cap: own_ok(st) and num(st, "resc_ok") == 100 and num(st, "resc_wait") > 200
              and latched(st) and num(st, "ls_wait") == num(st, "resc_wait"))
        wcase("W28_first_start_late_activation", [("u", raw * 3 + raw[:94]), ("activate",), ("u", raw_b + raw_b[:58])],
              "libwaa-aacfix.so",
              "Fable e2: a session's first Start, the activation withheld for 520 units (the stock push accepts and keeps "
              "everything; the adapter hands it 50 at most): no verdict, and after the activation the heard audio is the "
              "new one (at most about 1 s of the old)",
              lambda sec, hz, st, cap: own_ok(st) and cap.get("b", 0) >= 2.5 and cap.get("a", 0) <= 1.6
              and num(st, "own_skip") > 0 and late_act(st, 3 * len(raw) + 94), extra=("noactive",))
        wcase("W29_first_start_activation_4s", [("u", raw + raw[:46]), ("activate",), ("u", raw_b + raw_b[:58])],
              "libwaa-aacfix.so", "Fable e2b: the activation withheld for 188 units: no verdict, the music heard",
              lambda sec, hz, st, cap: own_ok(st) and cap.get("b", 0) >= 2.5, extra=("noactive",))
        wcase("W30_first_start_never_activated", [("u", raw * 20)], "libwaa-aacfix.so",
              "a session's first Start never activated, 60 s of tone: not-routed (rule b, 600 units' worth decoded), and "
              "the rescue player is handed 50 buffers at most (the rest discarded: own_skip)",
              lambda sec, hz, st, cap: st.get("verdict") == "aac-dead" and st.get("verdict_why") == "not-routed"
              and num(st, "win_units") >= 600 and num(st, "rescued") <= 50 and num(st, "own_skip") > 2000
              and num(st, "act_ms") == -1 and num(st, "act_max") == -1 and latched(st) and num(st, "ls_n") == 1,
              extra=("noactive",))
        race = [("u", raw[:60])]
        for _ in range(8):
            race += [("restart-withheld",), ("u", raw[:30]), ("restart",), ("u", raw[:60])]
        wcase("W20_stop_race", race, "libwaa-aacfix-nocushion.so",
              "Fable B1 on the real stock library (the build without the playout cushion, as W17): 60 units, then 8 x (Stop, Start without activation, 30 units refused "
              "and listed by the stock push, Stop, Start with activation, 60 units): the rescue player stops first, "
              "then the AAC player, on one thread; no crash, the music of every activated Start heard",
              lambda sec, hz, st, cap: own_ok(st) and st.get("starts") == "17" and num(st, "resc_wait") > 0
              and heard(cap, 8.0) and latched(st))
        pcm48 = array.array("h", [int(8000 * math.sin(2 * math.pi * 1000 * i / 48000)) for i in range(48000 * 3)
                                  for _ in (0, 1)]).tobytes()
        wcase("W18_pcm_into_aac", [("u", [pcm48[i:i + 8192] for i in range(0, len(pcm48), 8192)])], "libwaa-aacfix.so",
              "8192-byte PCM pushed to the AAC player: played through the rescue PCM player (path=pcm)",
              lambda sec, hz, st, cap: heard(cap, 1.5) and st.get("path") == "pcm" and num(st, "rescued") > 30
              and st.get("wrapped") == "0" and clean(st) and 0 <= num(st, "act_ms") < 3000
              and num(st, "dev_nz") > 0 and num(st, "first_write_ms") >= 0 and st.get("own_rx") == "0"
              # Codex F9: the activation is seen inside the first push, after the rescue player's construction and play
              # (the AAC player was activated before it): its stamp is in the later half of that push, not at its entry
              and sum(pushes(work)[0][0][:2]) / 2000 <= num(st, "start_ms") + num(st, "act_ms") + 1)
        # Codex F4: PCM into the AAC sink on a session's first Start that is not activated (the stock push accepts and
        # keeps everything before the activation): at most 50 buffers handed to the rescue player before it, the rest
        # discarded (own_skip, 4096-byte units) and answered taken; every buffer still in pcm_bytes
        sine = lambda hz, s: array.array("h", [int(8000 * math.sin(2 * math.pi * hz * i / 48000)) for i in range(48000 * s)
                                               for _ in (0, 1)]).tobytes()
        pa = [x[i:i + 8192] for x in (sine(1000, 7),) for i in range(0, len(x), 8192)][:150]
        pb = [x[i:i + 8192] for x in (sine(1500, 6),) for i in range(0, len(x), 8192)]
        wcase("W31_pcm_hold", [("u", pa), ("activate",), ("u", pb)], "libwaa-aacfix.so",
              f"{len(pa)} PCM buffers (1 kHz) into the AAC sink before the activation, then {len(pb)} (1.5 kHz) after "
              "it: the rescue player is handed 50 before it (the rest own_skip, answered 0), the new tone heard after it",
              lambda sec, hz, st, cap: st.get("path") == "pcm" and clean(st) and num(st, "rescued") == 50 + len(pb)
              and num(st, "own_skip") == (len(pa) - 50) * 2 and num(st, "pcm_bytes") == sum(map(len, pa + pb))
              and cap.get("b", 0) >= 1.5 and cap.get("a", 0) <= 2.6 and num(st, "act_ms") >= 0,
              extra=("noactive",))
        # Codex F5: a Stop of the session's AAC player before its first unit, then units (or PCM) queued behind it with no
        # Start: the Stop is recognised as the session's (its AAC player is known from its play), so nothing is built for
        # the stopped player (no pipeline, no rescue player): the units are dropped (own_drop), not fed
        wcase("W32_stop_before_unit", [("stop",), ("u", raw)], "libwaa-aacfix.so",
              "an empty Start, a Stop, then a track queued behind the Stop: no pipeline, no rescue player",
              lambda sec, hz, st, cap: st.get("path") == "own" and clean(st) and num(st, "own_units") == 0
              and num(st, "own_drop") == len(raw) and num(st, "own_rx") == len(raw) and num(st, "rescued") == 0
              and num(st, "own_rebuild") == 0 and num(st, "stops") == 2 and num(st, "ls_n") == 1, pipelines=False)
        # ... and PCM into the AAC sink after a Stop: nothing handed to the rescue player until the next Start (own_skip)
        wcase("W33_pcm_after_stop", [("u", pa[:20]), ("stop",), ("u", pb[:40])], "libwaa-aacfix.so",
              "20 PCM buffers, a Stop, 40 more queued behind it: the 40 never reach the rescue player",
              lambda sec, hz, st, cap: st.get("path") == "pcm" and clean(st) and num(st, "rescued") == 20
              and num(st, "own_skip") == 40 * 2 and num(st, "pcm_bytes") == sum(map(len, pa[:20] + pb[:40]))
              and cap.get("b", 0) == 0 and num(st, "stops") == 2 and num(st, "ls_n") == 1)
        # Fable N1 on the real stock library: buffers refused and listed by the stock push (a later Start not activated),
        # then two Stops at once (the session-end stop inside the phone's Stop), a Start, music; s5 also with units pushed
        # from another thread through the last Stop and the deinit. Before the fix the second Stop could stop the AAC
        # player before the rescue player: the listed PCM went into the AAC player's appsrc and its next activation
        # crashed (5 of 6 runs). s6, the control: the same race at a session end (deinit, a new session's player).
        # Every run must finish, nothing may enter the AAC player's pipeline, and the music after the race is heard.
        s5 = [("u", raw[:16]), ("activate",), ("u", raw[16:96]), ("restart-withheld",), ("u", raw[:40]),
              ("race-restart",), ("u", raw_b[:100]), ("race-restart",), ("u", raw_b[:60])]
        s6 = [("u", raw[:16]), ("activate",), ("u", raw[16:96]), ("restart-withheld",), ("u", raw[:40]),
              ("race-session-end",), ("u", raw_b[:150])]
        for label, ops, extra, runs, least in (("W34_two_stops", s5, ("noactive", "deinitrace"), 6, 3.0),
                                               ("W35_two_stops_session_end", s6, ("noactive",), 3, 2.5)):
            frames = script(work / f"{label}.frames", ops)
            bad = []
            for i in range(runs):
                try:
                    # W34 needs buffers refused and listed by the stock push: only the cushion's fallback (today's direct
                    # push, the build without the cushion) hands any before the activation; W35 runs the cushion
                    _, st, text = run_case(args, work, report, f"{label}_{i}", frames, 1, True, offer + extra,
                                           lib="libwaa-aacfix-nocushion.so" if label == "W34_two_stops" else
                                           "libwaa-aacfix.so")
                except RuntimeError as x:
                    bad.append(f"run {i}: {str(x).splitlines()[0]}")
                    continue
                cap = bands((work / "capture.raw").read_bytes()) if (work / "capture.raw").exists() else {}
                pipe = re.findall(r"TEST aac pipeline=(\S+)", text)  # the latest AAC player's (s6: session 2's)
                log = (work / "appsrc.log").read_text().split() if (work / "appsrc.log").exists() else []
                fed = sum(1 for j in range(0, len(log) - 1, 2) if pipe and log[j] == pipe[-1])
                if not ("TEST deinit rc=0" in text and not fed and cap.get("b", 0) >= least and clean(st)):
                    bad.append(f"run {i}: fed {fed}, capture {cap}, verdict {st.get('verdict')}, "
                               f"{' '.join(x for x in text.splitlines() if 'race stop' in x)}")
            need(not bad, f"{label} two Stops at once after refused buffers ({runs} runs, Fable N1): every run ends, "
                          f"nothing enters the AAC player's pipeline, at least {least} s of the music after the race: {bad}")
        cushion_cases(args, work, report, need, "libwaa-aacfix.so", "libwaa-aacfix-nocushion.so")
        # the stock AAC player fed by the adapter (no offer: the plain adapter of a stock-advert start): the pipeline
        # pointer the cases above compare with is the one its buffers enter (player.c "TEST aac pipeline")
        out, st, text = run_case(args, work, report, "W0_pointer_check", records(work / "w0.frames", raw), 1, True,
                                 ("0xa03", "alone"))
        pipe = re.search(r"TEST aac pipeline=(\S+)", text)
        log = (work / "appsrc.log").read_text().split() if (work / "appsrc.log").exists() else []
        fed = sum(1 for i in range(0, len(log) - 1, 2) if pipe and log[i] == pipe.group(1))
        need(fed >= 100, f"W0 the AAC player's pipeline pointer is where its buffers go: {fed} of {len(log) // 2} pushes")
        video_case(args, work, report, need)
        loopquit_case(args, work, report, need)
        if fails:
            print(f"FAIL aacfix gate: {len(fails)} case(s)", flush=True)
            return 1
        print("PASS aacfix gate: T SC SW S VH PH CT AP CU O O2 O3 O4 A B K B2 B3 B4 C D E E2 E3 F P P2 M K2 M2 M3 M4 L M5 G H Q W0-W47 V LQ", flush=True)
        return 0



CU_CAP, CU_D0, CU_TIGHT, CU_START, CU_XF, CU_FRAMES = 47, 6, 12, 6, 256, 1024  # aacfix.c
CU_KEYS = ("cu_max", "cu_min", "cu_drop", "cu_rep", "cu_sil_ms", "cu_sil", "cu_pre", "cu_fb", "cu_lvl", "cu_mode",
           "cu_wide", "cu_wide_ms", "cu_sdrop", "cu_kdrop", "cu_dly")
HIST = (200, 300, 500, 700, 1000, 2000)


def clean_capture(st, segs, hs, clip_frames, expected_end):
    """W47 must match every expected unit, in order, through the last streamed unit."""
    keys = ("cu_drop", "cu_sdrop", "cu_sil", "cu_fb", "cu_mode", "cu_wide", "cu_rep")
    if not segs or segs[0][1] > CU_FRAMES or any(int(st.get(k, -9)) != 0 for k in keys):
        return False
    # The stock reference begins with one AAC preroll unit of silence.
    base = 0
    for zero, other, jump in hs:
        if jump < -clip_frames // 2:
            # The repeated clip begins with the previous clip's AAC overlap. Its changed PCM
            # must occupy the same number of frames as the unmatched reference, with no lost unit.
            if jump + clip_frames != zero + other or zero + other > 2 * 1024:
                return False
            base += clip_frames
        elif zero or other or jump:
            return False
    _, ref_start, frames = segs[-1]
    return base + ref_start + frames >= expected_end


def dropped_at_joints(segs, hs):
    """Whole units removed between matched runs. The EMPTY fade can begin with a few zero frames."""
    total = 0
    for (_, ref_start, _), (zero, other, jump) in zip(segs[1:], hs):
        units, fade_zeros = divmod(jump - other, CU_FRAMES)
        if units < 0 or (fade_zeros and not (fade_zeros <= zero and other + fade_zeros <= CU_XF + 2
                                            and abs(ref_start % CU_FRAMES - CU_XF) <= 2)):
            return -1
        total += units
    return total


def stop_capture(stop, dev, cap):
    if len(stop) != 1:
        return False, [], [], {}
    before = [d for d in dev if stop[0] - 100000 < d[2] <= stop[0] and d[3]]
    samples = array.array("h")
    samples.frombytes(cap)
    left = samples[0::2]
    first_new = None
    old = []
    write = 0
    # Two AAC units of old tone fit inside a single 100 ms bands() bin.
    # Identify the actual fixture before calling sound part of the new Start.
    window = 480
    for start in range(0, len(left) - window + 1, window):
        while write + 1 < len(dev) and dev[write + 1][0] <= start + window - 1:
            write += 1
        x = left[start:start + window]
        hz = 50 * sum((a < 0) != (b < 0) for a, b in zip(x, x[1:]))
        late = dev and dev[write][2] > stop[0] + 350000
        if 1400 <= hz <= 1700 and first_new is None:
            first_new = start
        if 900 <= hz <= 1150 and (late or first_new is not None):
            old.append(start)
    tail = bands(cap[4 * first_new:]) if first_new is not None else {}
    return bool(before and not old and tail.get("b", 0) >= 1.5), before, old, tail


def clean_start_joints(st, segs, hs):
    return all(int(st.get(key, "-1")) == 0 for key in ("cu_drop", "cu_kdrop", "cu_rep")) and \
        dropped_at_joints(segs, hs) == 0


def drift_joints(hs, clip_frames):
    # Unwrap the reference at each clip reset. Advancing one audio frame advances both the capture
    # and the reference, including frames changed by a fade or by AAC overlap at the reset. A trim
    # advances only the reference by a unit, and a repeat advances only the capture by a unit.
    drops = repeats = junctions = 0
    for zero, other, jump in hs:
        if zero >= 480:  # a zeroed 10 ms stock write advances both time axes like healthy PCM
            return None
        if jump < -clip_frames // 2:
            junctions += 1
            jump += clip_frames
        units, partial = divmod(jump - zero - other, CU_FRAMES)
        if partial:
            return None
        drops += max(0, units)
        repeats += max(0, -units)
    return drops, repeats, junctions


def media_pauses(text):
    return [(int(end) - int(duration), int(end)) for duration, end in
            re.findall(r"^TEST device pause us=(\d+) end_us=(\d+)", text, re.M)]


def device_elapsed(start, end, pauses):
    """Elapsed device time in microseconds."""
    return end - start - sum(max(0, min(end, b) - max(start, a)) for a, b in pauses)


def w40_gap_capture(direct_700, cushion_300, cushion_700):
    # The paired comparison runs on one simulated clock in CU. In the stock
    # capture a late write can change either arm independently. Use a fixed
    # budget below the direct arm's nominal 383 ms to verify the PCM result.
    return direct_700 >= 250 and cushion_300 == 0 and cushion_700 <= 375


def cushion_checks(need):
    """Capture and timing controls independent of qemu scheduling."""
    from math import pi, sin

    def tone(hz, frames):
        return array.array("h", (int(12000 * sin(2 * pi * hz * (i // 2) / 48000))
                                 for i in range(frames * 2))).tobytes()

    old, new = tone(1000, 2 * CU_FRAMES), tone(1500, 2 * 48000)
    dev = [(0, CU_FRAMES, 990000, True), (CU_FRAMES, 2 * CU_FRAMES, 1380000, True),
           (3 * CU_FRAMES, 2 * 48000, 1430000, True)]
    self_stop = [1000000]
    clean = tone(1000, CU_FRAMES) + bytes(len(old)) + new
    need(stop_capture(self_stop, [dev[0], (*dev[1][:3], False), dev[2]], clean)[0],
         "CT W41 accepts the new tone after the old Start stops")
    need(not stop_capture(self_stop, dev, tone(1000, CU_FRAMES) + old + new)[0],
         "CT W41 rejects 42.7 ms of old tone after the Stop deadline")
    need(drift_joints([(CU_FRAMES, 0, CU_FRAMES)], 376 * CU_FRAMES) is None,
         "CT W42 rejects one unit replaced by zeros")
    need(drift_joints([(480, 0, 480)], 376 * CU_FRAMES) is None,
         "CT W42 rejects one zeroed 480-frame stock write")
    need(not clean_start_joints({"cu_drop": "1", "cu_kdrop": "0", "cu_rep": "0"},
                                [(0, 0, CU_FRAMES), (CU_FRAMES, 2 * CU_FRAMES, CU_FRAMES)],
                                [(0, 0, CU_FRAMES)]),
         "CT W44 rejects a counted post-Start deletion")
    need(not clean_start_joints({"cu_drop": "0", "cu_kdrop": "0", "cu_rep": "1"}, [(0, 0, CU_FRAMES)], []),
         "CT W44 rejects a counted post-Start repeat")
    need(not w40_gap_capture(383.0, 0, 393.0) and not w40_gap_capture(461.0, 0, 393.0),
         "CT W40 rejects a 393 ms cushion hole with either direct capture")
    need(w40_gap_capture(321.3, 0, 341.4) and w40_gap_capture(383.0, 0, 341.4),
         "CT W40 applies the same cushion budget with extra stock reserve in the direct arm")
    tight = {k: "0" for k in ("cu_drop", "cu_sdrop", "cu_sil", "cu_fb", "cu_mode", "cu_wide", "cu_rep")}
    clip = 376 * 1024
    seam = 950
    whole = [(CU_FRAMES, CU_FRAMES, clip - CU_FRAMES), (clip + seam, seam, 8 * CU_FRAMES - seam)]
    joint = [(0, seam, seam - clip)]
    end = clip + 8 * 1024
    need(clean_capture(tight, whole, joint, clip, end), "CT W47 accepts a complete capture across a clip junction")
    need(not clean_capture(tight, [], [], clip, end), "CT W47 rejects an empty capture")
    missing_head = [(CU_FRAMES, 2 * CU_FRAMES, clip - 2 * CU_FRAMES), whole[1]]
    need(not clean_capture(tight, missing_head, joint, clip, end), "CT W47 rejects a missing first sound unit")
    need(not clean_capture(tight, whole[:1], [], clip, end), "CT W47 rejects a missing final clip")
    need(not clean_capture(tight, whole, [(0, seam, seam - clip + 1024)], clip, end),
         "CT W47 rejects a unit missing at a clip junction")
    need(not clean_capture(dict(tight, cu_mode="1", cu_wide="1"), whole, joint, clip, end),
         "CT W47 rejects WIDE")
    resumed = [(0, 0, CU_FRAMES), (CU_FRAMES + 4800 + CU_XF, (1 + 9) * CU_FRAMES + CU_XF, 768)]
    need(dropped_at_joints(resumed, [(4801, 255, 9 * CU_FRAMES + CU_XF)]) == 9,
         "CT W39 counts nine missing units across an EMPTY fade with a zero sample")
    need(dropped_at_joints(resumed, [(4801, 255, 9 * CU_FRAMES + CU_XF + 10)]) == -1,
         "CT W39 rejects an unexplained partial-unit skip")
    reset = seam - clip
    joints = [(0, seam, reset), (0, seam + CU_FRAMES, reset), (2, seam + CU_FRAMES - 2, reset),
              (0, seam, reset + CU_FRAMES), (0, CU_XF, CU_XF - CU_FRAMES)]
    counts = drift_joints(joints, clip)
    need(counts == (1, 3, 4), f"CT W42 counts drops and repeats across clip resets: {counts} (want (1, 3, 4))")
    need(drift_joints([(0, seam, reset + 1)], clip) is None, "CT W42 rejects an unexplained partial-unit splice")
    pauses = [(100, 250), (400, 500), (700, 1000)]
    elapsed = device_elapsed(200, 600, pauses)
    need(elapsed == 250, f"CT W38/W39 overlapping pause credit: {elapsed} us of device time (want 250)")


def cushion_only(args, work, report):
    """--only: the selected cushion cases --repeat times (the trace build with --trace); per repetition each case's
    verdict and numbers on stdout (cushion_cases with rep), then the pass count of each case. Exit 0 when all passed."""
    lib = "libwaa-aacfix.so"
    # what the full gate's O and W setup leaves for the cushion cases: the installer's derived attribute file and this
    # unit's passed self-test, so player.c's "offer" makes an AAC offer (without them nothing reaches the device)
    (work / "waa").mkdir(exist_ok=True)
    (work / "waa/aap-ucp.aac.xml").write_text("DERIVED\n")
    (work / "waa/aac-selftest").write_text("pass ms=1900 bytes=576000 build=gate\n")
    if args.trace:
        subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work / 'trace'}", f"CROSS_COMPILE={args.cross}",
                        "CU_TRACE=1"], check=True)
        shutil.copy(work / "trace/libwaa-aacfix.so", work / "libwaa-aacfix-trace.so")
        lib = "libwaa-aacfix-trace.so"
    model_ok = True
    if "W40" in args.only:
        model_ok, detail = host_cush(work, report, "w40")
        print(detail, end="", flush=True)
    passed = {c: 0 for c in args.only}
    for i in range(args.repeat):
        rep_report = report / f"rep{i:02d}"
        rep_report.mkdir(parents=True, exist_ok=True)
        got = {}

        def need(cond, what):
            print(("PASS " if cond else "FAIL ") + what, flush=True)
            got[what.split()[0]] = got.get(what.split()[0], True) and bool(cond)
        t = time.time()
        for c in args.only:  # one case at a time: a run that cannot finish (ERROR) costs only its own case
            try:
                cushion_cases(args, work, rep_report, need, lib, "libwaa-aacfix-nocushion.so", only={c}, rep=i,
                              trace=args.trace)
            except RuntimeError as x:
                print(f"ERROR rep {i} {c}: {x}", flush=True)
                got[c] = "ERROR"
        if "W40" in got and not model_ok:
            got["W40"] = False
        for c in args.only:
            passed[c] += got.get(c) is True
        print(f"REP {i} " + " ".join(f"{c}={'PASS' if got.get(c) is True else got.get(c) or 'FAIL'}" for c in args.only)
              + f" {time.time() - t:.0f}s", flush=True)
    print("SUMMARY " + " ".join(f"{c} {passed[c]}/{args.repeat}" for c in args.only), flush=True)
    return 0 if all(v == args.repeat for v in passed.values()) else 1


def cu_snap(work):
    """a run's timeline sources: the driver's pushes (before, after us), the device's writes (device_times), the
    cushion's trace (make CU_TRACE=1: T tick, H hand-off, P put; ms) when it was written"""
    p = [(int(w[1]), int(w[2])) for w in (l.split() for l in (work / "pushes.txt").read_text().splitlines())
         if w[0] == "p"] if (work / "pushes.txt").exists() else []
    tr = [(w[0], *map(int, w[1:])) for w in (l.split() for l in (work / "cu.trace").read_text().splitlines())
          if len(w) == 7] if (work / "cu.trace").exists() else []
    return {"p": p, "tr": tr, "dev": device_times(work), "t0": p[0][0] / 1000 if p else 0}


def cu_timeline(sn, a, b, limit=400):
    """the merged timeline from a to b (ms after the first push): pushes, device writes, cushion trace"""
    t0, ev = sn["t0"], []
    for i, (x, y) in enumerate(sn["p"]):
        ev.append((y / 1000 - t0, f"push u{i} ({(y - x) / 1000:.1f} ms in the push)"))
    for f, n, t, z in sn["dev"]:
        ev.append((t / 1000 - t0, f"dev write {n} frames nz={z} (frames before {f})"))
    names = {"T": "tick dev={} state={} n={} down={} sil_run={}", "H": "hand len={} state={} n={} rep={} act_ms={}",
             "P": "put bytes={} state={} n={} drops={} {}"}
    for k, t, *v in sn["tr"]:
        ev.append((t - t0, names[k].format(*v)))
    ev.sort(key=lambda e: e[0])
    sel = [f"  {t:9.1f} {e}" for t, e in ev if a <= t <= b]
    return f"TIMELINE {a:.0f}..{b:.0f} ms ({len(sel)} events{', first ' + str(limit) if len(sel) > limit else ''}):\n" \
        + "\n".join(sel[:limit])


def cushion_cases(args, work, report, need, lib, direct, only=None, rep=None, trace=False):
    """W37..W47: the playout cushion (README "Playout cushion"). The fixture is pink noise (our own, ffmpeg 6.1.1:
    ffmpeg -filter_complex "anoisesrc=d=8:c=pink:r=48000:a=0.25:seed=11[a];anoisesrc=d=8:c=pink:r=48000:a=0.25:seed=29[b];
    [a][b]amerge=inputs=2" -c:a aac -profile:a aac_low -aac_pns 0 -aac_is 0 -b:a 96k -f adts noise-48k-stereo.aac;
    without perceptual noise substitution, whose random state in the decoder depends on how many units it decoded:
    with it, every sample after a unit dropped before the decoder differed by one or two LSB), so every 2-frame window of its
    decode occurs once: the capture of the media device is mapped back onto a reference decode of the same units
    (ref_decode) sample for sample (content), so silence, drops, repeats and order are seen exactly; writes.log
    times them."""
    asc, nz, _ = adts_frames((HERE / "noise-48k-stereo.aac").read_bytes())
    _, raw, _ = adts_frames((HERE / "tone-1khz-48k-stereo.aac").read_bytes())
    _, raw_b, _ = adts_frames((HERE / "tone-1500hz-48k-stereo.aac").read_bytes())
    ref = ref_decode(args, work, nz, "noise")
    U = CU_FRAMES
    num = lambda st, k: int(st.get(k, -9))
    hist = lambda st, pre: [num(st, f"{pre}{b}") for b in HIST]
    offer = ("0xa03", "alone", "offer")

    snaps = {}

    def run(label, ops, extra=(), env="", use=lib):
        frames = script(work / f"{label}.frames", ops)
        if (work / "cu.trace").exists():
            (work / "cu.trace").unlink()
        if trace and use == lib:
            env = (env + " WAA_CU_TRACE=/tmp/cu.trace").strip()
        # the device's and the driver's clocks stop while the whole qemu process is paused (alsa_pace.c, player.c
        # WAA_PAUSE_MS): 40eb303 on the MacBook worker, 24 runs, every silence of W42 came after such a pause of 47..152
        # ms with the FIFO holding 2..42 units: the device caught up at once and took the stock chain's 5..6 units
        # (host_cush explore: on the car a whole-process pause of about 100 ms is heard with or without the cushion)
        env = (env + " WAA_PAUSE_MS=25").strip()
        out, st, text = run_case(args, work, report, label, frames, 1, True, offer + tuple(extra), lib=use, env=env)
        cap = (work / "capture.raw").read_bytes() if (work / "capture.raw").exists() else b""
        segs = content(cap, ref)
        hs = holes(cap, segs)
        dev = device_times(work)
        paused = [(b - a) // 1000 for a, b in media_pauses(text)]
        follower = next((line for line in text.splitlines() if line.startswith("TEST pusher followed")), "-")
        view = (f"media pauses (ms) {paused}; {follower}; "
                f"runs {[(q, p, n) for q, p, n in segs][:8]}{'...' if len(segs) > 8 else ''} ({len(segs)}); "
                f"between them (zero, other, ref skipped) {hs[:8]}; "
                + " ".join(f"{k}={st.get(k)}" for k in CU_KEYS) + f" ag={hist(st, 'ag')} zr={hist(st, 'zr')} "
                f"own_skip={st.get('own_skip')} own_drop={st.get('own_drop')} rescued={st.get('rescued')} "
                f"resc_wait={st.get('resc_wait')} verdict={st.get('verdict')} xrun={st.get('xrun')}")
        (report / f"{label}.view").write_text(f"{view}\nall runs {segs}\nall holes {hs}\n")
        if (work / "writes.log").exists():
            shutil.copy(work / "writes.log", report / f"{label}.writes")
        snaps[label] = cu_snap(work)
        return st, text, cap, segs, hs, dev, view

    def dev_ms(sn, segs, f):
        """ms after the first push at which the device took reference frame f (None: not played)"""
        for q, p, n in segs:
            if p <= f < p + n:
                return frame_time(sn["dev"], q + f - p) / 1000 - sn["t0"]
        return None

    def at(sn, kind, before_ms, field):
        """the field of the last trace record of this kind before that time (ms after the first push), or None"""
        r = [x for x in sn["tr"] if x[0] == kind and x[1] - sn["t0"] < before_ms]
        return r[-1][field] if r else None

    def fmt(v):
        return "-" if v is None else f"{v:.1f}" if isinstance(v, float) else str(v)

    def unit_push_us(work):
        """the driver's time just after each push (unit order: the offer cases push no configuration)"""
        return [b for seg in pushes(work) for _, b, _ in seg]

    def silent_hole(segs, hs):
        """the one hole of at least 20 ms of zeros: (index of the run before it, its zero frames), or (-1, 0)"""
        big = [(i, z) for i, (z, _, _) in enumerate(hs) if z >= 48 * 20]
        return big[0] if len(big) == 1 else (-1, 0)

    def drops_exact(st, segs, hs):
        # The Start's cu_sdrop units are before the first run.
        return dropped_at_joints(segs, hs) == num(st, "cu_drop") + max(0, num(st, "cu_kdrop"))

    def start_drop(st, segs, pile):
        """a TIGHT Start with `pile` units pushed before the activation: the oldest above CU_TIGHT go (cu_sdrop: two fewer
        when the decoder still had units in hand, up to three more that came while the activation was being seen), and
        the first unit kept (decoded unit cu_sdrop) fades in: the device's first run of reference sound begins CU_XF
        frames into it (the fade differs from the reference)"""
        sd = num(st, "cu_sdrop")
        return pile - 2 - CU_TIGHT <= sd <= pile + 3 - CU_TIGHT and bool(segs) and segs[0][1] // U == sd and \
            CU_XF - 2 <= segs[0][1] % U <= CU_XF + 2

    if not only or "W37" in only:
        # (1) WIDE with the cushion full: a TIGHT Start (36 units waiting for the activation: the oldest 24 or so go),
        # then a 1.2 s gap (WIDE: one silence, the phone's backlog of 56 units fills the cushion to its cap), then gaps
        # of 300 and 700 ms, each followed by the backlog: no silence at either, every later unit in order (host_cush:
        # the only silence at the 1.2 s gap, about 850 ms of it)
        st, text, cap, segs, hs, dev, view = run("W37_cushion_gaps", [
            ("u", nz[:36]), ("activate",), ("u", nz[36:120]), ("gap", 1200), ("burst", 56), ("u", nz[120:220]),
            ("gap", 300), ("burst", 14), ("u", nz[220:300]), ("gap", 700), ("burst", 33), ("u", nz[300:])],
            extra=("noactive",))
        i, z = silent_hole(segs, hs)
        need(i >= 0 and (segs[i][1] + segs[i][2]) // U <= 121 and start_drop(st, segs, 36) and drops_exact(st, segs, hs)
             and segs[-1][1] + segs[-1][2] >= len(ref) // 4 - 2 * U and num(st, "cu_sil") == 1
             and num(st, "cu_wide") == 1 and num(st, "cu_mode") == 1 and num(st, "cu_fb") == 0
             and hist(st, "ag")[1] >= 1 and hist(st, "ag")[3] >= 1,
             f"W37 WIDE with the cushion full (after a 1.2 s gap): gaps of 300 and 700 ms with the backlog after each "
             f"play without a silent frame; the only silence is the 1.2 s gap's; the Start's oldest units dropped "
             f"(cu_sdrop), the first kept faded in: {view}")

    if not only or "W38" in only:
        # (2) a 1.2 s gap in TIGHT (36 units waited for the Start: the newest 12 kept): one silence of the gap minus the
        # reserve (TIGHT's: its 12 units and the stock chain's, host_cush 348..362 ms), then
        # everything in order; WIDE from the gap, its backlog over the cap: the oldest units above it go
        st, text, cap, segs, hs, dev, view = run("W38_cushion_gap_1200", [
            ("u", nz[:36]), ("activate",), ("u", nz[36:140]), ("gap", 1200), ("burst", 56), ("u", nz[140:])],
            extra=("noactive",))
        t = unit_push_us(work)
        gap = (t[140] - t[139]) / 1000 if len(t) > 140 else -1
        i, z = silent_hole(segs, hs)
        ok = i >= 0 and len(t) > 140 and all(k == 0 for _, _, k in hs[:i]) and drops_exact(st, segs, hs) \
            and segs[-1][1] + segs[-1][2] >= len(ref) // 4 - 2 * U
        if ok:
            (q0, p0, n0), (q1, p1, n1) = segs[i], segs[i + 1]
            ran_out = frame_time(dev, q0 + n0 - 1)
            back = frame_time(dev, q1)
            pauses = media_pauses(text)
            reserve = device_elapsed(t[139], ran_out, pauses) / 1000
            device_gap = device_elapsed(t[139], t[140], pauses) / 1000
            silence = z / 48
            ok = (p0 + n0) // U >= 139 and reserve >= CU_TIGHT * U / 48 \
                and -64 <= silence - (device_gap - reserve) <= 64 and num(st, "cu_wide") == 1 \
                and abs(num(st, "cu_sil_ms") - silence) <= 32 and num(st, "cu_sil") == 1 and num(st, "cu_fb") == 0 \
                and abs(device_elapsed(ran_out, back, pauses) / 1000 - silence) <= 60
            view = (f"gap {gap:.0f} ms wall, {device_gap:.0f} ms device, reserve {reserve:.0f} ms, silence {silence:.1f} ms "
                    f"(device gap - reserve {device_gap - reserve:.0f}); " + view)
        need(ok, f"W38 a 1.2 s gap in TIGHT: one silence of the gap minus the reserve, within 64 ms, "
                 f"measured alike by the adapter (cu_sil_ms); then every unit "
                 f"in order but those dropped at the cap, counted exactly: {view}")
    if not only or "W39" in only:
        # (3) a 4 s gap and the phone's 188-unit backlog: silence, then the newest: the oldest units dropped and
        # counted, the delay afterwards at most the cap plus what the stock player holds
        st, text, cap, segs, hs, dev, view = run("W39_cushion_gap_4000", [
            ("u", nz[:36]), ("activate",), ("u", nz[36:100]), ("gap", 4000), ("burst", 188), ("u", nz[100:])],
            extra=("noactive",))
        t = unit_push_us(work)
        i, z = silent_hole(segs, hs)
        late = []  # the units after the burst, in device time, from push to the unit's final frame
        pauses = media_pauses(text)
        for q1, p1, n1 in segs[i + 1:] if i >= 0 else []:
            for u in range(max(p1 // U + 1, 100 + 188 + 10), min((p1 + n1) // U + 1, len(t))):
                played = frame_time(dev, q1 + u * U - p1 - 1)
                late.append(device_elapsed(t[u], played, pauses) / 1000)
        # units of the burst beyond the decoder's 141-unit upstream bound never reach it (own_drop): they are missing too
        missing = dropped_at_joints(segs, hs)
        ok = i >= 0 and num(st, "cu_drop") > 100 \
            and num(st, "cu_drop") <= missing <= num(st, "cu_drop") + num(st, "own_drop") and len(late) >= 40 \
            and max(late) <= (CU_CAP + CU_D0) * U / 48 + 100 and num(st, "cu_sil") == 1 and num(st, "cu_fb") == 0 \
            and num(st, "own_skip") >= num(st, "cu_drop") and num(st, "zr2000") == 1
        need(ok, f"W39 a 4 s gap, then 188 units at once: one silence (a zero run of 2 s or more), then the newest: the "
                 f"oldest units dropped whole and counted (cu_drop x 1024 frames missing from the device's stream, and "
                 f"at most the units the upstream bound dropped, own_drop), the delay of {len(late)} later units {min(late or [0]):.0f}..{max(late or [0]):.0f} ms (at "
                 f"most cap + D0 = {(CU_CAP + CU_D0) * 21.33:.0f} ms and 100 ms): {view}")
    if not only or "W40" in only:
        # (4) The phone streams in real time from activation. Start pacing keeps the initial
        # reserve through stock-ring priming. It covers the full 300 ms gap and shortens the
        # 700 ms gap. The catch-up arrivals must still play in order, without a drop or repeat.
        ops = [("u", nz[:100]), ("gap", 300), ("burst", 14), ("u", nz[100:240]), ("gap", 700), ("burst", 33),
               ("u", nz[240:])]

        res = {}
        for name, use in (("W40_no_cushion", direct), ("W40_cushion", lib)):
            st, text, cap, segs, hs, dev, view = run(name, ops, use=use)
            ends = [(p0 + n0) // U for q0, p0, n0 in segs[:-1]]
            hole = lambda unit: sum(z for (z, _, _), e in zip(hs, ends) if abs(e - unit) <= 2) / 48
            clean = (segs and segs[-1][1] + segs[-1][2] >= len(ref) // 4 - 2 * U
                     and dropped_at_joints(segs, hs) == 0
                     and all(z <= 2 or any(abs(e - u) <= 2 for u in (100, 240)) for (z, _, _), e in zip(hs, ends))
                     and (use != direct or all(k == 0 and o == 0 for _, o, k in hs)))
            res[name] = (hole(100), hole(240), clean, st, view)
            sn = snaps[name]
            if rep is not None:
                t0 = sn["t0"]
                t = [y / 1000 - t0 for _, y in sn["p"]]   # just after each push
                tb = [x / 1000 - t0 for x, _ in sn["p"]]  # just before it
                gap = {u: t[u] for u in (99, 239) if len(t) > u + 1}
                hand = [x[1] - t0 for x in sn["tr"] if x[0] == "H"]
                sound = [d[2] / 1000 - t0 for d in sn["dev"] if d[3]]
                nums = {"h300": hole(100), "h700": hole(240)}
                for u, g in gap.items():  # what was queued when the phone went quiet: the device played unit u then
                    d = dev_ms(sn, segs, u * U - 1)  # (the reference decode is one unit late: unit u ends at u * U)
                    nums[f"reserve{300 if u == 99 else 700}"] = None if d is None else d - g
                    nums[f"level{300 if u == 99 else 700}"] = at(sn, "P", tb[u + 1], 4)  # the FIFO as the gap began
                    nums[f"down{300 if u == 99 else 700}"] = at(sn, "T", tb[u + 1], 5)
                nums.update(first_hand=hand[0] if hand else None, first_write=sn["dev"][0][2] / 1000 - t0
                            if sn["dev"] else None, first_sound=sound[0] if sound else None)
                print(f"CU W40 rep={rep} {name} " + " ".join(f"{k}={fmt(v)}" for k, v in nums.items()) + " "
                      + " ".join(f"{k}={st.get(k)}" for k in CU_KEYS), flush=True)
                res[name] += (nums,)
        (h300a, h700a, cleana, sta, viewa), (h300b, h700b, cleanb, stb, viewb) = \
            res["W40_no_cushion"][:5], res["W40_cushion"][:5]
        ok40 = (cleana and cleanb and num(sta, "cu_fb") == 2 and num(stb, "cu_fb") == 0
                and w40_gap_capture(h700a, h300b, h700b))
        if rep is not None and not ok40:  # the start (where the reserve is set) and the 700 ms gap, both builds
            for name in ("W40_no_cushion", "W40_cushion"):
                sn, nums = snaps[name], res[name][5]
                end = max([v for v in (nums.get("first_sound"),) if v is not None] + [600.0])
                print(f"CU W40 rep={rep} {name} start " + cu_timeline(sn, -50, end + 150), flush=True)
                t = [y / 1000 - sn["t0"] for _, y in sn["p"]]
                if len(t) > 241:
                    print(f"CU W40 rep={rep} {name} gap700 " + cu_timeline(sn, t[239] - 50, t[240] + 300), flush=True)
        need(ok40,
             f"W40 a start in real time, gaps of 300 and 700 ms: without the cushion (today's push) the 300 ms gap is "
             f"{h300a:.1f} ms of silence and the 700 ms one {h700a:.1f}; with it {h300b:.1f} and {h700b:.1f} "
             f"(cushion budget 0 ms at 300 ms and at most 375 ms at 700 ms); ordered and complete captures: "
             f"without: {viewa}; with: {viewb}")
    if not only or "W41" in only:
        # (5) Stop in mid-stream with the cushion full of the old Start: the device is silent within 350 ms of the Stop,
        # and nothing of the old Start comes after the new one's sound
        st, text, cap, segs, hs, dev, view = run("W41_cushion_stop", [
            ("u", raw[:46]), ("activate",), ("u", raw[46:120]), ("restart",), ("u", raw_b[:100])], extra=("noactive",))
        stop = [int(x) for x in re.findall(r"^r (\d+)$", (work / "pushes.txt").read_text(), re.M)]
        ok, before, old, tail = stop_capture(stop, dev, cap)
        need(ok,
             f"W41 a Stop with the old Start's sound playing ({len(before)} writes with sound in the 100 ms before it): "
             f"nothing with sound from 350 ms after it until the new Start's; after that only the new tone "
             f"{tail}: {len(old)} late old-tone windows; {view}")
    if not only or "W42" in only:
        # (6) a phone clock 1.5 % fast for 15 s, then 1.5 % slow for 80 s (0.22 s and 1.2 s of drift: 30 minutes at
        # +/- 500 ppm in compressed time; the slow part drains the full cushion to the repeat rule's 2 units): the
        # level stays within its bounds, units dropped at the cap and repeated are counted and rare, no silence.
        # 42 units before the activation (the Start keeps TIGHT's 12): the fast part grows the reserve until its
        # window minimum permits trims, and the slow part eventually reaches the low-level repeat rule.
        long = (nz * 12)[:4446]
        st, text, cap, segs, hs, dev, view = run("W42_cushion_drift", [
            ("u", long[:42]), ("activate",), ("period", 21013), ("u", long[42:746]), ("period", 21653),
            ("u", long[746:])], extra=("noactive",))
        drift = drift_joints(hs, len(nz) * U)
        drop, reps, junctions = drift if drift is not None else (-1, -1, -1)
        ok42 = num(st, "cu_sil") == 0 and num(st, "cu_lvl") >= CU_START and num(st, "cu_max") <= CU_CAP and num(st, "cu_min") >= 0 \
            and 1 <= num(st, "cu_drop") <= 30 and 1 <= num(st, "cu_rep") <= 60 and num(st, "cu_fb") == 0 \
            and drop == num(st, "cu_drop") and reps == num(st, "cu_rep") and junctions == (len(long) - 1) // len(nz)
        if rep is not None:
            sn = snaps["W42_cushion_drift"]
            zh = [(round(frame_time(sn["dev"], q0 + n0) / 1000 - sn["t0"], 1), round(z / 48, 1))
                  for (q0, p0, n0), (z, _, _) in zip(segs, hs) if z]
            sil = [x[1] - sn["t0"] for x in sn["tr"] if x[0] == "T" and x[6] > 0]
            print(f"CU W42 rep={rep} {'PASS' if ok42 else 'FAIL'} cu_sil={st.get('cu_sil')} cu_sil_ms={st.get('cu_sil_ms')} "
                  f"cu_rep={st.get('cu_rep')} (stream {reps}) cu_drop={st.get('cu_drop')} (stream {drop}) "
                  f"cu_max={st.get('cu_max')} cu_min={st.get('cu_min')} cu_fb={st.get('cu_fb')} "
                  f"zero holes in the capture (device ms, silence ms) {zh} trace ticks with a silent run "
                  f"{len(sil)} first at {fmt(sil[0] if sil else None)}", flush=True)
            if not ok42:
                for c in ([sil[0]] if sil else []) + [h for h, _ in zh[:3]]:
                    print(f"CU W42 rep={rep} around {c:.0f} " + cu_timeline(sn, c - 400, c + 300), flush=True)
        need(ok42,
             f"W42 phone clock +1.5 % for 15 s then -1.5 % for 80 s: no silence, the level within 0..cap, "
             f"drops {num(st, 'cu_drop')} (in the stream {drop}) and repeats {num(st, 'cu_rep')} (in the stream {reps}) "
             f"counted, {junctions} clip junctions: {view}")
    if not only or "W43" in only:
        # (7) a media device the adapter cannot see (no clock): after 1 s of feeding without a frame taken, the Start
        # falls back to the direct push: the sound plays (after that second), complete and in order, and the state says
        # so
        st, text, cap, segs, hs, dev, view = run("W43_cushion_no_clock", [("u", nz[:150])], env="WAA_NO_CLOCK=1")
        need(segs and segs[0][1] <= U and segs[-1][1] + segs[-1][2] >= 148 * U and all(k == 0 for _, _, k in hs)
             and sum(z for z, _, _ in hs) <= 48 * 1000 and num(st, "cu_fb") == 1 and num(st, "cu_drop") == 0
             and st.get("verdict") == "-" and num(st, "own_drop") <= 1,
             f"W43 no device clock: the direct push after 1 s (cu_fb=1), every unit played once in order: {view}")
    if not only or "W44" in only:
        # (8) a clean Start of the first drive's kind (34 units waited for the activation): TIGHT keeps the newest 12,
        # the first kept unit fades in, the device then plays every unit in order without a silent frame, at most
        # TIGHT's cap + the stock chain + one unit late (host_cush (1): 348 ms on the gate's device), TIGHT at the end
        st, text, cap, segs, hs, dev, view = run("W44_tight_start", [("u", nz[:34]), ("activate",), ("u", nz[34:])],
                                                 extra=("noactive",))
        t = unit_push_us(work)
        # The player and device both pause when QEMU is descheduled.
        pauses = media_pauses(text)
        late = [device_elapsed(t[u], frame_time(dev, q + u * U - p), pauses) / 1000
                for q, p, n in segs for u in range(p // U + 1, (p + n) // U) if 60 <= u < len(t)]
        need(start_drop(st, segs, 34) and clean_start_joints(st, segs, hs) and all(z < 48 * 20 for z, _, _ in hs)
             and segs[-1][1] + segs[-1][2] >= len(ref) // 4 - 2 * U and len(late) >= 200
             and max(late) <= (CU_TIGHT + CU_D0 + 1) * 21.34 + 60 and num(st, "cu_mode") == 0
             and num(st, "cu_wide") == 0 and num(st, "cu_sil") == 0 and num(st, "cu_fb") == 0,
             f"W44 a TIGHT Start with 34 units waiting: {num(st, 'cu_sdrop')} of the oldest dropped, the first kept faded "
             f"in, then every unit in order without a silent frame, {min(late or [0]):.0f}..{max(late or [0]):.0f} ms "
             f"late (at most {(CU_TIGHT + CU_D0 + 1) * 21.34 + 60:.0f}), TIGHT throughout: {view}")
    if not only or "W45" in only:
        # (9) TIGHT to WIDE: a 600 ms gap (an arrival gap of 200 ms or more) in TIGHT: one silence of the gap minus
        # TIGHT's reserve, and the backlog after it is KEPT (WIDE's cap) instead of trimmed to 12: the later units
        # come at least the gap's 600 ms late (host_cush: 622 ms; in TIGHT they would be about 350)
        st, text, cap, segs, hs, dev, view = run("W45_tight_to_wide", [
            ("u", nz[:34]), ("activate",), ("u", nz[34:200]), ("gap", 600), ("burst", 28), ("u", nz[200:])],
            extra=("noactive",))
        t = unit_push_us(work)
        i, z = silent_hole(segs, hs)
        late = [frame_time(dev, q + u * U - p) / 1000 - t[u] / 1000
                for q, p, n in segs for u in range(p // U + 1, (p + n) // U) if 240 <= u < len(t)]
        need(i >= 0 and (segs[i][1] + segs[i][2]) // U >= 199 and num(st, "cu_wide") == 1 and num(st, "cu_mode") == 1
             and num(st, "cu_sil") == 1 and drops_exact(st, segs, hs) and len(late) >= 60 and min(late) >= 520,
             f"W45 TIGHT to WIDE at a 600 ms gap: one silence, then the backlog kept: later units "
             f"{min(late or [0]):.0f}..{max(late or [0]):.0f} ms late (at least 520), cu_wide=1 cu_mode=1: {view}")
    if not only or "W47" in only:
        # (11) a long clean stream started in real time (the activation 100 ms after the play, before the first unit),
        # as W36's 76 s healthy track but on the noise fixture: TIGHT throughout, no unit dropped, no silence
        # (da09494's W36: own_skip 60, cu_drop 60 with the level at most 24)
        long = (nz * 10)[:3600]
        st, text, cap, segs, hs, dev, view = run("W47_long_clean", [("u", long)])
        need(clean_capture(st, segs, hs, len(nz) * U, (len(long) - 1) * U),
             f"W47 76 s clean in real time, TIGHT throughout and every expected unit matched: cu_drop={st.get('cu_drop')} "
             f"cu_sdrop={st.get('cu_sdrop')} cu_mode={st.get('cu_mode')}: {view}")
    if not only or "W46" in only:
        # (10) WIDE back to TIGHT, with the build that shortens CU_CLEAN_MS to 8 s and CU_SHRINK_MS to 0.4 s
        # (CLEAN_MS=8000 SHRINK_MS=400; the real 120 s and 2 s are host_cush (4)): after a 900 ms gap (WIDE, the
        # cushion near its cap) 8 s clean shrink it a unit at a time to 12, then TIGHT; the same with a 300 ms gap
        # during the shrink: back to WIDE (no new entry), the shrink again 8 s later, so it stays WIDE about 8 s longer
        # (host_cush: TIGHT at 21 s, and at 29 s with the gap at 13.4 s; 26 units shrunk either way)
        long = (nz * 6)[:1900]
        res46 = {}
        for name, ops in (("W46_wide_to_tight", [("u", long[:34]), ("activate",), ("u", long[34:100]), ("gap", 900),
                                                 ("burst", 42), ("u", long[100:1200])]),
                          ("W46_gap_in_shrink", [("u", long[:34]), ("activate",), ("u", long[34:100]), ("gap", 900),
                                                 ("burst", 42), ("u", long[100:700]), ("gap", 300), ("burst", 14),
                                                 ("u", long[700:])])):
            st, text, cap, segs, hs, dev, view = run(name, ops, extra=("noactive",), use="libwaa-aacfix-shortclean.so")
            kd = sum((k - o) // U for _, o, k in hs if 0 < k - o < 100000)  # junctions of the clip skip backwards
            res46[name] = (st, kd, view)
        (sa, kda, va), (sb, kdb, vb) = res46["W46_wide_to_tight"], res46["W46_gap_in_shrink"]
        need(all(num(x, "cu_mode") == 0 and num(x, "cu_wide") == 1 and num(x, "cu_kdrop") >= 15
                 and num(x, "cu_sil") == 1 and abs(kd - num(x, "cu_drop") - num(x, "cu_kdrop")) <= 2
                 for x, kd in ((sa, kda), (sb, kdb)))
             and num(sb, "cu_wide_ms") >= num(sa, "cu_wide_ms") + 4000,
             f"W46 WIDE back to TIGHT after 8 s clean (the short build): cu_kdrop {num(sa, 'cu_kdrop')} units shrunk, "
             f"TIGHT at the end, {num(sa, 'cu_wide_ms')} ms in WIDE; with a 300 ms gap during the shrink "
             f"{num(sb, 'cu_wide_ms')} ms in WIDE (at least 4 s more), one entry: {va}; {vb}")

def loopquit_case(args, work, report, need):
    """LQ (hang26): GLib 2.22.1's g_main_loop_quit is lost when it lands between the loop thread's is_running check and
    its prepare, and the stock player's deinit then waits for good in pthread_join (gst_media_audio_player_stop_quit).
    loopquit_race.c puts the quit into that gap on purpose with the STOCK GLib under qemu: without the adapter quits
    are lost (the case can see the bug: at a loss rate of 1/2 per round, 0 of 20 by chance is below 1e-6; hang26
    measured 39 of 40); with libwaa-aacfix.so preloaded (loopquit.c) none of twice as many is lost."""
    lib = args.stock / "usr/lib"
    subprocess.run([args.cross + "gcc", *ARM, "-o", str(work / "loopquit_race"), str(HERE / "loopquit_race.c"),
                    f"-L{lib}", str(lib / "libglib-2.0.so.0"), str(lib / "libgthread-2.0.so.0"), "-lpthread",
                    "-Wl,--allow-shlib-undefined", f"-Wl,-rpath-link,{lib}:{args.stock}/lib"], check=True)
    got = {}
    for label, pre, rounds in (("LQ_stock", "", 20), ("LQ_aacfix", "/tmp/libwaa-aacfix.so", 40)):
        (work / "lq.sh").write_text(f"export LD_LIBRARY_PATH=/usr/lib:/lib LD_PRELOAD={pre}\n"
                                    f"exec /tmp/loopquit_race {rounds}\n")
        r = run_group([args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-q", args.qemu,
                       "/bin/sh", "/tmp/lq.sh"], 120)
        (report / f"{label}.log").write_text(r.stdout + r.stderr)
        m = re.search(r"rounds=(\d+) lost_quits=(\d+)", r.stdout)
        got[label] = (int(m.group(1)), int(m.group(2))) if m else None
    s, a = got["LQ_stock"], got["LQ_aacfix"]
    need(s is not None and s[0] == 20 and s[1] > 0,
         f"LQ the stock GLib loses a quit put between the loop's is_running check and its prepare: {s} (rounds, lost)")
    need(a is not None and a[0] == 40 and a[1] == 0,
         f"LQ with the adapter (loopquit.c: a 20 ms timeout source after the quit) no quit is lost: {a} (rounds, lost)")


if __name__ == "__main__":
    sys.exit(main())
