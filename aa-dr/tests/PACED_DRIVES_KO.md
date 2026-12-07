# Paced drives and load-independent verdicts (2026-11-30)

A paced drive feeds the product one input at a time and asserts a decision that
depends on that input being fresh. If the fixture waits in real time, a busy
host makes the input old before the worker sees it. The product then does the
right thing (it treats a >250 ms old input as stale) and the test goes red for
a reason the test author did not intend. Tests must not depend on host load.

## Inventory

Source: `codex-20261126/q17a/inventory.tsv` at `e6007dd7`, class B (deadline),
`aa-dr/tests` only. It has **89 rows** across 16 files (the brief rounded this
to 88). Each row was read against the current source; the disposition below is
per file, not per assertion, because one shared assertion serves many cases.

| File (B rows) | Disposition | Reason |
| --- | --- | --- |
| `runtime/test_worker_beta.cpp` (10) | `g3_send*`, tunnel and cadence drives, `g3_stop`, and `g3_fault` use authored input time. The other store and token drives keep real time. | Freshness and POSITION cadence follow acknowledged steps. The remaining store and token drives correlate live file operations or post-stop samples with the live worker clock. |
| `runtime/test_g3.cpp` (3) | Kept real; one exact boundary test added. | The store-thread rows measure a real 3 s fsync and a separate thread. `g3_clock_ns(CLOCK_MONOTONIC)` in the store thread is deliberately not the runtime clock. |
| `runtime/test_journal.cpp` (24), `runtime/test_journal_ring.cpp` (4) | Kept real. | Writer thread, ring condition waits, stdio backlog and file durability. The pure 250 ms flush decision was measured separately in Q17a's journal prototype; changing these live tests would stop testing the real writer. |
| `collector/test_collector.py` (7), `collector/test_phone_imu_rx.py` (11) and `phone_imu/interop/rig.py` (8), both removed with the phone channel on 2026-12-06 | Kept real. | These assert the product's own wall-clock heartbeat, PING, poll and quiesce deadlines under real sockets and a hung peer; input staleness is not the verdict. |
| `gates/soak_worker.cpp` (2), `gates/g7_multiboot.py` (1) | Kept real. | Soak classification and the guard fallback are physical-time behaviour. |
| `recovery/test_guard.py` (1), `test_guard_persistent.py` (1), `test_guard_waa.py` (5) | The autostart editor checks the requested 15 s KILL and configuration selected after the hung helper starts. Other guard tests keep real alarms. | The stock BusyBox applet runs in G7. |
| `packaging/test_waa_stream.py` (7), `test_waa_selftest_timeout_qemu.py` (3) | INSTALL checks two requests for 17 s. Each fixture watchdog wakes once its probe enters. The stock-`ash` suite measures real expiry. | Attempt order, fallback, marker and repair files are mandatory in the installer test. |
| `navigation/test_live_pipeline.cpp` (1) | Already stepped. | It injects an authored clock through `clock_fn`; no change needed. |
| `adapter/runtime_assist_test.cpp` (1) | Host source fault uses authored time and a physical lane. | The host observes the authored 150 ms publication deadline and measures the real handoff independently. The release DSO uses its real clock. |

The socket queue-full/loss, motion backpressure, `destroy`, fsync, journal-durability
and gate timing tests are real concurrency or physical-time measurements. They
stay on real primitives: stepping their clock would make the check meaningless.

## Stepped clock

`MX5DR_TEST_STEP_CLOCK` is defined for the `test_worker_beta` and
`test_worker_session` targets in `aa-dr/Makefile` and `tests/run_arm_all.sh`. The G10 build also links the fixture into the beta and soak binaries, with real time during the soak.
Both test builds must define it: the first ARM run went red because that
second build lacked the macro, so the worker never acknowledged and the
fixture's 2 s watchdog fired (`k-s125h-arm-1130-030126`,
`stepped_clock_fixture.h:51`, load 0.66, three attempts). Under that macro:

- `runtime.cpp::clock_ns` returns `mx5dr_test_clock_ns` while
  `mx5dr_test_clock_on` is set; otherwise it keeps the real `CLOCK_MONOTONIC`.
- `navigation/channel.cpp::checked_time` uses the same shared clock for the
  250 ms ingress check, so ingress and G3 freshness cannot disagree.
- The fixture publishes the authored step id after that step's offers are
  complete. The worker acknowledges the completed turn with the step it
  processed and the newest input sequence it really drained (inside the
  receive loop, never on an empty turn). The fixture advances the clock by
  one authored 20 ms step only after that step's drain reached the last
  offered sequence and the turn completed. Each step requires its own
  acknowledgement, including a step with no input. The fixture prints
  `fixture_step_waiting` after 2 s and aborts at 15 s with `fixture_step_stall`
  and the awaited step if its acknowledgement never arrives.
- The product sees the authored timestamp of each 20 ms step. The G3 send
  and SHADOW lifecycle fixtures can space offers in real time. The BETA
  tunnel, cadence, fault, and stop drives advance after acknowledgement.
  Capture stop either resumes the real clock or advances the authored clock
  to the next stop check.
- The hold_fsync drives (`g3_stop`, `g3_fault`) may step past their authored
  end until their fault chain completed (authored budget `end_ms + 40 s`):
  the fsync rewrite of a stop this long is requested at the G3 tick only
  when the strict idle rule allows (`g3_io_block_reason`). Why the rule can
  stay blocked for authored seconds under load (cause corrected 2026-12-01,
  both reviews agree): these drives run the full log profile — there is no
  RAW-window filter, nothing paces the RAW window for them. What holds the
  rule is a race: `journal_draining` is reported while a row of the current
  worker turn is still queued (`journal_writer_bulk_ready` needs
  `oldest_push_ns==0`), and the worker evaluates the G3 tick before the
  feeder's end-of-step journal checkpoint (`test_mark_journal`). A tick is
  clear only when the journal writer thread wins the short race inside that
  worker turn: it must consume the rows the turn enqueued between their
  enqueue and the tick's gate check. Under load the writer loses that race
  for authored stretches (measured 2026-12-01: posted 3.9 s late, the store
  reached the held fsync in the drive's last step, and neither the 300 ms
  injection window nor the release fit; with the writer at SCHED_IDLE on
  one pinned CPU 3 of 4 runs used the whole 40 s budget). The authored
  clock keeps running, so the worker re-evaluates the idle rule each turn
  and posts when it allows; no wall-time wait is added, and while a step
  acknowledgement is owed a probe stays in flight. Budget exhaustion ends
  in the named miss dump. The g3watch state change print and the
  `g3hold_ext` line record when the load-blocked path was exercised. The
  test build publishes the tick's raw idle rule to the seam
  `mx5dr_test_g3_block` before the tick consumes it, and the drive demands
  a pending store request at the first clear tick at or past each bound
  (the 15 s parked write and the 60 s rewrite; a clear tick inside a
  400 ms alignment grace covers the reorder window between the first parked
  wheel event and the newest processed wheel event, plus the next G3 tick).
  A clear tick without a request beyond that grace fails both modes.

  A busy journal writer can keep the real idle rule blocked. The physical
  lane requires each request within 2,000 authored ms of its bound, even
  while blocked. The largest healthy delay in 80 measured runs was 180 ms.
  A miss names the parked or rewrite bound. For each request, the fixture
  samples scheduler counters at that request’s bound and judges the miss
  after the turn at its deadline. Scheduler wait above 600 ms, a SIGCONT
  in that window, or unavailable scheduler data makes the attempt
  inconclusive. The 600 ms margin exceeds the largest healthy total
  measured over the longer parked-to-end interval (194.3 ms). If the drive
  ends before its 300 ms stimulus, the lane checks the rewrite-to-end
  window. Once the worker receives the audit fault it must stop the store.
  A reached stop hook must still be held at capture stop. These checks run
  even during a suspension. The wrapper retries an inconclusive case at
  most twice.
  Shared runs record late delivery as `PHYSICAL not-judged`. When they
  extend the drive, `g3hold_ext` reports the actual authored extension.
  Both modes print `PHYSICAL ok g3 store delivery` only after observing delivery.
- The worker measures wall time from the start of each active turn through
  the end of its work, before the next socket wait. The fixture reports
  the maximum against 200 ms, the input time covered by ten 50 Hz motion
  datagrams. The worker performs no fixture wait. After the step
  acknowledgement the feeder waits, on its own thread, until the journal
  writer has consumed every row the completed turn enqueued and completed
  a due flush, and only then advances the authored clock. One rule governs
  this and every later fixture change: fixture waits run only on fixture
  threads; no interval of a product thread is ever subtracted from a
  physical score; while the worker owes an acknowledgement, a probe
  datagram is always in flight.

The shipping object is unchanged: with the same `-std=c++11 -O2 -Wall -Wextra
-Werror -Isrc` flags, the current production objects of `runtime.cpp` and
`channel.cpp` are byte-identical to the `HEAD` objects (both `sha256sum`
pairs matched in the pod run).

## Staleness boundaries

- Channel ingress: 249 and 250 ms fresh, 251 ms late; 2000 ms inclusive late
  window, 2001 ms stale. Already in `navigation/test_channel.cpp`.
- Wheel stream: `G3_WHEEL_GAP_NS` (250 ms) + reorder (100 ms) = 350 ms from the
  newest **drained** wheel. The boundary probes are 350 ms − 1 ns and exactly
  350 ms fresh, 350 ms + 1 ns stale. Added as `wheel_freshness_boundary()` in
  `runtime/test_g3.cpp`; its printed label used the wrong `349/350/351 ms`
  units and now names the nanosecond offsets.
- The paced stale control (`g3_send_nofix_stale`) withholds wheels for 320 ms of
  authored time while yaw keeps flowing through `skip_wheels`. It closes with
  `why=wheel_stale` and a wheel age of 360–400 ms against a yaw age below 100
  ms, above the 350 ms limit and no later than a healthy close at exactly 400
  ms. Scheduling can put the close on that boundary; a 400 ms cutoff mutant
  treats 400 as fresh and closes at 420 ms. The healthy drive, including a
  deliberate 360 ms wall-time feeder pause (`g3_send_nofix_late`), ends with
  `why=first_fix` and zero late or rejected motion records.

## Red and green

- Controlled reproduction before the conversion: a 360 ms feeder pause gave
  `stale_tick ... wheel_age_ns=383661613 ... limit_ns=350000000` and
  `Assertion '...why:first_fix' failed` (`mba-runs/q-1130-014132-473097`).
- Converted: all eleven `g3_send*` cases passed with six same-core burners
  (`mba-runs/q-1130-024849-788803`).
- Deliberately broken product: moving `G3_WHEEL_GAP_NS` to 400 ms failed both
  `test_g3` (`limit==350000000ULL`) and the paced stale case
  (`q-1130-025252-804870`). Making `g3_sample` always accept stale wheels
  failed both (`q-1130-025408-809031`).

## Fix round after the two reviews (S125b)

Two independent reviews of the paced drives found the same three blockers,
each confirmed by a run. The fixes stay in test code and test-build seams; the
shipping `runtime.o` and `channel.o` are unchanged.

- **Clock before consumption.** On `d5f562ae`, holding the worker after its
  real drain at 5.5 s still ended `first_fix` (`REVIEW advance ms=5520
  offered=334 received=332 completed=332`, `PROBE_RC 0`). A preceding turn
  could acknowledge datagrams it had not consumed. Now the fixture publishes
  the step after the offers and waits for that step's real drain and turn;
  the held build ends in `fixture_step_stall awaited_step=5500 need_seq=334
  ack_seq=332`, and a preceding-turn hold releases only after seq 334 is
  drained.
- **Wrong sensor in the stale control.** On `d5f562ae`, using yaw age for the
  wheel check still ended `wheel_stale` (`PROBE_RC 0`), and the outer gap
  dropped yaw as well as wheels. Now yaw keeps flowing, the wheel gap is
  320 ms, and the closing ages must fall between the 350 and 400 ms cutoffs.
  Both the wrong-sensor and 400 ms builds fail.
- **Disconnected ingress.** On `d5f562ae`, wall-time `checked_time()` produced
  `late_ingress=9` and still ended `first_fix`. The healthy delayed drive now
  asserts zero late and zero rejected motion records; the wall-ingress mutant
  reports `late=12` and fails.

### Retained wall-time verdicts, converted

Each case below was red on `d5f562ae` when only the observer was delayed by
236 ms. After conversion each passed with six CPU burners and with that same
236 ms observer delay, and each failed with a deliberately broken product.

| Case | Rule | Effect now asserted | Broken-product proof |
| --- | --- | --- | --- |
| `test_g3.cpp` store-thread poll | Functional | At least two result reads return while the store thread is inside its blocked fsync; the 10 s wait is the separate stall watchdog. The 5 ms wall bound is gone. | Nonblocking read made blocking: `line 974: g3_reads_during_fsync>=2` |
| `test_journal_ring.cpp` pending request | Deadline on a named clock | Without the predicate the named 50 ms timeout is consumed; with an already-ready predicate the wait returns inside one quarter of the named 5 s stall watchdog. | Predicate never ready: `Assertion 'seen<stall_watchdog_ns/4' failed` |
| `runtime_assist_test.cpp` host ASSIST withdrawal | Functional | The explicit withdrawal reason is observed under a separate 2 s stall watchdog. The old observer stopped at 140 ms and asserted a 150 ms wall deadline. | Withdrawal missing: `Assertion 'withdrawn' failed` |

These are no longer wall-clock paced: a descheduled observer cannot turn a
correct product red. The 10 ms window between the old 140 ms observer cutoff
and the 150 ms assertion was the failing proxy, not a product requirement.

## S125c: qualified verdicts and load-independent SHADOW session

Sol's re-check of `a42cf6a5` confirmed three blockers by run and found three
more load-dependent AA DR verdicts. The fixes stay in test code and test-build
seams; the shipping `runtime.o`, `channel.o` and `assist_worker.o` are unchanged.

- **Step sampled before the turn.** The worker reads `mx5dr_test_step_id` at
  the top of each turn and passes that value to the acknowledgement seam. A
  turn that starts before an empty step is published now acknowledges the
  older step, so the fixture cannot advance on it. The stale close accepts
  exactly 400 ms; the 400 ms cutoff mutant still closes at 420 ms and fails.
  The shared stepped-clock state has one definition, in
  `tests/runtime/stepped_clock_fixture.cpp`, used by both stepped test builds.
- **G3 store poll.** The shared suite requires reads during the blocked fsync
  and exercises the pending and completed result paths. The native physical
  lane checks their latency.
- **ASSIST source-fault withdrawal.** The replacement callback proves
  publication before the fixture injects the fault on the authored clock.
  The test independently measures physical time to the empty publication.
- **SHADOW `bus_reuse` with `MX5DR_TEST_PREGAP=1`.** The lifecycle fixture
  uses the authored clock. The reset row stays inside the `[1.9, 2.2) s`
  search window when a wall-clock pause delays the feeder.
- **Tunnel and cadence drives.** Each 20 ms step delivers input and waits
  for the worker to acknowledge the step and its offered sequence. The
  driver can pause between offers without changing their receipt ages.
- **`g3_stop`.** The worker acknowledges the offered sequence on each
  authored step. The real store thread holds its fsync hook until the
  worker exits. A test-only linker wrapper counts the successful fsync
  after release. The stop gate prevents the rename and the 15 s record
  must still be on disk. The drive keeps stepping past its authored end
  until the hook is seen and injected (authored budget `end_ms + 40 s`):
  the fsync rewrite of a stop this long is requested at the G3 tick only
  when the strict idle rule allows, and the rule is held by the journal
  race described under Stepped clock (these drives run the full log
  profile; no RAW-window pacing). A product that never starts the
  write ends in the named `g3stop_miss` dump with the drive's own journal
  rows, not a hang.
- **`g3_fault`.** The authored drive withdraws the assumed heading while
  the fsync hook is held. The driver releases it after the worker sets the
  mailbox stop flag, then checks cancellation and the retained record. The
  same end rule as `g3_stop`: the drive does not end before the fault chain
  (hook reached, injected 300 ms later, mailbox stop, release) completed
  plus a 2 s tail, bounded by the same authored budget; `g3fault_miss`
  names the miss with the newest tick's idle-rule reason
  (`mx5dr_test_g3_block`, step-clock builds only).

## Shared runs and physical lane

Shared tests emit `PHYSICAL ok` or `PHYSICAL not-judged`. Functional checks
apply on every attempt in either mode. The native lane judges wall times
with `MX5_PHYSICAL_LANE=1`. When an overrun could be explained by runnable
queue time or a detected stop and resume, repeat the whole case, up to two
times. The lane fails on the first undisturbed overrun. After three
disturbed overruns it prints
`physical verdict undecided on all three attempts` with the case name.
An overrun backed by thread CPU time fails immediately. The writer and stepped motion age checks sample the feeder and receiver. ASSIST withdrawal samples the driver
and worker. G3 capture stop also samples the journal writer because worker
exit waits for durable journal close. The G3 store thread stays held until
after the exit measurement.

| Case | Bounds and functional checks |
| --- | --- |
| ASSIST `source_fault` | The empty publication must land within 150 ms on the authored clock. The native lane applies the same bound to wall time. Withdrawal and generation retirement are mandatory. |
| G3 store | The lane requires a mailbox post under 50 ms and pending and completed reads under 5 ms. The shared test exercises real storage with reads during a blocked fsync and checks the store, cancel, stale request, epoch, and stop outcomes. |
| G3 capture stop | The worker exits with the fsync hook still held within the original 3 s stall window. The rename is stopped and the original record and its sequence survive. |
| Journal writer | The lane checks receive age, worker drain, and observer turn under 200 ms. The existing injected stall is held through observed worker progress for at least one second. The fixture sends one datagram at a time and requires all 80 events, zero late or rejected inputs, contiguous journal rows, and no drops. |
| Journal ring | Both modes require all 3,000 acknowledgements and consumer exit. An actual 5 s condition wait timeout with a long-pending request ends the stress immediately in both modes. The lane checks two 40 ms minimum waits, two 20 ms ready bounds, and 2 s request and join bounds. The first undisturbed acknowledgement over the bound fails immediately. |
| Stepped motion inputs | Both modes print each drive's maximum real send-to-read age. The lane first fails an undisturbed age at 200 ms, about ten input periods at 50 Hz. Every stepped BETA drive, all eleven G3 send cases, G3 stop, and all SHADOW drives and variants run in the lane. |

The motion feeder stamps each datagram before `sendto` and the worker stamps
it after `recvmsg`. While a step acknowledgement is owed, a probe datagram is
always in flight: the feeder puts one on the same socket after one 20 ms
wheel period, and whenever that probe has been read and the acknowledgement
is still owed 20 ms later, it sends the next one. A datagram therefore waits
through product work after the drain, including the credential check, the
decode of the last datagram of a step, the journal pump and the road to the
acknowledgement, including cadence withdrawal. The receiver stamps and
consumes each probe before decoding the authored stream, so product logic
never sees it; at most one probe is queued at a time beside a step's at most
five authored datagrams, inside the socket's ten slots. A probe must be
read before the next step advances. The feeder's journal wait runs on the
feeder thread, and nothing is ever subtracted from a physical score. The
motion poll, gear-ready handling, and product work anywhere in the turn all
remain in the send-to-read interval of a queued datagram.

The physical jobs use the same Make targets as the shared runtime tests.

| Job | Drives |
| --- | --- |
| `worker-stepped-turn-physical` | `test-stepped-beta`, 18 tunnel, budget, cadence, NO_FIX and G3 audit-fault invocations |
| `worker-stepped-g3-send-physical` | `test-stepped-g3-send`, 11 invocations including the paired send-byte identity check |
| `worker-stepped-shadow-physical` | `test-stepped-shadow`, 15 session and bus drives, seven pre-gap runs, stale raw and slow yaw |
| `g3-stop-fsync-physical` | `g3_stop`, including the worker exit verdict |
| `g3-store-poll-physical`, `assist-source-fault-physical`, `journal-writer-isolation-physical`, `journal-ring-ready-physical` | Mailbox, ASSIST, writer and ring checks |

The ARM runner always uses shared semantics for the physical fixture.
Converted SHADOW cases, `g3_send*`, `g3_stop`, `g3_fault`, G3 store, writer isolation,
and the event-driven LDS socket and motion backpressure cases run once.
The legacy retry wrapper logs each attempt and starts immediately.

| Legacy retry in ARM | Timing dependency |
| --- | --- |
| `runtime-lds-association-test` | Exchange and adoption of short-lived association records. |
| `worker-lds-source-test` | Retention of the first half until the other half arrives. |
| `journal-test --writer-other` | Actual writer flush age, lag and filesystem stalls. |
| Other G3 store and token drives | Wall-time store results and the separate post-stop wheel receiver. |
| Release DSO ASSIST | Real worker turns and snapshot leases in the uninstrumented release binary. |

## Reverse reset during a sensor gap (S136)

`test_worker_beta reverse_reset` and `reverse_reset_nogap` (study
`codex-20261126/s116`, `s116b`; reviews v116s, v116h) pin the rule-F
property that a pipeline reset during reverse must not fall back to an
assumed-forward seed. The drive reports FORWARD 100 ms into the session
and REVERSE at 200 ms (the ordinary forward-then-reverse order of the
car: a forward report normally arrives first) and keeps reversing at
36 km/h with GPS good; the tracking gate refuses
every fix while the latch holds, so BETA stays ARMED and nothing is
replaced. `reverse_reset` then offers nothing for scenario t in
(5400, 5900] (26 empty steps) and resumes without a new REVERSE message;
`reverse_reset_nogap` drives the same timeline without the gap.

- The reset scenario asserts exactly one `shadow_pipeline_reset` row,
  reason `MISSING_SENSOR`, operation `drain`, whose `input_ns` (the drain
  watermark) falls inside the authored gap and is strictly later than the
  last yaw stamp offered before the gap plus the sensor budget
  (`sample_age_max_ns`, 250 ms: a shortened sensor timeout would reset
  inside the budget, before motion resumes), and one `beta_reverse_latch`
  `cleared` row with reason `reset` (the reverse value was really
  dropped). After the inputs resume it asserts zero
  `assumed_forward`/`reverse_assumed_forward` rows, zero anchors accepted
  and zero `rev_assumed` anchors: rule F stays off until a real
  direction message. The nogap control asserts no reset row at all, so a
  gap that stops producing the reset fails the reset-row assertion
  instead of passing silently.
- Functional in both modes; the motion-input-age verdict applies like on
  every stepped drive. Red proof: the mutant keeping the rule-F block
  after a latch clear only while the pipeline has never seen a forward
  report (aa-dr/src/navigation/pipeline.cpp:1237, `af_blocked_` gated on
  `reverse_exit_seen_`, applied only inside a pod copy) passed the drive
  before the FORWARD report was authored and drove the amended drive to
  `reverse assumed rows: 1`, `rev_assumed=3`, one accepted anchor and
  `Assertion '!assumed_rows' failed`; the real code is green (see the
  S136 report for the run counts). The lower reset-window bound is red
  under a sensor-timeout mutant at 180 ms and green in the real code. A
  220 ms mutant is red only in some runs: the worker checks its deadline
  on 20 ms authored steps, and depending on the phase the drain lands at
  240 ms (caught) or holds until 280 ms like the real code. The
  navigation unit test, which drains at exactly 250 ms, catches the
  220 ms mutant every time.

## Standstill arithmetic

The ARM exact-zero check on `G3TokenWatch::distance_m` was wrong: a fused
multiply-add of the standstill raw count leaves a `3.47e-13 m` residual on ARM
(default build), while the contract is "no 2 m trigger", not IEEE zero. The test
now allows a 1 nm residual (three checks). No product arithmetic was changed.

## Fixture summary (moved from the aa-dr README on 2026-12-07)

The recovery fixture stops the wireless guard worker at its existing hang point.
With the worker still stopped, it kills the parent and checks that stdout reaches
EOF and the guard lock can be acquired. Both native and ARM tests use the same probe.

In `make test-collector`, the isolation fixture waits for the kernel to
report that the collector is stopped before running the journal writer and
AA send checks. It repeats those checks after reaping the killed collector.
The 120-second watchdog bounds a stuck fixture. The assertions check
completion and successful exit in each collector state.

The tunnel, cadence, `g3_send*`, `g3_stop`, `g3_fault`, and SHADOW lifecycle
drives hold an authored timestamp until the worker acknowledges the
published step and every offered motion record. The `g3_stop` fixture holds the real store fsync
step until the worker exits, then checks that the original record survived.
Both G3 drives check the parked write at 15 s and the rewrite at 60 s.
A clear idle rule must produce a store request in both modes. The native
physical lane also checks the request deadline when the rule stays blocked.

The real-time `g3_park` drive timestamps wheel and yaw samples on their
scheduled cadence. It keeps sending those samples and parked fixes until
the journal reports the second parked write. It checks that this write
started after 60 s of standstill, that its ignition-off flag is absent, that
the store thread completed one real fsync, and that sequence 2 reached disk.
A missing completion fails 30 s after the rewrite is due.

Shared runs print `PHYSICAL ok` or `PHYSICAL not-judged` for each wall-clock
bound. Authored deadlines, event counts, and record contents are mandatory
in both modes. ARMv7 emulation supplies functional evidence in shared mode.
The native physical lane runs with `MX5_PHYSICAL_LANE=1` and retries a
whole case only when scheduling evidence accounts for an over-limit sample.
The limit applies on the first undisturbed attempt. Three disturbed
overruns fail the case with its name.

The lane covers G3 mailbox post, pending and completed reads, G3 worker
exit during fsync, ASSIST fault withdrawal, journal writer isolation, and
journal ring waits and acknowledgement stress. A request that needs the
ring's full 5 s wait timeout fails both modes. The lane also fails when
the first undisturbed acknowledgement reaches 2 s.

Every stepped BETA and SHADOW drive checks its maximum motion input age
against 200 ms in the native lane. The feeder stamps each socket send and
the worker stamps each socket read. Both threads supply scheduler evidence.
While the worker owes a step acknowledgement, a probe datagram is always in
flight on the same socket: the feeder sends one after one 20 ms input
period and the next one whenever the last was read and the acknowledgement
is still owed 20 ms later. The probe is read and timed before decoding the
authored stream. The fixture's journal wait runs on the feeder thread, and
nothing is subtracted from a sample. The fixture names a missing step
acknowledgement after 15 seconds.
