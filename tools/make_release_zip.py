#!/usr/bin/env python3
"""Build the private release ZIP: unzip onto a FAT32 USB root, insert the stick, press buttons.

ZIP layout (USB root):
  $(...).up, CMUTUNE.ID, jci-autoupdate   the only USB entry: starts cmutune/touch.sh on insert
  cmutune/                                touch front end, menu engine, runtime, car-side editors and
                                          recipes (no OEM file inside; the car edits its own files)
  CMUTUNE_START_KO.md                     field procedure
  <mazda-aa-dr bundle files>              optional (--mx5dr-zip, 1.0.4 or newer), at the root where its trial expects
                                          them, byte-identical (SHA256SUMS included) except that its own
                                          .up entry is left out: one entry per stick; its screen opens from
                                          the MX5 AA DR button.
What this build assumes about mazda-aa-dr (keep in step with its docs/INTEROP_KO.md, contract 1):
a release ZIP with a .sha256 beside it, exactly one root .up entry, a SHA256SUMS listing every other
file, touch.sh + trial + rebaseline.sh at the root (rebaseline.sh --version prints contract=1), and
one version in bundle-version, build-info.json "version" and the file name. Bundles whose SHA256SUMS lists the .up entry (v1.0.2 and older; their
own manifest check rejects that line) are refused. A bundle older than mazda-aa-dr's latest release
only warns: pick the combination deliberately and name it in the release notes.
The recipes quote short anchor lines of Mazda/JCI files: attach the ZIP only to a PRIVATE repository
release until that is decided otherwise.
Usage: make_release_zip.py --car-sm DIR --rootfs DIR [--mx5dr-zip Z] --out cmutune-vX.Y.Z.zip
"""
import argparse, hashlib, json, os, re, subprocess, sys, tempfile, zipfile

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


MX5DR_REPO = 'junoh-moon/mazda-aa-dr'
VERSION = re.compile(r'^(\d+)\.(\d+)\.(\d+)(?:-rc\.(\d+))?$')


def version_key(v):
    """'1.0.4' > '1.0.4-rc.2' > '1.0.4-rc.1' > '1.0.3' (mazda-aa-dr's version rule)."""
    m = VERSION.match(v)
    if not m:
        raise SystemExit(f'not a mazda-aa-dr version: {v!r}')
    a, b, c, rc = m.groups()
    return (int(a), int(b), int(c), int(rc) if rc is not None else float('inf'))


CONTRACT = 'contract=1'   # mazda-aa-dr docs/INTEROP_KO.md; car/touch.sh speaks this one


def mx5dr_version(path, out):
    """The three version marks (contract 1) must agree: bundle-version (read on the car),
    build-info.json "version" and the release file name."""
    m = re.match(r'^mazda-aa-dr-v(.+)\.zip$', os.path.basename(path))
    named = m.group(1) if m else None
    info = json.loads(out['build-info.json']) if 'build-info.json' in out else {}
    stated = info.get('version')
    raw = out.get('bundle-version', b'').decode()
    bundle = raw.strip() if raw.count('\n') <= 1 and raw.endswith('\n') else None
    if not stated or not raw:
        raise SystemExit(f'{path}: no bundle-version / build-info.json "version": car/touch.sh needs '
                         'mazda-aa-dr 1.0.4 or newer (rebaseline.sh, contract 1)')
    if bundle is None:
        raise SystemExit(f'{path}: bundle-version must be exactly one line')
    if named is None or len({stated, bundle, named}) != 1:
        raise SystemExit(f'{path}: version marks disagree: bundle-version {bundle!r}, '
                         f'build-info.json {stated!r}, file name {named!r}')
    version_key(stated)
    return stated


def mx5dr_contract(out):
    """Run the bundled rebaseline.sh --version (it only prints) and require contract 1."""
    if 'rebaseline.sh' not in out:
        raise SystemExit('mazda-aa-dr bundle has no root rebaseline.sh (contract 1)')
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, 'rebaseline.sh')
        open(p, 'wb').write(out['rebaseline.sh'])
        r = subprocess.run(['sh', p, '--version'], capture_output=True, text=True, timeout=30,
                           stdin=subprocess.DEVNULL, cwd=d)
    if r.returncode != 0 or r.stdout.strip() != CONTRACT:
        raise SystemExit(f'mazda-aa-dr rebaseline.sh --version gave {r.stdout.strip()!r} '
                         f'(exit {r.returncode}); car/touch.sh needs {CONTRACT}')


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
    if 'SHA256SUMS' not in out:
        raise SystemExit('mazda-aa-dr bundle has no SHA256SUMS')
    entries = [n for n in out if n.endswith('.up')]
    if len(entries) != 1 or '/' in entries[0]:
        raise SystemExit(f'expected exactly one root .up entry in mazda-aa-dr, found {entries}')
    listed = set()
    for line in out['SHA256SUMS'].decode().splitlines():
        digest, rel = line.split(None, 1)
        if not VALID_PATH.match(rel) or rel.endswith('.up'):
            raise SystemExit(f'mazda-aa-dr SHA256SUMS lists {rel!r}: its own check refuses that line '
                             '(v1.0.2 and older); bundle v1.0.3 or newer')
        if rel in listed:
            raise SystemExit(f'mazda-aa-dr SHA256SUMS lists {rel} twice')
        if rel not in out or sha256(out[rel]) != digest:
            raise SystemExit(f'mazda-aa-dr SHA256SUMS mismatch: {rel}')
        listed.add(rel)
    unlisted = sorted(set(out) - listed - {'SHA256SUMS'} - set(entries))
    if unlisted:
        raise SystemExit(f'mazda-aa-dr files missing from its SHA256SUMS: {unlisted}')
    for touch in ('touch.sh', 'trial'):
        if touch not in out:
            raise SystemExit(f'mazda-aa-dr bundle has no root {touch}')
    version = mx5dr_version(path, out)
    mx5dr_contract(out)
    del out[entries[0]]
    return out, entries, version, want


def latest_mx5dr():
    """Latest non-prerelease tag without the v, or None when GitHub cannot be asked."""
    try:
        r = subprocess.run(['gh', 'release', 'list', '-R', MX5DR_REPO, '--exclude-pre-releases', '--exclude-drafts',
                            '-L', '1', '--json', 'tagName', '-q', '.[0].tagName'],
                           capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.TimeoutExpired):
        return None
    tag = r.stdout.strip()
    if r.returncode != 0 or not tag.startswith('v') or not VERSION.match(tag[1:]):
        return None
    return tag[1:]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--car-sm', required=True)
    ap.add_argument('--rootfs', required=True)
    ap.add_argument('--mx5dr-zip')
    ap.add_argument('--arm-cc', required=True, help='ARM cross compiler for the Meters daemon (see build_package.py)')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    make_entry.check_name()
    files = {}  # arc -> (bytes, mode)
    with tempfile.TemporaryDirectory() as tmp:
        pkg = os.path.join(tmp, 'cmutune')
        subprocess.run([sys.executable, os.path.join(REPO, 'tools/build_package.py'),
                        '--car-sm', a.car_sm, '--rootfs', a.rootfs, '--out', pkg, '--arm-cc', a.arm_cc], check=True)
        if not os.access(os.path.join(pkg, 'meters/cmumetersd'), os.X_OK):
            raise SystemExit('package has no Meters daemon: not releasable')
        for root, dirs, fs in os.walk(pkg):
            for f in fs:
                p = os.path.join(root, f)
                files['cmutune/' + os.path.relpath(p, pkg)] = (open(p, 'rb').read(), 0o755 if os.access(p, os.X_OK) else 0o644)
    if a.mx5dr_zip:
        members, dropped, mx5dr_ver, mx5dr_sum = mx5dr_members(a.mx5dr_zip)
        print(f'mazda-aa-dr: {len(members)} files, left out {len(dropped)} entry file(s)')
        latest = latest_mx5dr()
        if latest is None:
            print(f'WARNING: could not ask GitHub for the latest {MX5DR_REPO} release', file=sys.stderr)
        elif version_key(mx5dr_ver) < version_key(latest):
            print(f'WARNING: bundling mazda-aa-dr {mx5dr_ver}; latest release is {latest}', file=sys.stderr)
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
    if a.mx5dr_zip:
        commit = json.loads(members.get('build-info.json', b'{}')).get('source_commit', 'unknown')
        print(f'release notes: bundled mazda-aa-dr v{mx5dr_ver} (commit {commit}), '
              f'{os.path.basename(a.mx5dr_zip)} sha256 {mx5dr_sum}')


if __name__ == '__main__':
    main()
