# CMU wireless Android Auto AP

Run as root on stock NA 74.00.324A with the normal, non-wireless-CarPlay network stack. Keep `ap.sh` and `lib.sh` together. The input file has two lines, the broadcast SSID and an 8–63 byte printable ASCII passphrase. Give the file mode 0600. The receiver must listen on the requested TCP port at the AP address or the IPv4 wildcard address.

```sh
./ap.sh up 6 5288 < /path/to/private/credentials > /var/run/waa-ap-worker.log 2>&1 &
./ap.sh status
./ap.sh down
```

`up` is the foreground supervisor. Launch it once in the background before Bluetooth negotiation. It waits up to 60 s for stock startup markers, checks that NMS reports wlan0 disabled, and admits only an up, unaddressed, managed interface with a free subnet. Missing markers at the deadline or `WIFI_GetMode=(-9997, 0)` end preflight with one reason per invocation. Immediately before changing wlan0 it requires 150 MiB of MemFree + Buffers + Cached − Shmem (absent Shmem counts as zero). It leaves an existing station, hotspot, DHCP daemon or WCP firewall to its owner. A repeat request for the same running configuration reports its current status. A different configuration requires `down` first.

The hostapd configuration comes in two forms. `plain` is the file every car session ran up to c69c81f. `tuned` adds `dtim_period=1` and OFDM-only rates (`supported_rates=60 90 120 180 240 360 480 540`, `basic_rates=60 120 240`) so that the car's acknowledgements reach a dozing phone sooner. It also adds `wmm_ac_be_txop_limit=94`: the WMM parameter element (always sent, `wmm_enabled=1`; the other three access classes keep hostapd 2.6's defaults) gives the phone a 3.008 ms transmit opportunity for best-effort traffic, its video uplink, instead of one frame per channel access. Only what the phone is told changes; the car's own queues (`tx_queue_*`) stay. The car's hostapd reads all four lines under qemu-user and refuses a bad value (`tests/hostapd_parse.py`). Longer bursts from the phone share the antenna with Bluetooth: the minute rows' `bt=` share and the `link` row show the effect, which only the car can. A start tries `tuned` first. If hostapd exits, or runs and never reports ENABLED within the readiness rounds, the same start stops it, restores the plain file byte for byte and starts again once. When the plain start then becomes ready, `ap-tuned-refused` is written to the daemon's state directory (`WAA_STATE`, default `/data_persist/waa`), and later starts use `plain` directly; delete the file to try `tuned` again. The rows `hostapd_config profile=tuned reason=first-choice`, `profile=plain reason=remembered`, `profile=plain reason=tuned-exited` or `reason=tuned-not-enabled state=…` and `remembered=plain|no` say which file is in force and why; the last `profile=` row before `ready` is the one in force. `beacon_int=50` is left out: it doubles the beacons that Bluetooth coexistence protects and no stock profile of this unit uses it. Both profiles leave U-APSD off.

A tuned start writes `ap-tuned-try` beside the refusal record after preflight. On the car, `dd conv=fsync` flushes the mark by committing the flash volume's transaction. The final ownership recheck follows that write so it sees any stock takeover during preflight or the flush. The mark covers the recheck, address and rules, and the tuned attempt through readiness. Removing the measurements shortens this window. A first-choice start that reaches ready unlinks its mark without a second flush. A power cut that loses the unlink can bring back `1` and cost one plain start. Every `ap-*` file in the state directory is a start record. INSTALL forgets them all.

The worker clears its own mark if its exit trap runs while tuned is still in force. `hostapd_config try=cleared reason=stopped` reports an orderly stop. `try=cleared reason=exit rc=<n>` reports any other handled exit. A stop during the flash write ends the start before wlan0 changes. A stop seen before hostapd launches prevents both children (`stopped before the radio start profile=<p>`). A stop seen at the hostapd journal handoff prevents DHCP (`stopped before the DHCP start profile=<p>`).

The try mark `ap-tuned-try` (`dd conv=fsync` = one flash commit; the unlink and the `1 retry` rewrite are not flushed):

| Mark at the start | This start | Flash commits | Mark it leaves when ready | After a power cut right after ready |
|---|---|---|---|---|
| none, or `0` (cleared) | tuned `first-choice`; writes `1` first | 1 | none (unlinked) | `1`: one plain start, then a retry |
| `1`, empty or unreadable | plain `tuned-unfinished` | 0 | `1 retry` | `1`: one more plain start |
| `1 retry` | tuned `tuned-retry`; writes `2` first | 2 (`2`, then `0` at ready) | none (unlinked) | `0`: treated as cleared, tuned |
| `2` | plain `tuned-unfinished` (`try=kept`) | 0 | `2` until INSTALL | `2` |
| refusal record present (any mark) | plain `remembered`, preserves any mark | 0 | as it was | as it was |
| a tuned start whose write fails | plain `no-try-record`; removes a file the failed write left (`try=cleared reason=write-failed`, or `try=left reason=write-failed` when it cannot) | 0 | none | what the failed write committed, if anything |

A power cut or SIGKILL during the marked window leaves the recorded count. The first plain recovery that reaches ready reports `hostapd_config try=retry-next unfinished=1`. A second unfinished tuned start leaves `2` and reports `try=kept unfinished=2` at each later plain start. A tuned retry that reaches ready flushes `0` before unlinking `2`. `try=clear-unflushed unfinished=2` means a power cut can still bring back `2`. A tuned start that falls back records the refusal once plain reaches ready. If writing the refusal fails, it retains a mark at `2`.

Routine starts use the requested channel. The worker rechecks the NMS mode, other networking daemons and the interface type before taking ownership. The former regulatory report and managed neighbour scan are absent from routine starts and their saved logs. The stop-time channel probe was removed in v1.6.10.

The AP worker writes its private configuration, lease file and recovery choice while the stock BLM boot marker can still be absent. While waiting for the marker, it launches one one-second sleep per tick. The daemon watches the marker directory with inotify and signals the waiting worker when the file appears. The worker rechecks the marker around sleep and reaps the child on wakeup. A missed event falls back to the next one-second tick. The marker grace stays at 60 s, and an indeterminate bus reply still uses the one-second retry. Stock ownership, interface state, routes and firewall are checked after the marker. The durable tuned try precedes the final ownership recheck and any changes to wlan0. Recovery of a previously journalled session still precedes a new start.

The `starting radio at uptime` row gives `marker_up`, `restore_up` (first accepted idle BLM reply), `owner_up` (preflight complete), `marker_polls` (looks with the marker absent) and `owner_rounds` (BLM attempts). The row's leading uptime follows address and firewall setup. On the `ready at uptime` row, `dhcp=native|stock` names which server reached ready (a start that already fell back reports `stock`), `hostapd_up` follows the fork, `carrier_up` is the first observed carrier, `enabled_up` is the first observed ENABLED, and `facts_up` is when the full proof including BLM completes. The leading uptime follows the ready file's atomic rename. Uptime fields use seconds since Linux boot at 10 ms resolution. An unread or unobserved edge is `-`. The AP worker holds the `/tmp` watch until the stock marker appears, the wait expires, or the worker exits, and the daemon removes the watch when the selector no longer needs it either. The worker waits for the marker in one-second ticks and wakes early on the daemon's signal. Before the first readiness round, the worker reads carrier. If carrier is down, it waits for the daemon's wlan0 carrier signal or one one-second fallback tick, then reads carrier again. On a confirmed marker or carrier edge, the worker kills and reaps its fallback sleep. This also wakes a newly forked stock ash child that still has the supervisor’s TERM handler. The ordinary readiness rounds query hostapd at their usual cadence and run the full checks once it reports ENABLED. `link_polls` counts the initial and follow-up carrier observations, and `facts_rounds` counts full checks. A failed tuned attempt gives its counts in the existing `hostapd raw_state=` evidence row. After fallback the ready row describes the plain attempt. Neither success timing row contains an address or credentials.

The worker creates private start FIFOs before waiting for the stock marker. On daemon starts it prepares the native DHCP FIFOs in the same call. After stock admission, each child waits on its own pipe while the supervisor records its PID and kernel start ticks and renames the journal into place. The supervisor then writes the launch token. If it dies before the grant, the child sees EOF and exits. A stop observed during the rename also withholds the token. The launcher that never got the token then ends with status 1, so that stop leaves a `hostapd exited status=1` or `dhcp exited status=1` row beside its `stopped before ...` row: it is the withheld launch, not a crash of the program. The child holds the session lock through this handoff. Cleanup removes the pipes and temporary journals.

The private RAM journal `ready` keeps its first line (BLM owner, supervisor PID and start ticks). Its second line contains `v2`, the boot-clock proof timestamp, AP IPv4, BSSID, frequency in MHz, DHCP state, and both children’s PIDs and start ticks. Only a complete proof for the daemon's current worker can replace its startup status call. The native guard still watches the AP. The guard journals itself the same way as `guard.child` (PID and start ticks) right after it starts, so the daemon's `ap_cpu` row can name it; the worker's release path removes that file with the rest of the session's records.

`pre_ms` and `start_ms` add up to worker entry through readiness. `mark_ms` is the tuned mark write time (`-` when absent). `tuned_mark` and `refused` record what existed when the worker chose its configuration. `txop_be` reports the advertised best-effort TXOP in 32 µs units. Both profiles report `low_ack=0` and `uapsd=0` and keep the stock hostapd 2.6 settings `ap_max_inactivity=300` and `skip_inactivity_poll=0`.

`status` exits zero when ready. Use its `bssid`, `ip` and `frequency_mhz` for the phone, and the same receiver port supplied to `up`. Readiness includes hostapd ENABLED, the requested operating channel, the assigned IPv4 address, an owned DHCP UDP socket and both required firewall accepts. The default private subnet is 192.168.53.0/24. The shell and daemon share `WAA_AP_IP` for the AP address at .1 of a /24. The private request file records the address used for cleanup, with 192.168.53.1 assumed for older two-field records. The phone gets a lease in .100–.105. The lease supplies a netmask and lease time and omits the router option. Under the wireless daemon both DHCP implementations also advertise the AP address as DNS. The daemon returns REFUSED on UDP 53. The DNS firewall rule accepts only the AP subnet on wlan0 at the AP address. Channels 1, 6 and 11 are supported.

When the wireless daemon starts the AP, its supervised `--ap-dhcp` mode serves the six addresses directly on wlan0. The child names itself `waa-dhcp`, so the ownership checks (`pidof hostapd wpa_supplicant udhcpd waa-dhcp`), the stop helper's orphan scan and the daemon's resource rows all see it, and an orphan holding UDP 67 is reported instead of silently blocking the next native start. It sends the same subnet mask and 3,600 s lease as the stock BusyBox applet and reserves declined addresses for 3,600 s. The AP is isolated to its own /24 and the responder omits BusyBox 1.19.2's 2,000 ms ARP wait on a fresh allocation. BusyBox still handles stand-alone `up` and stays available for fallback.

The controller records `dhcp_fallback phase=startup` if the native child fails before readiness and `phase=running` if the child fails after readiness; every such row carries `why=`: a startup fallback is `exit` (the child exited before ready), and a running fallback carries the guard's reason — `hup` (the lifetime FIFO hung up), `socket` (the socket is definitely gone) or `unknown` (three unreadable samples in a row, or a request that named no reason, as an older guard's line does). The guard watches the child's lifetime FIFO in its existing poll loop; a definite socket loss falls back at once, while an unreadable sample needs the third consecutive miss, as the stock-mode checks do. The controller restarts stock DHCP once on the same AP and the guard verifies the replacement's PID, start ticks and socket against the running AP generation. It retains its firewall baseline. The DHCP firewall rule is the same for both servers.

The native child checks that the private run directory is RAM-backed before serving. Its leases live there in the stock lease format, with updates committed before a reply, so BusyBox can answer a pending REQUEST after fallback. `down` removes the lease image, temporary image and both DHCP FIFOs. The native responder records no packet contents. Each refusal step keeps its own exit code, listed in the daemon README, so the worker's `dhcp exited status=` row names the cause on a car with no shell. In fallback, the controller discards the stock child's output because it includes the leased address.

The worker releases its resources on stop, signal, loss of readiness, or a BLM owner change. `down` also recovers an interrupted worker from its private journal. It preserves pre-existing firewall rules. While hostapd still runs the AP, release first deauthenticates every station (`hostapd_cli deauthenticate ff:ff:ff:ff:ff:ff`), waits up to 4 s for `iw dev wlan0 station dump` to show none and then deletes any station left by address; only then are DHCP and hostapd stopped (hostapd gets 8 s). On the car hostapd 2.6 exited with the phone attached, and the later type change hung the Wi-Fi firmware. The rows `teardown` (stations before and after, times) and `teardown_kernel` (new kernel lines `failed to initiate cmd remove peer` and `Hardware recovery`) record each release; no row names the phone. If cleanup fails, resolve the logged cause and retry `down`. The worker reports child exit codes and the observed beacon, address, channel and DHCP facts on readiness failure. It captures available child output in `/var/run/waa-ap/{hostapd,dhcp}.log`. Stock hostapd can exit on a configuration error with an empty output file. Keep the worker outside the service manager's dependency and watchdog paths.

## Stock radio settings

The daemon starts the AP on channel 6. Both the tuned and plain hostapd configurations use the requested channel and omit the U-APSD advertisement. An old `WAA_AP_ARM` setting has no effect. The `ready` row reports the channel and `uapsd=0`. The ordinary tuned-to-plain recovery described above still applies.

## Changing the AP channel (not in the product)

### Start on a different fixed channel

The daemon selects the channel with `AP_DEFAULT_CHANNEL` in `waa/daemon/daemon.h`.
Change that constant for a custom build. For standalone testing with the AP stopped,
use `ap.sh up CHANNEL PORT` with the two-line credentials on stdin. The script's
`validate` in `waa/ap/lib.sh` accepts 1, 6 and 11. To choose another permitted
channel in a custom build, also add it to that list. The stock regulatory table
allows AP operation on channels 1–11. The calibration
file includes channels 12–13, but the built-in world table marks them passive scan
and no IBSS, blocking AP use. The only fixed channel-1 session was parked and used
patched firmware. There is no drive on channel 1 with stock firmware.

### Move a running AP

Stock hostapd 2.6's `chan_switch` sends upstream nl80211 command 102, which this TI
kernel does not register. TI command 103 (`NL80211_CMD_AP_CH_SWITCH`, TI
ol_R5.SP8.01) reaches firmware command 20. It arms the move while mac80211 stops
the transmit queues. At each beacon update the firmware looks for element 37
(Channel Switch Announcement, `25 03 <mode> <channel> <count>`). With that element
present, it writes the command's count into the beacon, counts down once per
beacon, retunes and raises completion bit 17. mac80211 wakes the queues and sends
`NL80211_CMD_CH_SWITCH_NOTIFY` (88). Stock firmware emulation observed counts
5 through 1 and the completion on channel 1. A bare command 103 stayed armed
through 100 emulated beacons. The car reproduced the failure in v1.6.4
(`req=0 event=0`), with transmit queues stopped until the next CMU start.

1. In a parked test build, coordinate with the AP guard before attempting a live
   move. The current guard releases an AP whose frequency differs from the one
   set at start. Resolve the `nl80211` family and subscribe to its `mlme` multicast
   group before changing the beacon. Read the original `ieee80211n` value from
   hostapd's `STATUS`. Before broadcasting the announcement, use `iw phy` to
   verify that the target channel is present and enabled, since the kernel
   refuses a `(disabled)` target only after the announcement is already on air.
2. Use count = max(5, 2 × DTIM + 1). Both tuned (DTIM 1) and plain (DTIM 2)
   use 5, so a dozing phone can see the announcement in a DTIM beacon. On the
   hostapd control socket for `wlan0`, send `SET vendor_elements 250300<ch><count>`
   with each placeholder encoded as one hex byte. Channel 1 at count 5 uses
   `2503000105`. Mode 0 permits the phone to keep transmitting. Send
   `UPDATE_BEACON`. Both replies must be `OK` before sending the switch.
   Stock hostapd 2.6 appends these elements to the beacon tail and to probe
   responses. A runtime SET takes effect at `UPDATE_BEACON`. If hostapd rejects
   either command, clear the element and rebuild the beacon immediately.
3. Send nl80211 command 103 with interface index (u32 attribute 3), target MHz
   (u32 attribute 38, `2407 + 5 × channel`), HT20 (u32 attribute 39, value 1)
   and the same count (u32 attribute 170). Wait for event 88 on that interface
   with the target frequency. Keep element 37 in the beacon throughout the
   countdown. The old sender allowed 0.5 s for TX flush, (count + 2) beacon
   intervals of 100 TU each and a further 1 s for completion.
4. After event 88, allow up to 500 ms for hostapd's `STATUS` to show the target
   frequency. Clear the element with `SET vendor_elements ` (include the space
   for the empty value), restore `ieee80211n` if the event changed it, then send
   `UPDATE_BEACON` to rebuild the DS and HT channel fields.
   If the clearing SET fails, skip `UPDATE_BEACON` because it would put the
   element back on air. If command 103 is refused, clear the element and rebuild
   the beacon immediately, with the same check on the clearing SET.
   If command 103 was accepted or went unanswered and no completion arrives,
   leave the element in place and do not retry, since the firmware may still
   be armed. The earlier failure required a CMU restart.

### What the car showed

Four moves completed, three from channel 6 to 1 and one from 1 to 6.
Completion came 461–608 ms after the request. There were zero disconnect
events, and the phone was heard within 10–170 ms after the move. The projection
TCP connection stayed established with 3–10 additional retransmissions.
Pings went unanswered for 758–835 ms in three moves and 1,550 ms in the
remaining patched-firmware move. While music played, an audio gap lasted
836 ms or 1,363 ms, comparable to the corresponding ping gap. Preflight took
1.0–1.15 s. Video was flowing in zero completed moves. The stop ended each
session after the probe's measurement window, so the effect on running video
and a sustained session on the new channel remains unknown.

The owner removed the probe because the drive records gave no evidence that a
channel move would help and the observed interruption was too long for driving.

The last tree with the sender and tests is
`cceadd1d0044d78f3f33ede6b139ab74c66e9469`. See `waa/daemon/chsw.c`,
`chsw_probe` in `waa/ap/ap.sh`, `waa/ap/tests/hostapd_csa.py` and
`waa/tests/daemon/chsw_test.c`.

### Historical journal rows written by v1.6.4–v1.6.9 only

- `chsw_probe` fields `set` and `update` report hostapd's replies to the
  announcement and beacon update (1 OK, 0 refused, −1 timed out, −2 untried).
  `from`, `to`, `event_freq` and `hostapd_freq` are MHz (0 unknown).
  `count` is in beacon intervals. `req` is 0 for acceptance, a positive errno
  for refusal or −1 for no answer or no send. `req_ms` measures the send and
  `event_ms` measures request to event (−1 unavailable). `event` is 0 for no
  completion, 1 for the target, or 2 for a notification with a different or
  missing frequency. `clear` is 1 if element removal and the beacon update
  both succeeded, 0 if either failed or −2 if untried. `ht` is −1 unknown,
  0 restore failed, 1 unchanged or 2 restored. `sta_before` and `sta_after` count listed
  stations. `inactive_ms` is time since the first station was heard, `signal`
  is in dBm and `sta_events` is disconnects/connects (dash if unavailable).
  `ms` is total probe time. An `n/a why=…` row gives the skip or failure
  reason. `sta` gives the count for `stations`, `to` gives the rejected target
  for `target`, and `req` gives the setup errno for `not-sent`. In v1.6.4,
  `ping` is one post-switch ping (`ok`, `no`, or `n/a`), and the `budget`
  skip reports `left_ms` and `need_ms` for teardown.
- `chsw_link` fields `ping_gap_ms` and `ping_lost` show the longest interval
  without a ping reply and the unanswered/sent counts. `tcp0` and `tcp1`
  describe the projection TCP connection before and after the move as
  state/current retransmissions/backoff/ms since last received data/total
  retransmissions. State 1 is established. A dash marks unavailable data.

## AP test coverage

`tests/run.sh` runs unprivileged lifecycle and rule tests, then repeats shell/configuration tests with the stock ARM BusyBox. The stock 1.19.2 ash also runs the real `up`, live `status`, `down`, cleanup trap and child launch handoff through qemu-user. These lifecycle cases use host utilities and isolated network commands. Both bus calls must receive the service socket address. The gate checks the installed firewall rules, child identities, private configuration, restored link, missing startup markers, the adapter-absent mode reply and the low-memory refusal. A stand-in guard validates its arguments and exits 17, which the stock supervisor propagates after cleanup. The daemon suites exercise the real native guard on host and ARM with the host shell driving the AP script. The separate stock-rootfs run exercises the stock configuration and rule utilities. Slow beacons, NMS takeover, partial cleanup, stale journals, crash recovery and child exit-code injection run under the host shell. Missing private firmware or emulation tools give exit 77. Test overrides are `WAA_STOCK`, `QEMU_ARM` and `WAA_PROOT`. The host tests model NMS, hostapd and the packet filter. A real radio and phone are required for over-the-air validation.

Live status checks the supervisor PID and start time from the atomic readiness record without taking its session lock. A confirmed NMS owner or mode change releases the AP. During steady operation a transient missing reply gets a grace period. Admission still requires a positive idle reply. The standalone supervisor allows 30 readiness rounds (`WAA_AP_READY_ROUNDS` overrides it for tests) and sleeps 12 s between steady-state checks. In daemon mode the same shell keeps its lock and cleanup trap while a persistent native guard performs the steady-state checks. The daemon still requests full live status before advertising an endpoint. [Daemon lifecycle and guard checks](../daemon/README.md)

Once the AP is up and before `ready`, `up` changes the AP subnet's connected route to carry a 100 ms floor for the
retransmission timer (`ip route change <subnet>/24 dev wlan0 proto kernel scope link src <ap address> rto_min 100ms`,
fps-20261123 A2): a lost CMU-to-phone segment then waits about 100 ms instead of 200 ms and more. Not lower: the phone
dozes up to one beacon interval (about 102 ms). One row, `tcp_tune rto_min=ok` or `tcp_tune rto_min=failed rc=<n>`
(ignored, the start goes on). `down` has nothing to undo: the route leaves with the address. The car's `/bin/ip` is
`/sbin/ip.iproute2` (iproute2-ss120105), which is what `busybox timeout` runs (`tests/nopath.sh`); `tests/stock.py`
runs the recorded line through it under qemu, where it fails only at the netlink call, after parsing, and a keyword it
lacks fails while parsing. To lower the floor the car's rows would need to show the phone not dozing while streaming
(`ps=` near 0 on the `link` rows) with timeouts still left; to remove it, `to=` per minute not falling while
`retrans_segs` per minute rises.

## Measurement completeness (phase 8): masked evidence

On failure the AP worker records the BLM's mode values, the wlan0 interface type,
the hostapd state, and up to five kernel events. The kernel events contain a
numeric boot timestamp and a fixed radio event label. An unavailable BLM mode query records its exit code. Driver timeouts, a stuck transmit queue, warnings and firmware boot have distinct fixed labels. Unknown response text and kernel message arguments are omitted. On SAVE LOGS,
`wireless/hostapd.log` and `wireless/dhcp.log` contain recognized child event labels
and a count of unclassified lines. A line's arguments stay in RAM. Stock hostapd
runs without `-d` and normally prints nothing on success. `waa-dhcp` writes no
output. When a child log is empty, SAVE LOGS omits the file and records
`wireless_child_log=<name> status=silent` in `collection.txt`. If screening
removes all output from a nonempty log, the status is `filtered`. A missing
source has no file or status row. After a `waa-dhcp` failure the stock udhcpd
fallback writes to /dev/null, so `dhcp.log` is also `silent`; the daemon row
`ap dhcp_fallback` shows that case.

SAVE LOGS stops the AP without attempting a channel switch. The stock-shell
test reports `PHYSICAL not-judged stock: no scored section` for this path.
Calls to the stock shell and stock iproute2 use a 120 s liveness watchdog.
The hostapd and control-socket fixtures report the same startup state during refusals.
The fallback test waits at the production pre-DHCP check until the test
hostapd has requested stop. It checks the stop row, the mark cleanup, and
that DHCP was never launched.

The startup test checks the command list and journal for routine diagnostics.
Private kernel uptime advances by 800 ms for the flash operation. The
physical preflight score adds that wait to the real elapsed time and uses
a 2,500 ms ceiling. Separate 400 ms fixture steps exercise STATUS and route
logging.

See the [WAA test guide](../tests/README.md) for the verdict policy.
