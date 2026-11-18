# libwaa-jciaapa.so — jciAAPA preload for native wireless Android Auto

Makes the stock jciAAPA (NA 74.00.324A `jci/aapa/blmjciaapa.so`) run its ordinary wired session state
machine for a phone that reached `aap_service` over TCP. Daemon contract: [CONTROL.md](CONTROL.md).
Gate: `waa/tests/blm/run.sh` (and `--mutations`, whose controls patch a temporary copy of the source:
`waa/tests/blm/mutations/`). Design and evidence (addresses, layouts):
`private/research/wireless-aa-20261118/jciaapa/DESIGN.md` (private).

Build: `make -C waa/shim [OUT=dir] [CROSS_COMPILE=...]` with the pinned m3 GCC 4.9 toolchain and
aa-dr's ARM flags. The Makefile rejects TEXTREL, any NEEDED beyond libc/libdl/libpthread and any
export beyond the eight hook symbols, and any import of `time`/`sleep`-family functions; only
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
| libaap_interface session status word (+0x24) | data, chained | installed only from `aap_start_session` or `arm` (session known live); never touched on a timer |

**Activation.** Nothing happens at load time. The first H1/H7 call (jciAAPA's init path) pins
`/jci/aapa/blmjciaapa.so` and `/usr/lib/libaap_interface.so` by whole-file SHA-256 plus two literal
words, synchronously, then creates the control directory, log, FIFO, wake pipe and control thread; the
whole synchronous activation is reported by L2 (`activation N ms`; see the round-2 report for the
measured value under qemu). `pin=ok` is published only after the control thread exists; every caller
crosses the `pthread_once` boundary, so no caller substitutes callbacks before the outcome is final. A process that never loads the BLM gets no files and no thread; a failed
pin leaves a `pin=failed` state file, no FIFO, and every hook forwarding the caller's own arguments.
errno is preserved across shim-side work; real functions are resolved once during activation from
the defining library's handle (`dlopen(RTLD_NOLOAD)` + `dlsym`, because the BLM's dependencies are not
in the global scope).

**Ownership record** (round 3 replaced the post-after-unlock scheme with the delivery queue below). One mutex protects the attempt state and its token, who owns the receiver
session (wireless attempt *n* or wired, set in `aap_start_session`), teardown/unconfirmed/detach debt,
the hold queue, identity and readiness inputs. Critical sections only assign and copy; the mutex is
never held across a call into the BLM, a real function or any I/O: the decision is taken under the
lock and executed after it. A status is attributed through the owner and attempt token; the fake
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
shim waits for an `arm` in flight (one IPC, ≤ ~6 s), ends any attempt without a fake callback, and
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

## Review decisions (round 3, 2026-11-18)

Not accepted, with reasons: provenance of an untagged late status 0 beyond the current owner/progress
heuristics (the receiver's status carries no session identity); automatic reconciliation of physical
device presence after exceptional replay or overflow (documented residual, a re-plug); FIFO grammar
and inode hardening (unchanged from round 2).

Not validated on the CMU: QEMU/PRoot runs with peer stubs are not vehicle validation.
