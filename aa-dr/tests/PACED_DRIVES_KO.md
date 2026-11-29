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
| `runtime/test_worker_beta.cpp` (10) | **Converted.** All `g3_send*` scenarios use stepped test time. | Their verdict depends on a fresh wheel stream and on the POSITION cadence; these were the S117b red. |
| `runtime/test_g3.cpp` (3) | Kept real; one exact boundary test added. | The store-thread rows measure a real 3 s fsync and a separate thread. `g3_clock_ns(CLOCK_MONOTONIC)` in the store thread is deliberately not the runtime clock. |
| `runtime/test_journal.cpp` (24), `runtime/test_journal_ring.cpp` (4) | Kept real. | Writer thread, ring condition waits, stdio backlog and file durability. The pure 250 ms flush decision was measured separately in Q17a's journal prototype; changing these live tests would stop testing the real writer. |
| `collector/test_collector.py` (7), `collector/test_phone_imu_rx.py` (11), `phone_imu/interop/rig.py` (8) | Kept real. | These assert the product's own wall-clock heartbeat, PING, poll and quiesce deadlines under real sockets and a hung peer; input staleness is not the verdict. |
| `gates/soak_worker.cpp` (2), `gates/g7_multiboot.py` (1) | Kept real. | Soak classification and the guard fallback are physical-time behaviour. |
| `recovery/test_guard.py` (1), `test_guard_persistent.py` (1), `test_guard_waa.py` (5) | Kept real. | A hung selection must release startup within a real deadline. |
| `packaging/test_waa_stream.py` (7), `test_waa_selftest_timeout_qemu.py` (3) | Kept real. | Stock-`ash` timeout and install budget; a stepped test clock cannot move the shell or QEMU guest. |
| `navigation/test_live_pipeline.cpp` (1) | Already stepped. | It injects an authored clock through `clock_fn`; no change needed. |
| `adapter/runtime_assist_test.cpp` (1) | Kept as a pure decision test. | A fixed 150 ms validity slice, not a real-time feed. |

The socket queue-full/loss, motion backpressure, `destroy`, fsync, journal-durability
and gate timing tests are real concurrency or physical-time measurements. They
stay on real primitives: stepping their clock would make the check meaningless.

## Stepped clock

`MX5DR_TEST_STEP_CLOCK` is defined only on the `test_worker_beta` target in
`aa-dr/Makefile` and in the matching cross-build in `tests/run_arm_all.sh`.
Both test builds must define it: the first ARM run went red because that
second build lacked the macro, so the worker never acknowledged and the
fixture's 2 s watchdog fired (`k-s125h-arm-1130-030126`,
`stepped_clock_fixture.h:51`, load 0.66, three attempts). Under that macro:

- `runtime.cpp::clock_ns` returns `mx5dr_test_clock_ns` while
  `mx5dr_test_clock_on` is set; otherwise it keeps the real `CLOCK_MONOTONIC`.
- `navigation/channel.cpp::checked_time` uses the same shared clock for the
  250 ms ingress check, so ingress and G3 freshness cannot disagree.
- The worker acknowledges a completed drain (`mx5dr_test_drain_done`) and a
  completed turn (`mx5dr_test_worker_turn`). The fixture advances the clock by
  one authored 20 ms step only after both acknowledgements. A 2 s wall watchdog
  fails a worker that never acknowledges.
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
  newest **drained** wheel; 349 and 350 ms fresh, 351 ms stale. Added as
  `wheel_freshness_boundary()` in `runtime/test_g3.cpp`.
- The paced stale control (`g3_send_nofix_stale`) withholds wheels for 240 ms of
  authored time while yaw continues; the window ends with `why=wheel_stale`.
  The healthy drive, including a deliberate 360 ms wall-time feeder pause
  (`g3_send_nofix_late`), still ends with `why=first_fix`.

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

## The separate `destroy` cause

S114 left this open after 25 focused passes (one-sided 95% upper bound 11.3%).
This branch does not touch `test_worker_session` and does not step its clock.
Six more focused attempts under six same-core burners passed (6/6,
`mba-runs/q-1130-025837-825366`). That adds no cause; the earlier failure is
still unexplained and is not declared flaky. It was not chased further.

## Standstill arithmetic

The ARM exact-zero check on `G3TokenWatch::distance_m` was wrong: a fused
multiply-add of the standstill raw count leaves a `3.47e-13 m` residual on ARM
(default build), while the contract is "no 2 m trigger", not IEEE zero. The test
now allows a 1 nm residual (three checks). No product arithmetic was changed.
