"""The daemon's self-test re-run with the REAL payload script under the stock BusyBox ash.

Runs the ARM stream fixture under qemu + proot with the host /tmp, /dev and /proc bound into the
stock rootfs. The rootfs is never written. Usage:
    selftest_live.py <qemu> <proot> <stock-rootfs> <arm-stream-fixture> [old-stream-fixture]

The optional last argument is an ARM fixture built from the previous stream.c: it must FAIL this
case (the old parent killed the passing child when its pass line became readable)."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
WAA = HERE.parents[1]


def run(exe, qemu, proot, stock, root, boot_ms="0"):
    payload = root / "payload/waa"
    payload.mkdir(parents=True, mode=0o700)
    for name in ("aac-selftest.sh", "aac-selftest.aac"):
        shutil.copy2(WAA / "aacfix" / name, payload / name)
    # build_id() in the daemon hashes /proc/self/exe: here that is the ARM stream fixture.
    build = hashlib.sha256(exe.read_bytes()).hexdigest()[:12]
    (payload / "aac-selftest").write_text(f"pass ms=99 bytes=99 build=stale\n")
    (payload / "aac-selftest").chmod(0o600)
    (payload / "stream-mode").write_text("aac\n")
    (payload / "stream-mode").chmod(0o600)
    state = root / "state"
    state.mkdir(mode=0o700)
    env = {"PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "LC_ALL": "C",
           "WAA_STATE": "/tmp/state", "WAA_PAYLOAD_DIR": "/tmp/payload/waa",
           "WAA_SELFTEST": "/tmp/payload/waa/aac-selftest",
           "WAA_STREAM_MODE": "/tmp/payload/waa/stream-mode",
           "WAA_AAC_DIR": "/tmp/payload/waa-aac", "WAA_SELFTEST_BOOT_MS": boot_ms,
           "WAA_BOOT_ID": "selftest-live", "WAA_AAP_PID": "4242"}
    (payload.parent / "waa-aac").mkdir(exist_ok=True)
    # proot only sees /tmp and /dev from the host: copy the ARM fixture into the bound tree.
    guest_exe = root / "stream_fixture"
    shutil.copy2(exe, guest_exe)
    guest_exe.chmod(0o700)
    command = [proot, "-r", str(stock), "-w", "/tmp", "-b", f"{root}:/tmp", "-b", "/dev", "-b", "/proc",
               "-q", qemu, "/tmp/stream_fixture", "selftest-live"]
    r = subprocess.run(command, env=env, capture_output=True, text=True, timeout=300, start_new_session=True)
    out = r.stdout + r.stderr
    marker = (payload / "aac-selftest").read_text()
    rows = (state / "daemon.log").read_text(errors="replace") if (state / "daemon.log").exists() else ""
    return r, out, marker, rows, build


def main():
    qemu, proot, stock, exe = (Path(x) for x in sys.argv[1:5])
    old = Path(sys.argv[5]) if len(sys.argv) > 5 else None
    with tempfile.TemporaryDirectory(prefix="waa-selftest-live-") as tmp:
        root = Path(tmp)
        r, out, marker, rows, build = run(exe, qemu, proot, stock, root)
        lines = [x for x in rows.splitlines() if "stream_selftest" in x]
        ok = (r.returncode == 0 and marker.startswith("pass ms=") and
              f"build={build}" in marker and any("stream_selftest_result pass why=-" in x for x in lines))
        print(out.strip())
        print("\n".join(lines))
        print(f"marker={marker.strip()} rc={r.returncode} build={build}")
        if not ok:
            print("FAIL: the real-script self-test gate did not pass (Codex A06)", file=sys.stderr)
            return 1
        if old:
            with tempfile.TemporaryDirectory(prefix="waa-selftest-old-") as oldtmp:
                oroot = Path(oldtmp)
                # the old code has no WAA_SELFTEST_BOOT_MS=0 convention: give it a finished boot age
                ro, oo, mo, ro_rows, _ = run(old, qemu, proot, stock, oroot, boot_ms="60000")
                old_ok = ro.returncode == 0 and mo.startswith("pass ms=")
                print(f"old code: rc={ro.returncode}, marker={mo.strip()}")
                if old_ok:
                    print("FAIL: the old code was expected to kill the passing child", file=sys.stderr)
                    return 1
        print("ok the real self-test passes under the stock ash; the daemon waits for its own exit")
        return 0


if __name__ == "__main__":
    sys.exit(main())
