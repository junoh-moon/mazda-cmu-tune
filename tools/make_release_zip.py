#!/usr/bin/env python3
"""Build the private release ZIP: unzip onto a FAT32 USB root, insert the stick, press buttons.

ZIP layout (USB root):
  $(...).up, CMUTUNE.ID, jci-autoupdate   the only USB entry: starts cmutune/touch.sh on insert
  cmutune/                                touch front end, menu engine, runtime, OEM-derived payloads
  CMUTUNE_START_KO.md                     field procedure
  <mazda-aa-dr bundle files>              optional (--mx5dr-zip), at the root where its trial expects
                                          them, byte-identical except:
    - its own .up entry is left out (one entry per stick; its screen opens from the MX5 AA DR button)
    - SHA256SUMS drops the .up line, which mazda-aa-dr v1.0.2's own manifest check rejects as an
      invalid path (so its installer could not run); every remaining line is verified here.
The payloads are derived from Mazda/JCI firmware: attach the ZIP only to a PRIVATE repository release.
Usage: make_release_zip.py --car-sm DIR --rootfs DIR [--mx5dr-zip Z] --out cmutune-vX.Y.Z.zip
"""
import argparse, hashlib, os, re, subprocess, sys, tempfile, zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'tools'))
import make_entry  # noqa: E402

FIXED_TIME = (2026, 1, 1, 0, 0, 0)
VALID_PATH = re.compile(r'^[A-Za-z0-9_./-]+$')  # mazda-aa-dr verify_bundle_manifest rule


def sha256(b):
    return hashlib.sha256(b).hexdigest()


def put(z, arc, data, mode=0o644):
    info = zipfile.ZipInfo(arc, FIXED_TIME)
    info.compress_type = zipfile.ZIP_DEFLATED
    info.external_attr = mode << 16
    z.writestr(info, data)


def mx5dr_members(path):
    side = path + '.sha256'
    want = open(side).read().split()[0]
    data = open(path, 'rb').read()
    if sha256(data) != want:
        raise SystemExit(f'{path}: sha256 does not match {side}')
    out = {}
    with zipfile.ZipFile(path) as z:
        for n in z.namelist():
            if not n.endswith('/'):
                out[n] = z.read(n)
    sums, dropped = [], []
    for line in out['SHA256SUMS'].decode().splitlines():
        digest, rel = line.split(None, 1)
        if not VALID_PATH.match(rel):
            dropped.append(rel)
            continue
        if rel not in out or sha256(out[rel]) != digest:
            raise SystemExit(f'mazda-aa-dr SHA256SUMS mismatch: {rel}')
        sums.append(line)
    entries = [n for n in out if n.endswith('.up')]
    if dropped != entries:
        raise SystemExit(f'unexpected manifest lines {dropped} vs entries {entries}')
    for n in entries:
        del out[n]
    out['SHA256SUMS'] = ('\n'.join(sums) + '\n').encode()
    return out, entries


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--car-sm', required=True)
    ap.add_argument('--rootfs', required=True)
    ap.add_argument('--mx5dr-zip')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    make_entry.check_name()
    files = {}  # arc -> (bytes, mode)
    with tempfile.TemporaryDirectory() as tmp:
        pkg = os.path.join(tmp, 'cmutune')
        subprocess.run([sys.executable, os.path.join(REPO, 'tools/build_package.py'),
                        '--car-sm', a.car_sm, '--rootfs', a.rootfs, '--out', pkg], check=True)
        for root, dirs, fs in os.walk(pkg):
            for f in fs:
                p = os.path.join(root, f)
                files['cmutune/' + os.path.relpath(p, pkg)] = (open(p, 'rb').read(), 0o755 if os.access(p, os.X_OK) else 0o644)
    if a.mx5dr_zip:
        members, dropped = mx5dr_members(a.mx5dr_zip)
        print(f'mazda-aa-dr: {len(members)} files, left out {len(dropped)} entry file(s)')
        for n, b in members.items():
            if n in files:
                raise SystemExit(f'name clash with mazda-aa-dr: {n}')
            files[n] = (b, 0o644)
    files[make_entry.ENTRY_NAME] = (make_entry.entry_bytes(), 0o644)
    files['CMUTUNE.ID'] = (open(os.path.join(REPO, 'car/CMUTUNE.ID'), 'rb').read(), 0o644)
    if files.get('jci-autoupdate', (b'',))[0] != b'':
        raise SystemExit('jci-autoupdate from mazda-aa-dr is not empty')
    files['jci-autoupdate'] = (b'', 0o644)
    files['CMUTUNE_START_KO.md'] = (open(os.path.join(REPO, 'FIELD_PHASE1_KO.md'), 'rb').read(), 0o644)
    if sum(n.endswith('.up') for n in files) != 1:
        raise SystemExit('the stick must carry exactly one .up entry')
    partial = a.out + '.partial'
    with zipfile.ZipFile(partial, 'w') as z:
        for arc in sorted(files):
            put(z, arc, *files[arc])
    with zipfile.ZipFile(partial) as z:
        if z.testzip():
            raise SystemExit('corrupt ZIP')
    os.replace(partial, a.out)
    digest = sha256(open(a.out, 'rb').read())
    open(a.out + '.sha256', 'w').write(f'{digest}  {os.path.basename(a.out)}\n')
    print(f'{a.out}: {len(files)} files, sha256 {digest}')


if __name__ == '__main__':
    main()
