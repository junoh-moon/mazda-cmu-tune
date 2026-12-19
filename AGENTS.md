# Guidance for automated contributors

This file applies to the whole repository (CMU TUNE, AA DR, the wireless Android Auto parts).
`aa-dr/AGENTS.md` adds AA DR's own history and rules.

## New data is for every feature

Whatever we are working on at the moment, every log the car sends back is collected for all of
AA DR, CMU TUNE and wireless Android Auto at once. So when new data arrives (a car log upload,
a drive record, a capture):

1. Keep it first, exactly as it came, under `aa-dr/private-data/vehicle-logs/`.
2. Answer the question it was sent for.
3. THEN GO THROUGH IT FOR EVERYTHING ELSE: EVERY FEATURE THIS REPOSITORY PROVIDES, AND EVERY
   FEATURE WE HAVE BEEN INVESTIGATING OR PLAN TO PROVIDE. FOR EACH, ASK WHETHER THIS DATA
   CONFIRMS IT, CONTRADICTS IT, MEASURES SOMETHING WE HAD ONLY ASSUMED, OR MAKES A PARKED IDEA
   POSSIBLE.
4. Write down what was found per feature, including "nothing new", so the next upload is not
   read from zero.
5. Investigate on your own, and keep digging until no ambiguity or open question is left. Answers
   such as "I don't know" or "this needs more investigation" are not accepted.

The topics so far: AA DR (position and heading, tunnels, the garage start, the guard and its
records), CMU TUNE (boot time and CPU, the Meters pages, the vehicle signals, the touch
installer), wireless Android Auto (the radio, the session, the phone), and the items on the
roadmap ("Goals" below; records in the folder READMEs).

## Goals

What this repository is for. Moved here from `GOALS_KO.md` on 2026-12-07; the file as it was is in
commit `d79d4d9c`. The state of each release is in its GitHub release notes, not here.

One car: a 2019 MX-5 ND2 with Mazda Connect NA 74.00.324A. What Miatafy (ScreenTune, Meters,
TrackTune) reports on the same hardware and firmware is the baseline to reach at least, re-measured
on this car, because the numbers are their claims.

The CMU TUNE stages:

1. **Internal optimisation.** Stop services this car cannot use, enlarge the browser cache, cut
   boot time and memory pressure. Items G1-x, their baselines and state: `tools/README.md`,
   `patches/README.md`, `car/README.md`.
2. **A dashboard like Miatafy Meters.** Shipped as `Meters`. Items G2-x and the data limits:
   `meters/README.md`.
3. **UI conveniences (low priority).** G3-1 skip the start-up safety notice (shipped in CMU TUNE
   1.2.4, recipe item `menus`); G3-2 wrap-around in the main menu and lists; G3-3 a shorter
   commander-knob scroll delay; G3-4 menu beeps off (vehicle warning sounds stay); G3-5 skip the
   start-up video, only when the system is confirmed ready; G3-6 remove the rear-camera warning
   text.
4. **Track functions (long term, like TrackTune).** Lap timing, USB drive logs (CSV, VBO,
   RaceChrono, GPX), G plot, corner statistics, shift light. Positions reach us at 1 Hz (measured
   on this car on 2026-12-19: AA DR fix interval median 1.003 s, stock `$GPRMC` every 1.000 s),
   so lap timing from position must interpolate. The receiver might manage about 2 Hz, but only
   with the stock navigation off it, which conflicts with P-2.

Outside the stages: wireless Android Auto (`waa/`) and AA DR, whose own goals G1-G3 are in
`aa-dr/docs/STATUS_KO.md` (a different numbering from the stages above).

Every stage keeps these conditions:

- P-1 AA TOUCH and AA DR keep working alongside every change.
- P-2 The LDS to Android Auto position path stays intact: never disable the Mazda navigation or
  compass services (Miatafy v1.0.11 fixed Android Auto positions freezing with them off).
- P-3 Every change can be undone: originals backed up, one-step restore, apply with rollback.
- P-4 Change only known firmware builds.
- P-5 Never send control commands on the vehicle CAN; work without a network.
- P-6 Keep car experiments few: solve with QEMU and static analysis first, then confirm in one drive.

Out of scope: touch while driving and Android Auto touch (already covered by TouchTune and
oem-aa-mod), wireless CarPlay (not used), ghost touches (no symptom), home-screen themes.

## Tests come first

The car can be tested only rarely, so the tests are the only check before a change reaches it.
A test that lags behind the code is worse than no test: it reports a pass for behaviour nobody
decided. In November 2026 a release found about a dozen such tests in its last gate run, days
after the changes that broke them, because each change had been checked with a subset of the
tests. These rules exist so that does not happen again.

1. **A behaviour change starts at the tests.** Before touching the code, find every existing
   test of the behaviour you are about to change: search the tests for its message text, exit
   code, file name and contract words, in every suite (`tests/`, `aa-dr/tests/`, `waa/tests/`,
   `waa/ap/tests/`). Change those tests to the new contract, run them, and see them fail. Then
   change the code until they pass. Adding a new test for the new behaviour while an old test of
   the old behaviour still exists is not enough.
2. **A bug fix starts with a failing test** that reproduces the bug. Keep the failing output: the
   commit message says what failed before the fix.
3. **"It would fail on the old code" is a claim to run, not to assume.** When you hand work to
   another agent, ask for the failing run on the old code as part of the result.
4. **Every change runs the release's whole test set**, not a chosen part of it. The release
   procedure is `./release.sh` (`check`, `aadr`, `unified`); what it runs is the set. A faster
   way to run the same set is welcome; a smaller set is not a substitute.
5. **A skipped test is a failed test.** A test that cannot run in the normal environment is
   fixed, moved into the set, or deleted. Do not leave tests that nothing runs.
6. **No silent retries and no "flaky".** A test that fails sometimes has a cause: measure it,
   fix the test or the code, and write the cause down.
7. **A stand-in for our own code must break when the real thing changes.** Prefer the real
   script with injected paths over a hand-written copy of its interface. Where a stand-in is
   needed, it must fail loudly when the real script starts calling something it lacks.
8. **One contract, one place.** When the same scenario is tested in several suites, a change
   has to find all of them (rule 1); when you meet such a duplicate, fold it into one.

## What tests cannot tell

A test checks the code against an expectation. It does not check the expectation against the
car. Every fixture that stands for the car (a file the stock system writes, a tool's behaviour
under the car's BusyBox, what a stock daemon answers) must name its evidence: a line of the
owner's car logs, the stock code, or a run of the car's own tool under emulation. Three car
failures of v1.6.0 and v1.6.1 were fixtures that encoded a belief the car's own records
contradicted.

## How a change reaches master

The owner wants to be able to cut a release from master at any moment (2026-11-28), so master
holds only finished work and nothing finished waits outside it.

1. **One branch per feature or fix**, from master, in its own worktree at
   `<repository top>/.worktrees/<name>`. No branch that collects several features: a finished one
   must not wait for a slow one.
2. **It goes in when it is finished**: its tests first (see "Tests come first"), reviews by a
   model other than the one that wrote it, and the whole test set green (rule 4 above).
3. **Then, in the same step, fast-forward master and push it to origin/master.** Do not hold
   finished work back locally (2026-12-02: master ran 184 commits ahead of origin for three
   days; 2026-12-09: 20 commits for hours). If the push is refused, ask the owner at once.
4. **Tags, GitHub releases and test ZIPs only on the owner's word.** The release procedure is in
   `README.md`.
5. **Remove the worktree and its branch right after the merge**, once `git status` in it is clean.
