"""Score the C fwread fixture on the same host clock policy as daemon tests."""

import operator
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "ap/tests"))
from physical_timing import STALL_SECONDS, physical_attempts


def measure(attempt):
    with attempt.watch() as watch:
        run = subprocess.run(sys.argv[1:], capture_output=True, text=True, timeout=STALL_SECONDS)
    print(run.stdout, end="", flush=True)
    print(run.stderr, end="", file=sys.stderr, flush=True)
    run.check_returncode()
    rows = re.findall(r"^TEST blocked node ms=(\d+) next_ms=(\d+) requested_ms=(\d+)$", run.stdout, re.M)
    assert len(rows) == 1, "fwread fixture did not report blocked node timings"
    blocked, next_read, wait = map(int, rows[0])
    attempt.score("fwread blocked node wait ms", blocked, wait, operator.ge, watch=watch)
    attempt.score("fwread blocked node deadline ms", blocked, wait + 150, operator.lt, watch=watch)
    attempt.score("fwread next read ms", next_read, wait // 2, operator.lt, watch=watch)


if __name__ == "__main__":
    physical_attempts(measure)
