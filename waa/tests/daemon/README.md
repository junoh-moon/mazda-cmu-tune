# Daemon regression gates

Run `make -C waa -j2 test` for the host gates and `waa/tests/daemon/run_arm.sh` for the production ARM executable on the stock rootfs. The integration test needs dbus-daemon and system Python with python3-dbus and PyGObject for its NMS peer. Selected tests advance the coordinator’s monotonic clock across the 12 s app deadline, two wired-busy minutes and the 80 s no-TCP deadline. The resource fixture advances one minute on each transport, checking tick deltas, current and peak RSS, named TCP fields, 64-bit wlan counters, controller IRQ counts and unavailable readings. The memory tests exercise both thresholds, a bad meminfo reading, held-link recovery and shim end. AP failure tests exercise the single held- or fresh-dial retry across daemon restarts and holds after the real helper reports an absent adapter. To reproduce just the cold boot after building, use:

```sh
WAA_TESTS=Trial.test_cold_boot python3 waa/tests/daemon/test_daemon.py "$PWD/waa/build/waa-daemon"
```

Both suites create a private bus, FIFO, shim state files, TCP sockets and real PTYs. The v3 shim peer publishes a reordered snapshot with an extra key, retains successful identity and end detail across refusals, and can leave a TCP listener after losing an arm. Cases cover a pending and a failed pin with the same refusal string, CDRP registration, held events, generation-scoped overflow, an abandoned arm refused with its previous serial, wired DISCONNECTED before terminal status and retirement with a live FIFO. During a slow arm the last published snapshot remains visible. Failed-pin reply injection exercises the adapter defensively. The joined pin-mismatch case uses real failed activation with no reader. The radio test exercises the daemon's own `/proc/self/exe` selection and `--ap-guard` dispatch. Its shell fixture prefixes that invocation with a loader for the unprivileged kernel substitutes. ARM also needs the explicit qemu interpreter on hosts without binfmt registration. Hello, WIFI_GetMode, error replies, the unique sender and mode checks use the product libdbus path. Test radio commands and a temporary UDP table model the hardware. The narrow `test_guard.py` gate tests missing STATUS replies and owner/filter mutations separately.

Only tests calling `use_clock()` enable the offset. Each advance wakes the shipped daemon through its existing inotify watch. The preload applies the offset when its main poll returns and acknowledges on the next poll, after the loop has processed the step. The default mode includes real elapsed time within each pass. The listener tests use `stepped=True` to hold coordinator time fixed across fixture I/O. Once both sides have observed the edge, `run_poll_timeouts()` lets each real main-poll expiration advance the clock by the requested wait. Run `python3 waa/tests/daemon/clock_controls.py` to verify that 68 s, 32 s and 22 s mutations of the 80 s, 40 s and 15 s product windows each fail their designated test.

The voice-link reader (`daemon/calllink.c`) has three gates. `make -C waa test-calllink` runs it against a constructed `/proc` tree: the rows of a call, unequal looks, each refusal (`hash`, `map`, `read`, `range`), a stack process that is gone or replaced, the row limit of one link, and a record of every read (how many a second, and that no read touches the bytes that can hold the phone's address). `run_arm.sh` runs the same reader beside the stock ARM `libbluego.so` under QEMU (`calllink_stack.c`): synthetic HCI events go through the stock handlers, every field has a value of its own, and the stock library must match the pinned hash. `test_call_link_refuses_another_library` and `test_call_link_rows_of_a_call` drive the daemon itself during a wireless session; the second needs the stock library (`MX5DR_STOCK_ROOT` or the ARM run's root) and is skipped without it.

## Negative controls

| Removing this behavior | Regression that detects it |
| --- | --- |
| The DHCP replacement's journaled start ticks (M4) | `test_guard.py` writes `dhcp.child` with wrong ticks while the table names a socket the replacement owns: no `ready` may come. |
| The DHCP replacement's socket check (M8) | `test_guard.py` writes the right ticks while the table still names the old inode: no `ready` may come. |
| The DHCP parser's option-walk bound | `make test-dhcp`'s sanitizer run: the fixture's exact-size malformed packets and the deterministic `dhcp_fuzz.c` make any walk past the packet an ASan error. |
| One unreadable DHCP socket sample replacing the child | `test_guard.py` hides the UDP table for one pass (no fallback), then empties it (fallback at once). |
| Live BSSID recheck after listener acknowledgement (M2b) | `test_live_facts_changed_at_ack` leaves the ready marker intact and changes only the reported BSSID. |
| Query fallback and slow acknowledgement | The physical lane measures from dial to receipt of the complete empty hold (under 7 s). Both modes check the journal separately, require the daemon's own `since_seen_ms` below 7,000, release the acknowledgement and read the offer on the same PTY. |
| Reset failures on projection activation (M7) | `test_active_resets_and_quiet_link_stays_serviced` first incurs a counted drop and then inspects the persisted counter during a good session. |
| Count PTY drop after phone data (M8) | `test_refused_probe_and_drop` requires a non-counting refusal and probe followed by a counted drop after a ping and before credentials. |
| The 80 s credential-written deadline (M12) | `test_pre_active_limit` answers the first frame, avoiding the shorter silent-phone timeout, and never opens TCP. |
| Distinguish a queued offer from a delivered PTY frame | `test_blocked_first_write` pauses the slave's output before admission and ends the receiver before the master drains it. |
| Retain and service a live PTY after local release | The quiet-link and release-wait tests close the fixture's extra slave, check silence and push more bytes than fit in the kernel queue. |
| Real shim admission | `test_readiness_and_slow_arm` holds cleanup and registration independently and delays the ack by 6 s. `test_shim_process_changed` replaces the generation. |

For 30 s host strace windows including a complete dial through both live AP checks, run `python3 waa/tests/daemon/measure.py /private/output "$PWD/waa/build/waa-daemon"`. The script counts successful process creations and execs. The poll/sleep/wait column uses the reviewer's syscall-counting convention. It includes nonblocking calls and is an upper-bound proxy for blocking wakeups. The Python worker in the daemon-only idle fixture has its own 30 ms timer. Exclude that fixture PID when reading the daemon column.


The v3.2 listener tests drive separate shim readiness, wlan0 IPv4 assignment, AP readiness, and phone dials. The fixture supplies the ioctl result from the radio's address file and wakes the coordinator through the worker pipe. Cases cover both prerequisite orders, refusal and bounded retry, memory recovery without a phone, generation replacement, same-address AP relaunch, same-boot daemon restart during and after a command, cooperative stop during listen, and release on stalled drain. E1 and E2 count actual stock receiver updates before dialing.

The v3.4 cases track receiver availability, receiver CONNECTED, the in-session pairing request and projection activation independently. The no-accept watch starts with the completed StartRequest. It allows 68 s for a responding peer, or 80 s once credentials have been written. The first successful ConnectStatus sets a 40 s socket deadline. The close-before-status and late-connect tests exercise these deadlines across loss of RFCOMM. After TCP accept the shim owns the 30 s starting deadline. A same-device replacement PTY can advance from a hold to its own offer after the previous attempt times out and the receiver retires it. The activation fallback first queries Handsfree at CONNECTED +2 s, then polls at one-second intervals until +15 s. Sending requires the matching Handsfree peer and the same attempt’s v3.5 StartBtConnection latch. The HMI fixture records each pairing result and returns the stock connected result (100).

If `happy()` times out waiting for the StartRequest, it prints the daemon
journal tail, the coordinator's most recent poll set and return, the AP
fixture markers and calls, and the fake phone's sent and received frame
metadata. The preload keeps the poll snapshot in a shared test file with no
per-poll I/O. The timeout output omits frame payloads.

On stop, the receiver may publish idle before its terminal callback. The tests require AP release during that interval. They accept the shim's documented fallback only after teardown clears and the daemon records unconfirmed cleanup. Killing the coordinator exercises the AP supervisor's parent-death signal, shell traps and journal cleanup.

The worker-loss export test models SAVE LOGS on a later boot. After killing the coordinator it waits for the AP recovery child to release the daemon's lifetime lock, then checks both archived `ap-lost` snapshots. The same-boot crash test keeps the receiver available and checks that the stop helper reconciles it and writes an `exit` snapshot.

The diagnostic-radio projection tests count six acknowledged coordinator ticks,
one WLAN sample and one 1,000 ms wait per tick, and zero steady TCP table scans.
The separate worker drive observes twelve 500 ms waits and the real gate replies
collected by the parent. The firmware-confirmation fixture starts each standalone
witness sample with its own pass budget. The redial-counter test waits for the
listener's acknowledgement before driving the first successful connection.

The offer-order tests receive the hold, StartRequest, ping and credential
replies on a PTY. They compare snapshot sync records across the exchange.
For the pre-offer count, the fixture waits for a read on the PTY slave and
an empty input queue before closing. The disconnect row must count one type 2
and one type 7. The incident rotation case permits one empty hold before the
StartRequest within the original four-second deadline.
At a live redial on the minute boundary, the published live snapshot must
already contain that dial's hold. The stepped coordinator clock checks the
first live snapshot at 59,999 and 60,000 ms after activation. The AP fixture
reads the readiness checkpoint at status entry. At arm acknowledgement the
tests require one status call for 1,000 ms old facts and a second at 1,001 ms.

The response tests time the actual PTY writes. They check the driven
clock and the wall clock against separate 1,000 ms bounds. Shared runs print
the wall-clock scores. The physical lane judges them using the common
machine-disturbance policy in the [WAA test guide](../README.md).
Timed daemon cases put their private fixture state on `/dev/shm` where it
is available. The fixture still supplies the flash delays it exercises.
The fwread stock-file check gives the missing and readable files separate
passes and waits for the worker's reply under a watchdog. The blocked driver
test measures the real file-wait budget and the following read in a separate
process. A physical retry replays the blocked-driver case.

The late-listener mutation in `clock_controls.py --physical-only` runs in
the lane because the observer is the real receipt time at the shim FIFO.
The regular control job exercises the authored-clock mutations.

The AAC poll test requires exactly one state read on each of three acknowledged
active AAC ticks and zero reads on the idle and stock ticks.

The radio count drives six one-second inputs and twelve half-second inputs.
It allows at most nine and 18 completed waits respectively. Idle, held dial,
active projection and stock radio retain their completed-wait rate bounds.
Every run prints CPU usage. In the lane, diagnostic CPU is bounded at
10 ms/s and on native builds the 0.8 ms/s ceiling needs confirmation in a
second window before reporting an overage. The diagnostic fixture reaches
steady work before either window. Retries recreate the entire case.

The held-link HUP case advances the stepped clock by 137 ms before the
fresh dial. The two RFComm rows must report −1 ms and 137 ms in order.
The live redial steps to the minute boundary on BCA readiness and compares
the logged interval with the exact difference from the first observation.
One completed AP status poll before activation yields 60,010 ms.
The fixture records precise reaped-child CPU on completed waits. Linux's
10 ms procfs ticks are too coarse for the 0.8 CPU ms/s verdict.
The accelerated storage scenarios reserve the fixture's real PID for the
daemon alias. Synthetic process IDs are above the kernel allocation range.

The storage and radio-row tests wait for the final radio_coex row. The
coordinator drains the low-priority child's output at EOF. Its own alarm
is 50 seconds. The test's 120-second watchdog leaves room for the final
drain. The earlier station, access point, PHY and co-existence row
assertions still inspect the same batch.
