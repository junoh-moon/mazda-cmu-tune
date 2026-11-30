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
| AP SAVE LOGS, blocked sender | Stock BusyBox kills the blocked process after at least 6 s. Assert the driven helper-exit and timeout row bounds and require real end-to-end exit before the daemon’s 9 s cutoff. Qualify each attempt with two samples of 12 stock BusyBox applet launches, each at most 800 ms. |
| Coordinator first hold, ready offer, later offer, active redial hold, ping and both credential replies | From each stimulus through the PTY write, require driven waits plus process CPU below 1 s, and real elapsed time below 1 s. |
| AP startup preflight | From worker entry through address and rule setup, require driven waits plus shell and waited-child CPU below 2.5 s, and simulated flash wait plus physical elapsed time below 2.5 s. |
| Video decoder, tail | Newest pending picture at the sink within 150 ms and one displayed successor from the next qualified burst |
| AAC B, C, D, E, M2 stock and M2 adapter | Stock ALSA sink with sync enabled. Every driver offer must arrive within one AAC unit (21,333 µs) of its scheduled delivery after product work returns. Score the recorded tone at 900–1,150 Hz for more than 1.5 s, or more than 2.5 s for C. |
| Daemon idle, held dial, projection and stock radio | Voluntary wakeups per second at most 3, 7, 3 and 1.5 respectively. Native CPU at most 0.8 ms/s. |
| Daemon diagnostic radio | At most 1.5 voluntary wakeups/s and 0.8 native CPU ms/s on a qualified window. The 10 CPU ms/s coarse ceiling also applies before qualification, including under ARM emulation. |

The daemon reads the process CPU clock, including all its threads. Before and after each window the independent driver times 64 reads of `/proc/self/stat` on its thread CPU clock. Both samples must take at most 1 ms. The native shard judges the precise CPU ceiling. The ARM scheduler also charges QEMU translation. The diagnostic count drive allows 18 completed wait calls in six coordinator seconds.

The coordinator qualifies real elapsed time with 8 independent
`/bin/true` launches on each side of the measurement, at most 100 ms per sample.
AP startup uses 8 no-op Python child launches per sample, at most 350 ms,
because the AP command fixture runs Python for its radio commands.
The coordinator samples the CPU and wall clocks at the response write, before
the Python reader observes it. The AP fixture samples
`/proc/uptime` and shell `/proc/PID/stat` at the two product stamps. The latter
includes every thread of the shell and reaped children, at the kernel tick
resolution. The AP fixture advances the simulated flash wait without sleeping.

These blocking paths are covered by the physical verdicts.

| Path | Calls that can spend time outside the driven waits and measured CPU |
| --- | --- |
| BCA dial, first hold and active redial | D-Bus receive and dispatch, PTY `open`, `fstat`, termios ioctls, `read` and `write`, and journal appends. |
| Ready and later offers | AP marker, shim and BDS checks (`open`, `read`, `access`, `stat`), the shim FIFO `write`, and AP status helper launch and exit (`fork`, `exec`, pipe `read`, `poll`, `waitpid`). |
| All seven coordinator responses | Ready and minute journal or snapshot work if it runs before the reply. Its file I/O includes `open`, `read`, `pread`, appends and other `write` calls, file and directory `fsync`, `rename` and `unlink`. Response input and output use the PTY. |
| AP preflight | Redirection and `read` of credentials, prior state, sysfs and meminfo; lock, journal and config writes; the `dd conv=fsync` try mark; and shell waits for ownership (`dbus-send`, `pidof`), utility (`stat`, `id`, `cat`, `grep`, `flock`, `rm`, `touch`) and network (`iw`, `ip`, `iptables`) commands. |
| AP SAVE LOGS | Stock ash and all of the real commands it waits for, including both the timeout watcher and further BusyBox applets around it. |

E10-hf-withdrawn uses the coordinator's clock. After the ordinary Handsfree polls, actual coordinator poll expirations advance it by their requested waits. The timeout row must fall 15,000–15,600 ms after CONNECTED.

The AAC content cases B, C, D, E and both M2 variants use the stock decoder
and ALSA sink with clock synchronization disabled. The driver waits for the
device samples before Stop. The six synchronized runs score the same tones independently. The frequency and duration checks score
the closed ALSA file. W37 uses the paced sink. It marks the lowest bit of the
right channel at decoded PCM output so underrun silence can be distinguished
from source zeros. The same lead bins and device-silence overlap are required.
