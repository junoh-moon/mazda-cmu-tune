# waa shim control contract (daemon ↔ `libwaa-jciaapa.so`)

Normative. The shim runs inside the jciAAPA process (NA 74.00.324A only). The daemon talks to it
through one FIFO and one state file. Verified by `waa/tests/blm/run.sh` (L0–L5).

**Accepted residual (stop budget).** The generation's cold listener request (`listen`, or the first `arm`
without it) runs as a job on jciAAPA's own worker (v3.4). A service stop that arrives while that request
is running and the receiver does not answer waits for it (it uses the session), up to libaap_interface's
6,000 ms reply wait, and can then exceed the service manager's 5,002 ms stop budget; a request the worker
has not started yet is withdrawn at the stop and costs nothing. With `listen` sent at boot the request
takes about 10–20 ms and precedes the first phone dial by seconds. This is the same exposure as any of
jciAAPA's own synchronous requests on that worker during a stop. **v3.3 (review round 5):** an activation
that follows a stop the BLM's service loop already saw comes up `retired`.

**Changes in v3.7 (recovery after an unexpected end)** — no new command or state field; three log rows:
1. When the receiver's ping watchdog ends the current wireless session (status 0x300, detail 0x10f) after jciAAPA
   activated it, and jciAAPA's ACC state is not 1 (with 1 the stock keeps its own resume info), the shim reads
   jciAAPA's own getters before the end reaches it: V = the projection had the screen, A = Android Auto media had
   the focus and was playing. The stock end then erases the phone's resume info (lastVideo = lastAudio = 0). Other
   ends (0x118: the phone's close or the receive timeout; a stop; `end`; USB) latch nothing.
2. When the same phone (same `arm` key, and the same device name the phone reported, if both are known) is
   activated again within 45 s, the shim calls jciAAPA's own `ResumeLastMode(V, A)` on jciAAPA's worker at its next
   service ping, once. V: the stock requests the projection from the HMI. A: the stock sends MEDIA_PLAY now or later
   (a timer, the phone's media status); for 15 s ONE PLAY pair (down, up) from jciAAPA goes straight to
   libaap_interface, past a key filter preloaded after the shim (oem-aa-mod's `block_headunit_media_play`). Every
   other key event, always, goes to the next definition. The shim must precede that filter in jciAAPA's LD_PRELOAD
   (the installer prepends it; with the filter first, the PLAY stays blocked and only the projection is resumed).
3. Cancelled by another phone, a wired session, an ACC change, a hands-free call, the daemon's `end`, the 45 s bound;
   the PLAY window closes by the same, the resumed session's end, or its 15 s bound (never between down and up). A
   source the owner selects meanwhile is not seen (no signal the shim or daemon has); the stock's own automatic FM
   fallback after the end is not a cancel.
4. Rows (log, printed by the daemon's snapshot): `recover on|off (fingerprint)` once per start; `recover-latch end=ping
   v=<0|1> a=<0|1> media_focus=<0|1> playing=<0|1> acc=<n> -> resume owed|nothing to resume`; `recover-resume called
   v= a= after_ms= phone=same play_window=open|none` or `recover-resume cancelled why=<other-phone|wired|ignition|call|
   end|timeout|superseded|retired> after_ms= phone=same|other|-`; `recover-play closed=<pair|timeout|end|wired|ignition|
   call|...> passed=<pair|down-only|none> down_rc= up_rc=`. No phone address, key or name in any row.
   `recover off (fingerprint)`: an instruction word at one of the BLM offsets the feature uses differs: the feature
   does nothing (pin=failed turns everything off as before).

**Changes in v3.6 (stream mode)** — three new fields, nothing else changes:
1. Hook H12 `aap_create_session`. jciAAPA (`RaceAap::Init`) picks one live attribute file before a
   transport connects. The receiver parses it at creation, so the video offer applies to the whole
   CMU start, including cable and dongle sessions. The next CMU start reads the setting afresh.
   The shim can supply `/data_persist/mx5-aa-dr/waa/<aap-ucp|aap-plain>.<aac|aac60>.xml` for the corresponding
   live `/etc/aap_system_attributes_UCP.xml` or `/etc/aap_system_attributes.xml`. It checks the pinned
   caller, a private regular `stream-mode` file whose first line is `aac`, and a private regular copy
   of 256 B to 64 KiB. The header `<!-- waa-derived mode=<aac|aac60> src-sha256=<live> body-sha256=<body> -->`
   must name the requested copy and both hashes must match. Undoing its media and video edits must
   recover the live hash, including on an upgrade from a v1.6.6 copy.

   Every wireless start tries `aac60` (**60 fps**) first, then `aac` (30 fps), then the caller's live
   path. Both copies use the saved stream mode `aac`. v1.6.13 alternated 30 and 60 fps across boots
   with a counter on flash; car data showed 60 fps boots smoother (25-26 fps delivered against
   21-22.5), so the trial ended (2026-12-05). No per-boot state is kept; INSTALL and REMOVE delete
   v1.6.13's leftover `fps-trial-count` and `fps-trial-count.new`.

   The installer derives both copies from live bytes while wireless is on and the media player is
   pinned. Both offer AAC-LC. The `aac60` copy keeps the supported live video block byte for byte.
   The `aac` copy offers **30 fps**. In oem-aa-mod's
   XML this is a direct change to `resolution/fps`. The supported factory 800×480 XML places fps and decoder depth
   outside the resolution where the receiver uses them. Putting both under `resolution` makes fps
   effective. The same exact edit spells out the factory offer's effective density of 160 and depth
   of 3, which the receiver otherwise gets from defaults. The installer accepts the two supported
   video layouts for both plain and UCP. For the 30 fps copy the shim requires fps and depth directly under
   `resolution` in either derived layout. An unsupported live layout produces no copy for that
   path and the installer logs the derivation reason. A supplied copy with an unsupported layout
   gives `why=derived-corrupt`. The discovery gate checks all video fields and audio configs
   before and after. The protocol's video enum has `FPS_60=1` and `FPS_30=2`.
   The stock attribute validator at `aap_service:0x1d794` accepts 60 and 30. There is no 45 fps offer.

   An AAC offer from either copy requires the shim to choose the derived copy and the receiver's AAC offer guard
   to open it. The guard checks that the slot repair is armed, the self-test marker starts with
   `pass`, and the AAC-only advert is armed. It publishes `offer=aac` when it opens the copy.
   For these supported live files, the live path offers **60 fps** in the following cases.

   - Wireless OFF or REMOVE on the next start, including a stock selection or shim pass-through.
   - Missing, invalid or `stock` stream mode. When selecting a default, the installer uses stock for
     a failed, missing, invalid or stale-build self-test. TURN ON can retain a saved `aac` selection.
     If the marker's first word is `pass`, the receiver guard accepts it even with a stale build ID,
     so that start can offer the derived copy. A timeout retains the copies for the once-per-boot repair, with
     60 fps while the start still selects stock. A successful repair can give the derived copy only if it wins
     before the receiver makes its selection. Otherwise it takes effect on a later start.
   - Both copies are missing, unsafe, corrupt, wrong-mode or source-mismatched. An unsupported
     player or XML can leave the copy absent. The shim passes unknown paths through untouched.
   - The AAC offer guard opens live instead of derived, with `offer=stock` and
     `offer_why=slot-unarmed|selftest|advert`.
   - A daemon lowering that is in force when the next start makes its selection. During a start
     already on the derived file, sending or rescuing PCM, switching later media discovery to PCM,
     or saving `next=stock` keeps this boot's selected video offer.

   The next definition (oem-aa-mod's own hook when preloaded after the shim, else libaap_interface) is called
   exactly once per call with the chosen path and its result is returned; the first call's decision is kept
   for the retries (0x104). If no next definition exists the BLM gets -1 (not retried; logged
   `ev create-session-unresolved`).
2. State fields `xml=<derived|stock|->`, `stream=<aac|stock|->` (the mode this start runs), `xml_why=<reason|->`
   (`ok`, `mode-absent`, `mode-stock`, `mode-invalid`, `derived-absent`, `derived-unsafe`, `derived-corrupt`,
   `derived-mode`, `source-changed`, `unknown-path`); `-` before H12 ran. One log row per start:
   `create-session xml=<..> mode=<..> why=<..>`. The exported shim log also records one
   `fps_trial want=60 used=<60|30|stock> reason=<...>` per H12 decision (the row keeps its v1.6.13
   name for the log tools; `boot=` is gone). `used` identifies the XML passed to the receiver. If 60
   fails, the two reasons are in attempt order (for example, `derived-corrupt/ok`).
   The receiver's `offer=aac|stock` records its subsequent audio guard decision.
3. The daemon (waa/daemon/stream.c) logs one `stream ...` row per wireless session and may lower `stream-mode`
   to `stock` for the next start (the fallback table is in stream.c); it never creates the file.

**Changes in v3.5 (adversarial review round 3)** — one new field, nothing else changes:
1. `btstart=<0|1>`: 1 once jciAAPA emitted its `StartBtConnection` signal (Bluetooth::StartBTConnection,
   which always sends it) while the receiver session belongs to the current wireless attempt (same rule as
   `activated`/`pairreq`). Set when the BLM builds the signal; reset to 0 when the next attempt reaches
   `starting`; kept after the attempt ends; never set by a wired session; later emissions in the same attempt
   change nothing. jciAAPA emits it after the phone's video sink setup (ReceiveVideoSinkSetup /
   CheckVideoSinkSetup when the sink was already set up) or on an in-session pairing request from an
   already-paired phone. It is the request that BCA answers with `BTPairingResult(true)`: the daemon's
   activation fallback must not answer before `btstart=1`. If the BLM activates before it (an early
   `BTPairingResult(true)`), it skips the video-sink setup and never emits it (adv3 codex-a). If the phone
   never sets up video, jciAAPA shows its no-video-sink dialog instead and `btstart` stays 0.

**Changes in v3.4 (adversarial review round 1)** — three new fields, one new refusal; a v3.3 daemon keeps
working but needs `aap_session` to retry a refused `listen` (B1) and `activated`/`pairreq` for the
activation fallback (B11):
1. `listen` and a cold `arm` no longer call the receiver from the shim's thread. libaap_interface serves one
   synchronous request at a time and answers a second concurrent requester with 0x109 at once (that broke
   a USB phone's `aap_start_session` while `listen` was in flight). The request is executed on jciAAPA's
   worker (the thread of all its own requests) at its next service ping (≤ 1 s), so the reply arrives
   then; the 8 s reply allowance is unchanged. New refusal `listen-refused:worker-busy` /
   `arm-refused:worker-busy`: the worker did not start the request within 2 s (it is inside a long
   jciAAPA request, e.g. a wired start against a slow receiver); transient, retry.
2. `aap_session=<0|1>`: 1 iff jciAAPA's AAP session object exists and is connected to aap_service — exactly
   what `listen`/`arm` need (`no-aap-session` otherwise). Sampled on the worker at every service ping and at
   each `listen`/`arm`; a change is published within about 1 s. Not part of `ready`. Retry a `listen`
   refused with `no-aap-session` on its 0→1 edge.
3. `activated=<0|1>`, `pairreq=<0|1>`: whether jciAAPA activated the latest wireless attempt's session
   (its ActivateAapSession, seen as the BLM's own `NotifyBTConnectionComplete` signal) and whether the
   phone's in-session Bluetooth pairing request for that session reached jciAAPA. Both are reset to 0 when
   an attempt reaches `starting`, kept after it ends, and never set by a wired session. `state=active`
   (receiver CONNECTED) is not activation: at GAL 1.6 with a bonded car the phone skips the pairing
   request and jciAAPA waits in its pending-pair mode; jciAAPA's `BTPairingResult(true)` then activates
   it (the fallback; in any other mode `true` changes nothing).
4. `why` gains `usb-aa-attached` (after `wired-session`): a USB AA phone whose attach reached jciAAPA is
   still present (its wired start may still be queued); `arm` is refused with the same reason.
5. `last_end` gains `start-error` (`last_detail` = the receiver's code): the attempt's own start failed
   synchronously; it ends at once, nothing is owed, `ready` returns within about 1 s.
6. `cleanup=unconfirmed` clears when the receiver later reports the old attempt's terminal status, or when
   a later session (wired) makes progress: the receiver runs one session at a time.
7. The log rotates once: `log` and `log.1`, a 128 KiB threshold per file; the crossing row can add up to 299 B before the next append rotates it.

**Changes in v3.2 (review round 4)** — one new command and one new field; a v3.1 daemon keeps working,
but should adopt `listen` to close the stop-budget exposure:
1. New command `listen <ip> <port>`: creates the receiver's TCP listener for this `gen` now. Replies
   `listen-ok` or `listen-refused:<why>` (`pin`, `retired`, `no-devmgr-registration`,
   `no-cdrp-registration`, `blm-init`, `no-aap-session`, `update-info[-<code>]`, `bad-args`). Allowed in
   any state once the BLM is initialised. **Send it once, as soon as `ready=1` is first seen after a new
   `gen` and the AP address exists** (the receiver binds `<ip>`; with the address absent the bind fails
   and the reply is `listen-refused:update-info…`; retry after the address is up). This is the
   generation's only cold receiver IPC (up to 6 s if the receiver hangs); doing it at boot keeps it away
   from a service stop. Every later `arm` for the same `<ip> <port>` is local while the listener exists.
   Without `listen` the first `arm` performs the same request (v3.1 behaviour).
2. New field `drain=<ok|stalled>`: `stalled` while a stop is waiting for a device callback the shim had
   already handed to jciAAPA (reported after 1 s; the stop keeps waiting). Diagnostic.
3. Wording: `arm-ok` permits an offer; it does not prove that the receiver's accept loop works. Only the
   receiver's accept (state `starting`) confirms it. Another process listening on the port, or a receiver
   whose accept loop stopped after 20 consecutive errors, leaves a bounded failed offer (the daemon's
   offer timeout and failure counter apply).

**Changes in v3.1 (review round 3)** — additive, nothing to change in a v3 daemon that treats unknown
`why` values as "not ready":
1. New `why`/refusal reason `blm-init` (between `no-cdrp-registration` and `held-events`): jciAAPA's
   connection manager has not finished its own initialisation yet. Transient at service start.
2. Only the first `arm` for an `<ip> <port>` in a `gen` (or the first after the receiver's listener for
   it disappeared) performs the receiver IPC; later arms are answered locally, normally within
   milliseconds. The 8 s reply allowance still covers the first one. A local `arm-ok` requires a
   listening socket on `<ip>:<port>` in the kernel's table (see v3.2 item 3 for what that does not prove).

**Changes in contract v3 (review round 2)** — what the daemon must handle:
1. New fields `why=<reason|->`, `retired=<0|1>`, `overflow=<0|1>`; `held_overflow` is gone (replaced by
   the sticky `overflow`). `ready` is unchanged as the only arm predicate; `why` names the first
   failing condition.
2. `retired=1` (`why=retired`, `last_end=service-stop`): jciAAPA is shutting its service down. Final
   for this `gen`; `arm` answers `arm-refused:retired`. Wait for a new `gen`.
3. `overflow=1` (`why=hold-overflow`, `last_end=hold-overflow` if an attempt was running): more device
   events arrived during a hold than the shim can keep. Sticky for this `gen`: no wireless until
   jciAAPA restarts. Wired AA keeps working.
4. New `arm-refused:` reasons: `retired`, `hold-overflow`, `teardown`, `no-cdrp-registration`,
   `held-events` (`busy` now means an attempt is running; `teardown` the previous one is still ending).
   `pin-pending`/`pin-failed` are now `pin`.
5. `wired_busy=1` now lasts until the wired session's terminal status (or 10 s after its
   DISCONNECTED status), not only until DISCONNECTED.
6. A refused `arm` never changes `serial`, `last_end` or `last_detail` (previously a lost race could).

## Files

| Path | Kind | Use |
|---|---|---|
| `$WAA_DIR` (default `/tmp/waa`) | directory, jciAAPA's uid, mode 0700 | created when jciAAPA initialises |
| `$WAA_DIR/ctl` | FIFO, 0600 | daemon writes commands |
| `$WAA_DIR/state` | regular file, 0600 | the shim's only reply/status channel |
| `$WAA_DIR/log`, `log.1` | regular files, 0600 | diagnostics (one rotation, 128 KiB plus up to 299 B per segment), not an interface |

The files appear only in a process that has loaded `/jci/aapa/blmjciaapa.so` and reached the BLM's
devmgr/CDRP registration (seconds after jciAAPA starts). The shim uses an existing directory, FIFO
or log only if it is owned by its uid, of the right type and has no group/other permission bits;
otherwise it stays a pass-through. The daemon runs as the same uid (root on the CMU).

## Commands

One command per line, `\n`-terminated, one `write()` of at most 255 bytes, one outstanding command at
a time (wait for its reply before sending the next). Open the FIFO with `O_WRONLY|O_NONBLOCK`:
`ENXIO`/`ENOENT` means the shim is not running (see "Absent shim"). A line longer than 255 bytes or
containing NUL is discarded through its newline and answered `bad-command`.

```
listen <ip> <port>
arm bca:<n> <ip> <port>
end
status
```

- `<n>` is the BCA `btDeviceId` (1–10 decimal digits, 0..4294967295). The stock
  SerialID_AA list uses the pseudo USB serial `WAA-BCA<n>` for this slot. A hardware address
  returns `arm-refused:bad-key`. The device descriptor uses the display name `Android` and an
  empty Bluetooth address. Older callers may send trailing display text, which the shim ignores.
- `<ip> <port>` specifies the AP address the receiver listens on and a port from 1 to 65535.
  A completed command writes `cmd -> <reply>`. Worker requests retain the result and duration.
- `end`: end the current wireless attempt as a cable pull. No-op when nothing is armed. `end` does not
  close the receiver's TCP listener; a later connection is ignored unless armed again.
- `status`: rewrite the state file; no state change.

## State file

One line of `key=value` pairs, replaced atomically (`rename`) by the shim's thread after every change;
a failed write is retried every 100 ms until it succeeds.

```
gen=<id> seq=<n> ready=<0|1> why=<reason|-> state=<s> teardown=<0|1> cleanup=<confirmed|unconfirmed>
pin=<pending|ok|failed> retired=<0|1> overflow=<0|1> wired_busy=<0|1> serial=<s|-> ended=<n>
last_end=<reason> last_detail=<hex> cmd_seq=<n> last_cmd=<reply> drain=<ok|stalled>
aap_session=<0|1> activated=<0|1> pairreq=<0|1> btstart=<0|1> xml=<s> stream=<s> xml_why=<s>
```

- `gen` identifies this jciAAPA process instance (boot id prefix, pid, start time). A different `gen`
  means jciAAPA restarted: everything the daemon knew about the old instance is void (state is `idle`,
  counters restart at 0).
- **Readiness predicate: the daemon may send `arm` iff `ready=1`.** `ready=1` means pin ok, not retired,
  no hold overflow, state idle, no teardown, cleanup confirmed, no wired session, no USB AA phone present,
  devmgr and CDRP registrations captured, no held device events. Otherwise `why` is the first failing one
  of `pin`, `retired`, `hold-overflow`, `busy`, `teardown`, `cleanup-unconfirmed`, `wired-session`,
  `usb-aa-attached`, `no-devmgr-registration`, `no-cdrp-registration`, `blm-init`, `held-events` (in that
  order).
- `cmd_seq` grows by one per processed line; `last_cmd` is that line's reply: `arm-ok`,
  `arm-refused:<why>`, `end`, `status`, `unknown-command`, `bad-command`. To issue a command: read
  `cmd_seq`, write the line, wait until `cmd_seq` grows (normally < 0.2 s; a `listen` or cold `arm` waits
  for jciAAPA's worker (≤ 1 s, at most 2 s) and one receiver IPC whose own timeout is 6 s, so allow 8 s),
  read `last_cmd`. If no reply arrives in time,
  treat the outcome as unknown and reconcile from `state` before offering the phone anything.
- `arm-refused:<why>`: `bad-args`, `bad-key`, any `why` value above, `no-aap-session`, `worker-busy`, `usb-attach` (a
  USB AA phone arrived during the arm), `update-info` / `update-info-<code>` (the receiver refused the
  listener). A refused `arm` changes no published field except `cmd_seq`/`last_cmd` (in particular not
  `serial`, `last_end`, `last_detail`). After `usb-attach` or `wired-session` the listener requested by
  that arm may exist; the daemon must not give its address to the phone.
- `state`:
  - `idle`: no wireless attempt.
  - `arming`: transient, during the `arm` IPC.
  - `armed`: `arm-ok` returned. A listening socket on `<ip>:<port>` existed when `arm-ok` was decided;
    only then may the daemon give the phone the address. Only the receiver's accept (`starting`)
    confirms that the receiver accepts on it.
  - `starting`: the phone's TCP connection was accepted and the BLM was told to start the session.
  - `active`: the receiver reported CONNECTED (AAP version + TLS + discovery done). It does **not** mean
    that Bluetooth activation (BCA's pairing result) or projection on the screen completed.
- `ended` counts attempts that reached `armed` and ended; `last_end`/`last_detail` describe the latest
  one and are reset by the next successful `arm`: `control` (`end`), `disconnected` (receiver 0x300;
  `last_detail` 0x118 = socket lost after authentication, 0x3 = before), `session-stopped` (receiver
  status 0), `usb-aa-attach` (USB AA phone: USB wins), `connect-mode-mtp` (jciAAPA dropped AA, e.g. the
  Bluetooth hand-off failed), `start-timeout` (no CONNECTED within 30 s of the TCP accept), `start-error` (the start request
  itself failed synchronously; `last_detail` = its code),
  `wired-session` (the phone connected while a USB session owned jciAAPA, or a wired start arrived),
  `hold-overflow` (see `overflow`), `service-stop` (see `retired`).
- `teardown=1` from the end of an attempt that reached `starting` until the receiver reports that
  session's terminal status (status 0) and jciAAPA has queued its cleanup; device events held meanwhile
  are then replayed. If no terminal status arrives within 10 s, held device events are replayed anyway
  (a plugged-in phone must not be lost), `cleanup=unconfirmed`, and `ready` stays 0 until the receiver
  reports that session's end or a later session (e.g. wired) makes progress (v3.4 item 6).
- `serial`: identity of the latest successful `arm` (kept after the end, because jciAAPA may still
  refer to it).
- `overflow=1`: more than 32 device events (devmgr and CDRP together) arrived while held. The extra
  event is delivered at once rather than dropped, the attempt ends as a cable pull, the held ones
  follow in order after the old session's end. Sticky: `ready=0` until jciAAPA restarts (new `gen`).
- `retired=1`: the BLM began its service shutdown (AapConnectionManager::UnInit, which always precedes
  the destruction of the AAP session). Any attempt ended with `last_end=service-stop` and no further
  device callback; held events were delivered unchanged; the shim no longer touches the session.

The daemon observes everything through this file (inotify on `$WAA_DIR` for the rename, or polling
≥ 5 Hz). It never needs to query jciAAPA.

## Guarantees and bounds

- Nothing armed: wired AA events go to their stock handlers, except `aap_create_session`, which on an `aac` start can pass the derived XML (v3.6), so a cable session of that start gets the same video and AAC offer.
- A USB AA attach always wins: the wireless attempt ends first; the USB session starts after the
  wireless session's cleanup. USB MTP attaches and CDRP device signals during an attempt are held in one
  queue and delivered in arrival order afterwards; a device that leaves while held is dropped with its
  attach(es) and its CDRP store; entries addressed to a callback the BLM has since replaced or disabled
  are dropped.
- At most one wireless attempt. After an end, the next `arm` is possible when `ready=1` (normally
  within 1 s; ≤ 10 s plus the unconfirmed rule above).
- A stop sent while the receiver is still processing the start is held until the receiver answers
  (≤ 3 s), because the receiver rejects such a stop and jciAAPA does not retry it.

- Residual (accepted): if a stop was never confirmed (`cleanup=unconfirmed`) a USB phone plugged in
  at that moment may need a re-plug; wireless stays unavailable until the old session's terminal status.

## Daemon death / restart, absent shim

- The shim does not supervise the daemon. If the daemon dies while `armed`, a later TCP connection
  still starts a session. A restarting daemon reads the state file (check `gen`) and sends `end` unless
  it wants to keep the current attempt; before exiting cleanly it sends `end`.
- If `$WAA_DIR/ctl` is missing or `ENXIO`, or `pin=failed`, `retired=1`, `overflow=1`, or `ready` never becomes 1, or no `arm-ok`
  is obtained: the daemon must not offer wireless projection (no WPP address, no AP credentials for
  AA). Wired AA keeps working regardless.
