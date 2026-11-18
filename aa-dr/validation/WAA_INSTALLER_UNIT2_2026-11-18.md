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
  XML and payload manifest), created only by `mx5dr-guard waa-arm` (wrapper `packaging/waa_arm.sh`,
  results `armed | already_pending | active_this_boot | canceled | off reason=… | uncertain`) and
  withdrawn only by `mx5dr-guard waa-cancel` (menu 1 first thing, menu 4 first thing, rebaseline
  register on both its no-op and changed paths, `waa_arm.sh --cancel`).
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
1. Checks: aa-dr verify ok, nothing pending, valid boot ids, not an active wireless boot, IMU definitely
   off and no IMU failure record, daemon admission (a `daemon.stop` allowed), inputs self-consistent.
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
6. Eligibility: arm format, not the issuing boot, normal board, IMU, daemon admission.
7. Optional inputs in a forked child under its own budget (3 s, never more than the deadline minus a
   3 s reserve; `no_time` below that); the parent keeps stdout, reads the verdict and candidate bytes
   through a pipe and kills the child on expiry (`inputs_timeout`). Optional files open non-blocking
   and are type-checked before any read.
8. Stage the chosen bytes (file and dir fsync); for wireless, `waa-last` committed=yes trial=<path>
   (atomic); a failure removes the stage and stages the canonical bytes.
9. `persist-state` then `last-boot` (each atomic); failure: no path, `state_write_failed`.
10. Print and flush (SIGPIPE ignored for wireless); failure: `print_failed`.
11. On exit, a claimed request without a final record gets `product_declined` / `not_eligible`.

Cancellation (`waa-cancel`): guard lock (5 tries, like `confirm`), unlink (or rmdir of an empty
directory), guard-dir fsync, absence verified; `revoked | absent | unconfirmed` (rc 3).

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
