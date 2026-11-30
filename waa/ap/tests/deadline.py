"""Independent qualification for AP and coordinator physical deadlines."""

import subprocess
import time


class Inconclusive(Exception):
    """An independently measured fixture ran too slowly to judge a deadline."""


def spawn_seconds(command, count):
    started = time.monotonic()
    for _ in range(count):
        subprocess.run(command, check=True, timeout=5)
    return time.monotonic() - started


def physical_deadline(label, attempt, elapsed, limit, calibration, calibration_limit):
    before, after = calibration
    print(f"physical {label} attempt={attempt} wall_s={elapsed:.3f} limit_s={limit:.3f} "
          f"calibration_s={before:.3f}/{after:.3f}", flush=True)
    if max(calibration) > calibration_limit:
        raise Inconclusive(
            f"{label} attempt={attempt}: calibration {before:.3f}/{after:.3f} s "
            f"exceeded {calibration_limit:.3f} s")
    assert elapsed < limit, f"{label} physical deadline: {elapsed:.3f} s (limit {limit:.3f})"
