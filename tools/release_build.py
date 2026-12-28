#!/usr/bin/env python3
"""Build the single release USB ZIP (README.md "릴리즈 절차"): cmu-tune, aa-dr and the pinned
third-party payloads from one commit, plus a release-notes draft.

  release_build.py --version 1.1.0 --car-sm DIR --rootfs DIR --arm-cc CC \\
                   --mx5dr-zip mazda-aa-dr-vX.Y.Z.zip --out DIR [--cache DIR] [--prev-tag vA.B.C]

Writes into --out (a new directory): mazda-cmu-tune-v<version>.zip, its .sha256 and
RELEASE_NOTES.md. Nothing is published.

aa-dr: only the "unchanged" path exists. The bundled aa-dr ZIP must be the verified release
of exactly the aa-dr in this tree (make_release_zip.py refuses any drift). Building and gating a
changed aa-dr in this flow is not implemented yet; until then release aa-dr first.
"""
import argparse, io, json, os, re, shutil, subprocess, sys, tempfile, urllib.request, zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'tools'))
import make_release_zip as mrz  # noqa: E402

RELEASE_VERSION = re.compile(r'^\d+\.\d+\.\d+$')
TEST_VERSION = re.compile(r'^\d+\.\d+\.\d+\.[1-9]\d*$')   # a test build: never tagged (README.md "시험판")
ZIP_NAME = 'mazda-cmu-tune-v{}.zip'
RELEASES_URL = 'https://github.com/junoh-moon/mazda-cmu-tune/releases/download'   # release.conf GITHUB_REPO
RELEASES_API = 'https://api.github.com/repos/junoh-moon/mazda-cmu-tune/releases'   # its list of releases

# Third-party payloads, fetched at build time and pinned by sha256. Nothing of them is kept in Git.
THIRD_PARTY = [
    dict(name='touchtune', version='1.2.1', license='GPL-3.0-or-later',
         source='https://github.com/Miatafy/TouchTune',
         url='https://github.com/Miatafy/TouchTune/releases/download/v1.2.1/TouchTune-1.2.1.zip',
         sha256='3397a541aacebb1c0a4476c12eeb3479a643990ba67521745c7de47ad072dc68'),
    dict(name='oem-aa-mod', version='0.10.0', license='AGPL-3.0',
         source='https://github.com/VitaliyKurokhtin/oem-aa-mod/tree/0.10.0',
         url='https://github.com/VitaliyKurokhtin/oem-aa-mod/releases/download/0.10.0/oem-aa-mod-0.10.0.zip',
         sha256='ba7a0c285269a87e8a199e38517de05da749a67df7ca016abb6d15e65112dc6a'),
    # The oem-aa-mod release assets carry no license file; ship the repository's at that tag.
    dict(name='oem-aa-mod-license', version='0.10.0', license='AGPL-3.0', source='',
         url='https://raw.githubusercontent.com/VitaliyKurokhtin/oem-aa-mod/0.10.0/LICENSE',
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


sha256 = mrz.sha256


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
            'Bundled unmodified by mazda-cmu-tune.\n')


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
    '1.0.7': 'e4a42e77fb0ed1fac684e5868ca7db00fc2599b0c18504331d065317e819f2f7',
    '1.0.8': 'c3a8ac9a51188c7e6cc4aa99445f8dab9afedfbe6a2407a4eb94fc6c36b24739',
    '1.0.9': '1f84224de909a136dbc5520a8ecace5a73fb9e4a81ab933b59a35f8473b80ae0',
    '1.0.10': '2d9f683d1a09236003eec902a794686b83663ce6b0e5eb1d6cf6fbc136f6ea76',
    '1.0.11': '873f5afbe084a22cac2e4a76cc3b6d1332966258f76fc5d6542c97600f556f2b',
    '1.0.12': '9e3744573425ee9f4c1e958089594b65d113397999c043663f25aa4426405440',
    '1.0.13': 'fb7e140d07eb779a0c6559afd826a36c73f1ecb2dee1ac7f33820af745e643ba',
    '1.0.14': '3c347f98f66234c3e0431ead842ea7410b0f0fc02390a07f4f446654c7bc3348',
    '1.0.15': '2144aab06effbc5edc6fb37b3002c8c8e8b564d0d146b301541569499a28f6df',
    '1.0.16': '6a765a68811e19993c5a262b79a219c063d281c4bb8183f95ad6ca53e3b62836',
    '1.0.17': '781d8244d971e9a33420912ebf3e438887f66dfccf5220a3e049bc00d7ccd46e',
    '1.0.19': '20c7e504b6e51dcfff387683f86c02142432d5af501b59cafecfa5eac327f445',
    '1.0.20': '03586a986affc247296417a5329e2769669056273b0d146e09be02659e0890c5',
    '1.0.21': '7ca5669b69b866c5870dcde961a772705fb5069e7ea6721cbb0a3acb9a8cccd6',
    '1.0.22': 'c738fbdd1c715ed703f1343032c7ef5291e51d9757f2d372128b5abeb4cf7e87',
    '1.0.23': '89dbab5db4f8a1d6edd0cb00528be8c683c1a190ef3c03d567a9fb9d3c3e0818',
    '1.0.24': '95d0b4c430baba016e1c5d5c2c4bbd567881a64e6680a2ba174440af1c0ba669',
    '1.0.25': '90d3612d56cd4fa20176ee6bc17bfbabb35ce6cabcf57830183d05ecb61de500',
    '1.0.26': '4ab791faa16772bbcdd8d89194817168bdf50e826ef17224b17100770f90b666',
    '1.0.27': 'ceac832a2fc8ed3fdd90ba48de220d698ae78a7890900a946e81bf9fa7cbb890',
    '1.0.28': '2008eaf2ae5e2cf23bb4d4beda1d7f3926bfc6aa8a1c5796e663eb06278b2f28',
}


def tree_state():
    """'' when the working tree matches HEAD. Decides release vs dev build; a release is then built
    from a fresh worktree of the commit, so ignored or hidden edits here never reach it."""
    return git('status', '--porcelain', '--untracked-files=normal').strip()


def git(*args):
    r = subprocess.run(['git', *args], cwd=REPO, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f'git {" ".join(args)}: {r.stderr.strip()}')
    return r.stdout


def release_tags():
    return [t[1:] for t in git('tag', '--list', 'v*').split() if RELEASE_VERSION.match(t[1:])]


def previous_tag(version):
    """Latest release tag vX.Y.Z (cmu-tune's own tags; not aa-dr/...) lower than this version."""
    key = mrz.version_key
    lower = [t for t in release_tags() if key(t) < key(version)]
    return 'v' + max(lower, key=key) if lower else None


def previous_release(version):
    """The previous official release, as its tag: the highest vX.Y.Z below this version among the
    releases GitHub lists as published (not a draft, not a prerelease). Local tags are not asked:
    a worker can lack the newest one, and a tag exists before its release is published."""
    key, found, page = mrz.version_key, [], 1
    while True:
        url = f'{RELEASES_API}?per_page=100&page={page}'
        try:
            with urllib.request.urlopen(url, timeout=120) as r:
                rows = json.load(r)
        except (OSError, ValueError) as e:
            raise SystemExit(f'cannot list the published releases: {url}: {e}')
        found += [r['tag_name'] for r in rows if not r['draft'] and not r['prerelease']
                  and r['tag_name'][:1] == 'v' and RELEASE_VERSION.match(r['tag_name'][1:])]
        if len(rows) < 100:
            break
        page += 1
    lower = [t for t in found if key(t[1:]) < key(version)]
    if not lower:
        raise SystemExit(f'no published release below {version}')
    return max(lower, key=lambda t: key(t[1:]))


def zip_release(path):
    """The release number a release ZIP states for itself (cmutune/build-info.txt)."""
    with zipfile.ZipFile(path) as z:
        info = z.read('cmutune/build-info.txt').decode().splitlines()
    return dict(l.split('=', 1) for l in info if '=' in l).get('release')


def previous_release_zip(version, cache):
    """Path of the ZIP that previous_release(version) published, for the upgrade test
    (tests/e2e_release_test.py). Fetched once into the cache directory with the asset's own
    .sha256; a ZIP that does not match it, or that states another release number, is refused."""
    tag = previous_release(version)
    path = os.path.join(cache, ZIP_NAME.format(tag[1:]))
    for p in (path, path + '.sha256'):
        if os.path.exists(p):
            continue
        url = f'{RELEASES_URL}/{tag}/{os.path.basename(p)}'
        try:
            with urllib.request.urlopen(url, timeout=120) as r:
                data = r.read()
        except OSError as e:
            raise SystemExit(f'cannot fetch the previous release {tag}: {url}: {e}')
        os.makedirs(cache, exist_ok=True)
        with open(p + '.partial', 'wb') as f:
            f.write(data)
        os.replace(p + '.partial', p)
    if sha256(open(path, 'rb').read()) != open(path + '.sha256').read().split()[0]:
        raise SystemExit(f'{path} does not match its .sha256')
    if zip_release(path) != tag[1:]:
        raise SystemExit(f'{path} states release={zip_release(path)}, not {tag[1:]}')
    return path


def newest_tag():
    tags = release_tags()
    return 'v' + max(tags, key=mrz.version_key) if tags else None


def next_versions(version):
    """The official numbers that may follow X.Y.Z: the next patch, minor or major number."""
    a, b, c = (int(x) for x in version.split('.'))
    return (f'{a}.{b}.{c + 1}', f'{a}.{b + 1}.0', f'{a + 1}.0.0')


def aadr_pins(bundle, published=None):
    """The pins an AA DR bundle-version is compared with, oldest first. An official number is compared
    with official pins only: a kept test pin (1.0.25.1) never stands for an official number, so it neither
    makes 1.0.25 older nor pins 1.0.26. A test number is compared with every pin."""
    published = AA_DR_PUBLISHED if published is None else published
    return sorted((p for p in published if TEST_VERSION.match(bundle) or RELEASE_VERSION.match(p)),
                  key=mrz.version_key)


def changed_since(tag):
    """Whether each component's shipped inputs differ between tag and HEAD: CMU TUNE's as for its
    version bump, AA DR's with the wireless payload's (the release bundle carries waa/)."""
    def differs(*paths):
        return bool(git('diff', '--name-only', tag, 'HEAD', '--', *paths).strip())
    return {'CMU TUNE': differs(*CMUTUNE_SHIPPED, *CMUTUNE_NOT_SHIPPED),
            'AA DR': differs(*mrz.MX5DR_SHIPPED, *mrz.WAA_SHIPPED)}


def component_rule(name, v, prev, changed=None):
    """The numbering rule (version_rule) for one component on its own, '' when kept: v is prev (its
    version in the newest release; None: unknown), the next official number, or a test of prev
    (<prev>.<n>, n 1 or more) when its shipped inputs changed since then (changed: None unknown).
    release.sh applies it to AA DR before the gates and the pin."""
    if v == prev:
        return ''
    if RELEASE_VERSION.match(v):
        if not prev or not RELEASE_VERSION.match(prev) or v in next_versions(prev):
            return ''
        return f'{name} {v} does not follow {prev}: {prev}, {" or ".join(next_versions(prev))}, or a test {prev}.<n>'
    if changed is False:
        return f'{name} {v} is refused: its shipped inputs are unchanged since the newest release, so it keeps {prev}'
    if TEST_VERSION.match(v) and (prev is None or v.rsplit('.', 1)[0] == prev):
        return ''
    return f'{name} {v} is outside the rule: keep {prev}, use the next number, or test it as {prev}.<n> with n 1 or more, no leading zero'


def test_pair_rule(cmutune, aadr):
    """'' unless both version files hold test numbers with different N: no test build X.Y.Z.N carries
    both (version_rule), so release.sh refuses the pair before the AA DR gates and the pin."""
    if TEST_VERSION.match(cmutune) and TEST_VERSION.match(aadr) and cmutune.rsplit('.', 1)[1] != aadr.rsplit('.', 1)[1]:
        return (f'AA DR {aadr} and CMU TUNE {cmutune} are tests with different numbers; '
                f'a test build X.Y.Z.N gives both the same .N')
    return ''


def version_rule(version, newest, cmutune, cmutune_prev, aadr, aadr_prev, changed=None):
    """The numbering rule (README.md "시험판"), '' when kept. An official release X.Y.Z is the next
    number after the newest release and carries official component versions, each the version in
    the newest release (unchanged) or the next one: no number is skipped. A test build is
    <newest release>.<n>, and each of its components keeps the newest release's version or is a test
    of it (<that version>.<n>), so no official number is used up; every <n> is 1 or more (X.Y.Z.0
    sorts with X.Y.Z on the car). cmutune_prev and aadr_prev are the newest release's (None: unknown)."""
    parts = (('CMU TUNE', cmutune, cmutune_prev), ('AA DR', aadr, aadr_prev))
    if RELEASE_VERSION.match(version):
        bad = [f'{n} {v}' for n, v, _ in parts if not RELEASE_VERSION.match(v)]
        if bad:
            return f'official release {version} carries test versions: {", ".join(bad)}'
        if RELEASE_VERSION.match(newest or '') and version not in next_versions(newest):
            return f'official release {version} must follow v{newest}: {" or ".join(next_versions(newest))}'
        bad = [f'{n} {v} (after {prev}: {prev} or {" or ".join(next_versions(prev))})' for n, v, prev in parts
               if prev and RELEASE_VERSION.match(prev) and v != prev and v not in next_versions(prev)]
        return f'official release {version} skips component numbers: {", ".join(bad)}' if bad else ''
    if not TEST_VERSION.match(version):
        return f'release version must be X.Y.Z or a test build X.Y.Z.N (N 1 or more, no leading zero): {version!r}'
    if version.rsplit('.', 1)[0] != newest:
        return f'test build {version} must be v{newest}.<n> (the newest release)'
    # a component changed since the newest release is <its version there>.N with the test build's own N,
    # so a later test build never repeats a number the car already holds (car/touch.sh skips the same
    # number); an unchanged one keeps its version (changed: {name: bool}, None or a missing name unknown)
    n = version.rsplit('.', 1)[1]

    def allowed(name, prev):
        c = (changed or {}).get(name)
        return {prev} if c is False else {f'{prev}.{n}'} if c else {prev, f'{prev}.{n}'}
    bad = [f'{name} {v}' for name, v, prev in parts
           if (v not in allowed(name, prev) if prev else not (TEST_VERSION.match(v) and v.rsplit('.', 1)[1] == n))]
    return (f'test build {version} has component numbers outside the rule: {", ".join(bad)} (a component '
            f'changed since v{newest} is <its v{newest} version>.{n}, an unchanged one keeps that version)') if bad else ''


def file_at(rev, path):
    r = subprocess.run(['git', 'show', f'{rev}:{path}'], cwd=REPO, capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None


def aadr_changes(base, head='HEAD'):
    """aa-dr part of the notes, judged by the shipped inputs, not by the commit list: a range
    can hold commits that a later revert cancelled (the unreleased candidates before v1.1.0)."""
    shipped = list(mrz.MX5DR_SHIPPED)
    if not git('diff', '--name-only', base, head, '--', *shipped).strip():
        other = len(git('log', '--no-merges', '--format=%h', f'{base}..{head}', '--', 'aa-dr').split())
        return (f'- No product change: the shipped AA DR inputs are identical to {base}.\n'
                f'- Repository-only commits under aa-dr/ (docs, tests, tooling): {other}')
    return changes(base, shipped, head=head)


def changes(prev, paths, exclude=(), head='HEAD'):
    spec = [*paths, *(f':(exclude){e}' for e in exclude)]
    out = git('log', '--no-merges', '--format=- %s (%h)', f'{prev}..{head}', '--', *spec).strip()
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
                   'tools/sm_optimize.py', 'tools/make_entry.py')
# folder notes inside those inputs that never reach the car (exact paths: meters/gui ships whole)
CMUTUNE_NOT_SHIPPED = tuple(':(exclude)' + p for p in ('car/README.md', 'car/radio/README.md', 'meters/README.md',
                                                       'patches/README.md'))


def cmutune_version_at(rev):
    """tools/build_package.py VERSION at rev, a plain string in either quote style; None otherwise."""
    m = re.search(r"""^VERSION = (['"])([^'"]+)\1[ \t]*(#.*)?$""", git('show', f'{rev}:tools/build_package.py'), re.M)
    return m.group(2) if m else None


def notes(version, prev, cmutune_version, mx5dr_version, mx5dr_line, payload_items, zip_name, zip_sha, commit, dirty):
    third = '\n'.join(f"| {p['name']} | {p['version']} | {p['license']} | `{p['sha256']}` |"
                      for p in payload_items if p['name'] != 'oem-aa-mod-license')
    base = aadr_base(prev, mx5dr_version)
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
{changes(prev, ['.'], exclude=['aa-dr'], head=commit)}

### AA DR (since {base})
{aadr_changes(base, commit)}

## Gates
TODO: fill in from the gate run (CI_SUMMARY.txt, aa-dr SUMMARY.txt).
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

    if not (RELEASE_VERSION.match(a.version) or TEST_VERSION.match(a.version)):
        raise SystemExit(f'release version must be X.Y.Z or a test build X.Y.Z.N: {a.version!r}')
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
    if git('diff', '--name-only', prev, 'HEAD', '--', *CMUTUNE_SHIPPED, *CMUTUNE_NOT_SHIPPED).strip() and \
            cmutune_version == cmutune_version_at(prev):
        raise SystemExit(f'CMU TUNE inputs changed since {prev} but tools/build_package.py VERSION is still '
                         f'{cmutune_version}: cars on that version would keep the old code')
    # the bundled AA DR's version is in its name (make_release_zip.py checks it against the bundle)
    named = re.match(r'^mazda-aa-dr-v(.+)\.zip$', os.path.basename(a.mx5dr_zip))
    if not named:
        raise SystemExit(f'--mx5dr-zip is not named mazda-aa-dr-v<version>.zip: {a.mx5dr_zip}')
    newest = newest_tag() or 'v'
    problem = version_rule(a.version, newest[1:], cmutune_version, cmutune_version_at(newest),
                           named.group(1), file_at(newest, 'aa-dr/packaging/bundle-version'),
                           changed_since(newest) if newest != 'v' else None)
    if problem:
        raise SystemExit(problem)
    commit = git('rev-parse', 'HEAD').strip()
    # what the car will record: a dirty build gets a version below the release that still grows
    # with every build (ver_lt compares the number after -dev.)
    # minutes since 1970: 8 digits, fits car/touch.sh ver_lt (9-digit fields) and grows per build
    built_version = f'{cmutune_version}-dev.{int(__import__("time").time()) // 60}' if dirty else cmutune_version

    mx5dr_sha = sha256(open(a.mx5dr_zip, 'rb').read())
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
        # this repository's license travels with the code it covers
        extra['LICENSE.txt'] = (open(os.path.join(src, 'LICENSE'), 'rb').read(), 0o644)
        cc_path = a.arm_cc if os.sep in a.arm_cc else (shutil.which(a.arm_cc) or '')
        if not os.path.isfile(cc_path):
            raise SystemExit(f'--arm-cc {a.arm_cc!r} not found')
        cc = subprocess.run([cc_path, '-dumpversion'], capture_output=True, text=True).stdout.strip()
        if not cc:
            raise SystemExit(f'--arm-cc {cc_path} -dumpversion gave nothing')
        cc_sha = sha256(open(cc_path, 'rb').read())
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
    mx5dr_line = f'{mx5dr_version} (commit {m.group(2)[:12]}, ZIP sha256 {mx5dr_sha})'
    # what was packed is what was hashed above, and a release packs the published ZIP of that version
    if m.group(3) != mx5dr_sha or (not dirty and AA_DR_PUBLISHED.get(mx5dr_version) != mx5dr_sha):
        os.remove(zip_path); os.remove(zip_path + '.sha256')
        raise SystemExit(f'bundled AA DR {mx5dr_version} (sha256 {m.group(3)}) is not the published ZIP of '
                         f'that version (AA_DR_PUBLISHED); the ZIP was deleted')
    zip_sha = open(zip_path + '.sha256').read().split()[0]
    with open(os.path.join(a.out, 'RELEASE_NOTES.md'), 'w') as f:
        f.write(notes(a.version, prev, built_version, mx5dr_version, mx5dr_line, THIRD_PARTY,
                      os.path.basename(zip_path), zip_sha, commit, bool(dirty)))
    print(f'{zip_path}\nsha256 {zip_sha}\nnotes {os.path.join(a.out, "RELEASE_NOTES.md")} (previous {prev})')


if __name__ == '__main__':
    main()
