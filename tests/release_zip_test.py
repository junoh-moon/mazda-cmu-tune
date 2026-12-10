#!/usr/bin/env python3
"""Host checks for how make_release_zip.py reads a mazda-aa-dr bundle (synthetic ZIPs, no OEM data).
Usage: python3 -I tests/release_zip_test.py"""
import hashlib, json, os, sys, tempfile, zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'tools'))
import make_release_zip as m  # noqa: E402

UP = '$(S=x;sh $I).up'
ok = bad = 0


def check(name, cond):
    global ok, bad
    print(('PASS ' if cond else 'FAIL ') + name)
    ok, bad = ok + bool(cond), bad + (not cond)


REB = b'case "$1" in --version) echo contract=1; exit 0;; esac\necho result=precheck_failed:usage; exit 1\n'


def bundle(d, name='mazda-aa-dr-v1.0.4.zip', files=None, sums=None, extra_sums=(), up=(UP,),
           info='auto', sidecar=None, bv='auto'):
    files = dict(files if files is not None else {'trial': b'T', 'touch.sh': b'S', 'install.sh': b'I',
                                                  'rebaseline.sh': REB})
    m_ = __import__('re').match(r'^mazda-aa-dr-v(.+)\.zip$', name)
    if info == 'auto':
        info = {'version': m_.group(1)} if m_ else None
    if bv == 'auto':
        bv = (m_.group(1) + '\n') if m_ else None
    if info is not None:
        files['build-info.json'] = json.dumps(info).encode()
    if bv is not None:
        files['bundle-version'] = bv.encode()
    if sums is None:
        sums = ''.join(f'{hashlib.sha256(b).hexdigest()}  {n}\n' for n, b in sorted(files.items()))
        sums += ''.join(extra_sums)
    p = os.path.join(d, name)
    with zipfile.ZipFile(p, 'w') as z:
        for n, b in files.items():
            z.writestr(n, b)
        for u in up:
            z.writestr(u, b'')
        z.writestr('SHA256SUMS', sums)
    digest = hashlib.sha256(open(p, 'rb').read()).hexdigest()
    open(p + '.sha256', 'w').write(f'{sidecar or digest}  {name}\n')
    return p, sums


def refused(p, text):
    try:
        m.mx5dr_members(p)
    except SystemExit as e:
        return text in str(e)
    return False


with tempfile.TemporaryDirectory() as t:
    def sub(n):
        d = os.path.join(t, n)
        os.mkdir(d)
        return d

    p, sums = bundle(sub('ok'))
    out, entries, ver, digest = m.mx5dr_members(p)
    check('v1.0.4 layout accepted', entries == [UP] and UP not in out)
    check('SHA256SUMS kept byte for byte', out['SHA256SUMS'] == sums.encode())
    check('version agreed by all three marks', ver == '1.0.4')
    check('sidecar digest returned', digest == open(p + '.sha256').read().split()[0])

    p, _ = bundle(sub('v103'), name='mazda-aa-dr-v1.0.3.zip', info={}, bv=None,
                  files={'trial': b'T', 'touch.sh': b'S'})
    check('v1.0.3 (no version marks, no rebaseline.sh): refused', refused(p, '1.0.4 or newer'))
    p, _ = bundle(sub('clash'), info={'version': '1.0.5'})
    check('build-info disagrees: refused', refused(p, 'version marks disagree'))
    p, _ = bundle(sub('bvclash'), bv='1.0.5\n')
    check('bundle-version disagrees: refused', refused(p, 'version marks disagree'))
    p, _ = bundle(sub('bvtwo'), bv='1.0.4\n1.0.4\n')
    check('bundle-version of two lines: refused', refused(p, 'exactly one line'))
    p, _ = bundle(sub('noname'), name='aa.zip', info={'version': '1.0.4'}, bv='1.0.4\n')
    check('file name without version: refused', refused(p, 'version marks disagree'))
    p, _ = bundle(sub('noreb'), files={'trial': b'T', 'touch.sh': b'S'})
    check('no rebaseline.sh: refused', refused(p, 'no root rebaseline.sh'))
    p, _ = bundle(sub('c2'), files={'trial': b'T', 'touch.sh': b'S', 'rebaseline.sh': b'echo contract=2\n'})
    check('rebaseline.sh speaks another contract: refused', refused(p, 'needs contract=1'))

    p, _ = bundle(sub('old'), extra_sums=(f'{"0" * 64}  {UP}\n',))
    check('manifest listing the .up (v1.0.2): refused', refused(p, 'v1.0.2 and older'))
    p, _ = bundle(sub('twoup'), up=(UP, 'b.up'))
    check('two .up entries: refused', refused(p, 'exactly one root .up'))
    p, _ = bundle(sub('noup'), up=())
    check('no .up entry: refused', refused(p, 'exactly one root .up'))
    p, _ = bundle(sub('side'), sidecar='0' * 64)
    check('outer sha256 mismatch: refused', refused(p, 'does not match'))
    p, _ = bundle(sub('digest'), sums=f'{"0" * 64}  trial\n')
    check('inner digest mismatch: refused', refused(p, 'mismatch: trial'))
    files = {'trial': b'T', 'touch.sh': b'S', 'install.sh': b'I'}
    listed = ''.join(f'{hashlib.sha256(files[n]).hexdigest()}  {n}\n' for n in ('trial', 'touch.sh'))
    p, _ = bundle(sub('unlisted'), files=files, sums=listed, info=None, bv=None)
    check('file missing from SHA256SUMS: refused', refused(p, "install.sh"))
    p, _ = bundle(sub('dup'), extra_sums=(f'{hashlib.sha256(b"T").hexdigest()}  trial\n',))
    check('line listed twice: refused', refused(p, 'twice'))
    p, _ = bundle(sub('notrial'), files={'touch.sh': b'S', 'rebaseline.sh': REB})
    check('no root trial: refused', refused(p, 'no root trial'))

    k = m.version_key
    check('version order', k('1.0.3') < k('1.0.4-rc.1') < k('1.0.4-rc.2') < k('1.0.4') < k('1.0.10'))
    # test builds (README.md "시험판"): <last official>.<n>, above that release and below the next
    check('test build order', k('1.0.25') < k('1.0.25.1') < k('1.0.25.2') < k('1.0.25.10') < k('1.0.26'))
    for v in ('1.0.25.1.1', '1.0.25.1-rc.1', '1.0'):
        try:
            k(v)
            check(f'{v} is not a version', False)
        except SystemExit:
            check(f'{v} is not a version', True)
    try:
        k('v1.0.4')
        check('tag with v is not a version', False)
    except SystemExit:
        check('tag with v is not a version', True)


def raises(f, text):
    try:
        f()
    except SystemExit as e:
        return text in str(e)
    return False


# Where the bundled mazda-aa-dr came from in this repository (synthetic Git repository, no OEM data).
with tempfile.TemporaryDirectory() as t:
    import subprocess

    def g(*args):
        return subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@example.invalid', *args],
                              cwd=t, check=True, capture_output=True, text=True).stdout.strip()

    def write(rel, text):
        p = os.path.join(t, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, 'w').write(text)

    g('init', '-q')
    write('aa-dr/src/core.c', 'int x;\n')
    write('aa-dr/packaging/trial', 'menu\n')
    write('aa-dr/tools/make_usb_zip.py', 'tool\n')
    write('car/touch.sh', 'cmu-tune\n')
    write('waa/daemon/main.c', 'int d;\n')
    g('add', '.')
    g('commit', '-qm', 'one')
    c1 = g('rev-parse', 'HEAD')
    old = 'a' * 40
    write('map.txt', f'# header\n{old} {c1}\n')
    m.REPO, m.COMMIT_MAP = t, os.path.join(t, 'map.txt')

    check('monorepo commit taken as is', m.mx5dr_commit_here(c1) == c1)
    check('standalone hash translated through the commit map', m.mx5dr_commit_here(old) == c1)
    check('unknown hash: refused', raises(lambda: m.mx5dr_commit_here('b' * 40), 'neither in this repository'))
    check('short or missing source_commit: refused', raises(lambda: m.mx5dr_commit_here(c1[:12]), 'no full')
          and raises(lambda: m.mx5dr_commit_here(None), 'no full'))
    check('unchanged aa-dr: no drift', m.mx5dr_drift(c1) == [])
    write('waa/daemon/main.c', 'int e;\n')
    check('wireless daemon change: drift for a bundle with the wireless payload only',
          m.mx5dr_drift(c1, wireless=True) == ['waa/daemon/main.c'] and m.mx5dr_drift(c1) == [])
    write('waa/daemon/main.c', 'int d;\n')
    # review 2026-12-10: only what build_arm.py hashes as the wireless inputs ships; the rest of waa/ap does not
    write('waa/ap/README.md', 'doc\n')
    write('waa/ap/tests/ap_test.sh', 'test\n')
    write('waa/daemon/tests/main_test.c', 'test\n')
    check('wireless access point docs and tests: not drift', m.mx5dr_drift(c1, wireless=True) == [])
    write('waa/ap/ap.sh', 'ap\n')
    check('wireless access point script: drift', m.mx5dr_drift(c1, wireless=True) == ['waa/ap/ap.sh'])
    for f in ('waa/ap/README.md', 'waa/ap/tests/ap_test.sh', 'waa/daemon/tests/main_test.c', 'waa/ap/ap.sh'):
        os.remove(os.path.join(t, f))
    # review 2026-12-10: the aacfix headers build libwaa-aacfix.so; wpp_demo.c is a desk tool, not shipped
    write('waa/wpp/wpp_demo.c', 'demo\n')
    check('wireless demo source: not drift', m.mx5dr_drift(c1, wireless=True) == [])
    write('waa/aacfix/playmeter.h', 'meter\n')
    check('aacfix header: drift', m.mx5dr_drift(c1, wireless=True) == ['waa/aacfix/playmeter.h'])
    for f in ('waa/wpp/wpp_demo.c', 'waa/aacfix/playmeter.h'):
        os.remove(os.path.join(t, f))

    write('aa-dr/tools/make_usb_zip.py', 'tool v2\n')
    write('car/touch.sh', 'cmu-tune v2\n')
    g('commit', '-qam', 'tooling and cmu-tune only')
    check('build tooling and cmu-tune changes are not drift', m.mx5dr_drift(c1) == [])
    write('aa-dr/src/core.c', 'int y;\n')
    check('uncommitted shipped source change is drift', m.mx5dr_drift(c1) == ['aa-dr/src/core.c'])
    g('commit', '-qam', 'source')
    write('aa-dr/packaging/new.sh', 'new\n')
    check('committed change and new untracked file are drift',
          m.mx5dr_drift(c1) == ['aa-dr/packaging/new.sh', 'aa-dr/src/core.c'])
    g('checkout', '-q', '-b', 'side', c1)
    write('aa-dr/src/core.c', 'int z;\n')
    g('commit', '-qam', 'side')
    side = g('rev-parse', 'HEAD')
    g('checkout', '-q', '-')
    check('bundle commit not an ancestor of HEAD: refused',
          raises(lambda: m.mx5dr_drift(side), 'not an ancestor'))

    check('no aa-dr tag: latest unknown', m.latest_mx5dr() is None)
    for tag in ('aa-dr/v1.0.5', 'aa-dr/v1.0.6', 'aa-dr/v1.0.7-rc.1', 'aa-dr/v1.0.0-beta.17', 'v0.7.7'):
        g('tag', tag, c1)
    check('latest release from aa-dr/ tags, release candidates and cmu-tune tags ignored',
          m.latest_mx5dr() == '1.0.6')

print(f'{ok}/{ok + bad} passed')
sys.exit(1 if bad else 0)
