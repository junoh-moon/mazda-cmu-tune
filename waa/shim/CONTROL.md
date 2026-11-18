# waa shim control contract (daemon ↔ `libwaa-jciaapa.so`)

Normative. The shim runs inside the jciAAPA process (NA 74.00.324A only). The daemon talks to it
through one FIFO and one state file. Verified by `waa/tests/blm/run.sh` (L1–L5).

## Files

| Path | Kind | Use |
|---|---|---|
| `$WAA_DIR` (default `/tmp/waa`) | directory, jciAAPA's uid, mode 0700 | created when jciAAPA initialises |
| `$WAA_DIR/ctl` | FIFO, 0600 | daemon writes commands |
| `$WAA_DIR/state` | regular file, 0600 | the shim's only reply/status channel |
| `$WAA_DIR/log` | regular file, 0600 | diagnostics (≤ 256 KiB), not an interface |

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
arm <key> <ip> <port> [<name>]
end
status
```

- `<key>`: stable identity of the phone, either its BT MAC `aa:bb:cc:dd:ee:ff` (case-insensitive) or
  `bca:<n>` with `n` the BCA `btDeviceId` (decimal digits only, 0..4294967295). It becomes the pseudo
  USB serial `WAA-<12 lowercase hex>` / `WAA-BCA<n>` that jciAAPA keeps in its SerialID_AA list
  (10 entries, resume state per serial). Use the same key for the same phone every time; when only the
  BCA device id is known, `bca:<id>` is the right key.
- `<ip> <port>`: the AP address the receiver (aap_service) listens on (not 0.0.0.0) and a port 1..65535.
  `<name>`: optional display name, ≤ 63 bytes.
- `end`: end the current wireless attempt as a cable pull. No-op when nothing is armed. `end` does not
  close the receiver's TCP listener; a later connection is ignored unless armed again.
- `status`: rewrite the state file; no state change.

## State file

One line of `key=value` pairs, replaced atomically (`rename`) by the shim's thread after every change;
a failed write is retried every 100 ms until it succeeds.

```
gen=<id> seq=<n> ready=<0|1> state=<s> teardown=<0|1> cleanup=<confirmed|unconfirmed> pin=<pending|ok|failed>
wired_busy=<0|1> serial=<s|-> ended=<n> last_end=<reason> last_detail=<hex> held_overflow=<0|1>
cmd_seq=<n> last_cmd=<reply>
```

- `gen` identifies this jciAAPA process instance (boot id prefix, pid, start time). A different `gen`
  means jciAAPA restarted: everything the daemon knew about the old instance is void (state is `idle`,
  counters restart at 0).
- **Readiness predicate: the daemon may send `arm` iff `ready=1`.** `ready=1` means pin ok, registrations
  captured, state idle, no teardown, cleanup confirmed, no wired session, no held device events.
- `cmd_seq` grows by one per processed line; `last_cmd` is that line's reply: `arm-ok`,
  `arm-refused:<why>`, `end`, `status`, `unknown-command`, `bad-command`. To issue a command: read
  `cmd_seq`, write the line, wait until `cmd_seq` grows (normally < 0.2 s; `arm` contains one IPC to
  aap_service whose own timeout is 6 s, so allow 8 s), read `last_cmd`. If no reply arrives in time,
  treat the outcome as unknown and reconcile from `state` before offering the phone anything.
- `arm-refused:<why>`: `bad-args`, `bad-key`, `pin-pending`, `pin-failed`, `busy` (wireless attempt or
  teardown in progress), `cleanup-unconfirmed`, `wired-session`, `no-devmgr-registration`,
  `no-aap-session`, `usb-attach` (a USB AA phone arrived during the arm), `update-info-<code>` (the
  receiver refused the listener). A refused `arm` changes nothing (in particular not `serial`).
- `state`:
  - `idle`: no wireless attempt.
  - `arming`: transient, during the `arm` IPC.
  - `armed`: `arm-ok` returned. **The receiver's TCP listener on `<ip>:<port>` exists once `arm-ok`
    is visible**; only then may the daemon give the phone the address.
  - `starting`: the phone's TCP connection was accepted and the BLM was told to start the session.
  - `active`: the receiver reported CONNECTED (AAP version + TLS + discovery done). It does **not** mean
    that Bluetooth activation (BCA's pairing result) or projection on the screen completed.
- `ended` counts attempts that reached `armed` and ended; `last_end`/`last_detail` describe the latest
  one and are reset by the next successful `arm`: `control` (`end`), `disconnected` (receiver 0x300;
  `last_detail` 0x118 = socket lost after authentication, 0x3 = before), `session-stopped` (receiver
  status 0), `usb-aa-attach` (USB AA phone: USB wins), `connect-mode-mtp` (jciAAPA dropped AA, e.g. the
  Bluetooth hand-off failed), `start-timeout` (no CONNECTED within 30 s of the TCP accept),
  `wired-session` (the phone connected while a USB session owned jciAAPA).
- `teardown=1` from the end of an attempt that reached `starting` until the receiver reports that
  session's terminal status (status 0) and jciAAPA has queued its cleanup; device events held meanwhile
  are then replayed. If no terminal status arrives within 10 s, held device events are replayed anyway
  (a plugged-in phone must not be lost), `cleanup=unconfirmed`, and `ready` stays 0 until the receiver
  next reports a session end.
- `serial`: identity of the latest successful `arm` (kept after the end, because jciAAPA may still
  refer to it).
- `held_overflow=1`: more than 8 device events arrived while held; extra ones were dropped. Diagnostic.

The daemon observes everything through this file (inotify on `$WAA_DIR` for the rename, or polling
≥ 5 Hz). It never needs to query jciAAPA.

## Guarantees and bounds

- Nothing armed: wired AA is unaffected; every hook forwards the caller's own arguments and returns
  the real result.
- A USB AA attach always wins: the wireless attempt ends first; the USB session starts after the
  wireless session's cleanup. USB MTP attaches and CDRP device signals during an attempt are held and
  delivered in order afterwards; a device that leaves while held is dropped with its attach.
- At most one wireless attempt. After an end, the next `arm` is possible when `ready=1` (normally
  within 1 s; ≤ 10 s plus the unconfirmed rule above).
- A stop sent while the receiver is still processing the start is held until the receiver answers
  (≤ 3 s), because the receiver rejects such a stop and jciAAPA does not retry it.

## Daemon death / restart, absent shim

- The shim does not supervise the daemon. If the daemon dies while `armed`, a later TCP connection
  still starts a session. A restarting daemon reads the state file (check `gen`) and sends `end` unless
  it wants to keep the current attempt; before exiting cleanly it sends `end`.
- If `$WAA_DIR/ctl` is missing or `ENXIO`, or `pin=failed`, or `ready` never becomes 1, or no `arm-ok`
  is obtained: the daemon must not offer wireless projection (no WPP address, no AP credentials for
  AA). Wired AA keeps working regardless.
