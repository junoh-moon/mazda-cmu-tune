"""Observe each media Start at the routed stereo device (ALSA capture)."""
import array
import itertools
import math
import struct
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "ap/tests"))
from deadline import interval_qualifies, process_cpu_ns, reaped_cpu_ns

RATE = 48000
UNIT = 1024 / RATE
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
        self.offers = []
        self.stops = []
        self.planned_gaps = []
        self.script = send
        self.start_times = []
        self.stop_times = []
        if physical:
            self.pid = int((work / "media-pid").read_text())

    def cpu_seconds(self):
        return (process_cpu_ns(self.pid) + reaped_cpu_ns(self.pid)) / 1e9

    def start(self):
        self.start_times.append(time.monotonic())
        self.starts.append(self.capture.stat().st_size if self.capture.exists() else 0)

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
        deadline = time.monotonic() + 35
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

    def physical_result(self, label, attempt, raw, bands, state):
        # One fixed-size record per accepted device write. Guest and phone
        # share the Linux monotonic clock. Missing trace is a fixture error.
        # The active sink can still append silence while the peer closes.
        records = list(struct.iter_unpack("<QQQII", self.trace.read_bytes()))
        if not records:
            raise AssertionError("missing physical device trace")
        codec = list(struct.iter_unpack("<Qi4x", (self.capture.parent / "codec-events").read_bytes()))
        if not any(n > 0 for _, n in codec) or not any(n < 0 for _, n in codec):
            raise AssertionError("missing accepted AAC units or decoded PCM frames")
        rescue_stops = []
        if self.script == "x3":
            trace = self.capture.parent / "rescue-stops"
            rescue_stops = [tuple(map(int, line.split())) for line in trace.read_text().splitlines()] if trace.exists() else []
            assert len(rescue_stops) >= len(self.stops), f"missing stock rescue Stops: {rescue_stops}"
        segments = []
        changed = []
        first_invalid = {}
        for prev, offer in zip(self.offers, self.offers[1:]):
            seq, epoch, due, _, acked, sent, paced, _, sent_cpu = offer
            if not paced or not prev[6]:
                continue
            previous_sent = prev[5]
            held_since = max(due, previous_sent)
            scheduled = abs(due - prev[2] - UNIT) < .001 or abs(due - prev[3] - UNIT) < .001
            if sent - held_since < UNIT or prev[1] != epoch or not scheduled:
                continue
            # Count the change in queued frames during the withheld offer.
            # The device can also run dry after the codec queue is already empty.
            drained = -sum(n for at, n in codec if held_since < at / 1e6 <= sent)
            epoch_start = self.start_times[epoch - 1]
            last_sound = max((at / 1e6 for at, _, _, _, nz in records
                              if nz and max(epoch_start, due - 2 * UNIT) <= at / 1e6 < sent), default=None)
            silence = sum(frames for at, _, _, frames, nz in records
                          if last_sound is not None and max(held_since, last_sound) < at / 1e6 <= sent and not nz)
            pending = seq - acked
            assert pending >= 0, f"Start {epoch} acknowledged {acked} of {seq} offers"
            if drained >= 1024 or silence >= (pending + 1) * 1024:
                wall = sent - previous_sent
                waits = min(UNIT, max(0, due - previous_sent))
                if not interval_qualifies(f"{label} late offer Start {epoch} unit {seq}", attempt,
                                          wall, waits, sent_cpu - prev[8], UNIT):
                    first_invalid.setdefault(epoch, held_since)
                changed.append((epoch, seq, round((sent - due) * 1000), drained, silence, pending))

        startup = {}
        qualified = True
        for i, (offset, (band, sec)) in enumerate(zip(self.starts, self.floors)):
            end = self.starts[i + 1] if i + 1 < len(self.starts) else len(raw)
            audio = raw[offset:end]
            if self.script == "x3":
                right = array.array("h", audio)[1::2]
                if i < len(self.stops):
                    last = rescue_stops[i][1]
                    assert last > 0 and last in right, f"Stop {i+1}: decoded tail {last}, last device tag {max(right, default=0)}"
            # Device sample time. Split at deliberate phone pauses, then
            # exclude priming and trailing drain in each continuous passage.
            edges = [offset]
            for before, after in self.planned_gaps:
                if offset <= before <= after <= end:
                    edges.extend((before, after))
            edges.append(end)
            longest = 0
            for left, right in zip(edges[::2], edges[1::2]):
                samples = array.array("h", raw[left:right])[::2]
                zeros = itertools.groupby(samples, key=bool)
                runs = [(nz, sum(1 for _ in group)) for nz, group in zeros]
                longest = max(longest, max((n for nz, n in runs[1:-1] if not nz), default=0))
            print(f"Start {i + 1} longest unplanned gap {longest/RATE*1000:.1f} ms", flush=True)
            if longest > BLOCK and i + 1 not in first_invalid:
                epoch_start = self.start_times[i]
                epoch_end = self.start_times[i + 1] if i + 1 < len(self.starts) else float("inf")
                writes = [row for row in records if epoch_start <= row[0] / 1e6 < epoch_end]
                for previous, current in zip(writes, writes[1:]):
                    at, cpu, due, frames, _ = current
                    wall = (at - previous[0]) / 1e6
                    waits = min(frames / RATE, max(0, due - previous[0]) / 1e6)
                    if wall - waits - (cpu - previous[1]) / 1e6 <= UNIT:
                        continue
                    interval_qualifies(f"{label} device write Start {i + 1}", attempt,
                                       wall, waits, (cpu - previous[1]) / 1e6, UNIT)
                    first_invalid[i + 1] = epoch_start
                    break
            if i + 1 not in first_invalid:
                assert longest <= BLOCK, f"Start {i + 1}: unplanned gap {longest/RATE*1000:.1f} ms (limit 100)"
            if sec:
                # Three access units cannot prime this decoder. Start its
                # latency clock at the first resumed unit in that drive.
                offers = [o for o in self.offers if o[1] == i + 1]
                resume = 3 if self.script == "three-gap" else 0
                origin = offers[resume][3]
                until = self.start_times[i + 1] if i + 1 < len(self.starts) else self.end[0]
                sound = next((row for row in records if row[4] and origin <= row[0] / 1e6 < until), None)
                startup[i + 1] = round((sound[0] / 1e6 - origin) * 1000) if sound else None
                invalid_at = first_invalid.get(i + 1, float("inf"))
                end = sound[0] / 1e6 if sound else until
                if invalid_at >= min(end, origin + 3):
                    # Source cadence and first device period can overlap.
                    # Account each requested offer interval once, then only
                    # the remaining portion of the device's pacing wait.
                    paced = [o for o in offers[resume:] if o[3] <= end]
                    waits = sum(min(UNIT, max(0, cur[2] - prev[3]))
                                for prev, cur in zip(paced, paced[1:]) if cur[6])
                    if sound:
                        waits += min(sound[3] / RATE, max(0, sound[2] / 1e6 - paced[-1][3]))
                        end_cpu = sound[1] / 1e6
                    else:
                        end_cpu = self.stop_times[i][1] if i < len(self.stop_times) else self.end[1]
                    valid = interval_qualifies(f"{label} startup {i + 1}", attempt,
                                               end - origin, waits, end_cpu - offers[resume][7], .050)
                    if valid:
                        assert startup[i + 1] is not None and startup[i + 1] < 3000, (
                            f"Start {i + 1} first routed sound {startup[i + 1]} ms (limit 3000)")
                    qualified &= valid
            segments.append((i + 1, band, matching_frames(audio, band),
                             bands(audio).get(band, 0), sec))
        print(f"physical starts={segments} stops_ms={self.stops} "
              f"first_device_sound_ms={startup} decoder_start_ms={state.get('own_first_ms')} late_offer_queue_frames={changed} "
              f"offers={len(self.offers)} writes={len(records)} codec_events={len(codec)}", flush=True)
        stop_path = self.capture.parent / "media-stop-windows"
        stop_windows = [tuple(map(int, row.split())) for row in stop_path.read_text().splitlines()] if stop_path.exists() else []
        for index, (begin, cpu, observed, after_cpu) in enumerate(self.stop_times):
            window = next((w for w in stop_windows if begin <= w[0] / 1e6 < observed), None)
            if window:
                start, end, waits, cost = window
                # The trace measures the product's Stop from entry to return.
                wall = (end - start) / 1e6
                work = cost / 1e6
                assert (waits + cost) / 1e6 < 1.5, f"{label} Stop {index + 1} product work exceeds 1.5 s"
            else:
                wall, waits, work = observed - begin, 0, after_cpu - cpu
            valid = interval_qualifies(f"{label} Stop {index + 1}", attempt, wall, waits / 1e6, work, .075)
            if valid:
                ms = self.stops[index]
                assert 0 <= ms <= 1500, f"Stop {index + 1} latency {ms} ms (limit 1500)"
            qualified &= valid
        for epoch, band, frames, _, _ in segments:
            if epoch in first_invalid:
                continue
            need = self.goal(epoch - 1, raw)
            assert frames >= need, f"Start {epoch} routed {band} frames {frames}/{need}"
        for band in {b for b, _ in self.floors}:
            if any(epoch in first_invalid and b == band for epoch, b, *_ in segments):
                continue
            heard = sum(c for _, b, _, c, _ in segments if b == band)
            need = max(s for b, s in self.floors if b == band)
            assert heard + 1e-9 >= need, f"device continuity {band}: {heard:.2f}/{need:.2f} s"
        return qualified and not first_invalid
