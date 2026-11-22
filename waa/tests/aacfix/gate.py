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
        if fails:
            print(f"FAIL aacfix gate: {len(fails)} case(s)", flush=True)
            return 1
        print("PASS aacfix gate: A B B2 B3 C D E F P", flush=True)
        return 0


if __name__ == "__main__":
    sys.exit(main())
