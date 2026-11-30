"""Read device and kernel clocks used by the WAA fixtures."""

import ctypes
import os
import struct
import time
from typing import NamedTuple


class AcceptedAudioWrite(NamedTuple):
    accepted_us: int
    frames: int
    sound: int


def accepted_audio_writes(path):
    # Write records are fixed-size and the receiver may still append silence.
    return [AcceptedAudioWrite(*row) for row in struct.iter_unpack("<QII", path.read_bytes())]


def process_cpu_ns(pid):
    clock = ctypes.c_int()
    error = ctypes.CDLL(None).clock_getcpuclockid(pid, ctypes.byref(clock))
    if error:
        raise OSError(error, os.strerror(error))
    return time.clock_gettime_ns(clock.value)
