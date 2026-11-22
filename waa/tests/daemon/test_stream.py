"""Runs stream_fixture.c (the daemon's stream-mode table and files, waa/daemon/stream.c) in private
temporary directories. Usage: test_stream.py <stream_fixture executable>"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix="waa-stream-") as name:
    root = Path(name)
    for d in ("state", "shim", "aac", "inst"):
        (root / d).mkdir(mode=0o700)
    env = dict(os.environ, WAA_STATE=str(root / "state"), WAA_DIR=str(root / "shim"),
               WAA_AAC_DIR=str(root / "aac"), WAA_STREAM_MODE=str(root / "inst/stream-mode"))
    r = subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True, timeout=60)
    print(r.stdout + r.stderr, end="")
    sys.exit(0 if r.returncode == 0 and "STREAM PASS" in r.stdout else 1)
