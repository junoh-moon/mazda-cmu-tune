"""jciAAPA wireless shim gate: real BLM + real libaap_interface + real aap_service under qemu/PRoot.

Levels (see README.md): L0 shim unit windows (host build), L1 binding/coexistence, L2 BLM service running, L3 wireless chain,
L4 teardown/fallback, L5 worker-stall bound (measured during L2-L4), L6 stop-hazard measurements
(opt-in). `--mutations` runs the negative controls (mutations/mutations.py, applied to a temporary copy of the
source): each must make the gate fail."""
import argparse
from contextlib import ExitStack, contextmanager
import json
import operator
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
RECEIVER = HERE.parent / "receiver"
SHIM = HERE.parent.parent / "shim"
sys.path.insert(0, str(RECEIVER))
from gate import private_queue, child, wait_log  # noqa: E402  (Codex receiver gate helpers)
sys.path.append(str(HERE.parents[1] / "ap/tests"))
from physical_timing import physical_attempts  # noqa: E402

ARM = ["-std=gnu99", "-O1", "-Wall", "-Wextra", "-Werror", "-march=armv7-a", "-mfpu=neon",
       "-mfloat-abi=softfp", "-marm"]


class Fail(Exception):
    pass


LEVELS = ("L0", "L1", "L2", "L3", "L4", "L5", "L6")
EVIDENCE = {}  # level -> number of PASS lines actually produced


def ok(level, msg):
    EVIDENCE[level] = EVIDENCE.get(level, 0) + 1
    print(f"PASS {level} {msg}", flush=True)


def generate_noops(lib, out, implemented):
    names = set()
    for f in implemented:
        names |= set(re.findall(r"^\w[\w\s\*]*?\b(\w+)\s*\(", f.read_text(), re.M))
    rows = subprocess.run(["readelf", "--dyn-syms", "-W", str(lib)], capture_output=True, text=True,
                          check=True).stdout.splitlines()
    body = ["/* generated: no-op exports of the replaced peer library (names only) */"]
    for row in rows:
        p = row.split()
        if len(p) < 8 or p[6] == "UND" or p[4] != "GLOBAL" or p[7] in names | {"_init", "_fini"}:
            continue
        if p[3] == "FUNC":
            body.append(f"int {p[7]}(void) {{ return 0; }}")
        elif p[3] == "OBJECT":
            body.append(f"char {p[7]}[{int(p[2], 0)}];")
    out.write_text("\n".join(body) + "\n")


PRODUCT_EXPORTS = {"aap_create_session", "CDRP_ConnectedDeviceSignal_enable", "CDRP_SetConfirmationDialogResult", "CDRP_SetDeviceSettings",
                   "RM_CONS_UnsubscribeFromEvent", "SM_SVC_IsRunning", "aap_device_connection_status", "aap_start_session",
                   "eDevMgrGetDeviceSettings", "eDevMgrRegisterProcess", "JCIDBUS_signal_create", "SM_SVC_HandlePing",
                   "aap_send_key_input"}
FORBIDDEN_IMPORTS = {"time", "sleep", "usleep", "nanosleep", "gettimeofday", "alarm"}


def shim_source(work, mutation):
    """A disposable copy of waa/shim (sources only), with the negative control applied."""
    src = work / "shim-src"
    src.mkdir()
    for f in ("Makefile", "waa_shim.c", "waa_abi.h", "sha256.c", "sha256.h", "check_pin.c", "receiver_pin.h"):
        shutil.copy(SHIM / f, src / f)
    if mutation:
        from mutations.mutations import apply
        (src / "waa_shim.c").write_text(apply((src / "waa_shim.c").read_text(), mutation))
    return src


def check_product(args, dso):
    """R7: the product DSO built from the tracked source exports exactly the hooks and imports no
    clock/sleep function."""
    rows = subprocess.run([args.cross + "readelf", "--dyn-syms", "-W", str(dso)], capture_output=True, text=True,
                          check=True).stdout.splitlines()
    exp, und = set(), set()
    for row in rows:
        p = row.split()
        if len(p) < 8 or not p[0].endswith(":"):
            continue
        name = p[7].split("@")[0]
        if p[6] == "UND":
            und.add(name)
        elif p[3] == "FUNC" and p[4] == "GLOBAL" and name not in ("_init", "_fini"):
            exp.add(name)
    if exp != PRODUCT_EXPORTS or und & FORBIDDEN_IMPORTS:
        raise Fail(f"L1 product DSO: exports {sorted(exp ^ PRODUCT_EXPORTS)} differ / forbidden imports "
                   f"{sorted(und & FORBIDDEN_IMPORTS)}")
    for f in ("waa_shim.c", "Makefile"):
        if "MUTATION" in (SHIM / f).read_text():
            raise Fail(f"L1 product source: {f} still mentions MUTATION")
    import hashlib
    h = hashlib.sha256(dso.read_bytes()).hexdigest()[:16]
    ok("L1", f"product DSO from the tracked source (sha256 {h}…): exactly the {len(exp)} hook exports, "
       f"{len(und)} imports, none of {sorted(FORBIDDEN_IMPORTS)}; no mutation switch in the source")


def physical_status_deadline(exe, directory, stream):
    def measure(attempt):
        with attempt.watch() as watch:
            result = subprocess.run([str(exe), str(directory), str(stream), "--status-deadline"],
                                    capture_output=True, text=True, timeout=120)
        match = re.search(r"^status-forward-ms (\d+)$", result.stdout, re.MULTILINE)
        if result.returncode or not match:
            raise Fail(f"L0 status deadline rc={result.returncode}\n{result.stdout}{result.stderr}")
        elapsed = int(match[1])
        attempt.score("BLM status forwarding ms", elapsed, 1900, operator.ge, watch=watch)
        attempt.score("BLM status forwarding ms", elapsed, 2200, operator.lt, watch=watch)
    physical_attempts(measure)


def level0(args, work, src, report):
    """L0: the shim's ownership windows with fake BLM callbacks (host compiler, product source as is)."""
    exe = work / "unit_shim"
    cc = os.environ.get("HOST_CC", "gcc")
    # H12: oem-aa-mod's aap_create_session hook stand-in, after the executable in the lookup order
    standin = work / "liboem_create_standin.so"
    subprocess.run([cc, "-shared", "-fPIC", "-o", str(standin), str(HERE / "oem_create_standin.c")], check=True)
    subprocess.run([cc, "-std=gnu99", "-O1", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-format-truncation",
                    f"-I{src}", "-o", str(exe), str(HERE / "unit_shim.c"), str(src / "sha256.c"), str(src / "check_pin.c"), str(standin),
                    f"-Wl,-rpath,{work}", "-ldl", "-lpthread"], check=True)
    # H12's fixture: the stock UCP attribute file and the installer's own derivations of it
    stream = work / "unit-stream"
    stream.mkdir(mode=0o700)
    shutil.copyfile(args.stock / "etc/aap_system_attributes_UCP.xml", stream / "live.xml")
    sys.path.insert(0, str(HERE.parent))
    from stream_derive import derive, legacy_aac60, oem_video_layout, with_aac_header
    normal = derive(stream / "live.xml", "aac", stream / "aap-ucp.aac.xml")
    derive(stream / "live.xml", "aac60", stream / "aap-ucp.aac60.xml")
    (stream / "30-as-60.xml").write_bytes(normal.read_bytes().replace(b"mode=aac ", b"mode=aac60 ", 1))
    (stream / "v166.xml").write_bytes(legacy_aac60((stream / "live.xml").read_bytes()))
    oem = oem_video_layout((stream / "live.xml").read_bytes())
    (stream / "oem-live.xml").write_bytes(oem)
    oem60 = derive(stream / "oem-live.xml", "aac60", stream / "oem-60.xml").read_bytes()
    decl, _, rest = oem60.split(b"\n", 2)
    (stream / "oem-60-rehashed.xml").write_bytes(with_aac_header(
        oem, (decl + b"\n" + rest).replace(b"<bps>16</bps>", b"<bps>24</bps>", 1), "aac60"))
    derived = derive(stream / "oem-live.xml", "aac", stream / "oem-derived.xml").read_bytes()
    declaration, _, rest = derived.split(b"\n", 2)
    body = declaration + b"\n" + rest
    assert b"<bps>16</bps>" in body
    (stream / "oem-rehashed-audio.xml").write_bytes(with_aac_header(
        oem, body.replace(b"<bps>16</bps>", b"<bps>24</bps>", 1)))
    depth = b"<decoder_additional_depth>3</decoder_additional_depth>"
    for name, live_field, body_field in (
        ("nested-fps", b"<fps>60</fps>", b"<fps>30</fps>"),
        ("nested-depth", depth, depth),
    ):
        # Model an old copy whose hashes are valid. The shim must reject its layout itself.
        wrapper = b"<codec_profile>%s</codec_profile>"
        live = oem.replace(live_field, wrapper % live_field, 1)
        (stream / f"{name}-live.xml").write_bytes(live)
        (stream / f"{name}-60.xml").write_bytes(legacy_aac60(live).replace(b"mode=aac ", b"mode=aac60 ", 1))
        (stream / f"{name}-derived.xml").write_bytes(with_aac_header(
            live, body.replace(body_field, wrapper % body_field, 1)))
    # The 1 s publication checks (F3c, R4) time the control thread's open/write/rename of the state
    # file; on the shared server's disk a metadata stall can exceed that (1/40 runs on /tmp, 0/60 on
    # tmpfs), so the state directory lives in memory when /dev/shm exists.
    shm = Path("/dev/shm")
    d = Path(tempfile.mkdtemp(prefix="waa-unit-", dir=shm)) if shm.is_dir() else work / "unit-dir"
    d.chmod(0o700) if d.exists() else d.mkdir(mode=0o700)
    try:
        r = subprocess.run([str(exe), str(d), str(stream)], capture_output=True, text=True, timeout=120)
        if r.returncode == 0 and "UNIT PASS" in r.stdout:
            physical_status_deadline(exe, d, stream)
    finally:
        if d.parent == shm:
            shutil.rmtree(d, ignore_errors=True)
    (report / "L0-unit.log").write_text(r.stdout + r.stderr)
    for line in r.stdout.splitlines():
        if line.startswith("ok "):
            ok("L0", line[3:])
    if r.returncode or "UNIT PASS" not in r.stdout:
        raise Fail(f"L0 unit: rc={r.returncode}\n{r.stdout[-3000:]}{r.stderr[-1500:]}")


def build(args, work, mutation=0):
    cc = args.cross + "gcc"
    b = work / "build"
    b.mkdir()
    shim_out = work / "shim"
    src = shim_source(work, mutation)
    subprocess.run(["make", "-s", "-C", str(src), f"OUT={shim_out}", f"CROSS_COMPILE={args.cross}"],
                   check=True, env={**os.environ, "TMPDIR": str(work)})
    for name, lib, src in (("devmgr", "usr/lib/libdevmgr_interface.so", "peer_devmgr.c"),
                           ("cdrp", "jci/lib/libjcicdrp_client.so", "peer_cdrp.c")):
        gen = b / f"gen_{name}.c"
        generate_noops(args.stock / lib, gen, [HERE / src])
        soname = Path(lib).name
        subprocess.run([cc, *ARM, "-Wno-unused-parameter", "-fPIC", "-shared", f"-Wl,-soname,{soname}",
                        "-o", str(b / soname), str(HERE / src), str(gen), "-ldl"], check=True)
    # WAA_BLOCKTRACE=1 (default) compiles the stall capture (blocktrace.h) into the peer stubs; 0 builds
    # them exactly as before the capture existed.
    trace = ["-DWAA_BLOCKTRACE"] if os.environ.get("WAA_BLOCKTRACE", "1") == "1" else []
    subprocess.run([cc, *ARM, *trace, "-fPIC", "-shared", "-o", str(b / "peer_stubs.so"), str(HERE / "peer_stubs.c"),
                    "-ldl", "-lpthread"], check=True)
    subprocess.run([cc, *ARM, "-fPIC", "-shared", "-o", str(b / "host_stubs.so"),
                    str(RECEIVER / "host_stubs.c")], check=True)
    jl, ul, ll = (args.stock / d for d in ("jci/lib", "usr/lib", "lib"))
    subprocess.run([cc, *ARM, "-o", str(b / "blm_host"), str(HERE / "blm_host.c"), "-Wl,--no-as-needed",
                    f"-L{jl}", "-ljcicommon", "-ljcicommon_util", "-ljcism_service", "-ljcids",
                    f"-Wl,-rpath-link,{jl}:{ul}:{ll}", "-ldl", "-lpthread", "-lrt", "-lm", "-lstdc++",
                    "-lgcc_s"], check=True, env={**os.environ, "TMPDIR": str(work)})
    subprocess.run([cc, *ARM, "-fPIC", "-shared", "-o", str(b / "interrupt-pin.so"),
                    str(HERE / "interrupt_pin.c"), "-ldl"], check=True)
    return b, shim_out / "libwaa-jciaapa.so"


class Rig:
    """One guest filesystem view: stock root, /tmp and /data_persist private to this run."""

    def __init__(self, args, work, name, build_dir, shim):
        self.args, self.root = args, work / name
        self.tmp = self.root / "tmp"
        self.dp = self.root / "data_persist"
        for d in (self.tmp, self.dp, self.root / "dev/bus/usb/001"):
            d.mkdir(parents=True)
        self.b = build_dir
        for f in ("blm_host", "peer_stubs.so", "host_stubs.so"):
            shutil.copy(build_dir / f, self.dp / f)
        (self.dp / "waa").mkdir()
        shutil.copy(shim, self.dp / "waa/libwaa-jciaapa.so")
        (self.dp / "mx5-aa-dr/logs").mkdir(parents=True)
        shutil.copy(args.mx5dr, self.dp / "mx5-aa-dr/libmx5dr.so")
        (self.dp / "mx5-aa-dr/mx5dr.conf").write_text(
            "mode=SHADOW\nmax_log_bytes=41943040\nmax_log_files=3\nsample_ms=1000\n")
        (self.dp / "oem-aa-mod").mkdir()
        shutil.copy(args.libpatch, self.dp / "oem-aa-mod/libpatch-blmjciaapa.so")
        import gateprofile
        gateprofile.install(self.dp)  # car profile: libpatch.conf + libpatch-aap_service.so (adv1 A9)

    @contextmanager
    def verifier(self, binds=(), case="valid", **settings):
        daemon = Path(self.args.mx5dr).parent / "waa/waa-daemon"
        extra = [*binds, (daemon, "/data_persist/receiver-verifier"),
                 (self.b / "interrupt-pin.so", "/data_persist/interrupt-pin.so")]
        record = self.tmp / "waa-receiver-pin/ready"
        log = self.root / ("coordinator.log" if case in ("daemon", "racing") else "verifier.log")
        cmd = self.cmd(extra) + ["/data_persist/receiver-verifier"]
        if case not in ("daemon", "racing"):
            cmd.append("--receiver-pin")
        preloads = "/data_persist/interrupt-pin.so" if case in ("pending", "killed", "racing", "read-error") else ""
        env = guest_env(preloads, WAA_STATE="/data_persist/pin-daemon", WAA_AP="/bin/true", **settings)
        if case == "read-error":
            env["WAA_TEST_PIN_READ_ERROR"] = "1"
        if case == "racing":
            os.mkfifo(self.tmp / "resume-hash")
            env["WAA_TEST_PIN_RESUME"] = "/tmp/resume-hash"
        if case == "pending":
            env["WAA_TEST_PIN_PAUSE"] = "1"
        with log.open("w") as out:
            proc = subprocess.Popen(cmd, env=env, stdout=out, stderr=out, start_new_session=True)

            def stop():
                if proc.poll() is not None:
                    return
                try:
                    if case in ("daemon", "racing"):
                        (self.dp / "pin-daemon/daemon.stop").touch()
                    else:
                        # PRoot's children are the guest. Leave the tracer alive to
                        # reap them and remove its own shared-root bind placeholders.
                        children = Path(f"/proc/{proc.pid}/task/{proc.pid}/children")
                        for pid in children.read_text().split():
                            try:
                                os.kill(int(pid), signal.SIGKILL)
                            except ProcessLookupError:
                                pass  # the guest exited during teardown
                        if case == "breaking":
                            proc.send_signal(signal.SIGCONT)  # the lease test also stopped the tracer
                    proc.wait(timeout=15)
                finally:
                    # Bound a failed teardown, including a coordinator that never started.
                    if proc.poll() is None:
                        os.killpg(proc.pid, signal.SIGKILL)
                        proc.wait(timeout=10)

            try:
                if case in ("changed", "writable", "killed", "read-error"):
                    rc = proc.wait(timeout=15)
                    if not rc or record.exists() != (case != "killed") or (case == "killed" and
                                                     "interrupted during BLM hash" not in log.read_text()):
                        raise Fail(f"L1 {case}: expected completed refusal only after a verifier decision, rc={rc}")
                else:
                    def ready():
                        if case in ("pending", "racing"):
                            return "interrupted during BLM hash" in log.read_text()
                        return record.exists()

                    until = time.monotonic() + 15
                    while not ready() and proc.poll() is None and time.monotonic() < until:
                        time.sleep(.02)
                    if not ready() or proc.poll() is not None:
                        raise Fail(f"verifier did not publish: rc={proc.poll()} {log.read_text()}")
                if case == "dead":
                    stop()
                yield proc
            finally:
                stop()

    def cmd(self, extra_binds=()):
        a = self.args
        c = [a.proot, "-r", str(a.stock), "-w", "/", "-b", f"{self.tmp}:/tmp", "-b", f"{self.dp}:/data_persist",
             "-b", f"{self.root}/dev:/dev", "-b", "/dev/null", "-b", "/dev/urandom", "-b", "/proc",
             "-b", f"{self.b}/libdevmgr_interface.so:/usr/lib/libdevmgr_interface.so",
             "-b", f"{self.b}/libjcicdrp_client.so:/jci/lib/libjcicdrp_client.so"]
        for host, guest in extra_binds:
            c += ["-b", f"{host}:{guest}"]
        return c + ["-q", a.qemu]


PRELOADS = {
    "shim": ["waa"],
    "shim+aadr+libpatch": ["waa", "mx5dr", "libpatch"],
    "aadr+libpatch+shim": ["mx5dr", "libpatch", "waa"],
    "aadr+libpatch": ["mx5dr", "libpatch"],
    "aadr+shim": ["mx5dr", "waa"],
}
PATHS = {"waa": "/data_persist/waa/libwaa-jciaapa.so", "mx5dr": "/data_persist/mx5-aa-dr/libmx5dr.so",
         "libpatch": "/data_persist/oem-aa-mod/libpatch-blmjciaapa.so",
         "peers": "/data_persist/peer_stubs.so", "msgq": "/data_persist/host_stubs.so"}


def guest_env(preloads, **extra):
    # LD_LIBRARY_PATH must be a plain variable (qemu's own environment) for the guest loader;
    # LD_PRELOAD only through QEMU_SET_ENV so the host proot/qemu are not affected.
    env = {"PATH": os.defpath, "LC_ALL": "C", "LD_LIBRARY_PATH": "/jci/lib:/usr/lib:/lib",
           "QEMU_SET_ENV": f"LD_PRELOAD={preloads}"}
    env.update({k: str(v) for k, v in extra.items()})  # plain: values may contain commas
    return env


def preload(names):
    return ":".join(PATHS[n] for n in names)


def slots(text):
    return {m.group(1): (m.group(2), m.group(3)) for m in re.finditer(r"^SLOT (\S+) (\S+) (\S+)$", text, re.M)}


def level1(args, work, b, shim, report):
    hooks = ["eDevMgrRegisterProcess", "eDevMgrGetDeviceSettings", "aap_start_session",
             "aap_device_connection_status", "CDRP_SetDeviceSettings", "CDRP_ConnectedDeviceSignal_enable",
             "CDRP_SetConfirmationDialogResult", "RM_CONS_UnsubscribeFromEvent", "SM_SVC_IsRunning",
             "aap_create_session", "aap_send_key_input"]
    pin_failures(args, work, b, shim, report)
    pin_work(args, work, b, shim, report)
    baseline = {}
    for case, names in PRELOADS.items():
        rig = Rig(args, work, "l1-" + case, b, shim)
        env = guest_env(preload(names))
        with ExitStack() as stack:
            if "waa" in names:
                stack.enter_context(rig.verifier())
            r = subprocess.run(rig.cmd() + ["/data_persist/blm_host", "bind", "6"], env=env,
                               capture_output=True, text=True, timeout=120)
        out = r.stdout
        (report / f"L1-{case}.log").write_text(out + r.stderr)
        if "dlopen ok" not in out:
            raise Fail(f"L1 {case}: BLM did not load\n{out}{r.stderr[-1500:]}")
        s = slots(out)
        has_shim = "waa" in names
        for h in hooks:
            want = "libwaa-jciaapa.so" if has_shim else None
            # H12: libpatch exports aap_create_session too; preloaded before the shim (not the product
            # order) it binds first and the stock path is used (H12 never runs: fail-safe)
            # H13 (recovery PLAY) likewise: the shim must precede libpatch's key filter (the installer prepends it)
            if h in ("aap_create_session", "aap_send_key_input") and has_shim and "libpatch" in names and \
                    names.index("libpatch") < names.index("waa"):
                want = "libpatch-blmjciaapa.so"
            if has_shim and s[h][0] != want:
                raise Fail(f"L1 {case}: slot {h} bound to {s[h]}, expected the shim")
            if not has_shim and s[h][0] == "libwaa-jciaapa.so":
                raise Fail(f"L1 {case}: shim bound without being preloaded")
        if "PASS-THROUGH ok" not in out or r.returncode:
            raise Fail(f"L1 {case}: idle pass-through mismatch\n{out}")
        # pin OK: H1/H7 substitute their wrappers; without the shim the peer gets the caller's own
        want = "same=0 owner=libwaa-jciaapa.so" if has_shim else "same=1"
        for api in ("CDRP_ConnectedDeviceSignal_enable cb", "eDevMgrRegisterProcess(mask 8) r=1 enabled"):
            if not re.search(rf"^IDENTITY {re.escape(api)} {want}", out, re.M):
                raise Fail(f"L1 {case}: {api} identity, expected {want}\n{out}")
        others = {k: v for k, v in s.items() if k not in hooks}
        boot = None
        if "mx5dr" in names:
            rows = (rig.dp / "mx5-aa-dr/logs/trace.0.jsonl")
            if not rows.exists() or not rows.read_text().strip():
                raise Fail(f"L1 {case}: aa-dr wrote no boot row")
            boot = json.loads(rows.read_text().splitlines()[0])
            key = (boot.get("install"), boot.get("session_hooks"), (boot.get("install_diag") or {}).get("owner"))
            others["aa-dr"] = key
            # FM hold (aa-dr/validation/FM_HOLD_2026-12-12.md): aa-dr rewrites 20 code words of the
            # loaded BLM, with and without the shim, whatever libpatch does to the session slots
            if boot.get("fm_hold") != "applied":
                raise Fail(f"L1 {case}: aa-dr FM hold expected applied, got {boot.get('fm_hold')}")
        if has_shim:
            # the file pins (the IDENTITY rows above) and the recovery's 15 fingerprint words in
            # memory must hold next to aa-dr's in-memory BLM words
            state = (rig.tmp / "waa/state").read_text().split()
            if "pin=ok" not in state or "recover on" not in (rig.tmp / "waa/log").read_text():
                raise Fail(f"L1 {case}: expected pin=ok and recover on, got {state}\n"
                           f"{(rig.tmp / 'waa/log').read_text()}")
        flavour = "+".join(n for n in names if n != "waa")
        if flavour in baseline and baseline[flavour] != others:
            raise Fail(f"L1 {case}: non-shim slots / aa-dr install differ from the run without the shim:\n"
                       f"{baseline[flavour]}\n{others}")
        baseline.setdefault(flavour, others)
        ok("L1", f"{case}: hooks={'shim' if has_shim else 'stock'} "
           f"create={s['aap_create_session'][0]} send={s['aap_send_vehicle_data'][0]}"
           + (" pin=ok recover=on" if has_shim else "")
           + (f" aa-dr install={boot['install']} sessions={boot.get('session_hooks')} fm_hold={boot['fm_hold']}"
              if boot else ""))
    no_blm(args, work, b, shim, report)
    # aa-dr result itself must stay what aa-dr's own probe expects with libpatch
    a = baseline["mx5dr+libpatch"]["aa-dr"]
    if a[0] != "ok" or a[1] != "declined_third_party_interposer":
        raise Fail(f"L1: aa-dr with libpatch expected install=ok, sessions declined, got {a}")


@contextmanager
def _keep(path):
    yield str(path)


def pin_work(args, work, b, shim, report):
    """The first hook runs after dlopen. Count full-library reads in that thread under QEMU."""
    rig = Rig(args, work, "l1-pin-work", b, shim)
    with rig.verifier(case="daemon") as coordinator:
        result = subprocess.run(rig.cmd() + ["/data_persist/blm_host", "bind"], env=guest_env(
            preload(["waa"]), QEMU_STRACE="1"), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, timeout=120)
        record_path = rig.tmp / "waa-receiver-pin/ready"
        inode = record_path.stat().st_ino
        locks = [row.split() for row in Path("/proc/locks").read_text().splitlines()]
        holders = [int(row[4]) for row in locks if row[1:4] == ["FLOCK", "ADVISORY", "WRITE"] and
                   row[5].rsplit(":", 1)[-1] == str(inode)]
        if len(holders) != 1 or Path(f"/proc/{holders[0]}/comm").read_text().strip() != "waa-pin":
            raise Fail("L1 pin-work: verifier comm must distinguish it from the AP guard in resource rows")
        (rig.dp / "pin-daemon/daemon.stop").touch()
        coordinator.wait(timeout=30)
        # The ready record remains in tmpfs. Shutdown must release its lock and the leases.
        import fcntl
        with record_path.open("rb") as record:
            fcntl.flock(record, fcntl.LOCK_SH | fcntl.LOCK_NB)
    (report / "L1-pin-work.log").write_text(result.stdout)
    if result.returncode or "PASS-THROUGH ok" not in result.stdout:
        raise Fail("L1 pin-work: stock call did not return normally")
    reads = hook_library_reads(result.stdout)
    if "same=0 owner=libwaa-jciaapa.so" not in result.stdout or "/proc/locks" not in result.stdout:
        raise Fail("L1 pin-work: verifier or successful activation missing in trace")
    if reads:
        raise Fail(f"L1 pin-work: stock hook opened pinned libraries: {reads}")
    ok("L1", "stock hook library bytes read=0, wired pass-through ok")


def hook_library_reads(out):
    # The guest loader itself reads ELF headers before any of the BLM slots is called.
    trace = out.split("dlopen ok bias=", 1)[1]
    files = {}
    reads = {}
    for line in trace.splitlines():
        opened = re.search(r'(\d+) open(?:at)?\([^"]*"(/jci/aapa/blmjciaapa.so|/usr/lib/libaap_interface.so)".*?= (\d+)', line)
        if opened:
            reads.setdefault(opened[2], 0)
            files[opened[1], opened[3]] = opened[2]
        io = re.search(r'(\d+) (read|close)\((\d+)[,)].*?= (\d+)', line)
        if io and (io[1], io[3]) in files:
            if io[2] == "close":
                del files[io[1], io[3]]
            else:
                reads[files[io[1], io[3]]] += int(io[4])
    return reads


def flip_last_byte(path):
    # The last byte is outside the loaded segments. Size and both mapped pin words stay valid.
    with path.open("r+b") as f:
        f.seek(-1, 2)
        value = f.read(1)[0]
        f.seek(-1, 2)
        f.write(bytes([value ^ 1]))


def coordinator_latched(rig):
    # With BDS present and no HMI bus, the first HMI connection attempt follows
    # observe_idle_shim() in the coordinator. Check the durable result after that pass.
    bds = rig.tmp / "proc/123"
    bds.mkdir(parents=True)
    (bds / "cmdline").write_bytes(b"/jci/bds/bds\0-configFilePath\0/data_persist/waa/BdsConfiguration.xml\0")
    (bds / "stat").write_text("123 (bds) S 1 " + "0 " * 17 + "100 0\n")
    state = rig.dp / "pin-daemon"
    (rig.tmp / "waa-receiver-pin/ready").unlink(missing_ok=True)
    with rig.verifier(case="daemon", WAA_PROC="/tmp/proc") as daemon:
        wait_log(daemon, state / "daemon.log", "hmi_unavailable attempt=1")
        (state / "daemon.stop").touch()
        if daemon.wait(timeout=30):
            raise Fail("latch check: coordinator did not stop cleanly")
    # Owner 2026-12-05: a failed pin stops offers for this boot only; the
    # daemon's log row is the evidence, never a file that refuses later boots.
    if (state / "disable-next-start").exists():
        raise Fail("latch check: a cross-boot disable-next-start was written")
    return "offers_stopped reason=pin-failed" in (state / "daemon.log").read_text()


def pin_failures(args, work, b, shim, report):
    """An unavailable verifier defers to the full hashes. A known mismatch stays inert."""
    fallback = {"missing": "no verifier record", "bad-fallback": "no verifier record",
                "pending": "no verifier record", "killed": "no verifier record",
                "dead": "invalid verifier record", "stale": "stale verifier record",
                "writable": "libaap_interface.so lease unavailable", "breaking": "verifier lease lost",
                "invalid": "invalid verifier record", "read-error": "verifier file unavailable"}
    mismatch = {"changed": "libaap_interface.so sha256 mismatch", "bad-fallback": "libaap_interface.so sha256 mismatch",
                "mapping": "mapped inode changed", "swapped": "verified file changed", "written": "verified file changed"}
    for case in sorted(fallback.keys() | mismatch.keys()):
        rig = Rig(args, work, "l1-pin-" + case, b, shim)
        iface = rig.root / "libaap_interface.so"
        src = args.stock / "usr/lib/libaap_interface.so"
        shutil.copyfile(src, iface)
        binds = [(iface, "/usr/lib/libaap_interface.so")]
        if case in ("changed", "bad-fallback"):
            flip_last_byte(iface)
        with ExitStack() as stack:
            if case == "invalid":
                record = rig.tmp / "waa-receiver-pin/ready"
                record.parent.mkdir(mode=0o700)
                record.write_bytes(b"incomplete")
                record.chmod(0o600)
            elif case not in ("missing", "bad-fallback"):
                if case == "writable":
                    stack.enter_context(iface.open("r+b"))
                check_binds = list(binds)
                if case == "mapping":
                    for name in ("pin-good", "pin-live"):
                        directory = rig.tmp / name
                        directory.mkdir()
                        shutil.copyfile(args.stock / "jci/aapa/blmjciaapa.so", directory / "blmjciaapa.so")
                    check_binds.append((rig.tmp / "pin-good", "/jci/aapa"))
                    binds.append((rig.tmp / "pin-live", "/jci/aapa"))
                if case == "stale":
                    previous = rig.root / "old-boot"
                    previous.write_text("00000000-0000-4000-8000-000000000001\n")
                    check_binds.append((previous, "/proc/sys/kernel/random/boot_id"))
                verifier = stack.enter_context(rig.verifier(check_binds, case))
                if case == "breaking":
                    # Keep the record locked while the kernel revokes just the source lease.
                    os.killpg(verifier.pid, signal.SIGSTOP)
                    try:
                        fd = os.open(iface, os.O_WRONLY | os.O_NONBLOCK)
                    except BlockingIOError:
                        pass
                    else:
                        os.close(fd)
                        raise Fail("L1 breaking: write-open did not find the outstanding lease")
            if case == "swapped":
                replacement = rig.root / "replacement"
                shutil.copy2(src, replacement)  # even identical replacement bytes have a new inode
                replacement.replace(iface)
            if case == "written":
                flip_last_byte(iface)
                # The write broke the lease. Let the verifier's PRoot finish removing
                # its bind placeholders before another PRoot starts the guest loader.
                verifier.wait(timeout=15)
            mode = "bind-restored" if case == "mapping" else "bind"
            r = subprocess.run(rig.cmd(binds) + ["/data_persist/blm_host", mode, "1"],
                               env=guest_env(preload(["waa"]), QEMU_STRACE="1"), stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, text=True, timeout=30)
            out = r.stdout
            (report / f"L1-pin-{case}.log").write_text(out)
        if r.returncode or "PASS-THROUGH ok" not in out:
            raise Fail(f"L1 {case}: wired pass-through mismatch, guest rc={r.returncode}")
        failed = case in mismatch
        pin = "failed" if failed else "ok"
        state = dict(kv.split("=", 1) for kv in (rig.tmp / "waa/state").read_text().split())
        reads = hook_library_reads(out)
        log = (rig.tmp / "waa/log").read_text()
        latched = coordinator_latched(rig)
        if state["pin"] != pin or latched != failed:
            raise Fail(f"L1 {case}: expected pin={pin}, got pin={state['pin']}, "
                       f"shim read {sum(reads.values())} bytes, latch={latched}")
        if (rig.tmp / "waa/ctl").is_fifo() == failed:
            raise Fail(f"L1 {case}: wrong control FIFO state")
        identity = "same=1" if failed else "same=0 owner=libwaa-jciaapa.so"
        for api in ("CDRP_ConnectedDeviceSignal_enable cb", "eDevMgrRegisterProcess(mask 8) r=1 enabled"):
            if f"IDENTITY {api} {identity}" not in out:
                raise Fail(f"L1 {case}: expected {api} {identity}")
        expected_reads = {}
        if case in fallback:
            for path in ("/jci/aapa/blmjciaapa.so", "/usr/lib/libaap_interface.so"):
                expected_reads[path] = (args.stock / path[1:]).stat().st_size
        if reads != expected_reads:
            raise Fail(f"L1 {case}: stock hook read {reads}, expected {expected_reads}")
        via = "self" if case in fallback else "daemon"
        prefix = f"pin failed ({mismatch[case]};" if failed else "pinned blm "
        rows = [line for line in log.splitlines() if prefix in line]
        timing = re.search(rf"verifier={via} .*?hashing (\d+) ms, stock_wait_ms=(\d+)", rows[0]) if len(rows) == 1 else None
        if not timing:
            raise Fail(f"L1 {case}: missing pin decision or {via} timings: {log}")
        if case in fallback and f"fallback={fallback[case]}," not in rows[0]:
            raise Fail(f"L1 {case}: missing fallback reason: {rows[0]}")
        ok("L1", f"{case}: pin={pin} verifier={via} bytes={sum(reads.values())} latch={int(latched)} "
           f"hashing {timing[1]} ms, stock_wait_ms={timing[2]}")


def no_blm(args, work, b, shim, report):
    """A process that never loads the BLM (the preload is inherited by children): no side effects."""
    rig = Rig(args, work, "l1-no-blm", b, shim)
    r = subprocess.run(rig.cmd() + ["/bin/true"], env=guest_env(preload(["waa"])), capture_output=True,
                       text=True, timeout=60)
    if r.returncode or (rig.tmp / "waa").exists():
        raise Fail(f"L1 no-blm: the shim acted in a process without the BLM: rc={r.returncode} "
                   f"{list(rig.tmp.iterdir())}")
    ok("L1", "no-blm: preloaded into /bin/true -> no directory, FIFO, log or thread")




def run_levels(args, levels, mutation=0, keep=None):
    EVIDENCE.clear()
    with (tempfile.TemporaryDirectory(prefix="waa-blm-") if not keep else _keep(keep)) as name:
        work = Path(name)
        report = (args.output / (f"mutation-{mutation}" if mutation else "")) if args.output else work / "report"
        report.mkdir(parents=True, exist_ok=True)
        b, shim = build(args, work, mutation)  # a build failure is an error, never a caught mutation
        try:
            if "L0" in levels:
                level0(args, work, work / "shim-src", report)
            if "L1" in levels:
                if not mutation:
                    check_product(args, shim)
                level1(args, work, b, shim, report)
            if any(l in levels for l in ("L2", "L3", "L4", "L5", "L6")):
                from chain import run_chain
                run_chain(args, work, b, shim, report, levels, Rig, preload, guest_env, Fail, ok)
        except Fail as e:
            print(f"FAIL {e}", flush=True)
            return 1
        except (OSError, ValueError, EOFError, RuntimeError, subprocess.SubprocessError) as e:
            import traceback
            traceback.print_exc()
            print(f"FAIL {type(e).__name__}: {e}", flush=True)
            return 1
    missing = [l for l in levels if not EVIDENCE.get(l)]
    if missing:
        print(f"FAIL requested levels produced no evidence: {missing}", flush=True)
        return 1
    return 0


def main():
    p = argparse.ArgumentParser()
    for n in ("stock", "qemu", "proot", "cross", "libpatch", "mx5dr"):
        p.add_argument("--" + n, required=True)
    p.add_argument("--levels", default="L0,L1,L2,L3,L4,L5")
    p.add_argument("--output", type=Path)
    p.add_argument("--keep", type=Path, help="use this new directory as the work directory and keep it")
    p.add_argument("--mutations", action="store_true", help="run the negative controls; each must fail")
    args = p.parse_args()
    args.stock = Path(args.stock).resolve()
    levels = [l for l in args.levels.split(",") if l]
    bad = [l for l in levels if l not in LEVELS]
    if bad or not levels:
        print(f"FAIL unknown levels {bad}; known: {','.join(LEVELS)}", flush=True)
        return 2
    if args.keep:
        args.keep.mkdir(parents=True)
    if args.mutations:
        only = [x for x in os.environ.get("WAA_ONLY_MUTATIONS", "").split(",") if x]  # debugging aid
        from chain import l5_selftest, race_selftest, teardown_selftest, RACES
        failures = 0
        for name, fn in {**l5_selftest(), **race_selftest(), **teardown_selftest()}.items():
            print(f"{'CAUGHT' if fn else 'MISSED'} checker {name}", flush=True)
            failures += not fn
        if not only or "hang" in only:
            n = len(RACES)
            os.environ["WAA_NEG_HANG"] = "1"
            rc = run_levels(args, ["L2"], 0)
            del os.environ["WAA_NEG_HANG"]
            caught = rc and len(RACES) == n
            print(f"{'CAUGHT' if caught else 'MISSED'} control genuine 40 s worker hang (mutex, not the stock race) "
                  "fails the gate without a deadline extension", flush=True)
            failures += not caught
        from mutations.mutations import MUTATIONS, Stale, apply
        for m, (what, lv, _) in MUTATIONS.items():
            if only and str(m) not in only:
                continue
            if lv == ["joined"]:  # a control of the joined gate (waa/tests/e2e --negative-controls)
                print(f"JOINED mutation {m}: {what} (run by waa/tests/e2e/run.sh --negative-controls)", flush=True)
                continue
            try:
                apply((SHIM / "waa_shim.c").read_text(), m)
            except Stale as e:
                print(f"STALE {e}", flush=True)
                failures += 1
                continue
            rc = run_levels(args, lv, m)
            print(f"{'CAUGHT' if rc else 'MISSED'} mutation {m} ({','.join(lv)}): {what}", flush=True)
            failures += not rc
        print("PASS all negative controls caught" if not failures else f"FAIL {failures} negative controls missed",
              flush=True)
        return 1 if failures else 0
    # adv1 A9: the stock profile, then the same chains in the owner's car configuration (product chain, L2/L3)
    profiles = [p for p in os.environ.get("WAA_PROFILES", "stock,car").split(",") if p]
    rc = run_levels(args, levels, 0, args.keep) if "stock" in profiles else 0
    stock_evidence = ", ".join(f"{l}x{EVIDENCE.get(l, 0)}" for l in levels) if "stock" in profiles else "stock profile not run"
    car_levels = [l for l in levels if l in ("L2", "L3")]
    if "car" in profiles and car_levels:
        import gateprofile
        if gateprofile.missing():
            print(f"FAIL car profile inputs missing in WAA_CAR_PROFILE={os.environ.get('WAA_CAR_PROFILE', '')}: "
                  f"{gateprofile.missing()} (set WAA_PROFILES=stock to run the stock profile only)", flush=True)
            rc = 1
        else:
            print("== profile car: libpatch-aap_service.so in aap_service, the car's libpatch.conf (GAL 1.6), "
                  "oem-aa-mod attribute XMLs, Gearhead 17.9 phone model", flush=True)
            os.environ["WAA_PROFILE"] = "car"
            rc_car = run_levels(args, car_levels, 0)
            os.environ["WAA_PROFILE"] = "stock"
            if not rc_car:
                print("PASS car profile: " + ", ".join(f"{l}x{EVIDENCE[l]}" for l in car_levels), flush=True)
            rc = rc or rc_car
    from chain import RACES, teardown_summary
    print(f"stock-dbus-reply-race observed={len(RACES)} (worker stalled 25 s, recovered)", flush=True)
    print(teardown_summary(), flush=True)
    if not rc:
        print("PASS all requested levels: " + stock_evidence, flush=True)
    return rc


if __name__ == "__main__":
    def terminate(signum, _frame):
        raise SystemExit(128 + signum)
    signal.signal(signal.SIGTERM, terminate)
    sys.exit(main())
