# libwaa-jciaapa.so — jciAAPA preload for native wireless Android Auto

Makes the stock jciAAPA (NA 74.00.324A `jci/aapa/blmjciaapa.so`) run its ordinary wired session state
machine for a phone that reached `aap_service` over TCP. Daemon contract: [CONTROL.md](CONTROL.md).
Gate: `waa/tests/blm/run.sh` (and `--mutations`, whose controls patch a temporary copy of the source:
`waa/tests/blm/mutations/`). Design and evidence (addresses, layouts):
`private/research/wireless-aa-20261118/jciaapa/DESIGN.md` (private).

Build: `make -C waa/shim [OUT=dir] [CROSS_COMPILE=...]` with the pinned m3 GCC 4.9 toolchain and
aa-dr's ARM flags. The Makefile rejects TEXTREL, any NEEDED beyond libc/libdl/libpthread and any
export beyond the hook symbols (`EXPORTS`), and any import of `time`/`sleep`-family functions; only
`GLIBC_2.4` symbol versions are required. No build variable changes behaviour.

| Hook | Kind | Wireless action |
|---|---|---|
| `eDevMgrRegisterProcess` | export | pin ok: registers forwarding wrappers for jciAAPA's mirror-ctl callbacks; captured only if the registration returns success |
| `eDevMgrGetDeviceSettings` | export | the fake handle is always answered here (transport 1, known AA device); the real devicemanager never sees it |
| `aap_start_session` | export | wireless start: device transport 1 → 2; installs the status observer on the live session; marks wired starts |
| `aap_device_connection_status` | export | transport 1 → 2 for the pseudo serial |
| `CDRP_SetDeviceSettings`, `CDRP_SetConfirmationDialogResult` | export | the pseudo serial never reaches jciCDRP; MTP mode ends the wireless attempt |
| `CDRP_ConnectedDeviceSignal_enable` | export | pin ok: wraps the CDRP device callback (events held during a wireless session) |
| `RM_CONS_UnsubscribeFromEvent` | export | lifecycle boundary: retires the shim (see below), then forwards |
| `SM_SVC_IsRunning` | export | the BLM's service loop sees the stop: retires the shim (sticky if it comes before activation) |
| `SM_SVC_HandlePing` | export | runs as a job on jciAAPA's single worker: executes the shim's receiver (listener) request there, so it is never a second requester next to the BLM's own synchronous `aap_*` requests (v3.4); samples `aap_session`; makes the recovery's `ResumeLastMode` call (v3.7) |
| `JCIDBUS_signal_create` | export | the BLM's `NotifyBTConnectionComplete` signal (built only in `ActivateAapSession`) sets `activated`; its `StartBtConnection` sets `btstart` (v3.5); both `BTPairingRequest`/`StartBtConnection` are logged (`bt-signal`) |
| `aap_create_session` | export | stream mode (CONTROL.md v3.6) |
| `aap_send_key_input` | export | recovery (CONTROL.md v3.7): inside the 15 s window after the shim's resume call, ONE MEDIA_PLAY pair from the pinned BLM goes to libaap_interface itself; everything else to the next definition (oem-aa-mod's filter when preloaded after the shim) |
| libaap_interface session status word (+0x24) | data, chained | installed only from `aap_start_session` or `arm` (session known live); never touched on a timer |
| libaap_interface pairing-request word (+0x34) | data, chained | installed with the status word; the phone's in-session Bluetooth pairing request sets `pairreq` |

Contract v3.4 (adversarial round 1, CONTROL.md): `listen` and a cold `arm` hand their receiver request to the
worker job above (reply ≤ 8 s; `worker-busy` if the worker did not start it within 2 s); state fields
`aap_session`, `activated`, `pairreq`; `why=usb-aa-attached`; `last_end=start-error`; `cleanup=unconfirmed`
also cleared by a later session's progress; the hold queue counts live entries and swallows the CDRP type 0
of a store a departure cancelled; ring events carry their own time; the log rotates once (`log`, `log.1`).
Caller checks on hot hooks (every ping, every signal) test the BLM's cached segment range (adv2).

The wireless daemon arms the receiver using the BCA device slot. The stock device list receives
`WAA-BCA<n>` as the serial, `Android` as the display name and an empty Bluetooth address.
The shim log records the command result and worker timing. See [the FIFO contract](CONTROL.md).

**Activation.** INSTALL checks the full SHA-256 of both stock libraries against
`aa-dr/packaging/firmware.sha256`. On each wireless boot the daemon starts one verifier
before radio recovery. It requests CPU 1, takes kernel read leases on the two open files and
hashes those same descriptors against the shim's compiled pins. It publishes a completed verdict at
`/tmp/waa-receiver-pin/ready` by rename. Only a complete match authorizes activation.
The directory is private to root on the CMU's tmpfs. The verifier holds the record lock and
sleeps with the leases until daemon exit or a writer asks for either file.

On its first H12, H1 or H7 call the shim checks the full boot ID, compiled pins, live record
lock, and both paths' device, inode, size, mtime and ctime. It matches each loaded base to the
backing device and inode the verifier mapped from its leased descriptor, checks both active
read leases in `/proc/locks`, then checks the two interface words in memory. Checking the
backing mapping catches a replacement even if the verified path was restored before the hook.
The leases also cover same-timestamp writes. A writable open or shared writable mapping
already in use prevents the verifier obtaining its read lease. A later write-open breaks it.

If the first hook arrives before publication, the verifier has died, the record is invalid
or from an earlier boot, or the leases, file metadata or mappings cannot be checked, the
calling thread hashes both stock paths itself. It compares the full SHA-256 digests against
the same compiled pins and performs the same mapped-word checks. This also applies to a
wired start with the daemon absent. A match preserves the usual callback wrappers and H12
attribute selection, including a valid derived AAC file. The shim makes the decision once
per process. A later publication does not change an active session.

A digest mismatch, a change to a verified file, a different mapped inode, or a failed
interface word check leaves the stock callbacks and XML in place. Failure to read a file
during the shim's own hash also refuses activation. When the daemon observes `pin=failed`,
it stops offers for that boot (no file; the next boot checks again). A successful self-check
publishes `pin=ok`. A process without the BLM creates no shim files or thread.

Successful activation resolves the real functions and creates the FIFO, wake pipe and control
thread before publishing `pin=ok`. The existing pin row reports `verifier=daemon` for a
daemon decision or `verifier=self fallback=<reason>,` for a synchronous hash. On either
path, `hashing N ms` comes from the process that did the verification, `stock_wait_ms=N`
measures the first hook through the pin checks, and `activation N ms` includes synchronous
setup. An unexpected library path is refused before either verifier runs (`verifier=none`,
hashing −1 ms). These fields contain no device or network identifiers.

As before, the admission decision applies to the mapped libraries at activation. Subsequent
changes to process memory or writes to its backing files after admission are outside that
check. The boot ID, record lock and kernel leases prevent reusing yesterday's proof or a dead
verifier's record. The OS, the privileged verifier and the shim are trusted.

**Ownership record** (round 3 replaced the post-after-unlock scheme with the delivery queue below). One mutex protects the attempt state and its token, who owns the receiver
session (wireless attempt *n* or wired, set in `aap_start_session`), teardown/unconfirmed/detach debt,
the hold queue, identity and readiness inputs. Critical sections assign, copy, scan the bounded queue
and wait on a monotonic condition; the ownership mutex is never held across a call into the BLM, a real
function or any I/O: the decision is taken under the lock and executed after it. The separate arm
mutex (`arm` against retirement) is held only while `arm` installs the observer on the live session; the
listener request runs on jciAAPA's worker and retirement waits for a running one (withdraws a pending one). A status is attributed through the owner and attempt token; the fake
attach decided at TCP accept is posted only if that attempt is still the current one when it is
posted. Hooks do no file I/O, no sleeping, no logging; after each change they write one nonblocking
byte to a private pipe (EINTR retried, EAGAIN means already readable). The control thread drains the
pipe and then re-evaluates all work before it sleeps (`poll` without timeout while idle). All timers
use CLOCK_MONOTONIC.

**Hold queue.** Device events (devmgr attach/detach, CDRP device signals) that arrive while a wireless
session or its teardown owns jciAAPA's device record go into one queue of 32 entries, in arrival
order across sources and safe with any number of producers. One phone plus one USB device produce at
most about six events during a hold (attach, detach, CDRP 4/0 per device, plus a repeated attach), so
32 leaves a wide margin. A device that leaves while held cancels its attach(es) and its CDRP store; a
re-registration or disable of a callback makes entries for the old target stale (dropped). On
overflow the extra event is delivered immediately (never dropped), the attempt ends, and wireless is
unavailable for the rest of the process (`overflow=1`). Held events are replayed by the control thread
after the old session's terminal status has been forwarded to the BLM (its ClearDeviceInfo job is then
ahead of them in the worker queue).

**Retirement.** `AapProc::UnInit` calls `AapConnectionManager::UnInit` (which stops an active session,
then calls `UnsubscribeFromRMEvent` → `RM_CONS_UnsubscribeFromEvent`) strictly before `RaceAap::UnInit`
(→ `aap_destroy_session`); this is the only call site of that import in the BLM. At that boundary the
shim withdraws a receiver request the worker has not started, waits for one it is running (≤ ~6 s), ends
any attempt without a fake callback, and
retires for the life of the process: `ready=0` (`why=retired`), `arm` refused, the remembered session
address cleared, no session access on any thread, held and later device events forwarded unchanged.
`AapConnectionManager::UnInit` does nothing when its own Init did not complete, but Init enables the
CDRP device signal only on its success path, immediately before it marks itself initialised; without
that registration `ready` stays 0, so no `arm` can have succeeded in that case.

**Teardown.** Every wireless end is a fake devmgr detach (a cable pull) queued on the BLM worker. If
the end comes before the receiver acknowledged the start, the detach is held until its next status
(≤ 3 s): the receiver answers a stop during its start with 0x109, which jciAAPA does not retry.

## Review decisions (round 1, 2026-11-18)

Accepted and implemented: see `private/.../jciaapa/DESIGN.md` §7. Rejected, with reasons:

- *Request-id echo for every command, FIFO-replacement detection:* one daemon writes one command at a
  time and waits for `cmd_seq`; a restarted jciAAPA is recognised by the `gen` field. The extra protocol
  adds failure modes without covering a realistic case.
- *Coherent multi-field snapshots / owner generation in every transition:* the fields that decide
  behaviour (state, teardown, held events, identity) are now ordered by the S1/S6/S7 changes; the state
  file is a monitoring view written by one thread, and the readiness predicate `ready` is computed in
  one place.
- *Reporting ring drops explicitly:* the event ring is diagnostic only; the gate no longer reads it
  (assertions use the BLM log, the peer libraries and the IPC boundary).
- *Descriptor-relative, no-follow file handling:* everything on the CMU runs as root; the minimal
  `lstat` owner/type/mode check plus `O_EXCL` state temp file is the agreed sanity check.

## Review decisions (round 2, 2026-11-18)

Accepted (R1–R8): see the round-2 table in `private/.../jciaapa/DESIGN.md` §8. Not accepted:

- *Reconciling physical device presence after an unconfirmed cleanup:* documented residual. A USB
  phone plugged in while a receiver did not confirm a stop may need a re-plug; wireless stays
  unavailable until the next clean terminal status. Reconciling would need a devmgr device-list
  re-query and a synthetic re-attach, which is more state than the case justifies.
- *FIFO inode-replacement monitoring:* private 0700 directory, single owner, restart detection by
  `gen`; replacing the FIFO is not a realistic event.
- *Grammar hardening of the FIFO parser beyond what the single-writer daemon sends:* the daemon is the
  only writer and sends fixed formats; the parser already rejects NUL, over-long lines and bad keys.
- *No `eDevMgr` deregistration hook:* the BLM imports no devmgr deregistration function; retirement
  covers its shutdown.

## Round 3 (2026-11-18)

- **Listener IPC once per generation (T1).** The receiver keeps its TCP listener for the life of its
  session (`aap_service`: a TcpListener is replaced only by an update with another address, destroyed
  only by `aap_service_destroy_session`, and its accept thread stops only after 20 consecutive accept
  failures). The first successful `aap_update_info` for an ip:port is remembered; later arms for it do
  no receiver IPC after checking the listening socket in `/proc/net/tcp`, and fall back to one IPC if
  it is gone. Residual: the first arm of a generation can hold the stop boundary for one IPC (receiver
  reply wait 6,000 ms > SM stop_timeout 5,002 ms) only if a service stop coincides with it AND the
  receiver does not answer.
- **One delivery queue and one in-flight slot (T2).** Fake attach, fake detach and held/ordered
  physical events go through one FIFO; one delivery at a time, re-validated (attempt token,
  registration generation, retirement) and paired with its callback under the lock immediately
  before delivery. The control thread is the dispatcher; the status-callback thread runs the same
  dispatcher only to put a decided fake detach ahead of its own status job (the BLM must see the
  detach first, L4a). A physical event that finds nothing queued, in flight or held is delivered by
  its own thread through the same slot. Retirement drains the delivery in flight (bounded 1 s), drops
  the shim's pending own events and lets held physical events through in order. The control thread's
  stack is 512 KiB because it now runs the BLM's device callbacks.
- **Departure accounting (T3).** A departure is swallowed only if it cancelled its still-queued attach;
  if the attach already reached the BLM the departure is queued in order (after a held CDRP store).
- **Startup qualification (T4).** `ready` also requires the BLM's AapConnectionManager initialised byte
  (+4, set by ACM::Init after the CDRP registration and four timer initialisers); the shim learns the
  object from the BLM's own CDRP registration (caller in the BLM's text) and polls the byte.

## Round 4 (2026-11-18)

- **F1 stop boundary and stop budget.** New hook `SM_SVC_IsRunning` (BLM GOT 0xf7e78, single call site
  0x61bf8 in ServiceRun's loop; the launcher calls ServiceTerm only after ServiceRun returned): its first
  0 returned to the BLM retires the shim, whether or not the connection manager ever set its initialised
  byte (then ACM::UnInit skips the RM unsubscribe, which stays as a second boundary). New command
  `listen` creates the generation's listener at boot, so that the one cold receiver IPC (reply wait
  6,000 ms > SM stop budget 5,002 ms if the receiver hangs) does not meet a stop; all later arms are
  local. No bounded-time variant exists (libaap_interface's update holds the session mutex across a
  fixed 6 s wait; abandoning it would free the session under the waiting thread).
- **F2 retirement.** Retirement discards the whole backlog (shim-owned and held physical), delivers
  nothing more itself, passes later native events straight to their OEM callback, clears the manager
  pointer (also on H7 disable; a late H7 cannot reinstall it; the init byte is never read after
  retirement), publishes `retired` from its own thread, and waits for a delivery already inside a BLM
  callback: after 1 s it reports `drain=stalled` and keeps waiting (a stalled worker-queue post means
  the BLM itself is wedged; proceeding could run the destroy under it).
- **F3 order and publication.** A receiver status 0x300/0 is forwarded only after every fake detach
  owed so far has been posted (counted from queueing to completion, checked under the queue lock; 2 s
  stall bound, then forwarded late). Overflow waits for the in-flight slot, never shares it. Taking and
  releasing the slot advance the sequence and wake the writer. Bounded waits use a CLOCK_MONOTONIC
  condition variable.
- **F4 pairing.** Published devmgr devices (gen, handle, serial) and CDRP stores (gen, serial) are tracked
  at the dispatch boundary; a departure / type 0 is swallowed only for a wholly unpublished lifetime;
  devices match by registration generation and handle, qualified by serial when both have one.

## Round 5 (2026-11-19)

- An overflow waiter re-checks retirement and the registration generation under the reservation lock
  after its wait; a retained event of a retired generation is discarded with the backlog (F2 rule; only
  events arriving after retirement pass straight through).
- The receiver-status thread never executes a device post: the control thread dispatches, the status
  waits for its owed detach on its own 2 s monotonic deadline in every ownership case.
- Departures cancel only on certain identity (same registration, handle and both serials present and
  equal); a serial-less or ambiguous removal, or a full publication table (8 slots, sticky), delivers the
  departure and cancels nothing.
- A stop seen by the BLM's service loop before activation is remembered: activation comes up retired.
- Accepted residual, stated precisely: a service stop that coincides with the generation's one cold
  listener request while the receiver does not answer can exceed the service manager's 5,002 ms stop
  budget (retirement waits; the stock interface offers no bounded, lifetime-safe request). With `listen`
  at boot that request takes ~10–20 ms in the joined gate and precedes the first phone dial by seconds.

## Review decisions (round 3, 2026-11-18)

Not accepted, with reasons: provenance of an untagged late status 0 beyond the current owner/progress
heuristics (the receiver's status carries no session identity); automatic reconciliation of physical
device presence after exceptional replay or overflow (documented residual, a re-plug); FIFO grammar
and inode hardening (unchanged from round 2).

Not validated on the CMU: QEMU/PRoot runs with peer stubs are not vehicle validation.
