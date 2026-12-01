"""Observe each media Start at the routed stereo device (ALSA capture)."""
import array
import itertools
import math
import operator
import struct
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "ap/tests"))
from deadline import accepted_audio_writes

RATE = 48000
BLOCK = 4800

# Cumulative seconds of each source tone by this Start. A five-unit Start is allowed
# to end before the decoder produces anything. Its successor carries the floor.
FLOORS = {
    "aac-stop-start": [("a", 1), ("b", 2)],
    "pause-early": [("a", .5), ("b", 2)],
    "x3": [("a", .5), ("b", 1.5 * 40 / 142), ("a", 1), ("b", 1.5)],
    "three-gap": [("a", 2)],
    "five": [("a", 0), ("a", 2)],
    "burst188": [("a", 3)],
}


def stop_call_windows(drive):
    path = drive.capture.parent / "media-stop-windows"
    return [tuple(map(int, row.split())) for row in path.read_text().splitlines()] if drive.stops else []


def check_stop_records(label, drive):
    """The product's own ls_stop record, checked in BOTH modes. The receiver
    fixture has no driven clock, so the record (a number the product wrote) is
    checked against the independent trace window around the same Stop call,
    with slack far above the healthy difference (under 5 ms; both numbers run
    on the same wall clock, so qemu speed and machine load move them
    together) while a false record is not. The observed call duration is the
    physical score."""
    windows = stop_call_windows(drive)
    spans = []
    for i, (sent, observed, row_ms) in enumerate(drive.stops, 1):
        assert row_ms >= 0, f"{label} Stop {i}: missing Stop record"
        span = [(end - start) / 1000 for start, end in windows if sent <= start / 1e6 <= observed]
        assert span, f"{label} Stop {i}: missing Stop call"
        assert abs(row_ms - span[0]) <= 250, (
            f"{label} Stop {i}: product ls_stop={row_ms}ms, call window {span[0]:.1f}ms")
        spans.append(span[0])
    return spans


def matching_frames(raw, band):
    left = array.array("h", raw[:len(raw) // 4 * 4])[::2]
    low, high = (900, 1150) if band == "a" else (1400, 1700)
    count = 0
    for i in range(0, len(left), BLOCK):
        sound = [x for x in left[i:i + BLOCK] if x]
        if len(sound) < 48:
            continue
        crosses = sum((a < 0) != (b < 0) for a, b in zip(sound, sound[1:]))
        if low <= crosses * RATE / (2 * len(sound)) <= high:
            count += len(sound)
    return count


class Playback:
    def __init__(self, work, send, physical):
        self.capture = work / "capture.raw"
        self.trace = work / "device-writes"
        self.floors = FLOORS[send]
        self.physical = physical
        self.starts = []
        self.stops = []
        self.planned_gaps = []
        self.script = send
        self.start_times = []
        self.first_units = [[]]

    def start(self):
        self.start_times.append(time.monotonic())
        self.starts.append(self.capture.stat().st_size if self.capture.exists() else 0)

    def offered(self):
        # The six-second gap case resumes at its fourth access unit.
        units = self.first_units[-1]
        if len(units) < (4 if self.script == "three-gap" else 1):
            units.append(time.monotonic())

    def goal(self, index, raw):
        band, seconds = self.floors[index]
        if not seconds:
            return 0
        earlier = sum(matching_frames(raw[self.starts[i]:self.starts[i + 1]], band)
                      for i in range(index) if self.floors[i][0] == band)
        return max(1024, math.ceil(seconds * RATE) - earlier)

    def wait_for_tone(self, link):
        index = len(self.starts) - 1
        band, _ = self.floors[index]
        need = self.goal(index, self.capture.read_bytes() if index and self.capture.exists() else b"")
        pos = self.starts[-1]
        count = 0
        deadline = time.monotonic() + 120
        while count < need:
            if self.capture.exists():
                with self.capture.open("rb") as source:
                    source.seek(pos)
                    raw = source.read()
                size = len(raw) // (4 * BLOCK) * (4 * BLOCK)
                count += matching_frames(raw[:size], band)
                pos += size
            if count >= need:
                break
            if time.monotonic() >= deadline:
                raise AssertionError(f"Start {len(self.starts)} routed {band} frames {count}/{need}")
            link.pump(.05)
        print(f"Start {len(self.starts)} routed {band} frames {count}/{need}", flush=True)

    def physical_result(self, label, attempt, watch, raw, bands):
        writes = accepted_audio_writes(self.trace)
        codec = list(struct.iter_unpack("<i", (self.capture.parent / "codec-events").read_bytes()))
        assert any(n > 0 for (n,) in codec) and any(n < 0 for (n,) in codec), (
            f"{label}: missing accepted AAC units or decoded PCM frames")

        spans = check_stop_records(label, self)
        for i, (_, _, row_ms) in enumerate(self.stops, 1):
            # The observed call duration is the physical score; the product's
            # own record was already checked in both modes above.
            attempt.score(f"{label} Stop {i} ms", spans[i - 1], 1500, operator.le, watch=watch,
                          detail=f"product ls_stop={row_ms}ms")

        rescue_stops = self.capture.parent / "rescue-stops"
        tags = [int(line.split()[1]) for line in rescue_stops.read_text().splitlines()] if self.script == "x3" else []
        if self.script == "x3":
            assert len(tags) >= len(self.stops), f"{label}: missing stock rescue Stops"
        heard = {}
        for i, (offset, (band, sec)) in enumerate(zip(self.starts, self.floors)):
            end = self.starts[i + 1] if i + 1 < len(self.starts) else len(raw)
            audio = raw[offset:end]
            edges = [offset]
            for before, after in self.planned_gaps:
                if offset <= before <= after <= end:
                    edges.extend((before, after))
            edges.append(end)
            longest = 0
            for left, right in zip(edges[::2], edges[1::2]):
                samples = array.array("h", raw[left:right])[::2]
                runs = [(nz, sum(1 for _ in group)) for nz, group in itertools.groupby(samples, key=bool)]
                longest = max(longest, max((n for nz, n in runs[1:-1] if not nz), default=0))
            attempt.score(f"{label} Start {i + 1} unplanned silence ms", longest * 1000 / RATE,
                          100, operator.le, watch=watch)
            if i < len(self.stops) and tags:
                right = array.array("h", audio)[1::2]
                attempt.score(f"{label} Stop {i + 1} last decoded tag at device",
                              int(tags[i] > 0 and tags[i] in right), 1, operator.eq, watch=watch)
            if sec:
                origin = self.first_units[i][-1]
                until = self.start_times[i + 1] if i + 1 < len(self.starts) else self.end
                first = next((row.accepted_us / 1e6 for row in writes
                              if row.sound and origin <= row.accepted_us / 1e6 < until), float("inf"))
                attempt.score(f"{label} Start {i + 1} first routed sound ms", (first - origin) * 1000,
                              3000, operator.lt, watch=watch)
                attempt.score(f"{label} Start {i + 1} routed {band} frames", matching_frames(audio, band),
                              self.goal(i, raw), operator.ge, watch=watch)
            heard[band] = heard.get(band, 0) + bands(audio).get(band, 0)
        for band, seconds in heard.items():
            need = max(s for b, s in self.floors if b == band)
            attempt.score(f"{label} routed {band} seconds", seconds, need, operator.ge, watch=watch)
