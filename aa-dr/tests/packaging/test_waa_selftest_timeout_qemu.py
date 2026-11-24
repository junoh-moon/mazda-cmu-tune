"""adv16 opus-b D4: the INSTALL self-test wrapper's elapsed time under the CAR's BusyBox ash.

The real waa_selftest_timeout() is extracted from aa-dr/packaging/common.sh (not copied: when the
function changes this test runs the new one). It is timed under the stock BusyBox 1.19.2 sh and its
applets from MX5DR_STOCK_ROOT under qemu-arm, never writing into the stock root. A child that prints
`pass` immediately must return well under the hard limit: the watcher's `sleep` used to inherit the
command substitution's stdout pipe, so `$(waa_selftest_timeout ...)` waited for the full limit even
on a one-second pass. A hanging child must still be killed at the limit with its process group gone.
Skips (never passes) when the stock root or qemu is missing.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import unittest

REPO = Path(__file__).resolve().parents[2]
STOCK = Path(os.environ.get('MX5DR_STOCK_ROOT', str(REPO.parent / 'design_inputs/evidence/stock_reference')))
QEMU = os.environ.get('QEMU_ARM') or shutil.which('qemu-arm-static') or shutil.which('qemu-arm')
COMMON = REPO / 'packaging/common.sh'


def missing():
    if not QEMU or not Path(QEMU).exists():
        return 'qemu-arm not found (QEMU_ARM)'
    for name in ('bin/busybox', 'bin/sh', 'usr/bin/setsid'):
        if not (STOCK / name).exists():
            return f'stock root lacks {name} (MX5DR_STOCK_ROOT)'
    if not COMMON.exists():
        return 'packaging/common.sh missing'
    return None


SKIP = missing()


@unittest.skipIf(SKIP, f'SKIP self-test timeout check: {SKIP}')
class SelftestTimeoutQemu(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # The real function, verbatim from the installer's common.sh.
        text = COMMON.read_text()
        m = re.search(r'^waa_selftest_timeout\(\) \{\n.*?^\}\n', text, re.M | re.S)
        assert m, 'waa_selftest_timeout() not found in common.sh'
        cls.function = m.group(0)
        cls.tmp = tempfile.TemporaryDirectory(prefix='waa-selftest-timeout-')
        cls.work = Path(cls.tmp.name)
        # Host-side launchers for the stock BusyBox applets (the reviewer's exp/sh idea): the parent
        # shell and the watcher run the CAR's ash, setsid/sleep/date are the CAR's BusyBox applets.
        bin_dir = cls.work / 'bin'
        bin_dir.mkdir()
        for name in ('sh', 'setsid', 'sleep', 'date', 'cat', 'ps'):
            launcher = bin_dir / name
            launcher.write_text('#!/bin/sh\nexec %s -L %s %s/bin/busybox %s "$@"\n' % (QEMU, STOCK, STOCK, name))
            launcher.chmod(0o755)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, limit, child, timeout=40):
        script = self.work / 'case.sh'
        script.write_text(
            self.function +
            '\ns=$(date +%s)\n'
            f'out=$(waa_selftest_timeout {limit} sh -c {child} 2>/dev/null) || rc=$?\n'
            'e=$(date +%s)\n'
            f'echo "rc=${{rc:-0}} out=[$out] secs=$((e - s))"\n')
        start = time.monotonic()
        r = subprocess.run(['/bin/sh', str(script)], env=dict(os.environ, PATH=str(self.work / 'bin') + ':' + os.environ['PATH']),
                           capture_output=True, text=True, timeout=timeout)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        wall = time.monotonic() - start
        return r.stdout.strip(), wall

    def test_pass_returns_at_once_under_stock_ash(self):
        out, wall = self.run_case(6, "'echo pass\\ ms=1\\ bytes=2; exit 0'")
        m = re.search(r'rc=(\d+) out=\[(.*?)\] secs=(\d+)', out)
        self.assertTrue(m, out)
        self.assertEqual((m[1], m[2]), ('0', 'pass ms=1 bytes=2'), out)
        self.assertLess(int(m[3]), 3, 'a one-second pass waited for the watcher: ' + out)
        self.assertLess(wall, 8, 'host wall time also waited for the watcher: ' + out)
        print(f'selftest timeout (stock ash): pass returned in {m[3]} s, limit 6 s', flush=True)

    def test_pass_leaves_no_process_holding_an_inherited_lock(self):
        """The stick's screen holds a lock on fd 8 (car/touch.sh) and INSTALL runs below it. After a
        pass the killed watcher's `sleep` lived on for the whole limit with that descriptor, so a
        second start of the stick's screen inside the limit was ignored as 'already running'."""
        import fcntl
        lock = self.work / 'screen.lock'
        script = self.work / 'lock-case.sh'
        script.write_text(
            self.function +
            f'\nexec 8> {lock}\nflock -n 8 || {{ echo busy-at-start; exit 1; }}\n'
            "out=$(waa_selftest_timeout 12 sh -c 'echo pass; exit 0' 2>/dev/null) || rc=$?\n"
            'echo "rc=${rc:-0} out=[$out]"\n')
        r = subprocess.run(['/bin/sh', str(script)], env=dict(os.environ, PATH=str(self.work / 'bin') + ':' + os.environ['PATH']),
                           capture_output=True, text=True, timeout=40)
        self.assertEqual((r.returncode, r.stdout.strip()), (0, 'rc=0 out=[pass]'), r.stdout + r.stderr)
        time.sleep(1)   # the killed watcher's group is gone well inside a second
        with open(lock, 'w') as again:
            try:
                fcntl.flock(again, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                self.fail('a process of the finished self-test still holds the inherited lock '
                          '(the next start of the stick screen would be ignored)')
        print('selftest timeout (stock ash): nothing holds the inherited lock after a pass', flush=True)

    def test_hanging_child_is_killed_at_the_limit(self):
        pidfile = self.work / 'child.pid'
        out, wall = self.run_case(
            4,
            "'echo $$ > %s; sleep 30 & echo started; wait'" % pidfile,
            timeout=30)
        m = re.search(r'secs=(\d+)', out)
        self.assertTrue(m, out)
        self.assertGreaterEqual(int(m[1]), 3, 'the hanging child was not held to the limit: ' + out)
        self.assertLess(int(m[1]), 8, 'the hanging child outlived the hard bound: ' + out)
        pid = pidfile.read_text().strip() if pidfile.exists() else ''
        self.assertTrue(pid.isdigit(), 'the child did not publish its pid: ' + out)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline and Path('/proc', pid).exists():
            time.sleep(0.1)
        self.assertFalse(Path('/proc', pid).exists(), 'the killed child process group survived: ' + pid)
        print(f'selftest timeout (stock ash): hanging child killed at {m[1]} s, group gone', flush=True)


if __name__ == '__main__':
    unittest.main(verbosity=2)
