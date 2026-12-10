#!/usr/bin/env python3
"""Build the release ZIP for installation from a FAT32 USB stick.

ZIP layout (USB root):
  $(...).up, CMUTUNE.ID, jci-autoupdate   the only USB entry: starts cmutune/touch.sh on insert
  cmutune/                                touch front end, menu engine, runtime, car-side editors and
                                          recipes
  <mazda-aa-dr bundle files>              optional (--mx5dr-zip, 1.0.4 or newer), at the root where its trial expects
                                          them, byte-identical (SHA256SUMS included) except that its own
                                          .up entry is left out: one entry per stick; its screen opens from
                                          the MX5 AA DR button.
What this build assumes about mazda-aa-dr (keep in step with its docs/INTEROP_KO.md, contract 1):
a release ZIP with a .sha256 beside it, exactly one root .up entry, a SHA256SUMS listing every other
file, touch.sh + trial + rebaseline.sh at the root (rebaseline.sh --version prints contract=1), and
one version in bundle-version, build-info.json "version" and the file name. Bundles whose SHA256SUMS lists the .up entry (v1.0.2 and older; their
own manifest check rejects that line) are refused. A bundle older than the latest aa-dr/vX.Y.Z tag
only warns: pick the combination deliberately and name it in the release notes.
mazda-aa-dr lives in aa-dr/ of this repository; its ZIP still comes from its own gated release.
The bundle's build-info source_commit (a standalone hash is translated with
aa-dr/docs/MONOREPO_COMMIT_MAP.txt) must be an ancestor of HEAD, and aa-dr's shipped inputs
(MX5DR_SHIPPED) must not have changed since; --mx5dr-drift-ok bundles such a combination anyway.
Usage: make_release_zip.py --car-sm DIR --rootfs DIR [--mx5dr-zip Z] --out cmutune-vX.Y.Z.zip
"""
import argparse, hashlib, io, json, os, re, subprocess, sys, tempfile, zipfile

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


VERSION = re.compile(r'^(\d+)\.(\d+)\.(\d+)(?:\.(\d+)|-rc\.(\d+))?$')


def version_key(v):
    """'1.0.5' > '1.0.4.2' > '1.0.4.1' > '1.0.4' > '1.0.4-rc.2' > '1.0.4-rc.1' > '1.0.3' (mazda-aa-dr's
    version rule; X.Y.Z.N is a test build, README.md "시험판")."""
    m = VERSION.match(v)
    if not m:
        raise SystemExit(f'not a mazda-aa-dr version: {v!r}')
    a, b, c, n, rc = m.groups()
    return (int(a), int(b), int(c), int(n or 0), int(rc) if rc is not None else float('inf'))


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
    with zipfile.ZipFile(io.BytesIO(data)) as z:   # the bytes just checked, not the path again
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


COMMIT_MAP = os.path.join(REPO, 'aa-dr/docs/MONOREPO_COMMIT_MAP.txt')
# aa-dr inputs that end up in its bundle (compiled or copied as is). Build tooling such as
# make_usb_zip.py or build_arm.py is not shipped, so a change there does not stale a bundle.
MX5DR_SHIPPED = ('aa-dr/src', 'aa-dr/packaging', 'aa-dr/Makefile', 'aa-dr/tools/analyze_logs.py')
# the optional wireless payload's inputs, checked when the bundle carries waa/: aa-dr/tools/build_arm.py
# WIRELESS_INPUTS as git pathspecs (glob: * stays in one directory), so waa/ docs and tests are no drift
WAA_SHIPPED = tuple(':(glob)waa/' + p for p in (
    'Makefile', 'daemon/*.c', 'daemon/*.h', 'daemon/Makefile.inc',
    'shim/Makefile', 'shim/*.c', 'shim/*.h', 'aacfix/Makefile', 'aacfix/*.c',
    'aacfix/aac-selftest.sh', 'aacfix/aac-selftest.aac', 'wpp/*.c', 'wpp/*.h',
    'ap/ap.sh', 'ap/lib.sh'))


def git(*args):
    return subprocess.run(['git', *args], cwd=REPO, capture_output=True, text=True)


def mx5dr_commit_here(source_commit):
    """The bundle's source commit as a commit of this repository: as is when the bundle was built
    in the monorepo, through the git-filter-repo map when it was built in standalone mazda-aa-dr."""
    if not re.fullmatch(r'[0-9a-f]{40}', source_commit or ''):
        raise SystemExit(f'mazda-aa-dr build-info.json has no full source_commit: {source_commit!r}')
    if git('cat-file', '-e', source_commit + '^{commit}').returncode == 0:
        return source_commit
    if os.path.exists(COMMIT_MAP):
        for line in open(COMMIT_MAP):
            old, _, new = line.strip().partition(' ')
            if old == source_commit:
                return new
    raise SystemExit(f'mazda-aa-dr source commit {source_commit} is neither in this repository '
                     f'nor in {os.path.relpath(COMMIT_MAP, REPO)}')


def mx5dr_drift(commit, wireless=False):
    """aa-dr shipped inputs (and, for a bundle with the wireless payload, its waa/ inputs) in this
    checkout that differ from the bundle's commit (tracked changes, committed or not, and new
    untracked files). Empty when the bundle is current."""
    shipped = MX5DR_SHIPPED + (WAA_SHIPPED if wireless else ())
    if git('merge-base', '--is-ancestor', commit, 'HEAD').returncode != 0:
        raise SystemExit(f'mazda-aa-dr bundle commit {commit[:12]} is not an ancestor of HEAD')
    diff = git('diff', '--name-only', commit, '--', *shipped)
    new = git('ls-files', '--others', '--exclude-standard', '--', *shipped)
    if diff.returncode or new.returncode:
        raise SystemExit(f'git could not compare aa-dr with {commit[:12]}: {diff.stderr}{new.stderr}')
    return sorted(set(diff.stdout.split()) | set(new.stdout.split()))


def latest_mx5dr():
    """Latest released mazda-aa-dr version from this repository's aa-dr/vX.Y.Z tags (release
    candidates excluded), or None when there is none."""
    r = git('tag', '--list', 'aa-dr/v*')
    versions = [t[len('aa-dr/v'):] for t in r.stdout.split()
                if VERSION.match(t[len('aa-dr/v'):]) and '-rc.' not in t]
    return max(versions, key=version_key) if versions else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--car-sm', required=True)
    ap.add_argument('--rootfs', required=True)
    ap.add_argument('--mx5dr-zip', help='verified mazda-aa-dr release ZIP (its own release gates), .sha256 beside it')
    ap.add_argument('--mx5dr-drift-ok', action='store_true',
                    help='bundle it even though aa-dr shipped inputs changed since its commit (name it in the notes)')
    ap.add_argument('--add-tree', help='directory whose files are added as is, at their relative paths '
                                       '(release_build.py stages third_party/ here)')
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
        if not os.path.isfile(os.path.join(pkg, 'recipes/wl12xx-diag.grow')):
            raise SystemExit('package has no diagnostic Wi-Fi module recipe: not releasable')
        for root, dirs, fs in os.walk(pkg):
            for f in fs:
                p = os.path.join(root, f)
                files['cmutune/' + os.path.relpath(p, pkg)] = (open(p, 'rb').read(), 0o755 if os.access(p, os.X_OK) else 0o644)
    if a.mx5dr_zip:
        members, dropped, mx5dr_ver, mx5dr_sum = mx5dr_members(a.mx5dr_zip)
        print(f'mazda-aa-dr: {len(members)} files, left out {len(dropped)} entry file(s)')
        info = json.loads(members.get('build-info.json', b'{}'))
        # car/touch.sh accepts an installed AA DR only when rebaseline.sh --check says match, which
        # only a persistent BETA install can say: a one-boot bundle could never install from this stick
        if info.get('default_mode') != 'BETA' or info.get('install_policy') != 'persistent':
            raise SystemExit(f"mazda-aa-dr bundle is {info.get('default_mode')}/{info.get('install_policy')}, "
                             'not a persistent BETA install')
        if info.get('source_modified') is not False:
            raise SystemExit('mazda-aa-dr bundle was not built from a clean commit (build-info source_modified)')
        mx5dr_here = mx5dr_commit_here(info.get('source_commit'))
        drift = mx5dr_drift(mx5dr_here, wireless='waa/payload.sha256' in members)
        if drift:
            shown = ', '.join(drift[:8]) + (' ...' if len(drift) > 8 else '')
            if not a.mx5dr_drift_ok:
                raise SystemExit(f'aa-dr changed since the bundled mazda-aa-dr {mx5dr_ver} '
                                 f'({mx5dr_here[:12]}): {shown}. Release aa-dr first, or pass '
                                 '--mx5dr-drift-ok to bundle this combination deliberately')
            print(f'WARNING: bundling mazda-aa-dr {mx5dr_ver} although aa-dr changed since: {shown}',
                  file=sys.stderr)
        latest = latest_mx5dr()
        if latest is None:
            print('WARNING: no aa-dr/vX.Y.Z release tag in this repository', file=sys.stderr)
        elif version_key(mx5dr_ver) < version_key(latest):
            print(f'WARNING: bundling mazda-aa-dr {mx5dr_ver}; latest release is {latest}', file=sys.stderr)
        for n, b in members.items():
            if n in files:
                raise SystemExit(f'name clash with mazda-aa-dr: {n}')
            files[n] = (b, 0o644)
    if a.add_tree:
        for root, dirs, fs in os.walk(a.add_tree):
            for f in fs:
                p = os.path.join(root, f)
                arc = os.path.relpath(p, a.add_tree).replace(os.sep, '/')
                if arc in files:
                    raise SystemExit(f'name clash with --add-tree: {arc}')
                if arc.endswith('.up'):
                    raise SystemExit(f'--add-tree carries a scanner entry: {arc}')
                files[arc] = (open(p, 'rb').read(), 0o755 if os.access(p, os.X_OK) else 0o644)
    files[make_entry.ENTRY_NAME] = (make_entry.entry_bytes(), 0o644)
    files['CMUTUNE.ID'] = (open(os.path.join(REPO, 'car/CMUTUNE.ID'), 'rb').read(), 0o644)
    if files.get('jci-autoupdate', (b'',))[0] != b'':
        raise SystemExit('jci-autoupdate from mazda-aa-dr is not empty')
    files['jci-autoupdate'] = (b'', 0o644)
    if sum(n.endswith('.up') for n in files) != 1 or any(n.endswith('.up') and '/' in n for n in files):
        raise SystemExit('the stick must carry exactly one .up entry, at its root')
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
        built = info.get('source_commit')
        where = mx5dr_here if mx5dr_here == built else f'{mx5dr_here}, standalone {built}'
        print(f'release notes: bundled mazda-aa-dr v{mx5dr_ver} (commit {where}), '
              f'{os.path.basename(a.mx5dr_zip)} sha256 {mx5dr_sum}')


if __name__ == '__main__':
    main()
