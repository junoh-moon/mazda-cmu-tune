# jciAAPA wireless shim gate

```
MX5DR_ARM_BUILD=<aa-dr ARM build dir> waa/tests/blm/run.sh [--levels L0,L1,L2,L3,L4,L5] [--output DIR] [--keep DIR]
MX5DR_ARM_BUILD=... waa/tests/blm/run.sh --mutations      # negative controls: every one must be caught
MX5DR_ARM_BUILD=... waa/tests/blm/run.sh --levels L6      # stop-hazard measurements (about 2 min)
```

Exit 0 = every requested level ran and produced evidence; 77 = a private input or tool is missing
(stock rootfs, qemu-arm, PRoot, m3 toolchain, host `dbus-daemon`/`dbus-send`, oem-aa-mod libpatch 0.10.0
via `WAA_LIBPATCH`, an aa-dr ARM build from `aa-dr/tools/build_arm.py`, Python `cryptography`);
anything else = failure. Unknown or empty level lists are rejected. Default levels L0–L5 take about
2.5–3 min. Runs the real `blmjciaapa.so`, `libaap_interface.so` and `aap_service` (fingerprints in
`stock.sha256`) under qemu-arm/PRoot and reuses Codex's receiver gate pieces (`../receiver`).

The BLM and joined gates share a stock root with later tests. Teardown stops the
verifier guest (or requests a coordinator stop) and waits for PRoot to remove
`host-rootfs` and `etc/ld.so.preload`. An otherwise passing suite fails if
it leaves one of those empty mode-zero placeholders. The exit hook reports
and removes the placeholder so the next suite can copy the stock root.

Assertions read the BLM's own log, the peer libraries and the AAP IPC boundary (every request the BLM
process sends to aap_service passes `msgsnd`; `peer_stubs.c` prints start and device-connection-status
requests with their DeviceInfo transport and serial). Pin timing and refusal reasons also come from the shim log.

| Level | What is asserted |
|---|---|
| L0 | host build of `unit_shim.c` (plus `oem_create_standin.c`, oem-aa-mod's `aap_create_session` hook stand-in, and H12's decision table on installer-derived factory and oem-aa-mod layouts, plus nested fps/depth and rehashed 24-bit audio refusals), which includes the unchanged product source and drives it with fake BLM callbacks and fake real functions through windows the chain cannot schedule: a USB attach or a wired start between the accept decision and the fake attach (no fake attach, no teardown owed); a late status 0 during a wired session after an unconfirmed stop (clears only `unconfirmed`, wired record kept); 0x300 keeps the wired record until its 0 (10 s fallback); one hold queue keeps devmgr/CDRP arrival order; departure cancels attach and CDRP store; CDRP 4+0 cancel; re-registration invalidates old entries, failed registrations change nothing; overflow delivers (never drops), ends the attempt, sticky `ready=0`; an immediate start error undoes the wired claim; a losing arm publishes nothing; retirement ends without fake callbacks, flushes held events, refuses arm, touches no session (page protected), and waits for an arm in flight; wake pipe, deterministic: a change injected (through the harness's `read()` wrapper) at the instant the control thread consumes the wake byte(s), then one more change, must be published every time (20 rounds); plus 400 rounds of concurrent hook-side changes (stress only, never the sole evidence). |
| L1 | product DSO built from the tracked source: exactly the eight hook exports, no `time`/`sleep`-family import, no mutation switch in the source. BLM loaded like `sm_svclauncher`; the BLM GOT slots of the eight hooks bind to the shim; idle pass-through equals direct calls; with the pin OK the peers receive the shim's wrappers, without the shim the caller's own callbacks; aa-dr installs as without the shim (orders shim:aa-dr:libpatch, aa-dr:libpatch:shim, aa-dr:shim); a one-byte change, file replacement or stale mapping under a restored path gives `pin=failed`, no FIFO and the original H1/H7 callbacks. A missing, invalid or previous-boot record, a failed verifier read, an interrupted or dead verifier, or an unavailable or breaking lease triggers a full hash by the shim. Guest syscalls after dlopen count reads per library. The real coordinator checks each resulting state and the test inspects its durable latch, including a digest mismatch on the fallback path; preloaded into `/bin/true` → no files, no thread. |
| L2 | jciAAPA's own ServiceInit/ServiceRun: `aap_create_session`=0 (H12 with no stream-mode file: `xml=stock xml_why=mode-absent`, one `create-session` row); registrations wrapped (seen at the peers), `ready=1`. Separate chain with an altered `libaap_interface.so`: the BLM's own mirror table (0x72334) and CDRP callback (0x721c4) reach the peers, `pin=failed`, no FIFO. |
| L2 pin-race | The coordinator's real verifier pauses inside its first hash. The BLM's first hook verifies synchronously and the receiver reaches ready before the verifier publishes. Releasing the verifier preserves the active pin and leaves the durable latch absent. |
| L2 wired-no-daemon | With product preloads and no coordinator or verifier, the receiver wraps the usual callbacks, uses the derived AAC attributes, starts USB transport 1 and observes the cable detach. |
| L2 stream | (chain `stream`, product preloads shim : aa-dr : libpatch) `stream-mode` aac and the installer's own derivation (`waa/tests/stream_derive.py`) of the bound live attribute file: H12 hands the derived file on through oem-aa-mod's hook; the stock receiver's discovery shows video FPS_30 and the PCM and AAC_LC media sinks; no XML error; `xml=derived stream=aac xml_why=ok`, one row. |
| L3 | arm → listener → TCP accept → fake attach → BLM StoreDeviceInfo/StartSession → start request at the IPC boundary with transport 2 → VersionRequest; TLS + discovery → 0x302 path with the shim's settings answer (no fake handle at the devmgr peer); SerialID_AA round trip of the ten-record factory format with a previously paired USB phone (8 empty records and the paired one unchanged, one pseudo-serial record added); video setup → video sink → StartBtConnection; BT pairing request → BCA stand-in `BTPairingResult(true)` → ActivateAapSession. |
| L4 | second arm refused while active; BT hand-off failure → CDRP call swallowed → cable-pull end; authenticated socket drop (0x300/0x118) → fake DisabledCap before the 0x300 → stop request with transport 2 → status 0; `bca:3` key + daemon `end` during the start; wall clock +1 day during a start fires no shim timer; two USB MTP attaches + CDRP type 4 held during Wi-Fi and replayed after the old session's ClearDeviceInfo, never cleared afterwards; USB AA attach during Wi-Fi → old ClearDeviceInfo before the USB store, USB record intact until its own terminal status; AA phone attached and removed while held → nothing reaches the BLM; (i) a 3 s delay between the receiver's TCP accept and the BLM's start (the BLM callback for the fake attach sleeps) still starts; (j) an MTP device whose attach reached the BLM leaves while its CDRP store is held: the departure reaches the BLM after the old session's ClearDeviceInfo; T1: one receiver listener and one update-info IPC (seen at the IPC boundary) for all accepts of the chain; T2: 0x303 → fake attach latency reported; the USB AA attach and the TCP accept in both orders, each fixed by the gate (the shim's dispatcher can deliver the fake attach within a millisecond of the accept, so the scheduler must not choose): (h1) fired from inside the BLM's own 0x303 status callback while an MTP attach's BLM callback holds the delivery slot for 3 s (between the shim's accept decision and its fake attach) → no fake device reaches the BLM, no teardown owed, USB start with transport 1; (h2) fired from inside the BLM's callback for the delivered fake attach → wireless ended as `usb-aa-attach`, the old session's ClearDeviceInfo before the USB store, USB start with transport 1; idle USB attach → stock path (IPC transport 1); no pseudo serial at the CDRP peer, no fake handle at the devmgr peer, every wireless stop accepted; stop with the manager's Init never completed (its settings connection refused: ACM::UnInit skips the RM unsubscribe) → retired by ServiceRun's SM_SVC_IsRunning=0; stop during the generation's cold `listen` with the receiver frozen 3 s (stop → destroy measured against 5,002 ms); the BLM's real shutdown (ServiceRun → ServiceTerm → UnInit → `aap_destroy_session`) with the shim idle, armed and active under a flood of `arm` (cycled with `end` from idle) and `status` commands and `MALLOC_CHECK_=3 MALLOC_PERTURB_=165`: no fault in the shim, the shim keeps answering after the session is destroyed, and is retired (`ready=0`, `why=retired`) after the boundary. After destroy the stock BLM's own UnInit (AudioManager/VehicleDataManager) intermittently aborts (`free(0xa5a5a5a5)`) or hangs under MALLOC_PERTURB_; the no-shim baseline chain shows the same, so that outcome is reported, not failed. |
| L5 | Ping jobs: post time taken when ServiceRun's `JCIDBUS_conn_poll` returns (ServiceRun's thread only), completion in `SM_SVC_HandlePing`, FIFO-correlated; an independent watchdog reports outstanding pings. Every teardown is followed by an acknowledged ping; ≥ 20 samples; worst completion and worst outstanding age ≤ 2000 ms (SM timeout 30 s). |
| L6 | opt-in measurements of how long a session stop can block the worker (`hazard.py` docstring): Wi-Fi silent socket, silent mid-TLS, phone not reading/answering, phone flooding pings while reading nothing (large receiver send queue; on loopback the autotuned send buffer is not filled before the receiver's own ping timeout, so that state is reported, not asserted), receiver frozen 20 s (Wi-Fi and wired baseline). Bounds: Wi-Fi-only stops ≤ 1.5 s with result 0 and every worker ping < 2 s; frozen cases ≤ freeze + 2 s and Wi-Fi ≤ wired + 2 s. Unmeasured quantities are reported as `None`. |

| L4 recover | (chains `recover`: shim only; `recover-product`: shim : aa-dr : libpatch with the car's libpatch.conf, `block_headunit_media_play = true`, private input `WAA_LIBPATCH_CONF`, default the 2026-11-24 car export; the launcher stand-in runs as `sm_svclauncher`, the only process name in which libpatch initialises and reads its conf) recovery after an unexpected end (CONTROL.md v3.7): the phone holds the receiver's pings -> 0x300/0x10f -> the same phone redials. Asserted from the BLM log and the IPC boundary (`IPC key code=126 down=<0|1>`, and the receiver's own `Sending normal key event 126` per edge): picture + playing media -> one projection request toward the HMI and the stock's PLAY pair through the shim's window; the stock's retry pair reaches the receiver without the mod and is swallowed with it, as is a later HMI play key; paused media or no media focus -> projection only; neither -> nothing; the phone's own close (0x118), another phone, a hands-free call (NotifyBTHFCallStatus), a redial after 46 s, a USB AA phone's wired start -> nothing. Stand-ins (peer_stubs.c, on the BLM worker): the receiver's AAP_PROJECTION_ON (no video is rendered: the BLM's own ReceiveProjectionStatus(0x401) after the phone's real video focus request and the HMI's real VideoProjectionEventToMD(3)), and the audio manager's media focus plus the phone's playing state (no AM service, no media stream: the two AudioManager fields the stock writes). Not here: an ACC (ignition) change (no SYSTEM ACC source in the rig; L0 RX5), a changed BLM word (the pin hashes the file; L0 RX6). |

L2–L5 run in two preload sets: shim only, and the product order shim : aa-dr : libpatch. The L4
shutdown checks add chains with the shim armed and active, and two no-shim baselines (plain and
aa-dr : libpatch).

The A5 host test reads the ring before it is drained. The direct event must
carry a timestamp between entry and return of its attach call, including across
32-bit millisecond wrap. A fixture pause during delivery can widen that interval.

## Negative controls (`--mutations`)

| Control | Expected failure |
|---|---|
| L5 checker: no samples / one stale sample / an outstanding ping never completed / one slow completion (and a good transcript accepted) | checker self-test |
| 1 H5 leaves the stop's transport at USB | L4 IPC devconn transport check |
| 2 H2 sends the fake handle to the real devmgr | L3 (fake-handle leak / BLM settings error) |
| 3 BLM worker blocked 5 s in H5 during a wireless stop | L5 |
| 4 H1/H7 substitute callbacks under a failed pin | L2 failed-pin chain |
| 5 held events released with the fake detach (round-0 behaviour) | L0 (USB AA during an active session), L4 c/d handoff order |
| 6 shim timers on the wall clock | L4 clock jump |
| 7 no retirement | L0 retirement, L4 shutdown `ready=0` |
| 8 fake attach posted without re-checking the attempt | L0 (and L4 h) |
| 9 late status 0 releases the wired record | L0 |
| 10 departure keeps the held CDRP store | L0 |
| 11 overflow drops the event | L0 |
| 12 round-1 wake suppression flag | L0 drain-instant injection (fails in round 0 every time) |
| 13 immediate start error keeps the wired claim | L0 |
| 14 losing arm publishes its identity | L0 |
| 15 every arm does receiver IPC | L0 T1 |
| 16 listener reuse without the liveness check | L0 T1 / R6 |
| 17 queued fake attach delivered without re-validation | L0 R2/T2 |
| 18 physical event ignores the delivery in flight | L0 T2 |
| 19 retirement does not wait for the delivery in flight | L0 F2 (retirement started inside an in-flight callback) |
| 20 departure swallowed although its enable was published | L0 F4 |
| 21 readiness ignores the BLM's initialised byte | L0 T4 |
| 22 SM_SVC_IsRunning=0 does not close admission | L0 F1 |
| 23 held backlog replayed after retirement | L0 F2 |
| 24 drain timeout lets retirement proceed | L0 F2 |
| 25 manager pointer survives retirement | L0 F2 |
| 26 status waits only for its own detach | L0 F3a |
| 27 overflow claims the occupied slot | L0 F3b |
| 28 slot release not published | L0 F3c (real control thread) |
| 29 CDRP 0 swallowed after a published store | L0 F4 |
| 30 departures cancel by handle alone, ignoring the serial | L0 F4 |
| 31 overflow waiter takes the slot after retirement | L0 R5-1 |
| 32 status thread executes the owed post itself | L0 R5-2 (forward at the 2 s deadline, then dispatch the pending post) |
| 33 cancellation by a serial-less identity | L0 R5-3 |
| 34 full publication table ignored | L0 R5-3 |
| 35 stop before activation forgotten | L0 R5-4 |
| 52 recovery: the PLAY window stays open after its pair | L0 RX1, RX2 |
| 53 recovery: any DISCONNECTED end latches | L0 RX4 |
| 54 recovery: the resume ignores the phone's identity | L0 RX5 |
| 55 recovery: the resume call is not made | L0 RX1-RX3 |

Each control is a list of exact text replacements in `mutations/mutations.py`, applied to a copy of
the source in the gate's temporary directory (a pattern that no longer matches exactly once is
reported STALE, a failure). Each control runs only the levels listed for it. `--mutations` exits 1 if any
control is missed or stale. Every control is caught deterministically: the L0 ones by synchronous
calls or the injected interleaving, 1/2/4 by single-observation checks on every stop/start/registration,
3 by a 5 s block against the 2 s L5 budget, 6 by a +1 day clock jump against the 30 s start timer.

## Adversarial round 1 (adv1/TRIAGE.md A1-A9)

- **Profiles.** `run.sh` runs the stock profile, then the product chain (L2/L3) in the **car profile**
  (`gateprofile.py`): `libpatch-aap_service.so` preloaded into aap_service with the car's `libpatch.conf`
  (`use_protocol_v1_6 = true`: the receiver announces GAL 1.6), oem-aa-mod's attribute XML, and a phone that
  behaves like Gearhead 17.9 (answers with the head unit's version; at minor >= 6 with a bonded car it skips
  the in-session Bluetooth pairing request). Private inputs: `$WAA_CAR_PROFILE` (default
  `<main>/private/car-profile`); `WAA_PROFILES=stock` runs the stock profile only.
  L3 d checks `pairreq`/`activated` (A8). In the car profile the session is connected and not activated
  until the fallback `BTPairingResult(true)` is sent. This gate runs no daemon, so it sends the fallback
  itself (`FALLBACK sent by this gate`) to prove the shim side; the daemon's fallback (adv1 B11: 5 s window,
  Handsfree-peer check, once) is covered by the joined gate's car profile. `WAA_HARNESS_FALLBACK=0` shows the
  failure without any fallback.
- **Chain `collide`** (L4, `collide.py`): fable-a's reproductions of the shim's receiver request next to the
  BLM worker's own requests (listen + USB AA attach with a frozen receiver, the reverse order, 12 offsets on a
  healthy receiver) and the cost of the request on the worker with a receiver that does not answer.
- **L0** `a1_request_on_worker` .. `a8_activation` (unit_shim.c), mutations 36-46.

## Stall capture (stock BLM worker stalls)

`blocktrace.h` (included by `peer_stubs.c`) records per thread the blocking call it is in (locks,
conditions, semaphores, poll/select/read/msgrcv, libdbus blocking calls) and an I/O ring of socket
reads/writes. When the BLM worker's ping is 5 s overdue the BLM log gets a `PEER block-dump` with
each stuck thread's calls, the polled socket's kernel queues and that socket's recent I/O.
`chain.dbus_reply_race()` classifies the known stock libdbus 1.6.4 race (another thread of the process
read the reply the worker waits for; the worker resumes at libdbus's 25 s reply timeout; upstream
fd.o #102839, fixed in dbus 1.12.4). The capture is compiled in by default; `WAA_BLOCKTRACE=0` builds
the peer stubs byte-identical to the stubs without it.

Stock race policy: a hit never turns a gate red and is never retried. When a waiting step
(`Run.wait`, `Run.wait_state`, `Run.dbus`, `ping_ack`) reaches its deadline and the BLM log holds a
block dump positively classified as the race that no step has credited yet, that step extends its own
deadline once by 30 s (25 s + margin) and the scenario continues (`STOCK-RACE ...` line). Anything else
fails as before. The run ends with `stock-dbus-reply-race observed=N (worker stalled 25 s, recovered)`.
Timing assertions about our code are not loosened: if a credited race lies inside such a measurement
window (L5 ping budget, the cold-listen stop timing, L6 stop/ping bounds), that instance is printed
`NOT-MEASURED ... (stock race)` and the chain (or L6) is repeated once under `chain-<label>-repeat`,
keeping both logs; a second overlap fails.

L0 holds a cold arm or listen inside the receiver update until retirement enters its condition wait.
The receiver must return before the real unsubscribe is forwarded. For a reused listener, the fixture
calls stop inside the local listener lookup and requires retirement to win without another receiver
request. R5-2 advances the shim's monotonic clock to its requested condition deadline and checks for
forwarding at exactly 2,000 ms, followed by the dispatcher's detach. A separate native run timestamps
the forwarded callback on the real clock. The common physical lane scores 1,900 ms ≤ elapsed < 2,200 ms.
See the [WAA timing policy](../README.md).

`--mutations` adds checker controls for the classifier and a
live control: `hang-worker 40000` blocks the BLM worker on a mutex for 40 s, which must fail without
an extension. Teardown classification (shared with the joined gate: `chain.stock_teardown`): a stop that ends in
a clean exit passes; a fault or hang passes only as the stock conn_poll double free, identified
positively: `ServiceRun` destroys the D-Bus conn_poll through a local copy of the pointer and
`Dbus::UnInit` destroys it again. The capture logs every `JCIDBUS_destroy_conn_poll` and reports a
second destroy of the same pointer (`PEER stock-double-free ... again`) before that free runs, and
`PEER stock-double-free ... returned` when that stock call comes back. Required
order: `aap_destroy_session` returned, shim retired (if loaded), `HMIEventHandler UnInit out`, the
second destroy, then an allocator double-free report for that pointer, a SIGSEGV in libc free
called by libjcicommon MEM_Free, or a process still waiting at that point. The stock destroy frees
the object's inner pointer (offset 0x1a4) before the object, so a double-free report for another
address passes only after a second destroy started and before its `returned` line (a destroy that never
returns, the hang case, keeps its window open). QEMU can deliver
the resulting SIGABRT to another thread. An unrelated diagnostic or crash fails the case.
The no-shim baseline exhibited the same fault under emulation. Its frequency on the car is unknown. The stop guarantees of our
code are asserted before this classification. Runs print `stock-teardown-double-free observed=N`.
Experiment-only environment (never set by the gate):
`WAA_EXP_DBUS_TIMEOUT`, `WAA_PEER_ONLOG`, `WAA_BT_PROVOKE`, `WAA_BT_PROVOKE_DISPATCH`,
`WAA_BT_PROVOKE_AFTER_SEND`. Test knob used by e2e E11 only: `WAA_BT_STALL_MATCH` (+ `WAA_BT_STALL_MS`,
default 25000), the 25 s worker stall of the stock libdbus reply race on demand. Notes: `private/research/wireless-aa-20261118/stalls/NOTES.md`.

D-Bus daemons bind port 0 and report their live address (`--print-address`); the shutdown spammer
arms on the chain's own receiver endpoint.

## Stubs and substitutions (peers of jciAAPA; none replaces the shim, the BLM, libaap_interface or aap_service)

| Stub | Stands in for | Behaviour |
|---|---|---|
| `blm_host.c` | `sm_svclauncher` | dlopen + `GetServiceInterfaces`, ServiceInit, ServiceRun, ServiceTerm |
| `peer_stubs.c` `SM_SVC_*`, `JCIDBUS_conn_poll` tap | service manager | no args (UCP XML), running until `stop`; ping timing (L5) |
| `peer_stubs.c` `COMMON_Log_*` | logging | prints the BLM's own log lines with a monotonic timestamp |
| `peer_stubs.c` `time()` | wall clock | host time plus a test offset (`clock-jump`) |
| `peer_stubs.c` `on-log <pattern> <command>` | — | runs a control command once, synchronously on the thread that logs a matching BLM line (L4 h) |
| `peer_stubs.c` `msgsnd` tap | — | observation of the AAP IPC requests (G3 boundary), then the real `msgsnd` |
| `peer_stubs.c` USBMGR, UPDATEA, BLMSYSTEM, settings, TIME, LDS, AudioManagement | usbmgr, update agent, BLM system, settings, time, LDS, audio manager | answer asynchronously with success (hub scheme 4, empty device lists, version string, factory resets 0, SerialID_AA store seeded with the factory format + one paired phone, host time, no position, audio sessions) |
| `peer_devmgr.c` (bind-mounted as `/usr/lib/libdevmgr_interface.so`) | devicemanager client | registration ok, empty list, settings only for the test's USB handles, reports any fake-handle call (`FAKE-HANDLE-LEAK`), injects USB attach/detach |
| `peer_cdrp.c` (as `/jci/lib/libjcicdrp_client.so`) | jciCDRP client | records SetDeviceSettings / SetConfirmationDialogResult (six-argument asynchronous ABI, completion called), injects ConnectedDevice signals |
| generated `gen_*.c` | other exports of those two libraries | no-op, names only |
| host `dbus-daemon` ×2 (TCP, anonymous) | service and HMI buses | real D-Bus; `dbus-send` acts as BCA (`SetVehicleBtMacAddress`, `BTPairingResult`) |
| `host_stubs.c` (Codex) | SysV queue keys, audio player HW | private queues; empty players |
| `phone.py` + Codex `peer.py` | the phone | AAP version, TLS (fixture CA), discovery, channel open, video setup, BT pairing request, ping replies |
| fixture XML over `/etc/aap_system_attributes_UCP.xml` | Mazda credentials | test CA/identities |

Not covered: real devicemanager/CDRP/BCA/settings services, video/audio rendering, RM/videoctrl focus,
a USB phone that completes AOA (the USB bus is empty, so a USB session ends with 0x126 and never reaches
a settings lookup; the MTP CDRP path looks up settings only on new-HW boards), a real phone or radio,
CMU timing. QEMU success is not vehicle validation.
