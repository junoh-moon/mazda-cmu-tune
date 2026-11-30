"""Replay consecutive product boots with the previous run's record and tokens.

Use python3 -I. The manifest is an ordered JSON list of number, boot (UUID),
trip (directory, relative to the manifest or absolute), and optional install
(true for a BETA upgrade after the recorded part of that boot). The new output
directory is private: raw LOCATION bytes and the actual store can contain GPS.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import uuid

PRODUCT = Path(__file__).resolve().parents[1]
FILES = ("g3-heading.v1", "g3-last-start", "g3-worker-boot")


def copy_store(source, target):
    target.mkdir()
    for name in FILES:
        path = source / name
        if path.is_file():
            shutil.copyfile(path, target / name)


def park(store):
    path = store / FILES[0]
    if not path.exists():
        return None
    p = path.read_text().split()
    heading = int(p[5]) & 1
    return [int(p[2]), p[4], int(p[6])/100 if heading else None, int(p[7])/100 if heading else None]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--binary", type=Path, default=PRODUCT / "build/replay_beta")
    parser.add_argument("--map", type=Path)
    parser.add_argument("--garage-reference", choices=("on", "off"))
    parser.add_argument("--seed", type=Path, help="initial captured store only")
    args = parser.parse_args()
    manifest = args.manifest.resolve()
    boots = json.loads(manifest.read_text())
    if not boots or any(b["number"] != a["number"]+1 for a,b in zip(boots,boots[1:])):
        parser.error("supply a nonempty consecutive boot range")
    ids = [str(uuid.UUID(b["boot"])) for b in boots]
    if len(set(ids)) != len(ids):
        parser.error("duplicate boot identity")
    output = args.output.resolve()
    output.mkdir(mode=0o700)
    # Apply the product INSTALL standing-chain predicate to a private fixture.
    fixture = output / "fixture"
    base = fixture / "data_persist/mx5-aa-dr"
    base.mkdir(parents=True)
    (base / "installed.txt").touch()
    (fixture / ".mx5dr-fixture").touch()
    boot_file = fixture / "proc/sys/kernel/random/boot_id"
    boot_file.parent.mkdir(parents=True)
    store = base / "logs"
    if args.seed:
        if not args.seed.is_dir():
            parser.error("seed directory missing")
        copy_store(args.seed, store)
    else:
        store.mkdir()
    for b, identity in zip(boots, ids):
        number = b["number"]
        work = output / str(number)
        work.mkdir()
        trip = (manifest.parent / b["trip"]).resolve()
        cmd = [str(args.binary.resolve()), "--trip", str(trip), "--boot-id", identity,
               "--real-only", "--motion-fence", "runtime", "--reverse-fence", "runtime",
               "--g3", "on", "--g3-garage", "on", "--g3-send", "on", "--g3-store", str(store),
               "--g3-out", "g3.jsonl", "--g3-send-out", "sends.jsonl", "--payload-out", "payload"]
        if args.garage_reference is not None:
            cmd += ["--garage-reference", args.garage_reference]
        if args.map:
            cmd += ["--map", str(args.map.resolve())]
        incoming = park(store)
        with (work / "replay.log").open("w") as log:
            subprocess.run(cmd, cwd=work, stdout=log, stderr=subprocess.STDOUT, check=True)
        install = None
        if b.get("install"):
            boot_file.write_text(identity + "\n")
            result = subprocess.run(["sh", "-c", '. "$1"; if g3_chain_standing; then echo keep; '
                                     'else remove_entry "$BASE/logs/g3-last-start"; echo clear; fi',
                                     "install", str(PRODUCT / "packaging/common.sh")],
                                    env=dict(os.environ, MX5DR_FIXTURE_ROOT=str(fixture)),
                                    capture_output=True, text=True, check=True)
            install = result.stdout.strip()
        copy_store(store, work / "store")
        with (work / "sends.jsonl").open() as sends:
            before_fix = 0
            for line in sends:
                row = json.loads(line)
                if row["utc"] and row["mode"] in (1, 2):
                    break
                before_fix += bool(row.get("g3_bearing") or row["choice"] == 6)
        print(json.dumps(dict(number=number, incoming=incoming, outgoing=park(store),
                              install=install, pre_fix_sends=before_fix)), flush=True)


if __name__ == "__main__":
    main()
