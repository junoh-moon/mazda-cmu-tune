# Guidance for automated contributors

This file applies to the whole repository (CMU TUNE, AA DR, the wireless Android Auto parts).
`aa-dr/AGENTS.md` adds AA DR's own history and rules.

## New data is for every feature

Whatever we are working on at the moment, every log the car sends back is collected for all of
AA DR, CMU TUNE and wireless Android Auto at once. So when new data arrives (a car log upload,
a drive record, a capture):

1. Keep it first, exactly as it came, under `aa-dr/private-data/vehicle-logs/`.
2. Answer the question it was sent for.
3. Then go through it for everything else: every feature this repository provides, and every
   feature we have been investigating or plan to provide. For each, ask whether this data
   confirms it, contradicts it, measures something we had only assumed, or makes a parked idea
   possible.
4. Write down what was found per feature, including "nothing new", so the next upload is not
   read from zero.

The topics so far: AA DR (position and heading, tunnels, the garage start, the guard and its
records), CMU TUNE (boot time and CPU, the Meters pages, the vehicle signals, the touch
installer), wireless Android Auto (the radio, the session, the phone), and the items on the
roadmap (`GOALS_KO.md`, `PHASE2_KO.md`).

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
