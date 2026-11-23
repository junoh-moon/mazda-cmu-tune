#!/usr/bin/env python3
"""Create a flat, complete USB ZIP from a single ARM build; no publication."""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path
import shutil
import subprocess
import tempfile
import zipfile

from build_arm import ARTIFACTS, WIRELESS_ARTIFACTS, verify_build

REPO = Path(__file__).resolve().parents[1]
FIXED_TIME = (2026, 1, 1, 0, 0, 0)
EXTRA_SOURCES = ('Makefile', 'tools/make_usb_zip.py', 'tools/analyze_logs.py',
                 'tools/build_arm.py', 'tools/fetch_m3_toolchain.py')


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def entry_source(name):
    return name.startswith('packaging/usb-entry/') or name == 'packaging/USB_START_KO.md'


def source_files(shell_only=False):
    source = {}
    for folder in ('src', 'packaging'):
        for path in sorted((REPO / folder).rglob('*')):
            name = path.relative_to(REPO).as_posix()
            if shell_only and entry_source(name):
                continue
            if path.is_file() and '__pycache__' not in path.parts:
                source[name] = digest(path)
    for name in EXTRA_SOURCES:
        source[name] = digest(REPO / name)
    return source


def repo_prefix():
    # Where REPO sits inside its Git work tree: '' when mazda-aa-dr is the
    # repository root, 'aa-dr/' inside the mazda-cmu-tune monorepo.
    return subprocess.check_output(['git', 'rev-parse', '--show-prefix'], cwd=REPO, text=True).strip()


def source_modified(source, commit, shell_only=False):
    # Compare captured input bytes with the pinned commit, independently of
    # index flags, ignore rules and status.showUntrackedFiles configuration.
    # --full-tree paths are relative to the repository root, so they carry
    # REPO's prefix; names are compared without it.
    prefix = repo_prefix()
    tree = subprocess.check_output(['git', '--no-replace-objects', 'ls-tree', '-r', '-z', '--full-tree',
                                    commit, '--', *(prefix + path for path in ('src', 'packaging', *EXTRA_SOURCES))],
                                   cwd=REPO)
    tracked = {}
    for entry in tree.split(b'\0'):
        if entry:
            metadata, raw_name = entry.split(b'\t', 1)
            _, kind, object_id = metadata.split()
            name = os.fsdecode(raw_name)
            if not name.startswith(prefix):
                return True
            name = name[len(prefix):]
            if shell_only and entry_source(name):
                continue
            if kind == b'blob' and '__pycache__' not in Path(name).parts:
                tracked[name] = object_id.decode('ascii')
    if set(tracked) != set(source):
        return True
    for name, object_id in tracked.items():
        blob = subprocess.check_output(['git', '--no-replace-objects', 'cat-file', 'blob', object_id], cwd=REPO)
        if hashlib.sha256(blob).hexdigest() != source[name]:
            return True
    return False


def write_verified_zip(bundle, output, sidecar, shell_only=False, beta=False):
    if shell_only:
        names = [p.relative_to(bundle).as_posix() for p in bundle.rglob('*')]
        if any(n.split('/')[0] in ('mp3', 'js', 'USB_ENTRY_NOTICE.md', 'USB_START_KO.md') for n in names):
            raise RuntimeError('Shell-only bundle contains an entry asset')
        info = json.loads((bundle / 'build-info.json').read_text())
        if info.get('bundle_type') != 'shell-only' or info.get('entry_payloads_included') is not False:
            raise RuntimeError('Shell-only bundle metadata missing or inconsistent')
    output.parent.mkdir(parents=True, exist_ok=True)
    # The temporary files share the destination filesystem. Hard links publish
    # complete files without replacing any concurrently created destination.
    with tempfile.NamedTemporaryFile(dir=output.parent, prefix='.' + output.name + '.',
                                     suffix='.partial') as partial, \
            tempfile.NamedTemporaryFile(dir=output.parent, prefix='.' + sidecar.name + '.',
                                         suffix='.partial') as checksum:
        with zipfile.ZipFile(partial.name, 'w', compression=zipfile.ZIP_DEFLATED) as archive:
            # Reproducible: the same bundle gives the same bytes, whatever the clock or the umask
            # (fixed time and modes, as tools/make_release_zip.py writes the unified ZIP).
            for arc, path in sorted((p.relative_to(bundle).as_posix(), p) for p in bundle.rglob('*') if p.is_file()):
                info = zipfile.ZipInfo(arc, FIXED_TIME)
                info.compress_type = zipfile.ZIP_DEFLATED
                info.external_attr = (0o100755 if os.access(path, os.X_OK) else 0o100644) << 16
                archive.writestr(info, path.read_bytes())
        # Verify the bytes actually written, including trigger subdirectories.
        with zipfile.ZipFile(partial.name) as archive:
            if archive.testzip() is not None:
                raise RuntimeError('ZIP integrity failure')
            for line in archive.read('SHA256SUMS').decode().splitlines():
                expected, name = line.split('  ', 1)
                if hashlib.sha256(archive.read(name)).hexdigest() != expected:
                    raise RuntimeError('ZIP checksum mismatch: ' + name)
            required = {'install.sh', 'mx5dr-sha256'}
            required |= {'trial', 'INSTALL_KO.md', 'build-info.json'} if shell_only else {'js/run.js', 'mp3/a.mp3'}
            if shell_only:
                required |= set(ARTIFACTS) | {name + '.sha256' for name in ARTIFACTS}
            if 'waa/payload.sha256' in archive.namelist():
                payload = ['libwaa-jciaapa.so', 'waa-daemon', 'ap/ap.sh', 'ap/lib.sh', 'libwaa-aacfix.so',
                           'aac-selftest.sh', 'aac-selftest.aac']
                inner = ''.join(hashlib.sha256(archive.read('waa/' + name)).hexdigest()
                                + '  ' + name + '\n' for name in payload)
                if archive.read('waa/payload.sha256') != inner.encode():
                    raise RuntimeError('Wireless payload checksum mismatch')
                required |= set(WIRELESS_ARTIFACTS) | {'waa_arm.sh', 'start_waa.sh', 'stop_waa.sh', 'waa_export.sh', 'waa_space.sh'}
            if beta:
                # A BETA install turns the map-aided tunnel heading on, so the
                # ODbL database, its checksum, its manifest and the notice
                # travel in the same ZIP (validation/TUNNEL_MAP_STEER_2026-11-14.md).
                required |= {'tunnels-v1.bin', 'tunnels-v1.bin.sha256',
                             'tunnels-v1.manifest.json', 'MAP_DATA_NOTICE.md'}
            missing = required - set(archive.namelist())
            if missing:
                raise RuntimeError('Missing USB root entry: ' + ', '.join(sorted(missing)))
            if beta:
                side = archive.read('tunnels-v1.bin.sha256').decode().split()
                if not side or side[0] != hashlib.sha256(archive.read('tunnels-v1.bin')).hexdigest():
                    raise RuntimeError('tunnel database checksum file does not match')
        checksum_line = digest(Path(partial.name)) + '  ' + output.name + '\n'
        checksum.write(checksum_line.encode())
        checksum.flush()
        try:
            # Publish the ZIP last so a failed sidecar cannot leave a final ZIP.
            os.link(checksum.name, sidecar)
            os.link(partial.name, output)
        except BaseException:
            for path, temporary in ((output, partial), (sidecar, checksum)):
                try:
                    if os.path.samestat(path.lstat(), os.fstat(temporary.fileno())):
                        path.unlink()
                except FileNotFoundError:
                    pass
            raise
    return checksum_line


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=REPO / 'build')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--default-mode', choices=('OBSERVE', 'SHADOW', 'BETA'), default='OBSERVE',
                        help='Bundle install mode; BETA must be requested explicitly (never the default) and installs '
                             'the persistent product (every boot); OBSERVE/SHADOW stay one-boot trials')
    parser.add_argument('--shell-only', action='store_true',
                        help='Package for an already authorized shell, without entry assets')
    args = parser.parse_args()
    output = args.output.absolute()
    sidecar = output.with_suffix(output.suffix + '.sha256')
    if any(path.exists() or path.is_symlink() for path in (output, sidecar)):
        parser.error('Output already exists; choose a new name')
    build_record = verify_build(REPO, args.build_dir.resolve())
    wireless = build_record.get('wireless_sources')
    # This identifies uncommitted local candidates without inventing a tag or
    # pretending they are an unchanged build of the base commit.
    source = source_files(args.shell_only)
    if any(source.get(name) != expected
           for name, expected in build_record['source_files'].items()):
        raise RuntimeError('Compiled sources changed before packaging')
    source_digest = hashlib.sha256(json.dumps(source, sort_keys=True).encode()).hexdigest()
    commit = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=REPO, text=True).strip()
    dirty = source_modified(source, commit, args.shell_only)
    if wireless:
        for name, expected in wireless.items():
            blob = subprocess.run(['git', 'show', commit + ':waa/' + name], cwd=REPO,
                                  capture_output=True)
            if blob.returncode or hashlib.sha256(blob.stdout).hexdigest() != expected:
                dirty = True
                break
    with tempfile.TemporaryDirectory(prefix='mx5dr-usb-build-') as tmp:
        bundle = Path(tmp) / 'bundle'
        bundle_args = ['--shell-only'] if args.shell_only else []
        if wireless:
            bundle_args.append('--wireless')
        subprocess.run(['sh', str(REPO / 'packaging/make_bundle.sh'), *bundle_args,
                        '--default-mode=' + args.default_mode,
                        str(args.build_dir.resolve() / 'libmx5dr.so'), str(bundle)], check=True)
        shutil.copy2(REPO / 'tools/analyze_logs.py', bundle / 'analyze_logs.py')
        info = dict(source_commit=commit, source_modified=dirty, source_files=source,
                    source_tree_sha256=source_digest,
                    toolchain_commit=build_record['toolchain']['commit'],
                    arm_build=build_record,
                    version=(REPO / 'packaging/bundle-version').read_text().strip(),
                    target='NA 74.00.324A', default_mode=args.default_mode,
                    install_policy='persistent' if args.default_mode == 'BETA' else 'one-boot',
                    artifacts={name: digest(bundle / name) for name in build_record['artifacts']})
        if args.shell_only:
            info.update(bundle_type='shell-only', entry_payloads_included=False)
        if info['artifacts'] != build_record['artifacts']:
            raise RuntimeError('Artifacts changed while packaging')
        if source_files(args.shell_only) != source:
            raise RuntimeError('Sources changed while packaging')
        verify_build(REPO, args.build_dir.resolve())
        (bundle / 'build-info.json').write_text(json.dumps(info, indent=2) + '\n')
        files = sorted(p for p in bundle.rglob('*') if p.is_file())
        # Scanner-entry launcher ('$(...).up') has a shell-expression name
        # the installer manifest guard rejects (common.sh
        # verify_bundle_manifest, [A-Za-z0-9_./-]); not an installer input,
        # so list only installer-safe names. ZIP+sidecars still cover it.
        safe = re.compile(r'\A[A-Za-z0-9_./-]+\Z')
        manifest = ''.join(digest(p) + '  ' + rel + '\n'
                           for p in files
                           for rel in (p.relative_to(bundle).as_posix(),)
                           if safe.match(rel))
        (bundle / 'SHA256SUMS').write_text(manifest)
        checksum_line = write_verified_zip(bundle, output, sidecar, args.shell_only,
                                           beta=args.default_mode == 'BETA')
        print(output)
        print(checksum_line, end='')


if __name__ == '__main__':
    main()
