"""aacfix gate: the product adapter (waa/aacfix, built by its Makefile) in front of the STOCK media player
(libaap_adplayer.so, GStreamer 0.10, the Freescale AAC decoder) under qemu-user on the stock rootfs.

Cases (the decoded audio goes to the ALSA stand-in, a raw file; a tone near 1 kHz must come out; its zero-crossing estimate reads about 1.09 kHz on the decoded output):
  A  raw access units, no adapter          -> no tone (the stock failure this adapter exists for)
  B  raw access units, adapter             -> the tone; state: configs=1, wrapped=all units, playing, no error
  C  ADTS frames, no adapter               -> the tone (the decoder itself works)
  D  ADTS frames, adapter                  -> the tone; frames passed as they came (adts=all, wrapped=0)
  E  raw access units without the codec configuration, adapter -> passed unchanged, counted no_config
  F  config + one 2-byte access unit that parses like a configuration + units, adapter -> the 2-byte
     unit is wrapped (configs=1): only the first buffer after a start can be the configuration
  P  PCM, with and without the adapter     -> the same bytes as far as both played; the adapter counts nothing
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

HERE = Path(__file__).resolve().parent
AACFIX = HERE.parent.parent / "aacfix"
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


def run_case(args, work, report, name, frames, codec, adapter):
    for p in (work / "out.raw", work / "waa-aac/state"):
        if p.exists():
            p.unlink()
    pre = "/tmp/alsa_pace.so" + (":/tmp/libwaa-aacfix.so" if adapter else "")
    libs = "/jci/lib:/usr/lib/imx-mm/audio-codec:/usr/lib/imx-mm/parser:/usr/lib:/lib"
    (work / "env.sh").write_text(f"export HOME=/tmp LD_LIBRARY_PATH={libs} LD_PRELOAD={pre}\nexec \"$@\"\n")
    cmd = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", f"{work}/data:/data",
           "-b", "/dev/null", "-b", "/dev/urandom", "-q", args.qemu, "/bin/sh", "/tmp/env.sh", "/tmp/player",
           f"/tmp/{frames.name}", "androidautoMainAudio", str(codec)]
    r = subprocess.run(cmd, env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True, timeout=300,
                       start_new_session=True)
    (report / f"{name}.log").write_text(r.stdout + r.stderr)
    if "TEST stop" not in r.stdout:
        raise RuntimeError(f"{name}: the player did not finish (rc={r.returncode})\n{r.stdout[-1500:]}")
    out = (work / "out.raw").read_bytes() if (work / "out.raw").exists() else b""
    return out, state(work), r.stdout


def nal(kind, size, tag, start=b"\0\0\0\1"):
    """An H.264 message of `size` bytes: Annex B start code, NAL header `kind`, then filler."""
    head = start + bytes([kind])
    return head + bytes([tag & 0xFF]) * (size - len(head))


def video_case(args, work, report, need):
    PLAY, DEINIT, COPY = 0xFFFFFFFF, 0xFFFFFFFE, 0xFFFFFFFD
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
    seq += [(DEINIT, 1500), (COPY, 0)]  # the display side has drained
    seq += [(nal(0x41, 2400 + i, 11), 33) for i in range(4)] + [(nal(0x65, 2500, 12, b"\0\0\1"), 33)]
    second = [m for m, _ in seq[len(first) + 3:]]
    # the session's end as the stock receiver makes it: the deinit publishes the record (within a second
    # the preload publishes only at the first frame of the next second)
    seq += [(DEINIT, 1500)]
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
        r = subprocess.run(cmd, env={"PATH": "/usr/bin:/bin"}, capture_output=True, text=True, timeout=300,
                           start_new_session=True)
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
    keys = re.search(r"video_keys\[\] = \{([^}]*)\}", (HERE.parent.parent / "daemon/video.c").read_text()
                     if (HERE.parent.parent / "daemon/video.c").exists() else "")
    keys = re.findall(r'"([a-z_0-9]+)"', keys[1]) if keys else []
    need(keys and all(k in s1 for k in keys) and all(k in e1 for k in keys),
         f"V the state carries every key the daemon reads ({keys}): {sorted(s1)}")
    num = lambda st, k: int(st.get(k, -1))
    need(s1.get("vidmon") == "1" and s1.get("resolved") == "1" and num(s1, "sid") == 1 and num(s1, "ended") == 1
         and num(s1, "frames") == len(first) and num(s1, "bytes") == sum(map(len, first))
         and num(s1, "keys") == 2 and num(s1, "frame_max") == 50000 and num(s1, "starts") == 1
         and num(s1, "fails") == 0 and num(s1, "probe") == 1 and num(s1, "out") == len(first),
         f"V session 1 at its deinit: {len(first)} frames in and at the display sink, {sum(map(len, first))} "
         f"bytes, 2 key frames, largest 50000, one play, no failed push: {s1}")
    oworst = [list(map(int, w.split("/"))) for w in s1.get("oworst", "-").split(",") if w != "-"]
    need(num(s1, "out_max") >= 450 and oworst and oworst[0][1] == num(s1, "out_max") and len(oworst) <= 10
         and num(s1, "out_gap500") <= num(s1, "out_gap250") <= num(s1, "out_gap100") and num(s1, "out_gap100") >= 1,
         f"V the display side sees the 600 ms pause too (decoupled by the appsrc queue: at least 450 ms): "
         f"{s1.get('out_max')} {s1.get('oworst')}")
    worst = [list(map(int, w.split("/"))) for w in s1.get("worst", "-").split(",") if w != "-"]
    by_size = {w[2]: w for w in worst}
    a, b, c = by_size.get(50000), by_size.get(4000), by_size.get(4100)
    # at/gap/size/before_frames/before_kib/after_frames/after_kib/key/quiet/step; the driver stamps message k
    # with the phone time k * 33333 us, so across each pause the phone's own step is 33 ms: made on time,
    # arrived late
    need(a is not None and a[1] >= 600 and 1 <= a[3] <= 30 and a[5] >= 1 and a[6] >= 49 and a[7] == 1
         and a[8] >= 29 * 33 + 600 and a[9] == 33 and b is not None and b[1] >= 300 and b[7] == 0 and b[9] == 33
         and c is not None
         and c[1] >= 150 and 4200 not in by_size and num(s1, "gap_max") >= 600
         and num(s1, "gap500") >= 1 and num(s1, "gap250") >= 2 and num(s1, "gap100") >= 3
         and len(worst) <= 10 and worst == sorted(worst, key=lambda w: -w[1]),
         f"V the pauses are among the worst gaps (the IDR after 600 ms: key, quiet since the 40 KB key "
         f"frame, the second before and after it), the frame after a play is not a gap: {s1.get('worst')}")
    bursts = [list(map(int, x.split("/"))) for x in s1.get("burst", "").split(",") if x]
    top = max(bursts, key=lambda x: x[3]) if bursts else None
    need(len(bursts) == 2 and top and top[3] >= 49 and top[2] >= 1 and top[4] < 500
         and top[5] == (top[2] - 1) * 33333 // 1000 and top[0] - top[1] // 60000 in (0, 1),
         f"V the busiest 500 ms holds the 50000-byte IDR; the phone's span is its frames' timestamp span: {bursts}")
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
    return dict(kv.split("=", 1) for kv in p.read_text().split()) if p.exists() else {}


def main():
    ap = argparse.ArgumentParser()
    for n in ("stock", "qemu", "proot", "cross"):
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
        f_nocfg = records(work / "nocfg.frames", raw[:40])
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

        n = len(raw)
        out, st, _ = run_case(args, work, report, "A_raw_stock", f_raw, 1, False)
        sec, hz = tone(out)
        need(sec < 0.5 and not st, f"A raw units, stock player: no tone ({sec:.2f} s at {hz:.0f} Hz), no adapter state")
        out, st, _ = run_case(args, work, report, "B_raw_aacfix", f_raw, 1, True)
        sec, hz = tone(out)
        need(sec > 1.5 and 900 < hz < 1150, f"B raw units + aacfix: the tone ({sec:.2f} s at {hz:.0f} Hz)")
        need(st.get("configs") == "1" and st.get("wrapped") == str(n) and st.get("push_fail") == "0"
             and st.get("errors") == "0" and int(st.get("playing", 0)) >= 1 and st.get("starts") == "1"
             and st.get("aac_players") == "1" and st.get("resolved") == "1" and st.get("no_config") == "0",
             f"B state: one start, config taken, {n} units wrapped, PLAYING seen, no error: {st}")
        # The stock receiver hands the phone's configuration to the player once (its pending work item is
        # dropped after the first Start), so a resumed stream may come without it: the adapter keeps the
        # player's last valid configuration. Checked on the adapter's counts, not on the sound: in this
        # harness the stock player's own Stop/Start resumes only partly with ANY input (ADTS frames and no
        # adapter: 1.01 s of the 2.5 s; PCM: 272640 of 384000 bytes), and after its bus error fewer units
        # reach the push at all (120 of 142 here).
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
             and int(st.get("wrapped", 0)) > 70,
             f"B3 data before the audio manager's activation after a Stop/Start: kept for later by the stock "
             f"push, not counted as a failed push: {st}")
        out, st, _ = run_case(args, work, report, "C_adts_stock", f_adts, 1, False)
        sec, hz = tone(out)
        need(sec > 1.5 and 900 < hz < 1150, f"C ADTS frames, stock player: the tone ({sec:.2f} s at {hz:.0f} Hz)")
        out, st, _ = run_case(args, work, report, "D_adts_aacfix", f_adts, 1, True)
        sec, hz = tone(out)
        need(sec > 1.5 and 900 < hz < 1150 and st.get("adts") == str(n) and st.get("wrapped") == "0",
             f"D ADTS frames + aacfix: passed as they came, the tone ({sec:.2f} s at {hz:.0f} Hz): {st}")
        out, st, _ = run_case(args, work, report, "E_noconfig_aacfix", f_nocfg, 1, True)
        need(st.get("wrapped") == "0" and st.get("no_config") == "40" and st.get("bad_config") == "1",
             f"E no codec configuration: nothing wrapped with stale values, 40 units counted no_config: {st}")
        out, st, _ = run_case(args, work, report, "F_twobyte_aacfix", f_two, 1, True)
        need(st.get("configs") == "1" and st.get("wrapped") == "21",
             f"F a 2-byte unit after the configuration is wrapped, not taken as configuration: {st}")
        plain, st0, _ = run_case(args, work, report, "P_pcm_stock", f_pcm, 3, False)
        fixed, st1, _ = run_case(args, work, report, "P_pcm_aacfix", f_pcm, 3, True)
        # The player stops 2 s after its last push, on the wall clock: whether the sink has written its last
        # 10 ms period by then differs from run to run, with or without the adapter (MacBook, 24 runs at
        # eight at once: 357120 or 359040 bytes on either side, never a differing byte). So: every byte both
        # runs played is the same, and only that tail (under 0.1 s) may be missing from one of them.
        short = min(len(plain), len(fixed))
        need(short > 48000 * 4 and plain[:short] == fixed[:short] and abs(len(plain) - len(fixed)) < 19200
             and st1.get("wrapped", "0") == "0" and st1.get("aac_players", "0") == "0"
             and st1.get("pcm_media_players", "1") == "1" and int(st1.get("pcm_media_pushes", 0)) > 0,
             f"P PCM: every byte played with and without aacfix is the same ({len(plain)} and {len(fixed)} bytes, "
             f"first difference at {next((k for k, (x, y) in enumerate(zip(plain, fixed)) if x != y), -1)}), "
             f"nothing counted but the PCM media player and its pushes: {st1}")
        video_case(args, work, report, need)
        if fails:
            print(f"FAIL aacfix gate: {len(fails)} case(s)", flush=True)
            return 1
        print("PASS aacfix gate: A B B2 B3 C D E F P V", flush=True)
        return 0


if __name__ == "__main__":
    sys.exit(main())
