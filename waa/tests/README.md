# Writing WAA gate tests

1. For functional checks, wait for the effect or its acknowledgement. Give a missing response a separate hang watchdog.
2. For deadlines and budgets, name the clock or work unit, drive the input deterministically and test both sides of the boundary.
3. Record the delivered stimulus and every attempt. Retry only a measured fixture fault. Print `INCONCLUSIVE` with the case, attempt and measured reason. Allow at most two retries. Fail the gate with the case name after three inconclusive attempts. A qualified product failure ends the case immediately.

For example, the video tail drive measures both input bursts. Each must arrive within 33 ms and its decode callbacks within 34 ms. With a qualified first burst, sink latency of 150 ms fails immediately. A late second burst can excuse only its own successor measurement.

## Physical measurements

| Gate and scenario | Measurement |
| --- | --- |
| Receiver media, stop-start, pause-early and mute-x3 | Per-Start routed sound, continuity and startup, plus Stop completion on the original immediate-Stop schedule |
| Receiver media, first-start-5, three-then-gap and gap-burst | Continuity and startup of the resumed sound, plus the Stop between the two Starts in first-start-5 |
| AAC adapter, W37 | A paired upstream lead observation across 1.5 seconds without input, at least 500 ms of overlapping device silence, and a Stop tail within one observed device period |
| AP SAVE LOGS, blocked sender | Real stock timeout kills the blocked process after at least six seconds. The separate helper-exit and row deadlines use driven controller uptime. |
| Video decoder, tail | Newest pending picture at the sink within 150 ms and one displayed successor from the next qualified burst |
| AAC B, C, D, E, M2 stock and M2 adapter | Stock ALSA sink with sync enabled. Every driver offer must arrive within one AAC unit (21,333 µs) of its scheduled delivery after product work returns. Score the recorded tone at 900–1,150 Hz for more than 1.5 s, or more than 2.5 s for C. |
| Daemon idle, held dial, projection and stock radio | Voluntary wakeups per second at most 3, 7, 3 and 1.5 respectively. Native CPU at most 0.8 ms/s. |
| Daemon diagnostic radio | At most 1.5 voluntary wakeups/s and 0.8 native CPU ms/s on a qualified window. The 10 CPU ms/s coarse ceiling also applies before qualification, including under ARM emulation. |

The daemon measures scheduler CPU time. Before and after each window the independent driver times 64 reads of `/proc/self/stat` on its thread CPU clock. Both samples must take at most 1 ms. The native shard judges the precise CPU ceiling. The ARM scheduler also charges QEMU translation. The diagnostic count drive allows 18 completed wait calls in six coordinator seconds.

E10-hf-withdrawn uses the coordinator's clock. After the ordinary Handsfree polls, actual coordinator poll expirations advance it by their requested waits. The timeout row must fall 15,000–15,600 ms after CONNECTED.

The AAC content cases B, C, D, E and both M2 variants use the stock decoder
and ALSA sink with clock synchronization disabled. The driver waits for the
device samples before Stop. The six synchronized runs score the same tones independently. The frequency and duration checks score
the closed ALSA file. W37 uses the paced sink. It marks the lowest bit of the
right channel at decoded PCM output so underrun silence can be distinguished
from source zeros. The same lead bins and device-silence overlap are required.
