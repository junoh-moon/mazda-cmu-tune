# Optional wireless AA, installer unit 2: candidate and single-use authorization (2026-11-18)

Scope: aa-dr side of the optional wireless Android Auto trial (waa) on NA 74.00.324A. This unit
installs an opaque payload, prepares a NORMAL-only wireless candidate configuration and lets
exactly one explicitly authorized later boot select it. No daemon launch, export, touch UI or
bundle wiring (unit 3). **No vehicle, phone, radio or original SM was used.** Nothing here
authorizes a vehicle trial; review round 1 (Codex, `codex12/REVIEW_UNIT2.md`, private research tree)
put the owner-facing entry on hold until the findings below were fixed.

## Design summary

- **Payload** (`packaging/common.sh` `waa_bundle_ok`/`stage_waa`/`publish_waa`): bundle folder `waa/`
  with `payload.sha256` listing exactly `libwaa-jciaapa.so`, `waa-daemon`, `ap/ap.sh`, `ap/lib.sh`
  (caps 2 MiB, 2 MiB, 256 KiB, 256 KiB). Installed to `/data_persist/mx5-aa-dr/waa/` (dirs 0700,
  daemon and AP helper 0700, others 0600). Only menu 1 of the persistent BETA install prepares it;
  any problem leaves aa-dr installed exactly as before and records the reason in `guard/waa-prepare`.
  Menu 1 also provisions the daemon's private state directory `/data_persist/waa` (root, 0700) if absent.
- **XML**: stock `BdsConfiguration.xml` plus one line, `serialPort id="16" name="AA Wireless"
  noOfInstances="1" critical="false" enabled="true" uuidServer=4DE17A0052CB11E6BDF40800200C9A66
  uuidClient=2AC15DBD01BE4334A0F46B0ED3456B43 writeDelay="3"` (`edit_bds.awk what=xml entry=waa`).
  The client UUID is a fixed private v4 UUID so the stack never searches phones for the AA UUID.
- **Candidate** `guard/normal.waa.trial`: the canonical normal result (template minus the IMU argument)
  plus exactly two differences: the shim first in jciAAPA's LD_PRELOAD (shim : libmx5dr : others) and
  `-configFilePath <waa XML>` on the stock normal bds arguments. The installer proves it by undoing both
  edits; the guard requires `candidate == transform(canonical)` byte for byte, and menu 1 records
  `prepared=yes` only after the guard's own `waa-check` accepts it (`reason=unverified` in a fixture
  without a guard). WCP never gets a candidate.
- **Authorization** `guard/waa-arm` (`mx5dr-waa-arm-v1`: issuing boot id and the SHA-256 of candidate,
  XML and payload manifest), created only by `mx5dr-guard waa-arm [new]` (wrapper `packaging/waa_arm.sh`)
  and withdrawn only by `mx5dr-guard waa-cancel` (menu 1 and menu 4 first thing, rebaseline register on
  both its no-op and changed paths, `waa_arm.sh --cancel`). Operation identity: once any request has
  been claimed by a boot (`guard/waa-consumed` exists) a plain `waa-arm` is refused `previous_grant`;
  only `waa-arm new` (`waa_arm.sh --new`, the operator's explicit new decision; unit 3 must ask for it
  separately) authorizes again, so a retried press can never create a second grant.

  `waa_arm.sh` results (last stdout line of every run, prechecks and usage errors included):

  | Result | rc | Meaning |
  |---|---|---|
  | `waa_arm_result=armed` | 0 | newly authorized, acknowledged after the durable grant |
  | `waa_arm_result=already_pending` | 0 | a request was already pending (checked first, before any product check); nothing new |
  | `waa_arm_result=canceled` | 0 | `--cancel` removed a pending request; checked barrier |
  | `waa_arm_result=active_this_boot` | 1 | this boot runs the wireless candidate; restart first |
  | `waa_arm_result=off reason=<why>` | 1 | refused (or `--cancel` found nothing: `nothing_pending`; no guard installed: `no_guard`), and only after the guard's locked, checked cancel established absence |
  | `waa_arm_result=uncertain` | 3 | everything else: lost or malformed answer, failed rollback or cancel barrier, busy guard, failed precheck (incomplete install, not installed, usage). A request may exist: run `--cancel` until it says `canceled` or `off` |

  `--cancel` needs only the guard (no installation record, works with an interrupted install).
- **Decision record** `guard/waa-last` (`mx5dr-waa-v1`: boot_id, requested=yes, committed, reason,
  trial). `committed=yes` names the staged path; it alone never authorizes a launch (see Q1).
- **"May wireless run"** is one predicate in arm and select, equal to the daemon's admission
  (`waa/daemon/storage.c` `storage_open`, `main.c` `stop_requested`): `/data_persist/waa` a real
  directory owned like the guard (root) with mode exactly 0700, no `bt-fail`, no `disable-next-start`,
  no `daemon.stop` entry of any type; anything unreadable refuses. Only an explicit new `waa-arm`
  retires a cooperative `daemon.stop` (unlink or empty-directory rmdir, checked directory fsync);
  never the incident latches. IMU: wireless needs positive evidence (template without the IMU
  argument, or an existing `bt-off` entry), no IMU failure record, and no IMU reset observed by this
  invocation (an in-memory veto that survives a failed `bt-fail` write). IMU behaviour and `bt-last`
  are unchanged.

## Durable order

Authorization (`waa-arm`, under the guard lock):
1. Checks in this order: nothing pending (reported first, whatever else changed), valid boot ids, not
   an active wireless boot, no earlier claimed request unless `new`, aa-dr verify ok, IMU definitely off
   and no IMU failure record, daemon admission (a `daemon.stop` allowed), inputs self-consistent.
2. A present `daemon.stop`: removed, state directory fsynced, absence verified; failure refuses.
3. Atomic `waa-arm` (exclusive temp, write, file fsync, close, rename, guard-dir fsync); on failure
   unlink + guard-dir fsync (rc 2, or 3 when that is unconfirmed).
4. `waa_arm=ok` printed and flushed with SIGPIPE ignored; if that fails the authorization is revoked
   again (rc 2/3). A writer killed after step 3 cannot certify anything: the wrapper then reads the
   guard status and reports `uncertain` (cancel and check again).

Selection (`select`):
1. 10 s alarm, guard directory, guard lock (non-blocking).
2. Claim, first thing on a recognised selection: pending name probed (only ENOENT is absent); rename
   to `waa-consumed`; guard-dir fsync; the pending name verified absent and the claimed entry a
   single-link regular file, then read. A failed rename, a same-inode rename or a pending name that
   survives is revoked (unlink or rmdir, guard-dir fsync, verified): `claim_failed_revoked`, else
   `claim_unresolved`; a failed barrier is `claim_unsynced`; an unusable entry `arm_invalid`. None of
   these can publish wireless in this invocation.
3. Same-boot fence: if `waa-last` already belongs to this boot it is kept and wireless is refused.
4. `waa-last` committed=no reason=claimed (atomic); if that fails, no wireless (`record_failed`).
5. Unchanged aa-dr path: stale-temp cleanup, eight pins, policy and boot fences, reset reports,
   evaluation (IMU veto recorded in memory), template, IMU decision and `bt-last`.
6. In-memory eligibility only: arm format, not the issuing boot, normal board, IMU decision string
   (`yes` refuses; only `no:off`/`no:not_installed` continue), the IMU veto of this invocation.
7. The bounded worker (below): IMU files (bt-off positively present, no bt-fail), the daemon's state
   directory and markers, then the optional inputs; on expiry or any doubt the canonical bytes.
8. Stage the chosen bytes (file and dir fsync); for wireless, `waa-last` committed=yes trial=<path>
   (atomic); a failure removes the stage and stages the canonical bytes.
9. `persist-state` then `last-boot` (each atomic); failure: no path, `state_write_failed`.
10. Print and flush (SIGPIPE ignored for wireless); failure: `print_failed`.
11. On exit, a claimed request without a final record gets `product_declined` / `not_eligible`.

Cancellation (`waa-cancel`): guard lock (5 tries, like `confirm`); unlink (or rmdir of an empty
directory) when present; the guard-dir fsync is performed and checked **also when nothing was
pending**; absence verified; `revoked | absent` (rc 0) or `unconfirmed` (rc 3); a failed print/flush of
that answer is rc 3 too.

Menus (`common.sh` `waa_disarm`): with a current guard (its binary carries `waa_cancel=`) the menus
always run `waa-cancel` and stop on anything but `revoked`/`absent` (busy guard, failed barrier, lost
answer: "try again"); no early return on a visibly absent name. Only without a guard or with a guard
positively identified as older than waa an unlink and a global sync. Menu 1 takes the menu
serialization (the kernel mount lock on the CMU) and disarms before parsing the bundle default mode,
options or storage, and refuses to run in a boot with a positive current-boot `waa-last`
(files of a live wireless boot stay until a verified new boot). Because every menu first needs the
guard lock through `waa-cancel`, no menu removes or replaces anything while a selection decides.

Worker (select step 7, round 3): every wireless-only lookup (IMU files, the state directory and its
markers, lock and state, the optional inputs) runs in the child; the parent does only in-memory
checks. The child closes the guard lock descriptor, points stdin/stdout/stderr at /dev/null and opens
its own guard directory; it exits non-zero when its answer cannot be written. The parent accepts a
candidate only after EOF, a reaped clean exit, and the authorized digest and the two-difference form
re-checked in memory; reaping is bounded and EINTR-safe on both paths (SIGKILL on expiry; a child stuck
in kernel I/O may stay a zombie until it ends, holding no descriptor of the parent's). The budget is
computed from the guard's own start (`times()`, wrap-safe unsigned difference, an error counts as no
time left), not by re-arming `alarm()`.

## Admission: guard versus daemon (`waa/daemon/storage.c` `storage_open`, `main.c`)

| Condition | Daemon at this commit | Guard before selection |
|---|---|---|
| `/data_persist/waa` missing | creates it (`mkdir 0700`) | refuses `state_missing`; menu 1 is the single creator (root, 0700) |
| not a directory / symlink / unopenable | fails | `state_unreadable` |
| owner not the daemon's uid | fails | `state_invalid` (expected owner root = the daemon's uid) |
| permission bits | `(mode & 0777) == 0700` | same mask (round 3; was 07777): 02700 accepted by both |
| `bt-fail`, `disable-next-start` (any type) | offers suspended | `waa_bt_fail`, `waa_disabled` |
| `daemon.stop` (any type) | exits (cooperative stop) | `daemon_stop`; only an explicit `waa-arm` retires it |
| `lock` held by another process | fails (`flock LOCK_EX|LOCK_NB`) | an exclusive holder: `daemon_lock_held`; a SHARED holder passes the guard's shared non-blocking probe but still blocks the daemon's exclusive lock (guard selects, daemon does not start; only another reader of the lock can do that) |
| `lock` not a regular file (directory, symlink) | fails (`O_CREAT|O_NOFOLLOW`) | `state_unusable` |
| `state` present but not a readable regular file | stops startup | `state_unusable` |
| `state` content unparsable or truncated | quarantines to `state.bad`, starts fresh; if that quarantine destination is unusable (e.g. a directory at `state.bad`), `storage_open` fails | not checked: the guard selects and the daemon does not start (later writes and free space can fail the same way) |
| boot id unreadable, credentials, BDS identity, AP, snapshot, later runtime checks | daemon only | not checkable before SM; the outcome is "wireless configuration selected, daemon did not start", which unit 3's launcher and daemon evidence must show |

## Residuals (honest)

- A cut before the guard holds its lock (or between the lock and the claim rename) leaves the request
  for a later boot; no guard invocation can cover a boot that never runs it. The trial procedure
  (unit 3) must keep the trial supervised through selection and, after any interrupted or ambiguous
  attempt, cancel durably and verify `waa_arm=absent` before the owner leaves.
- A claim whose directory fsync fails (`claim_unsynced`) may reappear after a power loss on storage
  that lost the rename; that later boot claims it again.
- `committed=yes` can remain after a cut between the positive record and the printed path.
- Menu 4 keeps the XML and payload (a live wireless boot may still use them) until menu 6 after a reboot.
- Owner presence independent of the guard and a privileged restore of old authorization files are
  outside this unit (see Review decisions). No product backup or restore path copies `waa-arm`,
  `waa-consumed` or `waa-last` back (menu 1 and rebaseline evidence copy only persist-state,
  last-decision and the source pins).

## Separate fix: rebaseline on the CMU (predates this unit, shipped since v1.0.4)

`rebaseline.sh` overwrote the resolved storage path `persist` (from `validate_persist`) with the guard
status field (`persist=$(field persist "$status")`); the mutating path then called `mount_rw enabled`
and ended `result=precheck_failed:locked` on the stock shell. Host fixtures never saw it because
`mount_rw` returns early with a fixture root. Fix: the parsed field is `guard_persist` (4 lines).
Tracked stock-shell gate: `tests/gates/g7_rebaseline.py` (empty prefix, real mount resolution).

## Review decisions, round 3 (Codex re-check `codex14/RECHECK_UNIT2.md`)

Done: M1 cancel as a checked recovery operation (barrier also when absent, acknowledgement failure
propagated, wrapper `uncertain` until a checked cancel succeeds, pending before product checks, one
result line on every path, `--cancel` on an incomplete install, `previous_grant`/`--new` operation
identity); M2 menu serialization before any early exit, no fallback against a current guard, menus
wait for the guard lock, no menu 1 in a live wireless boot; M3 every wireless-only lookup in the
bounded worker, complete and verified worker answer, bounded reaping, no inherited lock or output
descriptors, wrap-safe timing; M4 the admission table above, exact receipt fields and exact bds argv.
The packaging test that expected `off` after an unconfirmed cancel now expects `uncertain`.

## Review decisions

Accepted and done: U1 claim first, U2 acknowledgement and cancel, U3 rebaseline, U4 daemon admission,
U5 bounded optional work, U6 definite IMU evidence and veto, U7 status truthfulness, U8 guard check
before `prepared=yes`, U9 revoke before any early exit and base-only on optional space shortage, U10
cancel under the guard lock and keep live dependencies on menu 4, and the test-honesty items (syscall
oracle, rebaseline order, installed tool contents, the new cut positions and errno injections).
Not accepted now: evidence of owner presence independent of the guard ("next supervised boot or
never" beyond what a guard can know; unit 3 trial procedure), and authenticating a privileged restore
of old authorization files (outside the root-owned trust model; no product path restores them).

Questions from the first report, with the lead's decisions:
1. Launcher contract: yes. Unit 3 must match SM's live `-f` argument against `waa-last`'s trial path
   and never trust `committed=yes` alone (Codex's unit-3 contract in its review is authoritative).
2. The pinned reference commits of the identity tests (guard `d2f0de3f`, packaging `cf5d9257`) stay.
3. G9's waa cut-point selection is a tracked option: `--pattern REGEX` (with `--bt-stock`, `--waa-arm`).

## Test inventory

- `tests/recovery/test_guard_waa.py` (29): authorized boot once; same boot; issuing boot; aa-dr
  decline; WCP; claim before every other step (stalls in reports, after the IMU record, at the claim
  barrier; cut before the claim leaves only the request); claim postconditions (directory at the
  destination, same-inode rename, second link, failed rename, failed revocation, failed barrier);
  acknowledgement (full and closed stdout, unconfirmed rollback, kill after grant); cancel; daemon
  admission (missing, 0755/0710, file, symlink, unreadable, each marker, stop retirement);
  IMU states and the reset veto with a failed `bt-fail` write; optional stall, no time, FIFO; status
  validation; each input changed; candidate shape; permissions; oversize/absent payload; malformed
  authorizations; fsync failures; EROFS/EIO/ENOSPC from an LD_PRELOAD interposer on each
  create/write/rename; full or closed stdout on select; cuts after the claim; concurrency; strace
  syscall-order oracle (claim, barrier and nothing earlier; positive record, attempt, last-boot
  barriers before stdout; arm and cancel barriers before their answers); existing rules; stale
  temporaries; outputs equal to the reference guard without an authorization.
- `tests/packaging/test_waa_install.py` (25), `test_bds_parse_qemu.py` (8, original bds parses the
  exact waa XML: `radio_open count=8 ids=5,8,9,10,11,12,14,16; exit 1`).
- Gates: `tests/gates/g7_rebaseline.py` (new), `g9_powerloss.py --pattern/--bt-stock/--waa-arm`.
- Round 3 additions (each failed on 987dcab first): guard `test_cancel_is_a_checked_recovery_operation`,
  `test_pending_is_reported_before_a_product_refusal`, `test_a_repeated_press_never_arms_again`,
  `test_wireless_only_stalls_stay_in_the_budget`, `test_worker_answer_must_be_complete`,
  `test_worker_holds_no_parent_descriptor`, `test_daemon_storage_state_that_cannot_work`,
  `test_receipt_fields_are_exact`; packaging `test_one_result_line_on_every_path`,
  `test_menus_never_bypass_a_busy_current_guard`,
  `test_menu1_revokes_before_any_early_exit_and_refuses_an_active_boot`,
  `test_bds_argv_is_matched_exactly`, `test_uncertain_outcomes_are_reported_as_such`.

## Integration with unit 3a (launcher, stop, export), 2026-11-19

Installer-owned hooks (Codex unit 3a `codex15/REPORT.md` §5):
- H1 space: `install.sh` adds `waa_space.sh` (2.5 MiB daemon logs, snapshots, launcher logs, metadata,
  editor staging) to the four payload sizes for both the probe and the accepted total; a failed helper,
  non-numeric output or a failed probe takes the optional `no_space` path (base-only install).
- H2 autostart: the staged autostart is rendered again with `edit_autostart.awk -v wireless=1` only after
  the optional payload was published, the state directory provisioned and the guard's own `waa-check`
  accepted the candidate (`prepared=yes reason=ok`); any other install (no payload, no_space, guard
  refusal, a fixture without a guard) keeps today's block byte for byte. The extra line is one
  background job in the NORMAL block only, started after the guard returned and before SM, which does
  not wait for it. Uninstall's existing block removal strips it; a v1.0.10 upgrade re-renders through
  menu 1; rebaseline never edits autostart (contract 1), and after its candidate invalidation the line
  stays but has nothing to launch.
- H3 tools: `waa_arm.sh start_waa.sh stop_waa.sh waa_export.sh` are installed (0644, root) whenever the
  bundle supplies them with its `waa/` folder (also when the payload is not prepared: stop and export
  serve an earlier trial's private state). Menu 4 keeps them like every tool; menu 6 removes the tree.
- H4 stop fence: `uninstall.sh` (menu 4 and direct) runs `stop_waa.sh --menu-locked` (this bundle's, else
  the installed one) when `/data_persist/waa` exists, after the menu/mount lock and the install lock and
  before any policy change or guard lock; a timeout defers the removal with nothing changed. Single order:
  stop fence (daemon.stop, launcher gate, daemon exit, AP release) → guard cancel inside stop_waa →
  `waa_disarm` (a second locked, checked cancel: `absent`) → policy removal. The calls are sequential,
  so no lock is held across another's wait.

Launcher change (Codex's `start_waa.sh`): before any check that can write, the worker exits 0 when
`guard/waa-last` does not name this kernel boot (every ordinary boot: reads only, no `launch.log` or
guard-directory refusal file). A receipt of this boot (positive, negative or extended) keeps Codex's
refusal logging.

Launcher predicates against what the guard writes (checked against 6076383):
- positive receipt: the guard writes exactly `mx5dr-waa-v1`, `boot_id=<36>`, `requested=yes`,
  `committed=yes`, `reason=ok`, `trial=<staged path>` with a final newline (waa_record), and the trial is
  `std::string(mkdtemp dir)+"/sm.conf"`: the launcher's six-line byte comparison matches.
- "newer same-boot decision": the guard writes `last-decision` (boot of this kernel) only when a
  persistent selection declines; after a wireless selection that happens only for a second invocation in
  the same boot (`same_boot`). The launcher then refuses (`selection_superseded`): conservative, correct.
- guard status under the selection lock: `status` takes no lock, so the launcher holding `guard/lock`
  cannot deadlock it; the fields it requires are those the guard prints for the wireless boot
  (`selected_this_boot=yes`, `last_decision=none`, `waa_state=ok` (the daemon's `lock` is not yet held),
  `waa_inputs=ok` (self-consistency after the claim), `waa_this_boot=yes:ok`). The guard lock fd 6 is
  inherited by the daemon across exec and closed by it after `storage_open` (`WAA_LAUNCH_GATE`), so a
  later `confirm` or menu cancel is not blocked by a running daemon.

Boot-time sequence, end to end (what each stage leaves):
1. autostart, owned NORMAL block: `mx5dr-guard select` under `timeout -t 15`; SM gets the printed path or
   the stock file (guard records: `bt-last`, `waa-last` when a request was claimed, `persist-state`,
   `last-boot`, `last-decision` on a decline).
2. same block: `start_collector.sh` (unchanged), then the detached `start_waa.sh --worker "$MX5DR_TRIAL"`
   (returns at once), then the backgrounded `confirm` (unchanged); SM starts.
3. launcher worker: silent exit in an ordinary boot; otherwise `/tmp/mx5dr-waa-once`, the policy and
   receipt checks, waiting up to 90 s for SM and BDS argv, the guard status under the guard lock; a
   refusal is one line in `/data_persist/waa/launch.log` (or `guard/waa-launch-refusal`).
4. daemon: exec with `WAA_STATE`, `WAA_BDS_XML`, `WAA_AP`; `storage_open` takes its lifetime lock, closes
   the inherited gates; logs `daemon.log`, `state`, `volatile.snap`; stop and export through
   `stop_waa.sh` / `waa_export.sh` (SAVE LOGS, menu 4).

Found by the G9 waa selection on the integrated bundle: a power cut between `mkdir /data_persist/waa`
(umask 022, mode 0755) and its `chmod 0700` left a directory that `stop_waa.sh` refuses
(`unsafe_state`), so menu 4 stayed refused on every retry. Menu 1 now creates the directory with
umask 077 (0700 in one step); `test_integration_hooks` fails without it. A sibling widened by anything
else still blocks menu 4 by design (Codex's stop helper); menu 6 cannot run before menu 4 either.

## Round 4 (codex16 re-check `codex16/RECHECK_UNIT2_R3.md`, lead triage in BOARD.md)

- Capability of the installed guard (`common.sh` `waa_guard_kind`): current (its bytes contain
  `waa_cancel=`), legacy (read succeeded, marker absent), none (no guard file), unknown (not an
  executable regular file, or the read failed). `waa_disarm` stops on unknown (menu 1, menu 4 and
  rebaseline report it and the operator retries); a raw unlink plus sync is left only for none and
  legacy. `waa_arm.sh --cancel` reports `off reason=no_guard` only with no guard file and no visible
  pending name; every other non-current case is `uncertain`.
- `waa_arm.sh` defines its result line before loading `common.sh` and loads it once in a child first,
  so its own checks (unmarked fixture root, non-root shell) also end with `waa_arm_result=uncertain`.
  Consumer rule for unit 3b: no result line, more than one, or an rc that does not match the line's
  table entry = `uncertain` (a shell that cannot start the script at all prints nothing).
- `waa_active_boot` is three-way: 0 active (positive receipt of this kernel boot), 1 inactive (no
  positive receipt, or one of a verified different boot), 2 unknown (positive receipt or an unreadable
  record, kernel boot id unreadable). Menu 1 (any mode, OFF included) refuses on 0 and 2; a CHANGED
  rebaseline register refuses on 0 and 2 (`result=precheck_failed:waa_active`, nothing changed); an
  unchanged register still only cancels.

Considered and not taken, with the reason:
- Decision identity across a grant's whole lifetime (codex16 item 1): every shown sequence needs two
  explicit operator presses, with at most one pending grant and one wireless boot per grant, and no
  automatic retry exists; a persisted identity adds state without a realistic hazard (lead triage).
- Closing arbitrary inherited descriptors in the verifier child (codex16 item 4, first half): its only
  callers are the owned autostart block and our installer scripts; the child closes the guard lock and
  standard descriptors, is bounded and is killed on expiry.

Tests (each failed on 17dead3 first): `test_unknown_guard_capability_is_unresolved`,
`test_result_line_even_when_common_sh_cannot_load`, `test_unknown_boot_identity_refuses_replacement`,
`test_changed_rebaseline_waits_for_a_new_boot` (host sh and host BusyBox ash).

Round 4 additions (codex17 `codex17/REVIEW_HOOKS.md`, Part 3 and H3/H4):
- One press never reports uncertain and then boots wireless (Codex reproduced it: grant published,
  acknowledgement lost, next boot wireless). After any arm without a definite answer (lost or
  garbled acknowledgement, a killed or failed guard, rc 3), `waa_arm.sh` runs the guard's locked,
  checked cancel itself while it still holds the menu serialisation: confirmed `revoked`/`absent`
  ends `off reason=arm_unconfirmed` (rc 1, the owner presses again); only an unconfirmed or busy
  cancel ends `uncertain` (rc 3). It never arms again by itself. Test:
  `test_lost_arm_acknowledgement_is_withdrawn` (host seam; busy-cancel variant), plus the stock-ash/ARM
  replay recorded in the round report.
- What software cannot close: power lost after the guard published the grant and before the wrapper
  could withdraw it; the grant survives and the next boot may be wireless. Owner-facing sentence
  (Codex): "A press authorizes at most one later wireless boot, pressing again after a failed or
  canceled request can issue a new grant, and an uncertain or missing result means you must stay
  parked and cancel until the display confirms canceled or off before restarting."
- Menu 4 relies only on `uninstall.sh`'s serialised stop fence (this stick's helper, else the installed
  one); the separate pre-call in `trial` is gone, so a base stick can remove a wireless-prepared
  install and a wireless stick no longer stops twice. A timeout says removal was deferred and the
  installed product and its policy are kept. Test: `test_base_stick_menu_4_on_a_wireless_install`
  (no daemon; held daemon lock: deferred, aa-dr root and OEM files byte-identical).

## Round 18 cross-review (Codex changes eb278a8..adc4de6, `codex18/RECHECK_R4.md`)

Reviewed as the owner of the unit-2 guarantees. Verdicts:
- `waa_arm.sh`: sound. The guard calls, final acknowledgement and any withdrawal run before
  `cleanup`, so inside the menu lock; every guard call there is bounded (the guard takes its lock with
  `LOCK_NB`, at most five one-second retries for `waa-cancel`). Each path prints exactly one result line:
  the pre-load trap is replaced by common.sh's own before any output, then by `finish_arm`. The withdraw
  after a detected write failure runs only for `armed` (a grant this press made); `already_pending` is
  never withdrawn. The ambiguous-reply path (round 4 D) does withdraw whatever is pending, including a
  grant an earlier press confirmed. A garbled reply cannot tell the two apart, so this is the safe
  direction, and the final display (`off reason=arm_unconfirmed`) is true. Cancel with no guard visible
  is now `uncertain`, not `off reason=no_guard`. That is strict but safe. Uninstall keeps the guard,
  so in practice this case occurs only after menu 6 or on a CMU that was never set up; the touch screen
  must not offer Cancel there.
- `common.sh` receipt reader: sound. It has exactly the guard's `waa_parse_last` shape (six lines, a
  `committed=no` record must have `trial=none`, a positive one `reason=ok` plus a trial path) and a valid
  stored UUID; anything else is unknown and refuses replacement.
- `common.sh` helper pin: sound, with an upgrade cost. A base-only menu 1 keeps the installed wireless
  `stop_waa.sh`/`waa_export.sh` (they serve the earlier trial's private state). A later base stick
  whose pin differs refuses menu 4, SAVE LOGS and menu 6 and asks for the matching wireless stick. The
  pin guards against version skew: an old helper sourced with a newer stick's `common.sh` could
  misreport a stop. With today's single release no skew exists. Recommendation for the release
  process: the pin file keeps the digest of every shipped helper revision that is still compatible,
  and the resolver accepts any listed digest. Not changed here.
- `uninstall.sh`: sound. The order stop fence, then `waa_disarm`, then policy removal is unchanged;
  the helper comes from `waa_stop_capture`.
- `export_logs.sh` (not this unit's file): a lookup refusal leaves an empty `mx5dr-diagnostics-*`
  staging directory on the USB stick. It contains no archive and no receipt. Cosmetic only.

Change (common.sh, `waa_guard_kind`): a regular, non-symlink guard file without execute permission is
now `inert`, not `unknown`. Such a file cannot run a selection or hold the guard lock (the
stop helper's `waa_guard_exec` already treats it as absent), so the menus' disarm withdraws a grant
beside it as for a legacy guard. Menu 1 replaces it; menu 4 completes when no grant is pending.
Explicit Cancel still requires a current guard. An unreadable, symlinked or non-regular guard stays
unknown. Residual: a guard process started before the mode changed. That requires a chmod during a
running selection, which no normal path does.

Tracked tests. Each failed against the 477f936 scripts (swapped in, then restored); the inert one also
failed against adc4de6.
In `test_waa_install.py`: `test_cancel_without_a_guard_is_never_off`,
`test_garbled_arm_reply_is_withdrawn`, `test_output_failure_withdraws_only_a_new_grant` (/dev/full;
its `already_pending` half is a guard against over-withdrawal and passes on both),
`test_damaged_positive_receipt_is_unknown`, `test_installed_stop_helper_must_match_the_stick_pin`
(writable helper, writable tools directory, symlink, other bytes, missing; then the pinned bytes),
`test_guard_without_execute_permission_can_be_repaired_by_menu_1`.
In `test_waa_capture.py`: `test_base_stick_save_logs_uses_the_pinned_installed_helpers` (no daemon:
verified; held lock: timeout, partial only, no receipt; other bytes: refused, no archive),
`test_base_stick_purge_resolves_the_pinned_verifier`.

Round 21 (codex21 `RECHECK_TOUCH.md`): `waa_guard_kind` now reads the whole guard file (`cat`) before
it trusts grep's answer. Stock BusyBox grep returns 1 ("no match") for a file that opens and then
fails with EIO, which would have made a read error look inert or legacy; a read error stays unknown
and the grant is kept. Not taken: a touch recovery route for an installed guard that lost its
execute bit while a request is pending. No normal install, update or removal path creates that
state (the installer sets the mode before the rename). If it ever happens, the touch entry shows
Unknown and refuses the steps that could restart the car; repairing it needs the shell menu 1.
Touch-entry stock gate (`tests/touch_wireless_stock.sh`): the stock BusyBox sentinel, 27 direct checks
of the production functions under stock ash (7 s), and three full touch runs (Ready; TRY ONCE to the
read-back; CANCEL) took 134 s in total on the shared server at load about 4. The full branching
fixture runs on the host shells. The off-boot recovery with the real helpers is
`tests/touch_offboot_stock_test.py` (51 s).
