"""Runs stream_fixture.c (the daemon's stream-mode table and files, waa/daemon/stream.c) in private
temporary directories. Usage: test_stream.py <stream_fixture executable>"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix="waa-stream-") as name:
    root = Path(name)
    for d in ("state", "shim", "aac", "inst"):
        (root / d).mkdir(mode=0o700)
    env = dict(os.environ, WAA_STATE=str(root / "state"), WAA_DIR=str(root / "shim"),
               WAA_AAC_DIR=str(root / "aac"), WAA_STREAM_MODE=str(root / "inst/stream-mode"),
               WAA_AAC_STRIKE=str(root / "inst/aac-strike"), WAA_BOOT_ID="boot-1", WAA_AAP_PID="4242")
    ok = True
    # two processes: the daemon's row credit is one 33 KiB burst per process (storage.c admit_row)
    for d in ("state", "shim", "aac", "inst", "payload"):
        (root / d).mkdir(mode=0o700, exist_ok=True)
    env.update(WAA_PAYLOAD_DIR=str(root / "payload"), WAA_SELFTEST=str(root / "inst/aac-selftest"),
               WAA_SELFTEST_BOOT_MS="0")
    for part in ([], ["repair"], ["session"], ["real"], ["strike"], ["aacrefused"], ["minute"], ["v3"], ["healthy"], ["pcm"], ["writefail"],
                 ["selftest-race"], ["session2"], ["minclear"], ["damaged"], ["pcmreset"], ["proccost"], ["genchange"],
                 ["startuprow"], ["pcmarrival"], ["wiredstreak"], ["misswired"], ["malformed"],
                 ["endonly"], ["startupn2"], ["strikefail"], ["privatedir"], ["passrepair"], ["stalerow"],
                 ["widthmax"], ["idleminute"], ["h6"], ["h7"], ["clearverdict"], ["clearend"], ["dirsync"], ["dirsyncsetup"], ["revokeadvert"], ["setupveto"], ["setupunknown"], ["setupaccept"], ["setupminutes"], ["endpcm"], ["lowersync"], ["verdictsync"], ["misspublished"], ["missboots"], ["missclear"], ["modewidth"], ["connectrevoke"], ["absentstate"], ["stoprefused"], ["setup"], ["setuplower"], ["setuprevoke"], ["setuplate"], ["clearpoll"], ["rxbreakspcm"], ["rxcut"], ["endstrikefail"], ["repairpair"], ["repairmode"], ["strikefailrows"], ["prevend"], ["pcmcut"], ["pcm3"], ["pcmstart"], ["h23"], ["h4"], ["h5"], ["lategap"]):
        for d in ("state", "shim", "aac", "inst"):
            for f in (root / d).iterdir():
                if f.is_dir():
                    shutil.rmtree(f)  # the D7 case leaves a private /proc tree under WAA_STATE
                else:
                    f.unlink()
        r = subprocess.run([sys.argv[1], *part], env=env, capture_output=True, text=True, timeout=60)
        print(r.stdout + r.stderr, end="")
        ok = ok and r.returncode == 0 and "STREAM PASS" in r.stdout
    sys.exit(0 if ok else 1)
