# libwaa-jciaapa.so — jciAAPA preload for native wireless Android Auto

Makes the stock jciAAPA (NA 74.00.324A `jci/aapa/blmjciaapa.so`) run its ordinary wired session state
machine for a phone that reached `aap_service` over TCP. Daemon contract: [CONTROL.md](CONTROL.md).
Gate: `waa/tests/blm/run.sh` (and `--mutations`). Design and evidence (addresses, layouts):
`private/research/wireless-aa-20261118/jciaapa/DESIGN.md` (private).

Build: `make -C waa/shim [OUT=dir] [CROSS_COMPILE=...]` with the pinned m3 GCC 4.9 toolchain and
aa-dr's ARM flags. The Makefile rejects TEXTREL, any NEEDED beyond libc/libdl/libpthread and any
export beyond the seven hook symbols; only `GLIBC_2.4` symbol versions are required. `MUTATION=<n>`
builds a test-only negative control (never for the product).

| Hook | Kind | Wireless action |
|---|---|---|
| `eDevMgrRegisterProcess` | export | pin ok: registers forwarding wrappers for jciAAPA's mirror-ctl callbacks; captured only if the registration returns success |
| `eDevMgrGetDeviceSettings` | export | the fake handle is always answered here (transport 1, known AA device); the real devicemanager never sees it |
| `aap_start_session` | export | wireless start: device transport 1 → 2; installs the status observer on the live session; marks wired starts |
| `aap_device_connection_status` | export | transport 1 → 2 for the pseudo serial |
| `CDRP_SetDeviceSettings`, `CDRP_SetConfirmationDialogResult` | export | the pseudo serial never reaches jciCDRP; MTP mode ends the wireless attempt |
| `CDRP_ConnectedDeviceSignal_enable` | export | pin ok: wraps the CDRP device callback (events held during a wireless session) |
| libaap_interface session status word (+0x24) | data, chained | installed only from `aap_start_session` or `arm` (session known live); never touched on a timer |

**Activation.** Nothing happens at load time. The first H1/H7 call (jciAAPA's init path) pins
`/jci/aapa/blmjciaapa.so` and `/usr/lib/libaap_interface.so` by whole-file SHA-256 plus two literal
words, synchronously (34 ms in the gate under qemu on the development host). Only then are the control
directory and thread created. A process that never loads the BLM gets no files and no thread; a failed
pin leaves a `pin=failed` state file, no FIFO, and every hook forwarding the caller's own arguments.
errno is preserved across shim-side work; real functions are resolved once during activation from
the defining library's handle (`dlopen(RTLD_NOLOAD)` + `dlsym`, because the BLM's dependencies are not
in the global scope).

**Threads.** Hooks run on BLM threads: no file I/O, no locks, no sleeping, no logging. They may call
the BLM's own callbacks (which post to its worker queue, as its devmgr thread does) and write one byte
to a private nonblocking pipe that wakes the control thread. Device events that arrive while a wireless
session or its teardown owns jciAAPA's device record go into single-producer rings (devmgr thread,
D-Bus thread) and are replayed in order by the control thread once the old session's terminal status
has been forwarded to the BLM (its ClearDeviceInfo job is then ahead of them in the worker queue).
The control thread sleeps in `poll` without timeout while idle; diagnostics pushed by hooks while idle
are logged late. All timers use CLOCK_MONOTONIC.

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

Not validated on the CMU: QEMU/PRoot runs with peer stubs are not vehicle validation.
