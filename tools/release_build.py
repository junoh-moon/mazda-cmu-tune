#!/usr/bin/env python3
"""Build the single release USB ZIP (UNIFIED_RELEASE_KO.md): cmu-tune, aa-dr and the pinned
third-party payloads from one commit, plus a release-notes draft.

  release_build.py --version 1.1.0 --car-sm DIR --rootfs DIR --arm-cc CC \\
                   --mx5dr-zip mazda-aa-dr-vX.Y.Z.zip --out DIR [--cache DIR] [--prev-tag vA.B.C]

Writes into --out (a new directory): mazda-cmu-tune-v<version>.zip, its .sha256 and
RELEASE_NOTES.md. Nothing is published.

aa-dr: only the "unchanged" path exists. The bundled aa-dr ZIP must be the verified release
of exactly the aa-dr in this tree (make_release_zip.py refuses any drift). Building and gating a
changed aa-dr in this flow is not implemented yet; until then release aa-dr first.
"""
import argparse, atexit, hashlib, io, os, re, shutil, subprocess, sys, tempfile, urllib.request, zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'tools'))
import make_release_zip as mrz  # noqa: E402

RELEASE_VERSION = re.compile(r'^\d+\.\d+\.\d+$')
ZIP_NAME = 'mazda-cmu-tune-v{}.zip'

# Third-party payloads, fetched at build time and pinned by sha256. Nothing of them is kept in Git.
THIRD_PARTY = [
    dict(name='touchtune', version='1.2.1', license='GPL-3.0-or-later',
         source='https://github.com/Miatafy/TouchTune',
         url='https://github.com/Miatafy/TouchTune/releases/download/v1.2.1/TouchTune-1.2.1.zip',
         sha256='3397a541aacebb1c0a4476c12eeb3479a643990ba67521745c7de47ad072dc68'),
    dict(name='oem-aa-mod', version='0.9.1', license='AGPL-3.0',
         source='https://github.com/VitaliyKurokhtin/oem-aa-mod/tree/0.9.1',
         url='https://github.com/VitaliyKurokhtin/oem-aa-mod/releases/download/0.9.1/oem-aa-mod-0.9.1.zip',
         sha256='06d5a64dba426a6dd53cdedaee3f533580f7ec37c228f038367989b7dadd9e33'),
    # The oem-aa-mod release assets carry no license file; ship the repository's at that tag.
    dict(name='oem-aa-mod-license', version='0.9.1', license='AGPL-3.0', source='',
         url='https://raw.githubusercontent.com/VitaliyKurokhtin/oem-aa-mod/0.9.1/LICENSE',
         sha256='d8de517917a591daa447d6be28ffb2fac866703e4feb65e86221be9a22d3033a'),
]
# TouchTune is kept whole except a macOS helper with no use on the car. Its payload check
# (PAYLOAD.SHA256) hashes its scanner entry (.up) and empty jci-autoupdate, so both are shipped.
# The entry's name is 253 characters: under third_party/touchtune/ on a Windows-copied stick that
# exceeds the 260-character path limit, so its bytes ship as LAUNCHER.bin and car/drivetouch.sh
# restores the declared name (LAUNCHER.NAME) in a /tmp copy before running TouchTune.
TOUCHTUNE_SKIP = re.compile(r'^macos-usb-eject\.sh$')
TOUCHTUNE_ENTRY = 'LAUNCHER.bin'
OEM_AA_MOD_KEEP = ('libpatch-blmjciaapa.so', 'libpatch-svcjcinavi.so', 'libpatch-aap_service.so',
                   'resources/libpatch.conf', 'resources/aap_system_attributes.xml',
                   'resources/aap_system_attributes_UCP.xml')


def sha256(b):
    return hashlib.sha256(b).hexdigest()


def fetch(item, cache):
    """Bytes of one pinned payload, from the cache directory when present, else downloaded.
    Any digest other than the pin stops the build."""
    path = os.path.join(cache, f"{item['name']}-{item['version']}-{os.path.basename(item['url'])}")
    if os.path.exists(path):
        data = open(path, 'rb').read()
    else:
        with urllib.request.urlopen(item['url'], timeout=120) as r:
            data = r.read()
    if sha256(data) != item['sha256']:
        raise SystemExit(f"{item['name']} {item['version']}: sha256 {sha256(data)} is not the pinned {item['sha256']}")
    if not os.path.exists(path):
        os.makedirs(cache, exist_ok=True)
        with open(path + '.partial', 'wb') as f:
            f.write(data)
        os.replace(path + '.partial', path)
    return data


def source_note(item):
    return (f"{item['name']} {item['version']} ({item['license']})\n"
            f"Source: {item['source']}\nArchive: {item['url']}\nsha256: {item['sha256']}\n"
            'Bundled unmodified by mazda-cmu-tune; see NOTICE.md at the root of this USB.\n')


def stage_third_party(payloads):
    """{arc path: (bytes, mode)} for third_party/ from the fetched payloads."""
    by_name = {p['name']: p for p in THIRD_PARTY}
    files = {}
    with zipfile.ZipFile(io.BytesIO(payloads['touchtune'])) as z:
        names = [n for n in z.namelist() if not n.endswith('/')]
        entries = [n for n in names if n.endswith('.up')]
        if len(entries) != 1 or 'LAUNCHER.NAME' not in names:
            raise SystemExit('TouchTune archive must carry exactly one .up entry and LAUNCHER.NAME')
        if z.read('LAUNCHER.NAME').decode().strip() != entries[0]:
            raise SystemExit('TouchTune .up name differs from LAUNCHER.NAME')
        for n in names:
            if TOUCHTUNE_SKIP.search(n):
                continue
            if '/' in n and not n.startswith(('lib/', 'patches/')):
                raise SystemExit(f'unexpected TouchTune path {n!r}: check the pin')
            arc = TOUCHTUNE_ENTRY if n == entries[0] else n
            files['third_party/touchtune/' + arc] = (z.read(n), 0o755 if n.endswith('.sh') else 0o644)
    for need in ('install-patches.sh', 'LICENSE', 'NOTICE', 'SOURCE.txt', 'PAYLOAD.SHA256', 'TOUCHTUNE.ID',
                 'LAUNCHER.NAME', 'jci-autoupdate'):
        if 'third_party/touchtune/' + need not in files:
            raise SystemExit(f'TouchTune archive has no {need}')
    files['third_party/touchtune/BUNDLED.txt'] = (source_note(by_name['touchtune']).encode(), 0o644)
    item = by_name['oem-aa-mod']
    top = f"oem-aa-mod-{item['version']}/"
    with zipfile.ZipFile(io.BytesIO(payloads['oem-aa-mod'])) as z:
        for rel in OEM_AA_MOD_KEEP:
            try:
                files['third_party/oem-aa-mod/' + rel] = (z.read(top + rel), 0o644)
            except KeyError:
                raise SystemExit(f'oem-aa-mod archive has no {top + rel}')
    files['third_party/oem-aa-mod/LICENSE'] = (payloads['oem-aa-mod-license'], 0o644)
    files['third_party/oem-aa-mod/SOURCE.txt'] = (source_note(item).encode(), 0o644)
    return files


# Published mazda-aa-dr release ZIPs (the release asset's own .sha256). A release bundles one of
# these byte for byte, never a local rebuild: the bundled AA DR is the one its gates ran on.
AA_DR_PUBLISHED = {
    '1.0.6': '0b6c3c64246fd9d907a0dd2cb6af0860f8e79cbe9a90de94994298ae8a0982c7',
}


def tree_state():
    """What makes this checkout differ from HEAD ('' when clean): status lines, plus files whose
    index flags (assume-unchanged / skip-worktree) would hide edits from status."""
    state = git('status', '--porcelain', '--untracked-files=normal').strip()
    # ignored files inside folders the package build copies whole (the Meters GUI) would ship too
    ignored = git('status', '--porcelain', '--ignored', '--untracked-files=all', '--', *CMUTUNE_SHIPPED).splitlines()
    ignored = [l for l in ignored if l.startswith('!!') and '__pycache__' not in l]
    if ignored:
        state = (state + '\n' if state else '') + '\n'.join(f'ignored but shipped: {l[3:]}' for l in ignored)
    flagged = [l[2:] for l in git('ls-files', '-v').splitlines() if l[:1].islower() or l[:1] == 'S']
    if flagged:
        state = (state + '\n' if state else '') + '\n'.join(f'index flag: {f}' for f in flagged)
    return state


def git(*args):
    r = subprocess.run(['git', *args], cwd=REPO, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f'git {" ".join(args)}: {r.stderr.strip()}')
    return r.stdout


def previous_tag(version):
    """Latest release tag vX.Y.Z (cmu-tune's own tags; not aa-dr/...) lower than this version."""
    key = lambda v: tuple(int(x) for x in v.split('.'))
    tags = [t[1:] for t in git('tag', '--list', 'v*').split() if RELEASE_VERSION.match(t[1:])]
    lower = [t for t in tags if key(t) < key(version)]
    return 'v' + max(lower, key=key) if lower else None


def aadr_changes(base):
    """aa-dr part of the notes, judged by the shipped inputs, not by the commit list: a range
    can hold commits that a later revert cancelled (the unreleased candidates before v1.1.0)."""
    shipped = list(mrz.MX5DR_SHIPPED)
    if not git('diff', '--name-only', base, 'HEAD', '--', *shipped).strip():
        other = len(git('log', '--no-merges', '--format=%h', f'{base}..HEAD', '--', 'aa-dr').split())
        return (f'- No product change: the shipped AA DR inputs are identical to {base}.\n'
                f'- Repository-only commits under aa-dr/ (docs, tests, tooling): {other}')
    return changes(base, shipped)


def changes(prev, paths, exclude=()):
    spec = [*paths, *(f':(exclude){e}' for e in exclude)]
    out = git('log', '--no-merges', '--format=- %s (%h)', f'{prev}..HEAD', '--', *spec).strip()
    return out or '- no changes'


def aadr_base(prev, mx5dr_version):
    """Where aa-dr's change list starts: the previous release when it already carried aa-dr/
    (monorepo releases), else the aa-dr release this one bundles (the first monorepo release,
    whose previous tag predates the import of the aa-dr history)."""
    if git('ls-tree', '--name-only', prev, 'aa-dr').strip():
        return prev
    tag = f'aa-dr/v{mx5dr_version}'
    git('rev-parse', '--verify', '-q', tag + '^{commit}')
    return tag


# cmu-tune inputs that reach the car (the package build reads them); a change here needs a new
# tools/build_package.py VERSION, or cars that have the same version keep the old code.
CMUTUNE_SHIPPED = ('car', 'meters', 'patches', 'profiles', 'tools/build_package.py', 'tools/make_recipes.py',
                   'tools/sm_optimize.py', 'tools/make_entry.py', 'FIELD_PHASE1_KO.md')


def cmutune_version_at(rev):
    m = re.search(r"^VERSION = '([^']+)'", git('show', f'{rev}:tools/build_package.py'), re.M)
    return m.group(1) if m else None


def notes(version, prev, cmutune_version, mx5dr_version, mx5dr_line, payload_items, zip_name, zip_sha, commit, dirty):
    third = '\n'.join(f"| {p['name']} | {p['version']} | {p['license']} | `{p['sha256']}` |"
                      for p in payload_items if p['name'] != 'oem-aa-mod-license')
    return f"""# mazda-cmu-tune v{version} (draft)

ZIP `{zip_name}` sha256 `{zip_sha}`
Built from commit `{commit}`{' **with uncommitted changes (development build, not releasable; the car shows -dev)**' if dirty else ''}.

## Components

| Component | Version |
|---|---|
| CMU TUNE | {cmutune_version} |
| AA DR (mazda-aa-dr) | {mx5dr_line} |

## Third-party payloads (installed only when missing)

| Name | Version | License | Archive sha256 |
|---|---|---|---|
{third}

## Changes since {prev}

### CMU TUNE
{changes(prev, ['.'], exclude=['aa-dr'])}

### AA DR (since {aadr_base(prev, mx5dr_version)})
{aadr_changes(aadr_base(prev, mx5dr_version))}

## Gates
TODO: fill in from the gate run (UNIFIED_RELEASE_KO.md section 7).
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--version', required=True)
    ap.add_argument('--car-sm', required=True)
    ap.add_argument('--rootfs', required=True)
    ap.add_argument('--arm-cc', required=True)
    ap.add_argument('--mx5dr-zip', required=True)
    ap.add_argument('--out', required=True, help='new directory for the ZIP, its .sha256 and RELEASE_NOTES.md')
    ap.add_argument('--cache', default=os.path.join(REPO, 'out', 'third-party-cache'))
    ap.add_argument('--prev-tag', help='previous release tag (default: highest vX.Y.Z below --version)')
    ap.add_argument('--allow-dirty', action='store_true', help='development builds only')
    a = ap.parse_args()
    # inputs from outside the repository: absolute, since a clean build runs in a separate checkout
    for k in ('car_sm', 'rootfs', 'mx5dr_zip', 'out', 'cache'):
        setattr(a, k, os.path.abspath(getattr(a, k)))
    if os.sep in a.arm_cc:
        a.arm_cc = os.path.abspath(a.arm_cc)

    if not RELEASE_VERSION.match(a.version):
        raise SystemExit(f'release version must be X.Y.Z: {a.version!r}')
    if os.path.exists(a.out):
        raise SystemExit(f'{a.out} exists: use a new output directory')
    dirty = tree_state()
    if dirty and not a.allow_dirty:
        raise SystemExit('working tree is not clean:\n' + dirty)
    import build_package
    cmutune_version = build_package.VERSION
    prev = a.prev_tag or previous_tag(a.version)
    if prev is None:
        raise SystemExit('no previous release tag; pass --prev-tag')
    if git('diff', '--name-only', prev, 'HEAD', '--', *CMUTUNE_SHIPPED).strip() and \
            cmutune_version == cmutune_version_at(prev):
        raise SystemExit(f'CMU TUNE inputs changed since {prev} but tools/build_package.py VERSION is still '
                         f'{cmutune_version}: cars on that version would keep the old code')
    commit = git('rev-parse', 'HEAD').strip()
    # what the car will record: a dirty build gets a version below the release that still grows
    # with every build (ver_lt compares the number after -dev.)
    # minutes since 1970: 8 digits, fits car/touch.sh ver_lt (9-digit fields) and grows per build
    built_version = f'{cmutune_version}-dev.{int(__import__("time").time()) // 60}' if dirty else cmutune_version

    # the AA DR ZIP is read once into a private copy: what is checked here is what gets packed
    held = tempfile.mkdtemp(prefix='cmutune-aadr-')
    atexit.register(shutil.rmtree, held, True)
    data = open(a.mx5dr_zip, 'rb').read()
    side = open(a.mx5dr_zip + '.sha256', 'rb').read()
    a.mx5dr_zip = os.path.join(held, os.path.basename(a.mx5dr_zip))
    open(a.mx5dr_zip, 'wb').write(data); open(a.mx5dr_zip + '.sha256', 'wb').write(side)
    mx5dr_sha = hashlib.sha256(data).hexdigest()
    if not dirty and mx5dr_sha not in AA_DR_PUBLISHED.values():
        raise SystemExit(f'{a.mx5dr_zip} (sha256 {mx5dr_sha}) is not a published mazda-aa-dr release ZIP '
                         '(AA_DR_PUBLISHED); a release bundles the published one')
    payloads = {p['name']: fetch(p, a.cache) for p in THIRD_PARTY}
    extra = stage_third_party(payloads)

    os.makedirs(a.out)
    zip_path = os.path.join(a.out, ZIP_NAME.format(a.version))
    with tempfile.TemporaryDirectory() as tmp:
        # A release is built from a fresh checkout of the recorded commit, so the ZIP holds that
        # commit's bytes whatever happens to the working tree meanwhile (an edit made and undone
        # during the build would pass any before/after status check). Dev builds use the tree.
        src = REPO
        if not dirty:
            src = os.path.join(tmp, 'src')
            git('worktree', 'add', '--detach', src, commit)
        tree = os.path.join(tmp, 'extra')
        # the first screen's title, and where this build came from (inside the ZIP, not only the notes)
        title = a.version + ('-dev' if dirty else '')
        extra['cmutune/release.txt'] = (f'{title}\n'.encode(), 0o644)
        # this repository's license and notices travel with the code they cover
        extra['LICENSE.txt'] = (open(os.path.join(src, 'LICENSE'), 'rb').read(), 0o644)
        extra['NOTICE.md'] = (open(os.path.join(src, 'NOTICE.md'), 'rb').read(), 0o644)
        cc_path = a.arm_cc if os.sep in a.arm_cc else (shutil.which(a.arm_cc) or '')
        if not os.path.isfile(cc_path):
            raise SystemExit(f'--arm-cc {a.arm_cc!r} not found')
        cc = subprocess.run([cc_path, '-dumpversion'], capture_output=True, text=True).stdout.strip()
        if not cc:
            raise SystemExit(f'--arm-cc {cc_path} -dumpversion gave nothing')
        cc_sha = hashlib.sha256(open(cc_path, 'rb').read()).hexdigest()
        extra['cmutune/build-info.txt'] = (
            f'release={a.version}\ncommit={commit}\ndirty={"yes" if dirty else "no"}\n'
            f'cmutune={built_version}\naa_dr_zip_sha256={mx5dr_sha}\narm_cc={os.path.basename(a.arm_cc)} {cc} sha256={cc_sha}\n'.encode(), 0o644)
        for arc, (data, mode) in extra.items():
            p = os.path.join(tree, arc)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, 'wb') as f:
                f.write(data)
            os.chmod(p, mode)
        env = dict(os.environ)
        env.pop('CMUTUNE_BUILD_VERSION', None)   # only this script decides it, never the caller's shell
        if dirty:   # the car records it below the release version, so the release replaces it later
            env['CMUTUNE_BUILD_VERSION'] = built_version
        try:
            r = subprocess.run([sys.executable, os.path.join(src, 'tools/make_release_zip.py'),
                                '--car-sm', a.car_sm, '--rootfs', a.rootfs, '--arm-cc', a.arm_cc,
                                '--mx5dr-zip', a.mx5dr_zip, '--add-tree', tree, '--out', zip_path],
                               capture_output=True, text=True, env=env, cwd=src)
        finally:
            if src != REPO:
                git('worktree', 'remove', '--force', src)
    sys.stderr.write(r.stderr)
    if r.returncode:
        sys.stdout.write(r.stdout)
        raise SystemExit(f'make_release_zip.py failed ({r.returncode})')
    m = re.search(r'^release notes: bundled mazda-aa-dr v(\S+) \(commit ([0-9a-f]+).*sha256 ([0-9a-f]{64})$',
                  r.stdout, re.M)
    if not m:
        raise SystemExit('make_release_zip.py printed no bundled mazda-aa-dr line')
    mx5dr_version = m.group(1)
    if m.group(3) != mx5dr_sha:   # the child packed other bytes than the ones checked above
        os.remove(zip_path); os.remove(zip_path + '.sha256')
        raise SystemExit(f'make_release_zip.py bundled AA DR sha256 {m.group(3)}, not {mx5dr_sha}; the ZIP was deleted')
    mx5dr_line = f'{mx5dr_version} (commit {m.group(2)[:12]}, ZIP sha256 {mx5dr_sha})'
    if not dirty and AA_DR_PUBLISHED.get(mx5dr_version) != mx5dr_sha:
        os.remove(zip_path); os.remove(zip_path + '.sha256')
        raise SystemExit(f'bundled AA DR reports {mx5dr_version}, but its ZIP is not the published '
                         f'{mx5dr_version}; the ZIP was deleted')
    # nothing may have changed while it was built: the provenance recorded above must still hold
    if git('rev-parse', 'HEAD').strip() != commit or tree_state() != dirty:
        os.remove(zip_path); os.remove(zip_path + '.sha256')
        raise SystemExit('the working tree or HEAD changed while building; the ZIP was deleted. Build again.')
    zip_sha = open(zip_path + '.sha256').read().split()[0]
    with open(os.path.join(a.out, 'RELEASE_NOTES.md'), 'w') as f:
        f.write(notes(a.version, prev, built_version, mx5dr_version, mx5dr_line, THIRD_PARTY,
                      os.path.basename(zip_path), zip_sha, commit, bool(dirty)))
    print(f'{zip_path}\nsha256 {zip_sha}\nnotes {os.path.join(a.out, "RELEASE_NOTES.md")} (previous {prev})')


if __name__ == '__main__':
    main()
