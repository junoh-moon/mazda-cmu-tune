#!/usr/bin/env python3
"""Host checks for tools/release_build.py: pinned third-party payloads, the third_party/ layout,
the previous tag (notes) and the previous published release (upgrade test), and the aa-dr part of
the notes (synthetic archives, Git and a stand-in for the network).
Usage: python3 -I tests/release_build_test.py"""
import hashlib, io, json, os, subprocess, sys, tempfile, zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'tools'))
import release_build as rb  # noqa: E402

ok = bad = 0


def check(name, cond):
    global ok, bad
    print(('PASS ' if cond else 'FAIL ') + name)
    ok, bad = ok + bool(cond), bad + (not cond)


def raises(f, text):
    try:
        f()
    except SystemExit as e:
        return text in str(e)
    return False


def zbytes(files):
    b = io.BytesIO()
    with zipfile.ZipFile(b, 'w') as z:
        for n, d in files.items():
            z.writestr(n, d)
    return b.getvalue()


UP = '$(S=${HOME%root};sh x).up'
TT = {UP: b'entry', 'jci-autoupdate': b'', 'macos-usb-eject.sh': b'mac', 'LAUNCHER.NAME': UP.encode() + b'\n',
      'LICENSE': b'GPL', 'NOTICE': b'notice', 'PAYLOAD.SHA256': b'sums', 'SOURCE.txt': b'src',
      'TOUCHTUNE.ID': b'id', 'VERSION': b'1.2.1\n', 'install-patches.sh': b'#!/bin/sh\n',
      'lib/touchtune-helpers.sh': b'h', 'patches/touch-while-driving.sh': b'p'}
OEM_TOP = 'oem-aa-mod-' + next(p['version'] for p in rb.THIRD_PARTY if p['name'] == 'oem-aa-mod')
OEM = {f'{OEM_TOP}/{r}': r.encode() for r in rb.OEM_AA_MOD_KEEP}
OEM[f'{OEM_TOP}/resources/unused.txt'] = b'x'


def payloads(tt=None, oem=None):
    return {'touchtune': zbytes(TT if tt is None else tt), 'oem-aa-mod': zbytes(OEM if oem is None else oem),
            'oem-aa-mod-license': b'AGPL'}


files = rb.stage_third_party(payloads())
names = set(files)
check('TouchTune entry shipped as LAUNCHER.bin (no .up below the root), jci-autoupdate kept, macOS helper left out',
      not any(n.endswith('.up') for n in names) and files['third_party/touchtune/LAUNCHER.bin'][0] == b'entry'
      and 'third_party/touchtune/jci-autoupdate' in names and 'third_party/touchtune/macos-usb-eject.sh' not in names)
tt = {k: v for k, v in TT.items() if k != UP}
check('TouchTune without its .up: refused', raises(lambda: rb.stage_third_party(payloads(tt=tt)), 'exactly one .up'))
tt = dict(TT, **{'LAUNCHER.NAME': b'other.up\n'})
check('TouchTune .up name not the declared one: refused', raises(lambda: rb.stage_third_party(payloads(tt=tt)), 'differs from LAUNCHER.NAME'))
check('TouchTune installer, helpers and license kept',
      {'third_party/touchtune/install-patches.sh', 'third_party/touchtune/lib/touchtune-helpers.sh',
       'third_party/touchtune/patches/touch-while-driving.sh', 'third_party/touchtune/LICENSE',
       'third_party/touchtune/NOTICE', 'third_party/touchtune/SOURCE.txt'} <= names)
check('TouchTune shell scripts executable, others not',
      files['third_party/touchtune/install-patches.sh'][1] == 0o755
      and files['third_party/touchtune/LICENSE'][1] == 0o644)
check('oem-aa-mod: only the kept files, flattened under third_party/oem-aa-mod/',
      {n for n in names if n.startswith('third_party/oem-aa-mod/')} ==
      {'third_party/oem-aa-mod/' + r for r in (*rb.OEM_AA_MOD_KEEP, 'LICENSE', 'SOURCE.txt')})
check('oem-aa-mod license is the fetched AGPL text', files['third_party/oem-aa-mod/LICENSE'][0] == b'AGPL')
check('provenance notes name the pinned sha256',
      rb.THIRD_PARTY[1]['sha256'].encode() in files['third_party/oem-aa-mod/SOURCE.txt'][0]
      and rb.THIRD_PARTY[0]['sha256'].encode() in files['third_party/touchtune/BUNDLED.txt'][0])
tt = dict(TT)
del tt['install-patches.sh']
check('TouchTune without its installer: refused', raises(lambda: rb.stage_third_party(payloads(tt=tt)), 'no install-patches.sh'))
tt = dict(TT, **{'other/x.sh': b'x'})
check('TouchTune with an unknown folder: refused', raises(lambda: rb.stage_third_party(payloads(tt=tt)), 'unexpected TouchTune path'))
oem = {k: v for k, v in OEM.items() if not k.endswith('libpatch-blmjciaapa.so')}
check('oem-aa-mod without libpatch-blmjciaapa.so: refused',
      raises(lambda: rb.stage_third_party(payloads(oem=oem)), 'libpatch-blmjciaapa.so'))

with tempfile.TemporaryDirectory() as cache:
    item = dict(name='demo', version='1', license='MIT', source='s', url='https://example.invalid/demo.zip',
                sha256=hashlib.sha256(b'good').hexdigest())
    path = os.path.join(cache, 'demo-1-demo.zip')
    open(path, 'wb').write(b'good')
    check('pinned payload read from the cache', rb.fetch(item, cache) == b'good')
    open(path, 'wb').write(b'tampered')
    check('cached payload with another digest: refused', raises(lambda: rb.fetch(item, cache), 'not the pinned'))

with tempfile.TemporaryDirectory() as t:
    def g(*args):
        return subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@example.invalid', *args],
                              cwd=t, check=True, capture_output=True, text=True).stdout.strip()

    def write(rel, text):
        p = os.path.join(t, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, 'w').write(text)

    g('init', '-q')
    write('car/touch.sh', 'v0\n')
    g('add', '.')
    g('commit', '-qm', 'cmu-tune 0.7.7')
    g('tag', 'v0.7.7')
    write('aa-dr/src/core.c', 'int x;\n')
    write('aa-dr/docs/a.md', 'doc\n')
    g('add', '.')
    g('commit', '-qm', 'import aa-dr')
    g('tag', 'aa-dr/v1.0.6')
    write('aa-dr/docs/a.md', 'doc 2\n')
    g('commit', '-qam', 'aa-dr docs only')
    rb.REPO = rb.mrz.REPO = t

    check('previous tag: highest vX.Y.Z below the release, aa-dr/ tags ignored',
          rb.previous_tag('1.1.0') == 'v0.7.7' and rb.previous_tag('0.7.7') is None)
    g('tag', 'v0.7.7.1')   # a test build number is never a release
    check('previous tag: a four-part tag is not a release', rb.previous_tag('1.1.0') == 'v0.7.7')
    g('tag', '-d', 'v0.7.7.1')
    # The upgrade test's previous release is what GitHub lists as published, never a local tag (a
    # worker may lack the newest tag, and a tag exists before its release is published); its ZIP is
    # fetched once, checked against its .sha256 and against the release number it states itself.
    g('tag', 'v1.0.5')   # a local tag with no published release

    def listed(tag, draft=False, prerelease=False):
        return {'tag_name': tag, 'draft': draft, 'prerelease': prerelease}
    page = rb.RELEASES_API + '?per_page=100&page='
    releases = [listed('v1.2.0'), listed('v1.1.0'), listed('v1.0.9', draft=True), listed('v1.0.8', prerelease=True),
                listed('v1.0.7.1'), listed('v0.7.7'), listed('v0.7.6'), listed('aa-dr/v1.0.6')]
    asset = rb.RELEASES_URL + '/v0.7.7/mazda-cmu-tune-v0.7.7.zip'

    def published(release):   # a release ZIP as far as this choice reads it, and its .sha256
        z = zbytes({'cmutune/build-info.txt': f'release={release}\ncommit=0\n'})
        return {asset: z, asset + '.sha256': (hashlib.sha256(z).hexdigest() + '  x.zip\n').encode()}
    served = {page + '1': json.dumps(releases).encode(), **published('0.7.7')}
    asked = []

    def urlopen(url, timeout=None):
        asked.append(url)
        if url not in served:
            raise OSError('HTTP Error 404')
        return io.BytesIO(served[url])
    real_urlopen, rb.urllib.request.urlopen = rb.urllib.request.urlopen, urlopen
    check('previous release: the highest published vX.Y.Z below the release (not a draft, a prerelease, a four-part number '
          'or a local tag without a release)', rb.previous_release('1.1.0') == 'v0.7.7' and asked == [page + '1'])
    check('previous release: none below the first one', raises(lambda: rb.previous_release('0.7.6'), 'no published release below'))
    served[page + '1'] = json.dumps([listed(f'v2.0.{n}', prerelease=True) for n in range(100)]).encode()
    served[page + '2'] = json.dumps(releases).encode()
    del asked[:]
    check('previous release: a full page of the list is followed by the next one',
          rb.previous_release('1.1.0') == 'v0.7.7' and asked == [page + '1', page + '2'])
    del served[page + '2']
    check('previous release: a list that cannot be read is refused, naming the address',
          raises(lambda: rb.previous_release('1.1.0'), page + '2'))
    served[page + '1'] = json.dumps(releases).encode()
    with tempfile.TemporaryDirectory() as cache:
        del asked[:]
        z = rb.previous_release_zip('1.1.0', cache)
        check('previous release ZIP: the asset of the previous release, with its .sha256, in the cache',
              z == os.path.join(cache, 'mazda-cmu-tune-v0.7.7.zip') and open(z, 'rb').read() == served[asset]
              and asked == [page + '1', asset, asset + '.sha256'])
        check('previous release ZIP: the second call fetches no file again',
              rb.previous_release_zip('1.1.0', cache) == z and asked[3:] == [page + '1'])
        open(z, 'wb').write(b'cut short')
        check('previous release ZIP: a cached ZIP that is not its .sha256 is refused',
              raises(lambda: rb.previous_release_zip('1.1.0', cache), 'does not match'))
    with tempfile.TemporaryDirectory() as cache:
        served.update(published('0.7.6'))
        check('previous release ZIP: a ZIP whose build-info names another release is refused',
              raises(lambda: rb.previous_release_zip('1.1.0', cache), 'release=0.7.6'))
    with tempfile.TemporaryDirectory() as cache:
        del served[asset]
        check('previous release ZIP: a release without a published ZIP is refused, naming the address',
              raises(lambda: rb.previous_release_zip('1.1.0', cache), asset) and os.listdir(cache) == [])
    g('tag', '-d', 'v1.0.5')
    rb.urllib.request.urlopen = real_urlopen
    check('aa-dr notes base: bundled aa-dr tag when the previous release had no aa-dr/',
          rb.aadr_base('v0.7.7', '1.0.6') == 'aa-dr/v1.0.6')
    check('aa-dr unchanged: notes say so and count repository-only commits',
          'No product change' in rb.aadr_changes('aa-dr/v1.0.6') and ': 1' in rb.aadr_changes('aa-dr/v1.0.6'))
    write('aa-dr/src/core.c', 'int y;\n')
    g('commit', '-qam', 'change core')
    check('aa-dr changed: notes list the product commits', 'change core' in rb.aadr_changes('aa-dr/v1.0.6'))
    g('tag', 'v1.1.0')
    check('aa-dr notes base: previous release once it carries aa-dr/', rb.aadr_base('v1.1.0', '1.0.6') == 'v1.1.0')
    check('aa-dr notes base: missing bundled tag refused', raises(lambda: rb.aadr_base('v0.7.7', '9.9.9'), 'git rev-parse'))
    check('tree state: clean checkout is clean', rb.tree_state() == '')
    write('car/touch.sh', 'edited\n')
    check('tree state: an edit is dirty', 'car/touch.sh' in rb.tree_state())
    g('checkout', '--', 'car/touch.sh')

print(f'{ok}/{ok + bad} passed')
sys.exit(1 if bad else 0)
