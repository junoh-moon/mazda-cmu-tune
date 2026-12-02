# WPP head-unit core (wireless Android Auto bootstrap)

WPP is the small protobuf handshake that a phone and a head unit run over Bluetooth RFCOMM
before wireless Android Auto starts. The head unit sends the Wi-Fi details, and the phone joins
the AP and opens TCP to the receiver. This folder holds the CMU side of that handshake. The
specification is `private/research/wireless-aa-20261118/phone/WPP_SPEC.md`, **revision 2**
(cited below as §N; "D1".."D6" are its revision-2 change rows). It was derived from Gearhead 17.9
and cross-checked against the app by two teams. The head unit implements the legacy flow only.

| File | What |
|---|---|
| `wpp_proto.h/.c` | Framing (`u16 len BE, u16 type BE, payload`, len ≤ 1024) and a hand-written protobuf codec for types 1–9. |
| `wpp_hu.h/.c` | The head-unit session as a pure object. It does no I/O, reads no clock and allocates nothing. |
| `wpp_pty.h/.c` | I/O glue for the later daemon: it opens the RFCOMM PTY slave in raw mode, runs a non-blocking `poll()` pump and detects hang-up. |
| `wpp_demo.c` | Runs one session on a PTY and prints events. It is a test target and a manual tool, not the product daemon. |

The protocol core is C99 with no heap and no libraries. The ARM build links only against glibc
≤ 2.11, the stock firmware's version (`clock_gettime` comes from `-lrt`).

## State machine (`wpp_hu`)

Inputs: `on_connect(now)`, `on_bytes(buf, len, now)`, `on_tick(now)`, `set_ap(ap, now)` /
`clear_ap(now)`, `restart_offer(now)` and `on_disconnect()`. `wpp_hu_init(h, NULL)`: there are no
options. `set_ap` validates and copies through a local snapshot, so
its strings may point anywhere, including into the object itself. Outputs: bytes from `out_peek` / `out_consume`, events from `poll_event`,
`counters()` (frames in and out by type, errors, drops, sessions), `next_deadline_ms()` (for the
poll timeout) and `failed()`.

```
DISCONNECTED --on_connect--> CONNECTED (session state reset, counters kept)
  on connect: queue StartRequest{ip, port} as soon as the AP is ready (now, or on set_ap later)
              AP not ready → event WAITING_FOR_AP
  hold(now) before any first frame → queue one empty WifiPingResponse, retain pending StartRequest
  set_ap with a different ip/port after this session's StartRequest → a new StartRequest
              (the phone dials the last advertised endpoint, §4.2; credential-only changes send nothing)
  restart_offer(now) → a fresh StartRequest on the open link (one, even if called repeatedly before it
              is queued; waits for set_ap if the AP is down); the handshake-idle timer restarts
  any message, any order, any number of times:
    2 InfoRequest   → InfoResponse{ssid, key, bssid, 8, 0}  (held until the AP is ready, up to 16 pending)
    8 PingRequest   → PingResponse{same timestamp}
    1 StartRequest  → StartResponse{ip, port, 0}, or {status -6} while the AP is down (decided when the
                      answer is queued); event PHONE_REQUESTED_START(the status actually queued)
    7 / 6 / 5       → event PHONE_STATUS(msg, status); the link is kept whatever the status
                      (we never send a VersionRequest, so a 5 is unexpected and only logged)
    3, 4, 9         → counted and ignored;  other types → event UNKNOWN_MESSAGE, ignored
    bad protobuf    → event PROTOCOL_ERROR(BAD_PAYLOAD); handled as the type's default message (as the phone does, §2)
    len > 1024      → event PROTOCOL_ERROR(OVERSIZE), failed() = 1; the caller closes the link and the phone re-dials
  a required frame that does not fit even an EMPTY output queue (not backpressure)
                    → PROTOCOL_ERROR(ENCODE), failed() = 1. A compile-time check keeps
                      WPP_HU_OUT_CAP ≥ the largest required frame (WPP_HU_MAX_REQUIRED_FRAME, 126 bytes).
  timers: nothing queued 12 s after on_connect → FIRST_FRAME_LATE (once; see below)
          no frame from the phone 9 s after our StartRequest → IDLE_TIMEOUT (once, link kept)
  on_disconnect → DISCONNECTED (unsent output and half frames dropped)
```

Answers are queued in arrival order while the output has room. When the output buffer (2048
bytes) is full, the caller keeps running. A head-unit StartRequest is held as a flag,
and InfoRequest and phone-StartRequest answers as counters (up to 16 each). The last 8 ping
timestamps are kept (`pings_dropped` counts evictions). Excess InfoRequests or phone StartRequests increment `pending_dropped` and raise PENDING_OVERFLOW.
Deferred work drains in priority order: head-unit Start, phone Start replies, ready Info replies, then pings.

The timeouts are named constants in `wpp_hu.h`, each with its spec section:
`WPP_PHONE_FIRST_MSG_TIMEOUT_MS` (12 s), `WPP_PHONE_INFO_RESPONSE_TIMEOUT_MS` (3 s) ×
`WPP_PHONE_INFO_REQUEST_ATTEMPTS` (3) = `WPP_HU_HANDSHAKE_IDLE_MS`.

**What FIRST_FRAME_LATE measures.** It fires when nothing has been *queued locally* 12 s after
`on_connect`. It does not see delivery. The phone cancels its 12 s timer only when a complete frame
of a known type reaches its dispatcher (D4), and its clock starts at its RFCOMM connect, before the
stock Bluetooth daemon hands us the PTY. Relay latency, the time before `on_connect` and bytes that
were queued but not yet written are all outside this event. The daemon logs the actual write time
of both the hold and the StartRequest.

`wpp_pty_step` reads at most `WPP_PTY_MAX_READS_PER_STEP` (4) chunks of up to 1028 bytes per
call, then ticks and flushes. Because poll is level-triggered, the rest is read on the next step,
so a continuous input stream cannot starve replies, timers or the caller's other work.

## Spec choices made here

- **Legacy flow only, never a VersionRequest.** See "Review decisions (round 2)".
- **AP or receiver not ready at connect.** The coordinator can call `wpp_hu_hold(h, now_ms)` to queue one empty type-9 frame. The call is idempotent per connection. The queued frame suppresses FIRST_FRAME_LATE. A later `set_ap` queues the pending first StartRequest and starts the handshake idle timer. Calling restart_offer as well would send a duplicate. With neither a hold nor an offer, the core still reports FIRST_FRAME_LATE after 12 s.
- **Re-offer.** After the user leaves AA the RFCOMM link can stay open. A fresh head-unit
  StartRequest is what offers projection again (§6, §9c).
  `wpp_hu_restart_offer` provides it; the shipped daemon never calls it (it has no CMU user-action input). Each RFCOMM connection starts a fresh WPP session.
- **Oversize length is fatal.** RFCOMM is a reliable stream, so a length above 1024 means the
  stream is broken. The decoder does not try to resync. It stops (sticky), and the caller closes
  the link so the phone re-dials.
- **Malformed payload of a known type** is handled as the default message, as the phone does (§2):
  a broken InfoRequest is still answered, and a broken ping is answered without a timestamp.
- **Unknown protobuf fields** of every wire type are skipped: varint, fixed32/64, length-delimited,
  and groups (nesting limited to 8). A known field number with an unexpected wire type is treated
  as unknown, as protobuf does. Field 0, wire types 6/7, varints over 64 bits, unmatched group
  ends and lengths past the end are rejected.
- **AP validation in `set_ap`** follows §3.2/§4.1: SSID 1..32 printable ASCII without `"`,
  passphrase 8..63 printable ASCII, BSSID `xx:xx:xx:xx:xx:xx` (sent lower case, not all-zero, not
  broadcast), dotted IPv4 without leading zeros, port ≠ 0. Invalid input leaves the AP unchanged.
- **Events report when a frame is queued**, not when it is written to the fd.
- **Types 10/11 are never encoded.** The codec has no encoder for them.

## Not covered

- No real phone, no real RFCOMM socket and no stock Bluetooth daemon (BDS/BCA). The end-to-end test uses
  a Linux PTY pair and a fake phone that follows the spec. The PTY hand-over, D-Bus discovery of
  the PTY, SDP record, AP bring-up and TCP hand-off belong to the later daemon.
- The versioned handshake (any VersionRequest, 6.1 / ≥ 4.5 semantics) and WPP over TCP are not
  implemented. The codec still encodes and decodes types 4 and 5 and keeps their golden vectors, as
  a record of a wire format checked three ways.
- On Linux, closing the PTY master flushes data the slave has not read yet. The real RFCOMM PTY
  probably behaves the same way, which does not matter for the protocol (the phone closes only
  when it is restarting).

## Tests

```
cd waa
make test                    # host: unit, fuzz-lite, C-vs-Python vectors, PTY e2e; ASan/UBSan when supported
sh tests/wpp/run_arm.sh      # ARM: m3 gcc 4.9, glibc <= 2.11, unit/fuzz/smallcap/PTY, vectors and fake-phone e2e under qemu-arm
make test-arm                # same script; GNU make reports its SKIP (77) as its own error 2
```

- `tests/wpp/test_wpp.c`: hand-derived golden frames (including the §3.2 example and 10-byte
  negative statuses), decoder tolerance and rejection, and framing (byte by byte, coalesced, 1024
  versus 1025). It also covers the state machine: both InfoRequest/StartResponse orders,
  duplicates, repeated InfoRequest, interleaved pings, phone StartRequest with and without AP,
  late AP, the 12 s and idle timers (also for a StartRequest queued by a late `set_ap`), AP
  strings that alias the object, re-advertising a changed endpoint, `restart_offer` (connected and
  ready, AP down, not connected, after a fatal error, no duplicates), the deferred phone-start event, probe connect/close and re-dial, unknown types
  and fields, truncated protobuf, oversize, full output queue and event overflow.
- `tests/wpp/test_fuzz.c`: fixed-seed random chunking of the frame decoder, random payloads through
  every decoder, and random frames, AP and connection changes into the state machine.
- `tests/wpp/test_smallcap.c` (built with `WPP_HU_OUT_CAP=100`): a required frame that cannot fit
  an empty queue fails with PROTOCOL_ERROR(ENCODE) instead of stalling.
- `tests/wpp/test_pty.c`: over a socketpair, a 16 KiB burst is read across several bounded steps.
- `tests/wpp/fake_phone.py`: an independent from-scratch codec. `vectors` must match
  `tests/wpp/vectors.c` byte for byte. `e2e` plays the phone over a PTY that is left cooked on
  purpose (the frames contain 0x0a, 0x0d, 0x11 and 0x13), against `wpp_demo`. It asserts the
  phone's timeouts: first frame < 12 s, InfoResponse < 3 s, StartResponse < 3 s, ping echo < 1 s,
  and no type 4/10/11 or len > 1024. Times are measured from the demo's own CLOCK_MONOTONIC connection
  timestamp (`connected ... t_mono_ms=`). In the late-AP scenarios the harness releases the AP with
  `ap-up` on the demo's stdin (`wpp_demo --ap-on-stdin`), and `offer` triggers a re-offer
  (`--offer-on-stdin`), so the result does not depend on scheduling. Scenarios marked **app** model
  what Gearhead 17.9 does in a cold legacy exchange (rev 2: InfoRequest, then StartResponse, then
  ConnectStatus; no pings, no phone StartRequest): `legacy`, `late-ap`, `reoffer` (the link stays
  open, the HU re-offers, the phone answers again) and `probe`. Scenarios marked **tolerance** only
  stress the head unit with behaviour the app does not show in that exchange: `tolerate-reordered`
  (StartResponse first, duplicates, byte-by-byte), `tolerate-pings`, `tolerate-phone-start`
  (plus an unknown type), `tolerate-phone-start-ap-down` (-6), `tolerate-version-response`
  (an unsolicited -8 is logged and the flow continues) and `oversize`.
- Three additional **app** cases exercise the independent phone reader and PTY lifecycle with a 120 ms scaled first-message timer. `hold-late-offer` and `hold-long-quiet` retain one dial past five deadlines. `no-hold-redial` sends an unknown frame and a partial known frame, checks HUP on the first PTY and observes a second dial without any backoff. The joined gate uses the same reader with the normal 12 s timer.
- The ARM inputs are found in the checkout or, for a git worktree, in its main checkout. Override
  them with `ARM_TOOLCHAIN`, `QEMU_ARM` and `QEMU_ROOTFS`.

## Open questions

1. **Held-link lifetime on hardware.** A complete empty WifiPingResponse cancels Gearhead 17.9's first-frame timer. A parked trial must measure relay latency and link survival under phone power management.
2. **IDLE_TIMEOUT only reports.** It does not close the link. §9c says never to close RFCOMM on our
   side during a session; the daemon decides what to log.
3. **A VersionRequest with a channel number below 2400 or exactly 5000** would skip the phone's
   channel check (D2), but that is inferred and untested. It is not implemented, because nothing
   in the legacy flow needs it.

## Review decisions (round 1)

Rejected findings, kept as they are:

- **R1, deadline arithmetic near INT64_MAX:** the time is a CLOCK_MONOTONIC millisecond count
  (uptime), which never comes near 2^63. Guarding against overflow would add code for a case that
  cannot happen.
- **R2, closed-enum handling:** decoders expose the raw value of a status or enum the HU does not
  know, instead of treating it as unset as the phone's closed enums do. These values only feed
  logs and events. A new status code from a newer phone is more useful recorded as it was sent
  than collapsed to "unset". Repeated fields follow last-one-wins, and `has_*` is set by the
  occurrence that supplied the value, so an event never pairs `has_value` with a stale value.
- **R3, strict validation of the VersionResponse phone-info sub-message (field 6):** the value is
  not used. A tolerant decode (outer framing checked, contents skipped) is the intended design.

## Review decisions (round 2, spec revision 2)

- **The versioned handshake was removed** from the state machine and the demo: `version17`, the
  HeadUnitInfo config, the VersionRequest send path, `VERSION_SENT`, the 2437 default channel and
  `wpp_demo --version17/--freq`. The phone intersects the channel list with its 5 GHz-only scanner
  channels and answers **-8** to 2.4 GHz MHz values (D2). This radio is 2.4 GHz only, so phase 2
  could not work and could not cover a late AP either. After -8 the phone keeps the link and still
  accepts a StartRequest (D3), which the `tolerate-version-response` scenario models. The codec's
  type 4/5 support and vectors stay. `struct wpp_hu_config` is now an incomplete type, so
  `wpp_hu_init(h, NULL)` still compiles. `wpp_ap.freq_mhz` stays, unused, because the daemon
  initialises it positionally.
- **The old open question about 2437** is answered by D2: a normal phone answers -8.
- **`wpp_hu_restart_offer` was added** for the re-offer on an open link (§6, §9c).
- **The fake phone's legacy scenario now models the app** (no pings, InfoRequest before
  StartResponse). Pings, reordering, duplicates and phone StartRequests are in named tolerance
  scenarios. The fake no longer answers VersionRequests at all; the HU sending one is a test failure.
- **FIRST_FRAME_LATE is documented as local queueing**, not delivery (D4). It was not renamed, so
  the daemon's logs keep their name.
