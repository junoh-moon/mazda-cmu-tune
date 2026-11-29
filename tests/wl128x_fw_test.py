#!/usr/bin/env python3
"""The shipping recipes never build a challenger, including with a legacy build environment."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

repo = Path(__file__).resolve().parents[1]
firmware = Path(sys.argv[1]) / "lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin"
stock = hashlib.md5(firmware.read_bytes()).hexdigest()
failed = False
with tempfile.TemporaryDirectory() as temp:
    for option in ("0", "1"):
        out = Path(temp) / option
        subprocess.run([sys.executable, "-I", repo / "tools/make_recipes.py", out],
                       env=dict(os.environ, ARM_WITH_PSI=option), check=True, stdout=subprocess.DEVNULL)
        recipes = sorted(path.name for path in out.glob("fw-*.bin"))
        ok = not recipes and (out / "fw-images.txt").read_text() == f"stock {stock}\n"
        print(f"{'ok' if ok else 'FAIL'} ARM_WITH_PSI={option} stock-only firmware manifest, recipes={recipes}")
        failed |= not ok
sys.exit(int(failed))
