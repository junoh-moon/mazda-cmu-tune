"""RAW stream round trip (validation/TUNNEL_RAW_HOLD_2026-11-15.md) on the
SYNTHETIC drive of build/log_rate, with outages of 120 s (longer than the
60 s + 30 s window, like the vehicle's tunnels of 102-235 s):

* every raw row the RAW window profile writes (today) is in the RAW stream
  profile's trace or raw file, byte for byte (without the window tag);
* the RAW stream profile has every raw row of the full profile: the middle of
  each long outage that the window profile lost is now present;
* every row the trace keeps besides raw rows (evidence, digests) is unchanged
  in kind and count, and no motion row reaches the trace;
* the raw files are concatenated gzip members readable by Python's gzip.
Synthetic data: not vehicle, phone or DHU evidence.
"""
import gzip
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
TOOL = Path(os.environ.get('MX5DR_LOG_RATE', ROOT / 'build/log_rate'))
RAW_KINDS = ('motion_batch', 'send', 'position')
TAG = ',"raw_window":true'


def run(directory, profile, stream, seconds=1500, every=500, outage=120):
    args = [str(TOOL), '--profile', profile, '--seconds', str(seconds), '--event-every', str(every),
            '--outage', str(outage), '--out', directory, '--record-rows', 'off', '--yaw-rows', 'off',
            '--chan', 'off']
    if stream:
        args += ['--raw-stream', 'on']
    result = subprocess.run(args, capture_output=True, text=True, timeout=600)
    assert result.returncode == 0, result.stderr
    logs = Path(directory) / 'logs'
    trace = []
    for index in (2, 1, 0):
        path = logs / ('trace.%d.jsonl' % index)
        if path.exists():
            trace += path.read_text().splitlines()
    raw = []
    for path in sorted(logs.glob('raw.*.jsonl.gz'), key=lambda p: int(p.name.split('.')[1])):
        with gzip.open(path, 'rt') as f:
            raw += f.read().splitlines()
    return trace, raw


def kind(line):
    return json.loads(line).get('kind')


def is_raw(line):
    """A raw-context row: motion batch, FIX POSITION, an ORIGINAL LOCATION
    send or (build/log_rate runs the default: the GPS lag shift is on) the
    LOCATION of a fix that left with only its coordinates moved."""
    k = kind(line)
    if k == 'motion_batch':
        return True
    row = json.loads(line)
    if k == 'send':
        return row.get('type') == 1 and (row.get('choice') == 0 or
                                         (row.get('choice'), row.get('class'), row.get('result')) == (9, 2, 0))
    if k == 'position':
        return row.get('class') == 2   # POSITION_FIX
    return False


class RawStreamRoundTrip(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        base = Path(cls.tmp.name)
        cls.full, _ = run(str(base / 'full'), 'full', False)
        cls.window, _ = run(str(base / 'window'), 'persistent', False)
        cls.stream, cls.raw = run(str(base / 'stream'), 'persistent', True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_window_rows_are_kept(self):
        new = set(self.stream) | set(self.raw)
        window_raw = [l.replace(TAG, '', 1) for l in self.window if kind(l) in RAW_KINDS and is_raw(l.replace(TAG, '', 1))]
        missing = [l for l in window_raw if l not in new]
        self.assertTrue(window_raw)
        self.assertEqual(missing, [], '%d of %d window raw rows missing' % (len(missing), len(window_raw)))

    def test_full_profile_raw_rows_are_kept(self):
        new = set(self.stream) | set(self.raw)
        full_raw = [l for l in self.full if kind(l) in RAW_KINDS and is_raw(l)]
        window = set(l.replace(TAG, '', 1) for l in self.window)
        missing = [l for l in full_raw if l not in new]
        gained = [l for l in full_raw if l not in window]
        self.assertEqual(missing, [], '%d of %d full-profile raw rows missing' % (len(missing), len(full_raw)))
        # The window profile lost rows in the middle of each 120 s outage.
        self.assertGreater(len(gained), 0)
        print('raw rows: full %d, window profile %d kept, stream profile %d kept (+%d the window lost)'
              % (len(full_raw), len(full_raw) - len(gained), len(full_raw) - len(missing), len(gained)))

    def test_trace_rows_other_than_raw(self):
        def counts(rows, skip):
            c = {}
            for l in rows:
                l = l.replace(TAG, '', 1)
                k = kind(l)
                if k in skip or (k in RAW_KINDS and is_raw(l)):
                    continue
                c[k] = c.get(k, 0) + 1
            return c
        skip = ('raw_window', 'log_digest', 'raw_hold', 'raw_release', 'raw_dropped')
        self.assertEqual(counts(self.window, skip), counts(self.stream, skip))
        self.assertFalse([l for l in self.stream if kind(l) == 'motion_batch'])

    def test_raw_file_layout(self):
        headers = [json.loads(l) for l in self.raw if kind(l) == 'raw_block']
        self.assertTrue(headers)
        self.assertEqual([h['seq'] for h in headers], list(range(1, len(headers) + 1)))
        self.assertTrue(all(h['dropped_blocks_total'] == 0 for h in headers))
        holds = [json.loads(l) for l in self.stream if kind(l) == 'raw_hold']
        releases = [json.loads(l) for l in self.stream if kind(l) == 'raw_release']
        self.assertEqual(len(holds) >= 3, True)
        self.assertTrue(all(not r['aborted'] for r in releases))
        self.assertTrue(releases[-1]['drain'])


if __name__ == '__main__':
    unittest.main()
