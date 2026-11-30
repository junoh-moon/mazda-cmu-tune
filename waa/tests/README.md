# Writing WAA gate tests

1. For functional checks, wait for the effect or its acknowledgement. Give a missing response a separate hang watchdog.
2. For deadlines and budgets, name the clock or work unit, drive the input deterministically and test both sides of the boundary.
3. Record delivered input, wall time, driven waits and process-wide CPU in the
   same interval. Include CPU from every product thread and from children whose
   usage the product reaped. An excess of wall time over waits plus CPU can
   come from descheduling or an unaccounted blocking call. Each fixture states
   its tolerance in the result row.

With `MX5_PHYSICAL_LANE` unset, a shared run takes each measurement once.
An interval above its excess tolerance prints `INCONCLUSIVE`. Its physical
verdict is omitted. Driven deadlines, work counts and functional checks still
apply. With `MX5_PHYSICAL_LANE=1`, run one job at a time on the reserved worker.
Repeat an inconclusive case up to twice and fail by case name if all three
attempts are inconclusive. A qualified measurement over its bound fails on
that attempt in either mode.

## Physical measurements

| Gate and scenario | Measurement |
| --- | --- |
| Receiver media, stop-start, pause-early and mute-x3 | Per-Start routed sound, continuity and startup, plus Stop completion on the original immediate-Stop schedule |
| Receiver media, first-start-5, three-then-gap and gap-burst | Continuity and startup of the resumed sound, plus the Stop between the two Starts in first-start-5 |
| AAC adapter, W37 | A paired upstream lead observation across 1.5 seconds without input, at least 500 ms of overlapping device silence, and a Stop tail within one observed device period |
| AP SAVE LOGS, blocked sender | Stock BusyBox kills the blocked process after at least 6 s. Assert the driven helper-exit and timeout row bounds and require real end-to-end exit before the daemon’s 9 s cutoff. Add the unelapsed 1.5 s of modeled preflight to real helper time. The real stock kill is already in wall time. |
| Coordinator first hold, ready offer, later offer, active redial hold, ping and both credential replies | From each stimulus through the PTY write, require driven waits plus process CPU below 1 s, and real elapsed time below 1 s. |
| AP startup preflight | From worker entry through address and rule setup, require driven waits plus shell and waited-child CPU below 2.5 s, and simulated flash wait plus physical elapsed time below 2.5 s. |
| Video decoder, tail | Newest pending picture at the sink within 150 ms. The next burst must admit only picture 68 within 100 ms of its first stock push and release all held buffers. |
| AAC B, C, D, E, M2 stock and M2 adapter | Stock ALSA sink with sync enabled. Qualify the paced offers through return and the stand-in through accepted writes, with a one-unit excess tolerance (21,333 µs). Score the recorded tone at 900–1,150 Hz for more than 1.5 s, or more than 2.5 s for C. |
| Daemon idle, held dial, projection and stock radio | Completed waits per second at most 3, 7, 3 and 1.5 respectively. Native CPU at most 0.8 ms/s. |
| Daemon diagnostic radio | At most nine completed waits in six driven seconds at one event/s. The 0.8 native CPU ms/s ceiling uses a qualified physical window. The 10 CPU ms/s coarse ceiling also applies before qualification, including under ARM emulation. |

The daemon's native CPU ceiling uses the six-second diagnostic interval
(or the stated idle/held/active duration). CPU rates divide by the requested
duration, so a delayed driver sample cannot dilute them. The interval uses
the observation wait and 50 ms excess tolerance. The diagnostic drive
allows nine completed waits for six one-second inputs and 18 for twelve
half-second inputs. The fixture counts completed waits directly. Linux voluntary context switches
are reported alongside them.

Coordinator timing uses the completed PTY write and a 100 ms excess
tolerance. The measured interval includes the overlap of any completed
ordinary poll timeout, even while the stepped clock is held. AP preflight
uses shell and reaped-child CPU from `/proc/PID/stat` and elapsed
`/proc/uptime` at the same product stamps, with 100 ms excess tolerance.
SAVE LOGS includes the helper's reaped CPU, with 150 ms excess tolerance.
The AP fixtures add simulated flash and regulatory waits only where
those waits advance the driven clock without consuming wall time.

The media gates qualify delivery before checking tone, picture count or
elapsed time. The driver and stand-in must fit their own timing windows.
Their CPU time cannot excuse a late offer or obstructed device write.

Receiver timing reads device, offer, hand-over and Stop stamps on the same
monotonic clock. The paced phone's sends must complete within one AAC unit
of their due times. The media hand-over is measured at the stock player API
across the adapter and stock implementations, with a 50 ms excess tolerance.
Startup uses 50 ms and subtracts the requested offer cadence and the
remaining part of the first device period. Stop uses 75 ms and counts
completed timed waits on the Stop thread.

The synchronized AAC and W37 drivers report the worst completed offer
interval in each paced passage. They subtract the requested sleep when it
completed. W37 accounts for the first call's decoder setup separately.
The ALSA trace records request entry, completed pacing wait, acceptance
and the end of the stand-in's capture work. The worst excess must fit
one AAC unit. W37 qualifies the 1.5 s starvation through return from the
resumed offer and its Stop tail through the last sounding write. Starvation and Stop each qualify the accepted
writes that intersect their own intervals. Stop uses a tolerance of one
observed device period. The upstream lead comparison across starvation
also requires both paced passages to qualify.

Video qualifies driver work outside the calls in each burst and the
stand-in's time around display admission, both at 10 ms excess.
The first burst's input and decoder spacing also use 10 ms excess.
The tail uses 15 ms after the programmed 34 ms hold. The successor
uses 10 ms from the first push through display admission and has no
programmed hold.

These blocking paths are covered by the physical verdicts.

| Path | Calls that can spend time outside the driven waits and measured CPU |
| --- | --- |
| BCA dial, first hold and active redial | D-Bus receive and dispatch, PTY `open`, `fstat`, termios ioctls, `read` and `write`, and journal appends. |
| Ready and later offers | AP marker, shim and BDS checks (`open`, `read`, `access`, `stat`), the shim FIFO `write`, and AP status helper launch and exit (`fork`, `exec`, pipe `read`, `poll`, `waitpid`). |
| All seven coordinator responses | Ready and minute journal or snapshot work if it runs before the reply. Its file I/O includes `open`, `read`, `pread`, appends and other `write` calls, file and directory `fsync`, `rename` and `unlink`. Response input and output use the PTY. |
| AP preflight | Redirection and `read` of credentials, prior state, sysfs and meminfo; lock, journal and config writes; the `dd conv=fsync` try mark; and shell waits for ownership (`dbus-send`, `pidof`), utility (`stat`, `id`, `cat`, `grep`, `flock`, `rm`, `touch`) and network (`iw`, `ip`, `iptables`) commands. |
| AP SAVE LOGS | Stock ash and all of the real commands it waits for, including both the timeout watcher and further BusyBox applets around it. |

E10-hf-withdrawn uses the coordinator's clock. After the ordinary Handsfree polls, actual coordinator poll expirations advance it by their requested waits. The timeout row must fall 15,000–15,600 ms after CONNECTED. The 45 s wall timeout is a hang watchdog.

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
Its watchdog follows the probe's 50 s alarm.
