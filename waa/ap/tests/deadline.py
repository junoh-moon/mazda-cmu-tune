"""In-interval accounting for physical WAA gate verdicts."""

import ctypes
import os
from pathlib import Path
import struct
import time
from typing import NamedTuple


def interval_qualifies(label, attempt, wall, waits, cpu, tolerance, *, limit=None):
    excess = wall - waits - cpu
    bound = "" if limit is None else f" limit_s={limit:.6f}"
    qualified = excess <= tolerance
    verdict = "physical qualified" if qualified else "INCONCLUSIVE"
    print(f"{verdict} {label} attempt={attempt} wall_s={wall:.6f} waits_s={waits:.6f} "
          f"cpu_s={cpu:.6f} excess_s={excess:.6f} tolerance_s={tolerance:.6f}{bound}", flush=True)
    return qualified


def physical_deadline(label, attempt, wall, waits, cpu, tolerance, limit):
    qualified = interval_qualifies(label, attempt, wall, waits, cpu, tolerance, limit=limit)
    if qualified:
        assert wall < limit, f"{label} physical deadline: {wall:.3f} s (limit {limit:.3f})"
    return qualified


def physical_attempts(label, measure):
    reserved = os.environ.get("MX5_PHYSICAL_LANE") == "1"
    attempts = 3 if reserved else 1
    for attempt in range(1, attempts + 1):
        if measure(attempt):
            return
    if reserved:
        raise AssertionError(f"{label}: physical verdict inconclusive on all three attempts")


class AcceptedAudioWrite(NamedTuple):
    accepted_us: int
    cpu_us: int
    due_us: int
    frames: int
    sound: int
    begin_us: int
    paced_us: int
    end_us: int


def accepted_audio_writes(path):
    return [AcceptedAudioWrite(*row) for row in struct.iter_unpack("<QQQIIQQQ", path.read_bytes())]


def audio_device_qualifies(label, attempt, writes, tolerance):
    assert writes, f"{label}: missing accepted device writes"
    worst = max(writes, key=lambda row: row.end_us - row.begin_us - row.paced_us)
    return interval_qualifies(label, attempt, (worst.end_us - worst.begin_us) / 1e6,
                              worst.paced_us / 1e6, 0, tolerance)


def process_cpu_ns(pid):
    clock = ctypes.c_int()
    error = ctypes.CDLL(None).clock_getcpuclockid(pid, ctypes.byref(clock))
    if error:
        raise OSError(error, os.strerror(error))
    return time.clock_gettime_ns(clock.value)


def reaped_cpu_ns(pid):
    stat = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()
    return (int(stat[13]) + int(stat[14])) * 10**9 // os.sysconf("SC_CLK_TCK")
