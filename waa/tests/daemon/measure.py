"""Host strace windows. Usage: python3 measure.py /private/output /abs/path/waa-daemon"""

import collections
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import sys
import time
import unittest

out = Path(sys.argv.pop(1)).resolve()
out.mkdir(exist_ok=True)
import test_daemon as td


class Cost(td.Trial):
    def traced(self, name):
        path = out / (name + ".trace")
        tracer = subprocess.Popen(
            [
                "strace",
                "-f",
                "-ttt",
                "-qq",
                "-e",
                "trace=poll,ppoll,select,pselect6,nanosleep,clock_nanosleep,wait4,clone,clone3,fork,vfork,execve",
                "-o",
                str(path),
                *td.DAEMON,
            ],
            env=self.env,
        )
        children = Path(f"/proc/{tracer.pid}/task/{tracer.pid}/children")
        self.addCleanup(tracer.wait, 30)
        td.wait_for(lambda: children.read_text().strip())
        self.pid = int(children.read_text().split()[0])
        self.addCleanup(os.kill, self.pid, signal.SIGTERM)
        self.path = path
        self.logged("bca_ready")

    def window(self, label, action):
        start = time.time()
        action()
        end = time.time()
        counts = collections.defaultdict(collections.Counter)
        forks = execs = 0
        pending = {}
        for line in self.path.read_text().splitlines():
            m = re.match(r"(\d+)\s+(\d+\.\d+)\s+(.*)", line)
            if not m:
                continue
            pid, ts, call = int(m[1]), float(m[2]), m[3]
            resumed = re.match(r"<\.\.\. (\w+) resumed>", call)
            if resumed:
                name = resumed[1]
                if pending.pop((pid, name), None) is None:
                    continue
            else:
                entry = re.match(r"(\w+)\(", call)
                if not entry or not start <= ts < end:
                    continue
                name = entry[1]
                counts[pid][name] += 1
                if "<unfinished ...>" in call:
                    pending[pid, name] = ts
                    continue
            if name in ("fork", "vfork", "clone", "clone3") and re.search(
                r"= [1-9]\d*$", call
            ):
                forks += 1
            if name == "execve" and call.endswith("= 0"):
                execs += 1
        print(
            f"{label} start={start:.6f} end={end:.6f} seconds={end-start:.3f} forks={forks} execs={execs}",
            flush=True,
        )
        for pid, c in counts.items():
            wakes = sum(
                c[k]
                for k in (
                    "poll",
                    "ppoll",
                    "select",
                    "nanosleep",
                    "clock_nanosleep",
                    "wait4",
                )
            )
            if label != "dial" or pid == self.pid:
                print(
                    f"  pid={pid} daemon={pid==self.pid} traced_calls={c.total()} poll/sleep/wait={wakes} rate={wakes/(end-start):.2f}/s",
                    flush=True,
                )

    def test_measure_idle(self):
        self.bus()
        (self.ap / "ready").touch()
        self.traced("idle")
        time.sleep(2)
        self.window("idle", lambda: time.sleep(30))

    def test_measure_guard_and_session(self):
        self.prepare_guard()
        (self.root / "guard-error").unlink()
        self.traced("guard")
        td.wait_for(lambda: "stations=0" in self.log(), 25)
        self.window("idle+guard", lambda: time.sleep(30))

        def dial():
            master, link = self.connect()
            self.addCleanup(os.close, master)
            link.expect(1, 6)
            link.send(td.phone.frame(2))
            link.expect(3, 3)
            self.tcp = socket.create_connection(self.shim.tcp)
            self.addCleanup(self.tcp.close)
            self.logged("source=starting")
            self.tcp.sendall(b"A")
            self.logged("source=active")

        self.window("dial", dial)
        self.window("active", lambda: time.sleep(30))


if __name__ == "__main__":
    unittest.main(verbosity=2, argv=[sys.argv[0], "-k", "test_measure"])
