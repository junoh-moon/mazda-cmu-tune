"""Runs vwin_fixture.c (the daemon's video-window table and file, waa/daemon/vwin.c) in private temporary
directories. Usage: test_vwin.py <vwin_fixture executable>"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix="waa-vwin-") as name:
    root = Path(name)
    for d in ("state", "aac", "inst"):
        (root / d).mkdir(mode=0o700)
    env = dict(os.environ, WAA_STATE=str(root / "state"), WAA_AAC_DIR=str(root / "aac"),
               WAA_VIDEO_WINDOW=str(root / "inst/video-window"))
    r = subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True, timeout=60)
    print(r.stdout + r.stderr, end="")
    sys.exit(0 if r.returncode == 0 and "VWIN PASS" in r.stdout else 1)
