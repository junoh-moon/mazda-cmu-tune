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
| `runtime/test_worker_beta.cpp` (10) | **Three converted.** Only the three B rows in the stepped `g3_send*` cases use test time. The other seven stay real: two `nofix_rearm` rows and five G3 store scenarios. | Their verdict depends on a fresh wheel stream and on the POSITION cadence; these were the S117b red. The seven are re-arm, store-cancel and journal timing. |
| `runtime/test_g3.cpp` (3) | Kept real; one exact boundary test added. | The store-thread rows measure a real 3 s fsync and a separate thread. `g3_clock_ns(CLOCK_MONOTONIC)` in the store thread is deliberately not the runtime clock. |
| `runtime/test_journal.cpp` (24), `runtime/test_journal_ring.cpp` (4) | Kept real. | Writer thread, ring condition waits, stdio backlog and file durability. The pure 250 ms flush decision was measured separately in Q17a's journal prototype; changing these live tests would stop testing the real writer. |
| `collector/test_collector.py` (7), `collector/test_phone_imu_rx.py` (11), `phone_imu/interop/rig.py` (8) | Kept real. | These assert the product's own wall-clock heartbeat, PING, poll and quiesce deadlines under real sockets and a hung peer; input staleness is not the verdict. |
| `gates/soak_worker.cpp` (2), `gates/g7_multiboot.py` (1) | Kept real. | Soak classification and the guard fallback are physical-time behaviour. |
| `recovery/test_guard.py` (1), `test_guard_persistent.py` (1), `test_guard_waa.py` (5) | Kept real. | A hung selection must release startup within a real deadline. |
| `packaging/test_waa_stream.py` (7), `test_waa_selftest_timeout_qemu.py` (3) | Kept real. | Stock-`ash` timeout and install budget; a stepped test clock cannot move the shell or QEMU guest. |
| `navigation/test_live_pipeline.cpp` (1) | Already stepped. | It injects an authored clock through `clock_fn`; no change needed. |
| `adapter/runtime_assist_test.cpp` (1) | Kept real, wall-clock paced. | The observer polls until 140 ms and must see the explicit withdrawal before 150 ms. This is a real deadline, not a pure decision test; it is converted in the last section. |

The socket queue-full/loss, motion backpressure, `destroy`, fsync, journal-durability
and gate timing tests are real concurrency or physical-time measurements. They
stay on real primitives: stepping their clock would make the check meaningless.

## Stepped clock

`MX5DR_TEST_STEP_CLOCK` is defined only for the `test_worker_beta` and
`test_worker_session` builds in `aa-dr/Makefile` and `tests/run_arm_all.sh`.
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
  offered sequence and the turn completed. A preceding or empty turn cannot
  satisfy the wait. A 2 s wall watchdog fails a worker that never makes
  progress and prints `fixture_step_stall` with the awaited step, the last
  acknowledgement, and expected versus observed progress before aborting.
- The paced drive spaces its offers in real time and sets the product clock to
  the authored time of each offer. The product therefore sees a 20 ms input cadence
  no matter how late the host was. Before `pthread_join` the switch is turned
  off so the worker's once-per-second stop check runs on real time again.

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
- **G3 store poll.** The shared suite requires reads during the blocked
  fsync and checks both pending and completed result paths against the 5 ms
  bound. A 30 ms block on either path is a red control.
- **ASSIST source-fault withdrawal.** The host case uses an authored
  deadline and independently measures physical time from injection to empty
  publication. A 236 ms delay inside the worker fails. A pause in the
  polling observer is outside the deadline.
- **SHADOW `bus_reuse` with `MX5DR_TEST_PREGAP=1`.** The lifecycle fixture
  switched to the same authored clock as the paced drives. A 236 ms feeder
  pause at the bus boundary no longer moves the reset row out of the
  `[1.9, 2.2) s` search window.
- **Wall-clock `g3_stop` feeder.** It spaces motion offers from the actual
  preceding offer, so a late turn cannot fill the small motion socket with a
  catch-up burst. The real worker stop and in-flight fsync checks still run.
- **Journal-ring request and stop predicates.** Shared runs check the
  ready predicates against a stall watchdog. The lane checks the original
  20 ms bound with a qualified measurement of each wait.
- **Writer-stall fixture.** The product drain has a 200 ms verdict, and the
  sender must deliver all 80 records with zero late or rejected inputs.
  A 250 ms product block fails. A scheduler suspension can make the
  physical measurement inconclusive.

## Shared runs and physical lane

Run the commands below with `MX5_PHYSICAL_LANE=1` in the physical lane.
The default shared run takes each case once. Exit 77 means the functional
checks that the sample allows completed and the physical sample was
inconclusive. In the lane, `run_fixture_case.sh` repeats only exit 77, up
to twice, and names the failed case if all three attempts are inconclusive.
G3 does the same within its lane command.

The product thread stamps call entry and return or handoff. For ASSIST the
fixture producer stamps injection and the worker stamps publication when the
adapter releases the candidate mutex. Observer time is outside the measured
interval. Thread CPU time and Linux runnable queue time account for time on
CPU and time waiting to run. Product waits, including sleeps and I/O, remain
in the interval. An over-limit observation that could be explained by
scheduling or a process stop and continue is inconclusive. An over-limit
sample backed by CPU time fails even if it was also preempted.

| Case | Qualification and verdict |
| --- | --- |
| Host ASSIST `source_fault` | The replacement callback proves the live snapshot. More than 50 ms from that proof to fault injection makes the stimulus inconclusive. The test advances the worker clock with authored input and charges requested runtime waits while the fault is pending. The first successful empty publication must be within 150 ms of injection on both clocks, inclusive. The fixture also checks withdrawal and generation retirement. |
| G3 shared store | The fixture must receive at least two pending reads during a blocked fsync and receive the completed result. Each measured pending or completed call must return in under 5 ms. Store, cancel, stale request, epoch and stop outcomes remain mandatory. |
| G3 physical store | A fresh mailbox and held fsync per attempt. The lane requires a qualified post under 50 ms and qualified pending and completed reads under 5 ms. |
| Writer isolation | At most one datagram awaits the receiver, which drains for at least 1.8 s and until the sender completes. Three seconds without sender progress fails with `fixture_writer_sender_stall`. Authored ingress and all 80 records are mandatory. Each qualified drain must finish in under 200 ms. Physical receive age and the observer turn must also stay below 200 ms to qualify the lane. The stalled writer observation must land between 500 and 750 ms. |
| Journal ring | The shared test checks the already-ready request and stop predicates against a watchdog. The lane also checks that both return in under 20 ms, covering bounded delays that avoid the watchdog. |
| SHADOW lifecycle | Each step acknowledges the matching turn and all offered records, including the bus revision boundary. A stall beyond the turn watchdog names the pending step and newest drained sequence. The bus reset and input fences are checked on authored time. |

```text
g3-store-poll-physical|180|cd aa-dr && make build/test_g3 && MX5_PHYSICAL_LANE=1 build/test_g3 --store-poll-physical
assist-source-fault-physical|180|cd aa-dr && make build/test_runtime_assist && MX5_PHYSICAL_LANE=1 sh tests/runtime/run_fixture_case.sh build/test_runtime_assist source_fault
journal-writer-isolation-physical|180|cd aa-dr && make build/test_journal build/test_journal_ring && MX5_PHYSICAL_LANE=1 sh tests/runtime/run_fixture_case.sh build/test_journal --writer-isolation && MX5_PHYSICAL_LANE=1 sh tests/runtime/run_fixture_case.sh build/test_journal_ring --wait-physical
```

The ARM shard runs converted SHADOW, paced `g3_send*`, G3 store and writer
isolation cases once. Its writer isolation run provides functional evidence
only. It uses shared semantics even if the lane flag was exported, and an
inconclusive timing sample completes the case. The writer isolation
physical lane is on the host. The legacy retry list is `runtime-lds-association-test`,
`worker-lds-test`, `worker-lds-source-test`, `journal-test --writer-other`,
the other `worker-beta-test` cases, and `run_unwind_dso runtime-assist`
against the release library. ARM reports those retries by case.

## Standstill arithmetic

The ARM exact-zero check on `G3TokenWatch::distance_m` was wrong: a fused
multiply-add of the standstill raw count leaves a `3.47e-13 m` residual on ARM
(default build), while the contract is "no 2 m trigger", not IEEE zero. The test
now allows a 1 nm residual (three checks). No product arithmetic was changed.
