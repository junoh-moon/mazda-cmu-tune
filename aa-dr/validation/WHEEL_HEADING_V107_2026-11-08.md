# v1.0.7 front-wheel heading in GPS outages: pre-registration (2026-11-08)

Owner-approved plan. This file was written before any `src/` change. Sections 1 to 6 are the
pre-registration. Section 7 is filled in after the code and replay work and does not change 1 to 6.

## 1. Rule

- **Where it applies.** It applies only while BETA is in a GPS outage, after a GAP control that
  succeeded: `beta_mode_ == 0` and the BETA core is seeded. Outside an outage, the BETA rate is the
  shipped gyro rate, `event_rate(yaw, 2048)`, unchanged.
- **Rate.** The yaw rate fed to the BETA core for each integration interval is
  `omega = (dF - eps * v) / T` rad/s, clockwise positive (the same sign as the product's gyro rate):
  - `dF` is the front left-right wheel-speed difference in m/s: VIM slot 0 minus slot 1 (section 4).
  - `v` is the mean speed of the four wheels in m/s.
  - `T = 1.50 m` is the track. This is 10.61 deg/s per km/h of difference.
- **eps.** eps is learned in every drive (section 2). With fewer than 10 blocks, eps = -0.055 %
  (-0.00055).
- **Start.** The wheel rate applies from the start of the outage. There is no mixing with the gyro;
  11 mixing schemes failed against this rule.

## 2. eps learner (`src/navigation/wheel_heading.h`, header-only)

- **Input.** Every drained wheel event and every new GPS fix that BETA sees (mode 1/2).
- **Good fix.** A fix is good when all of these hold:
  - it is a valid GPS position with a course in [0, 360);
  - its speed is at least 10 km/h;
  - its HDOP is in (0, 3];
  - it is a new UTC second;
  - the reverse latch is not 1.
- **Block.** A block is 5 consecutive good-fix intervals that also meet all of these:
  - each interval is at most 1.5 s;
  - the whole block is at most 6 s;
  - wheel events are continuous, with no gap over 0.5 s.
- **Block sums.** Each block stores:
  - `SF = sum(dF * dt)` and `SV = sum(v * dt)`, in m;
  - `dc` = the sum of the wrapped course changes, in rad.
- **Estimate.** Least squares over the newest 128 blocks (a ring):
  `eps = sum((SF - T*dc) * SV) / sum(SV^2)`.
- **Lifetime.** The learner starts empty with each process. Pipeline resets do not clear it, and
  nothing is written to disk.

## 3. Runtime fallbacks

The gyro rate (the shipped rule) is used for one interval when any of these holds:

1. no wheel event has been drained, or the newest one is more than 250 ms older than the interval
   end;
2. that event has `wheel_zero_conflict`;
3. the interval's reverse state is not forward (`reverse_active != 0`);
4. either front wheel is at or below 0.05 m/s. This is the pipeline's per-wheel stop definition, and
   it also covers ABS sensors that read 0 when slow. At a standstill, the existing stop handling
   runs unchanged;
5. the wheel rate is not finite or is above the core's physical limit (2 rad/s).

## 4. Slot mapping and sign (step 1, measured before coding)

- **Data.** The script is `private/research/aa-dr-107/an/slots.py`. It uses the motion_batch type-1
  windows of 12 exports (2026-10-07 to 2026-11-07) and keeps only speeds above 20 km/h.
- **Pair 0-1 follows the gyro best.** Its correlation with the gyro is 0.956 to 0.996 per export
  (pooled 0.983). Pair 2-3 is at 0.78 to 0.976 (pooled 0.961).
- **Track.** The pair 0-1 regression slope is +10.2 to +10.85 deg/s per km/h in the clean exports,
  which is a track of 1.47 to 1.56 m. Two 2026-11-07 boots read 7.9 and 8.6, with lower correlation
  for both pairs; that is a gyro-side effect. The pooled slope is +10.41 (1.53 m). 10.61 (1.50 m)
  is consistent, so it is kept.
- **Driven pair.** Under hard acceleration (more than 1.5 m/s²), pair 2-3 runs ahead of pair 0-1 by
  +0.28 to +1.21 % of speed in 9 of 10 exports with such samples. While cruising it runs ahead by
  +0.04 to +0.24 %. So 2-3 is the driven rear pair and 0-1 is the front pair. This is consistent with
  `dw01`/`dw23` in `yaw_study_log.h` and with the offline study.
- **Sign.** The slope of the clockwise gyro rate against `(w0 - w1)` is positive. So slot 0 is left,
  slot 1 is right, and `omega = +(w0 - w1 - eps*v)/T`.
- **eps check.** The median `(w0 - w1)/v` on the same samples is -0.02 to -0.08 % (it includes
  curves). This agrees in sign and size with eps = -0.055 %.

## 5. Gyro shadow and logging

- **Gyro shadow.** At the start of each outage, the BETA core is copied into a shadow core. The
  shadow core gets the same intervals with the shipped gyro rate (fixed zero 2048). It never feeds a
  publication, a gate or any decision; only the record rows read it.
- **`exit_jump`, schema 2.** Adds:
  - `gyro_brg` and `wheel_brg`: the shadow's and the product core's body heading in degrees, at
    their last integrated interval of the pipeline outage that started at this record episode's
    loss time or later;
  - `gyro_dbrg` and `wheel_dbrg`: fix bearing minus each of those (wrapped);
  - `wheel_steps` and `gyro_steps`: the intervals that used the wheel rate and the gyro rate.
  - All are null or 0 when no matching pipeline outage exists.
- **`fix1`.** Adds two elements at the end of `d`: sum(raw0 - raw1) and sum(raw2 - raw3) over the
  row's accumulation interval, in counts of 0.01 km/h. Their sample count is the existing
  `wheel_n` (element 12), because every wheel event adds to both sums.

## 6. Revert criterion and replay judgement

- **Revert criterion (fixed now).** Wait until at least 20 GPS outages of at least 30 s with both
  headings (`wheel_dbrg` and `gyro_dbrg`) are logged on the owner's car. Then compute the paired
  difference `|wheel_dbrg| - |gyro_dbrg|`. If the bootstrap 95 % CI of the mean difference lies
  entirely above 0 (wheel worse), the next release defaults back to the gyro. Otherwise the wheel
  stays.
- **Offline evidence behind the rule (2026-11-07/08).**
  - **Data.** 19 real tunnels with wheel data, from cmu-20261107 (8 h), cmu-20261101-roz6 and
    cmu-20261104-hqab.
  - **Exit heading error, median/p90.**

    | Tunnel length | Shipped BETA (gyro, fixed zero 2048) | Front-wheel differential |
    |---|---|---|
    | >60 s | 12.8/30.3° (position p90 473 m) | 5.9/10.2° (178 m) |
    | <30 s | 3.3/6.0° | 4.6/11.5° |

  - **Mixing schemes.** 11 mixing schemes failed against "front wheel only from outage start".
  - **eps.** eps varies about 0.03 % between drives. Learning in the same drive beat other-drive eps
    (120 s holdouts 9/0 vs 6/3).
- **Replay check (step 4).** `tools/replay_beta` from HEAD (old) and from this tree (new) is run on
  every private boot it accepts.
  - **(a) Identity.**
    - Every LOCATION send of a mode other than 0 is byte-identical.
    - Every BETA journal row before the first mode-0 POSITION of each boot is identical.
    - Differences after a GPS return (the heading carried across the return) are listed with how
      long they last. They are not a failure.
  - **(b) Exit headings.** For each replayed outage with BETA replacement, three exit heading
    errors are compared with the GPS course of the first good fix (at least 20 km/h, within 8 s
    after the return):
    - the old run's last sent bearing;
    - the new run's `wheel_dbrg`;
    - the new run's `gyro_dbrg`, which should match the old run.
  - **Contradiction, which means STOP and report without tuning.** Either of these:
    - for outages over 60 s, the new median exit error is not below the old one;
    - for all outages of 30 s or more, the wheel is worse than the old gyro in the majority of
      pairs.
    - A gyro shadow that does not reproduce the old exit bearing within 1 degree on most outages
      is reported as a defect.

## 7. Results (written after the implementation; sections 1-6 unchanged)

### Implementation

- **`src/navigation/wheel_heading.h` (new).** It holds:
  - `wheel_yaw_rate` and `wheel_rate_usable` (the section 3 conditions);
  - `WheelEps` (section 2);
  - the `WheelEpisode` record.
- **`Pipeline` (`pipeline.h/.cpp`).**
  - The SPEED event carries the front difference and the slower front wheel.
  - `beta_position` feeds the learner and starts or ends the outage. The gyro shadow is a copy of
    the BETA core made at the successful GAP.
  - In `beta_step`:
    - the wheel rate replaces the gyro rate in the outage;
    - the shadow core steps the same interval with the gyro rate;
    - the rotation budget now integrates the rate actually used.
- **Core constraint.** The core rejects two intervals that share one yaw evidence (the same producer
  sequence) with different rates. In the outage, every BETA interval therefore restates the yaw
  evidence with a fresh local sequence (as `latch_evidence` does for reverse). Its timing is
  unchanged. A GPS return reseeds the core, which clears that history. The MODEL core gets the
  original interval.
- **Record rows.** `drive_record_log.h` (fix1, exit_jump schema 2), plus `log_profile.h` and
  `runtime.cpp` to hand over `wheel_episode()`.
- **`tools/analyze_logs.py`.** It accepts both the 13- and 15-element fix1 and exit_jump schema 1
  and 2, and reports the new exit fields.
- **`tools/replay_beta.cpp`.** Hands the episode to the record rows. The opt-in `--heading-trace`
  also prints the outage flag, the shadow heading and the learner state.
- **Row size bounds.**
  - fix1: 130 to 172 B; exit_jump: 640 to 660 B; the row buffer is 768 B.
  - Worst case of the drive rows: 576 to 729 KB/h. The actual 1 h flapping test: 236 KB.
  - The fix1 rows of a normal drive grow by about 10 B each.
- **Version.** `packaging/bundle-version` 1.0.7.

### Changed test expectations

Before v1.0.7, the synthetic plans had four equal wheels while the yaw turned. In an outage, the
wheel rate of such a plan is a turn of -eps*v/T, and while turning it disagrees with the yaw. So:

- **`tests/navigation/test_beta.cpp`.**
  - **Fixture.** `run()` now gives the front pair the difference whose wheel rate under the eps
    fallback equals `Plan::turn` (default 0, straight), rounded once to 0.01 km/h.
  - **Turning tests: the wheels turn with the yaw.**
    - `tunnel_restart_with_yaw_leading_the_wheels_stays_engaged`: 0.2 rad/s from the start of
      motion. Its reverse message at LOST_MS+9000 never fires (not on the 100 ms grid), so the
      restart is forward and the heading follows the wheels.
    - `tunnel_keeps_data_validity_and_accepts_turns`: 0.2 rad/s.
    - `budget_formula_and_limit` (the turn case): 0.3 rad/s from the yaw window that covers the loss.
  - **Exact 0 rotation pins became tolerances.** The straight synthetic wheels leave a rounding
    residual of up to about 4e-5 rad/s in the outage.
    - `latch_seeds_from_change_only_stream`: bearing within 0.01 deg of 0 and equal to the wheel
      heading; rotation < 2e-4 rad.
    - `budget_formula_and_limit` (straight case): rotation < 5e-5*t.
    - `tunnel_zero_wheel_yaw_holds_heading`: the held bearing equals the wheel heading, within
      1e-4 rad of 0. The gyro shadow is exactly 0.
  - **Gyro-path tests now read the gyro path from the shadow.** In an outage the product heading
    follows the wheels, so these tests read `wheel_episode().gyro_heading_rad`, which is the shipped
    rule:
    - `yaw_window_mean_is_exact`;
    - `rail_run`, used by the rail tests. Its rail budget check drops the rotation term: the
      product's rotation is the identical wheel rate in both runs, and the core still adds the rail
      excess.
- **`tests/runtime/test_drive_rows.cpp`.**
  - fix1 exact rows end in `,0,0` and gain a case with front and rear sums.
  - New exit_jump cases: with an outage, with an older outage, with a failed shadow.
  - Size and budget bounds as above.
- **`tests/replay/test_replay_beta.py`.** `wheel_raws()` makes the synthetic VIM wheels turn with the
  yaw. It is used by `write_fixture` and by `test_replay_g3_garage.py`'s `write_trip`. Without it,
  the pseudo-outage `--check` coverage fell to 0.56 and the garage heading tests failed by 149 deg,
  because the synthetic wheels did not turn.
- **`tests/replay/test_replay_drive_rows.py`.** fix1 has 15 elements; the straight fix1 front sum is
  -2 counts per event, and the rears are equal. exit_jump schema 2 with both exit headings.
- **New tests in `test_beta.cpp`.**
  - `wheel_rate_sign_and_scale`;
  - `wheel_rate_fallback_conditions` (every condition, plus reverse and a stopped front wheel in the
    pipeline);
  - `eps_learner_converges_and_falls_back` (synthetic eps -0.04 % recovered within 2e-6; fallback
    below 10 blocks; a re-poll, a bad fix and a wheel gap; the pipeline learns at 36 km/h but not at
    9 km/h);
  - `gyro_shadow_never_changes_the_output` (two gyros, identical output; while the GPS is valid, the
    wheels change nothing; the record stays after the return).
- **New test in `tests/tools/test_analyze_drive.py`.** `test_v107_rows`.

### Replay check (step 4)

- **Setup.**
  - 35 private boots: every boot that `replay_beta` accepts, from the 2026-10-07 to 2026-11-07
    exports. Each boot is taken from the export that holds most of its rows; one boot has no
    position rows.
  - Both sides use the G11 flags (`--real-only --g3 on --g3-send on --g3-garage off`, one G3 store
    chained).
  - Old = `HEAD` (`a103c24`). Scripts and outputs are in `private/research/aa-dr-107/`.
- **(a) Identity.**
  - All 12,219 LOCATION sends of a mode other than 0 are identical.
  - All 58,393 BETA journal rows before each boot's first outage are identical.
  - 927 of 3,775 mode-0 sends differ (the outage bearing and position).
  - Exit codes are identical.
  - The per-tick heading trace (8 boots with outages) is identical before the first outage.
  - **Shadow.** In every outage that starts from a GPS-refreshed estimate, the gyro shadow equals the
    old product heading at every tick (within the 0.05 deg print precision).
  - **Chained outages.** In the two outages that begin 4 s after a previous return, the shadow
    starts from the carried wheel heading, which is not the old product's.
- **(b) Exit headings.** The error is the heading at the last outage tick minus the GPS course of
  the first fix at 20 km/h or more within 8 s after the return. All three columns are taken at the
  same instant.

  | Outage | n | old (HEAD) median/p90 | gyro shadow | wheel (v1.0.7) | wheel better/worse | mean(abs wheel - abs old), 95 % CI |
  |---|---|---|---|---|---|---|
  | <30 s | 13 | 4.2/6.1° | 4.2/6.0° | 5.5/15.4° | 4/9 | +2.6 [+0.4, +5.2] |
  | 30-60 s | 7 | 6.5/11.8° | 6.5/11.8° | 3.9/9.3° | 6/1 | -2.9 [-6.1, +0.4] |
  | >60 s | 4 | 13.8/25.9° | 13.8/25.9° | 4.4/11.9° | 3/1 | -8.3 [-23.1, +7.4] |
  | ≥30 s | 11 | 10.2/17.0° | 10.2/17.0° | 3.9/11.1° | 9/2 | -4.9 [-11.3, +1.0] |

  - **Not in the table.** Two further trip4 outages (244 s and 93 s), where the old product had
    withdrawn: wheel 29.0° and 4.4°, gyro shadow 27.4° and -7.3°.
  - **eps learned in the replays.** -0.04 to -0.12 % (4 to 124 blocks). The replay sees only the
    raw windows, so the real product learns from more blocks.
- **Judgement against section 6.**
  - No contradiction. Over 60 s, the median falls from 13.8° to 4.4°. At 30 s or more, the wheel is
    better in 9 of 11.
  - This matches the study: >60 s 12.8/30.3° to 5.9/10.2°; <30 s 3.3/6.0° to 4.6/11.5°.
  - Short outages are worse with the wheel, as the study found. The pre-registered rule (wheel from
    the outage start) is kept, and no tuning was done.

### Verification

- **Host tests.** `make test` exit 0 (2026-11-08, `-j3`):
  - `test_beta` 83,603 checks;
  - navigation 3,977 checks;
  - drive rows passed;
  - 1,363 Python tests, 57 skipped. The skips are private fixtures or tools that are missing: the
    stock identity fixture (39), `qemu-arm` for the bds parse check (6), private trips, release
    bundles, golden vectors, pyosmium and the ND CAN log.
  - **dbus.** The collector targets need dbus headers, which this host lacks. They were built with
    `HOST_DBUS_FLAGS` pointing at an unpacked `libdbus-1-dev` deb in the private scratch area.
  - **Timing flake.** An earlier `-j6` run under extra load failed `test_journal`'s
    writer-age timing check once. It passed alone and in the final run.
- **ARM build.** `tools/build_arm.py` with `tools/m3-toolchain` (GCC 4.9.1) printed
  `Verified ARM build`.
  - It was built from the working tree, not from a clean pinned clone; this is not a release build.
  - The first attempt failed on `std::remainder`, which is missing from that libstdc++. The code
    now uses `::remainder`, as `pipeline.cpp` already did.

### Limits

- **Chained outages and the revert analysis.** For an outage that starts shortly after a previous
  return, the shadow starts from the product's carried wheel heading. The revert analysis should
  leave out exit rows whose outage started within 10 s of the previous exit fix. Both times are in
  the rows: the start is `fix_ms - lost_ms`.
- **Shadow timing in the exit row.** The shadow and wheel headings come from the newest pipeline
  outage that started at or after the record episode's loss. Their value is the one handed over
  with the last observation before the row was written.
- **`wheel_n`.** It also counts the samples of the two fix1 difference sums. No separate count was
  added.
- **Evidence level.** Host, replay and ARM compile only; no vehicle run.
