"""Faults in the actual stock launcher and selector under qemu-user BusyBox.

radio_pick_test.sh supplies its armed filesystem and car applets. Kernel endpoint
evidence is in radio_fixture.sh, radio_vm_test.py and the initstate test there.
Only the endpoint, clock and faulting command change. Every run gets its own
filesystem and process group. --history runs the same invariants against an
earlier recipe/selector pair from Git (developer reproduction, not a gate input).
"""
import argparse
from functools import partial
import concurrent.futures
import fcntl
import fnmatch
import hashlib
import os
from itertools import product
from pathlib import Path
import re
import runpy
import shlex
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

# The stock-only worker verifies the factory firmware. Historical selectors
# staged RAM copies or used a bind mount.
# Identify the actual operands, including the record fed to md5sum on stdin.
WRAPPER = r'''#!/bin/sh
name=${0##*/}
point=
case "$name:$1" in
    cat:*/boot_id) point=boot-id;;
    boot-id-read:before|boot-id-read:after) point=boot-id; read_side=$1;;
    head:-n) point=read-record-body;;
    cut:-c1-32) point="${FAULT_HASH_FIELD:?unclassified digest pipeline}";;
    wc:-c) point=request-length;;
    awk:*stock*) point=stock-image-pin;;
    awk:-v) case "$2" in path=*) point=check-mount;; n=*) point=lookup-pin;; esac;;
    ls:-A) point=check-updates;;
    readlink:*/3.0.35) point=check-version-link;;
    rm:-f) case "$2" in */state.new|*/prepared.new|*/initializing.new) point=clear-record-temp;; esac;;
    printf:cmutune-radio*) point=record-write;;
    printf:sum=*) point=record-checksum-write;;
    printf:%s*) case "$*" in *"radio_pick driver="*) point=result-row;; esac;;
    md5sum:*/wl12xx.ko) point=stock-hash;;
    md5sum:*/wl12xx-diag.ko) point=diag-hash;;
    md5sum:*/lib/firmware/ti-connectivity/*bin) point=stock-image-hash;;
    md5sum:*/updates/*bin) point=bound-hash;;
    md5sum:*/.bytes.*|md5sum:*/wl128x-fw-4-sr.bin*) point=stage-hash;;
    md5sum:) case "$(/usr/bin/readlink /proc/$$/fd/0)" in
        */state.new*|*/prepared.new*|*/initializing.new*) point=record-checksum;; pipe:*) point=record-read-hash;; esac;;
    fsync:*/state.new*|fsync:*/prepared.new*|fsync:*/initializing.new*) point=record-fsync;;
    fsync:*) if [ -f ./initializing ] && [ ! -e "$CASE_DIR/correcting" ]; then point=handoff-fsync
             elif [ -f ./prepared ] || [ -f ./initializing ]; then point=admission-fsync
             else point=directory-fsync; fi;;
    mv:-f) case "$2" in */state.new*|*/prepared.new*|*/initializing.new*) point=record-rename;; */prepared) point=handoff-rename;;
               */initializing) point=finish-rename;; *cmutune-radio.new) point=result-rename;; esac;;
    stat:-f) point=ram-space;;
    awk:END*) point=ram-available;;
    mkdir:*/active) point=ram-directory;;
    mkdir:*/active/ti-connectivity) point=ram-image-directory;;
    dd:if=*/images/*) point=stage-copy;;
    ln:-s) point=prepare-link;;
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
if [ "${FAULT_WORKER:-}" != 1 ]; then
    point=
    case "$name:$1:$2:$FAULT_POINT" in
        rm:-f:*/.bytes.*:launcher-unlink/*) point=launcher-unlink;;
        mv:-f:/proc/*/fd/6/.bytes.*:launcher-keep/*) point=launcher-keep;;
        insmod:*/wl12xx.ko:*:stock-insert/*) point=stock-insert;;
        flock:-n:9:launcher-lock/*) point=launcher-lock;;
        mkdir:*/cmutune-radio-fw:*:launcher-mkdir/*) point=launcher-mkdir;;
    esac
fi
real=$CAR_TOOLS/$name
if [ ! -x "$real" ]; then real=$FAULT_BB; set -- "$name" "$@"; fi
full_output() {
    [ -e "$CASE_DIR/full" ] || return 1
    case "$name" in
        ln)
            for dest do :; done
            case "$dest" in "$CMUTUNE_ROOT"/tmp/*|"$CMUTUNE_ROOT"/var/run/*) return 0;; esac;;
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
trap 'if [ "$hit" = 1 ]; then : > "$CASE_DIR/returned"; fi
if [ "$point" = stock-image-hash ]; then : > "$CASE_DIR/reader-exited"; fi' EXIT
at() {
    # A stock-image-hash fault needs the firmware reader at its point before the
    # selector publishes (and cancels it). Hold the main path's first step after
    # the module hashes until then, as the reader's head start normally gives.
    # The clean control requires fw=stock: hold there until the firmware reader
    # (the md5sum wrapper the selector's fw_hash execs) has exited.
    if [ "$point/$1" = record-write/before ]; then
        case "$FAULT_POINT" in
            stock-image-hash/*)
                while [ ! -e "$CASE_DIR/hit" ]; do /bin/sleep .03; done;;
            '')
                while [ ! -e "$CASE_DIR/reader-exited" ]; do /bin/sleep .03; done;;
        esac
    fi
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
if [ "$name" = boot-id-read ]; then
    [ "$(/usr/bin/readlink /proc/$$/fd/0)" = "$CMUTUNE_ROOT/proc/sys/kernel/random/boot_id" ] || exit 99
    at "$read_side"; exit $?
fi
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
                (p.name.endswith(".new") or p.name.startswith(".bytes.") or p.name in ("pending", "proposal") or
                 (p.name.endswith(".bin") and not (p == root / "var/run/cmutune-radio-fw/active" / IMAGE and image == "image-tim")))]
    radio = root / "data_persist/cmu-tune/radio"
    for tree in (radio / "images", radio / "fw-psi", radio / "fw-tim"):
        partials.extend(str(p.relative_to(root)) for p in tree.rglob("*")
                        if p.is_file() and p.name.endswith((".new", ".tmp")))
    journal = {name: (radio/name).read_bytes()
               for name in ("state", "prepared", "initializing", "state.new", "prepared.new", "initializing.new")
               if (radio/name).is_file()}
    return dict(journal=journal, image=image, state=read(root / MODULE / "initstate"),
                driver=read(root / "module-choice"), lock=free, partial=partials,
                mounted=bool(read(root / "proc/mounts")), stock_image=read(root / "stock-image"), row=read(root / "tmp/cmutune-radio"),
                report=(root / "tmp/cmutune-radio").read_bytes() if (root / "tmp/cmutune-radio").exists() else None,
                ready=(root / "var/run/start_wifi_ready").exists(), trace=read(root / "trace"))

def observable(view, mode, clock, reader):
    journal = view["journal"]
    report = view["report"]
    if report is not None:
        token = re.search(rb" fw=(\S+)", report)
        assert not token or token[1] in (b"stock", b"unknown"), ("fw value", report)
        # The launcher's own core-1 ticks (and with the real clock its own
        # times) come from the host. The selector's fields stay compared.
        report = re.sub(rb" cpu1=\S+", b" cpu1=*", report)
        # Only a row published while a firmware reader ran. A refusal before the
        # reader started (a failed retirement write) must say fw=unknown.
        if reader and re.search(rb" driver=(?:stock reason=(?:stock-mismatch|candidate-mismatch|state-unwritable|insert-failed)"
                                rb"|diag reason=armed) ", report):
            # The rows that carry the firmware reader's result. By design either
            # selector may still be reading at publication (fw=unknown) or not;
            # a full tmpfs also stops the shell's reader. The clean control
            # requires fw=stock exactly.
            report = re.sub(rb" fw=(?:stock|unknown) ", b" fw=* ", report)
        if clock == "real":
            report = re.sub(rb" path_ms=\S+ cs=\S+", b" path_ms=* cs=*", report)
        if mode in ("kill-selector", "kill-child", "failed-revocation"):
            # No reply: the launcher wakes when the last holder of its wake
            # writer exits, before or after this harness's clock jump. The
            # shell's orphaned module-hash helpers hold it a little longer.
            report = re.sub(rb" path_ms=\S+ cs=[0-9-]+/-/-/-/\S+", b" path_ms=* cs=*/-/-/-/*", report)
    if mode in ("kill-child", "kill-selector", "kill-helper", "stall", "release", "failed-revocation"):
        # These modes kill an actor explicitly or deliver the deferred
        # SIGKILL at fallback. Replay all files, including discarded temps.
        journal = {k: v for k, v in journal.items() if k in ("state", "initializing")}
    return view["state"], view["driver"], report, view["ready"], journal


def next_boot(args, persisted, native):
    # Boot 2 starts with fresh volatile state and exactly the first run's
    # settled persistent radio directory, including its temporary files.
    with tempfile.TemporaryDirectory(prefix="radio-ignition-") as tmp:
        clean = Path(tmp) / "root"
        shutil.copytree(args.root, clean, symlinks=True)
        radio = Path("data_persist/cmu-tune/radio")
        shutil.rmtree(clean / radio)
        shutil.copytree(persisted, clean / radio, symlinks=True)
        (clean / "proc/sys/kernel/random/boot_id").write_text("00000002-0000-4000-8000-000000000002\n")
        (clean / "var/run/cmutune-radio-fw").mkdir(exist_ok=True)
        return decision(args, clean, native)


def decision(args, root, native):
    env = dict(os.environ, CMUTUNE_ROOT=str(root), CMUTUNE_PATH=str(args.tools),
               PATH=f"{args.tools}:{os.environ['PATH']}")
    if native:
        command = [os.environ["QEMU_ARM"], "-L", os.environ["MX5DR_STOCK_ROOT"], str(native)]
    else:
        command = [str(args.shell), str(REPO / "car/radio-pick")]
    result = subprocess.run([*command, "prepare", "2"], env=env, capture_output=True, timeout=10)
    match = re.fullmatch(rb"- radio_pick driver=(\S+) reason=(\S+) out=(\S+) fw=\S+(?: ms=\S+)?\n", result.stdout)
    assert match, ("no next-boot decision", result.stdout, result.stderr)
    return match.groups()



def direct(args, root, native, tools=None):
    # One prepare run of either selector on a prepared fixture root.
    first = f"{tools}:" if tools else ""
    env = dict(os.environ, CMUTUNE_ROOT=str(root), CMUTUNE_PATH=f"{first}{args.tools}",
               PATH=f"{first}{args.tools}:{os.environ['PATH']}")
    if native:
        command = [os.environ["QEMU_ARM"], "-L", os.environ["MX5DR_STOCK_ROOT"], str(native)]
    else:
        command = [str(args.shell), str(REPO / "car/radio-pick")]
    result = subprocess.run([*command, "prepare", "2"], env=env, capture_output=True, timeout=30)
    radio = root / "data_persist/cmu-tune/radio"
    files = {}
    for name in ("state", "prepared", "initializing", "start-ready", "state.new", "prepared.new"):
        path = radio / name
        files[name] = "dir" if path.is_dir() else path.read_bytes() if path.is_file() else None
    return result.stdout, result.returncode, files, read(root / "trace"), read(root / MODULE / "initstate")


def check_packaged(args):
    """The worker the package installs (tools/build_package.py --arm-cc), under PRoot in the
    stock root with the fixture's car paths bound in, against the shell on the same inputs.
    Every input refuses before an insertion. The preparation's temporary name is a directory,
    so a worker that wrongly admits stops at its first durable write and never calls insmod."""
    packaged = REPO / "out/cmutune/radio-native"
    if not packaged.is_file():
        raise SystemExit("FAIL packaged native worker missing: run tools/build_package.py --arm-cc first")
    radio_rel = Path("data_persist/cmu-tune/radio")
    module_rel = Path("lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko")
    boot_rel = Path("proc/sys/kernel/random/boot_id")
    source = (args.root / radio_rel / "state").read_bytes()
    body = source[:source.index(b"sum=")]
    current = (args.root / boot_rel).read_bytes().strip()
    def seal(data):
        return data + b"sum=" + hashlib.md5(data).hexdigest().encode() + b"\n"
    def flip(data):
        return data[:-1] + bytes([data[-1] ^ 1])
    def last_digit(field):
        line = next(l for l in body.split(b"\n") if l.startswith(field + b"="))
        return seal(body.replace(line, line[:-1] + (b"0" if line[-1:] != b"0" else b"1")))
    cases = {   # input: expected reason
        "control": ({}, "state-unwritable"),   # stops at prepared.new
        "copy-last-byte": ({radio_rel / "wl12xx-diag.ko": flip}, "candidate-mismatch"),
        "stock-module-last-byte": ({module_rel: flip}, "stock-mismatch"),
        "stock-pin-last-digit": ({radio_rel / "state": last_digit(b"stock")}, "stock-mismatch"),
        "copy-pin-last-digit": ({radio_rel / "state": last_digit(b"cand")}, "candidate-mismatch"),
        "no-copy": ({radio_rel / "wl12xx-diag.ko": False}, "no-candidate"),
        "firmware-changed": ({Path("lib/firmware") / IMAGE: flip}, "state-unwritable"),
        "wireless-off": ({Path("data_persist/mx5-aa-dr/guard/waa-on"): False}, "wireless-off"),
        "calibration": ({Path("tmp/cmutune-radio-cfg"): None}, "calibration"),
        "same-boot": ({radio_rel / "state": seal(body.replace(b"boot=-", b"boot=" + current))}, "repeat"),
        "module-loaded": ({Path("sys/module/wl12xx"): None}, "loaded"),
    }
    different = []
    for label, (change, reason) in cases.items():
        results = []
        for packaged_run in (False, True):
            with tempfile.TemporaryDirectory(prefix="radio-packaged-") as tmp:
                root = Path(tmp) / "root"
                shutil.copytree(args.root, root, symlinks=True)
                (root / "proc/uptime").write_text("100.00 0.00\n")
                (root / "var/run/cmutune-radio-fw").mkdir(parents=True, exist_ok=True)
                (root / radio_rel / "prepared.new").mkdir()
                for rel, data in change.items():
                    path = root / rel
                    if callable(data):
                        data = data(path.read_bytes())
                    if data is None:
                        path.mkdir(parents=True)
                    elif data is False:
                        path.unlink()
                    else:
                        path.write_bytes(data)
                state = (root / radio_rel / "state").read_bytes()
                stderr = b""
                if packaged_run:
                    worker = root / radio_rel / "pick-native"
                    shutil.copy(packaged, worker)
                    worker.chmod(0o755)
                    # The fixture is the guest root. Only the stock loader and libc come
                    # from the stock root, and only /proc's clock and boot id from the fixture.
                    stock_lib = Path(os.environ["MX5DR_STOCK_ROOT"]) / "lib"
                    binds = []
                    for name in ("ld-linux.so.3", "libc.so.6"):
                        binds += ["-b", f"{os.path.realpath(stock_lib / name)}:/lib/{name}"]
                    binds += ["-b", "/proc", "-b", f"{root}/proc/uptime:/proc/uptime",
                              "-b", f"{root / boot_rel}:/{boot_rel}", "-b", "/dev"]
                    run = subprocess.run([os.environ["MX5DR_PROOT"], "-q", os.environ["QEMU_ARM"], "-r",
                                          str(root), *binds, "-w", "/",
                                          "/" + str(radio_rel / "pick-native"), "prepare", "2"],
                                         env=dict(os.environ, PROOT_NO_SECCOMP="1"), capture_output=True, timeout=60)
                    worker.unlink()
                    stderr = run.stderr[-600:]
                    radio = root / radio_rel
                    files = {}
                    for name in ("state", "prepared", "initializing", "start-ready", "state.new", "prepared.new"):
                        path = radio / name
                        files[name] = "dir" if path.is_dir() else path.read_bytes() if path.is_file() else None
                    result = (run.stdout, run.returncode, files, read(root / "trace"), read(root / MODULE / "initstate"))
                else:
                    result = direct(args, root, None)
                row = result[0]
                # A changed image never matches its pin, finished or not.
                fw_ok = label != "firmware-changed" or b" fw=unknown " in row
                if re.search(rb" reason=(?:stock-mismatch|candidate-mismatch|state-unwritable) ", row):
                    # The firmware read may still run at this early publication.
                    row = re.sub(rb" fw=(?:stock|unknown) ", b" fw=* ", row)
                results.append((row, *result[1:]))
                expected = (row.startswith(b"- radio_pick driver=") and f" reason={reason} ".encode() in row
                            and result[2]["state"] == state and result[2]["prepared"] is None
                            and not result[3] and (label == "module-loaded" or not result[4]) and fw_ok)
                if not expected:
                    different.append(label)
                    print("UNEXPECTED", label, "packaged" if packaged_run else "shell", result, stderr, flush=True)
        if results[0] != results[1]:
            different.append(label)
            print("DIFFERENT", label, "shell", results[0], "packaged", results[1], flush=True)
    print(f"radio packaged worker: {len(cases)} paired inputs, {len(set(different))} different", flush=True)
    return len(set(different))


def check_records(args, native):
    # Reuse the armed real selector fixture. Exercise the stored bytes the
    # car may retain over upgrades and an interrupted record replacement,
    # the boot id, the ready receipt and the firmware pin.
    radio_rel = Path("data_persist/cmu-tune/radio")
    source = (args.root / radio_rel / "state").read_bytes()
    body = source[:source.index(b"sum=")]
    prior = b"00000000-0000-4000-8000-000000000000"
    other = b"11111111-0000-4000-8000-000000000001"
    boot_rel = Path("proc/sys/kernel/random/boot_id")
    current = (args.root / boot_rel).read_bytes()
    v1 = body.replace(b"radio 2", b"radio 1").split(b"fw=")[0]
    def seal(data):
        return data+b"sum="+hashlib.md5(data).hexdigest().encode()+b"\n"
    def owed(n, boot=prior):
        return seal(body.replace(b"boot=-", b"boot="+boot).replace(b"out=0", b"out=%d" % n))
    debt = owed(2)
    pins = (args.root / radio_rel / "fw.pins").read_text().splitlines()
    stock_pin = next(line.split()[1] for line in pins if line.split()[0] == "stock")
    def with_pins(*rows):
        return {radio_rel / "fw.pins": "".join(rows).encode()}
    others = "".join(line + "\n" for line in pins if line.split()[0] != "stock")
    receipt = radio_rel / "start-ready"
    cases = {
        "v1": (seal(v1), {}), "v2": (source, {}),
        "torn": (source[:40], {}), "wrong-sum": (source.replace(b"out=0",b"out=1"), {}),
        "bad-fw": (seal(body.replace(b"fw=stock",b"fw=0")), {}),
        "bad-list": (seal(body.replace(b"bad=-", b"bad=a,,b")), {}),
        "retire": (debt, {}), "confirm": (debt, {radio_rel / "confirm": b"boot="+prior+b"\n",
                                               receipt: b"boot="+prior+b"\n"}),
        "unterminated-tail": (source+b"torn", {}), "missing-newline": (source.rstrip(b"\n"), {}),
        "partial-out-line": (source[:source.index(b"out=")+5], {}),
        "boot-id-two-lines": (source, {boot_rel: current+b"junk\n"}),
        "boot-id-partial-tail": (source, {boot_rel: current+b"junk"}),
        "boot-id-no-newline": (source, {boot_rel: current.rstrip(b"\n")}),
        "boot-id-uppercase": (source, {boot_rel: b"0000000A-0000-4000-8000-00000000000A\n"}),
        "receipt-missing": (owed(1), {}),
        "receipt-ready": (owed(1), {receipt: b"boot="+prior+b"\n"}),
        "receipt-this-recovery": (owed(1), {receipt: b"stock="+prior+b"/"+current}),
        "receipt-earlier-recovery": (owed(1), {receipt: b"stock="+prior+b"/"+other+b"\n"}),
        "receipt-two-lines": (owed(1), {receipt: b"boot="+prior+b"\nboot="+prior+b"\n"}),
        "receipt-partial-tail": (owed(1), {receipt: b"boot="+prior+b"\nb"}),
        "receipt-no-newline": (owed(1), {receipt: b"boot="+prior}),
        "receipt-other-boot": (owed(1), {receipt: b"boot="+other+b"\n"}),
        "receipt-bad-recovery": (owed(1), {receipt: b"stock="+prior+b"/zz\n"}),
        "receipt-directory": (owed(1), {receipt: None}),
        "confirmed-two-unready": (debt, {radio_rel / "confirm": b"boot="+prior+b"\n"}),
        "record-boot-uppercase": (owed(1, b"0000000A-0000-4000-8000-00000000000B"), {}),
        "record-boot-unset-owed": (owed(1, b"-"), {}),
        "pins-split": (source, with_pins(f"stock {stock_pin[:16]}\nstock {stock_pin[16:]}\n", others)),
        "pins-two-stock": (source, with_pins(f"stock {stock_pin}\nstock {stock_pin}\n", others)),
        "pins-rest": (source, with_pins(f"stock {stock_pin} x\n", others)),
        "pins-tab": (source, with_pins(f"stock\t{stock_pin}\n", others)),
        "pins-uppercase": (source, with_pins(f"stock {stock_pin.upper()}\n", others)),
        "pins-last-no-newline": (source, with_pins(others, f"stock {stock_pin}")),
        "pins-missing": (source, {radio_rel / "fw.pins": False}),
        "fw-override": (source, {Path("lib/firmware/updates") / IMAGE: b"image-stock\n"}),
        # A NUL byte inside a witness line (ash's read drops it) and no clock.
        "confirm-nul-tail": (debt, {radio_rel / "confirm": b"boot="+prior+b"\0tail\n",
                                    receipt: b"boot="+prior+b"\n"}),
        "confirm-nul-end": (debt, {radio_rel / "confirm": b"boot="+prior+b"\0\n",
                                   receipt: b"boot="+prior+b"\n"}),
        "receipt-nul-tail": (owed(1), {receipt: b"boot="+prior+b"\0tail\n"}),
        "receipt-nul-inside": (owed(1), {receipt: b"boot="+prior[:10]+b"\0"+prior[10:]+b"\n"}),
        "receipt-nul-end": (owed(1), {receipt: b"boot="+prior+b"\0\n"}),
        "boot-id-nul-inside": (source, {boot_rel: current[:5]+b"\0"+current[5:]}),
        "pins-nul": (source, with_pins(f"stock {stock_pin}\0tim {stock_pin}\n", others)),
        "no-clock": (source, {Path("proc/uptime"): False}),
        # insmod returns success, but the module's init has not gone live.
        "insmod-ok-init-coming": (source, {}),
    }
    coming = Path(tempfile.mkdtemp(prefix="radio-coming-"))
    write(coming / "insmod", """#!/bin/sh
echo "insmod ${1##*/}" >> "$CMUTUNE_ROOT/trace"
/bin/mkdir -p "$CMUTUNE_ROOT/sys/module/wl12xx" && echo coming > "$CMUTUNE_ROOT/sys/module/wl12xx/initstate"
""")
    different = []
    for label,(state,extra) in cases.items():
        results = []
        for backend in (None,native):
            with tempfile.TemporaryDirectory(prefix="radio-record-") as tmp:
                root = Path(tmp)/"root"
                shutil.copytree(args.root,root,symlinks=True)
                (root/"proc/uptime").write_text("100.00 0.00\n")
                (root/radio_rel/"state").write_bytes(state)
                for rel, data in extra.items():
                    path = root/rel
                    path.unlink(missing_ok=True)
                    if data is None:
                        path.mkdir(parents=True)
                    elif data is not False:
                        path.parent.mkdir(parents=True, exist_ok=True)
                        path.write_bytes(data)
                (root/"var/run/cmutune-radio-fw").mkdir(exist_ok=True)
                results.append(direct(args, root, backend, coming if label == "insmod-ok-init-coming" else None))
        if label == "insmod-ok-init-coming":
            assert results[0][0].startswith(b"- radio_pick driver=existing reason=init-unavailable out=1 ") and \
                results[0][2]["initializing"] and results[0][3] == "insmod wl12xx-diag.ko", results[0]
        if results[0] != results[1]:
            different.append(label)
            print("DIFFERENT", label, "shell", results[0], "native", results[1], flush=True)
    shutil.rmtree(coming)
    print(f"radio record equivalence: {len(cases)} paired cases, {len(different)} different", flush=True)
    return len(different)


def paired_case(args, sources, native, *case):
    reference, candidate = [], []
    try:
        shell_time, shell_events = run_case(args, sources, *case, observations=reference)
    except AssertionError as error:
        raise AssertionError("shell", *error.args) from None
    try:
        native_time, native_events = run_case(args, sources, *case, native=native, observations=candidate)
    except AssertionError as error:
        raise AssertionError("native", *error.args) from None
    assert candidate == reference, ("observations at fallback, after release, next ignition", reference, candidate)
    if not case[0]:
        assert native_events == shell_events, ("native operation inventory", native_events ^ shell_events)
    return max(shell_time, native_time), shell_events


def run_case(args, sources, point, mode, clock="jump", init="absent", scenario="accepted", native=None, observations=None):
    recipe, selector = sources
    with tempfile.TemporaryDirectory(prefix="radio-fault-") as tmp:
        case = Path(tmp)
        root = case / "root"
        shutil.copytree(args.root, root, symlinks=True)
        if not args.history:
            # Identical valid selector samples make the ms= bytes comparable.
            (root/"proc/uptime").write_text("100.00 0.00\n")
        d = root / "data_persist/cmu-tune/radio"
        # copytree copies contents; reproduce INSTALL's hard links in the clone.
        for row in (d / "fw.pins").read_text().splitlines():
            label, digest = row.split()
            if label in ("psi-enabled", "tim"):
                label = label.removesuffix("-enabled")
                pinned = d / "images" / digest / IMAGE
                pinned.parent.mkdir(parents=True, exist_ok=True)
                pinned.unlink(missing_ok=True)
                os.link(d / f"fw-{label}" / IMAGE, pinned)
        (d / "want").write_text("fw=tim gen=1 seq=1\n")
        if scenario == "insert-failed":
            (root / "fail-wl12xx-diag.ko").touch()
        if scenario == "retire":
            # Two unpaid attempts: the retirement write precedes any firmware read.
            body = (d / "state").read_bytes().split(b"sum=")[0]
            body = body.replace(b"boot=-", b"boot=00000000-0000-4000-8000-000000000000").replace(b"out=0", b"out=2")
            (d / "state").write_bytes(body + b"sum=" + hashlib.md5(body).hexdigest().encode() + b"\n")
        # An old package stored flat images; only historical runs need them.
        if args.history:
            shutil.copy(d / "fw-tim" / IMAGE, d / "fw-tim.bin")
        version = root / "lib/firmware/3.0.35"
        if version.is_symlink():
            version.unlink()
            version.symlink_to(root / "var/run/cmutune-radio-fw/active")
        mock = case / "tools"
        mock.mkdir()
        for cmd in ("boot-id-read", "flock", "stat", "mkdir", "dd", "printf", "echo", "md5sum", "fsync", "cp", "mount", "umount", "mv", "insmod", "ln", "rm", "wc", "awk", "ls", "cat", "head", "cut", "readlink"):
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
        # The timing pipe has no injected write fault. Keep its prints in ash
        # so that a closed reader sends SIGPIPE to the handoff child itself.
        header = ('echo $$ > "$CASE_DIR/selector"\nexport FAULT_WORKER=1\n'
                  'printf() {\n'
                  '    case "$1" in\n'
                  "        '%s/-\\n'|'%s/%s\\n') command printf \"$@\";;\n"
                  '        *) "$FAULT_TOOLS/printf" "$@";;\n'
                  '    esac\n'
                  '}\n'
                  'echo() { "$FAULT_TOOLS/echo" "$@"; }\n')
        header += '''read_boot_id() {
    "$FAULT_TOOLS/boot-id-read" before || return 1
    IFS= command read "$@"; boot_read_rc=$?
    "$FAULT_TOOLS/boot-id-read" after || return 1
    return "$boot_read_rc"
}
'''
        firmware_stall = point.startswith("stock-image-hash/") and mode in ("stall", "release")
        if firmware_stall:
            # As for the launcher below, leave SIGKILL pending while this
            # reader is in flash I/O. Its fd still refers to its own inode.
            header += """kill() {
    if [ "$1" = -KILL ] && [ "$2" = "${fw_pid:-}" ]; then
        echo "$2" > "$CASE_DIR/firmware-kill"; return 0
    fi
    command kill "$@"
}
"""
        # cut sees only stdin. Keep the pipeline and its failure semantics;
        # label each distinct digest (the old recipes use the same pipelines).
        labels = (('head -n', 'record-field'), ('md5sum < "$jt"', 'checksum-field'),
                  ('"$MODULE"', 'stock-field'), ('"$CAND"', 'diag-field'),
                  ('"$image"', 'stage-field'), ('"$radio_bytes"', 'stage-field'))
        source_lines = []
        for line in selector.splitlines(keepends=True):
            if not args.history and "IFS= read -r " in line and "/proc/sys/kernel/random/boot_id" in line:
                line = line.replace("IFS= read -r bid", "read_boot_id -r bid")
            if ' | cut -c1-32' in line:
                label = next((name for signature, name in labels if signature in line), 'other-field')
                line = line.replace(' | cut -c1-32', f' | FAULT_HASH_FIELD={label} cut -c1-32')
            source_lines.append(line)
        selector = ''.join(source_lines)
        write(d / "pick.body", selector.replace("#!/bin/sh\n", "#!/bin/sh\n" + header, 1))
        write(d / "pick", f'#!/bin/sh\nexec "{args.shell}" "{d}/pick.body" "$@"\n')
        if native:
            binary = shlex.join([os.environ["QEMU_ARM"], "-L", os.environ["MX5DR_STOCK_ROOT"], str(native)])
            write(d / "pick", '#!/bin/sh\necho $$ > "$CASE_DIR/selector"\nexport FAULT_WORKER=1\n'
                  f'exec {binary} "$@"\n')
        stock = (Path(os.environ["MX5DR_STOCK_ROOT"]) / "jci/scripts/start_wifi.sh").read_text()
        launcher = stock.replace(recipe["WIFI_OLD"], recipe["WIFI_NEW"])
        # Absolute stock paths only, never the selector's already-rooted variables.
        launcher = re.sub(r'(?<![a-zA-Z0-9_$/])/(data_persist|sys/module|lib/modules|lib/firmware|var/run|tmp|proc/sys)(?=/)',
                          lambda m: str(root) + m[0], launcher)
        launcher = launcher.replace("< /proc/modules", f"< {root}/proc/modules")
        launcher = launcher.replace("/usr/bin/timeout", str(args.tools / "timeout"))
        if "radio_pid=$!" in launcher:
            launcher = launcher.replace("radio_pid=$!", 'radio_pid=$!\n        echo "$radio_pid" > "$CASE_DIR/child"')
        if clock in ("jump", "forward", "backward"):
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
        # Keep the new timed FIFO read in stock ash during these faults.
        if mode == "held-read" or clock in ("forward", "backward"):
            launcher = launcher.replace("IFS= read -r radio_state ", "read_at_fault -r radio_state ")
        if mode == "held-read":
            watch += """
read_at_fault() {
    if [ "${2:-}" = radio_state ] && [ -d "$CMUTUNE_ROOT/sys/module/wl12xx" ] &&
        [ -s "$CASE_DIR/child" ]; then
        # The same Live field is captured from the stock kernel in radio_vm_test.
        # Keep every sysfs reader blocked, including the fallback's second read.
        if [ "$(/bin/cat "$CMUTUNE_ROOT/sys/module/wl12xx/initstate")" = live ]; then
            echo 'wl12xx 1 0 - Live 0x0' > "$CMUTUNE_ROOT/proc/modules"
        fi
        : > "$CASE_DIR/hit"
        while [ ! -e "$CASE_DIR/release" ]; do /bin/sleep .03; done
    fi
    IFS= command read "$@"
}
"""
        if clock in ("forward", "backward"):
            # The injected instruction runs in the original ash, on the side of
            # its read/decision under test. No race with Python clock polling.
            launcher = launcher.replace("IFS= read -r radio_reply ", "read_at_fault -r radio_reply ")
            hook = """
launcher_tick() {
    [ "$1" = "$FAULT_POINT" ] && [ -d "$CMUTUNE_ROOT/sys/module/wl12xx" ] || return 0
    echo "$CLOCK_TICK 0" > "$CASE_DIR/uptime"
    : > "$CASE_DIR/hit"
}
read_at_fault() {
    case "$*" in *radio_state*) launcher_tick launcher-live/before;; *radio_reply*) launcher_tick launcher-reply/before;; esac
    IFS= command read "$@"; read_rc=$?
    case "$*" in *radio_state*) launcher_tick launcher-live/after;; *radio_reply*) launcher_tick launcher-reply/after;; esac
    return "$read_rc"
}
"""
            watch += hook
            launcher = launcher.replace("radio_result() {", """radio_result() {
    launcher_tick launcher-result/before
    radio_result_body
    launcher_tick launcher-result/after
}
radio_result_body() {""", 1)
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
                   CLOCK_TICK="99.00" if clock == "backward" else "119.00",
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
                        if clock == "jump" and not firmware_stall and (init != "absent" or mode not in ("fail", "kill-helper", "full-tmp")):
                            # Rename, so read never observes a truncated clock.
                            (case / "tick").write_text("119.00 0\n")
                            (case / "tick").replace(case / "uptime")
                    if mode == "held-stock" and hit_at and time.monotonic() - hit_at >= .4:
                        if not (case / "release").exists():
                            assert read(case / "decision-ns") and not (root / "var/run/start_wifi_ready").exists()
                            assert "wl12xx_sdio.ko" not in read(root / "trace")
                            pending = root / "var/run/cmutune-radio-fw/active/ti-connectivity"
                            assert all(p.stat().st_size == 0 for p in pending.glob(".bytes.*")), "R4: stock insert holds rejected RAM bytes"
                            (case / "release").touch()
                    if mode == "held-cleanup" and hit_at and not (case / "release").exists():
                        view = snapshot(root)
                        expected_image = "image-stock"
                        assert view["ready"] and view["lock"] and view["image"] == expected_image, ("cleanup delayed tail", view)
                        if scenario == "insert-failed":
                            folder = root / "var/run/cmutune-radio-fw/active/ti-connectivity"
                            assert all(p.stat().st_size == 0 for p in folder.glob(".bytes.*")), "abandoned RAM pages still allocated"
                        (case / "release").touch()
                    # A held kernel name alone earns the second window. Accelerate
                    # its final tick separately from the original deadline.
                    if init != "absent" and clock == "jump" and hit_at and time.monotonic() > hit_at + .55:
                        (case / "tick").write_text("135.00 0\n")
                        (case / "tick").replace(case / "uptime")
                    if time.monotonic() - start > (39 if init != "absent" and not args.history else 22):
                        raise AssertionError(f"R1: no decision in 22 s; last events={read(case / 'events').splitlines()[-4:]}")
                    time.sleep(.015)
                end = int(read(case / "decision-ns") or time.time_ns())
                delay = (end - int(read(case / "start-ns"))) / 1e9
                assert 0 <= delay <= (36 if init != "absent" and not args.history else 18), f"decision took {delay:.3f} s"
                before = snapshot(root)
                if point.startswith("stock-image-hash/") and not args.history:
                    # The held firmware reader may outlive the selector. It must hold
                    # no writable descriptor of the launcher's wake FIFO.
                    held = Path(f"/proc/{read(case / 'endpoint') or 'none'}")
                    for fd in (held / "fd").iterdir() if (held / "fd").is_dir() else ():
                        try:
                            target = os.readlink(fd)
                            flags = int(re.search(r"flags:\s*([0-7]+)", (held / "fdinfo" / fd.name).read_text())[1], 8)
                        except (OSError, TypeError):
                            continue
                        assert not ("cmutune-radio-fw.wake." in target and flags & 3), (
                            "firmware reader holds the wake writer", fd.name, target)
                if observations is not None:
                    shutil.copytree(d, case / "fallback-radio", symlinks=True)
                if (point, mode) == ("result-row/before", "kill-selector") and not args.history:
                    assert "out=1" in read(d / "state").splitlines() and not (d / "start-ready").exists()
                    print(f"committed before reply: out=1 receipt=absent row={before['row']}", flush=True)
                if before["row"] and not args.history:
                    # Up to six digits per millisecond field. The four pre-wake
                    # intervals share 1749 ticks. The last can reach the path cap.
                    split = re.search(r" path_ms=(?:-|[0-9]{1,6}) cs=((?:(?:-|[0-9]{1,4})/){4})(?:-|max|[0-9]{1,5}) cpu1=(?:-|[0-9]{1,5}/[0-9]{1,5}/[0-9]{1,5})$",
                                      before["row"])
                    assert split and sum(map(int, re.findall(r"[0-9]+", split[1]))) < 1750, before["row"]
                    widest = re.sub(r"\b(?:ms|path_ms)=[0-9/-]+",
                                    lambda m: re.sub(r"[0-9]+", "999999", m[0]), before["row"])
                    assert len(widest.encode("ascii")) + 2 <= 192, widest
                if not args.history and not point:
                    events = read(case / "events").splitlines()
                    control = ("wl12xx-diag.ko", "image-stock") if scenario == "accepted" else ("wl12xx.ko", "image-stock")
                    assert (before["driver"], before["image"]) == control, ("control", scenario, before, events)
                    # The clean control publishes after the firmware result.
                    assert " fw=stock " in before["row"] + " ", ("control fw", scenario, before["row"])
                    assert ("insmod/before" in events and "handoff-fsync/after" in events[:events.index("insmod/before")]), (
                        "missing durable handoff before insmod", scenario, before, events)
                    if native:
                        # The operands the native syscalls reached, not its labels:
                        # the record temp once, then the directory after each rename.
                        operands = [line.replace(os.path.realpath(d), "R").replace(str(d), "R")
                                    for line in read(case / "operands").splitlines()]
                        assert operands == ["fsync R/prepared.new", "rename R/prepared.new R/prepared", "fsync R",
                                            "rename R/prepared R/initializing", "fsync R", "insmod R/wl12xx-diag.ko",
                                            "rename R/initializing R/state", "fsync R"], ("native operands", scenario, operands)
                if point and mode in ("stall", "release", "failed-revocation", "kill-selector", "kill-child", "full-tmp"):
                    assert before["image"] == "image-stock", ("R2: abandoned request published", before)
                if mode == "held-read" or clock in ("forward", "backward"):
                    assert before["ready"] and before["image"] == "image-stock" and "fw=unknown" in before["row"], ("late foreground handoff", before)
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
                    if firmware_stall:
                        assert read(case / "firmware-kill") == read(case / "endpoint") and hit_at is not None
                        assert before["driver"] == "wl12xx-diag.ko" and "reason=armed out=1 fw=unknown" in before["row"], before
                    else:
                        assert pending and pending == read(case / "child"), "no pending SIGKILL at fallback"
                        os.kill(int(pending), signal.SIGKILL)
                if not args.history and point in ("stock-image-hash/before", "stock-image-hash/after") and mode in ("fail", "kill-helper"):
                    # The firmware read failed: it cannot have verified the stock
                    # image. Compared unmasked, before observable().
                    assert before["driver"] == "wl12xx-diag.ko" and "reason=armed out=1 fw=unknown " in before["row"], (
                        "firmware read failed, fw", before["row"])
                if mode == "stall" and (case / "endpoint").exists():
                    # This syscall never succeeds in this boot. The release case
                    # below instead lets the original operation complete.
                    os.kill(int(read(case / "endpoint")), signal.SIGKILL)
                (case / "release").touch()
                if (case / "hit").exists():
                    if mode not in ("stall", "kill-helper", "clock-jump", "held-read"):
                        until = time.monotonic() + 5
                        while not (case / "returned").exists() and time.monotonic() < until:
                            time.sleep(.02)
                        assert (case / "returned").exists(), "faulting endpoint never returned after release"
                    time.sleep(2.05)
                after = snapshot(root)
                if point.startswith(("handoff-rename/", "handoff-fsync/")):
                    inserted = "insmod wl12xx-diag.ko" in after["trace"]
                    if mode in ("kill-selector", "kill-child", "release", "stall", "failed-revocation"):
                        assert not inserted, "an abandoned handoff dispatched insmod after fallback"
                    if not inserted:
                        assert not (d / "initializing").exists() and "out=0" in read(d / "state").splitlines(), \
                            "a cancelled handoff spent an attempt before insmod"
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
                    raise AssertionError("fault point never reached; last events="
                                         + ",".join(read(case / "events").splitlines()[-12:]))
                for view in (before, after):
                    live = view["state"] == "live"
                    admitted = "driver=diag reason=armed " in view["row"] and "fw=tim" in view["row"]
                    assert not admitted and view["image"] == "image-stock", ("R2", view)
                    if view["stock_image"]:
                        assert view["stock_image"] == "image-stock", ("R2 at literal stock insmod", view)
                    if before["ready"]:
                        assert live and view["driver"] in ("wl12xx.ko", "wl12xx-diag.ko"), ("R3", view)
                        assert "ifconfig wlan0 up" in view["trace"], ("continuation", view)
                        assert read(root / "sdio-state") == "live" and read(root / "sdio-image") == view["image"], ("SDIO handoff", view)
                        if not (case / "full").exists() and not args.history:
                            assert view["row"], ("missing verdict before SDIO", view)
                        assert read(root / "sdio-row") == view["row"], ("SDIO saw a different verdict", view)
                    else:
                        assert init != "absent" and not view["ready"] and "wl12xx_sdio.ko" not in view["trace"], ("R3", view)
                        assert "fw=unknown" in view["row"] or (mode == "full-tmp" and not view["row"]), ("ambiguous outcome", view)
                        assert (d / "initializing").is_file(), ("R3: next boot could retry a stuck init", view)
                    assert view["lock"] and not view["partial"] and not view["mounted"], ("R4", view)
                assert before["image"] == after["image"] and before["row"] == after["row"], ("late publisher", before, after)
                if observations is not None:
                    settled = next_boot(args, d, native)
                    at_fallback = settled
                    if replace_install or before["journal"] != after["journal"]:
                        at_fallback = next_boot(args, case / "fallback-radio", native)
                    # The selector waits for the module lane (stock-hash) before the
                    # three masked refusals; its firmware reader started before that
                    # but may be cancelled before logging. A retirement write comes
                    # before the lane and is compared exactly.
                    reader = "stock-hash/before" in read(case / "events").splitlines()
                    observations.extend((observable(before, mode, clock, reader), observable(after, mode, clock, reader),
                                         at_fallback, settled))
                return delay, set(read(case / "events").splitlines())
            finally:
                (case / "release").touch()
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                proc.wait()

def follower_pairs(args, launcher, case, root, tools):
    """Change the kernel between consecutive name tests, initstate reads and stock insertion."""
    # Start before the first probe. Change the kernel endpoint just before
    # the selected shell operation, never after stock successfully loaded.
    src = launcher.replace('[ -d "$radio_module" ]', 'name_exists')
    src = src.replace('[ ! -d "$radio_module" ]', '! name_exists')
    src = src.replace('radio_probe() {', 'radio_probe() {\n    probe_edge "$1"')
    src = src.replace('radio_stock() {', 'radio_stock() { probe_edge stock;')
    src = src.replace('#!/bin/sh\n', '''#!/bin/sh
name_exists() { probe_edge name; [ -d "$radio_module" ]; }
probe_edge() {
    [ ! -s "$CMUTUNE_ROOT/module-choice" ] || return 0
    edge=$((${edge:-0} + 1))
    echo "$1" >> "$CASE_DIR/edges"
    case "$edge" in
        "$FROM") value=$FIRST;;
        "$TO") value=$SECOND;;
        *) return 0;;
    esac
    /bin/rm -f "$CMUTUNE_ROOT/name-taken"
    if [ "$value" = free ]; then
        /bin/rm -rf "$radio_module"; : > "$CMUTUNE_ROOT/proc/modules"
    else
        /bin/mkdir -p "$radio_module"; echo "$value" > "$radio_module/initstate"
        proc_state=Loading; [ "$value" != live ] || proc_state=Live
        echo "wl12xx 1 0 - $proc_state 0x0" > "$CMUTUNE_ROOT/proc/modules"
    fi
}
''', 1)
    write(case / "pair-start", src)
    pick = """#!/bin/sh
if [ "$ENTRY" = hidden ]; then echo coming > "$CMUTUNE_ROOT/name-taken"; exit 1; fi
/bin/mkdir "$CMUTUNE_ROOT/sys/module/wl12xx" || exit 1
echo coming > "$CMUTUNE_ROOT/sys/module/wl12xx/initstate"
exit 1
"""
    def run(entry, start, first, second):
        shutil.copytree(args.root, root, symlinks=True)
        write(root / "data_persist/cmu-tune/radio/pick", pick)
        (case / "edges").unlink(missing_ok=True)
        (case / "uptime").write_text("133.00 0\n")
        env = dict(os.environ, PATH=f"{tools}:{args.tools}:{os.environ['PATH']}", CMUTUNE_ROOT=str(root),
                   CASE_DIR=str(case), INIT="pair", END_AT="", FROM=str(start), TO=str(start+1),
                   FIRST=first, SECOND=second, ENTRY=entry)
        proc = subprocess.run([str(args.shell), str(case / "pair-start")], env=env, capture_output=True, timeout=10)
        edges = read(case / "edges").splitlines()
        state = read(root / MODULE / "initstate") or "free"
        trace = read(root / "trace").splitlines()
        ready = (root / "var/run/start_wifi_ready").exists()
        recovered = state == "live"
        detail = (f"{entry} {first}->{second} at {start} ({edges[start-1:start+1]}): "
                  f"state={state}, rc={proc.returncode}, stock={trace.count('insmod wl12xx.ko')}, "
                  f"SDIO={trace.count('insmod wl12xx_sdio.ko')}, ready={ready}")
        assert state != "free" and ready == recovered and (proc.returncode == 0) == recovered, detail
        assert trace.count("insmod wl12xx_sdio.ko") == trace.count("ifconfig wlan0 up") == int(recovered), detail
        if recovered:
            assert read(root / "sdio-image") == "image-stock" and read(root / "sdio-state") == "live", detail
        else:
            assert read(case / "uptime") == "168.00 0", detail
        shutil.rmtree(root)
        return edges

    # The held-name trace visits entry, a second poll and the final poll.
    # Also visit the branch in which stock sees a newly occupied name.
    pairs = set(product(("free", "coming", "live"), repeat=2))
    passed = 0
    failures = []
    for entry in ("visible", "hidden"):
        edges = run(entry, -2, "coming", "coming")
        covered = set()
        endpoints = set(edges)
        for pos in range(1, len(edges) + 1):
            for first, second in sorted(pairs):
                try:
                    visited = run(entry, pos, first, second)
                except AssertionError as error:
                    failures.append(str(error))
                    shutil.rmtree(root)
                else:
                    endpoints.update(visited)
                    # A live result can end the follower before a second
                    # observation. Count only pairs the shell actually visited.
                    if len(visited) > pos:
                        covered.add((first, second))
                        passed += 1
        assert covered == pairs, (entry, "untested probe pairs", pairs - covered)
        assert {"name", "radio_sys_live", "stock"} <= endpoints, (entry, endpoints)
    assert not failures, "\n" + "\n".join(failures)
    return passed

def follower_matrix(args, recipe):
    """Drive the stock shell one kernel second at a time, including both bounds."""
    passed = 0
    with tempfile.TemporaryDirectory(prefix="radio-follower-") as scratch:
        case = Path(scratch)
        root = case / "car"
        tools = case / "tools"
        tools.mkdir()
        stock = (Path(os.environ["MX5DR_STOCK_ROOT"]) / "jci/scripts/start_wifi.sh").read_text()
        launcher = stock.replace(recipe["WIFI_OLD"], recipe["WIFI_NEW"])
        launcher = re.sub(r'(?<![a-zA-Z0-9_$/])/(data_persist|sys/module|lib/modules|var/run|tmp|proc/sys)(?=/)',
                          lambda m: str(root) + m[0], launcher)
        launcher = launcher.replace("< /proc/modules", f"< {root}/proc/modules")
        write(case / "start", launcher.replace("/proc/uptime", str(case / "uptime")))
        # No external clock process races the shell. Each one-second poll
        # advances the kernel, then supplies the corresponding uptime sample.
        write(tools / "sleep", """#!/bin/sh
case "$1" in 0.2|0.18|0.05|0.04|0.02|0.01) exec /bin/sleep .02;; esac
[ "$1" = 1 ] || exit 99
if [ "$INIT" = frozen ]; then
    echo '119.00 0' > "$CASE_DIR/uptime"
    echo poll >> "$CASE_DIR/polls"
    exit 0
fi
if [ "$INIT" = pair ]; then
    read tick idle < "$CASE_DIR/uptime"
    case "$tick" in 133.00) echo '167.00 0';; *) echo '168.00 0';; esac > "$CASE_DIR/uptime"
    exit 0
fi
read tick idle < "$CASE_DIR/uptime"
sec=$((${tick%.*} + 1))
echo "$sec.00 0" > "$CASE_DIR/uptime"
if [ "$sec" = "$END_AT" ]; then
    case "$INIT" in
        fail|hidden-fail) /bin/rm -rf "$CMUTUNE_ROOT/sys/module/wl12xx" "$CMUTUNE_ROOT/name-taken";;
        live) echo live > "$CMUTUNE_ROOT/sys/module/wl12xx/initstate";;
    esac
fi
""")
        pairs = follower_pairs(args, launcher.replace("/proc/uptime", str(case / "uptime")), case, root, tools)
        for outcome in ("frozen", "fail", "live", "hidden-fail", "collision-free"):
            seconds = (36,) if outcome == "frozen" else (19, 35, 36) if outcome == "hidden-fail" else range(1, 38)
            if outcome == "collision-free":
                seconds = (0,)
            for second in seconds:
                shutil.copytree(args.root, root, symlinks=True)
                core = root / MODULE
                if outcome in ("hidden-fail", "collision-free"):
                    # load_module reserves the name before publishing sysfs.
                    write(root / "data_persist/cmu-tune/radio/pick", "#!/bin/sh\nexit 1\n")
                    (root / "name-taken").write_text("released\n" if outcome == "collision-free" else "coming\n")
                else:
                    core.mkdir()
                    (core / "initstate").write_text("coming\n")
                (case / "uptime").write_text("100.00 0\n")
                env = dict(os.environ, PATH=f"{tools}:{args.tools}:{os.environ['PATH']}",
                           CMUTUNE_ROOT=str(root), CASE_DIR=scratch, INIT=outcome, END_AT=str(100 + second))
                proc = subprocess.run([str(args.shell), str(case / "start")], env=env,
                                      capture_output=True, timeout=10)
                trace = read(root / "trace").splitlines()
                ready = (root / "var/run/start_wifi_ready").exists()
                recovered = second <= 35
                assert ready == recovered and (proc.returncode == 0) == recovered, (outcome, second, trace)
                assert trace.count("insmod wl12xx_sdio.ko") == trace.count("ifconfig wlan0 up") == int(recovered)
                assert trace.count("insmod wl12xx.ko") == int(outcome in ("hidden-fail", "collision-free")) + int(recovered and outcome != "live")
                if recovered:
                    assert read(root / "sdio-image") == "image-stock" and read(root / "sdio-state") == "live"
                    driver = "existing" if outcome == "live" else "stock"
                    row = read(root / "sdio-row")
                    assert f"driver={driver} reason=late" in row and "fw=unknown" in row, (outcome, second, row)
                elif outcome == "frozen":
                    polls = read(case / "polls").splitlines()
                    assert len(polls) == 17, ("frozen clock extended the second bound", len(polls))
                else:
                    assert read(case / "uptime") == "135.00 0", (outcome, second, read(case / "uptime"))
                passed += 1
                shutil.rmtree(root)
    print(f"radio follower: {passed} timed cases, {pairs} adjacent probe cases, cutoff 35", flush=True)
    return passed + pairs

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
        selected = os.environ.get("RADIO_FAULT_CASE", "")
        if selected == "follower" and not args.history:
            follower_matrix(args, sources[0])
            return 0
        follower_cases = follower_matrix(args, sources[0]) if not (args.history or selected) else 0
        native = Path(tmp) / "radio-native"
        record_failures = 0
        if not args.history:
            subprocess.run([os.environ["CROSS_COMPILE"]+"gcc", "-std=gnu99", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-DRADIO_TEST", "-I", str(REPO/"tests"), "-o", str(native),
                            *[str(REPO/"car/radio"/n) for n in ("pick.c", "md5.c", "operation.c")]], check=True)
            record_failures = check_records(args, native) + check_packaged(args)
        if args.history:
            cases = {"c13c37bb": [("", "old-cut", "real", "absent")],
                     "60c075c5": [("mount/before", "kill-selector", "real", "absent")],
                     "35710ceb": [("record-fsync/before", "release", "real", "absent")],
                     "36cd2a12": [("insmod/before", "release", "jump", "fail")]}[args.history]
        else:
            _, events = paired_case(args, sources, native, "", "none")
            # One helper process per step: the boot id and the firmware pin are read by the shell,
            # the digests are cut by the shell, and a record temp is removed only when one was left.
            steps = {"stock-hash", "diag-hash", "record-read-hash", "record-write",
                     "record-checksum", "record-checksum-write", "record-fsync", "record-rename",
                     "boot-id", "read-record-body", "stock-image-hash",
                     "admission-fsync", "handoff-rename", "handoff-fsync", "finish-rename",
                     "directory-fsync", "insmod", "result-row"}
            expected = {f"{step}/{side}" for step in steps for side in ("before", "after")}
            if events != expected:
                raise SystemExit(f"FAIL boundary inventory missing={expected-events} extra={events-expected}")
            cases = [(event, mode, "jump", "absent") for event in sorted(events) for mode in MODES]
            # Both insert paths now verify the same stock image and commit
            # the diagnostic debit. Neither path stages or corrects an image.
            _, rejected = paired_case(args, sources, native, "", "none", "jump", "absent", "insert-failed")
            if rejected != expected:
                raise SystemExit(f"FAIL rejected inventory missing={expected-rejected} extra={rejected-expected}")
            print(f"radio inventory: {len(steps)} stock-only steps; before/after x {len(MODES)} faults", flush=True)
            cases += [("insmod/before", mode, "jump", state)
                      for mode in MODES for state in ("coming", "fail", "live")]
            cases += [("launcher-initstate/before", "held-read", "real", "absent")]
            cases += [("stock-insert/" + side, "held-stock", "jump", "absent", "insert-failed")
                      for side in ("before", "after")]
            cases += [(step + "/" + side, mode, "jump", "absent")
                      for step in ("launcher-mkdir", "launcher-lock")
                      for side in ("before", "after") for mode in ("release", "fail")]
            cases += [(point + "/" + side, "clock-jump", clock, "absent")
                      for point in ("launcher-live", "launcher-reply", "launcher-result") for side in ("before", "after")
                      for clock in ("forward", "backward")]
            cases += [("record-fsync/before", "release", "real", "absent"),
                      ("insmod/before", "release", "real", "coming"),
                      ("stock-image-hash/before", "stall", "real", "absent"),
                      ("result-row/after", "stall", "real", "absent"),
                      ("record-write/before", "fail", "jump", "absent", "retire")]
        if selected:
            # One case, or a family by shell pattern (stock-image-hash/*).
            cases = [c for c in cases if fnmatch.fnmatchcase(",".join(c), selected)]
            if not cases:
                raise SystemExit(f"unknown fault case {selected}")
        failures = record_failures
        worst = pending_worst = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
            run = partial(run_case, args, sources) if args.history else partial(paired_case, args, sources, native)
            jobs = {pool.submit(run, *c): c for c in cases}
            for job in concurrent.futures.as_completed(jobs):
                try:
                    delay, _ = job.result()
                    if jobs[job][3] == "absent":
                        worst = max(worst, delay)
                    else:
                        pending_worst = max(pending_worst, delay)
                except (OSError, AssertionError) as exc:
                    failures += 1
                    print("FAIL", args.history or "current", *jobs[job], exc, flush=True)
        print(f"radio faults: {len(cases) + follower_cases} cases, {failures} failed, worst R1 decision {worst:.3f} s, pending {pending_worst:.3f} s", flush=True)
        if not args.history:
            print(f"compared {len(cases)} cuts per selector, two controls per selector, "
                  f"{follower_cases} independent launcher cases")
        return bool(failures)

if __name__ == "__main__":
    raise SystemExit(main())
