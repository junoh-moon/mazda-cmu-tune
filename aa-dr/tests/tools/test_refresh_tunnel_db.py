#!/usr/bin/env python3
"""Tests for tools/refresh_tunnel_db.sh (host tool; no network).

The script's source URL, builder and cache are environment variables, so every
test points REFRESH_TUNNEL_SOURCE at a fixture "extract" (a plain local path,
its checksum file beside it as <source>.md5), REFRESH_TUNNEL_BUILDER at a
stand-in that writes the three database files, and REFRESH_TUNNEL_CACHE at a
temporary cache. The real defaults are the Geofabrik South Korea extract and
tools/osm_tunnels.py; tests/release_sh_test.py checks that release.sh
schedules the refresh before the database is copied into the gate run.
"""
import hashlib
import json
import os
import shutil
import sys
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'tools' / 'refresh_tunnel_db.sh'
sys.path.insert(0, str(ROOT / 'tools'))
import osm_tunnels  # noqa: E402  BIN_MIN_LENGTH_M, the cut the manifest records
OLD_TS = '2026-10-13T20:21:31Z'
NEW_TS = '2026-12-01T20:21:31Z'
PBF_NAME = 'south-korea-latest.osm.pbf'

# A stand-in for tools/osm_tunnels.py: <extract> --out DB --bin BIN; the
# manifest's osm_timestamp is the extract's first line, the chain count 42.
STUB_BUILDER = '''
import hashlib, json, os, sys
args = sys.argv[1:]
extract = [a for a in args if not a.startswith("--")][0]
out = args[args.index("--out") + 1]
bin_ = args[args.index("--bin") + 1]
FAIL = FAIL_VALUE
if FAIL:
    print("stub builder: asked to fail", file=sys.stderr)
    raise SystemExit(FAIL)
ts = open(extract, "rb").readline().decode().strip()
# a marker per run: the tests tell whether the builder ran at all
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "builder-runs"), "a") as f:
    f.write("run\\n")
md5 = hashlib.md5(open(extract, "rb").read()).hexdigest()
with open(out, "w") as f:
    f.write("stub json " + ts + "\\n")
with open(bin_, "w") as f:
    f.write("stub bin " + ts + "\\n")
with open(out[:-len(".json.gz")] + ".manifest.json", "w") as f:
    f.write(json.dumps({"source": {"osm_timestamp": ts, "md5": md5}, "counts": {"chains": 42},
                        "params": {"bin_min_length_m": CUT}}))
'''.replace('CUT', repr(osm_tunnels.BIN_MIN_LENGTH_M))


class RefreshTunnelDbTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        base = Path(self.tmp.name)
        self.server = base / 'geofabrik'
        self.cache = base / 'cache'
        self.out = base / 'osm'
        self.builder = base / 'stub_builder.py'
        self.builder.write_text(STUB_BUILDER.replace('FAIL = None', 'FAIL = FAIL_VALUE'))

    # -- fixtures --------------------------------------------------------
    def stub_builder(self, fail=None):
        text = STUB_BUILDER.replace('FAIL = FAIL_VALUE', 'FAIL = %d' % fail if fail else 'FAIL = None')
        self.builder.write_text(text)
    def serve(self, md5_ok=True, with_md5=True):
        """A stand-in Geofabrik directory: the extract, its checksum beside it."""
        self.server.mkdir(parents=True, exist_ok=True)
        pbf = self.server / PBF_NAME
        pbf.write_text(NEW_TS + '\n' + 'fixture extract bytes\n')
        if with_md5:
            digest = hashlib.md5(pbf.read_bytes()).hexdigest() if md5_ok else '0' * 32
            (self.server / (PBF_NAME + '.md5')).write_text('%s  %s\n' % (digest, PBF_NAME))

    def previous_db(self):
        """The previous (October) database in place, as the owner's tree has now."""
        self.out.mkdir(parents=True, exist_ok=True)
        (self.out / 'tunnels-v1.json.gz').write_bytes(b'old json')
        (self.out / 'tunnels-v1.bin').write_bytes(b'old bin')
        (self.out / 'tunnels-v1.manifest.json').write_text(json.dumps(
            {"source": {"osm_timestamp": OLD_TS}, "counts": {"chains": 19290}}))

    def run_script(self, **env):
        e = dict(os.environ,
                 REFRESH_TUNNEL_SOURCE=str(self.server / PBF_NAME),
                 REFRESH_TUNNEL_BUILDER='python3 ' + str(self.builder),
                 REFRESH_TUNNEL_CACHE=str(self.cache))
        e.update(env)
        e = {k: v for k, v in e.items() if v is not None}  # None removes a variable
        return subprocess.run([str(SCRIPT), str(self.out)], capture_output=True, text=True, timeout=120, env=e)

    def builder_runs(self):
        marker = self.builder.parent / 'builder-runs'
        return len(marker.read_text().splitlines()) if marker.exists() else 0

    def leftovers(self):
        return [p.name for p in self.out.iterdir() if p.name.startswith('.refresh')]

    # -- tests -----------------------------------------------------------
    def test_success_replaces_the_database_and_prints_both_timestamps(self):
        self.previous_db()
        self.serve()
        self.stub_builder()
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual((self.out / 'tunnels-v1.bin').read_bytes(), ('stub bin ' + NEW_TS + '\n').encode())
        manifest = json.loads((self.out / 'tunnels-v1.manifest.json').read_text())
        self.assertEqual(manifest['source']['osm_timestamp'], NEW_TS)
        lines = r.stdout.strip().splitlines()
        self.assertEqual(len(lines), 1, 'stdout is one summary line: %r' % r.stdout)
        self.assertIn('osm_timestamp %s -> %s' % (OLD_TS, NEW_TS), lines[0])
        self.assertIn('chains 19290 -> 42', lines[0])
        bin_md5 = hashlib.md5((self.out / 'tunnels-v1.bin').read_bytes()).hexdigest()
        old_md5 = hashlib.md5(b'old bin').hexdigest()
        self.assertIn('md5 %s -> %s' % (old_md5, bin_md5), lines[0])
        self.assertIn('bytes %d -> %d' % (len(b'old bin'), len(('stub bin ' + NEW_TS + '\n').encode())), lines[0])
        self.assertEqual(self.leftovers(), [])

    def test_checksum_mismatch_keeps_the_previous_database(self):
        self.previous_db()
        self.serve(md5_ok=False)
        self.stub_builder()
        r = self.run_script()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('checksum mismatch', r.stderr)
        self.assertEqual((self.out / 'tunnels-v1.bin').read_bytes(), b'old bin')
        self.assertEqual(json.loads((self.out / 'tunnels-v1.manifest.json').read_text())['source']['osm_timestamp'], OLD_TS)
        self.assertEqual(self.leftovers(), [])

    def test_builder_failure_keeps_the_previous_database(self):
        self.previous_db()
        self.serve()
        self.stub_builder(fail=7)
        r = self.run_script()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('builder', r.stderr)
        self.assertEqual((self.out / 'tunnels-v1.bin').read_bytes(), b'old bin')
        self.assertEqual(json.loads((self.out / 'tunnels-v1.manifest.json').read_text())['source']['osm_timestamp'], OLD_TS)
        self.assertEqual(self.leftovers(), [])

    def test_cache_reuse_survives_a_disappeared_source(self):
        self.serve()
        self.stub_builder()
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertTrue((self.cache / PBF_NAME).is_file(), 'the extract is cached')
        # The second run: the source copy is gone, only its checksum file remains.
        # The cached extract still matches the checksum, so no download is needed.
        (self.server / PBF_NAME).unlink()
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(json.loads((self.out / 'tunnels-v1.manifest.json').read_text())['source']['osm_timestamp'], NEW_TS)

    def test_second_call_with_an_unchanged_source_does_not_build(self):
        self.previous_db()
        self.serve()
        self.stub_builder()
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.builder_runs(), 1)
        self.stub_builder(fail=9)  # a build now would fail the call
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.builder_runs(), 1, 'the builder did not run again')
        lines = r.stdout.strip().splitlines()
        self.assertEqual(len(lines), 1, r.stdout)
        self.assertIn('already current', lines[0])
        self.assertIn('osm_timestamp %s -> %s' % (NEW_TS, NEW_TS), lines[0])
        self.assertIn('chains 42 -> 42', lines[0])
        self.assertEqual((self.out / 'tunnels-v1.bin').read_bytes(), ('stub bin ' + NEW_TS + '\n').encode())

    def no_osmium(self):
        probe = subprocess.run([sys.executable, '-c', 'import osmium'], capture_output=True)
        if probe.returncode == 0:
            self.skipTest('pyosmium is importable on this host; the real-builder cases need it absent')

    def test_a_current_database_needs_no_pyosmium(self):
        self.no_osmium()
        self.serve()
        self.stub_builder()
        self.assertEqual(self.run_script().returncode, 0)
        r = self.run_script(REFRESH_TUNNEL_BUILDER=None)  # the real builder is selected
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('already current', r.stdout)
        self.assertNotIn('pyosmium', r.stderr)
        self.assertEqual(self.builder_runs(), 1)

    def test_a_current_database_needs_no_cached_extract_and_no_download(self):
        self.serve()
        self.stub_builder()
        self.assertEqual(self.run_script().returncode, 0)
        shutil.rmtree(self.cache)
        (self.server / PBF_NAME).unlink()  # a download now would fail the call
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('already current', r.stdout)
        self.assertFalse((self.cache / PBF_NAME).exists(), 'no extract was fetched')
        self.assertEqual(self.builder_runs(), 1)

    def test_a_stale_database_without_pyosmium_stops_before_any_download(self):
        self.no_osmium()
        self.previous_db()
        self.serve()
        r = self.run_script(REFRESH_TUNNEL_BUILDER=None)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('pyosmium is not installed', r.stderr)
        self.assertFalse((self.cache / PBF_NAME).exists(), 'nothing was downloaded')
        self.assertEqual((self.out / 'tunnels-v1.bin').read_bytes(), b'old bin')

    def test_a_changed_source_checksum_builds_again(self):
        self.serve()
        self.stub_builder()
        self.assertEqual(self.run_script().returncode, 0)
        (self.server / PBF_NAME).write_text(NEW_TS + '\n' + 'republished extract\n')
        digest = hashlib.md5((self.server / PBF_NAME).read_bytes()).hexdigest()
        (self.server / (PBF_NAME + '.md5')).write_text('%s  %s\n' % (digest, PBF_NAME))
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.builder_runs(), 2)
        self.assertNotIn('already current', r.stdout)

    def test_a_database_cut_at_another_length_builds_again(self):
        # Same extract, but the .bin was cut at another --min-length-m (or the
        # manifest predates params.bin_min_length_m): the release must not ship it.
        self.serve()
        self.stub_builder()
        self.assertEqual(self.run_script().returncode, 0)
        manifest = self.out / 'tunnels-v1.manifest.json'
        for params in ({"bin_min_length_m": osm_tunnels.BIN_MIN_LENGTH_M + 200.0}, {}):
            m = json.loads(manifest.read_text())
            m['params'] = params
            manifest.write_text(json.dumps(m))
            runs = self.builder_runs()
            r = self.run_script()
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(self.builder_runs(), runs + 1, params)
            self.assertNotIn('already current', r.stdout)

    def test_a_manifest_without_source_md5_builds(self):
        self.previous_db()  # the old manifest has no source.md5
        self.serve()
        self.stub_builder()
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.builder_runs(), 1)
        self.assertNotIn('already current', r.stdout)

    def test_an_incomplete_set_of_files_builds(self):
        self.serve()
        self.stub_builder()
        self.assertEqual(self.run_script().returncode, 0)
        (self.out / 'tunnels-v1.json.gz').unlink()
        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.builder_runs(), 2)
        self.assertTrue((self.out / 'tunnels-v1.json.gz').is_file())

    def test_missing_checksum_file_fails(self):
        self.serve(with_md5=False)
        self.stub_builder()
        r = self.run_script()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('checksum', r.stderr)

    def test_http_source_downloads_without_curl(self):
        # fetch() must work where curl and wget are missing (the gate pods have
        # neither): a localhost http server stands in for Geofabrik.
        import functools
        import http.server
        import threading
        self.serve()
        self.previous_db()
        self.stub_builder()
        handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(self.server))
        srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler)
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        r = self.run_script(REFRESH_TUNNEL_SOURCE='http://127.0.0.1:%d/%s' % (srv.server_address[1], PBF_NAME))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual((self.out / 'tunnels-v1.bin').read_bytes(), ('stub bin ' + NEW_TS + '\n').encode())
        self.assertEqual(json.loads((self.out / 'tunnels-v1.manifest.json').read_text())['source']['osm_timestamp'], NEW_TS)


if __name__ == '__main__':
    unittest.main()
