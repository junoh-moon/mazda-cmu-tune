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


def bundle(d, name='mazda-aa-dr-v1.0.3.zip', files=None, sums=None, extra_sums=(), up=(UP,),
           info=None, sidecar=None):
    files = dict(files if files is not None else {'trial': b'T', 'touch.sh': b'S', 'install.sh': b'I'})
    if info is not None:
        files['build-info.json'] = json.dumps(info).encode()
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
    check('v1.0.3 layout accepted', entries == [UP] and UP not in out)
    check('SHA256SUMS kept byte for byte', out['SHA256SUMS'] == sums.encode())
    check('version from file name', ver == '1.0.3')
    check('sidecar digest returned', digest == open(p + '.sha256').read().split()[0])

    p, _ = bundle(sub('info'), name='mazda-aa-dr-v1.0.4.zip', info={'version': '1.0.4'})
    check('version from build-info.json', m.mx5dr_members(p)[2] == '1.0.4')
    p, _ = bundle(sub('clash'), name='mazda-aa-dr-v1.0.4.zip', info={'version': '1.0.5'})
    check('build-info and file name disagree: refused', refused(p, 'build-info.json says'))
    p, _ = bundle(sub('noname'), name='aa.zip')
    check('no version anywhere: refused', refused(p, 'no version'))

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
    p, _ = bundle(sub('unlisted'), files=files, sums=listed)
    check('file missing from SHA256SUMS: refused', refused(p, "['install.sh']"))
    p, _ = bundle(sub('dup'), extra_sums=(f'{hashlib.sha256(b"T").hexdigest()}  trial\n',))
    check('line listed twice: refused', refused(p, 'twice'))
    p, _ = bundle(sub('notrial'), files={'touch.sh': b'S'})
    check('no root trial: refused', refused(p, 'no root trial'))

    k = m.version_key
    check('version order', k('1.0.3') < k('1.0.4-rc.1') < k('1.0.4-rc.2') < k('1.0.4') < k('1.0.10'))
    try:
        k('v1.0.4')
        check('tag with v is not a version', False)
    except SystemExit:
        check('tag with v is not a version', True)

print(f'{ok}/{ok + bad} passed')
sys.exit(1 if bad else 0)
