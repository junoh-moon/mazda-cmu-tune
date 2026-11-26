"""Faults in the actual stock launcher and selector under qemu-user BusyBox.

radio_pick_test.sh supplies its armed filesystem and car applets. Kernel endpoint
evidence is in radio_fixture.sh, radio_vm_test.py and the initstate test there.
Only the endpoint, clock and faulting command change. Every run gets its own
filesystem and process group. --history runs the same invariants against an
earlier recipe/selector pair from Git (developer reproduction, not a gate input).
"""
import argparse
import concurrent.futures
import fcntl
import os
from pathlib import Path
import re
import runpy
import shutil
import signal
import subprocess
import tempfile
import time

REPO = Path(__file__).resolve().parents[1]
IMAGE = Path("ti-connectivity/wl128x-fw-4-sr.bin")
MODULE = "sys/module/wl12xx"
MODES = ("stall", "release", "kill-selector", "kill-helper", "kill-child",
         "fail", "full-tmp", "failed-revocation")

# The current stage consists of checking a pinned image in place. Older versions
# also copied it, bound it, verified the bind and detached on error.
# Identify the actual operands, including the record fed to md5sum on stdin.
WRAPPER = r'''#!/bin/sh
name=${0##*/}
point=
case "$name:$1" in
    cat:*/boot_id) point=boot-id;;
    head:-n) point=read-record-body;;
    cut:-c1-32) point="${FAULT_HASH_FIELD:?unclassified digest pipeline}";;
    wc:-c) point=request-length;;
    awk:*stock*) point=stock-image-pin;;
    awk:-v) case "$2" in path=*) point=check-mount;; n=*) point=lookup-pin;; esac;;
    ls:-A) point=check-updates;;
    readlink:*/3.0.35) point=check-version-link;;
    rm:-f) case "$2" in */state.new) point=clear-record-temp;; esac;;
    printf:cmutune-radio*) point=record-write;;
    printf:sum=*) point=record-checksum-write;;
    printf:%s*) case "$*" in *"radio_pick driver="*) point=result-row;; esac;;
    md5sum:*/wl12xx.ko) point=stock-hash;;
    md5sum:*/wl12xx-diag.ko) point=diag-hash;;
    md5sum:*/lib/firmware/ti-connectivity/*bin) point=stock-image-hash;;
    md5sum:*/updates/*bin) point=bound-hash;;
    md5sum:*/wl128x-fw-4-sr.bin*) point=stage-hash;;
    md5sum:) case "$(/usr/bin/readlink /proc/$$/fd/0)" in
        */state.new*) point=record-checksum;; pipe:*) point=record-read-hash;; esac;;
    fsync:*/state.new*) point=record-fsync;;
    fsync:*) if [ -e "$CMUTUNE_ROOT/data_persist/cmu-tune/radio/initializing" ]; then point=admission-fsync; else point=directory-fsync; fi;;
    mv:-f) case "$2" in */state.new*) point=record-rename;; */initializing) point=finish-rename;; *cmutune-radio.new) point=result-rename;; esac;;
    cp:*/fw-*) point=stage-copy;;
    mount:-o) point=mount;;
    umount:-l) point=unbind;;
    insmod:*/wl12xx-diag.ko) point=insmod;;
    echo:radio_pick*) point=result-row;;
esac
if [ -e "$CASE_DIR/correcting" ]; then
    case "$point" in
        clear-record-temp|record-*|checksum-field|admission-fsync) point=correction-$point;;
    esac
fi
[ "${FAULT_WORKER:-}" = 1 ] || point=
real=$CAR_TOOLS/$name
if [ ! -x "$real" ]; then real=$FAULT_BB; set -- "$name" "$@"; fi
full_output() {
    [ -e "$CASE_DIR/full" ] || return 1
    case "$name" in
        ln) return 0;;
        echo|printf)
            case "$(/usr/bin/readlink /proc/$$/fd/1)" in
                "$CMUTUNE_ROOT"/tmp/*|"$CMUTUNE_ROOT"/var/run/*) return 0;; esac;;
    esac
    return 1
}
if [ -z "$point" ]; then
    if full_output; then printf x > /dev/full; exit $?; fi
    exec "$real" "$@"
fi
hit=0
trap 'if [ "$hit" = 1 ]; then : > "$CASE_DIR/returned"; fi' EXIT
at() {
    printf '%s\n' "$point/$1" >> "$CASE_DIR/events"
    [ "$point/$1" = "$FAULT_POINT" ] || return 0
    hit=1
    echo "$$" > "$CASE_DIR/endpoint"
    : > "$CASE_DIR/hit"
    case "$FAULT_MODE" in
        fail) return 77;;
        full-tmp) : > "$CASE_DIR/full"; return 0;;
        kill-helper) /bin/kill -KILL "$$";;
        kill-selector) /bin/kill -KILL "$(/bin/cat "$CASE_DIR/selector")";;
        kill-child) /bin/kill -KILL "$(/bin/cat "$CASE_DIR/child")";;
        failed-revocation) : > "$CASE_DIR/no-revoke"; /bin/kill -KILL "$(/bin/cat "$CASE_DIR/selector")";;
    esac
    # The endpoint already holds its operands. On release it may finish even if
    # its caller was killed. SIGSTOP is intentionally not sent to the parent.
    while [ ! -e "$CASE_DIR/release" ]; do /bin/sleep .03; done
}
at before || exit $?
if full_output; then printf x > /dev/full; rc=$?; else "$real" "$@"; rc=$?; fi
if [ "$point" = insmod ] && [ "$CASE_SCENARIO" = insert-failed ]; then : > "$CASE_DIR/correcting"; fi
at after || exit $?
exit "$rc"
'''

def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(data)
    path.chmod(0o755)

def read(path):
    try:
        return path.read_text().strip()
    except FileNotFoundError:
        return ""

def snapshot(root):
    fw = root / "lib/firmware"
    image = next((read(fw / d / IMAGE) for d in ("updates/3.0.35", "updates", "3.0.35", "")
                  if (fw / d / IMAGE).is_file()), "absent")
    lock = root / "tmp/.mx5dr-mount.lock"
    with lock.open("a+") as fd:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            free = True
        except BlockingIOError:
            free = False
    partials = [str(p.relative_to(root)) for folder in ("tmp", "var/run")
                for p in (root / folder).rglob("*") if p.is_file() and
                (p.name.endswith((".new", ".bin")) or p.name in ("pending", "proposal"))]
    radio = root / "data_persist/cmu-tune/radio"
    for tree in (radio / "images", radio / "fw-psi", radio / "fw-tim"):
        partials.extend(str(p.relative_to(root)) for p in tree.rglob("*")
                        if p.is_file() and p.name.endswith((".new", ".tmp")))
    return dict(image=image, state=read(root / MODULE / "initstate"),
                driver=read(root / "module-choice"), lock=free, partial=partials,
                mounted=bool(read(root / "proc/mounts")), stock_image=read(root / "stock-image"), row=read(root / "tmp/cmutune-radio"),
                ready=(root / "var/run/start_wifi_ready").exists(), trace=read(root / "trace"))

def run_case(args, sources, point, mode, clock="jump", init="absent", scenario="accepted"):
    recipe, selector = sources
    with tempfile.TemporaryDirectory(prefix="radio-fault-") as tmp:
        case = Path(tmp)
        root = case / "root"
        shutil.copytree(args.root, root, symlinks=True)
        d = root / "data_persist/cmu-tune/radio"
        # copytree copies contents; reproduce INSTALL's hard links in the clone.
        for row in (d / "fw.pins").read_text().splitlines():
            label, digest = row.split()
            if label in ("psi", "tim"):
                pinned = d / "images" / digest / IMAGE
                pinned.parent.mkdir(parents=True, exist_ok=True)
                pinned.unlink(missing_ok=True)
                os.link(d / f"fw-{label}" / IMAGE, pinned)
        (d / "want").write_text("fw=tim gen=1 seq=1\n")
        if scenario == "insert-failed":
            (root / "fail-wl12xx-diag.ko").touch()
        # An old package stored flat images; only historical runs need them.
        if args.history:
            shutil.copy(d / "fw-tim" / IMAGE, d / "fw-tim.bin")
        version = root / "lib/firmware/3.0.35"
        if version.is_symlink():
            version.unlink()
            version.symlink_to(root / "var/run/cmutune-radio-fw/active")
        mock = case / "tools"
        mock.mkdir()
        for cmd in ("printf", "echo", "md5sum", "fsync", "cp", "mount", "umount", "mv", "insmod", "ln", "rm", "wc", "awk", "ls", "cat", "head", "cut", "readlink"):
            write(mock / cmd, WRAPPER)
        # Block the old revocation calls without changing the status of normal rm/mv.
        for cmd in ("rm", "mv"):
            code = (mock / cmd).read_text() if (mock / cmd).exists() else '#!/bin/sh\nexec "$CAR_TOOLS/rm" "$@"\n'
            guard = '''if [ -e "$CASE_DIR/no-revoke" ]; then
    case " $* " in *cmutune-radio-fw/ti-connectivity\\ *|*cmutune-radio-fw/proposal\\ *|*cmutune-radio-fw/active\\ *) exit 1;; esac
fi\n'''
            write(mock / cmd, code.replace("#!/bin/sh\n", "#!/bin/sh\n" + guard, 1))
        # Builtins need the same interposition as applets; keep their actual
        # redirections in ash (including ENOSPC after a successful open).
        header = ('echo $$ > "$CASE_DIR/selector"\nexport FAULT_WORKER=1\n'
                  'printf() { "$FAULT_TOOLS/printf" "$@"; }\n'
                  'echo() { "$FAULT_TOOLS/echo" "$@"; }\n')
        # cut sees only stdin. Keep the pipeline and its failure semantics;
        # label each distinct digest (the old recipes use the same pipelines).
        labels = (('head -n', 'record-field'), ('md5sum < "$jt"', 'checksum-field'),
                  ('"$MODULE"', 'stock-field'), ('"$CAND"', 'diag-field'),
                  ('"$image"', 'stage-field'))
        source_lines = []
        for line in selector.splitlines(keepends=True):
            if ' | cut -c1-32' in line:
                label = next((name for signature, name in labels if signature in line), 'other-field')
                line = line.replace(' | cut -c1-32', f' | FAULT_HASH_FIELD={label} cut -c1-32')
            source_lines.append(line)
        selector = ''.join(source_lines)
        write(d / "pick.body", selector.replace("#!/bin/sh\n", "#!/bin/sh\n" + header, 1))
        write(d / "pick", f'#!/bin/sh\nexec "{args.shell}" "{d}/pick.body" "$@"\n')
        stock = (Path(os.environ["MX5DR_STOCK_ROOT"]) / "jci/scripts/start_wifi.sh").read_text()
        launcher = stock.replace(recipe["WIFI_OLD"], recipe["WIFI_NEW"])
        # Absolute stock paths only, never the selector's already-rooted variables.
        launcher = re.sub(r'(?<![a-zA-Z0-9_$/])/(data_persist|sys/module|lib/modules|lib/firmware|var/run|tmp|proc/sys)(?=/)',
                          lambda m: str(root) + m[0], launcher)
        launcher = launcher.replace("/usr/bin/timeout", str(args.tools / "timeout"))
        if "radio_pid=$!" in launcher:
            launcher = launcher.replace("radio_pid=$!", 'radio_pid=$!\n        echo "$radio_pid" > "$CASE_DIR/child"')
        if clock == "jump":
            launcher = launcher.replace("/proc/uptime", str(case / "uptime"))
        (case / "uptime").write_text("100.00 0\n")
        # Exclude the stock prerequisites and stock's own insertion time.
        watch = '''insmod() {
    case "$1" in
        */mac80211.ko) command insmod "$@"; status=$?
            /bin/date +%s%N > "$CASE_DIR/start-ns"; return "$status";;
        */wl12xx.ko|*/wl12xx_sdio.ko)
            [ -s "$CASE_DIR/decision-ns" ] || /bin/date +%s%N > "$CASE_DIR/decision-ns";;
    esac
    command insmod "$@"
}
'''
        if not args.history and mode in ("stall", "release"):
            # In Linux D state, SIGKILL succeeds but the PID stays alive until
            # the syscall can return. Delay actual signal delivery, so a
            # mistaken wait() in the original shell also hangs in this test.
            watch += """kill() {
    if [ "$1" = -KILL ] && [ -e "$CASE_DIR/hit" ]; then
        echo "$2" > "$CASE_DIR/pending-kill"; return 0
    fi
    command kill "$@"
}
"""
        watch += 'printf() { "$FAULT_TOOLS/printf" "$@"; }\n'
        launcher = launcher.replace("#!/bin/sh\n", "#!/bin/sh\n" + watch, 1)
        write(case / "start", launcher)
        # The car's init may hold the module name before returning from insmod.
        # For these cases put the barrier inside the modeled syscall.
        if init != "absent":
            ins = (mock / "insmod").read_text()
            marker = 'at before || exit $?'
            ins = ins.replace(marker, '''if [ "$point" = insmod ]; then
    dir="$CMUTUNE_ROOT/sys/module/wl12xx"
    /bin/mkdir "$dir" || exit 1
    echo coming > "$dir/initstate"
    # The name belongs to the kernel. Killing a userspace caller cannot
    # cancel this transition. Release it independently of the caller's pid.
    (
        while [ ! -e "$CASE_DIR/release" ]; do /bin/sleep .03; done
        case "$INIT" in
            live) echo live > "$dir/initstate"; echo wl12xx-diag.ko > "$CMUTUNE_ROOT/module-choice";;
            fail) /bin/rm -rf "$dir";;
        esac
        : > "$CASE_DIR/init-finished"
    ) </dev/null >/dev/null 2>&1 &
    at before || exit $?
    while [ ! -e "$CASE_DIR/init-finished" ]; do /bin/sleep .03; done
    exit 1
fi\n''' + marker)
            write(mock / "insmod", ins)
        env = dict(os.environ, PATH=f"{mock}:{args.tools}:{os.environ['PATH']}",
                   CMUTUNE_ROOT=str(root), CMUTUNE_PATH=f"{mock}:{args.tools}", CASE_DIR=tmp,
                   FAULT_POINT=point, FAULT_MODE=mode, FAULT_TOOLS=str(mock), INIT=init, CASE_SCENARIO=scenario,
                   FAULT_BB=str(args.bb), CAR_TOOLS=str(args.tools))
        # Historical timeout, before there was a launcher-child pid assignment.
        if args.history:
            env["CMUTUNE_RADIO_CUT"] = "7" if mode == "old-cut" else ""
            if mode == "old-cut":
                (root / "fail-umount").touch()
        with (case / "out").open("w") as log:
            start = time.monotonic()
            proc = subprocess.Popen([str(args.shell), str(case / "start")], stdout=log, stderr=log,
                                    env=env, start_new_session=True)
            try:
                hit_at = None
                while proc.poll() is None:
                    if (case / "hit").exists() and hit_at is None:
                        hit_at = time.monotonic()
                        if init != "absent" or mode not in ("fail", "kill-helper", "full-tmp"):
                            # Rename, so read never observes a truncated clock.
                            (case / "tick").write_text("119.00 0\n")
                            (case / "tick").replace(case / "uptime")
                    if time.monotonic() - start > 22.0:
                        raise AssertionError(f"R1: no decision in 22 s; last events={read(case / 'events').splitlines()[-4:]}")
                    time.sleep(.015)
                end = int(read(case / "decision-ns") or time.time_ns())
                delay = (end - int(read(case / "start-ns"))) / 1e9
                assert 0 <= delay <= 18, f"R1: decision took {delay:.3f} s"
                before = snapshot(root)
                if not args.history and not point:
                    control = ("wl12xx-diag.ko", "image-tim") if scenario == "accepted" else ("wl12xx.ko", "image-stock")
                    assert (before["driver"], before["image"]) == control, ("control", scenario, before)
                if point and mode in ("stall", "release", "failed-revocation", "kill-selector", "kill-child", "full-tmp"):
                    assert before["image"] == "image-stock", ("R2: abandoned request published", before)
                replace_install = (point, mode) == ("record-rename/before", "kill-selector")
                if replace_install:
                    # REMOVE and REINSTALL acquired the lock. A late rename must
                    # still address the old directory inode, even at the same path.
                    shutil.rmtree(d)
                    d.mkdir()
                    (d / "state.new").write_text("new install")
                if not args.history and clock == "real":
                    assert hit_at is not None, "real-time barrier was not reached"
                    # The decision timestamp above is already fixed. Keep
                    # the actual blocked PID past the entire 18 s bound.
                    time.sleep(max(0, hit_at + 19.25 - time.monotonic()))
                if not args.history and mode in ("stall", "release"):
                    pending = read(case / "pending-kill")
                    assert pending and pending == read(case / "child"), "no pending SIGKILL at fallback"
                    os.kill(int(pending), signal.SIGKILL)
                if mode == "stall" and (case / "endpoint").exists():
                    # This syscall never succeeds in this boot. The release case
                    # below instead lets the original operation complete.
                    os.kill(int(read(case / "endpoint")), signal.SIGKILL)
                (case / "release").touch()
                if (case / "hit").exists():
                    if mode not in ("stall", "kill-helper"):
                        until = time.monotonic() + 5
                        while not (case / "returned").exists() and time.monotonic() < until:
                            time.sleep(.02)
                        assert (case / "returned").exists(), "faulting endpoint never returned after release"
                    time.sleep(2.05)
                after = snapshot(root)
                if init != "absent":
                    assert before["state"] == "coming", ("name not held at the decision", before)
                    assert after["state"] == {"coming": "coming", "fail": "", "live": "live"}[init], ("late init", after)
                    if init == "live":
                        assert after["driver"] == "wl12xx-diag.ko", ("late driver", after)
                if args.history == "c13c37bb":
                    assert before["stock_image"] == "image-stock", f"failed detach: stock insmod read {before['stock_image']}"
                if args.history == "60c075c5":
                    assert after["image"] == "image-stock", f"surviving mount: helper read {after['image']} after release"
                if args.history == "36cd2a12":
                    assert not before["ready"], "initializing driver marked ready before its init failed"
                if replace_install:
                    assert read(d / "state.new") == "new install" and not (d / "initializing").exists(), "R4: stale admission rename hit REINSTALL"
                if point and not (case / "hit").exists():
                    raise AssertionError(f"fault point never reached; events={read(case / 'events')}")
                for view in (before, after):
                    live = view["state"] == "live"
                    diag = view["driver"] == "wl12xx-diag.ko"
                    admitted = "driver=diag reason=armed " in view["row"] and "fw=tim" in view["row"]
                    assert view["image"] == ("image-tim" if admitted else "image-stock"), ("R2", view)
                    if view["stock_image"]:
                        assert view["stock_image"] == "image-stock", ("R2 at literal stock insmod", view)
                    if before["ready"]:
                        assert live and view["driver"] in ("wl12xx.ko", "wl12xx-diag.ko"), ("R3", view)
                        assert "ifconfig wlan0 up" in view["trace"], ("continuation", view)
                        assert read(root / "sdio-state") == "live" and read(root / "sdio-image") == view["image"], ("SDIO handoff", view)
                        assert read(root / "sdio-row") == view["row"], ("SDIO saw a different verdict", view)
                        if admitted:
                            assert diag, ("stock with challenger", view)
                    else:
                        assert init != "absent" and not view["ready"] and "wl12xx_sdio.ko" not in view["trace"], ("R3", view)
                        assert "fw=unknown" in view["row"] or (mode == "full-tmp" and not view["row"]), ("ambiguous outcome", view)
                        assert (d / "initializing").is_file(), ("R3: next boot could retry a stuck init", view)
                    assert view["lock"] and not view["partial"] and not view["mounted"], ("R4", view)
                assert before["image"] == after["image"] and before["row"] == after["row"], ("late publisher", before, after)
                return delay, set(read(case / "events").splitlines())
            finally:
                (case / "release").touch()
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                proc.wait()

def main():
    parser = argparse.ArgumentParser()
    for name in ("root", "shell", "tools", "bb"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--history", choices=["c13c37bb", "60c075c5", "35710ceb", "36cd2a12"])
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) if args.history else REPO
        if args.history:
            for name in ("car/radio-pick", "patches/radio_select.py"):
                write(source / name, subprocess.check_output(["git", "show", f"{args.history}:{name}"], text=True))
        sources = runpy.run_path(str(source / "patches/radio_select.py")), (source / "car/radio-pick").read_text()
        if args.history:
            cases = {"c13c37bb": [("", "old-cut", "real", "absent")],
                     "60c075c5": [("mount/before", "kill-selector", "real", "absent")],
                     "35710ceb": [("record-fsync/before", "release", "real", "absent")],
                     "36cd2a12": [("insmod/before", "release", "jump", "fail")]}[args.history]
        else:
            _, events = run_case(args, sources, "", "none")
            steps = {"stock-hash", "diag-hash", "record-read-hash", "stage-hash", "record-write",
                     "record-checksum", "record-checksum-write", "record-fsync", "record-rename",
                     "boot-id", "read-record-body", "record-field", "checksum-field", "stock-field",
                     "diag-field", "stage-field", "request-length", "check-mount", "lookup-pin",
                     "check-updates", "check-version-link", "clear-record-temp", "admission-fsync", "finish-rename", "directory-fsync", "insmod", "result-row"}
            expected = {f"{step}/{side}" for step in steps for side in ("before", "after")}
            if events != expected:
                raise SystemExit(f"FAIL boundary inventory missing={expected-events} extra={events-expected}")
            cases = [(event, mode, "jump", "absent") for event in sorted(events) for mode in MODES]
            # A rejected insmod takes a different branch: it debits the
            # attempted driver, corrects the undelivered image and verifies
            # the base bytes for the stock verdict. Exercise those actual
            # boundaries independently of the first journal write.
            _, rejected = run_case(args, sources, "", "none", scenario="insert-failed")
            correction = {"clear-record-temp", "record-write", "record-checksum", "checksum-field",
                          "record-checksum-write", "record-fsync", "record-rename", "admission-fsync"}
            extra_steps = {"stock-image-pin", "stock-image-hash"} | {"correction-" + step for step in correction}
            extra = {f"{step}/{side}" for step in extra_steps for side in ("before", "after")}
            if rejected != expected | extra:
                raise SystemExit(f"FAIL rejected inventory missing={(expected | extra)-rejected} extra={rejected-expected-extra}")
            print(f"radio inventory: {len(steps)} normal steps, {len(extra_steps)} additional steps after a rejected insert; "
                  f"before/after x {len(MODES)} faults", flush=True)
            cases += [(event, mode, "jump", "absent", "insert-failed") for event in sorted(extra) for mode in MODES]
            cases += [("insmod/before", mode, "jump", state)
                      for mode in MODES for state in ("coming", "fail", "live")]
            cases += [("record-fsync/before", "release", "real", "absent"),
                      ("insmod/before", "release", "real", "coming"),
                      ("stage-hash/before", "stall", "real", "absent"),
                      ("result-row/after", "stall", "real", "absent")]
        selected = os.environ.get("RADIO_FAULT_CASE")
        if selected:
            cases = [c for c in cases if ",".join(c) == selected]
            if not cases:
                raise SystemExit(f"unknown fault case {selected}")
        failures = 0
        worst = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
            jobs = {pool.submit(run_case, args, sources, *c): c for c in cases}
            for job in concurrent.futures.as_completed(jobs):
                try:
                    delay, _ = job.result()
                    worst = max(worst, delay)
                except (OSError, AssertionError) as exc:
                    failures += 1
                    print("FAIL", args.history or "current", *jobs[job], exc, flush=True)
        print(f"radio faults: {len(cases)} cases, {failures} failed, worst continuation {worst:.3f} s", flush=True)
        return bool(failures)

if __name__ == "__main__":
    raise SystemExit(main())
