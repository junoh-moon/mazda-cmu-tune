# Wireless AA session daemon

`waa-daemon` is the root, foreground session coordinator for NA 74.00.324A. A single poll loop services the phone. A short-lived startup child checks Wi-Fi startup, fences any orphan arm and recovers the AP journal before new admission. Launch it as an independent background job. Stock boot, BDS, NMS and jciAAPA must have no dependency on its readiness or exit status. Use a single launcher with no automatic respawn on exit.

At coordinator startup a separate `--receiver-pin` worker requests core 1 and verifies the
two stock receiver libraries. It publishes the complete result in root-private tmpfs and
sleeps holding read leases. A write request releases the leases by terminating the worker.
The coordinator's existing poll loop reaps its exit, and coordinator death releases the
worker and leases. If the verifier cannot finish or its proof is unavailable, the first
jciAAPA hook hashes the libraries itself. A successful fallback keeps wireless enabled and
preserves the wired stream configuration. The coordinator writes the durable pin-failure
latch when it observes a failed receiver pin. [Receiver activation](../shim/README.md)

The installer generates `/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml` from the pinned stock XML. It adds serial service 16 for wireless Android Auto and sets hands-free feature bit 9, “eSCO S4 settings supported” (`0x0000006F` → `0x0000026F`). Bluetooth voice shares the antenna with projection Wi-Fi during wireless AA. The bit invites the phone to request a more robust voice link. With wireless off, the IMU configuration in `bt/` adds only service 15 and keeps the stock hands-free word.

INSTALL regenerates the wireless copy and its SHA-256 from stock on every upgrade, including an upgrade from the call-trace test build. The stock HCI trace switch stays off. REMOVE restores the stock BDS arguments for the next boot. During wireless projection the daemon can write the independent `call_link` measurement with stock HCI tracing off. The service ID and UUIDs are defined in [service.h](service.h).

In the November 28 test call (boot 83), the controller reported HCI/LMP 6 and support for EV3, EV4, EV5 and 2/3 Mb/s EDR eSCO. The car sent `AT+BRSF=623`. The phone requested eSCO and the stock stack accepted on the first request with a 12 ms maximum latency, retransmission effort 2 and packet mask `0x038d`. Audio stayed connected for 135 s. The stock trace omits the synchronous completion event, so the negotiated retransmission window is unknown. A listening comparison is still needed to establish whether speech breaks up less often.

In the S77 stock-stack replay, the two words produced `AT+BRSF=111` and `AT+BRSF=623` with codec negotiation and hands-free indicators disabled in both. In S80, both words produced the same local accept command on a capable controller. After a simulated S4 refusal the stock stack accepted a fresh lower-setting request from the peer.

## Boot listener

The daemon follows shim control contract v3.7: it uses `listen` (v3.2), the activation fields through v3.5 and the v3.6 stream selection. Once it has observed `ready=1` in a generation, it issues `listen <WAA_AP_IP> 5288` as soon as its AP worker has the configured IPv4 address on wlan0 and admission memory is available. The address may precede DHCP, the AP ready file or the BLM. IPv4 route notifications maintain the address after a helper reads it at startup and after event loss. The helper keeps the coordinator responsive if firmware testmode holds the kernel's RTNL lock. The same nonblocking route watch forwards wlan0 carrier-up notifications to the AP worker during its initial carrier wait. AP diagnostics and shim publications also wake the coordinator. A phone that dials during a late boot can receive the usual hold while the receiver answers.

Each generation gets one successful listen. A refusal for `update-info[-code]`, `no-aap-session`, either missing registration, `blm-init`, or a pending pin allows another attempt once eligible. An address change, readiness transition or fresh dial can trigger a retry. A held dial also gets periodic retries. The generation budget is three attempts.

A `worker-busy` reply means the worker never picked up the request. The daemon refunds that attempt. An eligible held dial can continue retrying a withdrawn request after the fast window. A command awaiting a reply stays pending. Low memory defers a write. A failed pin follows the persistent disable policy. Retirement, overflow, bad arguments, an unrecognized reply or exhausted attempts close listener admission for that generation.

An arm requires a confirmed listen for this generation and endpoint. This avoids using the first phone dial to start a cold receiver IPC. Releasing and relaunching the AP with the same address retains the confirmation. The shim checks its cached endpoint and the kernel LISTEN table on each arm. It can recreate a vanished listener through receiver IPC and returns the same `arm-ok` on either success path. Only a receiver accept confirms the phone reached its accept loop.

## From dial to session end

1. On startup the daemon locks its private directory, loads the breaker, fences a surviving arm on same-boot restart, and runs AP `down` to recover the journal; at a cold boot, when the AP's private run directory (`/var/run/waa-ap`, on the RAM disk) does not exist, nothing of ours can be left and it writes `ap_down skipped=no-run-dir` instead. BCA monitoring can accept and hold a dial during the startup trial writes and recovery. It checks for the oldest BDS process running the specified private XML. It records PID and proc stat start ticks before launching AP `up`.
2. On the HMI bus the daemon accepts service 16 signals from BCA's unique owner and queries service 16 while idle. A connected status (3) opens the numeric Unix98 slave in raw nonblocking mode. Repeated status reports for the live PTY keep the same attempt. A hangup or matching disconnect (6) retires the link. A later query may report a new link on exactly the same path.
3. After boot listener confirmation, dial admission requires the AP readiness marker and the shim's current `ready=1`. The daemon accepts a complete proof from its current AP supervisor up to 1 s old. The private, atomically published proof identifies hostapd and DHCP by PID and start ticks. The daemon checks that those processes are still live, reads the wlan0 MAC and carrier from sysfs, and drains up to 64 queued datagrams from its existing IPv4 address watch and falls back to live status if the queue is still busy or reports a loss. These checks launch no helper. A mismatched, unreadable, expired or absent proof takes the live `ap.sh status` path. The `ap_ready` row gives `source=worker` with `proof_age_ms`, or `source=status proof_age_ms=-1`. The daemon then writes one FIFO command, `arm bca:<btDeviceId> 192.168.53.1 5288`. It requires the same shim process generation, the next command sequence, `arm-ok`, an armed listener for the expected serial and an unchanged end counter. Before StartRequest the daemon still checks the marker, shim and BDS identity. A reused proof also requires the same AP supervisor generation and repeats the native checks immediately before StartRequest. If they fail or the arm's facts are more than 1 s old, including time before the arm used them, the daemon uses live status and compares BSSID, IP and frequency to the facts used at arm. A BLM switch to station mode or a DHCP socket closure at publication can leave process identities unchanged, and master has the same exposure immediately after its status call, whose oldest readings can be 2–3 s old. The proof is at most 1 s old, the daemon rechecks process identity, wlan0 and IPv4 at arm and immediately before StartRequest, and both paths rely on the native guard after the offer, so another stock status query would bring back the helper launch this path removes.
4. If admission is blocked, the daemon writes one empty WifiPingResponse (`00 00 00 09`) on that dial. A prompt admission can send StartRequest directly. PTY flow control, BDS observation lag and radio delivery consume part of the phone’s first-frame budget. A handset trace measures dispatch.
5. During ordinary readiness waits the daemon services the same PTY. A complete hold disarms the first-frame deadline and starts no handshake or breaker timer. On admission, supplying the verified AP to WPP completes the pending first offer exactly once. A wired session makes this dial ineligible even after the cable session ends. A boot stop releases the AP and leaves BCA monitoring up to hold any further dials. A user-ended wireless session leaves the existing PTY quiet. A fresh RFCOMM dial, including one reusing the same PTY name, gets its own decision.
6. Only a completely written StartRequest reaches OFFERED. Silence after that request, a negative phone status, a PTY drop after phone data or a pre-active receiver failure can count. A peer that merely probes and closes is exempt. The daemon counts consecutive offered failures for the logs (the count saturates at three); no number of them stops offers (owner 2026-12-05). Each new session still needs a new dial from the phone. Local readiness failures never increment that counter. Lapse summaries include suppressed attempts. The shim uses the same refusal, `arm-refused:pin`, for both pin states. The daemon reads `pin` from the snapshot. Pending verification holds the dial. A failed verification latches the boot stop `pin-failed`. In contract v3.5, observing stock session activation (`activated=1`) on the owned CONNECTED attempt clears the consecutive failure count. A new kernel boot starts a fresh count. If the snapshot omits `activated`, the daemon uses receiver CONNECTED for this decision.
7. Receiver `starting` means TCP was accepted. Receiver `active` means CONNECTED, after TLS and discovery.
8. Before sending a single fallback pairing result, the daemon queries Handsfree for the offered device, then rereads the same live attempt. It requires `btstart=1`, `pairreq=0` and `activated=0` within the activation window. Once the daemon observes a stock pairing request, stock owns the answer.
9. A receiver end retires the offer. The daemon drains the original PTY during cleanup. After a failed handoff, an already-held replacement dial from the same device can receive an offer once retirement and admission checks complete. A wired exit or cleanup confirmation supplies no new user intent. The daemon leaves `wpp_hu_restart_offer()` unused because it has no CMU user-action input. Each new RFCOMM connection gets a fresh handshake when admission succeeds.

While a wireless session the daemon owns is active, it applies part of Mazda's own Android Auto policy early. The stock BCA applies that policy itself (`bca_disconnectProfileForAndroidAuto`) only when the phone sends its AA pairing request. A bonded phone skips that request at the start of the session, but every session longer than 122 s in the car logs had it at +121.5 to +125.6 s (43 of 43). The daemon asks BCA (`DisconnectRequest`, no reply awaited, row `bca_drop service= device= sent=`) to disconnect the AA phone's phone book (4) and messages (6) when AA becomes active and on each new connection of them during the session. It disconnects music (2) only when the phone's player is quiet (A2DP idle drop; `private/research/data-survey-20261220/mazda-bt/AIDLE-PLAN.md`). The player state is the stock jciBTMUSIC's `StreamingPlayerStatus(u player, u reason)` broadcast on the HMI bus (`com.jci.btmusic`, `/com/jci/btmusic`; 1 stopped, 2 playing, 3 paused). The daemon takes it only from the owner of that name and caches it per music connection. A disconnect of 2 brings no status, so the value is cleared at a disconnect, at a new connection and when the bus is lost. Each change is one `btmusic player=<n>` row. Music goes (`a2dp_idle decision=drop at_ms=<since activation> quiet_ms=`) when all of these hold:
- the drop comes within 100 s of the music connection (or of the activation if that connection was already up then);
- music is connected to the AA phone, and a status has come since that connection and is not 2;
- 10 s have passed since the status last changed and since the connection (a paused phone keeps A2DP open about 3 s);
- since that connection there has been no status 2 and no AA music: no new AAC Start in the preload's `start_ms` and no rising media bytes (`aac_bytes`/`pcm_bytes`) in its state, so AA music already flowing across the connection keeps it as well.

A status 2 or AA music closes the window for that connection. A connection that ends its window with the AA phone's music still connected writes one `a2dp_idle decision=keep why=played|aa-media|window|no-status at_ms=` row. A new music connection during the session (for example after the car is powered off and on while AA stays connected) opens its own 100 s window and its own player-status and AA-music baselines. The daemon sends at most one request per music connection and never retries; there is no session-wide drop count. If music is still connected 3 s after a sent request, it writes `a2dp_idle result=no-change`. In every case where nothing is sent (no status, playing, a refused request, `WAA_A2DP_IDLE=0`), the stock 121 s path stays as it was. Once music is gone, that path finds nothing to disconnect and answers the phone at once (`voice service is already connected to AndroidAuto`, as on its own second pass). Hands-free (1) and AA Wireless (16) are never touched. Nothing is sent for another phone's services, a wired session or outside the session.

The adapter assumes one FIFO writer, an atomic state-file rename, a per-process opaque `gen`, and a stable `bca:<id>` within the connection. It requires the named fields, accepts extra keys and reordered fields, and retires stale ownership on a generation change. The shim's `ready` is required for arm admission. The daemon also requires a healthy generation and its confirmed listener. The snapshot includes `why`, `retired`, `overflow` and `drain`. Admission logs the shim's first failing predicate. An existing wireless attempt reports `busy`. Other temporary conditions include `teardown`, `cleanup-unconfirmed`, missing devmgr or CDRP registration, and `held-events`. Wired ownership extends through the terminal status or the shim's 10 s fallback after DISCONNECTED. A dial blocked by wired ownership stays quiet after its hold even when the wired session finishes.

A refused arm preserves the last successful serial and end result. The receiver may have opened the requested listener before replying `arm-refused:usb-attach` or `arm-refused:wired-session`. Either reply ends admission on that dial. The phone gets a hold if needed and receives no endpoint or credentials. An abandoned command that later receives a refusal gives the daemon no claim on the retained serial.

`overflow=1` disables wireless for the lifetime of that shim generation. The daemon releases the current offer without charging a failure, and applies the single-hold policy on new dials. Its normal idle AP policy continues. The overflow bit belongs to the shim, so a daemon restart on the same boot reads the current generation's decision.

An acknowledged `end` may leave both a TCP listener and outstanding receiver cleanup. A later arm still needs `ready=1`. [Shim control contract](../shim/CONTROL.md)

## Daemon loop timers

Shim publications, bus traffic, PTY I/O, address changes and worker diagnostics can wake the loop before a deadline. Times below use the daemon’s monotonic clock except for the phone’s own first-frame timer. Ending an attempt clears its deadlines.

| Owner | Start event | Length or cadence | What fires | What cancels or replaces it |
| --- | --- | --- | --- | --- |
| Coordinator health | Enter loop | Immediate, then every 5 s | Check stop marker, BDS identity, worker, shim watch/FIFO, address-watch recovery and offered-session memory | Daemon exit |
| BDS discovery | Enter loop without a recorded BDS identity | 60 s, checked on health ticks | Exit if the configured BDS is still missing | Identity found or offers stopped |
| HMI connection | First eligible open fails or live bus disconnects | 1 s, then 5 s after subsequent failed opens | Retry opening the bus | Connection succeeds or the 12th consecutive open fails |
| BCA idle queries | Bus registration or owner change | Immediate when idle, then every 5 s while idle | Resolve the owner and sample Handsfree once on acquiring it. Query service 16 to recover missed dials | Leave idle or lose the bus |
| Coordinator poll | Startup recovery, waiting for an unreleased AP, AP log EOF while the supervisor is still exiting, or negotiating/retiring without a shim watch | 180 ms maximum wait under those conditions | Recheck admission, recovery, supervisor exit or shim state | Condition clears, an event arrives or an earlier deadline fires |
| AP supervisor | Launch worker | 180 s for ready | On observing expiry without readiness, enter AP cleanup | AP ready, worker exit or stop |
| AP admission | Insufficient launch memory or missing boot markers for retry | 5 s | Recheck launch eligibility | Successful launch or loss of eligibility |
| Stock radio ownership | First eligible health tick of a dial after a stock-owner refusal | Every 5 s for 60 s (up to 12 probes), then at expiry and at most every 30 s | Probe NMS. Log `window_expired` at the first post-window probe. An idle reply allows AP retry admission | Idle reply ends probes. Ineligible dials skip probes. A fresh eligible dial gets a new window |
| AP evidence | First observed ready marker | 120 s | If no service-16 dial occurred, keep the stock archives and write `no_dial_archives`. An idle AP with a pending readiness timestamp also gets a full `no-dial` snapshot | A dial cancels this check. A budget-refused journal row retries every 5 s. The archive look and capture run once |
| Boot listener | Previous request sent, then transient refusal and eligible retry | 1 s for a recovery edge or fresh dial, 5 s for ordinary held retries. A held dial’s fast window lasts 45 s from its first eligible retry | Retry listen within the three-attempt generation budget | Confirmation, blocked generation or loss of eligibility. Dial end clears its fast window |
| Boot listener, withdrawn request | Previous request sent, then `worker-busy` | 5 s even on an edge, then 15 s between retries on a long-held dial | Retry the refunded request | Reply changes the retry policy, admission closes or dial ends |
| Listener or owned end acknowledgement | Listener request recorded or owned `end` sent | 8 s, checked on observation | Warn once and continue waiting for the late reply | Reply reconciled or ownership ends |
| Startup recovery child | Previous arm still in `arming` | 16 s | Fail recovery if the arm still has not settled | Arm settles, generation changes or retires, drain stalls, FIFO reader disappears or coordinator exits |
| Startup recovery child | Child sends `end` for the previous attempt | 20 s | Fail recovery if the terminal `end` acknowledgement is still missing | Acknowledgement, generation change or retirement, stalled drain, loss of FIFO reader or coordinator exit |
| Phone (Gearhead 17.9) | RFCOMM connects | 12 s | Phone restarts setup if still waiting for its first frame | Dispatch of a complete known frame |
| Daemon hold | BCA observes dial | Immediate on known block, otherwise at 1 s if admission is unresolved | Write one empty WPP PingResponse (type 9) on the PTY. A listener acknowledgement can precede the radio-ready checkpoint, so a dial during that checkpoint can receive the hold before StartRequest. | First frame written, StartRequest underway or link closed |
| Daemon first-frame write | BCA observes dial | 11 s for a signal, 6 s for a query | Expire an unheld StartRequest write or close a hold-only redial still awaiting its hold | Complete hold or StartRequest, or hangup |
| Arm admission | Arm command sent | 8 s | Defer admission on a missing or late acknowledgement | Timely valid reply or attempt ends |
| Arm retry | Transient admission failure or low arm memory | 5 s | Retry when the dial, AP and ownership allow admission | Admission succeeds or dial becomes ineligible |
| WPP silence | Complete StartRequest write | 9 s | Finish a silent, unaccepted offer | A complete inbound frame or observed TCP acceptance |
| TCP accept | Complete StartRequest write | 68 s from offer | Finish with `tcp-timeout` | First complete credential response, first successful ConnectStatus, or observed TCP acceptance |
| TCP accept after credentials | First complete credential response before successful ConnectStatus | 80 s **from offer** | Finish with `tcp-timeout` | First successful ConnectStatus or observed TCP acceptance |
| TCP accept after join | First successful ConnectStatus | 40 s **from that status** | Finish with `tcp-timeout` | Observing `starting` or CONNECTED. Duplicate statuses leave the deadline in place |
| Activation fallback | Observe owned CONNECTED | First check on the BLM's owned StartBtConnection (`btstart=1`), at the latest at +2 s, then 1 s after each query returns while prerequisites are missing. No grace for the phone's own pairing request: a bonded phone at GAL >= 1.6 skips it at the start (every session of every car log; it comes at about +121 s instead, see the A2DP idle drop); a request the phone sends is answered by the BLM itself, and one seen before the check owns the answer | Query Handsfree, reread shim, send once if qualified | Pairing request observed, activation, wired ownership, teardown, send decision or attempt end |
| Earlier fallback check | First owned start with Handsfree qualified or not yet asked, or newly qualifying Handsfree signal with start already seen | Immediately for start. For a signal, immediately if the last query began at least 200 ms ago, otherwise when those 200 ms elapse. If that would reach or pass the cutoff, allow one immediate signal check per attempt | Advance the existing fallback check | Same cancellation as the fallback check |
| Activation cutoff | Same CONNECTED observation | 15 s; if the BLM's StartBtConnection (`btstart=1`) has not been seen by then, moved once to 30 s (row `activation_extend reason=no-btstart`): the stock libdbus 1.6.4 reply race can hold the BLM about 25 s before that start, and a wired session just starts late | Retire and charge an offer still awaiting activation, including one that sent a fallback | Observed activation or attempt ends |
| AP worker cleanup | Journal cleanup child exits | 500 ms; while the supervisor still holds its session lock (its teardown outlasted `down`'s 32 s wait) up to 16 s more (`AP_CLEANUP_WAIT_MS`, row `ap_cleanup_wait ms=<waited> exited=<0\|1>`), then `down` again | Retire the supervisor's group and `down` again if it still lives: `down` 37 s + its retirement 0.5 s + the worker's 0.5 s + 16 s + 0.5 s + the retirement 0.5 s + `down` 37 s + its retirement 0.5 s = 92.5 s, within `stop_waa.sh`'s 100 s stop entry; with 14 s for offer retirement, 106.5 s of its 120 s for the daemon | Supervisor exit |
| A2DP idle drop | Observe owned CONNECTED, or a music connection or player status during it | 10 s after the latest status change or connection, at most until 100 s after that connection (or after CONNECTED if already connected); 3 s after a sent request | Disconnect music (2) once if the player is quiet; write `a2dp_idle result=no-change` if it stayed | Status 2 or AA music of that connection, one drop for it, `WAA_A2DP_IDLE=0` or session end |
| Session resources | Wired ownership begins or wireless activation is observed | Every 60 s | Sample that transport and sync the decision log | Transport ends |
| Stall sampling | A wireless second's inet_diag answer shows no data from the phone for 300 ms or more, or a retransmission timeout running | Every 100 ms, `driver_state` every 500 ms (at most 20 reads), at most 15 s | Look up the receiver connection again; read the firmware's power-save and queue state | Data again, the connection gone, the session's end or the 15 s cap (then none until data flows) |
| Power-save map | Wireless activation | On existing wakes, at least 500 ms apart (`PS_TICK_MS`) | Read `driver_state` and the `wl12xx` line of `/proc/interrupts` for the link row's `ps2=` | The session's end |
| Chip statistics | Wireless activation (baseline), each minute row, a stall's start and end | Successful snapshots are reused for up to 1,050 ms; at most 10 successful fresh snapshots from stalls per minute; wholly unreadable attempts are uncounted | Read `fw-statistics/isr_pci_pm`, `rx_fcs_err`, `event_tx_stuck`, `retry_count`, `excessive_retries` for `wlfw` and the stall's `fx=` | The session's end |
| Voice link (`call_link`) | Wireless activation | On the wireless second | One read of 32 bytes of the Bluetooth stack's memory; one more 2-byte read for a connected link and another only for eSCO. Also scans the seven ACL entries' state and single-link role/mode. Once per stack process: its `maps`, and a helper process that hashes the stack library | The session's end; for good after one `n/a` row for that stack process |
| BT Sniff control (`btsniff.c`) | Wireless activation | On the wireless second | Uses the ACL scan and stock BCA/BTHF state; at most one guarded BDS `SendCommand` (27, 12, 1) per Active hold and one release (0) after a hazard; up to three request attempts per session | Automatic per session; timeout is `sent=unknown` and never resent; all commands rechecked after the service bus opens |
| AP readiness checkpoint | First observation of this worker's ready marker | Immediately, before dial-time AP status | Sync the readiness timestamp and current dial number to the daemon journal | Once per worker |
| Live snapshot | Wireless projection activates | First at +60 s, then 60 s after the previous snapshot | Compare current evidence and publish changes | Session end stops live checks |
| Deferred snapshot | First deferred probe or pre-admission end | 30 s, while idle | Publish the latest deferred event. If a dial is underway, its activation starts the regular live cadence | Any intervening full snapshot consumes the deferred event |
| Lapse summaries | Previous lapse row | 30 s minimum | Report accumulated lapses on the next eligible lapse | Daemon exit |
| Shutdown | Leave loop with an owned arm retiring or a listener request pending | Up to 14 s for retirement, then up to 8 s for a pending listener | Report incomplete cleanup if still outstanding | Retirement completes or listener reconciles, loses its FIFO or changes generation |

Synchronous calls can consume part of these intervals. Each AP `status` call of a dial writes `ap_cmd action=status ms=<duration> rc=<exit>` (a handful a session); other AP commands write that row only when they fail or take over a second. Bus authentication allows 2 s and each explicit bus method call allows 500 ms. Live AP `status` allows 5 s at a dial (10 s for the AP guard's first look) and journal-aware `down` allows 37 s per invocation (`ap.sh down` waits 32 s for the supervisor's teardown). [AP supervisor](../ap/README.md)

## Guard behavior

The AP shell holds its session lock and waits for the daemon executable in `--ap-guard` mode. The guard keeps its service-bus connection, sends hostapd a STATUS datagram, checks the DHCP socket inode and interface addresses, and compares a 64 KiB-capped filter-table snapshot with counters masked. The shell checks the exact firewall rules at startup and at each live admission check. The guard logs changes in `num_sta[0]` as `ap stations=N`.

- Idle AP samples are 16 s apart. A volatile `session` file exists from the completed StartRequest write through offer cleanup. An inotify event lets the guard switch immediately to 4 s sampling during this interval, or wake for a stop request. Steady supervision forks no children.
- On an orderly AP stop, the guard checks for loss of the daemon’s pipe reader. This check can delay radio release by up to 300 ms. `ap.sh down` polls the session lock at 1 s intervals, so crossing a poll boundary can delay the command’s return by up to one additional second.
- A definite ownership, mode, radio, address, DHCP or filter mismatch releases immediately. The ninth consecutive unknown NMS sample or third consecutive unknown sample for an individual radio, DHCP, address or filter check releases. A valid sample resets that check's streak. A fresh datagram return address after a missed reply prevents stale answers from satisfying the next sample. Startup also requires positive AP facts.
- The native DHCP child (`--ap-dhcp`, comm `waa-dhcp` so the `task` and `memory` rows name its cost) is watched the same way: its lifetime FIFO hanging up, or its UDP socket definitely gone, starts the stock fallback at once, and one unreadable socket sample costs nothing — the third consecutive one starts the fallback, like the stock-mode streak. The fallback request names its cause in one word (`fallback hup` for the FIFO, `fallback socket` for the socket, `fallback unknown` for the streak), and the worker's row carries it as `why=`. The worker's `dhcp exited status=` row tells the refusal steps apart; the child exits `64` for a wrong invocation, `65` when the private run directory is not RAM-backed, `66` when `dhcp.life` is not the lifetime FIFO, `67` when wlan0 does not carry the AP address, `68` when UDP 67 cannot be bound on wlan0, `69` when a receive fails, and `70` when a reply send or the lease checkpoint fails. The status is waited for only once the child is dead or a zombie, bounded to about 1 s: when its identity is unreadable while it still lives (a damaged `dhcp.child`, a failed /proc read), `stop_child` killed nothing, so waiting would block the worker for good — the `dhcp exit unconfirmed` row says the exit status stayed unknown, the stock replacement starts anyway, and the child is killed and reaped when /proc still shows this shell as its parent (only a pid whose parent is another process — a recycled pid the shell does not own — is spared), so no unstopped native child keeps UDP 67 against the stock replacement's bind; the stop helper's orphan scan stays the backstop for anything the check could not end.
- If the guard releases during projection, the shell restores the private AP resources. The daemon ends its own wireless arm, records session metrics and continues servicing RFCOMM. An unexpected worker exit, startup timeout or release allows one actual AP retry for the boot. Admission needs an eligible RFCOMM dial, which may already be held waiting for its first offer, sufficient memory and the stock boot markers. Before relaunch the daemon persists the spent retry and records `ap_retry remaining=0`. The worker runs its full live ownership preflight. After the retry has been spent, offers continue: each further worker failure waits 30 s, then 60 s, before the next eligible dial may start the AP again (`ap_retry requires=eligible-dial spaced_ms=<n>`); a daemon restart with a spent retry keeps offering. The stock-owner wait stays. A normal wireless session end leaves a healthy worker available.
- A definite preflight refusal because stock owns wlan0 preserves the retry. An idle reply on an eligible dial lets the same PTY proceed when the remaining admission conditions hold.
- The daemon reads `MemFree + Buffers + Cached − Shmem` before launching the worker, issuing a listener request and arming the shim. The shell rechecks just before changing wlan0, after the stock boot grace. Missing Shmem counts as zero. Admission needs the first three fields and at least 153,600 KiB. During an offered wireless session the health tick ends the daemon's own arm below 102,400 KiB and logs the measured value. A missing reading blocks new admission and supplies no evidence to terminate an existing session. Wired sessions continue through memory pressure. VM report R1/R3 sets these floors from 429–451 MiB observed during wired sessions and an estimated 4–6 MiB wireless increment.
- A verified service-16 signal sets the boot’s persistent `signal_seen` bit and logs `bca_signal_seen` once. `finish signals=N` counts signals in this process. Compare both fields with query-confirmed dials.

A shim snapshot with `retired=1` ends this daemon run, even when the FIFO still has a reader or no dial has occurred. The daemon forgets arm ownership, closes RFCOMM, removes the session marker, releases the AP and exits. It logs `shim-retired reason=service-stop` and the generation. An observed `drain=stalled` triggers the same release and logs `shim-retired reason=drain-stalled` once. Loss of a previously used FIFO triggers release with `fifo-loss`. A live replacement generation invalidates earlier command ownership. The daemon finishes an existing offer without charging the breaker, keeps the healthy AP and runs listener admission for the new generation. The health check catches a dead reader behind a surviving state file. A launch against a still-retired generation recovers the radio journal and exits before monitoring BCA. Resume with a new jciAAPA generation. An ordinary receiver session end leaves the AP available for a new dial.

**First parked trial.** Unplug the USB wireless dongle. Mixed operation with a USB wireless dongle is unsupported for this trial. The phone admits one wireless setup manager at a time. A Mazda hold acquired first can starve the dongle for the rest of that boot when native wireless is unhealthy. Every stop applies to the current boot only; the next boot offers wireless again (owner 2026-12-05).


## Persistent files

The effective daemon UID owns a mode-0700 directory. The umask is 077. Atomic writes fsync the file, rename it and fsync the directory under an exclusive lock.

| File | Interpretation |
| --- | --- |
| `credentials` | SSID and 32-character hexadecimal WPA2 key on two lines, mode 0600. First use generates independent random SSID suffix and key. Invalid or unreadable credentials suspend startup and log `credentials-unavailable`. Preserve the file for recovery. Restore a known-good copy or explicitly reprovision the phone and car together. |
| `state` | Boot UUID, failure count, stopped flag, BDS PID, BDS start ticks, last reason, signal-seen bit and radio retry state (0 initial, 1 waiting for an eligible dial, 2 spent). Earlier six- and seven-field records remain readable. A new boot starts a new record. An unparsable, oversized or truncated record is renamed to `state.bad`, replacing the previous quarantine, and logged before starting fresh. Other I/O failures stop startup. |
| `listen.state` | Daemon-owned receipt in the private state directory. Records shim generation, IP, port, phase (1 pending, 2 confirmed, 3 retry, 4 blocked, 5 worker-busy), attempt count, command sequence before the write and boot-relative request time in ms. Preserve across same-boot relaunch, including SAVE LOGS. The daemon ignores an earlier generation's valid receipt. |
| `bt-fail`, `disable-next-start` | Failure records from v1.6.13 and earlier. SAVE LOGS archives them and keeps the originals for archive verification. The current guard selects wireless independently of these records. A BDS identity loss (`bds_restarted scope=this_boot`), `pin=failed` and unusable credentials stop offers for the current boot only. |
| `daemon.stop` | Cooperative stop request. Any directory entry counts, including an empty file, directory or dangling link. It remains in place to fence a delayed launch. A launch refused by this marker preserves the frozen snapshot from the same boot. |
| `volatile.snap`, `volatile.snap.1` | Current Linux boot and the preceding captured boot, each at most 64 KiB. Header identifies the boot and capture event. A complete file ends with `[end]`. |
| `volatile.first`, `volatile.first.1` | First decisive failure captured in the current boot and the previous saved first failure. For a charged session failure, the daemon logs `finish` before it reads the OEM log. The complete first capture becomes readable when the daemon renames it to `volatile.first`. |
| `oem/` | The stock logger's archived segments (`log_NNNN.tar.gz`, 25-86 KiB), copied raw as `<seq>.<boot UUID>.log_NNNN.tar.gz` while the daemon runs: every segment not kept yet, oldest first, looked at every 30 s when the RAM ring has a new one, at the first failure, at no dial, at exit and by the guard after a death. When the launcher refuses the daemon after its once-per-boot gate (not beside a running daemon or a stop), it runs `waa-daemon --oem-keep` instead: the same keep, a look whenever the ring has a new segment (checked every 2 s), no `daemon.log` rows, until `daemon.stop`. One nice-19 child at a time (30 s limit, no added fsync), never the coordinator. At most 256 KiB a file and 32 MiB in all (oldest kept files go first); none below 8 MiB + 64 KiB free (`.floor` marks a stop). SAVE LOGS takes every final name whole into the private bundle and deletes exactly those after the verified, synced save. Its `collection.txt` lists per boot the segment numbers from `log_0000` up to the newest that it holds neither kept nor from the ring (`wireless_oem_missing.<boot>=0000-0010`) and then `wireless_oem_complete=no` (diagnostic_partial=1), else `wireless_oem_complete=yes`; a check that fails (its awk exits non-zero) writes `wireless_oem_check=failed` and `wireless_oem_complete=no` instead; a boot's lost tail is not visible there. Dot names are copies in progress. A periodic look that only encounters a growing segment retries it silently. Named triggers and mixed `oem_keep` receipts still list `:changed`. |
| `daemon.log`, `daemon.log.1` | Current log and the sealed older segment, normally up to 2,496 KiB each. A retained older 32 KiB generation leaves its unused share for the active segment within the same combined cap. Both carry monotonic milliseconds. When both are full the sealed segment is dropped by one rename of the current log over it, and the new current log starts with `log_rotated_unexported bytes=<n>` (a power cut right after that rename can lose only this row). At the next admitted startup the daemon reclaims a sealed segment only if its SHA-256 matches the verified USB export receipt. |

### Launcher, SAVE LOGS and REMOVE handoff

Immediately before exec, the launcher syncs `guard/waa-startup` with the kernel boot UUID and `launching`. SAVE LOGS includes it as `wireless/decision-startup.txt`, including in a partial capture when quarantine or snapshot storage is unusable. A second line identifies a storage-open or snapshot-rotation failure and its OS error number. A lone marker with no corresponding daemon startup row places the last durable evidence at the exec boundary. This also covers a missing loader. The next admitted launch replaces the marker. A launch refused after the once-per-boot gate (not beside a running daemon or a stop) replaces it with `boot=<UUID> refused` and `failed=launch_<reason>`, so neither SAVE LOGS nor the touch status reads an earlier boot's record as this one's (car boot 109).

Every refusal also appends one line without a boot UUID to `launch.log` (the guard's `waa-launch-refusal` only when that write fails). Nothing clears it; it rotates to `launch.log.1` at 4 KiB (the older generation is then replaced), and SAVE LOGS archives both. `decision-startup.txt` names only the latest attempt's boot: when it says `launching`, a refusal line is not that boot's, but which earlier boot wrote it cannot be told. The touch status (`car/touch.sh` `waa_refusal_line`) logs a line as this start's when the startup record names its reason. It logs `(an earlier boot)` or `(boot unknown)` when this boot launched nothing. Once this boot's record says `launching` (with or without a daemon-side `failed=`), an earlier boot's line is not logged at all: boot 109's `sm_argv` line otherwise came back at every reading from the 12-05 to the 12-19 upload.

Before selecting the wireless SM configuration, verify that the private state directory is accessible, owned by the expected daemon UID and mode 0700. Treat `daemon.stop`, including any lookup error other than confirmed absence, as **do not start the daemon** for the current boot (the next selection retires it). Provision the directory before arming. Only the guard/launcher controls advertisement.

On restart the daemon reconciles a pending receipt against the shim's exact next `cmd_seq` and `last_cmd` before admitting an arm. A confirmed receipt survives subsequent `arm` and `end` replies that overwrite `last_cmd`. The intent is durable before the FIFO write. A crash between those operations can leave a pending receipt without a command. The daemon reports the unknown result and continues to accept a matching late reply. It withholds offers through an unresolved outcome.

SAVE LOGS fences the current boot and keeps the owner’s wireless selection for the next boot. REMOVE also disarms future starts. In the verified state directory create `daemon.stop` (for example, an empty directory using `mkdir`). Requesting stop is idempotent. The daemon checks it before starting and on its health poll. It retires its owned offer or waits for an outstanding boot listener command, closes RFCOMM, runs journal-aware AP down and writes the exit snapshot. A healthy stop returns 0 and records `exit reason=stop-marker`. SIGTERM continues to use the signal path. A marker written during startup recovery also cancels the recovery wait. Keep the marker through export or removal. Only explicit guard authorization can retire the fence for a later trial. Never clear it in the daemon itself.

Wait outside the SM startup path. Verify the daemon exited (or acquire its existing exclusive `lock`), the expected boot and exit evidence, and AP cleanup before treating the capture as complete. Leave the lock inode and AP helper in place while waiting. The AP command wrapper allows 37 seconds per down, with at most one retry after retiring its own worker, plus bounded child reaping. Allow 120 seconds in the external waiter for an already-running down/recovery, health check, shim retirement and final down. A failed marker-driven cleanup records snapshot event `stop-error`. A cleanup error, blocked storage/kernel I/O, missing acknowledgement or expired deadline means keep the files and report incomplete. Never infer a clean stop solely from marker presence. A new Linux boot is required to remove a currently published SDP record or loaded shim.

The installer exports the two daemon logs, the rolling and first-failure snapshots for the current and preceding captured boots (up to four files), state, state.bad, incident markers, launcher logs and the kept stock segments. Do not copy the entire state or AP directory. Verify the archived bytes (size and digest) on the USB while the writer remains stopped, before deleting those precise exported logs. Keep credentials and hostapd configuration out of archives, backups and inventories containing file contents. The exporter writes `export.verified` after USB readback. The daemon compares its sealed segment to that receipt under its lifetime lock.

### Snapshot and retention budgets

A short append to the daemon journal rolls back the partial row under the writer lock. Its budget is refunded and the next successful append starts on a row boundary.

At attempt end, offer suspension, retirement, overflow and exit the daemon collects evidence directly with bounded reads. At a live snapshot check it compares the nonclock headers, shim and AP evidence, kernel tail and decisions. It skips the write and the OEM scan when these match, even if only the OEM log has changed. Each published snapshot uses file sync, rename and directory sync. The previous boot is rotated once when a different boot header is found; relaunch in the same Linux boot leaves the older boot in place. The shim state has a 2 KiB input budget. The two shim log segments share **16 KiB**. The current `log` gets first claim and `log.1` gets the remainder, presented oldest first. The daemon reads up to **4 KiB each** from `hostapd.log` and `dhcp.log`. The snapshot also budgets 4 KiB for daemon decisions, 16 KiB for filtered OEM lines and 8 KiB for filtered kernel lines. Partial lines are discarded. OEM and kernel sections contain a validated timestamp, a known zone or driver, fixed event labels and bounded event fields. Examples include Bluetooth service and connection state, socket errno, process ID on an OOM kill and the BLM clock samples. OEM rows retain the logger level and its source tag when present. Receiver rows also identify severity and module. BDS disconnects retain their outcome, and session and error callbacks retain bounded numeric codes. Each projected row fits in 383 bytes including its newline. Child stderr can contain credentials: child sections retain ordered event names and counts of unclassified lines, and omit arbitrary message arguments. Raw volatile text is withheld if trusted credentials are unavailable. A reset before the first snapshot can leave only the previous boot or no snapshot on first installation.

Budget **5,111,808 B for append logs** (two 2,496 KiB segments, including 119 KiB each for the
[session-start window](#session-start-window) and 168 KiB for [playback history](#playback-history)), plus **384 KiB**
as a conservative snapshot budget for four exported 64 KiB slots, the pinned BDS incident, and one temporary replacement.
The DNS allowance adds 96 KiB per segment. SAVE LOGS reserves three copies based on actual file sizes.
Allow filesystem blocks, small private state and installation files separately. Ordinary rows use a
33 KiB burst and refill at **56 B/s (3,360 B/min)**. Bulk rows leave 2 KiB for
events. Key rows can borrow 8 KiB for session boundaries and errors. The one
`ap_cpu` row per AP start (at most about 190 B including its timestamp) is
an ordinary key
row inside the boot's burst. In stable
idle the writer has no timer; credit refills on the next write. At capacity the
writer seals the active segment and drops the oldest one. The
`log_rotated_unexported bytes=<n>` marker records that rotation. SAVE LOGS can
reclaim a verified exported segment first.

The per-sample detail rows (`cpu`, `task`, `memory`, `irq`, `wlan`, `tcp`)
yield first, then chatty rows such as `bca`, `lapse` and listener retries.
`log_key_row` lists the protected rows and
`test_every_row_kind_the_daemon_writes_is_classified` checks all writer kinds.
The four-reconnect test spends 2,522 B on its first dial-to-finish sequence
and 2,239 B on each following sequence. A car session's start and end take
about 4 KB with video, AP and Bluetooth rows. The old 6 KiB burst ran out
after the first drive's fatal end and two reconnects. The current 33 KiB
burst keeps every row in `test_two_reconnects_within_two_minutes_keep_every_row`.
A session that ends before its first minute sample treats its only detail
rows as key rows. Within 10 s of the previous sample, end sampling writes
`resources`, the `memory` high-water marks and the final IRQ window. End-of-session `stream` rows retain zero
AAC fields for existing readers. During a diagnostic flood,
`log_rate_limited detail=volatile.snap` points to the in-memory decision tail.

A count normally precedes the next admitted row only if both fit that row's
floor. Standalone `log_rate_limited` counts can write once a minute. At session end
and orderly exit, `log_final` emits
`log_rate_limited dropped=<n> bulk=<n> end=<reason> [end_row=dropped]` if either
the count is pending or the closing row was refused. Standalone counts,
the final stall receipt after path credit runs out, durable AP checkpoints, OEM
archive-keeper receipts and their pending counts, and the rotation marker write
outside ordinary credit. Stall paths and short histograms spend their own
surplus credit, including their funded loss receipts. A failed append leaves a
video record eligible for retry while its input still exists. The writer counts
failed event, bulk, path and histogram writes as refusals and keeps a pending
loss count until its receipt is written.

The ten-hour retention test charges the ordinary 56 B/s, the 33 KiB burst, 8 KiB key borrow,
both surplus bursts and the standalone loss counts. It prices a DNS row in every minute,
plus sixteen sessions with eight full-length names each, their boundary rows and the space
a long row can leave at rotation. At least **1.8 B/s** remains for the other uncharged writes.
The recorded keeper cadences were **31.36 B/min** (0.52 B/s) in boot 85 and
**39.52 B/min** (0.66 B/s) in boot 87. The 1.8 B/s allowance covers both recorded cadences. The ten-hour writer test repeats the recorded receipt
sizes and intervals, carries a pending count under saturation, and models one
AP checkpoint, closing count and final stall receipt per recorded session.
It starts with full available bursts and a rotation marker, writes 56 B/s,
and refuses one ordinary event a minute.

The ten-hour bound is for one coordinator lifetime and receipt traffic within
that allowance. A 20 s reconnect loop sustained for ten hours rotates earlier
(**9.72 h** with this writer, **9.42 h** on master). Session rows keep their
admission priority even when that gives up the last minutes of the tenth
hour. The one-hour tests preserve every session row that master kept in the
20 s loop and in the 30 s loop with a keeper receipt every 30 s. A restart
reloads the ordinary and path bursts. A legacy sealed segment of 32 KiB or less can
temporarily change the capacity of the next segment
(`test_reclaimed_legacy_segment_keeps_the_combined_cap`). Existing unexported
segments spend part of the budget.

A second ten-hour test uses the real sampler and writer with a simulated clock, two CPUs, seven IRQs, four userspace processes and eight kernel workers. It reports bytes by row kind and fails if the writer refuses a row during the ten hours. The car's own mix is heavier.

`test_car_session_fits_the_writer_budget` runs 30 minutes with the car's sampler row mix, three long video gaps
per minute and the car's average full playing minute of audio arrival gaps, `n=128/18/0` (128 gaps of at least
100 ms, 18 of them at least 200 ms, none at least 1,000 ms; the average of eight full playing minutes). It feeds
rows from the real arrival-gap encoder and daemon formatter to the writer. It prices 18 pairs of lead samples
and three device silences with one timed entry. Every fourth minute includes 15 input episodes, as in the busiest
measured 137-send minute. The input row adds **200 B** in a busy fixture minute and **0 B** when idle. The fixture
prices each minute against the 3,360 B/min writer and its 33 KiB burst, prints the ordinary averages and the
largest ordinary input-bearing minute, and requires zero rate-limited rows (the figures are printed by the test:
`ordinary minutes` and `largest input minute`). The 33 KiB burst covers a minute with three video gaps, their
context and two stall rows.

The same test replays the row widths and frequencies of the first two v1.6.6 drives through the writer. It uses
the 36 and 33 complete boot-clock minutes during projection. The actual means were 2,448.3 and 2,460.9 B/min,
including timestamps and newlines. Video gap detail, worst seconds and output gap rows contributed about
306 and 435 B/min. Stall, archive and profile rows added 103 and 152 B/min. The ordinary formatter fixture
excludes all six families, while active-playback rows and wider ordinary fields make its base heavier.
The half-hour mix includes one AP start (one synced `ap_checkpoint` and one `ap_snapshot`), 17 stall paths,
five video starts, four voice-link rows, full audio gap observations and a 200 B input row every minute.
The mix costs about **2,445 B/min** against the 2,352 B/min target and 3,360 B/min sustained limit.
The core-hour test repeats the busy-input, changing-music minute with two stalls, retaining the real IRQ,
gate and transmit-queue write times. It also prices a gate change every minute and the coincident ten-minute peak. Both test workloads keep every ordinary row. A separate test drives the video
sampler with exhausted writer credit and checks that the pending input is logged once, after refill. Sampling `cpu` and
`task` on alternate minutes could save about 151 B/min with two-minute deltas. That would lose the CPU and
process breakdown at one-minute resolution. The current cadence keeps that evidence.

Before the playback observations were added, with the two busiest captured gap counts, the fixture measured 2,384.0 B/min in SLOW for `178/37/0`
and 2,367.6 B/min before diagnostic rows for `154/49/0`. Both measurements exceed the 2,352 B/min allowance
and fall below the sustained 3,360 B/min limit.

The audio minute rows still report changed fields, with the minute's arrival gaps carried by `agap`.
Pass rotated segments to `agap.py` oldest first so a record spanning two files is decoded together.
On the ten complete captured session minutes, re-encoding the `agap` rows reduced the mean from 683 to
200 B/min and the total mean from 3,430 to 2,947 B/min. Connection and end rows share the byte limit.

## Reading a parked trial

Export both daemon logs and `state`. Run comparable wired and wireless intervals in the same parked trial, with the same phone, media, display and duration. Start the daemon before both intervals and complete both before shutdown. The wired baseline uses the shim's `wired_busy` edges and includes wired setup. Wireless sampling starts when the daemon observes stock activation on the owned receiver. The AP may still be beaconing during the wired interval. This comparison measures the incremental session workload with the daemon installed. A stock, AP-off wired baseline requires a separate run.

- Read the leading boot-relative monotonic milliseconds on `listen_ready` (first observed shim readiness), `listen_address present=1` (verified wlan0 address), `listen_sent`, and `listen_reply`. Subtract the later prerequisite time from the send time, then compare the reply time with the first `rfcomm` row. A late AP can put a dial first. Match the generation to the shim log and compare with the actual SM STARTING, STARTED and stop events. A confirmed boot preparation gives `listen_boot=1`. A held or refused admission without confirmation gives `listen_boot=0`. This flag identifies the daemon's admission path. The receiver's update count measures whether the later arm found its listener cached.
- On each `rfcomm` row, `source=signal|query` identifies detection and `redial_interval_ms` measures the interval between BCA observations (−1 for the first). `hold_write_ms` timestamps the fourth hold byte at the PTY. `since_seen_ms` measures local delay. At disconnection, `held_link_ms` measures elapsed time since that write, including any ensuing session. `offer_after_hold_ms` measures hold-to-StartRequest. `first_frame_ms` measures observation to the first completed frame, and `pty_write_ms` always timestamps the completed StartRequest. A cold held link can stay open for multiple phone timer windows with zero new dials. Correlate handset dispatch and re-dial logs to distinguish relay delay from local delay.
- A dial held while a session was live (`session-live`) and offered after that session ended (the receiver's `disconnected`, or `phone-redialled` when the old connection is dead: no data and no ACK for 2 s with an RTO running) also gets one `rearm_steps reason=<the finish reason> fin=<start>/<end> snap=<start>/<end> retired=<ms|-> rearm=<ms> arm=<first call>/<calls> blocked=<last admission wait reason|-> ap=<start>/<end|-> armed=<ms> ack=<ms> write=<ms>` row at the StartRequest write, all on the log's clock (upload ws68 boot 95: 3.15 s from `finish` to the offer, 0.8 s of it the AP status). `fin` is `finish()` up to its row and the outcome record (it includes the end sample's rows), `snap` the synchronous snapshot written there, `retired` the moment the old offer's shim ownership was released (`-`: nothing to release), `rearm` the held dial put back to wait for the AP, `arm` the first admission attempt and the number of attempts until the arm command, `ap` the live AP status command when no fresh worker proof was there (`-`: the proof was fresh), `armed` the arm command sent, `ack` the shim's arm acknowledgement and `write` the completed StartRequest. A step's time is the difference of its two figures; time between one step's end and the next step's start is the main loop waiting (its deadlines or other work). Plain stores of the clock; nothing is read for the row.
- Follow `rfcomm`, `ap_ready`, `arm_pending`, `pty_write_ms`, WPP phone status and `ap stations=N`. A station change is sampled association evidence. DHCP server readiness proves the server was available. A successful TCP accept gives stronger evidence about the phone's IP path. A short association can fall between samples.
- On the `first_frame_ms` row, `arm_ack_ms` is when the coordinator consumed the receiver's arm acknowledgment. Subtract the shim's `state armed` time to measure the wait. Subtract `arm_ack_ms` from `pty_write_ms` to measure the remaining time to the completed StartRequest. All three timestamps are monotonic milliseconds since boot.
- `ap_checkpoint ap_ready_ms=<first marker observation> dial=<latest dial number>` is one synced journal receipt per AP start. A zero dial number means the phone has yet to dial. SAVE LOGS includes this receipt in the daemon log even after an abrupt stop. The write uses only the monotonic clock and coordinator state. A storage error produces `ap_checkpoint_failed` and the coordinator retains the time for the next full snapshot. The separate `resources transport=ap sample=ap-ready` sample runs when idle or after the StartRequest if a dial is waiting.
- `ap_cpu win_ms=<launch-to-first-ready-observation> d=<mask>/<cpu_ms>/<wait_ms> w=<mask>/<cpu+kid_ms>/<wait_ms> h=<mask>/<cpu_ms>/<wait_ms> c=<mask>/<cpu_ms>/<wait_ms> g=<mask>/<cpu_ms>/<wait_ms>|late busy0=<pct> busy1=<pct>` is one row per AP start, written at the acceptance publication point, or with the same fields at the start's failure or timeout edge. The end snapshot is taken at the FIRST ready observation (the place the coordinator first accepts the AP as ready, under the same 30 ms edge deadline as the sampling) and kept in memory; the row is written at today's publication point, so the journal append stays behind the phone-event dispatch, and with a held dial the row can appear seconds after the window it measures. `win_ms` is launch-to-first-ready-observation; on the car the ready publication can precede the daemon's acceptance by up to about 2.8 s, so the row itself can carry that interval as its write delay. `d` is the coordinator (begin-to-end differences; it is older than the window), `w` the worker shell, `h` hostapd, `c` the DHCP child (after a fallback, the stock responder: whoever `$WAA_AP_RUN/dhcp.child` finally names), `g` the native guard, which starts after the ready publication and can lose that race (`late` is not unknown: it says the journalled identity does not hold at the snapshot — the member's `.child` journal never appeared, or the journalled task died before the snapshot, so a journalled member that died before the snapshot prints `late` too, not `-`). Each member's mask is hex (`1` CPU 0, `2` CPU 1, `3` both; the members inherit the coordinator's mask at the fork, and a dead member keeps that inherited mask with `-` values because nothing re-pins this chain), its cpu is clock-tick ms (10 ms grain on the car), and its wait is the time it spent runnable without a CPU, in ms, from the kernel's TASKSTATS delay accounting (`cpu_delay_total`, thread-group sums). Unknown is not zero: a member's cpu or wait prints `-` unless a validated reply or read produced it, a measured zero prints 0, and a member that dies while being sampled prints `-` with its inherited mask. After sampling, the row re-checks the member's generation; a mismatch reads as unknown. `busyN` is the whole-machine busy share of core N over the window (100 × (sum − idle − iowait) / sum from `/proc/stat` deltas; −1 unless BOTH samples, the begin baseline too, read well — a core that never woke in the window also reads −1). The waits come from the kernel's TASKSTATS delay accounting over generic netlink, ONE deadline per edge on the coordinator's thread (CLOCK_MONOTONIC_RAW: 20 ms at the begin edge for the family lookup and the first GET together, 30 ms at the end edge for all its member GETs together; the nonblocking socket has no receive timeout and the send is covered by the same deadline). The first timeout or error at an edge stops that edge's remaining queries (the remaining members print unknown) and switches the wait source off for the rest of this daemon life: later starts write `ap_cpu unavailable why=<open|family|get>` without any netlink traffic. Every reply is validated before it is decoded: netlink length and no truncation (MSG_TRUNC), the expected generic-netlink family, `nlmsg_seq` equal to the request's, the reply's TGID attribute equal to the pid that was asked for, the stats attribute's length (at least 80 B), and the taskstats version, accepted only for versions 1..8 — the delay fields sit before every later extension and the struct has grown append-only through version 8, the stock kernel's version, verified in the system VM (codex-20261126/s135). Anything else is a failure of that edge, never data. When the mechanism is unavailable at runtime the whole row is `ap_cpu unavailable why=<open|family|get>` and nothing else changes. The reply is parsed at fixed offsets (cpu_delay_total at 24) because the ARM toolchain's 2.6-era `linux/taskstats.h` lacks the later fields. The members are live kernel tasks, so the row reads `/proc` directly, not the `WAA_PROC` fixture tree; it names no SSID, address, credential or name. The guard journals `guard.child` (pid and start ticks, like the hostapd and DHCP `.child` files) at its start and the release path removes it. Cost: the begin snapshot is about five file reads and two netlink round trips inside the begin edge's deadline; the end snapshot adds eleven `/proc` reads, five masks and five TASKSTATS round trips inside the end edge's deadline, a few milliseconds once per AP start, with no new process and no polling (q21a measured 0.5–1.7 ms per comparable netlink row in the stock-kernel guest). The row is an event row of at most about 190 B including its timestamp (the longest row in the branch's test runs measured 95 B), one per completed start measurement; repeated stock-owner yields do not exhaust the retry.
- `ap_snapshot ready_ms=<first marker observation> start_ms=<capture entry> end_ms=<capture exit> result=<outcome>` describes the first full capture covering that readiness edge. All three times are monotonic milliseconds. The capture keeps its own event and adds `ap_ready_ms` beside its clock row. It can be the regular live capture, session end, idle probe, no-dial capture, fault or orderly shutdown. A pre-offer fault captures the failure before arm retirement. AP loss after the offer publishes one `ap-lost` capture to the rolling and first-failure slots when the latter is available. If losing the replacement worker exhausts the retry, SAVE LOGS keeps the original failure in `volatile.first`. The rolling `volatile.snap` records the replacement's loss, its pending readiness stamp and `ap_retry ... spaced_ms=30000`; offers continue. `combined` records success, `failed` a write error, and `pinned` an already protected BDS incident. Subtract `start_ms` from `end_ms` for the capture duration.
- `starting_to_active_ms` measures the interval between observing TCP acceptance and CONNECTED. A value of −1 means the intermediate state was missed. `shim_ended` records the receiver's reason and detail. A screen-visible projection requires separate confirmation.
- On `resources`, `cpu`, `task`, `memory`, `wlan`, `tcp`, `irq` and `input`, an absent `transport` means wireless. Wired and standalone AP measurements carry `transport=wired` and `transport=ap`. Older wireless rows spell out `transport=wireless`. For analysis, pass the lines of the rotated segment followed by the current segment to `observations(lines)` in [daemon_rows.py](../tools/daemon_rows.py). It yields the source line number and an expanded measurement. A carried music sample uses its `resources` minute’s time and line number. A partial capture without a baseline leaves the previous value unknown. Use the original lines to measure storage or cite an actual write.
- The `resources` rows at active, every 60 s and at end show 1/5/15-minute load averages, `MemFree + Buffers + Cached − Shmem` in KiB, and clock ticks per second (an absent `hz` means 100); `self_ms` the daemon's CPU since it started; `logw=<n>/<ms>` the daemon.log appends (lock, open, write) and minute fsyncs since the previous `resources` row of the same transport (wireless, wired, the AP's one-off points: a wired and a wireless row of one minute each count their own interval) that took 50 ms or more, and the longest of them (a flash write stall; the minute fsync is timed after that minute's rows, so it shows on the next row); `temp_c` the SoC temperature from the anatop thermal zone (`/sys/class/thermal/thermal_zone0/temp`, registered at boot as the car's kernel log shows: "Thermal sensor with ratio = 181", "Anatop Thermal registered as thermal_zone0"; its trip points throttle the CPU through cpufreq) and `temp_ms` how long that read took, on the minute rows only, absent when unreadable. The unit is not assumed: a value of 1000 or more is read as millidegrees, below that as whole degrees (the NXP 3.0.35 anatop driver returns whole degrees; the car's logs do not show its unit). That driver measures on each read with 10 ms sleeps on the daemon's only thread, so it is never read at a session's activation or end or at the AP's one-off points. A question mark or −1 denotes an unavailable reading. Compare memory headroom and the change across matched sessions.
- The per-minute detail rows are compact (2026-11-23: the car's v1.6.3 session wrote 3.0–4.7 KB a wall minute, one row per CPU, task, process and interrupt, and with this build's rows a car minute came to 3.0 KB ordinary and 3.5 KB with three video gaps against the writer's 3.36 KB; `test_car_session_fits_the_writer_budget`). Rows written before 2026-11-23 carry one row per item (`cpu cpu=… delta=… elapsed_ms=`, `task comm= pid= utime= stime=`, `memory comm= pid= rss_kib= hwm_kib=`, `irq irq= count= name=` at every sample); the fields below carry the same numbers.
- One `cpu transport= elapsed_ms= cpu=… cpu0=… cpu1=…` row at each minute and at end if the previous sample is at least 10 s old holds each CPU line's deltas since the previous sample for that transport in Linux order, user, nice, system, idle, iowait, irq, softirq, steal (a line whose counters went back is left out). Use the explicit `cpu=` total when present. When the total equals the component-wise sum of `cpu0` and `cpu1`, only the two cores are printed. A counter rollback with two usable cores gives `cpu=-` (total unavailable). Busy share is `100 × (sum − idle − iowait) / sum` for a nonzero sum. Compare softirq and system shares as well as total busy share. The CMU's two cores fit the four-core detailed output cap.
- One `task transport= n=<tasks in both samples> ticks=<comm>:<utime>/<stime>,…` row at a minute or a qualifying end sample (same timing as CPU): the tick deltas of the tasks matched by PID, start time and comm at both boundaries, the most first; a task with no tick in the interval is left out (absent from `ticks=` but counted in `n`), `,+k` counts any the 384-byte row had no room for. The PIDs of the watched processes are in the `memory` rows. CPU use in percent of one core is `100 × (utime + stime) / (hz × elapsed_ms / 1000)`. Compare aap_service, jciAAPA, hostapd, the daemon and identifiable wl12xx, sdio and ksoftirqd threads. Short-lived tasks and work under anonymous kernel worker names cannot be attributed this way. Up to 32 matching tasks are sampled per sample. A task that restarts gets a fresh baseline. ` top=<comm>:<ticks>,…` names the three busiest processes we do not watch, ranked over every process of the same `/proc` walk (up to 256 kept with their ticks only), not just the threads above.

- `memory transport= sample=<active|end|ap-ready|exit> kib=<comm>.<pid>:<rss>/<hwm>,…` at a session's start and end and at the one-off points: VmRSS and lifetime VmHWM in KiB of each watched process (the daemon, aap_service, jciAAPA, hostapd, udhcpd, the AP guard, the native DHCP child `waa-dhcp`; −1 unreadable). In between, one `memory transport= rss_kib=<comm>.<pid>:<rss>,…` row a minute includes newly observed watched PIDs and processes whose RSS moved 256 KiB or more since the value last written for them (none: no row; the minute's `resources` row shows the sample was taken). A slow growth therefore shows in 256 KiB steps. jciAAPA owns the stock launcher arguments `-l jciAAPA /jci/aapa/blmjciaapa.so`. The daemon identifies itself by PID. Read the four user processes separately since shared pages can appear in multiple RSS totals.
- `wlan` rows give cumulative wlan0 RX/TX bytes, packets and drops. The first written row of each transport session includes both drop counters. Each later row carries only the counters that changed, including a reset to zero or a transition to/from −1 (unreadable). Carry each missing counter forward from that session’s last written value. `tcp` gives system-wide InSegs, OutSegs and RetransSegs. Unavailable network counters read −1. A station count change reports `change=join|leave` and the new count. The first sample reports `baseline`.
- Each session starts with one `irq [transport=] irq= count= name=` total per matched interrupt (wl12xx, SDIO/MMC, USB controllers and VPU), summed across CPUs. At five-minute boundaries and at session end, including a short final interval, `irq [transport=] elapsed_ms= d=<irq>:<increase>,…` reports increases since the previous window. Add each increase to that IRQ's latest total. Unchanged counters are omitted and `d=-` means no increase. A new, reappearing or regressed counter supplies a new named total. The daemon checks the counters each minute so it sees resets between writes. A removed line contributes its last observed increase. If the last read fails, it flushes pending increases through the last successful read. `elapsed_ms` measures the covered time. Older `d=` rows have no duration field and cover a single sample. Use `observations(lines)` for totals and `minute_observations(lines)` for minute tables. The latter omits windowed IRQ deltas.
- DHCP advertises the AP address as DNS and omits the router. The daemon immediately refuses UDP queries on wlan0. A `dns` row records each minute with a query and the final interval at the end of an offer. Only the final row carries `end=1`; an empty final row records that the monitor covered the session. `names` lists each of the first eight distinct names once per session. `naver` counts every lookup for naver.com, naver.net, pstatic.net or their subdomains, including repeats and names beyond the eight examples.
- SAVE LOGS includes these receipts in the daemon log. They spend no ordinary or critical log credit. The analyzer reports `naver` on a positive count, `no naver` on a complete zero count and `unavailable` when missing evidence prevents a negative verdict, including a session without its `end=1` row (a power cut before the offer ended). The names describe DNS lookups on the car Wi-Fi.

- Wireless sessions add, per minute, one `link` row: wlan0's receive rate sampled every second in memory (`kbps=max/p90/p50`, kbit/s), the receiver connection's receive queue (`rxq=max/mean` bytes; per second by one inet_diag exact lookup of the connection, which is found once a session in `/proc/net/tcp` (the established connection on the receiver port at the AP's own address `WAA_AP_IP`, never another flow on that port) and looked for again at most once a minute while unknown (after three seconds in a row without an answer it counts as gone): on the car's 3.0 kernel every read of `/proc/net/tcp` walks the whole 131072-bucket established hash, and the v1.6.3 build that read it each second cost the daemon ~690 CPU ticks a minute; the field is absent when no sample was had), with debugfs, from wl12xx's `driver_state` read every 10 s (it takes the driver mutex the receive thread needs), the share of samples in which the firmware held the phone in power save (`ps=set/samples`), wl12xx's tx queues (`txq=max/mean`) and the share of samples in which the firmware sensed Bluetooth activity (`bt=set/samples`: bit 11 of the driver's `flags`, set and cleared by the firmware's soft-gemini sense event; a share of samples, not of airtime), with the same reads the station's `last_signal` from mac80211's debugfs (`sig=min/mean/max/samples` dBm, each sample one received frame's level: the car's `iw` prints no averaged signal, and the probe's `sig=` is a single frame), the samples (`n`), the TcpExt deltas present on the kernel (`ofo dack to fr prune bldrop`), the station's mac80211 counters in that minute from debugfs (`sta=<retried>/<failed after all retries>/<duplicates received>/<received dropped>/<filtered: sent while it dozed>`, `-` unreadable; the stock `mac80211.ko` has these station files, the car's `iw` 0.9.21 prints no retry or failure count, beacon loss is not counted by this mac80211), the daemon's own user+system CPU in that minute (`cpu_ms`, getrusage; the budget is about 10 ticks, 0.1 s of CPU, a minute in every phase: one sysfs counter and one inet_diag lookup a second, the debugfs `driver_state` read, the stations listing and the station's `last_signal` every 10 s; every `resources` row also carries `self_ms`, the daemon's CPU since it started, so the cost before a session shows too), and the stock Bluetooth manager's latest status of its services as BCA signalled them (`bca=1.S,2.S,4.S,6.S,16.S`: hands-free, music, phone book, messages, ours; `-` not seen since the daemon started; the transitions are the `bca service=` rows). The first written `link` row in each wireless session includes all five states. On later rows an absent `bca` repeats that session’s last written summary. The decoder's interrupt line (`vpu`) is among the `irq` rows. After each minute sample one bounded, low-priority child writes `radio sta= sig= txr= ina= mcs= sgi= noise= rtt=min/avg/max rx=got/sent` (station dump, the current channel's noise in dBm from `iw dev wlan0 survey dump` (wl12xx reports no busy time), and three pings to the phone, about 2 s: ten kept a dozing phone awake at every minute boundary and took air from its video); once per AP start `radio_ap` (hostapd's HT status, never the SSID), `radio_phy` and `radio_coex`; once per association, from debugfs, `radio_assoc` (flags, HT capability, block-ack TIDs), read again once a minute and written again when it changed (a receive agreement can start after the association); once per association, from hostapd 2.6's STA answer (`hostapd_cli all_sta`, run by that minute's probe after debugfs showed a new station), `radio_sta li=<listen interval> cap=<capability word> aid=<association id> flags=<hostapd's flag names, e.g. AUTH,ASSOC,AUTHORIZED,SHORT_PREAMBLE,WMM>` (`n/a` unreadable; the address line, the rates and the counters never pass): what the U-APSD comparison needs (WMM negotiated, the phone's listen interval) and which TIM bit is the phone's (the AID). debugfs is mounted for the session when it is not mounted and unmounted at its end only then; `fw-statistics` is read as `wlfw` below says. A failing command writes `n/a` once and is not run again that session. No row carries an address of the phone, the SSID or a key.
- **The power-save map** (`resources.c` ps_tick; SYNTHESIS 5 A2, 6: was the phone asleep while frames waited, and is the cached map to be believed). `ap_fw_ps_map` in `driver_state` is the driver's copy of the firmware's map, refreshed only when the chip interrupts: read in a silence it can be seconds old. While a wireless session runs, `driver_state` is read on existing coordinator wakes, at least 500 ms apart (`PS_TICK_MS`). The one-second link checks provide the quiet-session cadence and a stall's own 500 ms reads provide its samples. The 10 s figures `ps= txq= bt=` share those reads, and with each read the `wl12xx` line of `/proc/interrupts` (summed over the CPUs). The `link` row gets `ps2=<samples at 1>/<samples>/<0->1 edges>/<samples with a wl12xx interrupt since the sample before (fresh)>/<samples with the host's ap_ps_map set>`; the `stall` row gets `psi=` beside its `ps=` (one character a read: 1 fresh, 0 no interrupt since the read before, so the bit may be stale, - unknown) and `aps=<reads with ap_ps_map set>` (the host's own map: with one station the host takes no part in power save, so a 1 here is news). Decides: a hold with the phone asleep shows `ps2`/`ps=` at 1 with fresh samples; `ps=1` with `psi=0` is the cached copy of an older state, not evidence of sleep. **Reads the driver holds.** `driver_state`, the `fw-statistics` files, `retry_count`/`excessive_retries` and, with the diagnostic copy, `txdiag_v2` are read by the session's worker process (`fwread.c` `fwr_read_file`; one per wireless session with debugfs, whichever driver), never by the loop: their readers take the driver's mutex, which a recovery holds for seconds. The loop waits for each answer at most 50 ms; a read without an answer by then is missing (as an unreadable read: no `ps2`/`ps` sample, `-` in a stall's `ps=`, `-` in `wlfw`, the node's `txq reads=` count), its late answer is dropped, and while the worker still waits no read is sent at all. Cost: `driver_state` takes the driver mutex and formats ~75 lines, no chip access; `/proc/interrupts` is formatted by the kernel per read. Host benchmark (x86-64, 4 CPUs): 5 µs to read and parse a stock-format `driver_state` copy, 80-90 µs for the host's real `/proc/interrupts` (39 lines); at roughly ten times that on the car's Cortex-A9 the two reads cost an estimated 0.4-0.9 ms a sample, 0.08-0.18 % of one core at 2 Hz, under the 0.2 % budget. Not measured on the car: the `link` row's `cpu_ms` of the first drive with this build tells (the v1.6.4 drive's minutes: about 230 ms).
- **The chip's statistics** (`wlfw`, after the wireless minute and end `link` rows; SYNTHESIS 2, 5 A2): `wlfw fx=<exp>/<fcs>/<stuck>/<retry>/<xretry> rd=<fw-statistics reads in the minute>/<the longest, ms>`, each the difference between this row’s boundary snapshot and the preceding row’s boundary snapshot. `exp` = `fw-statistics/isr_pci_pm`, which in this firmware (7.3.10.0.142) is NOT a PCI power-management count: it is the aggregate count of transmit exchanges that EXPIRED, beacons that missed their 20 ms budget among them (the firmware increments one word on the expiry branch and the stock driver exports that word under the stock name; codex-r3 executed both). `fcs` = the second field, which the driver prints from `fw-statistics/rx_fcs_err`, but on this firmware (7.3.10.0.142) that word is the host's RX read completions, **not frames with a bad checksum**: stock firmware increments `0x2e014` in `IntHsReadDone`, the IE7 statistics response copies that word, and `rx_fcs_err_read` reads it at response offset `0x1c`; three driven host-read completions took the counter 40 → 43 and two stock statistics reads both printed 43 (stock-code probe, 2026-11-28). The car's value is 1.000–1.034 times received packets over 34 boot-81 sampling intervals, not an error rate. It is cumulative on this image (the driver's debugfs reader copies the chip's statistics word under its mutex without clearing it; the car's fcs divided by rd rose 3.2k to 90.6k), so the row is the change since the previous minute row, like every other field. `stuck` = `fw-statistics/event_tx_stuck`. `retry`/`xretry` = the driver's own `retry_count` and `excessive_retries` (beside `driver_state`, no chip access). A numeric field needs two consecutive boundaries with distinct, readable snapshots. A missing boundary gives `-` on that row and the next. A decrease between any two readings of a field in the interval gives `-` for that field. The current boundary supplies the next baseline. Each delta saturates at `999999+` (seven characters: six digits plus `+`, meaning at least a million), so the five `fx` fields stay within the row budget. A `fw-statistics` read makes the driver send one command to the chip under its mutex (`wl1271_debugfs_update_stats`) and it answers from its copy for 1 s after that: the daemon reads at the session's start (the baseline), at each minute row and at a stall's start and end, with at most 10 stall reads a minute. A stall snapshot up to 1,050 ms old serves as the minute boundary without another chip read. The `rd=` field counts fresh five-file snapshot attempts returning at least one value, even a driver-local counter alone, and gives the longest elapsed time for such an attempt in ms. Actual chip transactions are unobserved. Decides: `exp` climbing in the bad minutes with few `retry`/`xretry` is air the radio could not get within the frames' lifetimes (beacons included: a TIM that never went out); the second field follows received traffic (RX read completions), so it carries no collision or noise signature; do not subtract RX packets from it to recover CRC errors. File names and formats: the stock `wl12xx.ko` (`fw-statistics`, `isr_pci_pm`, `rx_fcs_err`, `event_tx_stuck`, `retry_count`, `excessive_retries`, `driver_state`'s `ap_fw_ps_map = 0x%x` and `ap_ps_map = 0x%lx`).
- **Stalls of the receiver connection.** The once-per-second INET_DIAG lookup starts the detector when the phone has sent no data for at least 300 ms or a retransmission timeout is in progress. During a stall it samples the same socket every 100 ms and reads `driver_state` every 500 ms, up to 20 reads. Data, socket loss, session end or the 15 s sampling cap ends the event. After the cap the detector waits for data to flow. The minute’s `link stall=<count>/<total ms>/<longest ms>` counts all detected events. `stall=` counts events shorter than 300 ms too: the count is taken before that row filter, and a still screen without music detects about one event a second without any freeze (the phone encodes only when the screen changes, so the receiver sees seconds of nothing to send that are not stalls in the freeze sense). The minute row adds `sto=<count>/<total ms>` beside it: the events of that minute during which a car-side retransmission timeout (`tcpi_retransmits` above 0) was seen in progress at least once — the same rule the per-stall row's `tcp=` middle value uses — with their total milliseconds. `sto=` is the field to read for the freezes that matter: `stall=` counts every detector event, `sto=` only the ones where the car's TCP itself was timing out, and it resets with the minute like `stall=`.
  - Each minute flush and session end writes the three longest stalls lasting at least 300 ms as `stall` rows, oldest first. These core rows use their original writer priority and go into the normal sync. A pending picture, socket or driver sample can hold only the separate `stall_path` row until the next flush. Match the two rows by `(at, ms, end)` within the same boot and session. A missed socket sample during continuous silence can produce two cores with the same `at`, and their paths can appear in the opposite order. A power cut after the minute sync can leave a core without its continuation.
  - The first 64 stalls of at least 1,000 ms per session qualify for a path. Each path repeats `at`, `ms` and `end` so it also identifies long stalls outside the minute’s top three. The writer starts with 1,536 bytes of separate credit and refills it only with unused refill from the full 33 KiB bucket. Path writes leave 64 bytes for a loss receipt and yield when ordinary bulk credit is low. A refused path is counted once. `stall_overflow n=<total missing paths> budget=<writer refusals>` is cumulative within the session. Subtract `budget` from `n` for the number beyond the session cap. Updated counts use path credit first. Without path credit, a minute flush can write the count after two minutes without a standalone count and one minute without another fallback. That write is outside ordinary credit. Otherwise the count accumulates until the next eligible flush or the guaranteed final receipt at teardown. A power cut can lose that pending update. Each physical row fits the 383-byte writer.
  - `stall at=<boot-monotonic onset ms> ms=<duration> end=<data|gone|cap|session>` uses the last inbound data time when the detector can backdate the onset. `tcp` gives maximum backoff / maximum timeouts in progress / retransmissions since the preceding second. `ps` is the sampled firmware PS bit, `psi` its interrupt freshness per read, `aps` the count of reads with the host PS bit set. `fw` gives allocated frames max/min and maximum host queue, `bt` Bluetooth sense count/reads, and `sta` station retries/failed frames. `fx` contains the five firmware counter deltas in `wlfw` order when both endpoints are usable. `gate` holds coexistence samples from one second before onset to the event end. Every core gives start/end data age (`dr`), ACK age (`ar`), unacked segments (`una`) and station inactivity (`ina`).
  - On `stall_path`, offsets are milliseconds from `at`. `sock=<offset>/<RTO ms>/<backoff>/<unacked>` describes the latest valid retransmission-timer sample before the first observed ACK advance, or the initial socket sample when none supplied a deadline. `due` projects the expiration from that last socket sample by adding its remaining timer milliseconds to its offset. Only INET_DIAG timer type 1 and remaining times of 0–120,000 ms qualify. `ack_from` and `ack` bound the first observed decrease in the established socket’s write queue. Its sender ACK advanced between those samples. A duplicate ACK alone cannot decrease that queue. New outgoing bytes can mask an advance. The join uses the existing samples through one second after data resumes. `pic` is the first picture ending the matching input gap, timestamped before appsrc push. The two silences must overlap for at least 500 ms. A gap must span observed socket data recovery. A picture arriving earlier in the stall can be buffered. `pic=-1` covers an unmatched picture and a stall ending by socket loss, the cap or session teardown.
  - When any sample in a stall shows an active retransmission timeout, its path adds `tcp_tx=<initial queue>/<queue>/<timeouts>/<cwnd>/<sacked>/<lost>/<retrans>/<sent age>/<ACK age>`. The first queue is measured at detection. All remaining fields share the `sock` sample, which can itself have zero timeouts. Both queues count bytes, including bytes awaiting their first send. The timeout count is `tcpi_retransmits`. The congestion window and the next three counters count segments. The kernel estimates segments in flight as `unacked - sacked - lost + retrans`. With selective acknowledgments disabled, `sacked` can reflect duplicate ACKs. The final two ages in ms come from `tcpi_last_data_sent` and `tcpi_last_ack_recv`. The local TCP stack refreshes the first age on any data transmission, including a retransmission. Neither proves radio delivery or an advance in the peer’s ACK.
  - `tx_pool=<offset>/<allocated>/<queued>/<IDs>/<free>/<charged>/<busy>` captures the first `driver_state` read with a host backlog and the required counters. The offset is in milliseconds from onset. The next two counts are the firmware and host frame totals at that read, which can differ from the extrema in `fw`. The driver reports occupied transmit identifiers (IDs), available and allocated memory blocks, and its transmit busy flag (bit 7). All 16 IDs can be occupied despite spare blocks. A positive balance can be too small for the next frame. The driver can have stale information between interrupts. These counts do not establish an over-the-air transmission time. The field is omitted if no read with a backlog includes the flags and resource counts within bounds (offset 0–99,999, IDs 0–16, each block count 0–255).
  - With the diagnostic driver, the existing ten-second read also returns 32 RAM bins of 64 kernel ticks (10 ms/tick). `pm=<peer PS bit>/<status serial>/<status offset>` is the latest retained firmware report at or before stall detection. `age` is its age at detection. `old` is the age in ms of the oldest outstanding peer frame at that report (−1 for no observed frame). Each bin keeps its latest firmware report and worst completion, ranked by retry exhaustion, other failure, success, then retry count. `worst=<status>/<retries>` credits a retained completion whose own tick is inside the stall. Each bin keeps four individually timed retry or failure ticks as well. These resolve an event that shares a boundary bin with a stronger result just outside it. If the detail slots fill and the outside result could mask a worse one inside, or snapshot coverage has a hole, `wlim=1` marks the observed worst as a lower bound. `good` is the first successful ACK-eligible peer unicast completion after onset, from a per-tick bitmap, when history covers the interval continuously. The reader looks through one second after the stall for recovery. A valid 132-byte record gives `history=n/a why=legacy-132`. The stock driver’s absent diagnostic node gives `history=n/a why=no-node`. `why=no-read` means neither record was available to identify. With an extended snapshot, absent observation fields mean the history yielded no matching sample. The extended read rotates the same counters once on successful delivery. It adds no SDIO transaction or probe. The emulated completion hook in the 16-frame test went from 1,828 to 1,918 instruction visits when run counting was added. Driver CPU cost on the car remains unmeasured.
  - A reader offering at least 1,740 bytes gets the 1,672-byte history and a `WSR1` trailer. Older reads still see the same 132- or 1,672-byte records. The trailer holds 32 little-endian halfwords in history slot order. The high byte counts the longest run of consecutive peer results with status 3 and ten failed acknowledgments on a single 10 ms tick, capped at 255. The low byte is its tick within the bin (latest on a tie). A zero count means no run. This counts returned results in driver order. It cannot count the chip's internal retries or establish whether a hold occurred.
  - When both 640 ms bins spanning 320 ms either side of onset have closed, `stall_path` adds `runs=<first bin start>/<count>/<tick>/<count>/<tick>`. The start is in milliseconds relative to onset. For example, `-560/9/53/0/0` places the first peak at −30 ms and shows no run in the following bin. Peaks can be outside the stall. They leave `worst` unchanged. The five-minute or final `txq` row adds `run9=<bins reaching nine>/<tagged bins>` for tagged bins that closed between consecutive snapshots with run data and still fit in history. A tag means a station status or an eligible peer result was recorded. Overlapping reads count a bin once. These totals include periods outside stalls. Missing fields mean no usable coverage.
  - **A — phone power save.** A recent `pm=1/…` with a substantial `old`, queued frames and late `good` supports a held frame. Check `age` before using a cached PS bit. **B — attempts exhausted.** `worst=3/<retries>` places an exhausted peer transmission inside the stall. Compare station failures and TCP retransmissions. **C — local TCP wait.** An early `good` with unacked data, a later `due` and an ACK interval around that deadline separates radio recovery from the sender’s backed-off timer. Compare `pic` to see when pictures resumed. Incomplete observations can leave the cause unresolved.
- **A session's end.** `shim_ended reason= detail= quiet_ms=<since the phone's last data byte> tcp=<the connection's TCP state in a lookup at that moment: est, close_wait (the phone's FIN came first), last_ack, fin_wait1/2, time_wait (the car closed first), gone (no such connection: a reset, or both closes done)>` (active wireless only; without live TCP_INFO, quiet_ms uses the last sampled data time if available, else −1). At an active wireless end with a nonempty sample ring and a reason outside the orderly-stop list (`session-stopped`, `control`, `usb-aa-attach`, `wired-session`) one `tcp_end why=<reason> at=<the newest second's sample> secs=<n> backoff=<one character a second> tmo=<tcpi_retransmits> retx=<retransmissions in the second> data_ds=<tcpi_last_data_recv in tenths of a second, a comma list> ack_ds=<tcpi_last_ack_recv> unacked=<tcpi_unacked>` row gives the last 15 s of the per-second ring, oldest first (one character a second: 0-9, a-f, + above 15, - no sample; the lists cap at 999). The first drive's fatal stall had one `driver_state` read and no TCP figure of its last seconds.
- The minute `link` row adds the TcpExt deltas `srto` (TCPSpuriousRTOs: a timeout that F-RTO found spurious), `dsack` (TCPDSACKRecv: the phone reported a duplicate, a retransmission that was not needed) and `lundo` (TCPLossUndo: a loss recovery undone); the car's 3.0.35 has all three (its kernel image's MIB names), a kernel without one leaves the field out. The wireless `resources ... sample=active` row ends with `tcpopt=<ts,sack,ws,ecn: the connection's tcpi_options; - none; ? no answer>`: spurious timeouts are told by timestamps, needless retransmissions by SACK's DSACK. If the socket lookup finishes after activation, the active row shows `tcpopt=?`. The first `link` row written after the options become available carries the value once. For a short session this can be the end row.
- `radio_assoc` cannot carry the phone's U-APSD queues, its maximum service period or its listen interval: the stock mac80211 (compat-wireless of 3.0.35) exposes none of them in the station's debugfs directory (its files: flags, num_ps_buf_frames, inactive_ms, connected_time, last_seq_ctrl, agg_status, dev, last_signal, ht_capa, the rx/tx counters, tx_filtered, tx_retry_failed, tx_retry_count, wep_weak_iv_count; `flags` shows the run-time PS_STA/PSPOLL/UAPSD flags, not what was negotiated). hostapd 2.6's STA listing prints `listen_interval=` but no QoS info.
- `radio_pick driver=stock reason=start-incomplete` records a stock recovery boot. The selector found a committed attempt without a witness that the stock Wi-Fi script reached its ready flag. Recovery preserves the attempt count. The ready witness in `radio/start-ready` is separate from the daemon's phone-traffic confirmation in `radio/confirm`. `radio_pick driver=stock reason=init-incomplete` records the boot that found an attempt left in `initializing` (the selector died or the power went during insmod): it moves that attempt to `state`, counts it, writes `stock=<that boot>/<this boot>` to `radio/start-ready` and starts stock once; the next boot uses the copy again.
The Wi-Fi launcher publishes the same `radio_pick` row for native and shell admission. The optional ARM worker verifies the record, the ready receipt and the two module hashes, makes the preparation durable, and commits the attempt after insertion. Like the shell it reads the stock firmware image beside the modules only for `fw=` and cancels an unfinished read at publication, and it returns the same timing marks for `path_ms=` and `cs=`. A missing worker, missing execute permission or failed preflight uses the shell. Once admission begins, the launcher follows the kernel state through its existing deadlines. A pending initialization keeps the next ignition on stock with `reason=retired-init`.

- **With the diagnostic wl12xx.ko** (CMU TUNE item `radio`; `fwread.c`; the copy itself: `patches/wl12xx_diag.s`). Nothing of this runs with the stock driver: its read-only debugfs node `ieee80211/<phy>/wl12xx/txdiag_v2` exists only with the copy. `radio_pick driver= reason= unconfirmed= fw= [ms=] [path_ms=] [cs=] [cpu1=] retired= fwid=` once per daemon run carries CMU TUNE's selector line for this boot (`/tmp/cmutune-radio`) and its admission record's retirement. The journal labels the selector's `out=` field `unconfirmed=`. On an admitted attempt the count includes this boot, caps at two, and starts again at one after the preceding boot was confirmed. `-` means the count was unavailable. The optional `ms=` tuple is stock-module hash / diagnostic-module hash / unused / durable preparation / durable transition to initializing / diagnostic insmod / unused / durable commit. The launcher appends `path_ms=` to that same row. It measures wall time from the stock wl12xx insertion line through the decision immediately before publication, including both module checks. Their timers start together. Both module digests must match before admission. An independent reader checks the stock firmware and its pin. At publication, a completed successful match gives `fw=stock`. A missing, failed or unfinished check gives `fw=unknown`. The selector cancels an unfinished reader. A literal stock insertion without a worker verdict records `driver=stock reason=selector-unavailable out=- fw=unknown` before SDIO. Older launchers omit it. Durations come from `/proc/uptime` at 10 ms resolution, with `-` for an unavailable or unrun step and a maximum reported value of 999,999 ms. The five `cs=` values count 10 ms ticks from launcher entry to fork, fork to the first module-hash clock (including startup and admission checks), the last timed step to the worker’s final reply, that reply to the launcher wake, and wake to publication (including the accept probe and any stock continuation). The final reply is stamped immediately before its write and exit. When a timeout leads back to polling, the wake is the observation of completion. A missing endpoint gives `-`, and `max` represents the 999,999 ms cap. For example, `cs=10/6/5/6/22` gives 60 ms from the reply to wake and 220 ms from wake to publication. The first four intervals share the 1,749 ticks available before acceptance. Older selectors supply no worker stamps, and older launchers omit the tuple. The launcher also samples the third line of `/proc/stat` at entry and before publication. `cpu1=busy/iowait/idle` reports core 1’s tick deltas (10 ms on the car). Busy includes user, nice, system, IRQ, softirq and steal. An unreadable sample, absent core, out-of-range value or regressed delta gives `cpu1=-`. A high busy share shows that other work or the selector used core 1. Iowait counts idle ticks with pending I/O from any device on that core. Attribution to a particular task or flash volume requires other evidence. The longest launcher report uses 182 bytes including newline and NUL. Including an 11-digit timestamp and the full identity fields, it costs at most 254 of the journal’s 383 bytes. The writer charges the key row’s actual length against ordinary credit. The worker reads the on-chip code-word selectors `0xf7` (psi) and `0xf8` (tim). These reads check the identity of the running chip independently of the selector. The `fwid=` field shows each returned word in hex and a dash for a missing word. If a session ended before identification, a later `radio_identity` row updates the first report. The coexistence gate (firmware word 0x2000991c, bits 11-12) is read through nl80211 testmode (command 45, `WIPHY` + nested `TESTDATA`: TI interrogate with a fixed selector 0xf0-0xf6; the answer must echo command 10, status 1, the field's address and width in a 576-byte child 3, or it is not taken) by a worker process forked per wireless session, so a driver holding its mutex can only stall the worker. The worker keeps none of the daemon's descriptors (a listener, the PTY or a pipe the daemon closes is closed for good); fixed-field requests and periodic power-save reads do not schedule a coordinator wake. Exceptional file reads share one 50 ms budget (`FWR_WAIT_MS`) per coordinator pass. Later answers are handled on a later pass; at a session's end the worker is killed and reaped without waiting, and a new session starts no worker while the previous one is not yet reaped (killed while it waited in the kernel: the driver's mutex is not interruptible), then starts it at the first pass after. The health pass reaps a dead worker while idle and the active loop replaces one on EOF. The worker reads the gate at 2 Hz while a session streams. Queued commands take priority over overdue samples. The coordinator collects answers on its existing wakes. Other fields include the beacon failure streak every 10 s and the device clock, last clear and arm once a minute, only while the latest node record identifies an admitted image (0x100 for stock or psi, 0x200 for tim, masked with 0x300). Each read is timed from the send to the answer. A read over 12 ms or a minute whose p99 is over 8 ms drops the gate to once a minute (`fwread breach=slow` on a per-read transition). The largest read cost is recorded in `fwgate`’s `cost_max_us`. The gate returns to 2 Hz only after two FULL streaming minutes that each had at least one successful timed gate read below those limits; an empty minute, a partial minute, a session-end row and a reconnect do not advance that count, and a breach resets it (a reconnect in SLOW queues its first slow probe). A completed chip read of at least 100 ms, a worker receive timeout, or an explicitly queued request unanswered for 1 s stops sampling for the boot (`fwread breach=<slow|timeout> mode=off`). The coordinator checks every reply’s cost, including errors and late replies, and keeps any eligible gate value. An autonomous send that never returns has no completed cost to check, and the sole worker cannot start another read while it is blocked. The 12 ms / 8 ms soft limits leave about twice the cost of the car's 5.960 ms and 6.364 ms reads; a read holds the mutex the Wi-Fi receive thread needs, so it must stay clearly cheaper than the stall it measures. With recovery a tighter soft limit costs only two slow minutes; the 2 Hz cadence and the 100 ms / 1 s hard bound are unchanged. A p99 breach is reported on the `fwgate` row as `breach=p99`, not as a standalone notice. Rows: `fwgate n=<answered>/<asked> set=<samples with bit 11 or 12> [set_ms=<held time, sample and hold> edges= bits=<1 bit 11, 2 bit 12>: only in a minute with the gate set] [err= to=: only when not 0] clear_ms=<since the last clear> arm_ms=<since the arm, 0 disarmed> bfs=<streak max> mode=<2hz|1min|off> [ready=0] [breach=p99] [cost_max_us=]` records the first sample, each change in `set`, `err`, `to`, `breach` or `mode`, every tenth full minute and session end. Omitted error and timeout counts are zero. The ten-minute and end rows include the largest timed read since the last cost report, including the current sample (zero if none). A change at a cost boundary uses one row. Other fields describe only the sample printed. For minute tables, `minute_observations(lines)` carries just the five change fields from a known baseline in that wireless session. A loss receipt clears that baseline. Older physical rows carry their own minute’s `cost_us=<p99>/<max>`. The read cadence and the stall gate samples are independent of these writes. The `txq min=<minutes covered> n=<completions> res_ms=<median of the 10 s intervals' mean host residence>/<max> old_ms=<oldest outstanding frame, max> st=<status>:<count>,... (only the statuses that occurred, 9 any other) ps=<power-save bitmap>/<status serial advance>/<its age ms>` row is written every 5 minutes and at a session's end (the node gives sum and max per interval, so the "p50" is the median of the interval means); every `stall` row ends with `gate=<one character per gate sample from 1 s before the stall to its end: 0 clear, 1 bit 11, 2 bit 12, 3 both, - a failed sample including an explicit error reply>` (taken when the stall ends and kept with it: the ring holds 64 samples, about 32 s, and the row is written at the minute's end); `peer hlid= aid= ac=<BE>/<BK>/<VI>/<VO> sp=<max service period> wmm=` once per association, from the copy's kernel line at the successful add-peer command (`klogctl` read-all: nothing is consumed from the kernel log). `radio_confirm` once a boot: in a wireless session, with a fresh node read matching the selector's image class and the station's rx and tx bytes both risen between two of the 10 s reads of the same association, the daemon writes CMU TUNE's `radio/confirm` (`boot=<this boot>`, fsync, rename, directory fsync); the selector clears its debt at the next boot. With readable counters the test prices minutes 3–29 of a 30-minute session, including each five-minute `txq` row due in those minutes. Calculated maximum widths on flash are up to 383 B for a physical `stall` row, 77 B for `wlfw`, 186 B for `fwgate`, 256 B for `txq` and 64 B for `fwread`.
- **AP transmission hold**. On the first nonempty firmware queue observed in a socket stall, the daemon can
  ask the worker for one snapshot of the access point (AP) failure timers. This requires feature bit 2 in
  `txdiag_v2` and the fast sampling mode. A busy worker or a pending read skips this opportunity for
  the whole stall. The same cost limits apply.
  Selector `0xf9` reads 64 bytes at the fixed AP state address. On firmware 7.3.10.0.142 the code at
  `0x25cd0` suspends a peer for 1,000,000 microseconds after consecutive unacknowledged attempts.
  The expiry at `0x25dec` clears the timer handle. Removal at `0x25ed4` may leave a cancelled handle
  with the flag rearmed. The worker requires one associated peer and counts only a live handle with a
  cleared flag. No raw handle is logged.
  The optional `hold=from/to/threshold/slot` in a retained `stall` row brackets the read from the requesting
  pass to worker completion in milliseconds after `at`. The threshold counts attempts. Slot 1–8 identifies
  a suspended peer. Zero means no hold observed at that instant and cannot exclude one earlier or later.
  The field is omitted if the read was unavailable, finished too late or would exceed the 39 bytes
  shared with the `fx` values. The hold is independent of the
  power-save samples in `ps=`. There is no new periodic read or change to the firmware.
- **AP failure limit raised** (the cause of the owner's one-second music cuts, private research
  `data-survey-20261218/maxtx18`). The driver gives the chip 100 consecutive failures per peer at every AP bring-up
  (`wl1271_init_vif_specific` 0x14b48 → `wl1271_acx_ap_max_tx_retry` 0x11be8, command 58). At the limit-th
  consecutive failure (`count+1 >= limit`) the chip stops choosing that peer for 1,000,000 µs (0x25cd0) — the car's holds came 80–290 ms after the last success
  while the phone was still sending, so most of each second was the hold itself. Firmware 7.3.10.0.142 reads the
  limit at one place (0x25d2a), for that hold and the MAX_TX_RETRY notice (0x100000, which `hostapd` ignores with
  `disassoc_low_ack=0`); frame retries (10/50), rate, power save and aggregation do not read it. Once a session,
  ahead of the minute's reads, when the chip was identified as the stock image (both `fwid` words), the copy reads
  the hold block (feature bit 2) and reads are not stopped for the boot, the worker: reads selector `0xf9` (role
  +0, which only command 58 writes at 0x25cc0; limit +2; registered peers +10); only over the driver's 100, with
  exactly one peer and a role the driver can make (0–5, `wl12xx_cmd_role_enable` 0x7da8), sends the stock
  12-byte body (8 header bytes, role, 0, le16 65535) through the stock testmode configure (TI command 3, IE 58,
  `wl1271_tm_cmd` 0x1bcac → `wl1271_cmd_configure`, the driver's own function and mutex) with `NLM_F_ACK`; reads
  the block again. A role the chip does not have would make it answer 0xe and the driver queue a recovery
  (`wl1271_cmd_send` 0x7cc4): the role is only ever the one read. The configure branch checks no chip state and
  wakes nothing: the read just before it checked the state ON (0x1bbc0), an AP interface keeps the chip out of
  sleep (`wl1271_ps_elp_sleep` 0xebe0, `wl1271_elp_work` 0xeaa4), and a recovery queued while the state is off ends
  at once (`wl1271_recovery_work` 0x5c28). 65535 holds only after 65,535 failures (u16,
  `count+1 >= limit`); smaller raises (200, 255, 1000) can put a fresh hold right before the phone returns.
  Row `maxtx state=<set|already|skip|fail> why=<-|peer|limit|read|role|ack|readback|timeout|worker> [err=<errno>]
  role=<r|-> was=<limit before|-> now=<limit after|-> ms=<worker time> [late=1]` once a session it was asked (a key
  row). `already`: the same AP kept 65535 (a reconnect); nothing is sent. A refused, unanswered, not-read-back or
  orphaned command (`fail`) is never sent again while this daemon runs; its outcome can be 65535 (the stall rows'
  `hold=` shows the limit). An unanswered command is the same event whichever 1 s comes first: the coordinator's
  (`why=timeout`, then the worker's answer with `late=1`) or the worker's socket (`why=ack err=-110`); both stop
  the boot's chip reads like any request the driver held.
  Undo: the next AP bring-up (a Wi-Fi restart or a reboot) writes the driver's 100; REMOVE leaves no daemon.
  Known cost: a phone gone for about a second or more can now exhaust the queued frames instead of waiting for the
  hold's expiry, so its return waits for the car's next TCP retransmission (the private `LIMIT.md` 1,090 ms case,
  first success +191 ms); the car's returns came 0–300 ms after the hold began.
- **Access point power-save eligibility**. With feature bit 3, selector `0xfa` reads the 24 bytes
  starting at `0x20007b28`. The first word contains the transmit permits and the sixth the registered
  peers (firmware 7.3.10.0.142 at `0xe71e` and `0xddf0`). Only slots 1–8 count. The daemon needs
  one registered peer and no other permitted peer. A zero slot in `hold` and a host backlog at the
  first nonempty firmware sample allow one attempt when the worker answers, within 150 ms of
  the first request. The same cost limits apply and other queued reads take priority. The loop
  keeps its usual wake times. Optional `ptx=from/to/slot/allowed` follows `hold` within the same
  39 bytes. A full set of `fx` deltas usually leaves too little space for `ptx`. Both intervals
  use milliseconds from `at` and must finish before the inferred recovery time.
  At the second read, 0 means the power-save check blocked transmission to this peer and 1 means
  it allowed it. On both stock and `tim`, a power-save poll can permit a single frame while the
  cached `ps` stays set. On `psi` the permit can stay open even after the phone signals sleep.
  Always interpret it as a chip decision. Neither value establishes how long the state lasted,
  whether the phone received the frame or what caused the stall.
- Video continuity, wired and wireless, comes from the `aap_service` preload's state file `/tmp/waa-aac/video` (`waa/aacfix/README.md` "Video measurement"; present only while wireless is installed, the preload is not loaded otherwise), read at each minute sample and at the session's end. All times are the same boot-relative monotonic milliseconds as every other row, and the stock log's clock. Per minute one `video transport= n= idle= lost= in=min/p10/p50/max out=min/p10/p50/max in_lt=<20>/<10>/<run>@<ms> out_lt=… frames=<in>/<out> burst_kib=<kib>@<ms> fmax_kib=<kib>` row (`video transport= state=none`: no usable record, or a record without a play or frame yet; `state=play-only starts=<plays>`: the stock player was played and no frame has arrived yet, a black screen told at the minute rather than only at the session's end; `state=edges`: the preload has no publisher thread (`pub=edges`) and its record is still open, so its frames reach the file only at the deinit: those seconds are not rated here but from the ended record's ring when it is published, older ones as `lost`): `in` counts the H.264 messages that arrived at the stock video push per second, `out` the decoded frames that reached the display sink's pad per second (`out=n/a` when that probe could not be installed); `n` the seconds counted, `idle` the seconds in runs of five or more without any frame on either side during playback, `lost` seconds the preload's 64-second window no longer held (the minute sample came late); `*_lt=a/b/c@t`: seconds below 20 and below 10 frames, the longest run of seconds below 20, and the start of the worst second (its ms); `frames` the totals; `burst_kib` the largest one-second byte total with its second; `fmax_kib` the largest single message; `b500=<frames>/<KiB>@<ms> span=<arrival ms>` the busiest 500 ms of a clock minute (by bytes, shown in the row whose seconds hold it) and the time its frames arrived over. `all=min/p10/p50/max` is the per-second floor over every second of the row, idle ones included, and `zero=<runs>/<longest s>@<ms>` the runs of seconds without an arriving frame, the longest and the second it began (`zero=0` none): a freeze of five seconds or more inside motion leaves the active-only `in=` and `in_lt=` as idle but shows here (frames on both sides of the run; its `video_gap` row's context says whether bytes still arrived). The newest second before a silence was published by the preload at its first frames and is never corrected: it counts in `frames=` but stays out of the floors. There is no phone-side clock in these rows: the stock receiver stamps each frame with the CMU's own time of day when its work item runs (`VideoDataWorkItem::run`, adv14 E01), so the preload's "phone" timestamps are the receiver's dequeue times and are not written (rows before this build carried them as `step=` and the second `span` figure; read those as CMU times). Rates and the worst second use only whole monotonic seconds within accepted stock playback. A stall across a second boundary splits between the two. The first three minutes' wireless `video_secs` rows include partial playing seconds, mark an intervening pause with `-` and end at the last playing second. For older frame files without matching Play and Stop records, the daemon uses the observed first and last frame times. For each of the preload's ten longest arrival gaps over 100 ms one `video_gap sid= at=<ms of the frame that ended it> ms=<gap> size=<that frame's bytes> before=<frames>/<KiB in the second before the gap began> after=<frames>/<KiB in the second from that frame on> key=<1: an IDR or SPS among them> quiet=<ms since the last message of 32 KiB or more before it, −1 none>` row, written once when its following second is complete, at most three a minute (the longest first) and the rest at the end. Its context (wireless sessions only; a wired row has none) is taken from the daemon's per-second ring (72 s) at the first minute sample after the gap ended, kept with the gap and written with its row even when the row waits for a later minute or its first write was refused by the log budget (it is tried again while the gap is still among the ten; a gap pushed out of them before its row was written is not written and frees its place, so the context of later, longer gaps is never crowded out); each of the three seconds is printed only from a sample of that very second (`-` otherwise), and nothing at all for a gap that no sample of its seconds covers. Whether a gap is a still screen (the phone encodes only when the screen changes) or late delivery is read from the gap's context, not from a timestamp: `kbps` near 0 in the gap's seconds means nothing was on the air (the phone sent nothing, or its window was closed waiting for our acknowledgements: then `tmo` (RTO retransmissions in progress) or `rtx` above 0 and a growing `rto` point at a stalled reply path); `kbps` well above 0 means data was arriving and a frame was not yet complete or not handed on (look at `rxq`: bytes received but not yet read by the receiver). The daemon's own per-second samples of that time follow (`video_gap_context`, `resources.c`): `ps=<0|1> bt=<0|1> st=<s>` the power-save and Bluetooth bits of the latest `driver_state` read (every 10 s) and that read's time relative to the gap in seconds (negative: before it), then for the second that holds the gap and the two before it (oldest first, `-` no sample): `kbps=` the bytes arriving on wlan0 in kbit/s, `tmo=` the receiver connection's timeouts in progress (`tcpi_retransmits`: RTO retransmissions of its oldest unacknowledged segment), `rtx=` its retransmissions in that second (both timeouts and fast retransmits), `rto=` and `rtt=` its retransmission timeout and smoothed RTT in ms, `una=` its unacknowledged segments and `rxq=` its receive queue in bytes (received, not yet read by the receiver). The TCP fields come from `struct tcp_info` (INET_DIAG_INFO) in the same per-second inet_diag answer that gives `rxq` (no extra read; the kernel copies 104 bytes more), kept with the other per-second values in a 72-second ring, so they are the values of the gap's own seconds even though the row is written at the next minute sample (3 to 63 s later); the host-wide `to=`/`fr=` stay on the minute `link` row. A gap longer than three seconds has its earlier seconds outside these three. A gap older than the ring has no such fields. If sampled and space permits, `idle=<cpu0>/<cpu1>` gives the per-core idle percentages for the second containing the gap. The minute `cpu` row gives the fuller breakdown. At most 180 bytes (H9 added `idle=`), cut between fields and kept whole with the gap; the longest row stays under 384 bytes (`test_video_gap_context_fits_the_row_at_the_largest_values`); and `video_out_gaps sid= at=<ms>/<gap>,…` the same for the display side. At the end `video_session transport= sid= ended= starts= frames=<in>/<out> bytes= keys= fails= frame_max= in_gaps=<over 100>/<250>/<500 ms> in_max=<ms>@<at> out_gaps=… out_max=…@… first_ms= last_ms= probe= vdrop=` (or `none`: no new record). When the phone's Bluetooth link drops while its Wi-Fi session goes on (the PTY closes: `wpp=DISCONNECTED`, the dial held as `session-live`), the same fields are written once as `video_hold transport= sid= …` (or `none`) and synced at once: the CMU can lose power before the receiver ends the session (upload cmu-20261219-_OXH boot 0018: power gone 47 s or more after `wpp=DISCONNECTED`, no `shim_ended`, `video_session` or `finish`; in the same daemon.log the receiver's `disconnected` end came 2.4–94 s after it, and one session went on for 47 minutes after it to a `stop-marker` end). It is the state at the drop, not the session's total: a session that goes on still ends with its own `video_session`, which a reader prefers; read `video_hold` only for a session without one. Like `video_session` it reports the newest record not yet reported in this daemon run, so after a same-boot daemon restart a session without new video can show the earlier record (`ended=1`, its `sid`). The sync blocks the main loop like the minute sync (the car's `logw` maxima reach 1.6 s), so a dial that comes back at that moment is held or re-offered that much later. `vdrop=` the decoder's display drop of that record (`waa/aacfix/README.md` "Decoder display drop": `off` switched off, `miss` the decoder has no such property, `error` not done, `-` the session made no decoder, `?` an unreadable value). A session record runs from the first frame after the stock player's deinit to the next deinit (`sid`); `starts` counts the stock player's plays (a resume closes no gap). How to read it: a long `video_gap` with a matching `video_out_gaps` entry and a normal `before` arrived late (phone or link: compare that minute's `link` and `radio` rows); a display gap without an arrival gap was decoded or shown late on the CMU; a gap whose `after` second is large with `key=1` after a long `quiet` is a scene change (a burst of large frames). The display side is the frame handed to the sink (`mfw_v4lsink`, `sync=FALSE`), not the panel's refresh. The output count includes pictures admitted by the probe. Intentional catch-up discards are counted in `d=` below. With `vdrop=off` (the preload switches the decoder's QoS drop off, wired sessions of a wireless start included) admitted outputs plus catch-up discards should track inputs over a session; rows before it (v1.6.4 and earlier, or `vdrop=` other than `off`) show the stock decoder's drop of every 8th picture, `out`/`in` about 0.875 (the first drive, 2026-11-24: `frames=45815/40082`). The `irq` rows' `VPU_CODEC_IRQ` is not a frame count (2026-11-23 parked session: 5,550 interrupts against 2,427 rendered frames). The stock log's single `render fps` line is the sink's total over its running time including pauses and cannot place a stutter.

A trailing **`o` means paired by order** on every `lag=` field. On a minute row the layout is
`lag=minute/p50/p95/max/stretch/peak/unmatched/ordered/stampedo`. For example,
`lag=2/71/191/204/1234/13/0/193/193o` records 193 order estimates. All 193 sink buffers carried
a timestamp different from the NONE written at the stock push. The 95th percentile was 191 ms,
the longest span over 100 ms was 1,234 ms, and the peak was 13 pending frames. Multiply the clock
minute by 60,000 for its start in boot milliseconds. Times run from stock push entry to display-sink
hand-off. A silent decoder loss can bias the whole tuple with zero unmatched. If the decoder releases
a held picture when the next input arrives after a quiet reset, that hand-off can appear only a few ms late.
The unmatched count includes inputs forgotten on resumption. Older seven-number FIFO tuples get the
same `o` marker and have no ordered/stamped counts.

The optional `d=drops/run/before/after` belongs to the same clock minute as `lag`.
A newer decoded picture confirms each discard. Its callback determines the clock minute. For
the longest consecutive run, `before` and `after` give the FIFO depths recorded when the first
and last discarded pictures retired their input entries. Seven discards from a bunch of eight add 10 bytes
(` d=7/7/8/1`). The suffix `!p` records a failed push, `!u` an output without input,
and `!t` the 100 ms recovery timeout. With zero drops the field is five bytes
(e.g. ` d=!t`). The daemon writes the cause on the transition minute and the session end row.
Earlier snapshots can carry a bare `!` with no recorded cause.
Later minutes and revisions omit a marker already written. The player stays in pass-through
until deinit ends its record.

A daemon sample writes the completed clock minutes. The end sample includes the last available partial
minute. A later tuple for the same clock minute supersedes the previous publication. A second due tuple
or one too wide for the 383-byte row uses a separate `video lag=...` row (`video transport=wired lag=...`
in a wired session).

On measured rows, omitted `transport` means wireless. Omitted `idle`, `lost` and `zero` mean zero.
Omitted `out_lt` repeats `in_lt` when the output floor is present. When all rated seconds are active,
`in` also gives the `all` floor. `kib=burst@time/largest` gives the largest one-second byte total and
single message in KiB. The final component in `b500=frames/KiB@time/span` is the arrival span in ms.
On `video_gap`, `lag=3021o` is the estimated delay for the input ending the gap. On `video_worst`
it belongs to the paired hand-off nearest the reported second boundary. Missing event matches leave
the field absent. SAVE LOGS copies the rows into `wireless/daemon.log` or its rotated segment and
checks the archive bytes on readback. [Preload measurement details](../aacfix/README.md#input-to-sink-delay)

### Short video arrival gaps

`video_short <min> <hist> <sample>` is one row per observed boot-clock minute per player
record. All three fields are unsigned base36. `min*60000` is the interval's start in
monotonic milliseconds; a reader adds it to each `sample` offset to get a gap's end time.
The daemon waits for a publication in a later minute or an ended record before writing
the row. A minute whose histogram is all zero writes no row; a missing row means no
usable published histogram or no surplus left at the writer (see below). The last four
clock minutes fit in the preload's ring.

The eight `hist` characters are the counts in the inclusive bins 96–99 / 100–101 /
102–103 / 104–112 / 113–124 / 125–149 / 150–199 / 200–250 ms, one base36 digit each
(0–35). If a bin reaches 36 the field begins with `A` and the wide form follows with
exactly two base36 digits per bin (high digit first, `00` for zero), up to the
producer's 625-per-minute cap; a reader reads `A` plus sixteen digits, two at a
time, and never a shortest-form digit. The adjacent bins show the shape
around the stock 100 Hz reorder timer's nominal 100–110 ms hold. 111–112 ms allows
a little scheduling delay. With millisecond timestamps, a nominal 102.4 ms beacon
interval appears as 102 or 103 ms. The reorder timer can land in that same bin: the
histogram alone cannot attribute an individual gap in 102–103 ms to either mechanism,
while 100–101 ms is below the beacon and 104–112 ms above it. Both mechanisms and later
stages can move an interval outside their nominal ranges.

`sample` is up to four comma-separated base36 offsets from the minute in time order,
or `-` when there are no 101–250 ms gaps. Each eligible interval has the same chance
of remaining in the reservoir regardless of duration; the seed is a multiplicative
hash of the minute, so a small boot minute does not always evict the same arrival.
An individual sample's duration is not repeated in the journal row: the histogram
carries the bin distribution. The samples can be matched to independently timestamped
releases on the same boot clock. Use the adjacent `link` rows' `hfp`, `ps` and `ps2`
sample counts with the latest `radio_assoc rxba` observation at each end. The link and
histogram intervals have different boundaries, so compare stable stretches and treat
transitions or missing samples as unknown.

No aged counter appears in the row: omission means unavailable. In the stock
3.0.35 kernel VM, `function_profile_enabled` and `kprobe_events` are absent and
`perf_event_open` fails with errno 38 (ENOSYS), so there is no in-kernel call
counter to read. Function tracing with `parent_ip ==` on
`ieee80211_release_reorder_frame` does work: with a synthetic hole it printed
three calls from the aged site (`reorder_release+0xc0`) and none from the
in-order site (`+0x100`). Its measured cost is small: 20,000 reads of a stock
sysfs parameter took a median 63.1 ms with `current_tracer=nop` and 70.1–72.4 ms
with function tracing (about 0.35–0.47 microseconds more per read), the trace
buffer is 16 KiB per CPU, and a bounded read of a 17,760-byte minute trace took
less than the 10 ms clock resolution. But the tracer and filter are global: if
the recorder exits without its cleanup, tracing stays on with the filter. One
aged hole also emitted three release-helper calls sharing a timestamp, so a raw
line count is not a hole count. This build therefore changes no kernel state:
an independently captured, parent-filtered trace is needed to count and time
aged releases.

`video_short` is a surplus-funded measurement. Its separate **384 B** budget
starts empty and refills only with credit the full 33 KiB ordinary bucket would
discard, after the stall-path budget is full. Admission requires the ordinary
bulk floor plus the writer's 384 B line buffer, and leaves 64 B in short credit
for a receipt. The largest documented form is 69 B, so it needs 133 B of
short credit. The default wide fixture writes 63 B including timestamp and LF.
The largest compact forms use 68 B with a four-character minute and 69 B with
a five-character minute.

A refused candidate writes no `log_rate_limited` row. The four-minute
preload ring can retry it, and `short_overflow n=<refused minutes>` counts a
minute once even if a later retry succeeds. The receipt spends the same credit
at teardown and waits for a later teardown if that credit cannot pay. A
missing row can also mean that the preload published no usable histogram.
When ordinary traffic stays near the limit for many minutes and the ordinary
bucket never refills to full, the stored short credit buys about four rows.
Histograms then stop until the ordinary bucket is full again. Revisit funding
if a real drive has a refusal count far above the roughly 6–8 seen in these
drives. A fixed slice of the existing refill for one row per minute would
address sustained starvation.

The measured road-mix fixture sends its candidates through
`note_measurement()` and covers **29/29 minutes after refill**, 29/30 overall.
The busy three-gap fixture writes its histograms in **4/30 flush minutes**.
The older boot 85 and 87 journals predate the histogram bins. To estimate
admission, replay their recorded rows through the real storage writer at the
original timestamps and before each video flush offer a 69 B synthetic
candidate for the last completed boot minute, plus the current minute at
teardown. Retry eligible candidates in the same four-minute window. The
gap-count proxy is the recorded delta above 100 ms minus the delta above
250 ms. With a candidate at all 53 flushes, the 384 B writer admitted **49/53**
on each boot (**48/52** regular flushes plus the end). It counted **6** and
**7** refused minutes respectively, including retries that later succeeded.
Four candidates per boot ultimately stayed missing. Regular minutes with any
recorded 101–250 ms gaps had coverage **47/51** and **45/49**. Minutes with
40–120 such gaps had coverage **44/44** and **10/13**. Offering candidates only
for the nonzero proxy gave the same regular gap coverage and refusal counts.
The admission and coverage results matched at 384, 409 and 1,536 B, including
when the replay added 600 B of ordinary traffic at each flush.

With complete aged-release coverage, frequent gaps with zero aged releases rule out
the host reorder hold for those gaps. Similar numbers of releases and gaps, a peak
in the nominal timer range, and both disappearing during a call support the timer
explanation. The power-save sample counts help check the competing explanation.

### Video start rows

`video_start p=0 c=7 in=s7+8,l5,M1,S1,S1,S1,S1,S1` is a synthetic example. The row timestamp is
Play entry in monotonic milliseconds. `p` counts decoded callbacks between Play and the first
input. `c` counts decoded callbacks observed from the first input until the trace closes.
Timed redelivery adds zero. Incomplete probe coverage makes this count a lower bound.
Older rows omit `c`. Each comma-separated entry describes one of the first eight inputs in arrival order.

| Field | Reading |
| --- | --- |
| `s`, `m`, `l` | Under 256 B, 256–4095 B, and at least 4096 B. No decoded callback before the next input. |
| `S`, `M`, `L` | Same sizes. At least one new decoded picture reached the sink probe during that interval. |
| `u`, `v`, `w` | Same sizes. Probe coverage was incomplete, or the Play ended before the next input closed the interval. |
| Digits after the size letter | Distinct decimal NAL types in ascending order, joined by `+`. Four or more types use eight hex digits with bit *n* set for type *n*. A dash means framing or type unknown. |
| `p=-1` or `in=-` | Pre-input coverage was incomplete, or the Play ended with no inputs, respectively. |

In the example, the decoder supplied no output between the configuration and IDR pushes or
between the IDR and the first P slice. Its first output arrived after that P slice. The six
uppercase entries and `c=7` show that one interval contained two callbacks. A missing IDR
picture and a decoder running one picture late can both give `c=6` with the same entries.
The stock path provides no frame identifier.
A separate configuration repeat would occupy another entry. Parameter sets sent with the IDR
would appear together as `5+7+8`.

Starts are key rows. The reader retries a refused row at its next sample and remembers the last
admitted Play time in tmpfs across daemon restarts. The road budget prices five starts per half
hour at up to 133 bytes apiece, including an 11-digit row timestamp and newline.

### Driver input row

`input n=15 first=54/206 frames=22/1 shown=22/1 shown_n=15 late=0 missed=0 win=8 worst=...`

At each daemon minute or session end, `n` counts newly completed one-second
episodes starting during this transport's session. `missed` is the change
between publications of the preload's boot-lifetime counter for observations
skipped when the video lock was busy. A receiver restart starts a new counter.
At a session boundary or after a daemon restart, the delta can be attributed
to the neighbouring minute or session. A nonzero count means episode coverage
is incomplete. A minute with neither completed episodes nor a counter delta
emits no row.
`first` gives median/worst milliseconds to the first video arrival.
`frames` and `shown` give median/minimum counts at the stock push and display
sink. Medians select the lower middle observation. A missing first picture
ranks last and prints as −1. `shown_n` counts episodes with sink coverage.
Only those episodes contribute to `shown`, which is −1/−1 when `shown_n=0`.
`late` counts episodes without an arrival by 500 ms, including empty
windows. `win` is the configured video acknowledgement limit for the publishing
process from its startup state, or −1 if unknown. The phone's instantaneous
outstanding credits and receipt of the input are unobservable here.

`worst` holds up to three comma-separated tuples, ordered by longest first
wait, then fewest arrivals, then earliest input. Each tuple contains
`start/first/hand/arrivals/handoffs/arrival_gap/sink_gap/link`. Times and gaps
use milliseconds. Start is absolute CMU uptime. First and hand are relative to
start. Hand measures the first admission of that arrival or a later serial of the same player
record. It is −1 if none reaches the sink within the window. A sink count or gap of −1 means unavailable.

The two link characters give a detected stall overlapping the window and a
sampled outbound TCP retransmission respectively. A character of 1 means the
monitor saw the event, 0 means it had covering samples with no such evidence,
and ? means insufficient coverage or a counter step straddling a boundary.
An active retransmission timeout sampled inside the window also counts.
Stalls include short detected intervals outside the minute's longest-stall list.
Wired rows carry `transport=wired` and `--` for the wireless link.
This measurement identifies neither the control pressed nor the first changed
map image. [Stock input and picture probes](../aacfix/README.md#driver-input-episodes)

- Export both log segments after the matched intervals, oldest first (`daemon.log.1`, then `daemon.log`). Also export `/tmp/smevents.txt` for service-manager ping and reset evidence. Keep comparisons within the retained timestamps.

**Worked minute.** Suppose the wired aggregate CPU deltas sum to 12,000 ticks with 7,200 idle plus iowait. Busy share is 40%. Wireless with the same total and 6,840 idle plus iowait is 43%, a 3 percentage-point increase across the CMU. If aap_service used 480 user and 78 system ticks in 60,000 ms at 100 Hz, it used 9.3% of one core. A wlan0 RX increase of 30,000,000 bytes in that minute gives 4 Mbit/s. Check the next few matched minutes at the same workload. A repeatable 10-point CPU increase would exceed the VM estimate of 0.5–4 points and merits investigation, especially if drops, retransmits or SM ping delays also rise. RSS that keeps growing after repeated teardowns or a `memory_end` row merits stopping the trial. CPU share is an operator measurement.

**What the logs can and cannot tell.** The stock receiver dropped a silent TCP peer after about five seconds in the VM. An accept followed by a disconnect at that interval is compatible with a silent peer. When the Mazda time service supplies no time, the verifier falls back to 2017-01-01 on wired and wireless paths. A later-issued phone certificate can then fail during TLS. Correlate the receiver's certificate-time message, phone traffic and SM events before attributing either failure to radio load. Projected video and on-road responsiveness require direct observation.

### Voice-link row (`call_link`)

`call_link st=3 lt=2 ti=12 w=2 lat=12 eff=2 pk=038d role=0 mode=0`

The parameters of the hands-free voice link that are in force. The stock HCI trace cannot show them, because
it loses the events that carry them. The stock Bluetooth stack keeps the result in its own memory, so the
daemon reads it there: read-only, through `/proc/<pid>/mem` of the stack process, on the wireless second.
The car's kernel gives that file to root without ptrace and without stopping the process. Nothing is loaded
into the Bluetooth process and nothing is written to it. The reader checks the handle in memory. The peer's address and name are never fetched, and no handle, address or name is written to the journal.

| Field | Meaning |
| --- | --- |
| `st` | State of the stack's one voice-link slot: `0` free, `2` a request is pending, `3` connected, `4` disconnecting. A row with a state other than 3 has no other field |
| `lt` | Link type as requested: `0` SCO, `2` eSCO |
| `ti` | Interval between voice packets, in slots of 0.625 ms (12 = 7.5 ms). eSCO only |
| `w` | Retransmission window in slots: the room for repeats of a lost packet (2 = one repeat, 4 = two). eSCO only |
| `lat`, `eff`, `pk` | What the car asked for or accepted with: longest latency in ms, retransmission effort (`0` none, `1` for power, `2` for quality), allowed packet types as the HCI bit mask in hex |
| `role` | The car's role on the phone's Bluetooth link: `0` central, `1` peripheral |
| `mode` | That link's power mode: `0` active, `2` sniff |

A row is written when the state or the tuple changes, and only after two looks a second apart agree: a
call is two to four rows (`st=0` once per stack process, `st=3 ...` at the start, another `st=3 ...` if the
phone renegotiates, `st=0` at the end), 14 to 72 bytes each before the timestamp. One connected link writes
at most eight rows. A row the log budget refuses is written at the next second.

The hands-free settings S3 and S4 differ in the window: `ti=12 w=2` against `ti=12 w=4`. The row is also a
second call-state source: `st=3` is the stack's own statement that the voice link is up, with no delay from
the audio path (`hfp=` on the `link` row follows the audio device and opens about a second later).

Limits:

* The stack does not store the air mode or the packet type in use. With the stock packet mask an interval
  of 12 slots at 64 kbit/s means 60-byte packets, which only 2-EV3 carries.
* `ti` and `w` are absent for a plain SCO link (the stack stores other event bytes in their place) and when
  the two bytes are not an even interval with an even window inside it.
* The two packet lengths are never fetched. Until a "changed" event arrives their place holds a byte of the
  phone's address and its device class, and for a voice link they say no more than the interval.
* `lt` is the type of the request. A requested eSCO link that came up as SCO still reads `lt=2`.
* The reader runs only during a wireless session. A call outside one writes no row.

`call_link n/a why=<cause>` ends the reading for that stack process: `hash` (the mapped library file is not
the pinned stock `libbluego.so` of NA 74.00.324A, or could not be hashed), `map` (no such mapping, or no ELF
header at its address), `read` (the memory could not be opened or read; process exit is one possible cause), `range` (values that
cannot be, in two looks running). A new stack process gets one new attempt. The daemon runs on.

The places in the stack's context were each filled by the stock handlers under qemu from events with a
value of its own per field (`waa/tests/daemon/calllink_stack.c`, part of `run_arm.sh`); the list is at the
top of `calllink.c`.

### Automatic BT Sniff control (`bt_sniff`, `bthf_call`)

`WAA_BT_SNIFF` (default `1`; `0` disables) is a product feature, not a test build. During a wireless
session the daemon reads the stock Bluetooth stack's seven ACL entries and the single link's role and mode
from the pinned `libbluego.so` snapshot (see `call_link` above). A phone that stays in Active mode (0) for
a whole drive has a much higher transmit-expiry rate and more short video gaps than one in Sniff (2).

When the single ACL link stays Active for 60 s, the HFP service has been connected for 180 s, A2DP has been
closed for 15 s, phone book and messages (PBAP/MAP) are closed, the stock BTHF `CallStatus` has shown
`0 0 0`, no ACL entry is busy, the voice slot is empty and no hazard occurred in the last 30 s, the daemon
sends one stock BDS `SendCommand` opcode 27 value 1 (`com.jci.bds`, `/com/jci/bds`, signature `u(ay)`,
payload `27, 12, 1`). Two distinct fresh ACL observations of Sniff arriving within 10 s of the actual send
time confirm it (the same cached sample is not counted twice); the timeout is checked before a late
second sample is adopted. After a confirmed Sniff is woken back to Active, the controller
re-requests after 6 s of Active (not the initial 60 s hold), with at least 30 s between successful
requests. There is no total request cap: only three consecutive unconfirmed requests stop the controller
for that session, and a confirmation resets that failure count. A refused send (nothing was delivered,
e.g. a pending HMI message or an unavailable bus) is retried after 60 s and does not consume an
attempt.
A reply timeout is logged as `sent=unknown` and is never resent in that session.

The service bus is opened first; immediately before the message the guard is rechecked against fresh ACL
memory, unread HMI input (socket or libdbus queue), call state, service state, the regular sample gap
(more than 3 s since the tick), the same link identity and the hazard window. A release is sent only when
the freshly checked mode is Sniff (2), never when the link has already become Active. The CallStatus
parser reads only the three integer fields; the two call-number arrays are never copied, logged or stored.
`bthf_call state=<n> c1=<n> c2=<n>` is written on change only.

Safety is fail-closed and remembers transient events between the one-second checks. Any call state, HFP
departure or reconnect, reopened A2DP/PBAP/MAP profile, HMI bus loss, BCA/BTHF owner change, ACL identity
or link change, or sample gap over 3 s sets a hazard flag and resets the Active hold; the 30 s safe window
runs from the last unsafe sample. The link identity (process, birth time, slot) is fixed at the first
valid Active sample, and a change or a link that disappeared and reused the same slot starts a new Active
hold. If Sniff was requested and a hazard appears, the daemon waits for the same link to be safe for 30 s
and then sends one release (`27, 12, 0`) unless the link has already returned to Active after the 10 s
confirmation window. A refused release is retried after 60 s (at most three); a release whose reply is
timed out is logged `sent=unknown` and never repeated. The daemon never sends during a call, a
busy/voice-occupied ACL, an unknown or stale sample, or on another link's identity. A BTHF owner change
clears only the call state; an HMI/BCA loss also forgets the change-only BCA caches so the services can
be observed again. Rows: `bt_sniff phase=on|confirmed|fail|restore|off|done|end ...` and
`bt_state mode=<m> active_ms=... hfp=... call_seen=... hazard_ms=... block=<reason> phase=<n>` (key
rows). `bt_state` is written when its state signature changes (at most 30 change rows a minute) and at
least once every 60 s, including after the controller has stopped; `block` names the first unsatisfied
condition (`no-acl`, `links`, `busy`, `voice`, `role`, `mode`, `call-unknown`, `call`, `hazard`,
`profiles`, `services`, `active`, `hold`, `rewake`, `cooldown`, `retry`, `done`, `attempts`, `ready`, or
the control phase `confirm`/`on`/`restore`). Session end clears the automatic controller; the phone's
normal Bluetooth power mode remains.

## Integration values and parked-trial assumptions

| Setting | Default | Readers and purpose |
| --- | --- | --- |
| `WAA_STATE` | `/data_persist/waa` | Daemon. Private state including the generation listener receipt, credentials, markers, snapshots and append logs |
| `WAA_BDS_XML` | `/data_persist/waa/BdsConfiguration.xml` | Daemon matches this exact value in BDS argv. Launcher passes it to BDS as an argument |
| `WAA_DIR` | `/tmp/waa` | Daemon and jciAAPA shim. Control FIFO, log and state. Supply the same path to both processes |
| `WAA_AP` | `/data_persist/waa/ap/ap.sh` | Daemon spawns this foreground AP helper, with `lib.sh` alongside |
| `WAA_AP_IP` | `192.168.53.1` | Expected listener IP on wlan0 and local DNS address (host .1 in the /24). Keep stable within a generation. The joined gate selects loopback for its isolated radio commands. |
| `WAA_AP_RUN` | `/var/run/waa-ap` | Daemon and AP shell share the volatile journal, child logs and ready/session files. Shell default is `$WAA_VAR_RUN/waa-ap` when that override is set; the native guard receives the resolved directory in argv |
| `WAA_HMI_BUS` | `unix:path=/tmp/dbus_hmi_socket` | BCA connection and BTHF call-state signal |
| `WAA_BT_SNIFF` | `1` | Automatic guarded BDS Sniff control during wireless AA sessions. `0` disables rows and requests |
| `WAA_PROC` | `/proc` | BDS identity and resource samples |
| `WAA_WLAN_SYS` | `/sys/class/net/wlan0` | Interface counters, the phy and its coexistence switch |
| `WAA_DEBUGFS` | `/sys/kernel/debug` | Where a wireless session mounts debugfs when `/proc/mounts` lists none |
| `WAA_SERVICE_BUS` | `unix:path=/tmp/dbus_service_socket` | Guard connection to BLM NMS |

Service 16 advertising, the phone's RFCOMM observation lag, device-ID stability across pairings and on-car radio, CPU and media behavior remain parked-trial checks.

## Build and test

From the repository root:

```sh
make -C waa daemon
make -C waa test
waa/ap/tests/run.sh
waa/tests/daemon/run_arm.sh
```

Build outputs are `waa/build/waa-daemon` and `waa/build/arm/waa-daemon`. Host compilation uses libdbus development headers and the system libdbus runtime. The Makefile also recognizes this project's extracted Ubuntu development-header cache. Override `DBUS_CFLAGS` and `DBUS_LIBS` for another layout. The ARM runner uses the m3 sysroot, Cortex-A9 softfp, QEMU and stock rootfs; it checks the glibc symbol floor and returns 77 for missing private inputs. The host and ARM gates execute the production daemon and its self-selected guard with real private-bus traffic. The test substitutes privileged kernel interfaces, radio commands, BCA, NMS and the shim peer. [Daemon test coverage](../tests/daemon/README.md)

## Stream mode (v3 — the ladder that WORKS)

SPEC3 (`aac3-20261123/SPEC3.md`) decides this section; SPEC2's daemon rules that it does not replace
still stand. The owner's order is that compressed audio WORKS. A rule that quietly ends in `stock`
after an innocent event is the same failure as shipping it off, so the daemon **judges on media
received, not on wall-clock**, lets the decoder prime, treats each Start as a fresh observation, and
needs two distinct boots for decoder strikes. Two wireless PCM votes can lower the mode within one boot, and one qualifying guidance-only session can lower it.

There is ONE playback path for AAC: `own decode pipeline → rescue PCM player`. The stock AAC player is
never fed; there is no handoff, no switch and no stock verdict. The preload's state keeps `switch=0`
and `switch_why=-` as constants for the parser, and `path` is only `none|own|pcm`. A decoder failure
rebuilds the pipeline once; a second failure before any PCM publishes `verdict=aac-dead` with
`verdict_why=<own-build|own-error|own-noout|own-stall|not-routed>` (or the older `he-aac`,
`unknown-player`). After a verdict the preload still tries a fresh pipeline at each later Start but
patches this process's remaining advert to PCM-only, so one bad boot costs at most one session. Mode
`aac` is an **AAC-only media advert** (the preload patches the codec-list getter to `[AAC, 0]` before
the first session; guidance/voice/system stay PCM). INSTALL writes `aac` only after the on-car decoder
self-test passed for this build; the one-line marker is
`/data_persist/mx5-aa-dr/waa/aac-selftest` (`pass ms=… bytes=… build=<daemon digest prefix>`).
Nothing ends a running session on a mode decision: only the NEXT start changes mode.

### Who judges a session (principle 6)

When the state file `/tmp/waa-aac/state` carries `path=` (not `-`) **or any `own_units=` key**, the
preload judged that session. The daemon's older counter rules — `aac-error`, `aac-oversize`,
`aac-no-config`, `aac-bad-config`, `aac-not-playing`, `aac-push-wait`, `aac-unknown-player` and the minute
check — **do not apply**. The `derived-no-connect` misses still count while no path is in use (`path`
none or `-`, no `own_units`, no PCM bytes): the preload publishes `path=none` at every offer, so a session
the phone never CONNECTED looks like that (adv17 C9). A miss counts at most once per boot: the
mode file's second line names the boot of the latest miss (`misses=<n> boot=<id>`), so lowering needs
an accepted-never-CONNECTED wireless session on two DIFFERENT boots. A saved `misses=<n>` without a boot
id (the previous format) is unproven: the first new loss rewrites it as one miss of this boot. A wireless session clears the
saved count the moment CONNECTED is seen (a durable mode write then, not at the session's end, which a
power cut never reaches); a clear whose write fails or falls inside the write backoff stays due and is
retried at the early and minute samples while the file still holds that same miss. A
`derived-no-connect` lowering written in this boot is revoked when a later attempt of the same boot
CONNECTS in an aac start (the shim's `xml=derived stream=aac`) and the file still says exactly `stock
why=derived-no-connect`: mode `aac` again, one synced key row `stream_connect_revoked session=wireless`
(memory only, like the `no-media-setup` revocation; a true advert failure never reaches CONNECTED). Only the preload's `verdict=` (through
the strike rule below), the `phone-pcm` rule and the `no-media-setup` rule (below) can lower the mode. `aac-dead`, `aac-he` and
`aac-unknown-player` are verdicts, each recorded as one strike under its own `verdict_why`; the
`aac-unknown-player` counter rule above remains only for a state with no path. Priming is allowed: 3
good units with zero PCM and six seconds elapsed keep `aac`. The older rules remain only for an
adapter that reports no path. Wired sessions are judged for verdicts like wireless ones, but are never
connection misses and never `phone-pcm` votes, and a wired HEALTHY end does not erase the wireless
`pcm=` run either (it writes the surviving count back). The daemon reads the whole state line into 2048
bytes (the preload's line is at most 1,519 bytes with every counter at U7/L10 width, gate case SW, and
a maximum-width fixture here), and copies every word at its longest width: `verdict=aac-unknown-player` is 18 characters,
`own_sched=2/16>other>fail` 15 and `own_aff=0xffffffff` 10. A word that did not fit would otherwise read
as another verdict, or as no verdict at all. A stale verdict of a dead producer gets one
`stream_verdict_stale gen=<pid> sess=<n>` row per session instead of silence.

### The strike rule in plain words

The verdict is not a switch. It is a **strike**, recorded only when the state's `gen` is the running
`aap_service` pid and its `sess` is the session the daemon is watching — an old verdict from a dead
process cannot undo a fresh INSTALL. The poll (once a second) and the session end use the same test.

- A strike file `/data_persist/mx5-aa-dr/waa/aac-strike` holds ONE line:
  `n=<1|2> boot=<boot id> pcm=<0..2> why=<reason of the latest strike>`. `n` is the strike count,
  `boot` the boot of the last strike, `pcm` the run of consecutive wireless PCM sessions, and `why`
  the reason that produced the latest strike (an older file without `why=` is still valid and reads as
  `-`). A per-boot tmpfs flag
  `/tmp/waa-aac/strike-recorded` makes the recording idempotent: one strike per boot, and a daemon
  that starts with the flag already there adds nothing.
- On a fresh verdict: if the stored boot differs from this boot, increment `n` (up to 2); on the same
  boot keep `n`. Write the file and the flag, and log
  `stream_verdict why=<verdict_why> first_why=<reason stored for the previous strike> strike=<n> at=<verdict_ms> session=<wireless|wired> win_units=<n> win_out=<n> own_nz=<n> own_nz0=<n> dev_nz=<n> act_ms=<ms> gen=<pid> sess=<n> commit=<ok|fail>`
  (one format: `commit=fail` when the strike write failed; no row while a failed write is backed off).
  One `log_sync()` follows the row (timed into `logw`, `verdict_log_sync_failed errno=` if it fails): its
  numbers are on no other row and the 1 s poll writes it between minute syncs. `stream_lowered` and a
  lowering `stream_setup` are written at the early or minute sample, which the sample's own sync follows; a
  lowering newly committed outside such a batch (the poll's retry after `commit=fail`, a lowering first
  written at a session end) gets one `log_sync()` of its own after its rows.
  `own_nz` is the non-zero PCM handed over to the rescue player after its activation in this Start
  (accepted or refused by the stock push);
  `own_nz0` is the non-zero PCM decoded in this Start. Together they tell the two `not-routed` cases
  apart (activated versus never activated). They are on this row rather than on `stream-aac2`: a
  16-byte `own_nz0=` there would make that row 385 bytes and cut `sample=minute`.
  Both the per-boot flag and the "lowered" mark are set only after their write succeeded; a failed
  strike or mode write is retried with a growing backoff (2 s, 4 s … 60 s), never once a second. A
  durable `n=2` with the mode still `aac` (a cut between the two writes) is completed at the next
  daemon start (the strike and mode replacements fsync the file and, after the rename, its directory;
  the 1 s poll reads the strike file again only after it changed, not every second) with one `stream_selftest_repair mode=stock why=aac-dead n=2` row, without a self-test.
- `n=1` keeps mode `aac`: this boot's later sessions still get PCM-only from the preload, but a reboot
  gets another chance. Only `n=2` **on a different boot** writes `stock why=aac-dead`.
- A healthy AAC session clears the strikes at the MINUTE sample as well as at the session end (file
  removed, one `stream_strike cleared` row once the unlink succeeded, never one per minute). A drive
  normally ends with the unit losing power, so no session end ever runs; without the minute clear any
  two verdicts on two boots would keep the feature off for good. The cleared count is kept in memory for
  the rest of THAT session (its producer gen/sess): a verdict later in the same session counts from it (a
  fault that appears late in every session would otherwise be strike 1 on every boot and never 2; adv17
  C11). When that session ends the memory is forgotten: a later, separate session's fault starts from
  nothing, as does every later boot. Health under v3 is ALL of: `path=own`,
  no verdict, `first_write_ms ≥ 0` (sound reached the media device), `own_units ≥ 141`, `resc_ok > 0`,
  and `own_pcm ≥ 141 × 4096 / 2` = 288768 bytes in ABSOLUTE terms. The old ratio term
  `(own_units − own_drop)` is gone: the preload's drop counter mixes units that were and were not
  counted as fed, so the difference can reach zero and let one decoded buffer clear a routing debt.
  A decoder that keeps producing a small fraction over a long session is the preload's "four
  short-lived pipelines" verdict, not the daemon's business. The preload's `C.own_pcm += n` counts
  EVERY decoded buffer, including units later discarded to keep the newest audio (`own_skip`).
- INSTALL clears the strike file and the tmpfs flag; REMOVE removes the marker, the strike file and
  the flag. INSTALL's failed clear stays a warning: failing the whole install for one stale tmpfs flag
  would leave the owner without the update, and the file holds evidence of a real decoder failure. The
  residual risk is stated plainly: if an old `n=1` survives a failed clear, the first fresh verdict of
  the next boot counts as strike 2 and lowers the mode.
- A verdict whose `gen` is not the live producer, or a second verdict in the same boot, records
  nothing. The strike line is parsed into temporaries and the WHOLE single line is validated (count
  0..2, boot-id token, `pcm` 0..2, optional `why` token, no second line) before anything is published;
  any malformed record reads as zero strikes and is rewritten (`stream_strike unreadable reset=0` or
  `write=failed`). That is the safe side: a false zero can cost one more session of fallback, while a
  false strike would turn compressed audio off for good.

`phone-pcm` needs TWO wireless sessions in a row with fresh PCM **bytes at the AAC-only sink** and no
AAC unit. `pcm_bytes` is a process counter read as this session's delta; the preload adds to it before
it builds the rescue player, so a session whose rescue player could not start (and whose `rescued`
stays 0) still votes. The summary row calls such a session `media=pcm`. The count lives in the same
strike file's `pcm=` field. One session is not evidence of the phone's choice; wired sessions never
count. The second one writes `stock why=phone-pcm`, at that session's first minute sample (the
run is capped at 2 there as at the end; a drive normally ends in a power cut, so no end runs). At the
minute and at the end alike the vote is written first and the mode only from the durable `pcm=2`
(one writer: a denied vote leaves `pcm=1` and `aac`), and a
durable `pcm=2` that a cut left with the mode still `aac` is finished at the next minute sample or
daemon start with one `stream_selftest_repair mode=stock why=phone-pcm pcm=2` row. A later wireless session with AAC units
(`own_units > 0`, or AAC received but never fed, `own_rx > 0`; no PCM in the AAC sink) breaks the run and sets `pcm=0`
(only that field: decoder debt stays) at the early sample, a minute sample or its end, whichever sees it first, even when that session was
not healthy enough to clear a strike. Connection misses (`derived-no-connect`) are also wireless-only
in every branch, including when the adapter's state file is unavailable.

Two cost/correctness details of the 1 s verdict poll: the per-boot flag is checked BEFORE the
`fresh_verdict()` `/proc` lookup, so after a strike no `/proc` walk happens for the rest of the boot
(the host fixture counts 50 walks before, 0 after); and when `aap_service` restarts (a new `gen`) the
watched session number starts again at 1, so a verdict in the new process's first sessions is not
mistaken for a stale one.

### Rows and keys

One row per offered session (wireless or wired):

`stream mode=<aac|stock|-> xml=<derived|stock|-> media=<aac|pcm|none> aac_frames=<n> aac_err=<n> aac_starts=<n|-> playing=<0|1|-> next=<aac|stock|-> why=<reason|-> own_fail=<reason|-> misses=<n> aac_bytes=<n> pcm_bytes=<n> audio_ms=<n> gap200=<n> gap1000=<n> gap_max=<ms> gap_at=<ms|-> push_wait=<n|-> wait_run=<n|-> [xml_why=<reason>] [write=failed]`

`xml_why` is the shim's published reason for serving the stock attribute file (`mode-stock`,
`derived-absent`, `derived-unsafe`, `derived-corrupt`, `derived-mode`, `source-changed`,
`mode-absent`, `mode-invalid`, `unknown-path`);
it appears on the row whenever `xml=stock`, and a stock start never rewrites the mode, so it shares
the row's one tail field with `write=failed`. `own_fail` is the preload's reason for its latest
pipeline failure in this session (`-` when none).

`aac_frames` is `own_units` on the own path (that path never feeds the stock player). For `path=own`
the idle stock player's EOS/parser errors are **not** a decoder fault: `aac_err=0` on the `stream` row
and the raw counter in `idle_err=` on the second measurement row. The arrival fields are evidence,
never a fallback: `aac_bytes`/`pcm_bytes` payload bytes, `audio_ms` the summed time between pushes
(average kbit/s is `bytes * 8 / audio_ms`), `gap200`/`gap1000` gaps of at least 200 ms / 1 s, `gap_max` and
`gap_at` the longest gap and the ms of the push that ended it. `push_wait` counts -2 stock-push
answers and `wait_run` the run at the end.

The full path evidence is written at each minute sample (a drive that ends with the CMU going down has
no finish row, and the state is on tmpfs) and at the session end. Two rows are used because one would pass the writer's 383-byte cut. At the preload's real saturated
widths (U7/L10; `test_no_row_can_be_cut`) the maxima are `stream` 374, `stream-aac` 383,
`stream-aac2` 369 and `stream_verdict` 211 bytes. `own_skip` is on the FIRST evidence row and
`own_fail` on the `stream` row: on `stream-aac2` another key would pass the cut and lose
`sample=minute`, so `own_nz0` shares the verdict row with `own_nz` instead.

`stream-aac gen=<pid> sess=<n> advert=<aac|pcm|stock|-> path=<none|own|pcm|-> own_units=<n> own_pcm=<n> own_skip=<n> own_first_ms=<ms|-1> own_err=<n> own_wait=<n> rescued=<n> resc_ok=<n> resc_wait=<n> switch=<0> switch_why=<-> verdict=<-|aac-dead|aac-he|aac-unknown-player> verdict_why=<-|own-build|own-error|own-noout|own-stall|not-routed|he-aac|unknown-player> offer_why=<-|slot-unarmed|selftest|advert> session=<wireless|wired> [sample=minute]`

`stream-aac2 gen=<pid> sess=<n> verdict_ms=<ms> own_drop=<n> own_cpu_ms=<n> first_write_ms=<ms|-1> win_units=<n> win_out=<n> xrun=<n> own_q_max=<n> own_rebuild=<n> stop_ms_max=<ms> dev_nz=<frames> own_nz=<units> own_sched=<policy>/<prio>[>other][>fail] own_aff=<mask> idle_err=<n> session=<wireless|wired> [sample=minute]`

On `stream-aac`, `stream-aac2` and `stream-aac3`, minute rows omit `sample=minute` and wireless minute rows also omit `session=wireless`. Wired minute rows retain `session=wired`. Full early and end rows keep their original tags. The full end forms of the first two rows can be recognized by `own_wait` and `own_sched` respectively.

The minute forms leave out the constants `own_wait`, `switch=0 switch_why=-` (stream-aac) and the
session's `own_sched`/`own_aff` (stream-aac2, written at the early sample and the end); the bytes pay for the
changing fields of the minute `stream-aac3` (DECISIONS-MEAS H3, adv17 C4).

Definitions (SPEC2's additive keys plus SPEC3's; `gen` is the `aap_service` pid and `sess` its 1-based
session count): `resc_ok`/`resc_wait` are accepted/refused rescue-player buffers, `rescued` is EVERY
buffer handed to it (own-path buffers included), `own_drop` units dropped to bound the appsrc queue,
`own_cpu_ms` the own pipeline's per-session thread CPU, `own_first_ms` the first unit to first own PCM,
`first_write_ms` the first unit to the first media-device write, `switch_why` (always `-`) and
`verdict_why` the reasons that decided, `win_units`/`win_out` the evidence window, `xrun` `-EPIPE`
write errors, `own_q_max` the largest undecoded-unit backlog, `own_sched`/`own_aff` the decode
thread's policy/priority and affinity as observed inside the task. SPEC3 adds `own_rebuild` (pipeline
rebuilds in this session), `stop_ms_max` (longest synchronous Stop this session, in ms), `dev_nz`
(non-zero frames at the media device this Start) and `own_nz` (units' worth of non-zero PCM **handed over
to the rescue player** after its activation in this Start, accepted or refused, after c242069). The Start-scoped
`own_nz0` (non-zero PCM decoded in this Start, whether accepted or skipped) is read as an absolute
and logged next to `own_nz` on the `stream_verdict` row: activated versus never activated are the two
`not-routed` cases. `sample=minute` marks the minute snapshot.
`own_skip` is decoded PCM units discarded to keep the newest audio (per session); `own_fail` is the
reason of the latest pipeline failure (per session, `-` when none).

**Which keys are per session and which are lifetime.** The preload's `C` struct lives for the whole
`aap_service` process; its `S` struct is zeroed by `session_open`. The daemon reads `S.*` keys as
absolute values and `C.*` keys as deltas since the previous session end (`base`). A key in the wrong
class shows zero or a stale difference in session 2 of one process.

| Lifetime `C.*` — read as deltas | Per session `S.*` — read absolute |
| --- | --- |
| `starts`, `wrapped`, `errors`, `push_fail`, `oversize`, `no_config`, `bad_config`, `pcm_media_players`, `pcm_media_pushes`, `aac_bytes`, `pcm_bytes`, `audio_ms`, `gap200`, `gap1000`, `adts`, `push_wait`, `pcm_starts`, `slot_moved`, `reactivated`, `defaulted`, `unknown_media_pushes`, `unplayed`, `own_units`, `own_pcm`, `own_err`, `rescued`, `own_wait` | `sess`, `gen` (string), `verdict_ms` (absolute boot-clock timestamp of the latched process verdict), `resc_ok`, `resc_wait`, `own_drop`, `own_cpu_ms`, `first_write_ms`, `win_units`, `win_out`, `xrun`, `own_rebuild`, `own_q_max`, `stop_ms_max`, `own_first_ms` (latency), `own_skip`, `own_fail` (string) |
| **Start-scoped — absolute, reset at each AAC Start** | `dev_nz` (non-zero device frames), `own_nz` (`S.nz_act / UNIT_PCM`, handed over after activation, accepted or refused), `own_nz0` (`S.nz0 / UNIT_PCM`, decoded in this Start) |

`pid` detects an `aap_service` restart (the base is cleared). Stamps and word values
(`verdict`, `verdict_why`, `offer_why`, `own_sched`, `own_aff`, `asc`, `advert`, `path`, `switch_why`)
are never subtracted.

When the adapter took part in an AAC offer a third row follows:

`stream-repair media_player=<aac|pcm|both|none> slot_moved=<n> reactivated=<n> armed=<0|1|-> offer=<aac|stock|-> first=<aac|pcm|-> defaulted=<n> asc=<hex|-> unknown=<n>`

Other events:

- `stream_selftest <the marker line> mode=<aac|stock|-> why=<mode reason> strike=<n> pcm=<n> strike_boot=<same|other|none> strike_why=<reason>`
  — one row at every daemon start (`(absent)` when there is no marker). `mode=`/`why=` are the saved
  stream mode and its reason, so a later stock-only drive can still explain a lowering whose deciding
  row rotated away. The strike record follows: `none` when there is no file, `same`/`other` when its
  boot equals or differs from this boot, and `strike_why=` the reason of the latest strike. A count
  carried from an earlier boot is now visible in one row. The daemon makes and validates the private
  0700 `/tmp/waa-aac` itself before claiming the repair token (the car starts it before `aap_service`)
  and removes leftover `*.new.<pid>.<n>` mode/strike temps at startup. A stale/missing marker in an aac start makes ONE low-priority child re-run the real script
  (at least 30 s after boot, with the execution budget armed only after that wait); it waits for the
  child's own exit until the absolute deadline and kills the process group only at expiry. A pass line
  plus a normal exit is a pass — reading `pass ms=1530 bytes=581632` is NOT a reason to kill the child.
  The script self-bounds at ~15.3 s; the hard bound is 20 s.
- `stream_selftest_result <pass|fail> why=<reason|-> ms=<n> bytes=<n> [next=aac]` — the child's
  published result, including the new marker's measured ms/bytes in the same boot.
- `stream_selftest_repair mode=aac next=start` — with mode `stock why=selftest-timeout` and this
  build's `fail why=timeout` marker, the daemon re-runs the test once per boot; a pass writes `aac`
  for the NEXT start (the current start remains stock), and only after its own pass marker was
  written (a failed marker write leaves the mode stock and announces nothing). The opposite pair, mode
  `aac` beside this build's non-pass marker, is re-tested like a stale marker. A current-build **pass** marker together with
  `stock why=selftest-timeout` (a cut between the marker and mode writes) is completed from the marker
  without another self-test, and only when both derived AAC XMLs are present. `mode=stock why=aac-dead
  n=2` is the same row for a durable second strike completed at startup.
- `stream_setup media=<codec|none> guidance=<codec|none> cov=<ok|lost> session=<wireless|wired>` or
  `stream_setup n/a why=<open|read|lost|absent> session=<wireless|wired>`
  — a key row, once per session of an AAC-only advert (`advert=aac`) in an aac start: which audio streams the phone
  set up. The stock receiver logs `::ADSINK_CB::` `Setup callback for StreamType=AAP_AUDIO_STREAM_MEDIA.
  CodecType=<n>` and the same for `GUIDANCE` at session start, long before any music (seconds after
  `projection_activated` in the owner's logs). The receiver prints this INFO line on every stock boot (its
  start-up log preference enables INFO for its modules), and only for codec 1, 2 or 4.
  The daemon FOLLOWS the live stock log (`WAA_OEM_LOG`) from the session's TCP accept (a wireless session; a
  wired one from its detection): at the offer, and again at the accept (an offer can wait minutes for the
  phone while the log rotates every 17-64 s, and the Setup lines come seconds after the accept), it holds
  the file open at its current end; the 1 s poll (from the activation) reads what was appended (at most 256 KiB a tick, up to the size seen at
  the tick's start, a partial last line carried over). The stock logger (`process-log` under syslog-ng)
  appends in chunks of up to 1 KiB and, past 512 KiB, archives `log` into `log_NNNN.tar.gz`, advances
  `count.bin` and removes `log`; the next chunk creates a new file. So a rotation cuts mid-line, the held
  descriptor still reads the old file to its end, and the follower then reads the new file from its start
  (the line split across the two files is joined). Coverage is `lost` when continuity cannot be proven: the
  file truncated in place, `count.bin` not exactly one step on at a rotation (a file never read), an open
  or read error, the tick unable to reach the end by the deciding sample, no offer of this session
  seen (the daemon started mid-session), or the log absent at the follower's start with `count.bin`
  unreadable (the first file found cannot be proven the first since then). Nothing is paired by time: within the followed range of THIS
  session, was a media Setup seen (before or after the guidance line), was a guidance Setup seen, with
  which codec. The receiver's stdout reaches the log in flushed batches (in the owner's four archived
  sessions 0.5, 4.7, 11.4 and 51.5 s after `projection_activated`), so "guidance without media" is never
  decided sooner than 5 s after the guidance line was read. The row is written at the early sample when
  guidance was seen (with media, or 5 s old), else at the first minute sample that has read a line (up to
  the third; a guidance line younger than 5 s waits for the next minute); then the follower stops.
  `n/a why=absent`: neither line by the third minute sample.
  The rule: a WIRELESS session (a wired one may be another phone: it writes the row, never lowers),
  coverage `ok`, guidance seen, media not, NOTHING of media at the preload in this session
  (`own_rx`, `pcm_bytes`, AAC or PCM Starts, units, pushes all zero: any media arrival vetoes), advert and
  mode file `aac` → `stock why=no-media-setup` (one `stream_lowered why=no-media-setup` row), from the next
  start and sticky until INSTALL like `phone-pcm`; "no music played" cannot produce it. A failed mode write
  keeps the confirmed lowering pending and is retried at the following samples until it succeeds; each
  retry, and the session's end, first applies the media veto to the freshest state (media arrived: the
  pending lowering is dropped).
  Revocation: a phone may set media up lazily. When a wireless session of the SAME boot later shows media
  arriving (own_rx, PCM bytes, a media player Start, read by the 1 s poll, which stays armed for this)
  while its state says `advert=aac` (PCM under a stock advert proves nothing about AAC media), or the
  session's end state shows it (media after the last poll, before the end row is written),
  the mode goes back to `aac` with one synced key row `stream_setup_revoked session=wireless`. The memory
  of "lowered by no-media-setup in this boot" (a failed read of the mode file keeps it, the next poll
  tries again) is the daemon's only: after a daemon restart within the boot,
  or on a later boot, the lowering stays until INSTALL. Media set
  up with any codec, `cov=lost` or `n/a` changes nothing. If the receiver's INFO logging were off, or the
  line's format differed, both samples read `n/a why=absent` and the rule cannot rescue a guidance-only
  phone (its music stays silent until TURN OFF). Cost: one small read a second while following (the stock
  log grows about 12 KB/s in a session), no new timer.
- `stream_strike cleared|clear=failed|unreadable reset=0` — the strike file was cleared by health (`clear=failed`: its
  unlink or wired rewrite failed; tried again at the next sample) or rewritten after damage.
- `stream_dirsync failed what=<strike|mode>` / `stream_dirsync ok` — the directory-sync rule: a strike or mode
  replacement (or the clear's unlink) is done the moment its rename (unlink) is visible, for every decision
  of the daemon (counts, latches, lowering, revocation, rows). Its directory fsync only makes it durable:
  when that fails, one `failed` row; the directory is synced again at the 1 s poll and the minute sample
  with the write backoff (2 s doubling to 60 s), and one `ok` row when it succeeds. Nothing is counted or
  written again. A re-run child's failed directory sync dies with the child (its row stays).
- `stream_mode_write_failed why=<reason>` — at most one attempted mode write and one row a second;
  the mode file's temporary name is unique to the writing process, so the coordinator and the re-run
  child cannot unlink each other's staging file.
- `stream_lowered why=<reason> session=<wireless|wired>` — an older counter rule in a state with no
  path, written at the minute sample. A verdict mid-session uses `stream_verdict` instead.

**Video offer.** Match the shim’s `create-session xml=derived mode=aac why=ok` or the daemon’s
`stream mode=aac xml=derived` to the adapter’s `stream-repair offer=aac` to identify a derived-copy
boot; the shim’s `fps_trial used=60|30` says which copy (60 fps first, 30 fps as its fallback).
If the adapter reports `offer=stock`, its `stream-aac offer_why=` explains why it opened the 60 fps
live file even though the shim chose the copy. `media=pcm` and `advert=pcm` can occur after the
derived file was opened, with its video offer still in use. `next=stock` takes effect on a later start.
The `video` rates count frames per monotonic second, and the `lag=` tuple times actual frames in
milliseconds at either offer. There is no added journal row.

**Reading a session.** Start at `stream mode=` for what the shim chose and what the next start will
run (`next=`). Then read `stream-aac`/`stream-aac2`: `path=own verdict=- own_units≥141 resc_ok>0
first_write_ms≥0 own_pcm≥288768 switch=0 switch_why=-` with a minute row and an end row is the
healthy compressed session (its `rescued` includes the own PCM; `stream` says
`media=aac aac_frames=<own_units>`). `own_drop` is not part of that test. `own_rebuild=1` says the pipeline was rebuilt once in this
session; `own_rebuild` above 1 with a verdict means it failed again. `path=pcm rescued=<n>` with no AAC
unit in TWO wireless sessions means the phone sends PCM: the mode then says `stock why=phone-pcm`.
`verdict=aac-dead verdict_why=own-noout|own-stall|own-build|own-error|not-routed` is a strike with its
evidence in `win_units`/`win_out`, `dev_nz`, `own_nz` and `own_nz0`; the second strike on another boot
writes `stock why=aac-dead`. A `stream_verdict` row names the reason, the strike count and the evidence;
the mode file keeps the canonical reason `aac-dead` while that row keeps the specific verdict_why. The
time is the same monotonic clock as the row's leading number. The daemon never creates `stream-mode`
(absent = stock).
Gates: `make -C waa test-stream test-storage`, the packaging modules for INSTALL/TURN ON, the ARM
daemon build and `waa/tests/daemon/selftest_live.py` with the real script under the stock ash. The
e2e cases `E2-aac`, `E2-aac-noout`, `E2-aac-pcm`, `E2-aac-wired`, `E2-aac-fail` and `E2-aac-repair`
drive the rows through the stock receiver with the real preload (the e2e harness has no real player:
the receiver gate proves the audio path). `E2-aac-repair` asserts what the SHIM offers at the next
start after a timeout repair (`xml=derived stream=aac xml_why=ok`, one AAC-LC media sink), not only
that the mode file says `aac`.

## Thin-stream TCP during a wireless session

`tune.c` (fps-20261123, fable REPORT A1). The CMU's replies are a thin stream: one acknowledgement per video frame,
with a window of 4 stock, 8 as INSTALL normally sets it (see `projection_activated vwin=`). Linux repairs a lost segment after three duplicate acknowledgements
or the retransmission timer (200 ms and more), and the phone's video waits as long. When projection becomes active
the daemon reads `/proc/sys/net/ipv4/tcp_thin_dupack` and `tcp_thin_linear_timeouts` (kernel since 2.6.34; the car
runs 3.0.35), writes the two values to `$WAA_VAR_RUN/waa-tcp-tune` (default `/var/run`, a tmpfs on the car), and
only then writes `1` to both. Rows:

- `tcp_tune thin=1/1 was=<dupack>/<linear>` at activation, right after `projection_activated`;
- `tcp_tune n/a why=absent|unreadable|read-only|note|write` when a file is missing or refuses a write, or the note
  cannot be written; a `write` failure after both opens attempts rollback and keeps the recovery note if either restoration fails;
- `tcp_tune restored=<dupack>/<linear> why=<reason>` with the `finish` reason at session end and at every stop
  (`sigterm`, `stop-marker`, `quiesce`, …), `exit` for a stop path that skipped `finish`, or `previous-daemon` at
  the next daemon start of the same boot (including the launcher's stop invocation) when a killed daemon left the
  note; `tcp_tune restore=failed …` keeps the note for the next start.

The `link` rows between `tcp_tune thin=1/1` and `tcp_tune restored=` ran with the options. `to=` and `fr=` on those
rows are the CMU's system-wide timeouts and fast retransmits: the expected change is fewer `to` per minute and more
`fr` relative to it. The options are system-wide, but they act only on a connection that loses a segment while
fewer than 4 are in flight. During a session that is the receiver's connection on wlan0 (the phone is the AP's only
station); the other TCP on the unit is loopback between local processes, which loses nothing, and the D-Bus buses
are unix sockets. A USB network link (eth1, CarPlay's USB NCM) present at
the same time would get the same faster repair. Tests: `tests/daemon/test_tune.py` (fake `/proc` root through
`WAA_PROC`, the note through `WAA_VAR_RUN`).

## Session-start window

`swin.c` (ROWS-BRIEF 2026-12-06, first-start stall). For each stall in a session's first minute it should tell
whether the phone's radio was away, the phone heard the car but sent nothing, frames were lost both ways, or the
car held data it had already received. Diagnostic only: nothing the phone receives changes, no stock process is
touched, and the driver gets no new reads.

- **Window.** From each `tcp_accepted` (the first accept of a session, and every reconnection's) for 60 s. An
  activation accept of the same session does not open a second one. Every 100 ms, on the coordinator's own wake,
  one sample goes into a fixed RAM ring (600 × 15 bytes). The window closes at 60 s (fixed), at every end of
  the session (`main.c` `finish`, whatever ended it: the receiver, the daemon's own redial teardown, a stop) or at
  the next accept. A close only stamps its time and counters and queues the rows in RAM (48 KiB); the loop then
  writes one queued row every 50 ms, and only while no window is open, so no end, accept or handoff waits for a
  batch of writes; at the daemon's exit the rest is written at once. During the window the coordinator wakes ten
  times a second; those wakes do not count as the timeout that re-reads the receiver's state file.
- **Sample** (15 base-62 characters `0-9a-zA-Z`, `-` not read, the top value means "this or more"):
  `d a u t x qq mm | pp y rr f`. From one INET_DIAG exact lookup of the receiver socket (INFO + MEMINFO):
  `d`, `a` the time since the phone's last data byte and last ACK (100 ms units), `u` the car's unacked segments,
  `t` the running retransmission timeouts, `x` new retransmissions since the previous sample, `qq` the receive queue
  and `mm` the receive memory (KiB, rounded up). From the station's mac80211 debugfs counters, deltas since the
  previous sample (absent before the projection's activation, when the station is known): `pp` frames received
  from the phone, `y` duplicates among them, `rr` the car's retried frames to the phone, `f` frames the car gave up
  on. A pass that came too late for a slot leaves `.` in it.
- **Self-limit.** A sample costing over 2 ms of CPU (or 20 ms of wall time, a blocked read), or the window's
  samples over 1 % of a core after its first second, stops the station part for the rest of the boot
  (`b=off:<cpu|wall|share>@<slot>`; later windows `b=off:...@boot`). The first sample counts like any other.
  At accept, a worker walks `/proc/net/tcp` once. Pairing and sampling continue during the walk.
  The socket columns show `-` until the coordinator has the connection. Activation reuses this lookup
  and can request another if the first found no connection.
- **Rows.** `swin n=<window> i=<first slot> v=<samples>` (22 per row);
  `swin_end n= at=<accept ms> act=<ms to activation|-> end=<time|session|new|exit> slots=<sampled>/<due>
  cpu=<sum us>/<max us> wall=<max us> find=<found -1|0|1>:<worker CPU us>/<worker wall us> ru=<process CPU ms over the window>
  b=<on:<reads>|none:0|off:...>
  ns=<TCPDSACKOldSent>/<TCPDSACKOfoSent>/<TCPTimeouts>/<TCPDSACKRecv> at the accept, nsd=` the same at the
  close minus `ns`.
  In `find`, 1 means found, 0 means the walk found no connection, and `-1:0/0` means no result was available at close.
- **Early stalls.** Each `stall` of at least 500 ms starting within 90 s of the accept, and each one the 100 ms
  samples saw from the activation on the socket reads already made (the phone's last data stood still for 400 ms
  of samples and moved on at least 500 ms after it: `end=sample`; the once-a-second detector can miss one under
  about a second, and its own row replaces the samples' for the same time) (12 per session; more are
  counted as `stall_air n= over=`) keeps the existing 10 ms history of the diagnostic driver around it (500 ms
  either side): `stall_air n= at= ms= end= k=<row>/<rows> b=<bins>` (rows of up to 280 characters). Each 640 ms bin
  is `<offset ms from at>` then `?` (no read covered it), `-` (no record) or `:<good ticks, 16 hex>` (the 64 ticks
  with a clean car->phone exchange, tick 0 lowest), `~<ms>` when the read saw only part of the bin, `r<result>`
  unless the worst completion was clean (sev<<24 | retries<<16 | status<<8 | tick), `m<details>` (`.` between;
  `m` is no hex digit, so it cannot run on from the result) and
  `p<peer PS>.<status offset ms>.<oldest frame ms>` when the firmware reported the phone's PS bit in the bin.
  The last field is `-` when the driver saw no pending frame. A measured age can be zero. The daemon writes the row
  once the history covers it (or 25 s after the stall, or at the session's end with what exists);
  without the diagnostic driver `history=n/a why=<legacy-132|no-node|no-read|no-bins>`. The `stall` and
  `stall_path` rows are unchanged.
- **Allowance.** The rows spend only their own allowance (`storage.c` `log_window_grant`: 48 KiB burst, 2 B/s),
  never the event credit, borrow or surplus; a window or stall that does not fit is dropped whole and counted
  as `refused=<n>` on the last row of the next one granted (no row of its own). A session start costs about 10 KB (28 sample rows and the end row) and
  0.6–1 KB per early stall. Ten hours of the allowance are priced into each log segment (above).
- **Reading.** `tools/daemon_rows.py` `windows(lines)` decodes the samples per slot and the stall bins, keyed
  by (daemon start, window): the numbers restart at 1 with each `startup` row. The
  decision per stall (phone away, phone hears but silent, loss both ways, car holds data) is in the research
  analyzer `private/research/first-start-stall-20261206/rows_decide.py`.
- **Cost.** One sample under qemu-arm (the car's libc, `tests/daemon/run_arm.sh` → `swin_cost.py`) spends about
  40 µs of CPU, about 25 ms per window. The reads take no driver lock: the station files are mac80211's generic
  debugfs u32 attributes (only the open file's own mutex), and INET_DIAG's `tcp_get_info` takes no socket lock on
  the car's 3.0.35.
- Tests: `tests/daemon/swin_test.c` (encoding, self-limit, RAM-only window, queued rows, allowance, stall
  rows), `test_storage.py` `test_session_start_window_rows` (the daemon's own resources code against a fixture
  session with a held, a lost and a silent stall), `test_session_start_window_cost`,
  `test_spent_window_allowance_keeps_every_reconnect_row` and `test_stall_air_reader_reads_the_writer`;
  `test_daemon.py` `test_session_start_window_looks_the_connection_up_once` and the redial teardown's end.

## Playback history

`music_air n= at= ms= end=zero|data k=<part>/<parts> b=<bins>` uses the `stall_air` bins above.
Here `at` is the **end**, not the start. `zero` is the longest run of all-zero device writes
reported in a completed `agap` record (`at` = record start + `z` offset, `ms` = run duration).
`data` is a comparison sample: the first eight socket stalls per wireless session lasting at least
one second, with a retransmission timeout observed and incoming data resuming. They may overlap
zeros or fall outside playback. Match to arrival gaps and check playing time before comparing.
Neither a zero nor a stall proves an audible cut; a missing completion does not rule out a send.

The daemon looks back four seconds and forward half a second, requesting one extra 10 ms tick
on each side for rounding. It uses the existing snapshots only. A recent event waits for a
covering read, up to 25 s from `at` or until the session ends. The first minute still stays in
memory until the start window closes. Bins starting before wireless activation and uncovered
bins show `?`. Records first published after the final read may have only `agap`; they cannot
use a later session's history. `tools/daemon_rows.py` → `windows(lines)` → `music` marks a
window `complete` only if all parts and the entire requested interval are present.

The independent allowance is 48 KiB plus 3 B/s. A separate 12 KiB queue drains behind startup
rows at the same one-row-per-pass limit. Refusals count on the last part of the next admitted
playback item (`refused`); without another grant that count is lost. Tests: `test_agap.py`
replays observation delays against synthetic driver records, `swin_test.c` checks timing,
session and credit boundaries, and `test_storage.py` checks controls and retention.

## Video window

`vwin.c` logs one row per offered wireless session and decides the next CMU start's `video-window`
(`waa/aacfix/README.md` "Video window"):
`vwin state=<window=n|stock|mismatch|error|-> file=<n|stock|-> frames=<n|-> starts=<n|-> connected_ms=<n> next=<n|stock|-> why=<reason|-> misses=<n> [video_pid=<n>] [excused=<finish reason>] [write=failed]`. A failed write leaves the previous file in force; `next` is the proposed value.
`frames` and `starts` are this session's video frames and stock player plays (`video.c`
`video_session_count`: the preload's video record at CONNECTED against the one at the end; unknown (`-`)
when the record never changed from CONNECTED to the end (an earlier session's record left as it was, no state
file at either end: the preload's publisher may not have run, so this is no "no frames"), when the state is
unreadable, was there at CONNECTED and is gone, or records were skipped; also unknown while the record is
still open (`ended=0`) and either the preload publishes only at play and deinit (`pub=edges`: its frames are
not in the file before the deinit) or it shows a play and no frame whose publication (the play's: a frame
would publish a newer one) is less than 5 s old at the end read, by the state file's modification time
against the wall clock (never set on this car): the car's first frame came 0.11–0.27 s after a play and a
play can come moments before an end (the video focus came 11.3 s after connect once, 0.35 s another time),
so such a session had no measured chance to show a frame. An ended record (the deinit published it) counts
at once; `video_pid=` when the record belongs to another
`aap_service` process than the patched one (the pid in `/tmp/waa-aac/vwin`), unjudged). Judged only when the
preload patched this start, the file still asks for a window, the session reached CONNECTED and the counts
are known:
- a frame arrived: the window stays and the short-session count clears. A CONNECTED session of
  15 s or more also clears that count, including a session whose no-video evidence selects stock below;
- the stock player was played (the HMI gave AA the video focus) and no frame came in a session CONNECTED
  for 15 s or more: `stock` with `why=vwin-no-video`, whoever ended it;
- no play in such a session: not judged. On the car (cmu-20261123-f7c4, v1.6.3) the player was made and
  played only at the HMI's video focus, 11.3 s after AA_CONNECTED, and its pipeline reached PLAYING 0.27 s
  after the play (the first frame); a drive on the stock screen has no play at all;
- the stock player was played and no frame came in a shorter CONNECTED session whose end was not excused: a miss (a phone that drops the session at the video setup answer); two in one
  daemon life (one CMU start) write `stock` with `why=vwin-short-no-video`. A short session without a play (a
  handshake retry, an early Wi-Fi drop, a session that ended before the stock side first played) or an excused
  end counts nothing. Excused (`vwin_excused`, the row's `excused=`): the owner's stop (`stop-marker`,
  `sigterm`), a USB takeover (`usb-aa-attach`, `wired-session`, `connect-mode-mtp`), and the daemon's or the
  service's own shutdowns (`quiesce`, `control`, `service-stop`, `drain-stalled`, `fifo-loss`, `shim-restarted`,
  `shim-identity-changed`, `shim-state-unavailable`, `bds-restarted`, `low-memory`, `hold-overflow`,
  `bca-owner-changed`, `hmi-disconnect`, `ap-lost`). Judged: the phone's or the link's ends (`disconnected`,
  `session-stopped`, `start-timeout`, `start-error`, `pty-drop`, `link-closed`, `phone-status`, `phone-silent`,
  `wpp-error`). The count is kept in memory only, never in the file (a window that breaks
  video fails every session of a start; short sessions days apart never add up); a `misses=` line an earlier
  build left in `video-window` is ignored.
The running start never changes; the daemon never creates the file. Gate: `make -C waa test-vwin`.

## Stock radio and diagnostic measurements

Wireless Android Auto uses factory Wi-Fi firmware. The AP starts on channel 6 and stays there until teardown. It uses the tuned/plain fallback and leaves U-APSD off.

The installer discards the previous comparison records and firmware request. It removes the package-owned firmware overrides from flash and ignores recipes left on reused USB media. REMOVE restores the original Wi-Fi scripts. The diagnostic kernel module has a separate admission record. Two unconfirmed starts retire that module. An unresolved initialization also keeps the original driver in use. In either case INSTALL can show **Wi-Fi changes paused.** TOOLS → REINSTALL can grant a fresh diagnostic attempt when the Wi-Fi scripts still belong to CMU TUNE. When another tool owns a script, the screen only reports the pause.

The journal still records the selector and chip identity (`radio_pick` with `fwid=`), chip gate and firmware counters (`fwgate` and `wlfw`), Bluetooth service changes (`bca`), coexistence and association (`radio_coex` and `radio_assoc`), link minutes with `hfp=`, the call-state source (`hfp_source`), audio gaps (`agap`), and video session and gap rows. Availability follows the corresponding driver, stream or event.

When the selector directory exists, the daemon waits for this boot's selector report or the stock `/var/run/start_wifi_ready` marker. If neither arrives within 60 seconds of daemon startup, it writes `radio_arm_selector_timeout fw=unknown` once, ends the selector wait, and resumes normal AP admission. The diagnostic worker samples two identification words on the chip. Two matches give `ident=chip`. A contradictory word gives `ident=refuted` and prevents driver confirmation. After bounded retries, a matching driver witness can give `ident=claim` when a word is unavailable. Confirmation also requires traffic in both directions at the same station.

The `link` row uses `hfp=1` for a witnessed SCO overlap, `hfp=0` for an interval fully covered by idle
samples and `hfp=-` for incomplete coverage without a witnessed overlap. Idle coverage ends at the last
real sample. The daemon reads the PCM once at the link boundary and uses that sample to finish the row.
The next scheduled second tick reads SCO even when that boundary read was less than a second ago.
Stock `bluetoothSco` and `bluetoothScoWB` both map capture to `hw:1,0` in `asound.conf.LHD`. The stock kernel
installs the `wl1285q-bt` PCM on the `wl1285q-audio` card. At each wireless session start the daemon checks
that index 1 has that exact short name in `/proc/asound/cards`. The first line of
`/proc/asound/card1/pcm0c/sub0/hw_params` is `closed` when idle and starts with `access:` once configured.
`no setup` indicates an open capture that is still being configured. The daemon reads one small proc file on
its existing wireless second tick and at the session baseline. The card list is read only at session start.
The observation is the stock audio path opening, with second-scale resolution. The drive with a call showed
that opening about a second after BDS reported the SCO bearer. The Wi-Fi driver's sampled soft-Gemini bit
(`bt=`) stayed clear and the BCA connection states (`bca=`) stayed constant while audio was connected.

At session start, `hfp_source` records the source once per card verification result per Linux boot.
`card=ok|mismatch|unknown` identifies a matching card, a different card at index 1, or an unavailable identity.
The daemon only reads the PCM state for `card=ok`. `exists=0|1|?`
reports absence, presence or an inconclusive lookup. `readable=0|1` describes the read, and
`first=closed|access|no-setup|other|empty|-` classifies the first line without retaining its text.
The existing per-minute station check emits a changed `radio_assoc` alongside that minute's `link` row.
The two recorded calls both coincided with a change to `rxba=-`.

## Measurement completeness (phase 8): rows, scope and power-cut loss

The daemon writes the journal rows below into `daemon.log`. INSTALL writes the selftest receipts in `installed.txt`, and SAVE LOGS also copies the listed state files. The minute journal sync follows all
its rows, and the early sample adds one extra sync (counted in `resources logw=`). A projected wireless session
adds two: one after its end rows (`shim_ended` … `finish`; `end_log_sync_failed errno=` if it fails), since the
minute sync stops with the session and the kernel's writeback keeps a row in RAM for 30 s or more
(`vm.dirty_expire_centisecs=3000` on the car), and one after its `video_hold` row (`hold_log_sync_failed errno=`).
At rotation the writer syncs the outgoing file before renaming it to `daemon.log.1`,
then syncs the directory. The next minute sync covers the new active file. A power cut can lose
the unsynced tail. `gen` is the `aap_service` pid, `sess` its session count; `sample=` is
`early` (20 s after activation/wired detection), `minute` or `end` (end rows are absent
after a power cut before the session ended). The physical row limit is 383 bytes including its timestamp and newline. Variable-length list fields can exceed 24 characters.

| row | keys | scope | written | a power cut loses |
|---|---|---|---|---|
| `stream-aac`, `stream-aac2` | the two path-evidence rows below; `sample=early\|minute` added; the minute form carries `gen sess`, the fields that changed since this group's last written row in the session (all fields until its first successful publication) (the unchanged values are on the row before: a reader carries them forward); a minute where none changed writes none | session | early, each minute, end | the current unsynced minute; an early sample keeps the first 20 s |
| `agap r t ms n l ov lost g h q z ad tail k c d p`, `agap r=<rseq>.<i> d p` | audio arrival gaps per minute (`waa/aacfix/README.md` “Every arrival gap”). `r` preload record, `t=<from>/<to>` CLOCK_MONOTONIC ms, `ms` playing time, `n=<100>/<200>/<1000 ms and more>` closed gaps, `l` list threshold, `ov` events lost at the writer of the preload file, `lost` records missed by the daemon, `g` reference generation, `h` five closed-gap counts for 100–199 ms in 20 ms classes and their combined duration in ms. `k` rows of the record, `c` CRC-32 of the list, `d` lists exact intervals at or above `l` (starts at 200 ms and can rise to 500, 1000, 2000 or 5000 ms to fit) (up to 240 characters on the first row, 330 on later rows). Own AAC adds `q` (end lead upstream of ALSA/cap drops/prefills), `z` (count of completed device zero runs ≥50 ms and the longest as end offset/length), `p` (opening/closing upstream lead for each listed interval), optional `ad` (last stock media delay sample, offset ms/frames, unknown when absent) and, on Stop, `tail` (last nonzero write in ms after Stop). The part limits apply to the combined list and lead characters. `waa/tests/daemon/agap.py` reads both generations of rows and prints the paired lead bins in ms. | minute (the preload's) | each minute sample, a session's end, the 2.5 s re-read (the deinit's record) | the records after the last synced sample (the file keeps 8 and the reader drops repeats) |
| `stream-aac3 gen sess starts stops rx aac_bytes pcm_bytes audio_ms gap200 gap1000 gap_max gap_at act_ms act_max own_fail own_nz0 pi pcm_vote sample session` | arrival bytes, gaps, activation delay, PI, phone-pcm vote shadow | session | early and end in full. At a minute sample carry the previous receive values forward within the same session. A change writes all minute values together. The first sample without a written baseline (including a new producer generation or session) writes them all. A transition to an unavailable sample writes `state=unavailable` and clears the baseline. Minute rows omit the arrival gaps (`audio_ms gap200 gap1000 gap_max gap_at`: the minute's `agap` row carries the counts, histogram and longer intervals) and `gen sess pi` | nothing after the last synced sample; before phase 8 all of it was end-only |
| `stream-repair ... [sample=early]` | slot repair, ASC, armed/offer/first; idle stock errors appear on stream-aac2 | session | early and end | the end copy only |
| `stream_late_gap gen sess gap_max gap_at after_ms session` | the ended session's longest audio gap when it ended after the end read (`after_ms` after it; the first drive's fatal 4062 ms gap ended 207 ms after it), found by one re-read of the preload's state 2.5 s after the end; its `gap_at` is then the base, so the next session's rows do not show it (`gap_max=0 gap_at=0` on `stream-aac3`, `-` on `stream`) | session end | once, 2.5 s after an end, only for such a gap of the same `gen`/`sess` | a power cut inside the 2.5 s |
| `stream-cush gen sess ag zr sample session` | Session histograms of media arrival gaps and device zero runs. SAVE LOGS recognizes the historical row name. | session | early and end | events after the last sample |
| `stream_stop gen sess n dur act_ms stop_ms units own_nz0 own_nz dev_nz resc_wait ag zr session` | A finished Start. A jump in `n` folds several Starts into one row. The session's `ag` and `zr` buckets begin at 200, 300, 500, 700, 1000 and 2000 ms. A missing counter reads as −1. | Start | 1 s poll when `ls_n` grows, ≤6/minute (a row the writer refused is tried again at the next poll and spends none of the six) | a Start unfinished at the cut, and finished Starts after the last early/minute sync: an ordinary row, on flash only with the next early/minute sync |
| `stream_verdict ... dev_nz act_ms commit=<ok\|fail>` | verdict evidence and strike/mode write result | process/session | 1 s poll, end | none once the row was synced; `commit` tells whether strike 2's mode write landed |
| `stream_selftest ...` | boot's saved mode and why, strike+PCM state, `strike_boot=same\|other\|none` | boot | daemon start | nothing (durable files); the boot of the mode write is not known (no boot stamp in `stream-mode`) |
| `video_start p c in` | Play entry, decoded callbacks before and during the first eight input intervals, and the intervals themselves (see Video start rows) | Play | early, minute or end | up to 16 completed starts retained in tmpfs |
| `video_first transport sid first_ms vdrop` | the first nonempty H.264 input at stock player entry, including a configuration-only or subsequently refused push, with the record's decoder display drop (`vdrop=`, as on `video_session`), at the 20 s early sample when it is there already (G10: a 20–60 s session ended by a power cut keeps it); never for a record already ended when the session started (H6: a restarted daemon finds the previous session's on disk; also not as `first=`) | session | early | nothing after the early sync |
| `video ... g=<over100>/<250>/<500> keys=<n> [first=<ms>]` | `first=`: the first nonempty H.264 input at stock player entry, including a configuration-only or subsequently refused push, once, on the first admitted row that has it (C12/G10: the early `video_first`, else the first minute row; a row the writer refused does not count; also on `video_session` at the end); arrival-gap deltas and key frames since the previous minute of the same preload record (a new sid or pid counts from zero) | session | each minute | the current minute |
| `video_hold transport sid … vdrop` | `video_session`'s fields at the phone's Bluetooth drop while its Wi-Fi session goes on (main.c `hangup`), for a session the CMU loses power in before its end | wireless session | once, at the PTY drop of a projected session, then one sync | nothing once written (synced at once) |
| `video_worst sid at in out kib <context>` | one sub-10-fps non-idle second (arrival, or display when the probe measures it), context capped at 80 B at a field boundary, its `idle=` kept | wireless minute | at most one per wireless minute sample | the current minute's stutter second |
| `projection_activated connected_ms vwin=<n|state> ping=<ms|state>/<ms|state>` | video window in force (`<n>` from the preload's `window=<n>`; else its state word, `-` none); ping timeout and receive timeout in force (`<ms>` from the preload's `timeout=<ms>`, then after `/` its `recv=` value: `10000/14000` both patched, `mismatch`, `error` or `error-<why>` one not; `waa/aacfix/README.md` "Ping timeout"; `-` means the daemon has no readable report; stock defaults are 3000 and 5000 ms) | session | activation | an admitted row until the next successful journal sync; budget refusal can also omit the row |
| `ap arp_first seen=1 flags=<hex>` | a neighbour was seen — never its address | AP start | event | an admitted row until the next successful journal sync; the guard reports the first neighbour once |
| `waa_selftest_attempts=<n>`, `waa_selftest_first=<line>` in `installed.txt`; five state files in the SAVE LOGS archive | INSTALL attempts/first result; `stream-mode`, `video-window`, `aac-selftest`, `aac-strike`, `payload.sha256` | install/export | INSTALL / SAVE LOGS | nothing once written (files are durable) |

Corrections to older readings: a verdict from an earlier session prints `verdict=prev`; on
`path=own` the stock player's `aac_starts`, `playing`, `push_wait` and `wait_run` print `-`;
a measured 0 ms `own_first_ms`/`first_write_ms` is `0`, not `-1`; the phone-pcm run is
written at the first minute sample (once per session), not only at the end.

The snapshot's OEM section keeps the newest projected events within 16 KiB.
Up to two BLM_TIME clock rows and a count summary follow that tail. Kept classes
include stock network-manager rows under Generic, projection receiver modules under
Std, AUDIO_MGR state changes and VBS_BUS_AM mute transitions. A receiver certificate
time error carries `cert_time=not_yet_valid` or `cert_time=expired`. Its certificate
and peer details stay out of the snapshot. The real-corpus test
checks privacy, shared-tag row shapes and connection-stage coverage. It reports
tag counts for diagnosis. The dense snapshot test checks the byte cap. The stock
archive keeper copies compressed segments raw under its separate 32 MiB budget.
The phase 8 report measured about 1,493 B/min for the added audio diagnostics and
describes how the filter narrows those rows.

Gate: `make -C waa test` (stream, storage, video, daemon, guard).
