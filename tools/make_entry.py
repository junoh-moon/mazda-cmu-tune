#!/usr/bin/env python3
"""Write the cmu-tune USB entry (the .up file) into a directory (host only).

The CMU update scanner evaluates the name of a stick's .up archive when the stick is inserted, so
the name is a small shell expression: it runs cmutune/touch.sh from the one mounted stick that
carries CMUTUNE.ID at its root. A file name cannot contain a slash; ${HOME%root} is "/" on the CMU.
CT_ROOT is empty on the car and points at a fixture root in tests.
Same mechanism as mazda-aa-dr's touch route (reference: Miatafy/TouchTune, GPL-3.0-or-later; no
code copied). Unverified on this CMU until the first car run.
Usage: make_entry.py DIR
"""
from pathlib import Path
import sys
import zipfile

ENTRY_NAME = ('$(S=${HOME%root};B=$CT_ROOT;N=0;for D in sda1 sdb1 sdc1 sdd1;do P=$B${S}tmp${S}mnt${S}$D;'
              'M=$P${S}CMUTUNE.ID;[ -f $M ]&&{ N=$((N+1));I=$P${S}cmutune${S}touch.sh;};done;'
              '[ $N = 1 ]&&[ -f $I ]&&sh $I).up')
MEMBERS = ('main_instructions.ini', 'versions.ini')
LAUNCHER = Path(__file__).resolve().parent.parent / 'car' / 'launcher'
ZIP_TIME = (2026, 1, 1, 0, 0, 0)


def entry_bytes():
    import io
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w', zipfile.ZIP_STORED) as archive:
        for name in MEMBERS:
            info = zipfile.ZipInfo(name, date_time=ZIP_TIME)
            info.external_attr = 0o644 << 16
            archive.writestr(info, (LAUNCHER / name).read_bytes())
    return buf.getvalue()


def check_name():
    if '/' in ENTRY_NAME or len(ENTRY_NAME.encode('ascii')) > 200:
        raise SystemExit('ERROR: entry name is not a plain file name of at most 200 bytes')


def main():
    if len(sys.argv) != 2:
        raise SystemExit('Usage: make_entry.py DIR')
    check_name()
    target = Path(sys.argv[1]) / ENTRY_NAME
    target.write_bytes(entry_bytes())


if __name__ == '__main__':
    main()
