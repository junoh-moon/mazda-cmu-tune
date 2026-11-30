# CMU wireless Android Auto AP

Run as root on stock NA 74.00.324A with the normal, non-wireless-CarPlay network stack. Keep `ap.sh` and `lib.sh` together. The input file has two lines, the broadcast SSID and an 8–63 byte printable ASCII passphrase. Give the file mode 0600. The receiver must listen on the requested TCP port at the AP address or the IPv4 wildcard address.

```sh
./ap.sh up 6 5288 < /path/to/private/credentials > /var/run/waa-ap-worker.log 2>&1 &
./ap.sh status
./ap.sh down
```

`up` is the foreground supervisor. Launch it once in the background before Bluetooth negotiation. It waits up to 60 s for stock startup markers, checks that NMS reports wlan0 disabled, and admits only an up, unaddressed, managed interface with a free subnet. Missing markers at the deadline or `WIFI_GetMode=(-9997, 0)` end preflight with one reason per invocation. Immediately before changing wlan0 it requires 150 MiB of MemFree + Buffers + Cached. It leaves an existing station, hotspot, DHCP daemon or WCP firewall to its owner. A repeat request for the same running configuration reports its current status. A different configuration requires `down` first.

The hostapd configuration comes in two forms. `plain` is the file every car session ran up to c69c81f. `tuned` adds `dtim_period=1` and OFDM-only rates (`supported_rates=60 90 120 180 240 360 480 540`, `basic_rates=60 120 240`) so that the car's acknowledgements reach a dozing phone sooner. It also adds `wmm_ac_be_txop_limit=94`: the WMM parameter element (always sent, `wmm_enabled=1`; the other three access classes keep hostapd 2.6's defaults) gives the phone a 3.008 ms transmit opportunity for best-effort traffic, its video uplink, instead of one frame per channel access. Only what the phone is told changes; the car's own queues (`tx_queue_*`) stay. The car's hostapd reads all four lines under qemu-user and refuses a bad value (`tests/hostapd_parse.py`). Longer bursts from the phone share the antenna with Bluetooth: the minute rows' `bt=` share and the `link` row show the effect, which only the car can. A start tries `tuned` first. If hostapd exits, or runs and never reports ENABLED within the readiness rounds, the same start stops it, restores the plain file byte for byte and starts again once. When the plain start then becomes ready, `ap-tuned-refused` is written to the daemon's state directory (`WAA_STATE`, default `/data_persist/waa`), and later starts use `plain` directly; delete the file to try `tuned` again. The rows `hostapd_config profile=tuned reason=first-choice`, `profile=plain reason=remembered`, `profile=plain reason=tuned-exited` or `reason=tuned-not-enabled state=…` and `remembered=plain|no` say which file is in force and why; the last `profile=` row before `ready` is the one in force. `beacon_int=50` is left out: it doubles the beacons that Bluetooth coexistence protects and no stock profile of this unit uses it. Both profiles leave U-APSD off.

A tuned start writes `ap-tuned-try` beside the refusal record after preflight. On the car, `dd conv=fsync` flushes the mark by committing the flash volume's transaction. The final ownership recheck follows that write so it sees any stock takeover during preflight or the flush. The mark covers the recheck, address and rules, and the tuned attempt through readiness. Removing the measurements shortens this window. A first-choice start that reaches ready unlinks its mark without a second flush. A power cut that loses the unlink can bring back `1` and cost one plain start. Every `ap-*` file in the state directory is a start record. INSTALL forgets them all.

The worker clears its own mark if its exit trap runs while tuned is still in force. `hostapd_config try=cleared reason=stopped` reports an orderly stop. `try=cleared reason=exit rc=<n>` reports any other handled exit. A stop during the flash write ends the start before wlan0 changes. A stop seen before hostapd launches prevents both children (`stopped before the radio start profile=<p>`). A stop seen after hostapd journals itself prevents DHCP (`stopped before the DHCP start profile=<p>`).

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

Routine starts use the requested channel. The worker rechecks the NMS mode, other networking daemons and the interface type before taking ownership. The former regulatory report and managed neighbour scan are absent from routine starts and their saved logs. Channel probing at an owner's stop has its own target-channel check.

The existing `starting radio at uptime` and `ready at uptime` rows give the startup timeline. All the uptime values are in seconds since Linux boot, with 10 ms resolution. `restore_up` is the first idle BLM reply accepted after the restore marker is visible. The time at the head of `starting radio` follows address and firewall setup, before the child launch. `hostapd_up` is the supervisor's timestamp just after forking hostapd. `enabled_up` is the first existing STATUS reply in which the worker sees ENABLED. It measures observation time. The `ready` timestamp follows publication of the shell's ready file. The `ready` row omits the BSSID and gateway IP. After a tuned-to-plain fallback the two child timings describe the plain attempt. A missing clock read appears as `-` in the new fields. No additional polling is used.

`pre_ms` and `start_ms` add up to worker entry through readiness. `mark_ms` is the tuned mark write time (`-` when absent). `tuned_mark` and `refused` record what existed when the worker chose its configuration. `txop_be` reports the advertised best-effort TXOP in 32 µs units. Both profiles report `low_ack=0` and `uapsd=0` and keep the stock hostapd 2.6 settings `ap_max_inactivity=300` and `skip_inactivity_poll=0`.

`status` exits zero when ready. Use its `bssid`, `ip` and `frequency_mhz` for the phone, and the same receiver port supplied to `up`. Readiness includes hostapd ENABLED, the requested operating channel, the assigned IPv4 address, an owned DHCP UDP socket and both required firewall accepts. The default private subnet is 192.168.53.0/24. The shell and daemon share `WAA_AP_IP` for the .1 gateway of a /24. The private request file records the address used for cleanup, with 192.168.53.1 assumed for older two-field records. The phone gets a lease in .100–.105. The DHCP configuration supplies a netmask and lease time. Channels 1, 6 and 11 are supported.

The worker releases its resources on stop, signal, loss of readiness, or a BLM owner change. `down` also recovers an interrupted worker from its private journal. It preserves pre-existing firewall rules. While hostapd still runs the AP, release first deauthenticates every station (`hostapd_cli deauthenticate ff:ff:ff:ff:ff:ff`), waits up to 4 s for `iw dev wlan0 station dump` to show none and then deletes any station left by address; only then are DHCP and hostapd stopped (hostapd gets 8 s). On the car hostapd 2.6 exited with the phone attached, and the later type change hung the Wi-Fi firmware. The rows `teardown` (stations before and after, times) and `teardown_kernel` (new kernel lines `failed to initiate cmd remove peer` and `Hardware recovery`) record each release; no row names the phone. If cleanup fails, resolve the logged cause and retry `down`. The worker reports child exit codes and the observed beacon, address, channel and DHCP facts on readiness failure. It captures available child output in `/var/run/waa-ap/{hostapd,dhcp}.log`. Stock hostapd can exit on a configuration error with an empty output file. Keep the worker outside the service manager's dependency and watchdog paths.

## Stock radio settings

The daemon starts the AP on channel 6. Both the tuned and plain hostapd configurations use the requested channel and omit the U-APSD advertisement. An old `WAA_AP_ARM` setting has no effect. The `ready` row reports the channel and `uapsd=0`. The ordinary tuned-to-plain recovery described above still applies.

## Channel switch probe

The question: can the AP move to another 2.4 GHz channel while the phone stays joined and the projection's connection survives (only such a switch would ever be used while driving)? Stock hostapd 2.6's `chan_switch` cannot do it on this unit: it sends upstream nl80211 command 102, which the TI-backported cfg80211 does not register. TI's own AP switch is command 103 (`NL80211_CMD_AP_CH_SWITCH`, TI ol_R5.SP8.01), handled down to firmware command 20; on completion mac80211 wakes the transmit queues it stopped when it took the request and sends `NL80211_CMD_CH_SWITCH_NOTIFY` (88), which hostapd 2.6 follows.

The firmware's AP switch is driven by the beacon (private studies deep-20261124/ch; two of them ran the stock firmware's own code under emulation, `ch/codex/fixture.c` with `run-fixture.sh` loading the image from the private rootfs, and `ch/opus/emu_csa*.py`). Command 20 only arms it. At every beacon update the firmware looks for element 37 (Channel Switch Announcement, `25 03 <mode> <channel> <count>`) in the beacon template; only when it is there does it write the command's count into it, count down once a beacon, retune after the last and raise the completion event (bit 17). Without the element it stays armed for good (100 beacons in the fixture), and so do the host's stopped queues: v1.6.4 sent the bare request and the car answered `req=0 event=0`. With it the fixture counted 5..1, retuned to channel 1 and raised the event. It expects the element to stay while it counts. TI's own hostapd writes the element first, sends 103, and rebuilds the beacon at the completion; the product does the same through the stock hostapd's control socket. No tracked test runs the firmware (that would need its image or its code in the repository); those fixtures are the evidence.

When: at an owner's stop (`daemon.stop` from `stop_waa.sh`: SAVE LOGS, TURN OFF, INSTALL, REMOVE), the daemon runs `ap.sh chsw` after it leaves its loop and before it ends the projection and calls `down` (`daemon/main.c`, `daemon/ap.c` `ap_chsw`, bounded at 9 s). So the session is normally still up, and the row says whether its TCP connection survived the move. `ap.sh chsw` runs lock-free beside the supervisor, hostapd and the guard, and does something only when all hold: the AP is ready and its stop not yet requested, `daemon.stop` exists, hostapd is ours, the try of this CMU start is not spent (the mark `chsw.done` is on the RAM disk), exactly one station is listed, hostapd says ENABLED, the target channel is not disabled (`iw phy`). Otherwise there is no row, as before, except `chsw_probe n/a why=no-station` (no phone) and `why=stations sta=<n>` (more than one). Never at a fault, at a shutdown's SIGTERM (no `daemon.stop`) or at the daemon's own releases. After preflight the probe rechecks `ready` and `stop`. If release has begun, it returns silently and preserves the try. Before anything changes the try is spent and the guard is told: `chsw.freq` holds the target, and the guard takes that frequency as hostapd's too (`daemon/guard.c`), so a legitimate switch does not release the AP.

What: from 6 (or 11) to 1, from 1 to 6. `waa-daemon --ch-switch-probe wlan0 FREQ COUNT CONTROL PEER ADDR:PORT` (`daemon/chsw.c`):

1. resolves `nl80211` and its `mlme` group and joins it; without them nothing changes and nothing is sent;
2. reads hostapd's `ieee80211n`, then pings the phone for 0.5 s (every 20 ms, until the end);
3. `SET vendor_elements 250300<ch><count>` and `UPDATE_BEACON` on hostapd's control socket (mode 0: the phone may keep transmitting). Stock hostapd 2.6 copies `vendor_elements`, any element ID, to the end of the beacon tail and to the probe responses' extra elements, not to association responses, and a runtime `SET` takes effect at `UPDATE_BEACON` (`tests/hostapd_csa.py`, the car's hostapd under qemu with `tests/nl80211_standin.c` standing for the kernel). Both answers must be `OK`; else the element goes out again, the beacon is rebuilt, and no request is sent;
4. at once command 103 (interface, target, HT20, the same count, no block flags). The completion deadline starts when the send returns (the kernel flushes TX, up to 0.5 s, and sends the firmware command inside it): 0.5 s + (count+2) beacon intervals + 1 s, 2.2 s at count 5;
5. on command 88 for wlan0: waits (≤ 0.5 s) until hostapd has taken it too (its STATUS names the new frequency; hostapd 2.6 sets channel, frequency and `ieee80211n` from the event, HT20 meaning 1), takes the element out (`SET vendor_elements`), sets `ieee80211n` back when the event changed it, and `UPDATE_BEACON` (the beacon is rebuilt with the new DS and HT channel); then 2 s more of pings. The element is never taken out between the request and the completion;
6. a refusal (an errno answer, EBUSY included) takes the element out at once: the firmware never got the request, and the element left in would announce a switch that never comes. Without a completion in time nothing more is sent: no retry, the element stays.

The count is max(5, 2 × DTIM + 1): 5 with the tuned file (DTIM 1) and with the plain one (hostapd's DTIM 2), so a dozing phone sees at least one DTIM beacon with the announcement. The shell budgets 8.5 s of the daemon's 9 s deadline. The preflight may take up to 1.5 s before the sender starts. The sender gets 6 s with a further second reserved for the stock timeout watcher. The optional station table read after it requires 3 s still available. In the normal case the probe takes about 3.5 s (0.5 s before the request, about 0.6 s to completion, 2 s after it). `tests/teardown.py` checks that the daemon's 9 s for it and the rest of its stop still fit `stop_waa.sh`'s 120 s.

The rows (numbers only; nothing that names the phone or the network):

```
chsw_probe set=1 update=1 req=0 req_ms=40 event=1 event_ms=620 from=2437 to=2412 count=5 event_freq=2412 clear=1 ht=1 hostapd_freq=2412 sta_before=1 sta_after=1 inactive_ms=40 signal=-45 sta_events=0/0 ms=3480
chsw_link ping_gap_ms=180 ping_lost=0/131 tcp0=1/0/0/12/0 tcp1=1/0/0/40/0
```

- `set`, `update`: hostapd's answers to the element and the beacon update: `1` OK, `0` something else, `-1` none within 0.4 s, `-2` not asked.
- `req`: the kernel's answer to command 103: 0 accepted, an errno otherwise (95 EOPNOTSUPP: no handler or not an AP; 22 EINVAL: an attribute or the channel; 16 EBUSY: a switch already pending; 1 EPERM: not root), -1 no answer or not sent. `req_ms`: how long the send itself took (the kernel's flush and firmware command run in it; -1 not sent).
- `event`, `event_ms`, `event_freq`: whether the completion came (`1`: command 88 for wlan0 naming the target; `2`: only one naming another frequency or none, `0`: none within the deadline), its time from the request, the frequency it named.
- `clear`: the element out again (`1` both answers OK, `0` not, `-2` not tried: no completion). `ht`: hostapd's `ieee80211n` after the event: `1` as at the start, `2` set back, `0` could not be set back, `-1` unknown (no completion).
- `hostapd_freq`: hostapd's frequency at the end (0 unknown). `sta_before`, `sta_after`, `inactive_ms`, `signal`: stations listed before and after, and for the first one the time since it was last heard and its signal (`n/a` when the shell had less than 3 s left). A listed station is no proof of a joined phone; a small `inactive_ms` after the switch is. `sta_events`: hostapd's `AP-STA-DISCONNECTED`/`AP-STA-CONNECTED` events during the probe (`-` none could be attached). `ms`: the probe's time.
- `ping_gap_ms`, `ping_lost`: the pings to the phone every 20 ms from 0.5 s before the request to 2 s after the completion (to the deadline without one): the longest time without an answer, and unanswered of sent (`-` no address or no raw socket).
- `tcp0`, `tcp1`: the projection's connection (the receiver's address and port, from the kernel's inet_diag) before and after: `state/retransmits/backoff/ms since the last data received/total retransmissions` (state 1 is established); `-` no such connection (no projection).

How to read it:

- `event=1 clear=1 sta_after=1` with a small `inactive_ms`, `sta_events=0/0`, a `ping_gap_ms` well under a second and `tcp1` still `1/…`: a switch without a drop is possible on this unit, with the projection alive. The gap is what the phone saw.
- `event=1` with `sta_events=1/…`, unanswered pings to the end, or `tcp1=-`: the radio moved but the phone did not follow (it may not honour the announcement, or missed it while dozing). A switch drops the phone.
- `req=0 event=0`: accepted with the element in the beacon, never completed. The transmit queues stay stopped until the next CMU start (neither mac80211 nor TI's driver clears a pending AP switch when the role stops); the stop that follows ends the AP anyway. The `teardown` rows show whether the release still worked. `req_ms` near 2500 points at the firmware command timing out.
- `set=0`/`update=0` (or `-1`): hostapd refused the element: nothing was sent, the beacon is as it was.
- `req=95`, `22`, `16` or another errno: the kernel refused; the element was taken out at once.
- `chsw_probe n/a why=…`: no answer this time (`no-station`, `stations sta=<n>`, `no-sender`, `status` (hostapd not ENABLED or unreadable), `target to=<MHz>` (the target disabled or the phy unreadable), `slow` (preflight exceeded 1.5 s, so the sender never ran), `mark`, `guard` (the frequency file), `timeout` (the sender killed at 6 s; its line is lost), `sender` (a build without the mode), `output`, `not-sent req=<errno>` (no nl80211 family or `mlme` group: nothing changed)). The try is spent from `mark` on; before that a later stop of the same CMU start tries again.

What one SAVE LOGS cannot tell: how long the phone was deaf on air (no monitor), whether the probe responses' copy of the element (hostapd's count, not the firmware's) confused the phone, and anything about a switch while driving; the stop that follows ends the AP seconds later, so a session that survived the move is not watched for long.

`tests/run.sh` runs unprivileged lifecycle and rule tests, then repeats shell/configuration tests with the stock ARM BusyBox. The stock 1.19.2 ash also runs the real `up`, live `status`, `down`, cleanup trap and child-journaling shell through qemu-user. These lifecycle cases use host utilities and isolated network commands. Both bus calls must receive the service socket address. The gate checks the installed firewall rules, child identities, private configuration, restored link, missing startup markers, the adapter-absent mode reply and the low-memory refusal. A stand-in guard validates its arguments and exits 17, which the stock supervisor propagates after cleanup. The daemon suites exercise the real native guard on host and ARM with the host shell driving the AP script. The separate stock-rootfs run exercises the stock configuration and rule utilities. Slow beacons, NMS takeover, partial cleanup, stale journals, crash recovery and child exit-code injection run under the host shell. Missing private firmware or emulation tools give exit 77. Test overrides are `WAA_STOCK`, `QEMU_ARM` and `WAA_PROOT`. The host tests model NMS, hostapd and the packet filter. A real radio and phone are required for over-the-air validation.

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

All failure-path
evidence that echoes a command's output (`oneline`) or kernel lines (`start_evidence`)
masks MAC addresses and IPv4 addresses before `log()` forwards them to `daemon.log`.

The channel-switch tests drive kernel uptime at the regulatory lookup.
At 1,500 ms the sender runs. At 1,510 ms the shell reports `why=slow`
and preserves the attempt. The guard-release fixture waits for the supervisor
to withdraw `ready` before the lookup returns. The stock-shell test runs the
car's six-second BusyBox timeout against a blocked sender and checks its timeout row.
The hostapd and control-socket fixtures report the same startup state during refusals.

The startup test checks the command list and journal for routine diagnostics.
The worker reads private kernel uptime in 10 ms ticks. The flash operation
advances it by 800 ms. Preflight waits plus shell and reaped-child CPU must
finish below 2,500 ms. A separate qualified measurement adds the physical
elapsed time to the simulated flash wait and uses the same ceiling. STATUS and
route setup each advance it by 400 ms between their own journal timestamps.
The blocked SAVE LOGS run charges 1,500 ms through the regulatory lookup,
then six seconds when stock BusyBox returns from killing the blocked sender.
The controller's own sleeps advance the same clock. The stock kill must also
take at least six real seconds. The end-to-end measurement adds the unelapsed
1,500 ms of preflight to the helper's real elapsed time. The real kill is
already in that elapsed time. The adjusted time must stay below the daemon's
9 s cutoff on a qualified attempt. Both AP tests qualify inside the measured
interval using its driven waits and shell and reaped-child CPU. See the
[WAA test guide](../tests/README.md) for the shared and reserved worker modes.
The timeout row must
fall in [7,000, 9,000) ms and helper exit in [6,000, 9,000) ms.
