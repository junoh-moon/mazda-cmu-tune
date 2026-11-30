"""vpudec gate: the stock i.MX decoder element's periodic display drop, and the preload's cure (waa/aacfix/vidmon.c,
README "Decoder display drop"), on the REAL stock plugin (usr/lib/gstreamer-0.10/libmfw_vpu.so, pinned by
stock.sha256) under qemu-user. fixture.c says what runs and what is substituted (no VPU, no decode: the output step
of each decoded picture is called directly; the QoS event and every picture go through the element's own src pad).

The stock player's sink (mfw_v4lsink, sync=FALSE) answers every rendered buffer with a QoS event of lateness 0
(GStreamer 0.10 basesink; the analysis behind this gate: private research deep-20261124). Each case sends one QoS
event, then N pictures; the pictures are numbered over the whole run.

  D  no preload: the element as the stock makes it: framedrop TRUE, framedrop-level-mask 0x3ff
     D0  lateness 0: N - N/8 pictures out; every 8th (8, 16, ...) goes the drop path; the decoder's skip mode is not
         set (no VPU_DecConfig)
     D1  lateness 2.5 s (over 2 s): every 4th picture dropped, and the decoder set to skip mode 2 (skip B pictures)
     D2  lateness 0.3 s (over 0.2 s): no picture dropped, skip mode 2 kept (no new call)
     D3  lateness -11 ms (early): no picture dropped, skip mode back to 0 (one call)
  P  the preload (the real libwaa-aacfix.so, built by its Makefile) in front of the same process: the element made by
     gst_element_factory_make("vpudec") comes out with framedrop FALSE (the mask left at 0x3ff); the same four
     events: every picture out, and the decoder's skip mode never touched
  C/W  real decoder output step and display sink pad, a counting render chain in place of V4L2: no loss at 60 Hz,
     one display slot used for an eight-picture bunch, passage after a stock push failure or a silent decoded pad.
     The independent publisher must publish the silent failure before either pad moves again.
  tail  the pinned receiver starts both workers from its preload constructors; four accepted inputs, three decoded outputs. Each owns one pool slot until superseded or delivered.
  successor/flush/stop/deinit  a serialized event blocks timeout delivery until a newer decoded picture or teardown
     has won. The pending picture must never render after that edge. All buffers must return to the decoder.
  held-flush/held-stop/held-deinit  cancel while the probe still owns the picture, before its timer is due.
"""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "ap/tests"))
from deadline import interval_qualifies, physical_attempts, physical_deadline

AACFIX = HERE.parent.parent / "aacfix"
ARM = ["-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror", "-march=armv7-a", "-mfpu=neon", "-mfloat-abi=softfp",
       "-marm"]
N = 80
LATE = (0, 2500000, 300000, -11000)  # us


def run(args, work, preload, scenario=None):
    libs = "/tmp/libwaa-aacfix.so" if preload else ""
    program = "/tmp/fixture"
    if scenario in ("tail", "start"):
        program = "/usr/bin/aap_service"
        libs = "/tmp/receiver_fixture.so:" + libs
    (work / "env.sh").write_text(
        "export HOME=/tmp LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib GST_REGISTRY=/tmp/fixture.registry "
        f"GST_PLUGIN_SYSTEM_PATH= GST_PLUGIN_PATH= LD_PRELOAD={libs} VPUDEC_SCENARIO={scenario}\n"
        'exec "$@"\n')
    cmd = [args.proot, "-r", str(args.stock), "-w", "/tmp", "-b", f"{work}:/tmp", "-b", "/dev/null", "-b", "/proc",
           "-q", args.qemu, "/bin/sh", "/tmp/env.sh", program,
           *([scenario] if scenario else [str(N), *map(str, LATE)])]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    out = [x for x in r.stdout.splitlines() if x.startswith("TEST ")]
    if "TEST end" not in out:
        raise RuntimeError(f"the fixture did not finish (rc={r.returncode}):\n{r.stdout[-1500:]}{r.stderr[-1500:]}")
    made = dict(kv.split("=") for kv in out[0].split()[2:])
    rows = [dict(kv.split("=", 1) for kv in x.split()[2:]) for x in out if x.startswith("TEST qos ")]
    return made, rows, "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    for n in ("stock", "qemu", "proot", "cross"):
        ap.add_argument("--" + n, required=True)
    ap.add_argument("--physical-only", action="store_true", help="run the video tail verdict")
    args = ap.parse_args()
    args.stock = Path(args.stock).resolve()
    fails = []

    def need(cond, what):
        print(("PASS " if cond else "FAIL ") + what, flush=True)
        if not cond:
            fails.append(what.split()[0])

    with tempfile.TemporaryDirectory(prefix="waa-vpudec-") as name:
        work = Path(name)
        lib = args.stock / "usr/lib"
        fixture = [str(HERE / "fixture.c"),
                        "-Wl,--no-as-needed", f"-L{lib}", "-laap_vdplayer",
                        *[str(lib / n) for n in ("libgstreamer-0.10.so.0", "libgstapp-0.10.so.0",
                                                 "libgobject-2.0.so.0", "libglib-2.0.so.0")],
                        "-ldl", "-lpthread", "-lrt", "-Wl,--allow-shlib-undefined",
                        f"-Wl,-rpath-link,{lib}:{args.stock}/lib:{args.stock}/jci/lib"]
        subprocess.run([args.cross + "gcc", *ARM, "-rdynamic", "-o", str(work / "fixture"), *fixture], check=True)
        subprocess.run([args.cross + "gcc", *ARM, "-fPIC", "-shared", "-DIN_RECEIVER", "-o",
                        str(work / "receiver_fixture.so"), *fixture], check=True)
        subprocess.run(["make", "-s", "-C", str(AACFIX), f"OUT={work}", f"CROSS_COMPILE={args.cross}"], check=True)

        def tail_verdict():
            def measure(attempt):
                _, _, text = run(args, work, True, "tail")
                result = next(x for x in text.splitlines() if x.startswith("TEST tail "))
                row = {key: int(value) for key, value in (x.split("=") for x in result.split()[2:])}
                print(f"physical tail attempt={attempt} {result}", flush=True)
                external = {}
                for part in ("first_driver", "tail_device", "next_driver", "next_device"):
                    external[part] = interval_qualifies(f"video tail {part.replace('_', ' ')}", attempt,
                                                        row[part + "_us"] / 1e6, 0, 0, .010)
                first_qualified = external["first_driver"] and external["tail_device"]
                for part, bound in (("input", .033), ("decode", .034)):
                    key = f"first_{part}"
                    wall = row[key + "_ms"] / 1000
                    cpu = row[key + "_cpu_us"] / 1e6
                    valid = interval_qualifies(f"video tail first {part}", attempt, wall, 0, cpu, .010)
                    if valid and first_qualified:
                        assert wall <= bound, f"video tail first {part}: {wall:.3f} s (limit {bound:.3f})"
                    first_qualified &= valid
                # The delivery worker's programmed hold is 34 ms (vidmon.c).
                # A first burst altered by the fixture cannot establish the tail.
                if first_qualified:
                    qualified_tail = physical_deadline("video tail sink", attempt, row["tail_wall_ms"] / 1000,
                                                       .034, row["tail_cpu_us"] / 1e6, .015, .150)
                    if qualified_tail:
                        assert tuple(row[k] for k in ("held", "before", "count", "newest", "published")) == (
                            3, 60, 1, 63, 1), result
                else:
                    qualified_tail = False
                # The successor has no programmed hold. Include the stock
                # pushes and decoder calls through the real sink admission.
                qualified_next = external["next_driver"] and external["next_device"] and physical_deadline("video tail successor", attempt, row["next_wall_ms"] / 1000,
                                                   0, row["next_cpu_us"] / 1e6, .010, .100)
                if qualified_next:
                    assert (row["next"], row["next_newest"], row["busy"]) == (1, 68, 0), result
                if qualified_tail and qualified_next:
                    assert row["badpush"] == 0, result
                return qualified_tail and qualified_next

            physical_attempts("video tail", measure)

        if args.physical_only:
            tail_verdict()
            return 0

        made, rows, text = run(args, work, False)
        print(text, flush=True)
        num = lambda row, k: int(row.get(k, -1))
        every = lambda step, first, n: ",".join(str(x) for x in range(first, first + n) if x % step == 0)
        need(made == {"framedrop": "1", "mask": "0x3ff"} and len(rows) == 4,
             f"D the stock element: framedrop TRUE, framedrop-level-mask 0x3ff: {made}")
        d0, d1, d2, d3 = rows + [{}] * (4 - len(rows))
        need(num(d0, "pushed") == N - N // 8 and num(d0, "dropped") == N // 8 and d0.get("at") == every(8, 1, N)
             and num(d0, "config") == 0,
             f"D0 lateness 0: {N - N // 8} of {N} pictures out, every 8th dropped, no skip mode set: {d0}")
        need(num(d1, "pushed") == N - N // 4 and d1.get("at") == every(4, N + 1, N) and num(d1, "config") == 1
             and num(d1, "mode") == 2,
             f"D1 lateness 2.5 s: every 4th picture dropped, the decoder set to skip mode 2: {d1}")
        need(num(d2, "pushed") == N and num(d2, "dropped") == 0 and num(d2, "config") == 0,
             f"D2 lateness 0.3 s: no picture dropped, skip mode 2 kept: {d2}")
        need(num(d3, "pushed") == N and num(d3, "dropped") == 0 and num(d3, "config") == 1 and num(d3, "mode") == 0,
             f"D3 lateness -11 ms: no picture dropped, skip mode back to 0: {d3}")

        made, rows, text = run(args, work, True)
        print(text, flush=True)
        need(made == {"framedrop": "0", "mask": "0x3ff"} and len(rows) == 4,
             f"P with the preload: the element made with framedrop FALSE, the mask untouched: {made}")
        need(all(num(x, "pushed") == N and num(x, "dropped") == 0 and num(x, "config") == 0 for x in rows),
             f"P every picture out at lateness {', '.join(f'{x} us' for x in LATE)}, the skip mode never set: "
             f"{[(x.get('pushed'), x.get('config')) for x in rows]}")
        _, _, text = run(args, work, True, "start")
        print(text, flush=True)
        row = dict(item.split("=") for item in next(x for x in text.splitlines()
                   if x.startswith("TEST start ")).split()[2:])
        lag = next(x.split("lat=")[1] for x in text.splitlines() if x.startswith("TEST ended "))
        # If the burst crosses a clock minute, the busier minute still contains
        # a majority of steady pictures. Each steady delay is bounded by its
        # measured push-through-output time on this run, including scheduling.
        minutes = [list(map(int, m.split(":")[0].split("/"))) for m in lag.split(",")]
        busiest = max(minutes, key=lambda m: m[7])
        need(0 <= busiest[1] <= int(row.pop("bound_ms")) and sum(m[6] for m in minutes) == 0,
             f"start paired delay after parameter sets: {lag}")
        need(row == dict(steady="13", burst="1", newest="17", busy="0", flow="0"),
             f"start catch-up after parameter sets: {row}")
        for name, scenario in (("C", "catchup"), ("W", "watchdog")):
            _, _, text = run(args, work, True, scenario)
            print(text, flush=True)
            result = next(x for x in text.splitlines() if x.startswith(f"TEST {scenario} "))
            need(result == f"TEST {scenario} even=60 burst=1 newest=68 interrupted={8 if scenario == 'watchdog' else 7} fallback=8 flow=0 busy=0 "
                           f"badpush=0 silent_record={int(scenario == 'watchdog')}",
                 f"{name} one refresh slot for newest of eight, writable buffers and session fallback: {result}")
        tail_verdict()
        for scenario in ("published", "successor", "flush", "stop", "deinit", "held-flush", "held-stop", "held-deinit"):
            _, _, text = run(args, work, True, scenario)
            result = next(x for x in text.splitlines() if x.startswith(f"TEST {scenario} "))
            row = dict(x.split("=") for x in result.split()[2:])
            latest = {"successor": 62, "published": 61}.get(scenario, 60)
            need(row == dict(sent="1", held="1", timed=str(int(not scenario.startswith("held-"))),
                             edge="1", count=str(int(latest != 60)),
                             newest=str(latest), returned="1", badpush="0"),
                 f"{scenario} pending timeout cannot render after the winning edge: {result}")
    print(("VPUDEC FAIL " + " ".join(fails)) if fails else "VPUDEC PASS", flush=True)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
