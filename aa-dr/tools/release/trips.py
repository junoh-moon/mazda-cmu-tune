#!/usr/bin/env python3
"""Unpack the four private trips that the AA DR host tests replay (release host stage, host-lib.sh).

Usage: trips.py <car uploads folder> <destination>
       trips.py --sources   (the four bundles, relative to the car uploads folder)
Writes <destination>/trip2, trip3, trip4 (the trace/raw/collector journals of one exported bundle each)
and <destination>/trip6 (the bundle inside trip6-20261010/Archive.zip). The merge gate's selection, the
same as the second review of the GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md); opens only
these four uploads.
"""
import re
import shutil
import sys
import tarfile
import zipfile
from pathlib import Path

LOG = re.compile(r"(?:trace|raw|collector)\.\d+\.jsonl(?:\.gz)?")
TRIPS = {"trip2": "trip2/mx5dr-logs-19700101T000313-16986.tar",
         "trip3": "trip3/mx5dr-logs-19700101T001417-7014.tar",
         "trip4": "trip4/mx5dr-logs-19700101T011341-27517.tar"}
TRIP6 = "trip6-20261010/Archive.zip"


def extract(archive, dest):
    dest.mkdir(parents=True, exist_ok=True)
    for member in archive:
        p = Path(member.name)
        if member.isfile() and p.parent.name == "logs" and LOG.fullmatch(p.name):
            with (dest / p.name).open("wb") as out:
                shutil.copyfileobj(archive.extractfile(member), out)
    if not any(dest.glob("trace.*")):
        sys.exit("trips.py: no trace journal in %s" % dest)


def main():
    if sys.argv[1:] == ["--sources"]:
        print("\n".join(list(TRIPS.values()) + [TRIP6]))
        return
    root, dest = Path(sys.argv[1]), Path(sys.argv[2])
    for name, rel in TRIPS.items():
        with tarfile.open(root / rel, "r|*") as archive:
            extract(archive, dest / name)
    with zipfile.ZipFile(root / TRIP6) as zf:
        inner, = [n for n in zf.namelist() if n.startswith("mx5dr-logs-") and n.endswith(".tar")]
        with zf.open(inner) as stream, tarfile.open(fileobj=stream, mode="r|*") as archive:
            extract(archive, dest / "trip6")
    print("trips: " + " ".join("%s=%d" % (d.name, len(list(d.iterdir()))) for d in sorted(dest.iterdir())))


if __name__ == "__main__":
    main()
