#!/usr/bin/env python3
"""Build the private release ZIP: unzip onto a FAT32 USB root and it is ready.

ZIP layout (USB root):
  mp3/ js/ USB_ENTRY_NOTICE.md   MP3 shell entry (same files as mazda-aa-dr, identical overwrite is harmless)
  cmutune/                       USB menu + runtime + OEM-derived payloads (tools/build_package.py)
  CMUTUNE_START_KO.md            field procedure
The payloads are derived from Mazda/JCI firmware: attach the ZIP only to a PRIVATE repository release.
Usage: make_release_zip.py --car-sm DIR --rootfs DIR --out cmutune-vX.Y.Z.zip
"""
import argparse, hashlib, os, subprocess, sys, tempfile, zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIXED_TIME = (2026, 1, 1, 0, 0, 0)  # stable ZIP bytes for the same inputs


def add(z, src, arc):
    info = zipfile.ZipInfo(arc, FIXED_TIME)
    info.compress_type = zipfile.ZIP_DEFLATED
    info.external_attr = (0o755 if os.access(src, os.X_OK) else 0o644) << 16
    z.writestr(info, open(src, 'rb').read())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--car-sm', required=True)
    ap.add_argument('--rootfs', required=True)
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        pkg = os.path.join(tmp, 'cmutune')
        subprocess.run([sys.executable, os.path.join(REPO, 'tools/build_package.py'),
                        '--car-sm', a.car_sm, '--rootfs', a.rootfs, '--out', pkg], check=True)
        entries = []
        for root, dirs, files in os.walk(pkg):
            dirs.sort()
            for f in sorted(files):
                p = os.path.join(root, f)
                entries.append((p, 'cmutune/' + os.path.relpath(p, pkg)))
        ue = os.path.join(REPO, 'usb-entry')
        for f in sorted(os.listdir(os.path.join(ue, 'mp3'))):
            entries.append((os.path.join(ue, 'mp3', f), 'mp3/' + f))
        entries.append((os.path.join(ue, 'js', 'run.js'), 'js/run.js'))
        entries.append((os.path.join(ue, 'NOTICE.md'), 'USB_ENTRY_NOTICE.md'))
        entries.append((os.path.join(REPO, 'FIELD_PHASE1_KO.md'), 'CMUTUNE_START_KO.md'))
        partial = a.out + '.partial'
        with zipfile.ZipFile(partial, 'w') as z:
            for src, arc in entries:
                add(z, src, arc)
        with zipfile.ZipFile(partial) as z:
            bad = z.testzip()
            if bad:
                raise SystemExit(f'corrupt member {bad}')
            names = z.namelist()
        need = {'cmutune/menu', 'cmutune/lib.sh', 'cmutune/manifest.txt', 'js/run.js', 'mp3/a.mp3'}
        if not need <= set(names):
            raise SystemExit(f'missing {need - set(names)}')
        os.replace(partial, a.out)
    digest = hashlib.sha256(open(a.out, 'rb').read()).hexdigest()
    open(a.out + '.sha256', 'w').write(f'{digest}  {os.path.basename(a.out)}\n')
    print(f'{a.out}: {len(names)} files, sha256 {digest}')


if __name__ == '__main__':
    main()
