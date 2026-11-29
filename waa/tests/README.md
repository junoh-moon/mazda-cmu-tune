# Writing WAA gate tests

1. For functional checks, wait for the effect or its acknowledgement. Give a missing response a separate hang watchdog.
2. For deadlines and budgets, name the clock or work unit, drive the input deterministically and test both sides of the boundary.
3. For physical timing, record and qualify the stimulus, retain every attempt and require a valid measurement for release.

## Physical measurements

| Gate and scenario | Measurement |
| --- | --- |
| Receiver media, stop-start, pause-early and mute-x3 | Per-Start routed sound, continuity and startup, plus Stop completion on the original immediate-Stop schedule |
| Receiver media, first-start-5, three-then-gap and gap-burst | Continuity and startup of the resumed sound, plus the Stop between the two Starts in first-start-5 |
| AAC adapter, W37 | A paired upstream lead observation across 1.5 seconds without input, at least 500 ms of overlapping device silence, and a Stop tail within one observed device period |
| Video decoder, tail | Newest pending picture at the sink within 150 ms and one displayed successor from the next qualified burst |
| Joined car profile, E10-hf-withdrawn | Daemon timeout 15,000–15,600 ms after CONNECTED following a withdrawn Handsfree reply |

The AAC content cases B, C, D, E and both M2 variants use the stock decoder
and ALSA sink with clock synchronization disabled. The driver waits for the
device samples before Stop. The original frequency and duration checks score
the closed ALSA file. W37 uses the paced sink. It marks the lowest bit of the
right channel at decoded PCM output so underrun silence can be distinguished
from source zeros. The same lead bins and device-silence overlap are required.
