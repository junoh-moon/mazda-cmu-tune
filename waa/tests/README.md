# Writing WAA gate tests

Functional checks grade counts, content, ordering, fixture-driven clocks and
product records in every run. Wait for a required effect with a separate
stall watchdog. For fixture commands such as the radio selector install,
the watchdog allows 120 s for global filesystem synchronization.

Shared runs measure each physical score once and print `PHYSICAL ok` or
`PHYSICAL not-judged`. Both messages are observations. Set
`MX5_PHYSICAL_LANE=1` on the reserved worker to enforce each physical
bound. A miss fails immediately when the machine was undisturbed. A miss
with measured disturbance reruns the entire case, up to two retries. Three
disturbed misses fail as `physical verdict undecided on all three attempts`.

The common Python helper watches the driver and its descendants, including
qemu-user and the stock device stand-ins. It reads per-thread kernel run-queue
delay, process continuations and stopped states, cgroup throttled time and
guest steal ticks. A 1 ms canary also measures wake lateness. Run-queue
delay and canary lateness use an 8 ms threshold. The monitor threads
are excluded from the product-chain run-queue check. Missing counter sources
are reported once. Product sleeps and CPU count toward the raw score.
A SAVE LOGS retry starts a fresh AP supervisor. A W37 retry starts a new
player with an empty gap-record file path so its functional checks use
only that attempt's records.

## Physical measurements

| Gate | Measurement |
| --- | --- |
| Synchronized AAC | Six stock-sink runs with sync enabled. Require nonzero output in both modes and 900–1,150 Hz when at least 100 ms was captured. The duration floor is over 2.5 s for stock ADTS and over 1.5 s for the other five. |
| AAC decoder self-test | The valid clip, corrupt clip, and missing-plugin checks use a fixed uptime and check the result and cleanup. The blocked decoder uses the real stock-shell watchdog and must finish within 60 s in the physical lane. |
| AAC W37 | First hand-over below 250 ms, at least four routed tone seconds and a product Stop tail within one device period of the independent wall-clock measurement. The authored host meter also checks exact Stop record timing. The W37 recording must show lead and timed device silence overlapping the starvation interval. |
| Receiver ping | The ARM status callback timestamps the end on `CLOCK_MONOTONIC`. Measure the stock five-request cutoff before 4.2 s, the response to a late answer below 1 s, the patched cutoff at 9.8–11.5 s, the silent-link cutoff before 14 s, and the stock receive timeout at 4.8–6 s. The 4.2 s and 6 s bursts also measure request arrivals. |
| Receiver media | Per-Start first sound below 3 s, continuity within 100 ms and the routed sample floor. The immediate Stop/Start cases also measure Stop through return and check any queued decoded tail. |
| Video decoder | First burst input and decoder duration, timeout delivery within 150 ms, and successor completion within 100 ms. Admission counts depend on the live timeout. Failed pushes are mandatory functional checks. |
| Coordinator | Seven stimulus-to-PTY-write responses below 1 s, plus cold and recovery holds, AP cleanup and the listener retry. The driven times and record ordering apply in both modes. |
| Coordinator CPU | Idle, held dial, projection and both radio cases measure CPU from every daemon thread and reaped children. Every run fails a native case above 10 ms of CPU per driven second or above three times its completed-wait limit. The 0.8 ms limits and the completed-wait limits themselves are physical scores. The 10 ms/s diagnostic ceiling also applies under ARM emulation. |
| fwread | The blocked node read consumes the configured wait in wall time and the next read returns within half that wait. Worker count and missing-read records remain functional. |
| AP startup and SAVE LOGS | Measure actual preflight and blocked-sender wall time. Add only the authored flash or regulatory wait that elapsed on the driven clock alone. |
| AP teardown | Observe total release time while the station stays attached, while deauthentication fails, when the station table is unreadable and when both child exits are delayed. |

E10-hf-withdrawn uses the coordinator's clock. After the ordinary Handsfree polls, actual coordinator poll expirations advance it by their requested waits. The timeout row must fall 15,000–15,600 ms after CONNECTED. The 45 s wall timeout is a hang watchdog.

The ping gate arms a hold between completed phone replies and counts queued
requests through the terminal callback. Session state, the end reason, and
the five and fifteen unanswered-request limits are checked on shared workers.
If a late fixture send outlives the receiver, the gate records the missed
stimulus and starts a fresh session for the subsequent phase. The reserved
lane runs `MX5_PHYSICAL_LANE=1 sh waa/tests/ping/run.sh`. Each physical retry
starts a new session and replays all its phases.

The AAC content cases B, C, D, E and both M2 variants use the stock decoder
and ALSA sink with clock synchronization disabled. The driver waits for the
device samples before Stop. The six synchronized runs score the same tones independently. The frequency and duration checks score
the closed ALSA file. W37 uses the paced sink. It marks the lowest bit of the
right channel at decoded PCM output so underrun silence can be distinguished
from source zeros. The same lead bins and device-silence overlap are required.

Daemon fixtures that publish AP readiness after a held Bluetooth dial wait
for the AP start row so the boot cleanup has already cleared stale markers.
The AAC poll count comes from strace's decoded file opens. A raw-only trace
reports a skip. The gate measures the poll on native arm64.

The wireless link row test observes the complete low-priority probe batch.
The 120 s test watchdog leaves time to drain the rows after the probe's own 50 s alarm.
