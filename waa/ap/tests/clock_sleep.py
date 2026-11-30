#!/usr/bin/env python3
"""Advance the controller's private centisecond uptime at a completed wait."""
import fcntl
import os
import sys
import time
from decimal import Decimal
from pathlib import Path


def advance(d, seconds):
    path = d / "probe-uptime"
    with (d / "clock.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        ticks = int(Decimal(path.read_text().split()[0]) * 100)
        ticks += int(Decimal(str(seconds)) * 100)
        temp = path.with_suffix(".new")
        temp.write_text(f"{ticks // 100}.{ticks % 100:02d} 0.00\n")
        temp.replace(path)


if __name__ == "__main__":
    d = Path(os.environ["FIXTURE"])
    if sys.argv[1] == "charge":
        advance(d, sys.argv[2])
    else:
        time.sleep(float(sys.argv[1]))
        if not (d / "ap/ready").exists() or os.environ.get("PROBE_PREFLIGHT_CS"):
            advance(d, sys.argv[1])
