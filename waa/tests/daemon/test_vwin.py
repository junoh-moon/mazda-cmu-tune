"""Runs vwin_fixture.c (the daemon's video-window table and file, waa/daemon/vwin.c) in private temporary
directories, once per layout of the preload's video record (burst= entries of 6 fields, or 5 once the
receiver-clock field is gone). Usage: test_vwin.py <vwin_fixture executable>"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_video import play_only, state  # noqa: E402

ok = True
for fields in (10, 9):
    with tempfile.TemporaryDirectory(prefix="waa-vwin-") as name:
        root = Path(name)
        for d in ("state", "aac", "inst"):
            (root / d).mkdir(mode=0o700)
        env = dict(os.environ, WAA_STATE=str(root / "state"), WAA_AAC_DIR=str(root / "aac"),
                   WAA_VIDEO_WINDOW=str(root / "inst/video-window"))
        # the record of an earlier session at CONNECTED, then the exact line the preload publishes after a play
        # without a frame (test_video.play_only)
        (root / "aac/rec-begin").write_text(
            state(500, {}, {}, {}, {}, pid=7, sid=1, ended=1, starts=2, frames=900) + "\n")
        (root / "aac/rec-end").write_text(play_only(pid=7, sid=2, fields=fields) + "\n")
        # published (played) 10 s before the end: an open play-only record counts after 5 s (video.c)
        os.utime(root / "aac/rec-end", (time.time() - 10, time.time() - 10))
        r = subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True, timeout=60)
        print(f"[record layout: burst entries of {6 if fields == 10 else 5} fields]\n" + r.stdout + r.stderr, end="")
        ok = ok and r.returncode == 0 and "VWIN PASS" in r.stdout and "real play-only" in r.stdout and "finish reasons" in r.stdout
sys.exit(0 if ok else 1)
