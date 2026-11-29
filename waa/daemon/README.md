# Wireless AA session daemon

`waa-daemon` is the root, foreground session coordinator for NA 74.00.324A. A single poll loop services the phone. A short-lived startup child syncs the radio trial, fences any orphan arm and recovers the AP journal before new admission. Launch it as an independent background job. Stock boot, BDS, NMS and jciAAPA must have no dependency on its readiness or exit status. Use a single launcher with no automatic respawn on exit.

The installer generates `/data_persist/mx5-aa-dr/waa/BdsConfiguration.xml` from the pinned stock XML. It adds serial service 16 for wireless Android Auto and sets hands-free feature bit 9, “eSCO S4 settings supported” (`0x0000006F` → `0x0000026F`). Bluetooth voice shares the antenna with projection Wi-Fi during wireless AA. The bit invites the phone to request a more robust voice link. With wireless off, the IMU configuration in `bt/` adds only service 15 and keeps the stock hands-free word.

INSTALL regenerates the wireless copy and its SHA-256 from stock on every upgrade, including an upgrade from the call-trace test build. The stock HCI trace switch stays off. REMOVE restores the stock BDS arguments for the next boot. The daemon adds no call rows. The service ID and UUIDs are defined in [service.h](service.h).

In the November 28 test call (boot 83), the controller reported HCI/LMP 6 and support for EV3, EV4, EV5 and 2/3 Mb/s EDR eSCO. The car sent `AT+BRSF=623`. The phone requested eSCO and the stock stack accepted on the first request with a 12 ms maximum latency, retransmission effort 2 and packet mask `0x038d`. Audio stayed connected for 135 s. The stock trace omits the synchronous completion event, so the negotiated retransmission window is unknown. A listening comparison is still needed to establish whether speech breaks up less often.

In the S77 stock-stack replay, the two words produced `AT+BRSF=111` and `AT+BRSF=623` with codec negotiation and hands-free indicators disabled in both. In S80, both words produced the same local accept command on a capable controller. After a simulated S4 refusal the stock stack accepted a fresh lower-setting request from the peer.

## Boot listener

The daemon uses control contract v3.5. Once it has observed `ready=1` in a generation, it issues `listen <WAA_AP_IP> 5288` as soon as its AP worker has the configured IPv4 address on wlan0 and admission memory is available. The address may precede DHCP, the AP ready file or the BLM. IPv4 route notifications maintain the address after a helper reads it at startup and after event loss. The helper keeps the coordinator responsive if firmware testmode holds the kernel's RTNL lock. AP diagnostics and shim publications also wake the coordinator. A phone that dials during a late boot can receive the usual hold while the receiver answers.

Each generation gets one successful listen. A refusal for `update-info[-code]`, `no-aap-session`, either missing registration, `blm-init`, or a pending pin allows another attempt once eligible. An address change, readiness transition or fresh dial can trigger a retry. A held dial also gets periodic retries. The generation budget is three attempts.

A `worker-busy` reply means the worker never picked up the request. The daemon refunds that attempt. An eligible held dial can continue retrying a withdrawn request after the fast window. A command awaiting a reply stays pending. Low memory defers a write. A failed pin follows the persistent disable policy. Retirement, overflow, bad arguments, an unrecognized reply or exhausted attempts close listener admission for that generation.

An arm requires a confirmed listen for this generation and endpoint. This avoids using the first phone dial to start a cold receiver IPC. Releasing and relaunching the AP with the same address retains the confirmation. The shim checks its cached endpoint and the kernel LISTEN table on each arm. It can recreate a vanished listener through receiver IPC and returns the same `arm-ok` on either success path. Only a receiver accept confirms the phone reached its accept loop.

## From dial to session end

1. On startup the daemon locks its private directory, loads the breaker, fences a surviving arm on same-boot restart, and runs AP `down` to recover the journal; at a cold boot, when the AP's private run directory (`/var/run/waa-ap`, on the RAM disk) does not exist, nothing of ours can be left and it writes `ap_down skipped=no-run-dir` instead. BCA monitoring can accept and hold a dial during the startup trial writes and recovery. It checks for the oldest BDS process running the specified private XML. It records PID and proc stat start ticks before launching AP `up`.
2. On the HMI bus the daemon accepts service 16 signals from BCA's unique owner and queries service 16 while idle. A connected status (3) opens the numeric Unix98 slave in raw nonblocking mode. Repeated status reports for the live PTY keep the same attempt. A hangup or matching disconnect (6) retires the link. A later query may report a new link on exactly the same path.
3. After boot listener confirmation, dial admission requires the AP readiness marker and the shim's current `ready=1`. The daemon then verifies live AP facts and writes one FIFO command, `arm bca:<btDeviceId> 192.168.53.1 5288`. It requires the same process generation, the next command sequence, `arm-ok`, an armed listener for the expected serial and an unchanged end counter. It rechecks the live BSSID, IP, frequency, marker, shim and BDS identity before writing StartRequest; the BSSID, IP and frequency are read again only when the arm's own reading is more than 1 s old (`AP_FACTS_FRESH_MS`: an arm that set the receiver's listener up, or a held PTY). A local arm (the listener exists: every arm after the boot listen) answers within milliseconds, and a second reading costs about as long as that 1 s itself (969 ms on the first drive), so a redial and an ordinary start pay one AP status call.
4. If admission is blocked, the daemon writes one empty WifiPingResponse (`00 00 00 09`) on that dial. A prompt admission can send StartRequest directly. PTY flow control, BDS observation lag and radio delivery consume part of the phone’s first-frame budget. A handset trace measures dispatch.
5. During ordinary readiness waits the daemon services the same PTY. A complete hold disarms the first-frame deadline and starts no handshake or breaker timer. On admission, supplying the verified AP to WPP completes the pending first offer exactly once. A wired session makes this dial ineligible even after the cable session ends. A boot stop releases the AP and leaves BCA monitoring up to hold any further dials. A user-ended wireless session leaves the existing PTY quiet. A fresh RFCOMM dial, including one reusing the same PTY name, gets its own decision.
6. Only a completely written StartRequest reaches OFFERED. Silence after that request, a negative phone status, a PTY drop after phone data or a pre-active receiver failure can count. A peer that merely probes and closes is exempt. Three consecutive offered failures suspend offers for the boot. Local readiness failures never increment that counter. Lapse summaries include suppressed attempts. The shim uses the same refusal, `arm-refused:pin`, for both pin states. The daemon reads `pin` from the snapshot. Pending verification holds the dial. A failed verification latches the boot stop `pin-failed`. In contract v3.5, observing stock session activation (`activated=1`) on the owned CONNECTED attempt clears the consecutive failure count. A new kernel boot starts a fresh count. If the snapshot omits `activated`, the daemon uses receiver CONNECTED for this decision.
7. Receiver `starting` means TCP was accepted. Receiver `active` means CONNECTED, after TLS and discovery.
8. Before sending a single fallback pairing result, the daemon queries Handsfree for the offered device, then rereads the same live attempt. It requires `btstart=1`, `pairreq=0` and `activated=0` within the activation window. Once the daemon observes a stock pairing request, stock owns the answer.
9. A receiver end retires the offer. The daemon drains the original PTY during cleanup. After a failed handoff, an already-held replacement dial from the same device can receive an offer once retirement and admission checks complete. A wired exit or cleanup confirmation supplies no new user intent. The daemon leaves `wpp_hu_restart_offer()` unused because it has no CMU user-action input. Each new RFCOMM connection gets a fresh handshake when admission succeeds.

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
| AP evidence | First observed ready marker | 120 s | Take one stock-log look (`oem_keep why=no-dial`) and write the key row `no_dial_archives` (the touch screen's answer for a phone that never dialled) if no service-16 dial has been observed; a row the log budget refused is tried again every 5 s, the look is not repeated | Observing a dial suppresses that look |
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
| Activation fallback | Observe owned CONNECTED | First check on the BLM's owned StartBtConnection (`btstart=1`), at the latest at +2 s, then 1 s after each query returns while prerequisites are missing. No grace for the phone's own pairing request: a bonded phone at GAL >= 1.6 skips it (every session of every car log); a request the phone sends is answered by the BLM itself, and one seen before the check owns the answer | Query Handsfree, reread shim, send once if qualified | Pairing request observed, activation, wired ownership, teardown, send decision or attempt end |
| Earlier fallback check | First owned start with Handsfree qualified or not yet asked, or newly qualifying Handsfree signal with start already seen | Immediately for start. For a signal, immediately if the last query began at least 200 ms ago, otherwise when those 200 ms elapse. If that would reach or pass the cutoff, allow one immediate signal check per attempt | Advance the existing fallback check | Same cancellation as the fallback check |
| Activation cutoff | Same CONNECTED observation | 15 s | Retire and charge an offer still awaiting activation, including one that sent a fallback | Observed activation or attempt ends |
| AP worker cleanup | Journal cleanup child exits | 500 ms; while the supervisor still holds its session lock (its teardown outlasted `down`'s 32 s wait) up to 16 s more (`AP_CLEANUP_WAIT_MS`, row `ap_cleanup_wait ms=<waited> exited=<0\|1>`), then `down` again | Retire the supervisor's group and `down` again if it still lives: `down` 37 s + its retirement 0.5 s + the worker's 0.5 s + 16 s + 0.5 s + the retirement 0.5 s + `down` 37 s + its retirement 0.5 s = 92.5 s, within `stop_waa.sh`'s 100 s stop entry; with the 9 s channel-switch probe before it and the 14 s offer retirement after it, 6 s within its 120 s for the daemon | Supervisor exit |
| Session resources | Wired ownership begins or wireless activation is observed | Every 60 s | Sample that transport and sync the decision log | Transport ends |
| Stall sampling | A wireless second's inet_diag answer shows no data from the phone for 300 ms or more, or a retransmission timeout running | Every 100 ms, `driver_state` every 500 ms (at most 20 reads), at most 15 s | Look up the receiver connection again; read the firmware's power-save and queue state | Data again, the connection gone, the session's end or the 15 s cap (then none until data flows) |
| Power-save map | Wireless activation | On existing wakes, at least 500 ms apart (`PS_TICK_MS`) | Read `driver_state` and the `wl12xx` line of `/proc/interrupts` for the link row's `ps2=` | The session's end |
| Chip statistics | Wireless activation (baseline), each minute row, a stall's start and end | Never twice within 1,050 ms; at most 10 stall reads a minute | Read `fw-statistics/isr_pci_pm`, `rx_fcs_err`, `event_tx_stuck`, `retry_count`, `excessive_retries` for `wlfw` and the stall's `fx=` | The session's end |
| Voice link (`call_link`) | Wireless activation | On the wireless second | One read of 32 bytes of the Bluetooth stack's memory; two more of 2 bytes each while a voice link is connected. Once per stack process: its `maps`, and a helper process that hashes the stack library | The session's end; for good after one `n/a` row for that stack process |
| Live snapshot | Previous snapshot during an ongoing attempt | 60 s | Compare current evidence, publish changes | New snapshot restarts interval. Attempt end stops live checks |
| Deferred snapshot | First deferred probe or pre-admission end | 30 s | Publish the latest deferred event | Any intervening snapshot |
| Lapse summaries | Previous lapse row | 30 s minimum | Report accumulated lapses on the next eligible lapse | Daemon exit |
| Shutdown | Leave loop with an owned arm retiring or a listener request pending | Up to 14 s for retirement, then up to 8 s for a pending listener | Report incomplete cleanup if still outstanding | Retirement completes or listener reconciles, loses its FIFO or changes generation |

Synchronous calls can consume part of these intervals. Each AP `status` call of a dial writes `ap_cmd action=status ms=<duration> rc=<exit>` (a handful a session); other AP commands write that row only when they fail or take over a second. Bus authentication allows 2 s and each explicit bus method call allows 500 ms. Live AP `status` allows 5 s at a dial (10 s for the AP guard's first look) and journal-aware `down` allows 37 s per invocation (`ap.sh down` waits 32 s for the supervisor's teardown). [AP supervisor](../ap/README.md)

## Guard behavior

The AP shell holds its session lock and waits for the daemon executable in `--ap-guard` mode. The guard keeps its service-bus connection, sends hostapd a STATUS datagram, checks the DHCP socket inode and interface addresses, and compares a 64 KiB-capped filter-table snapshot with counters masked. The shell checks the exact firewall rules at startup and at each live admission check. The guard logs changes in `num_sta[0]` as `ap stations=N`.

- Idle AP samples are 16 s apart. A volatile `session` file exists from first write through receiver or attempt end. An inotify event lets the guard switch immediately to 4 s sampling during this interval, or wake for a stop request. Steady supervision forks no children.
- On an orderly AP stop, the guard checks for loss of the daemon’s pipe reader. This check can delay radio release by up to 300 ms. `ap.sh down` polls the session lock at 1 s intervals, so crossing a poll boundary can delay the command’s return by up to one additional second.
- A definite ownership, mode, radio, address, DHCP or filter mismatch releases immediately. The ninth consecutive unknown NMS sample or third consecutive unknown sample for an individual radio, DHCP, address or filter check releases. A valid sample resets that check's streak. A fresh datagram return address after a missed reply prevents stale answers from satisfying the next sample. Startup also requires positive AP facts.
- If the guard releases during projection, the shell restores the private AP resources. The daemon ends its own wireless arm, records session metrics and continues servicing RFCOMM. An unexpected worker exit, startup timeout or release allows one actual AP retry for the boot. Admission needs an eligible RFCOMM dial, which may already be held waiting for its first offer, sufficient memory and the stock boot markers. Before relaunch the daemon persists the spent retry and records `ap_retry remaining=0`. The worker runs its full live ownership preflight. Failure after the retry has been spent, or a daemon restart with a spent retry, suspends offers for the boot. A normal wireless session end leaves a healthy worker available.
- A definite preflight refusal because stock owns wlan0 preserves the retry. An idle reply on an eligible dial lets the same PTY proceed when the remaining admission conditions hold.
- The daemon reads `MemFree + Buffers + Cached` before launching the worker, issuing a listener request and arming the shim. The shell rechecks just before changing wlan0, after the stock boot grace. Admission needs all three fields and at least 153,600 KiB. During an offered wireless session the health tick ends the daemon's own arm below 102,400 KiB and logs the measured value. A missing reading blocks new admission and supplies no evidence to terminate an existing session. Wired sessions continue through memory pressure. VM report R1/R3 sets these floors from 429–451 MiB observed during wired sessions and an estimated 4–6 MiB wireless increment.
- A verified service-16 signal sets the boot’s persistent `signal_seen` bit and logs `bca_signal_seen` once. `finish signals=N` counts signals in this process. Compare both fields with query-confirmed dials.

A shim snapshot with `retired=1` ends this daemon run, even when the FIFO still has a reader or no dial has occurred. The daemon forgets arm ownership, closes RFCOMM, removes the session marker, releases the AP and exits. It logs `shim-retired reason=service-stop` and the generation. An observed `drain=stalled` triggers the same release and logs `shim-retired reason=drain-stalled` once. Loss of a previously used FIFO triggers release with `fifo-loss`. A live replacement generation invalidates earlier command ownership. The daemon finishes an existing offer without charging the breaker, keeps the healthy AP and runs listener admission for the new generation. The health check catches a dead reader behind a surviving state file. A launch against a still-retired generation recovers the radio journal and exits before monitoring BCA. Resume with a new jciAAPA generation. An ordinary receiver session end leaves the AP available for a new dial.

**First parked trial.** Unplug the USB wireless dongle. Mixed operation with a USB wireless dongle is unsupported for this trial. The phone admits one wireless setup manager at a time. A Mazda hold acquired first can starve the dongle for the rest of that boot when native wireless is unhealthy. At the next boot the launcher must honor `bt-fail` or the disabled configuration and omit the service advertisement.


## Persistent files

The effective daemon UID owns a mode-0700 directory. The umask is 077. Atomic writes fsync the file, rename it and fsync the directory under an exclusive lock.

| File | Interpretation |
| --- | --- |
| `credentials` | SSID and 32-character hexadecimal WPA2 key on two lines, mode 0600. First use generates independent random SSID suffix and key. Invalid or unreadable credentials suspend startup and log `credentials-unavailable`. Preserve the file for recovery. Restore a known-good copy or explicitly reprovision the phone and car together. |
| `state` | Boot UUID, failure count, stopped flag, BDS PID, BDS start ticks, last reason, signal-seen bit and radio retry state (0 initial, 1 waiting for an eligible dial, 2 spent). Earlier six- and seven-field records remain readable. A new boot starts a new record. An unparsable, oversized or truncated record is renamed to `state.bad`, replacing the previous quarantine, and logged before starting fresh. Other I/O failures stop startup. |
| `listen.state` | Daemon-owned receipt in the private state directory. Records shim generation, IP, port, phase (1 pending, 2 confirmed, 3 retry, 4 blocked, 5 worker-busy), attempt count, command sequence before the write and boot-relative request time in ms. Preserve across same-boot relaunch, including SAVE LOGS. The daemon ignores an earlier generation's valid receipt. |
| `bt-fail` | Persistent first-incident latch. One ASCII line, e.g. `reason=bds-restarted boot=550e8400-e29b-41d4-a716-446655440000 count=1`. Count is the first observed configured-BDS identity loss since explicit recovery. Later starts preserve that incident. An unreadable identity, changed arguments, process loss or PID reuse trips the latch. |
| `disable-next-start` | Durable first incident, `reason=pin-failed boot=<kernel UUID>` or `reason=credentials-unavailable boot=<kernel UUID>`. Invalid permissions, invalid contents or a failed credential read/generation also take this path. Overflow, retirement, the three-offer breaker and the radio retry budget retain their existing scope. |
| `radio-arm` | The radio challenger's record (`arm.c`, "Radio challenger"): one line, the generation, this boot, the challenger by name, the decision (a name, `old` or `-`), the side asked and run, the side of the trial's last eligible boot, the pending and ready bits, unfinished starts in a row, image boots asked and not loaded, OLD's pooled totals and the challenger's (boots, playing ms, gaps of 200 ms and 1 s, longest stall), the OLD minutes' gap-rate histogram, link counts and the last gap record counted. Final verdict lines follow the checkpoint. Written whole (atomic) at the boot's start, just before a challenger's AP-start parts are launched, at the first ready, and at each minute and session end when undecided playing totals changed. A decided arm still records guard changes. Not an `ap-*` file: INSTALL keeps it; an older generation's record is void; REMOVE deletes it. |
| `radio-arm-retired` | One line a dropped challenger, `gen=<n> arm=<n1..n4> why=<reason>`, rewritten whole. INSTALL keeps it, REMOVE deletes it; a line of an older generation is void; any other content, unreadable included, drops every challenger (OLD for good). |
| `daemon.stop` | Cooperative stop request. Any directory entry counts, including an empty file, directory or dangling link. It remains in place to fence a delayed launch. A launch refused by this marker preserves the frozen snapshot from the same boot. |
| `volatile.snap`, `volatile.snap.1` | Current Linux boot and the preceding captured boot, each at most 64 KiB. Header identifies the boot and capture event. A complete file ends with `[end]`. |
| `oem/` | The stock logger's archived segments (`log_NNNN.tar.gz`, 25-86 KiB), copied raw as `<seq>.<boot UUID>.log_NNNN.tar.gz` while the daemon runs: every segment not kept yet, oldest first, looked at every 30 s when the RAM ring has a new one, at the first failure, at no dial, at exit and by the guard after a death. One nice-19 child at a time (30 s limit, no added fsync), never the coordinator. At most 256 KiB a file and 32 MiB in all (oldest kept files go first); none below 8 MiB + 64 KiB free (`.floor` marks a stop). SAVE LOGS takes every final name whole into the private bundle and deletes exactly those after the verified, synced save. Dot names are copies in progress. |
| `daemon.log`, `daemon.log.1` | Current log and the sealed older segment, normally up to 1,280 KiB each. A retained older 32 KiB generation leaves its unused share for the active segment within the same combined cap. Both carry monotonic milliseconds. When both are full the sealed segment is dropped by one rename of the current log over it, and the new current log starts with `log_rotated_unexported bytes=<n>` (a power cut right after that rename can lose only this row). At the next admitted startup the daemon reclaims a sealed segment only if its SHA-256 matches the verified USB export receipt. |

### Launcher, SAVE LOGS and REMOVE handoff

Immediately before exec, the launcher syncs `guard/waa-startup` with the kernel boot UUID and `launching`. SAVE LOGS includes it as `wireless/decision-startup.txt`, including in a partial capture when quarantine or snapshot storage is unusable. A second line identifies a storage-open or snapshot-rotation failure and its OS error number. A lone marker with no corresponding daemon startup row places the last durable evidence at the exec boundary. This also covers a missing loader. The next admitted launch replaces the marker.

Before selecting the wireless SM configuration, verify that the private state directory is accessible, owned by the expected daemon UID and mode 0700. Treat either `bt-fail` or `disable-next-start`, including any lookup error other than confirmed absence, as **do not start the daemon, do not advertise service 16, omit the wireless preload and XML**. Provision the directory before arming. A direct daemon invocation also suspends offers on either latch. Only the guard/launcher controls advertisement. Preserve both latches through normal installs, boots and upgrades. Only explicit re-enable after recovery clears them. [IMU fallback precedent](../../aa-dr/validation/PHONE_IMU_CHANNEL_2026-10-14.md)

On restart the daemon reconciles a pending receipt against the shim's exact next `cmd_seq` and `last_cmd` before admitting an arm. A confirmed receipt survives subsequent `arm` and `end` replies that overwrite `last_cmd`. The intent is durable before the FIFO write. A crash between those operations can leave a pending receipt without a command. The daemon reports the unknown result and continues to accept a matching late reply. It withholds offers through an unresolved outcome.

For SAVE LOGS or REMOVE, disarm future launch first. In the verified state directory create `daemon.stop` (for example, an empty directory using `mkdir`). Requesting stop is idempotent. The daemon checks it before starting and on its health poll. It retires its owned offer or waits for an outstanding boot listener command, closes RFCOMM, runs journal-aware AP down and writes the exit snapshot. A healthy stop returns 0 and records `exit reason=stop-marker`. SIGTERM continues to use the signal path. A marker written during startup recovery also cancels the recovery wait. Keep the marker through export or removal. Only explicit guard authorization can retire the fence for a later trial. Never clear it in the daemon itself.

Wait outside the SM startup path. Verify the daemon exited (or acquire its existing exclusive `lock`), the expected boot and exit evidence, and AP cleanup before treating the capture as complete. Leave the lock inode and AP helper in place while waiting. The AP command wrapper allows 37 seconds per down, with at most one retry after retiring its own worker, plus bounded child reaping. Allow 120 seconds in the external waiter for an already-running down/recovery, health check, shim retirement and final down. A failed marker-driven cleanup records snapshot event `stop-error`. A cleanup error, blocked storage/kernel I/O, missing acknowledgement or expired deadline means keep the files and report incomplete. Never infer a clean stop solely from marker presence. A new Linux boot is required to remove a currently published SDP record or loaded shim.

The installer exports the two daemon logs, the two snapshots, state, state.bad, incident markers, launcher logs and the kept stock segments. Do not copy the entire state or AP directory. Verify the archived bytes (size and digest) on the USB while the writer remains stopped, before deleting those precise exported logs. Keep credentials and hostapd configuration out of archives, backups and inventories containing file contents. The exporter writes `export.verified` after USB readback. The daemon compares its sealed segment to that receipt under its lifetime lock.

### Snapshot and retention budgets

At attempt end, offer suspension, retirement, overflow and exit the daemon collects evidence directly with bounded reads. At a live snapshot check it compares the assembled content and skips an identical write. Each published snapshot uses file sync, rename and directory sync. The previous boot is rotated once when a different boot header is found; relaunch in the same Linux boot leaves the older boot in place. The shim state has a 2 KiB input budget. The two shim log segments share **16 KiB**. The current `log` gets first claim and `log.1` gets the remainder, presented oldest first. The daemon reads up to **4 KiB each** from `hostapd.log` and `dhcp.log`. The snapshot also budgets 4 KiB for daemon decisions, 16 KiB for filtered OEM lines and 8 KiB for filtered kernel lines. Partial lines are discarded. Child stderr can contain credentials: child sections retain ordered event names and counts of unclassified lines, and omit arbitrary message arguments. Raw volatile text is withheld if trusted credentials are unavailable. A reset before the first snapshot can leave only the previous boot or no snapshot on first installation.

Budget **4 MiB for append logs** (two 2 MiB segments), plus **192 KiB** peak for two snapshots and the temporary replacement. Allow filesystem blocks, small private state and installation files separately. A process can emit a 32 KiB burst (6 KiB until 2026-11-25), then 56 bytes/s (201,600 bytes per session-hour; 48 before the wireless link rows of perf-20261122, which a car session at about 2.4 KB a minute would have brought within 5 % of the limit). A diagnostic storm produces a `log_rate_limited detail=volatile.snap` row; admission/teardown decisions still enter the in-memory snapshot tail. Rows have three priorities. The per-sample detail rows (`cpu`, `task`, `memory`, `irq`, `wlan`, `tcp`) are written only while 2 KiB of credit stay free. The key rows, listed in `storage.c` `log_key_row` (a session's boundaries from dial to end, its decisions and outcome, the start's own rows, the session's measurement rows and every kind naming a failure, timeout, unknown, unavailable, invalid or incident; `test_every_row_kind_the_daemon_writes_is_classified` fails on a row kind written by the sources that is neither key nor listed as ordinary), may borrow up to 8 KiB beyond the credit (`KEY_DEBT`), repaid at the sustained rate before anything else is written; the remaining chatty rows (`bca`, `lapse`, listener retries, the keeper's) use the credit as it stands. So when the budget runs short the detail goes first, then the chatty rows, and a session's rows last: four reconnects within a minute (`test_four_reconnects_in_a_minute_keep_every_session_row`, about 2.5 KB of rows each) keep every session's rows. The long-run rate stays 56 B/s and flash takes at most 8 KiB more once. The borrow is finite: one session from dial to `finish` writes about 2.2-2.5 KB of rows in the test's reconnects (measured on `test_four_reconnects_in_a_minute_keep_every_session_row`: 2,522 B the first, 2,239 B each after; the largest are `resources` 251 B, `stream` 206 B, `finish` 187 B), and a car session's start and end about 4 KB with the video, AP and Bluetooth rows. From full credit the burst and the borrow (32,768 + 8,192 = 40,960 B at once, plus 3,360 B a minute) hold about 16 such test sessions at one instant, or 8 car sessions; after that the sustained rate carries one test session every 40 s (a car session every 70 s or so). The burst was 6 KiB until 2026-11-25: on the first drive (cmu-20261124) the fatal end, a 58 s session 8 s later and another start 8 s after that spent it, and the bad minutes after them (three long video gaps each, about the whole 3,360 B) never gave it back: 70 detail rows and 9 others were refused between 2308 s and 2614 s, and the 58 s session had no `cpu`, `task`, `wlan`, `tcp`, `irq` or `radio` row at all. `test_two_reconnects_within_two_minutes_keep_every_row` replays that: 30 bad car minutes (three long gaps and two stalls each), then two ends and two starts within two minutes with the stall and `tcp_end` rows, and loses no row; the burst grows, the sustained rate does not. A session that ends before its first minute sample writes its end sample's detail rows as key rows (they are its only ones; `log_detail_key`). Beyond that key rows are dropped, oldest credit first, and every drop is counted: the count goes beside the next row that fits, alone once a minute when a row is refused, and on the `finish`/`exit` row's `log_final` (below). The end-of-session `stream` row (~210-300 B) keeps its always-zero AAC fields in a stock start: `waa/tests/e2e/joined.py` and the tests read them by name, and an absent field is not read as zero there. `log_rate_limited dropped=<event rows> bulk=<detail rows>` counts the rows left out since the last count. It is written before the next row only when both fit that row's floor together (charged with it, so it never takes the borrow a key row needs); otherwise it waits for the next written row. A refused event or key row writes the pending count alone and uncharged, at most once a minute (`COUNT_ALONE_MS`, at most about 60 bytes a minute), so a long flood still shows its drops. A session's end (after `finish`) and the daemon's orderly exit (after `exit`) write `log_rate_limited dropped=<n> bulk=<n> end=<reason> [end_row=dropped]` uncharged when a count is pending or that row itself was refused (`log_final`, at most one per end, about 80 bytes), so the log never lacks both the outcome and the loss counts; only a power cut can still take a pending count. A session end within 10 s of the previous sample (a minute just written, or a session of a few seconds) writes `resources` and the `memory` end row (with the high-water marks) but no `wlan`, `tcp`, `irq`, `cpu` or `task` again: those few seconds of counters go with the next sample's baseline (a car end burst is about 3.6 KB with the AP's teardown and Bluetooth rows, 0.8 KB of it detail). Stable idle has no timed log rows or retention timer. Changes such as a dial, AP station transition or failure still produce rows. At two full segments the oldest segment is dropped and logging continues; a `log_rotated_unexported bytes=<n>` row records that older rows existed. The newest rows always stay, within the same 4 MiB on flash. Ten hours at the sustained limit use 2,016,000 bytes, which fit in one segment (less its 384-byte reserve, one 32 KiB burst and the 8 KiB the session rows may borrow): just after a rotation, when only the sealed segment is left, it still holds 10.0 h at the limit with the uncharged count row once a minute (10.1 h with the 6 KiB burst before 2026-11-25) (the owner requires 10 h at all times; `test_one_segment_holds_ten_hours_at_the_limit` checks this on the constants). Both segments hold 20.8 h at the limit, and 26 h to 52 h of a car session at about 1.35 KB a minute (13 h to 26 h at the 2.7 KB of the rows before 2026-11-23). Until the 2026-11-22 change the segments were 1.25 MiB: 6.5 h at the limit after a rotation. What is guaranteed is per daemon process: one process writes at most the burst and the borrow at once (40,960 B) and 56 B/s after that, plus the uncharged rows (an archive keep's receipt, one per keep; the dropped count written alone, at most once a minute; `log_final`, at most one per session end or exit). A daemon restart starts with a full burst and borrow again, so a start that restarts the daemon often, or many keeps, shorten the 10 h accordingly. The legacy rule above (a sealed segment of 32 KiB or less lets the active one use the rest of the 4 MiB) can leave, after two rotations, a 32 KiB sealed segment where a 4 MB one was (adv14b2 codex L5; `test_reclaimed_legacy_segment_keeps_the_combined_cap` is that sequence). It needs a sealed segment of 32 KiB or less, which only builds before 2026-11-18 wrote: since then a segment is sealed at its full size (1.25 MiB, now 2 MiB, less 384 B), and the owner's exports of 2026-11-22 and 2026-11-23 hold no `daemon.log.1` at all, so it cannot occur on the owner's car and is left as it is. Beyond that the oldest rows are overwritten unless SAVE LOGS exported them first. Existing unexported segments spend part of the available budget.

The ten-hour test uses the real sampler and writer with a simulated clock, two CPUs, seven IRQs, four userspace processes and eight kernel workers. Its per-hour byte costs (including start and end amortized over ten hours) are about 8,293 resources, 6,780 CPU, 2,880 task, 32 memory, 2,330 IRQ, 9,556 WLAN, 5,289 TCP, 7,810 link, 6,120 radio and 14,600 video. Stable session total is about **63,874 bytes/h** (168,655 before the compact detail rows of 2026-11-23), 18 B/s against the 56 B/s limit; the test fails if any row of the ten hours is rate-limited. The car's own mix is heavier.

`test_car_session_fits_the_writer_budget` runs 30 minutes with the car's sampler row mix, three long video gaps
per minute and the car's average full playing minute of audio arrival gaps, `n=128/18/0` (128 gaps of at least
100 ms, 18 of them at least 200 ms, none at least 1,000 ms; the average of eight full playing minutes). It feeds
rows from the real arrival-gap encoder and daemon formatter to the writer. It prices 18 pairs of lead samples
and three device silences with one timed entry. Every fourth minute includes 15 input episodes, as in the busiest
measured 137-send minute. The input row adds **219 B** in a busy fixture minute and **0 B** when idle. The fixture
prices each minute against the 3,360 B/min writer and its 32 KiB burst, prints the ordinary averages and the
largest ordinary input-bearing minute, and requires zero rate-limited rows (the figures are printed by the test:
`ordinary minutes` and `largest input minute`). The 32 KiB burst covers a minute with three video gaps, their
context and two stall rows.

The same test replays the row widths and frequencies of the first two v1.6.6 drives through the writer. It uses
the 36 and 33 complete boot-clock minutes during projection. The actual means were 2,448.3 and 2,460.9 B/min,
including timestamps and newlines. Video gap detail, worst seconds and output gap rows contributed about
306 and 435 B/min. Stall, archive and profile rows added 103 and 152 B/min. The ordinary formatter fixture
excludes all six families, while active-playback rows and wider ordinary fields make its base heavier.
With a 219 B input row every minute and full audio gap observations, the combined road workload is
about **2,783 B/min**, against a 2,352 B target and the 3,360 B/min sustained limit. A 2 MiB segment
holds about 12.6 hours at that mean. Both test workloads keep every row. A separate test drives the video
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
- Follow `rfcomm`, `ap_ready`, `arm_pending`, `pty_write_ms`, WPP phone status and `ap stations=N`. A station change is sampled association evidence. DHCP server readiness proves the server was available. A successful TCP accept gives stronger evidence about the phone's IP path. A short association can fall between samples.
- `starting_to_active_ms` measures the interval between observing TCP acceptance and CONNECTED. A value of −1 means the intermediate state was missed. `shim_ended` records the receiver's reason and detail. A screen-visible projection requires separate confirmation.
- The `resources` rows at active, every 60 s and at end show 1/5/15-minute load averages, `MemFree + Buffers + Cached` in KiB, and clock ticks per second; `self_ms` the daemon's CPU since it started; `logw=<n>/<ms>` the daemon.log appends (lock, open, write) and minute fsyncs since the previous `resources` row of the same transport (wireless, wired, the AP's one-off points: a wired and a wireless row of one minute each count their own interval) that took 50 ms or more, and the longest of them (a flash write stall; the minute fsync is timed after that minute's rows, so it shows on the next row); `temp_c` the SoC temperature from the anatop thermal zone (`/sys/class/thermal/thermal_zone0/temp`, registered at boot as the car's kernel log shows: "Thermal sensor with ratio = 181", "Anatop Thermal registered as thermal_zone0"; its trip points throttle the CPU through cpufreq) and `temp_ms` how long that read took, on the minute rows only, absent when unreadable. The unit is not assumed: a value of 1000 or more is read as millidegrees, below that as whole degrees (the NXP 3.0.35 anatop driver returns whole degrees; the car's logs do not show its unit). That driver measures on each read with 10 ms sleeps on the daemon's only thread, so it is never read at a session's activation or end or at the AP's one-off points. A question mark or −1 denotes an unavailable reading. Compare memory headroom and the change across matched sessions.
- The per-minute detail rows are compact (2026-11-23: the car's v1.6.3 session wrote 3.0–4.7 KB a wall minute, one row per CPU, task, process and interrupt, and with this build's rows a car minute came to 3.0 KB ordinary and 3.5 KB with three video gaps against the writer's 3.36 KB; `test_car_session_fits_the_writer_budget`). Rows written before 2026-11-23 carry one row per item (`cpu cpu=… delta=… elapsed_ms=`, `task comm= pid= utime= stime=`, `memory comm= pid= rss_kib= hwm_kib=`, `irq irq= count= name=` at every sample); the fields below carry the same numbers.
- One `cpu transport= elapsed_ms= cpu=… cpu0=… cpu1=…` row per sample holds each CPU line's deltas since the previous sample for that transport in Linux order, user, nice, system, idle, iowait, irq, softirq, steal (a line whose counters went back is left out). Use `cpu=` for all CPUs or the numbered fields for individual cores. Busy share is `100 × (sum − idle − iowait) / sum` for a nonzero sum. Compare softirq and system shares as well as total busy share. The CMU's two cores fit the four-core detailed output cap.
- One `task transport= n=<tasks in both samples> ticks=<comm>:<utime>/<stime>,…` row per sample: the tick deltas of the tasks matched by PID, start time and comm at both boundaries, the most first; a task with no tick in the interval is left out (absent from `ticks=` but counted in `n`), `,+k` counts any the 384-byte row had no room for. The PIDs of the watched processes are in the `memory` rows. CPU use in percent of one core is `100 × (utime + stime) / (hz × elapsed_ms / 1000)`. Compare aap_service, jciAAPA, hostapd, the daemon and identifiable wl12xx, sdio and ksoftirqd threads. Short-lived tasks and work under anonymous kernel worker names cannot be attributed this way. Up to 32 matching tasks are sampled per sample. A task that restarts gets a fresh baseline. ` top=<comm>:<ticks>,…` names the three busiest processes we do not watch, ranked over every process of the same `/proc` walk (up to 256 kept with their ticks only), not just the threads above.

- `memory transport= sample=<active|end|ap-ready|exit> kib=<comm>.<pid>:<rss>/<hwm>,…` at a session's start and end and at the one-off points: VmRSS and lifetime VmHWM in KiB of each watched process (the daemon, aap_service, jciAAPA, hostapd, udhcpd, the AP guard; −1 unreadable). In between, one `memory transport= rss_kib=<comm>.<pid>:<rss>,…` row a minute names only the processes whose RSS moved 256 KiB or more since the value last written for them (none: no row; the minute's `resources` row shows the sample was taken). A slow growth therefore shows in 256 KiB steps. jciAAPA owns the stock launcher arguments `-l jciAAPA /jci/aapa/blmjciaapa.so`. The daemon identifies itself by PID. Read the four user processes separately since shared pages can appear in multiple RSS totals.
- `wlan` rows give cumulative wlan0 RX/TX bytes, packets and drops. `tcp` gives system-wide InSegs, OutSegs and RetransSegs. At a session's start one `irq transport= irq= count= name=` row per matching interrupt (wl12xx, SDIO/MMC, USB controllers, the VPU) gives its count since boot summed across CPUs and its name, which distinguishes individual host controllers; then one `irq transport= d=<irq>:<increase>,…` row a minute and at the end gives each one's increase since the previous sample (unchanged ones left out, `d=-` none), so the totals are the start row plus the sums. An interrupt not in the previous sample, or whose count went back after a device reset, gets a new total row instead. Missing counters read −1, missing processes and IRQ lines have no row. A station count change reports `change=join|leave` and the new count. The first sample reports `baseline`.
- Wireless sessions add, per minute, one `link` row: wlan0's receive rate sampled every second in memory (`kbps=max/p90/p50`, kbit/s), the receiver connection's receive queue (`rxq=max/mean` bytes; per second by one inet_diag exact lookup of the connection, which is found once a session in `/proc/net/tcp` (the established connection on the receiver port at the AP's own address `WAA_AP_IP`, never another flow on that port) and looked for again at most once a minute while unknown (after three seconds in a row without an answer it counts as gone): on the car's 3.0 kernel every read of `/proc/net/tcp` walks the whole 131072-bucket established hash, and the v1.6.3 build that read it each second cost the daemon ~690 CPU ticks a minute; the field is absent when no sample was had), with debugfs, from wl12xx's `driver_state` read every 10 s (it takes the driver mutex the receive thread needs), the share of samples in which the firmware held the phone in power save (`ps=set/samples`), wl12xx's tx queues (`txq=max/mean`) and the share of samples in which the firmware sensed Bluetooth activity (`bt=set/samples`: bit 11 of the driver's `flags`, set and cleared by the firmware's soft-gemini sense event; a share of samples, not of airtime), with the same reads the station's `last_signal` from mac80211's debugfs (`sig=min/mean/max/samples` dBm, each sample one received frame's level: the car's `iw` prints no averaged signal, and the probe's `sig=` is a single frame), the samples (`n`), the TcpExt deltas present on the kernel (`ofo dack to fr prune bldrop`), the station's mac80211 counters in that minute from debugfs (`sta=<retried>/<failed after all retries>/<duplicates received>/<received dropped>/<filtered: sent while it dozed>`, `-` unreadable; the stock `mac80211.ko` has these station files, the car's `iw` 0.9.21 prints no retry or failure count, beacon loss is not counted by this mac80211), the daemon's own user+system CPU in that minute (`cpu_ms`, getrusage; the budget is about 10 ticks, 0.1 s of CPU, a minute in every phase: one sysfs counter and one inet_diag lookup a second, the debugfs `driver_state` read, the stations listing and the station's `last_signal` every 10 s; every `resources` row also carries `self_ms`, the daemon's CPU since it started, so the cost before a session shows too), and the stock Bluetooth manager's latest status of its services as BCA signalled them (`bca=1.S,2.S,4.S,6.S,16.S`: hands-free, music, phone book, messages, ours; `-` not seen since the daemon started; the transitions are the `bca service=` rows). The decoder's interrupt line (`vpu`) is among the `irq` rows. After each minute sample one bounded, low-priority child writes `radio sta= sig= txr= ina= mcs= sgi= noise= rtt=min/avg/max rx=got/sent` (station dump, the current channel's noise in dBm from `iw dev wlan0 survey dump` (wl12xx reports no busy time), and three pings to the phone, about 2 s: ten kept a dozing phone awake at every minute boundary and took air from its video); once per AP start `radio_ap` (hostapd's HT status, never the SSID), `radio_phy` and `radio_coex`; once per association, from debugfs, `radio_assoc` (flags, HT capability, block-ack TIDs), read again once a minute and written again when it changed (a receive agreement can start after the association); once per association, from hostapd 2.6's STA answer (`hostapd_cli all_sta`, run by that minute's probe after debugfs showed a new station), `radio_sta li=<listen interval> cap=<capability word> aid=<association id> flags=<hostapd's flag names, e.g. AUTH,ASSOC,AUTHORIZED,SHORT_PREAMBLE,WMM>` (`n/a` unreadable; the address line, the rates and the counters never pass): what the U-APSD comparison needs (WMM negotiated, the phone's listen interval) and which TIM bit is the phone's (the AID). debugfs is mounted for the session when it is not mounted and unmounted at its end only then; `fw-statistics` is read as `wlfw` below says. A failing command writes `n/a` once and is not run again that session. No row carries an address of the phone, the SSID or a key.
- **The power-save map** (`resources.c` ps_tick; SYNTHESIS 5 A2, 6: was the phone asleep while frames waited, and is the cached map to be believed). `ap_fw_ps_map` in `driver_state` is the driver's copy of the firmware's map, refreshed only when the chip interrupts: read in a silence it can be seconds old. While a wireless session runs, `driver_state` is read on existing coordinator wakes, at least 500 ms apart (`PS_TICK_MS`). The one-second link checks provide the quiet-session cadence and a stall's own 500 ms reads provide its samples. The 10 s figures `ps= txq= bt=` share those reads, and with each read the `wl12xx` line of `/proc/interrupts` (summed over the CPUs). The `link` row gets `ps2=<samples at 1>/<samples>/<0->1 edges>/<samples with a wl12xx interrupt since the sample before (fresh)>/<samples with the host's ap_ps_map set>`; the `stall` row gets `psi=` beside its `ps=` (one character a read: 1 fresh, 0 no interrupt since the read before, so the bit may be stale, - unknown) and `aps=<reads with ap_ps_map set>` (the host's own map: with one station the host takes no part in power save, so a 1 here is news). Decides: a hold with the phone asleep shows `ps2`/`ps=` at 1 with fresh samples; `ps=1` with `psi=0` is the cached copy of an older state, not evidence of sleep. **Reads the driver holds.** `driver_state`, the `fw-statistics` files, `retry_count`/`excessive_retries` and, with the diagnostic copy, `txdiag_v2` are read by the session's worker process (`fwread.c` `fwr_read_file`; one per wireless session with debugfs, whichever driver), never by the loop: their readers take the driver's mutex, which a recovery holds for seconds. The loop waits for each answer at most 50 ms; a read without an answer by then is missing (as an unreadable read: no `ps2`/`ps` sample, `-` in a stall's `ps=`, `-` in `wlfw`, the node's `txq reads=` count), its late answer is dropped, and while the worker still waits no read is sent at all. Cost: `driver_state` takes the driver mutex and formats ~75 lines, no chip access; `/proc/interrupts` is formatted by the kernel per read. Host benchmark (x86-64, 4 CPUs): 5 µs to read and parse a stock-format `driver_state` copy, 80-90 µs for the host's real `/proc/interrupts` (39 lines); at roughly ten times that on the car's Cortex-A9 the two reads cost an estimated 0.4-0.9 ms a sample, 0.08-0.18 % of one core at 2 Hz, under the 0.2 % budget. Not measured on the car: the `link` row's `cpu_ms` of the first drive with this build tells (the v1.6.4 drive's minutes: about 230 ms).
- **The chip's statistics** (`wlfw`, one row a minute after the `link` row; SYNTHESIS 2, 5 A2): `wlfw fx=<exp>/<fcs>/<stuck>/<retry>/<xretry> rd=<fw-statistics reads in the minute>/<the longest, ms>`, each the difference between this row’s boundary snapshot and the preceding row’s boundary snapshot. `exp` = `fw-statistics/isr_pci_pm`, which in this firmware (7.3.10.0.142) is NOT a PCI power-management count: it is the aggregate count of transmit exchanges that EXPIRED, beacons that missed their 20 ms budget among them (the firmware increments one word on the expiry branch and the stock driver exports that word under the stock name; codex-r3 executed both). `fcs` = `fw-statistics/rx_fcs_err`, frames received with a bad checksum: cumulative on this image (the driver's debugfs reader copies the chip's statistics word under its mutex without clearing it; the car's fcs divided by rd rose 3.2k to 90.6k), so the row is the change since the previous minute row, like every other field. `stuck` = `fw-statistics/event_tx_stuck`. `retry`/`xretry` = the driver's own `retry_count` and `excessive_retries` (beside `driver_state`, no chip access). A numeric field needs two consecutive boundaries with distinct, readable snapshots. A missing boundary gives `-` on that row and the next. A decrease between any two readings of a field in the interval gives `-` for that field. The current boundary supplies the next baseline. Each delta saturates at `999999+` (seven characters: six digits plus `+`, meaning at least a million), so the five `fx` fields stay within the row budget. A `fw-statistics` read makes the driver send one command to the chip under its mutex (`wl1271_debugfs_update_stats`) and it answers from its copy for 1 s after that: the daemon reads at the session's start (the baseline), at each minute row and at a stall's start and end, with at most 10 stall reads a minute. A stall snapshot up to 1,050 ms old serves as the minute boundary without another chip read. The `rd=` field shows how many reads went to the chip and the longest (ms), so their cost is visible. Decides: `exp` climbing in the bad minutes with few `retry`/`xretry` is air the radio could not get within the frames' lifetimes (beacons included: a TIM that never went out); `fcs` is the air's noise as the car hears it. File names and formats: the stock `wl12xx.ko` (`fw-statistics`, `isr_pci_pm`, `rx_fcs_err`, `event_tx_stuck`, `retry_count`, `excessive_retries`, `driver_state`'s `ap_fw_ps_map = 0x%x` and `ap_ps_map = 0x%lx`).
- **Stalls of the receiver connection** (`resources.c` stall_sample; the first drive, 2026-11-24, had the phone's video stop for 0.2-1.7 s many times and once for 4 s, which ended the session, and its rows could not say whether the radio firmware HELD the car's frames for a phone it believed asleep or frames were LOST and TCP's backoff stretched the outage). The per-second inet_diag answer now also keeps `tcpi_backoff`, `tcpi_last_data_recv`, `tcpi_last_ack_recv` and `tcpi_options`. A stall is in progress when that answer shows no data from the phone for 300 ms or more (`tcpi_last_data_recv`) or a retransmission timeout running (`tcpi_retransmits` above 0). Only then, until data flows again, the connection goes, the session ends or 15 s have passed (after the cap no new stall until data flows), the same lookup runs every 100 ms and wl12xx's `driver_state` every 500 ms, at most 20 reads a stall (it takes the driver mutex the receive thread needs; the 10 s read of the `link` row falls on one of them, none extra), and the station's `tx_retry_count`, `tx_retry_failed` and `inactive_ms` are read at its start and end. Outside a stall nothing more is read than before. Every stall is counted on the minute's `link` row as `stall=<n>/<ms in all>/<longest ms>`; the three longest of the minute that lasted 300 ms or more get one row each with that minute's rows (and at the session's end): `stall at=<start of the silence, ms> ms=<length> end=<data|cap|gone|session> tcp=<max tcpi_backoff>/<max tcpi_retransmits>/<retransmissions from the second before the stall to its end> dr=<tcpi_last_data_recv at start>/<at end> ar=<tcpi_last_ack_recv start/end> una=<tcpi_unacked start/end> ps=<the phone's power-save bit at each driver_state read, one character each: 1 set, 0 clear, - unread> fw=<frames inside the firmware, the sum of tx_allocated_pkts[0..3], max/min, then the host queues' max> bt=<reads with the Bluetooth sense bit>/<reads> sta=<the station's retries in the stall>/<its frames failed after all retries> ina=<its inactive_ms at start/end> psi=<beside each ps read: 1 wl12xx interrupted since the read before, 0 not, - unknown> aps=<reads with the host's ap_ps_map set> fx=<the chip's statistics from the stall's start to its end, exp/fcs/stuck/retry/xretry as on wlfw, each delta saturating at 999999+; - when the ten-read cap skipped the start or end read, either endpoint is missing, the end used the start's own snapshot, or a read saw a reset. The start read is taken at detection (and can be later than the backdated `at=`), no older than the driver's 1,050 ms copy> gate=<one character per coexistence gate sample from 1 s before the stall to its end, diagnostic driver only: 0 clear, 1 bit 11, 2 bit 12, 3 both, - a failed sample (including an explicit error reply), or a lone - with no samples>` (-1: unread). A HELD stall reads `ps` mostly 1, `fw` above 0, `tcp`'s retransmissions and `sta`'s failures 0 and `tcp`'s backoff low (a frame held in the firmware lives 8.19 s and is delivered when the phone wakes); a LOST one reads `ps` 0, `sta`'s failures and `tcp`'s retransmissions above 0 and `tcp`'s backoff/retransmits climbing. Cost: nothing outside a stall; per second of stall 9 more lookups and 2 `driver_state` reads (at most 20 a stall), 6 small station files a stall; one row of 130-300 bytes for each of at most three stalls a minute. `test_stall_rows_tell_a_held_stall_from_a_lost_one` drives both kinds through the real sampler.
- **A session's end.** `shim_ended reason= detail= quiet_ms=<since the phone's last data byte> tcp=<the connection's TCP state in a lookup at that moment: est, close_wait (the phone's FIN came first), last_ack, fin_wait1/2, time_wait (the car closed first), gone (no such connection: a reset, or both closes done)>` (-1: no TCP_INFO). At every end that is not an orderly stop (`session-stopped`, `control`, `usb-aa-attach`, `wired-session`) one `tcp_end why=<reason> at=<the newest second's sample> secs=<n> backoff=<one character a second> tmo=<tcpi_retransmits> retx=<retransmissions in the second> data_ds=<tcpi_last_data_recv in tenths of a second, a comma list> ack_ds=<tcpi_last_ack_recv> unacked=<tcpi_unacked>` row gives the last 15 s of the per-second ring, oldest first (one character a second: 0-9, a-f, + above 15, - no sample; the lists cap at 999). The first drive's fatal stall had one `driver_state` read and no TCP figure of its last seconds.
- The minute `link` row adds the TcpExt deltas `srto` (TCPSpuriousRTOs: a timeout that F-RTO found spurious), `dsack` (TCPDSACKRecv: the phone reported a duplicate, a retransmission that was not needed) and `lundo` (TCPLossUndo: a loss recovery undone); the car's 3.0.35 has all three (its kernel image's MIB names), a kernel without one leaves the field out. The wireless `resources ... sample=active` row ends with `tcpopt=<ts,sack,ws,ecn: the connection's tcpi_options; - none; ? no answer>`: spurious timeouts are told by timestamps, needless retransmissions by SACK's DSACK.
- `radio_assoc` cannot carry the phone's U-APSD queues, its maximum service period or its listen interval: the stock mac80211 (compat-wireless of 3.0.35) exposes none of them in the station's debugfs directory (its files: flags, num_ps_buf_frames, inactive_ms, connected_time, last_seq_ctrl, agg_status, dev, last_signal, ht_capa, the rx/tx counters, tx_filtered, tx_retry_failed, tx_retry_count, wep_weak_iv_count; `flags` shows the run-time PS_STA/PSPOLL/UAPSD flags, not what was negotiated). hostapd 2.6's STA listing prints `listen_interval=` but no QoS info.
- **With the diagnostic wl12xx.ko** (CMU TUNE item `radio`; `fwread.c`; the copy itself: `patches/wl12xx_diag.s`). Nothing of this runs with the stock driver: its read-only debugfs node `ieee80211/<phy>/wl12xx/txdiag_v2` exists only with the copy. `radio_pick driver= reason= out= fw= [ms=] retired= fwid=` once per daemon run carries CMU TUNE's selector line for this boot (`/tmp/cmutune-radio`) and its admission record's retirement. The optional `ms=` tuple is stock-module hash / diagnostic-module hash / requested-firmware staging / durable preparation / durable transition to initializing / diagnostic insmod / optional corrective write after failed insertion / durable commit. Durations come from `/proc/uptime` at 10 ms resolution, with `-` for an unavailable or unrun step and a maximum reported value of 999,999 ms. The worker reads the on-chip code-word selectors `0xf7` (psi) and `0xf8` (tim). The [radio challenger](#radio-challenger) defines chip identification, bounded retries and the selector fallback. The `fwid=` field shows each returned word in hex and a dash for a missing word. If a session ended before identification, a later `radio_identity` row updates the first report. The coexistence gate (firmware word 0x2000991c, bits 11-12) is read through nl80211 testmode (command 45, `WIPHY` + nested `TESTDATA`: TI interrogate with a fixed selector 0xf0-0xf6; the answer must echo command 10, status 1, the field's address and width in a 576-byte child 3, or it is not taken) by a worker process forked per wireless session, so a driver holding its mutex can only stall the worker. The worker keeps none of the daemon's descriptors (a listener, the PTY or a pipe the daemon closes is closed for good); fixed-field requests and periodic power-save reads do not schedule a coordinator wake. Exceptional file reads share one 50 ms budget (`FWR_WAIT_MS`) per coordinator pass. Later answers are handled on a later pass; at a session's end the worker is killed and reaped without waiting, and a new session starts no worker while the previous one is not yet reaped (killed while it waited in the kernel: the driver's mutex is not interruptible), then starts it at the first pass after. The health pass reaps a dead worker while idle and the active loop replaces one on EOF. The worker reads the gate at 2 Hz while a session streams. Queued commands take priority over overdue samples. The coordinator collects answers on its existing wakes. Other fields include the beacon failure streak every 10 s and the device clock, last clear and arm once a minute, only while the latest node record identifies an admitted image (0x103 for stock or psi, 0x203 for tim). Each read is timed from the send to the answer. A read over 12 ms or a minute whose p99 is over 8 ms drops the gate to once a minute (`fwread breach=slow` on a per-read transition). Later slow costs remain in `fwgate`’s `cost_us=`. The gate returns to 2 Hz only after two FULL streaming minutes that each had at least one successful timed gate read below those limits; an empty minute, a partial minute, a session-end row and a reconnect do not advance that count, and a breach resets it (a reconnect in SLOW queues its first slow probe). A completed chip read of at least 100 ms, a worker receive timeout, or an explicitly queued request unanswered for 1 s stops sampling for the boot (`fwread breach=<slow|timeout> mode=off`). The coordinator checks every reply’s cost, including errors and late replies, and keeps any eligible gate value. An autonomous send that never returns has no completed cost to check, and the sole worker cannot start another read while it is blocked. The 12 ms / 8 ms soft limits leave about twice the cost of the car's 5.960 ms and 6.364 ms reads; a read holds the mutex the Wi-Fi receive thread needs, so it must stay clearly cheaper than the stall it measures. With recovery a tighter soft limit costs only two slow minutes; the 2 Hz cadence and the 100 ms / 1 s hard bound are unchanged. A p99 breach is reported on the `fwgate` row as `breach=p99`, not as a standalone notice. Rows: `fwgate n=<answered>/<asked> set=<samples with bit 11 or 12> [set_ms=<held time, sample and hold> edges= bits=<1 bit 11, 2 bit 12>: only in a minute with the gate set] [err= to=: only when not 0] clear_ms=<since the last clear> arm_ms=<since the arm, 0 disarmed> bfs=<streak max> cost_us=<p99>/<max> mode=<2hz|1min|off>` once a minute and `txq min=<minutes covered> n=<completions> res_ms=<median of the 10 s intervals' mean host residence>/<max> old_ms=<oldest outstanding frame, max> st=<status>:<count>,... (only the statuses that occurred, 9 any other) ps=<power-save bitmap>/<status serial advance>/<its age ms>` every 5 minutes and at a session's end (the node gives sum and max per interval, so the "p50" is the median of the interval means); every `stall` row ends with `gate=<one character per gate sample from 1 s before the stall to its end: 0 clear, 1 bit 11, 2 bit 12, 3 both, - a failed sample including an explicit error reply>` (taken when the stall ends and kept with it: the ring holds 64 samples, about 32 s, and the row is written at the minute's end); `peer hlid= aid= ac=<BE>/<BK>/<VI>/<VO> sp=<max service period> wmm=` once per association, from the copy's kernel line at the successful add-peer command (`klogctl` read-all: nothing is consumed from the kernel log). `radio_confirm` once a boot: in a wireless session, with a fresh node read matching the selector's image class and the station's rx and tx bytes both risen between two of the 10 s reads of the same association, the daemon writes CMU TUNE's `radio/confirm` (`boot=<this boot>`, fsync, rename, directory fsync); the selector clears its debt at the next boot. With readable counters the test prices minutes 3–29 of a 30-minute session, including each five-minute `txq` row due in those minutes. Calculated maximum widths on flash are 381 B for `stall`, 77 B for `wlfw`, 193 B for `fwgate`, 229 B for `txq` and 64 B for `fwread`.
- Video continuity, wired and wireless, comes from the `aap_service` preload's state file `/tmp/waa-aac/video` (`waa/aacfix/README.md` "Video measurement"; present only while wireless is installed, the preload is not loaded otherwise), read at each minute sample and at the session's end. All times are the same boot-relative monotonic milliseconds as every other row, and the stock log's clock. Per minute one `video transport= n= idle= lost= in=min/p10/p50/max out=min/p10/p50/max in_lt=<20>/<10>/<run>@<ms> out_lt=… frames=<in>/<out> burst_kib=<kib>@<ms> fmax_kib=<kib>` row (`video transport= state=none`: no usable record, or a record without a play or frame yet; `state=play-only starts=<plays>`: the stock player was played and no frame has arrived yet, a black screen told at the minute rather than only at the session's end; `state=edges`: the preload has no publisher thread (`pub=edges`) and its record is still open, so its frames reach the file only at the deinit: those seconds are not rated here but from the ended record's ring when it is published, older ones as `lost`): `in` counts the H.264 messages that arrived at the stock video push per second, `out` the decoded frames that reached the display sink's pad per second (`out=n/a` when that probe could not be installed); `n` the seconds counted, `idle` the seconds in runs of five or more without any frame on either side (projection without video: the phone's own screen, the time before the first frame, a pause; not stutter), `lost` seconds the preload's 64-second window no longer held (the minute sample came late); `*_lt=a/b/c@t`: seconds below 20 and below 10 frames, the longest run of seconds below 20, and the start of the worst second (its ms); `frames` the totals; `burst_kib` the largest one-second byte total with its second; `fmax_kib` the largest single message; `b500=<frames>/<KiB>@<ms> span=<arrival ms>` the busiest 500 ms of a clock minute (by bytes, shown in the row whose seconds hold it) and the time its frames arrived over. `all=min/p10/p50/max` is the per-second floor over every second of the row, idle ones included, and `zero=<runs>/<longest s>@<ms>` the runs of seconds without an arriving frame, the longest and the second it began (`zero=0` none): a freeze of five seconds or more inside motion leaves the active-only `in=` and `in_lt=` as idle but shows here (frames on both sides of the run; its `video_gap` row's context says whether bytes still arrived). The newest second before a silence was published by the preload at its first frames and is never corrected: it counts in `frames=` but stays out of the floors. There is no phone-side clock in these rows: the stock receiver stamps each frame with the CMU's own time of day when its work item runs (`VideoDataWorkItem::run`, adv14 E01), so the preload's "phone" timestamps are the receiver's dequeue times and are not written (rows before this build carried them as `step=` and the second `span` figure; read those as CMU times). Seconds are whole seconds of the monotonic clock (not a sliding window), so a stall across a second boundary splits between two. For each of the preload's ten longest arrival gaps over 100 ms one `video_gap sid= at=<ms of the frame that ended it> ms=<gap> size=<that frame's bytes> before=<frames>/<KiB in the second before the gap began> after=<frames>/<KiB in the second from that frame on> key=<1: an IDR or SPS among them> quiet=<ms since the last message of 32 KiB or more before it, −1 none>` row, written once when its following second is complete, at most three a minute (the longest first) and the rest at the end. Its context (wireless sessions only; a wired row has none) is taken from the daemon's per-second ring (72 s) at the first minute sample after the gap ended, kept with the gap and written with its row even when the row waits for a later minute or its first write was refused by the log budget (it is tried again while the gap is still among the ten; a gap pushed out of them before its row was written is not written and frees its place, so the context of later, longer gaps is never crowded out); each of the three seconds is printed only from a sample of that very second (`-` otherwise), and nothing at all for a gap that no sample of its seconds covers. Whether a gap is a still screen (the phone encodes only when the screen changes) or late delivery is read from the gap's context, not from a timestamp: `kbps` near 0 in the gap's seconds means nothing was on the air (the phone sent nothing, or its window was closed waiting for our acknowledgements: then `tmo` (RTO retransmissions in progress) or `rtx` above 0 and a growing `rto` point at a stalled reply path); `kbps` well above 0 means data was arriving and a frame was not yet complete or not handed on (look at `rxq`: bytes received but not yet read by the receiver). The daemon's own per-second samples of that time follow (`video_gap_context`, `resources.c`): `ps=<0|1> bt=<0|1> st=<s>` the power-save and Bluetooth bits of the latest `driver_state` read (every 10 s) and that read's time relative to the gap in seconds (negative: before it), then for the second that holds the gap and the two before it (oldest first, `-` no sample): `kbps=` the bytes arriving on wlan0 in kbit/s, `tmo=` the receiver connection's timeouts in progress (`tcpi_retransmits`: RTO retransmissions of its oldest unacknowledged segment), `rtx=` its retransmissions in that second (both timeouts and fast retransmits), `rto=` and `rtt=` its retransmission timeout and smoothed RTT in ms, `una=` its unacknowledged segments and `rxq=` its receive queue in bytes (received, not yet read by the receiver). The TCP fields come from `struct tcp_info` (INET_DIAG_INFO) in the same per-second inet_diag answer that gives `rxq` (no extra read; the kernel copies 104 bytes more), kept with the other per-second values in a 72-second ring, so they are the values of the gap's own seconds even though the row is written at the next minute sample (3 to 63 s later); the host-wide `to=`/`fr=` stay on the minute `link` row. A gap longer than three seconds has its earlier seconds outside these three. A gap older than the ring has no such fields. Per-second CPU is not sampled (the minute `cpu` row has it). At most 180 bytes (H9 added `idle=`), cut between fields and kept whole with the gap; the longest row stays under 384 bytes (`test_video_gap_context_fits_the_row_at_the_largest_values`); and `video_out_gaps sid= at=<ms>/<gap>,…` the same for the display side. At the end `video_session transport= sid= ended= starts= frames=<in>/<out> bytes= keys= fails= frame_max= in_gaps=<over 100>/<250>/<500 ms> in_max=<ms>@<at> out_gaps=… out_max=…@… first_ms= last_ms= probe= vdrop=` (or `none`: no new record); `vdrop=` the decoder's display drop of that record (`waa/aacfix/README.md` "Decoder display drop": `off` switched off, `miss` the decoder has no such property, `error` not done, `-` the session made no decoder, `?` an unreadable value). A session record runs from the first frame after the stock player's deinit to the next deinit (`sid`); `starts` counts the stock player's plays (a resume closes no gap). How to read it: a long `video_gap` with a matching `video_out_gaps` entry and a normal `before` arrived late (phone or link: compare that minute's `link` and `radio` rows); a display gap without an arrival gap was decoded or shown late on the CMU; a gap whose `after` second is large with `key=1` after a long `quiet` is a scene change (a burst of large frames). The display side is the frame handed to the sink (`mfw_v4lsink`, `sync=FALSE`), not the panel's refresh. The output count includes pictures admitted by the probe. Intentional catch-up discards are counted in `d=` below. With `vdrop=off` (the preload switches the decoder's QoS drop off, wired sessions of a wireless start included) admitted outputs plus catch-up discards should track inputs over a session; rows before it (v1.6.4 and earlier, or `vdrop=` other than `off`) show the stock decoder's drop of every 8th picture, `out`/`in` about 0.875 (the first drive, 2026-11-24: `frames=45815/40082`). The `irq` rows' `VPU_CODEC_IRQ` is not a frame count (2026-11-23 parked session: 5,550 interrupts against 2,427 rendered frames). The stock log's single `render fps` line is the sink's total over its running time including pauses and cannot place a stutter.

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

### Driver input row

`input transport=wireless n=15 first=54/206 frames=22/1 shown=22/1 shown_n=15 late=0 missed=0 win=8 worst=...`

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
into the Bluetooth process and nothing is written to it. No handle, address or name is fetched or written.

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
header at its address), `read` (the memory could not be read: the process is gone), `range` (values that
cannot be, in two looks running). A new stack process gets one new attempt. The daemon runs on.

The places in the stack's context were each filled by the stock handlers under qemu from events with a
value of its own per field (`waa/tests/daemon/calllink_stack.c`, part of `run_arm.sh`); the list is at the
top of `calllink.c`.

## Integration values and parked-trial assumptions

| Setting | Default | Readers and purpose |
| --- | --- | --- |
| `WAA_STATE` | `/data_persist/waa` | Daemon. Private state including the generation listener receipt, credentials, markers, snapshots and append logs |
| `WAA_BDS_XML` | `/data_persist/waa/BdsConfiguration.xml` | Daemon matches this exact value in BDS argv. Launcher passes it to BDS as an argument |
| `WAA_DIR` | `/tmp/waa` | Daemon and jciAAPA shim. Control FIFO, log and state. Supply the same path to both processes |
| `WAA_AP` | `/data_persist/waa/ap/ap.sh` | Daemon spawns this foreground AP helper, with `lib.sh` alongside |
| `WAA_AP_IP` | `192.168.53.1` | Expected listener IP on wlan0 and /24 gateway (host .1). Keep stable within a generation. The joined gate selects loopback for its isolated radio commands. |
| `WAA_AP_RUN` | `/var/run/waa-ap` | Daemon and AP shell share the volatile journal, child logs and ready/session files. Shell default is `$WAA_VAR_RUN/waa-ap` when that override is set; the native guard receives the resolved directory in argv |
| `WAA_HMI_BUS` | `unix:path=/tmp/dbus_hmi_socket` | BCA connection |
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
needs TWO separate boots before it keeps the feature off.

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

`stream mode=<aac|stock|-> xml=<derived|stock|-> media=<aac|pcm|none> aac_frames=<n> aac_err=<n> aac_starts=<n> playing=<0|1> next=<aac|stock|-> why=<reason|-> own_fail=<reason|-> misses=<n> aac_bytes=<n> pcm_bytes=<n> audio_ms=<n> gap200=<n> gap1000=<n> gap_max=<ms> gap_at=<ms|-> push_wait=<n> wait_run=<n> [xml_why=<reason>]`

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
(average kbit/s is `bytes * 8 / audio_ms`), `gap200`/`gap1000` gaps over 200 ms / 1 s, `gap_max` and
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

The minute forms (`sample=minute`) leave out the constants `own_wait`, `switch=0 switch_why=-` (stream-aac) and the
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
rebuilds in this session), `stop_ms_max` (longest synchronous Stop this process, in ms), `dev_nz`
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
| `starts`, `wrapped`, `errors`, `push_fail`, `oversize`, `no_config`, `bad_config`, `pcm_media_players`, `pcm_media_pushes`, `aac_bytes`, `pcm_bytes`, `audio_ms`, `gap200`, `gap1000`, `adts`, `push_wait`, `pcm_starts`, `slot_moved`, `reactivated`, `defaulted`, `unknown_media_pushes`, `unplayed`, `own_units`, `own_pcm`, `own_err`, `rescued`, `own_wait`, `verdict_ms` | `sess`, `gen` (string), `resc_ok`, `resc_wait`, `own_drop`, `own_cpu_ms`, `first_write_ms`, `win_units`, `win_out`, `xrun`, `own_rebuild`, `own_q_max`, `stop_ms_max`, `own_first_ms` (latency), `own_skip`, `own_fail` (string) |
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

**Video offer.** Both paths advertise 60 fps. The derived file changes the media audio offer.
The `video` rates count frames per monotonic second and `lag=` measures hand-offs in milliseconds.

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

`tune.c` (fps-20261123, fable REPORT A1). The CMU's replies to the phone, one acknowledgement per video frame with at
most 4 frames unacknowledged, are a thin stream: Linux repairs a lost one only after three duplicate acknowledgements
or the retransmission timer (200 ms and more), and the phone's video waits as long. When projection becomes active
the daemon reads `/proc/sys/net/ipv4/tcp_thin_dupack` and `tcp_thin_linear_timeouts` (kernel since 2.6.34; the car
runs 3.0.35), writes the two values to `$WAA_VAR_RUN/waa-tcp-tune` (default `/var/run`, a tmpfs on the car), and
only then writes `1` to both. Rows:

- `tcp_tune thin=1/1 was=<dupack>/<linear>` at activation, right after `projection_activated`;
- `tcp_tune n/a why=absent|unreadable|read-only|note|write` when a file is missing or refuses a write, or the note
  cannot be written; then nothing is changed (both files must open for writing first);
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

## Video window

`vwin.c` logs one row per offered wireless session and decides the next CMU start's `video-window`
(`waa/aacfix/README.md` "Video window"):
`vwin state=<window=n|stock|mismatch|error|-> file=<n|stock|-> frames=<n|-> starts=<n|-> connected_ms=<n> next=<n|stock|-> why=<reason|-> misses=<n> [video_pid=<n>] [excused=<finish reason>]`.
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
- a frame arrived: the window stays, the short-session count clears; so does every session CONNECTED for
  15 s or more, whatever it showed;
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

## Radio challenger

In plain words (for the owner):

1. OLD uses stock firmware on channel 6 with U-APSD off. Both shipped challengers also use channel 6. N3 enables U-APSD with the tim firmware. N4 enables U-APSD with stock firmware.
2. Drive out on one ignition and back on the next. Switching off normally cuts power on both legs. The car counts outbound fast retransmissions, gaps in arriving audio and TCP stalls.
3. A fresh INSTALL leaves the selector request absent. The first eligible drive measures OLD, then the daemon requests tim for N3. The car alternates eligible drives until each side has 10 minutes of music or projection audio.
4. A clear win keeps N3. A clear loss gives N4 its turn with OLD’s minutes kept. If the radio rates overlap or the audio evidence vetoes a win, the car keeps alternating. After eight inconclusive ignitions it tries the next candidate.
5. If the list is exhausted, OLD stays for good.
6. If a candidate misbehaves (a stall of 5 s, a dropped session, or very many gaps after selection), it is dropped at once and for good. After a guard retirement the AP restarts with OLD’s settings if challenger AP settings were active. The phone reconnects once. A firmware cannot be swapped while driving: that drive goes on with it, and the next drive does not ask for it again.
7. Updates using the same scoring format keep the decision. The first update from v1.6.6 starts a fresh comparison and honours previous retirements. REMOVE forgets everything.

Why: the first drive's multi-second one-way stalls and audio gaps have car-side suspects (private stall-20261125 SYNTHESIS, radio-load-20261125): the firmware's empty TIM under the Bluetooth coexistence gate (psi removes the hold at its root; tim keeps the TIM truthful; U-APSD lets the phone release held frames), and the channel (1 sits on Korea's 1/5/9/13 hotspot plan and is the farthest from the phone's LTE band-7 uplink). The list is ordered by expected effect; no factor-by-factor comparison, no attribution.

**The list.** The default table in `arm.c` contains N3 and N4. The November 27 N1 drive lost about 1.2% of outbound frames and recorded about 27 fast retransmissions per minute. The earlier drives lost 0.1–0.7% with 5–9 fast retransmissions per minute. The comparison uses outbound TCP fast retransmissions, audio gaps and measured TCP stalls. It has no measure of input-to-display latency. Build a study daemon with `make -C waa daemon-psi` to produce `build/waa-daemon-psi` with N1 (psi on channel 1) and N2 (psi on channel 6) ahead of N3. Both lists use the same persisted names and have controller fixtures. A study PACKAGE takes one option: `ARM_WITH_PSI=1` in the environment of the build gives the packaged daemon (the ordinary target names) the study list and the package the psi recipe; without it neither is present.

The model test drives the controller and chip-word comparison across selector and stock Wi-Fi readiness, delayed or missing chip words, reconnects, AP admission withdrawal, sessions, relaunches, installation changes, and cuts before or after a rename. Slow and stuck workers change when the simulated chip can reply. The daemon and firmware-worker fixtures also exercise actual worker commands and durable confirmations. Each seed also runs a two-leg trip with millisecond durations, a mixed trial, and three all-cut round trips with minute noise and reconnects. The all-cut fixtures require a clear win or loss on ignition two and a marginal trial to expire at eight. Python reconstructs the decision from the reported minute samples using exact integers. It checks both extreme completions and generates hidden bursts and stalls at every integer tail length up to 65,000 ms across the sweep. The normal controller suite runs 256 seeds and prints the seed and step on failure. Pass a seed count and first seed after the fixture path to `tests/daemon/test_arm.py` to reproduce or extend the run.

**A phone that fails frames under psi.** With psi the chip ignores the phone's power-save announcement, so frames to a dozing phone can fail instead of being held. Both AP profiles pin `disassoc_low_ack=0`, `ap_max_inactivity=300` and `skip_inactivity_poll=0` to preserve stock hostapd 2.6 behavior. A low-ACK report is an event only. The `ready` row shows `low_ack=0`. The receiver's own liveness (ping and receive timeouts) and this guard (stall, gaps, an unexpected end) still judge such a session.

On a psi boot the chip does not report the phone asleep. The firmware power-save map reads as awake even when the phone is dozing.

**Sides and order.** One leg is one ignition whose AP became ready, across stops, reconnects and daemon relaunches. A fresh comparison starts with OLD. An ignition that never becomes eligible leaves that side due. After retirement the next challenger inherits OLD’s pool and the usual planning rules apply. While only one side has 600,000 ms of observed wireless play, request the other. Otherwise alternate. Each new challenger starts with its own eight-leg allowance and inherits OLD's evidence. The next ignition applies the result.

**Decision.** Both sides need 600,000 ms of identified wireless play. The link rate is the sum of Linux `TCPFastRetrans` deltas divided by the number of complete, identified wireless minutes. This counter covers the head unit’s TCP traffic during projection. The daemon uses the existing `fr=` sample from the link row. A minute counts when the two kernel reads are 59–61 seconds apart and the counter stayed readable and monotonic. A reconnect starts a new baseline. A partial final minute, a minute crossing SAVE LOGS, or a firmware leg supported only by a selector claim supplies no link evidence.

* A measured challenger stall of at least 2 s that exceeds OLD’s measured maximum vetoes a win. It establishes a loss if even OLD’s cut tail could not match it. The live 5 s guard retires a challenger immediately.
* With at least ten valid link minutes per side, a side has high outbound loss when its rate reaches 20 fast retransmissions per wireless minute and is at least 1.5 times its peer’s rate. A high-loss challenger loses independently of its audio.
* A challenger can win when OLD has high loss, or when the challenger averages at most one fast retransmission per minute against at least four on OLD. Both audio gap classes must also pass. At 200 ms and 1 s, audio vetoes a win when `5 (g_c - 2) p_o > 6 g_o p_c`, where `g` counts gaps and `p` counts playing milliseconds. Equality passes this check.
* All other qualified comparisons continue. The eighth ready ignition closes an unresolved comparison with a final inconclusive receipt and moves to the next challenger. Old and new settings with ordinary link rates can therefore use all eight ignitions.

Touch publishes `/tmp/waa-aac/radio-stop` at acceptance of an owner stop, before any logging or USB work.
This covers SAVE LOGS, TURN OFF, INSTALL, REINSTALL, REMOVE and confirmed restarts. The first press in the boot
wins. The marker is an atomically published uptime in milliseconds at 10 ms resolution. The stock drive clock
anchors agree with `CLOCK_MONOTONIC`. The daemon consults it before scoring, including after a busy pass.
The separate `daemon.stop` fence still controls teardown and provides a time fallback for stops without a stamp.
The audio producer reports the pre-stop share of the closing minute, including overlapping players and pauses.
If that share is unavailable, the daemon keeps the preceding evidence and treats the leg as cut. Gap, link and
stall diagnostics continue through the channel probe.
For SCO coverage the producer's tmpfs record carries `bounds=<first contributing playback>/<last end>` and
its live header carries `live_at=<first contributing playback> live_to=<latest counted gap end>`. An
empty preview does not test SCO coverage. The daemon still groups and encodes `agap` by the minute
where each gap ends, with the original `t=` interval. Scoring looks back into the preceding minute for
carry-in and can count partial playback when the session starts inside an idle minute.

The `link` row uses `hfp=1` for a witnessed SCO overlap, `hfp=0` for an interval fully covered by idle
samples and `hfp=-` for incomplete coverage without a witnessed overlap. Idle coverage ends at the last
real sample. One read at the link boundary supplies the same coverage result to the row and radio score.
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

Only intervals fully covered by idle samples can score link minutes, audio records and stalls or trigger
the live 5 s stall retirement. A qualifying stall with unknown call state on a running challenger requests
OLD for the next ignition without scoring the stall or retiring the challenger. The checkpoint stores
`hfp_fallback=1` for the rest of the ignition so a daemon restart preserves the request. It also selects OLD
AP settings on the next ignition, including after a challenger that already used stock firmware. The following
ignition can request the challenger again. A witnessed SCO overlap excludes the stall from both actions.
A missing, unreadable or unrecognized sample breaks idle coverage. A readable
opening expires 120 seconds after the last open sample if the source disappears. The controller removes
preview counts for excluded audio records and keeps the diagnostic rows. `why=hfp` marks a comparison that
still lacks enough scored play or link minutes on a side with unknown intervals, even if firmware identity
is only a selector claim. The checkpoint's optional `hfp=` mask stores those sides (bit 0 OLD, bit 1
challenger). At the eight-leg limit the verdict is `result=inconclusive next=old ... why=hfp`.
The next ignition freezes that receipt and starts the stock AP. Later ignitions stay on OLD without
starting a challenger or writing a named retirement for the inconclusive comparison. INSTALL clears
`want`. The first ignition after that clear restarts the comparison on OLD with zero scores and
keeps any existing named retirements and earlier receipts. SCO source rows remain diagnostic.

A cut leg reserves 65,000 ms of unreported playing time on the normal minute cadence. The producer publishes the counts of measured 200 ms and 1 s gaps in its unfinished minute on its existing one-second tick. During an open comparison the daemon reads both unfinished counts and completed records on the one-second wireless link tick. Its checkpoint includes the producer cursor and both counts. When the complete record arrives, it adds only the remaining gaps and credits the whole playing duration. A complete link sample, a new relevant TCP peak of at least 2,000 ms or a downgrade to claim identity also requests a worker. A refutation rolls back the ignition. A worker already writing its snapshot can finish first. One subsequent worker then writes all intervening evidence.

For each cut and gap class, allow one carry-in gap plus the ceiling of the unseen seconds times that leg’s busiest saved gap rate (gaps per second of play). At each cut the controller adds the resulting allowance to the subtotal for its side and evidence source. A flushed leg contributes only its measured gaps and play. An open minute contributes its observed count over 60 seconds until its playing duration is known. A cut with zero observed gaps of a class gets one carry-in gap of that class. The empirical allowance is capped at the physical ceiling for two players, each of which can close an already-open gap. A burst in the unseen seconds can exceed the estimate and reverse a decision.

A producer publishing open counts gets a five-second gap window, including two polling intervals and three seconds for scheduling and durability. The ceilings are 52 gaps of at least 200 ms and 12 gaps of at least 1 s. A producer without open counts uses the same estimate over 65 seconds (ceilings 652 and 132). The playing-time allowance stays at 65 seconds in both cases. Earlier saves that retained empirical estimates use their 65-second window. A predecessor that saved counts without minute rates retains conservative allowances for that cut’s nonempty classes.

To evaluate a possible win after a cut, give OLD all its unobserved playing time and give the challenger its estimated missing gaps. If the resulting audio test vetoes the win, keep collecting. For a stall loss, OLD’s ceiling is its measured maximum plus 65 s if any eligible OLD leg was cut. A stall cannot span two ignitions. The link calculation uses complete observed intervals on both sides. A slow or failed checkpoint can omit measurements from a later interval.

**Firmware.** On the car the daemon starts before stock Wi-Fi. The November 24 capture shows daemon start at 33.915 s and AP recovery at 34.026 s, then `start_wifi` at 34.961 s on boot 73. Boot 71 shows 31.813 s and 33.707 s. The daemon leaves `want` untouched while it waits for the selector. A missing request selects stock. Stock `init_cmu` mounts a fresh `/tmp` tmpfs, so the untagged selector row is available for this boot as soon as it appears. Without a usable row, `/var/run/start_wifi_ready` from stock `start_wifi.sh` releases startup. If neither arrives within 60 seconds of daemon start, the daemon logs one `radio_arm_selector_timeout fw=unknown` row and starts the stock AP profile. With the radio item installed, a missing, stale or unrecognized result leaves the trial unscored and requests stock.

Each readable chip word independently confirms or refutes the value expected for that position. Either refutation vetoes the boot, restores the playing time, gap counts, boots, stall maxima and OLD histogram saved before that ignition, and requests stock. A previous verdict from that boot is void. Two matches give `ident=chip`. The session worker retries just the unfinished words on the existing ten-second node sample, at most three commands per word per daemon boot observation. A reconnect keeps the budget and the words already read. An error or timeout remains unresolved until the last attempt has finished.

If either word stays unreadable after those attempts, a working diagnostic node with the selector's matching cached-image class permits `ident=claim`. This includes one match plus one unreadable word because the missing word could still distinguish another image. The upload keeps those boots as diagnostic evidence. Confirmation for the selector also requires traffic in both directions at the same station and a fresh matching node sample. A genuinely missing leaf under the open driver directory uses selector-only credit and supplies no diagnostic confirmation. A missing directory or an unreadable or unadmitted node supplies no fallback. A relaunched daemon rechecks identity while retaining the boot's rollback boundary and gap cursor.

The request is `fw=stock|psi|tim gen=<ARM_GEN> seq=<list position>`. A failed checkpoint requests stock. If a periodic write fails while challenger AP settings are active, the daemon restarts the AP on stock settings. Two refusals of the same image drop the challengers using it. Without the radio item, stock runs and two unavailable image boots advance to N4.

**Reading SAVE LOGS.** Open the challenger's `radio_verdict` line in `wireless/radio-arm`. The `legs=` ledger records OLD (o), challenger (c), or unidentified/mixed (x), uppercase for a cut. Wide counters use hexadecimal (`cx=`) or base 32 (`cz=`) for all four tuples. A parked `final=0` line uses all data saved so far. A clean daemon exit can close the tail only after reading the matching preload process and session's deinit record. An older preload or missing close witness leaves the interval open, even on SAVE LOGS. A producer can stop with a partial minute still unpublished. `why=minutes` asks for sufficient observed playback and complete link minutes on both sides. With enough exposure, `why=tail` means the link rates give no decisive advantage or the audio/stall veto prevents a win. `why=identity` means the chip reads could not supply ten minutes on both sides of a firmware comparison. An upload with only selector evidence already reports the identity reason on the first leg. Both cases continue until the eight-leg limit. A subsequent ignition writes the final receipt and its replay source together before applying a choice. Each frozen link group in `peaks=` requires a `final=1` row for the same challenger. If a power cut removes that row, the daemon restarts the comparison on OLD and SAVE LOGS rejects the incomplete record. If `collection.txt` says `wireless_radio_checkpoint=stale`, the archived file predates a failed radio write.

The first line’s `last=` is the previous eligible side used to plan this ignition. It is `x` on the first ignition. The receipt’s `legs=` includes the current ignition. The first line’s `s=` tuples hold all eligible totals in OLD/challenger order. `claim=` holds the selector-only subset. When both chip samples qualify, subtract the claims and use the first two `chipmax=` fields for the verified stall maxima. The next four fields give OLD link minutes, OLD fast retransmissions, challenger link minutes and challenger fast retransmissions. The copy under `before=` is the ignition rollback boundary. A finalized receipt keeps the same four inputs after `peaks=`, in a comma-separated group prefixed by the numeric challenger name (3 for N3). Otherwise firmware trials report the pooled figures for diagnosis and stay inconclusive. For N4, stock firmware is common to both sides. The ready AP's channel-6 hostapd configuration identifies U-APSD on (N4) or off (OLD), recorded as `ident=ap`. `tail=` holds prior eligible legs, this leg's flushed flag and its two credited open-record counts and the live-publication flag. The receipt’s leg history reads left to right. Lowercase o/c means flushed OLD/challenger, uppercase O/C means cut. After this ignition’s four peak rates, tail format 1 appends the version, the winner’s accumulated guard play in milliseconds and its count of long gaps. Each of the four comma-separated groups stores three numbers: cuts, summed short-gap allowance and summed long-gap allowance, in OLD chip, OLD claim, challenger chip and challenger claim order. Rates are scaled to 65 seconds and rounded up. Because 65 is a multiple of five, this also gives the exact rounded allowance for five seconds.

A totals checkpoint writes the forecast request before publishing the new comparison. A fully published decisive checkpoint already requests the winning image or the next challenger’s image and list position. A cut just after the `want` rename can leave the selector running that new request with only the preceding totals on flash. The next boot recomputes from those totals. If the qualifying minute was lost, the trial stays open and requests the missing side. A refused image can also put a different firmware on the radio for one boot. The AP row identifies what ran.

The checkpoint journal holds at most four rows per generation, one per challenger. A minute checkpoint updates the existing snapshot as part of its ordinary write. It adds zero verdict rows to the minute log. Checkpoints replace the provisional line in place in the new snapshot. A final line survives later decisions and verified reclamation of `daemon.log.1`. On upgrades, any older `daemon.log` verdict is historical. `wireless/want` is the selector request for the next ignition. Tuple fields are boots, playing milliseconds, gaps of at least 200 ms, gaps of at least 1 s, and longest stall in milliseconds. The same encoding applies to every tuple in a row.

**Guard.** The guard polls completed records on the one-second wireless link tick once the selected challenger is applied and its identity is sufficient for scoring. Permanent OLD skips this poll. A stock image on channel 6 with U-APSD off feeds OLD's pool. Persistent AP recovery skips challengers requiring AP changes. A challenger retires for AP startup failure, AP loss, a fault after credentials without media, an unexpected session end, or a stall of 5 seconds. Excused ends include HMI disconnects during admission. After selection, the cumulative 1 s gap guard waits until the verified winner has accumulated as much verified playing time across drives as OLD played in the saved decision receipt. The ordinary checkpoint saves that time, the long-gap count and the producer cursor together, before repairing the selected image request. A relaunch skips records already counted. At comparable exposure the guard applies the decision inequality. A worse rate retires the winner with `why=gaps`. A healthy comparison starts a fresh sample at the next record. Once a winner has been selected, with at least five OLD minutes, two consecutive playing minutes above both 30 gaps of 200 ms per minute and twice OLD's median also retire it. An OLD median in the overflow bin of 64 or more disables this comparison. Every challenger launch, including N2, saves an unfinished mark before starting. Withdrawal or clean exit before the AP start clears the prepared mark. Two unfinished starts retire the challenger. An OLD-only recovery start or confirmed stock network ownership clears the unfinished charge. Two activated sessions with fresh playback requests but no playing time retire it. The minute checkpoint keeps one observation per offer across a cut, and playing time clears the count.

A guard retirement with AP parts in force restarts the AP on OLD's settings and keeps its retry budget. The loaded firmware stays until reboot. When the radio directory exists, a retirement first commits a stock request together with its retirement rows. The selector rejects the multiline request and chooses stock. Before publishing the stock request, the daemon syncs the retirement staging file in its own state directory. After a cut it can recover those rows even if INSTALL cleared the request. The controller record also keeps the dropped names so a failed retirement-file write cannot re-arm a dropped challenger. During normal operation `radio-arm-retired` keeps the reasons and `want` goes back to one line.

**Lifecycle.** The record `radio-arm` and the drops `radio-arm-retired` are not `ap-*` files: INSTALL keeps them, so a decision survives updates. A previous generation starts afresh. Checkpoints written with call-state and owner-stop scoring carry `score=1`. An unmarked open comparison starts afresh on OLD once, with no inherited scores. Finished verdicts in checkpoints with link counters and named retirements stay in force for the generation. A saved trial or retirement naming a removed challenger also starts a fresh OLD comparison. The daemon logs one `radio_arm_migration saved=fresh` row, clears that trial’s evidence and preserves known guard retirements. A loaded image used by no listed challenger scores for neither side. REMOVE (`aa-dr/packaging/uninstall.sh`) deletes both and want. An unreadable record starts the list again (`radio_arm_invalid`); an unreadable drop record drops every challenger (OLD for good); an unwritable record runs OLD for the boot (`reason=no-record`).

**What the car sees of U-APSD.** `radio_sta` prints hostapd 2.6's station `flags`: `WMM` means the phone associated with QoS, which U-APSD needs; hostapd 2.6 has no field for the phone's U-APSD request (`qosinfo`), so no row claims it. The AP's own advertisement is the `ready` row's `uapsd=1`.

Rows (the N1 examples use the psi study build; every row fits 383 bytes):

```
radio_arm arm=n1 pos=1 side=chal reason=trial fw=psi ch=1 want=psi ident=pending     (each AP start: arm=old|n1..n4|none what really runs; reason trial|decided|old-for-good|no-record)
ap radio_arm abandoned=c why=exited                                    (ap.sh: the challenger's parts fell back to OLD within the start)
ap radio_arm applied=a why=recovery                                    (ap.sh: a recovery start ran OLD's parts)
radio_arm_retired arm=n1 why=stall pos=1 ms=5400 restart=yes want=psi ident=chip  (each drop; detail end=|ms=|rate= median=)
ap_restart why=radio-arm
radio_trial pos=1 chal=n1 side=chal fw=psi want=psi dropped=- decided=- ident=pending
radio_trial old=2/1440000/240/12/1500 chal=1/720000/60/0/800 median_old=10/24 ident=chip   (boots/play ms/gaps 200 ms/gaps 1 s/longest stall ms)
radio_verdict arm=n1 result=pass next=n1 old=1/720000/240/12/0 chal=1/720000/120/0/0 ident=chip claim=0/0/0/0/0,0/0/0/0/0 legs=oc final=0
radio_verdict arm=n1 result=loss next=n2 old=3/720000/120/12/0 chal=3/720000/300/36/0 ident=chip claim=0/0/0/0/0,0/0/0/0/0 legs=ocococ final=0
radio_verdict arm=n1 result=inconclusive next=- old=1/660000/100/0/0 chal=1/660000/125/0/0 ident=chip claim=0/0/0/0/0,0/0/0/0/0 why=tail legs=Co final=0
radio_verdict arm=n1 result=inconclusive next=- old=1/660000/100/0/0 chal=1/660000/70/0/0 ident=claim claim=0/0/0/0/0,1/660000/70/0/0 why=identity legs=co final=0
radio_arm_invalid saved=fresh | radio_arm_save_failed errno=<n> | radio_arm_want_failed errno=<n>
```

The two `radio_trial` rows are written at the daemon's start (the record as found: a boot a power cut ended still shows its totals) and at its exit. Budget per boot: the two trial rows twice (about 4 x 120 bytes at the car's widths, 141 at most in the fixture), one `radio_arm` row per AP start (about 85), a drop row now and then (about 90): under 600 bytes a boot, nothing per minute (the ordinary wireless minute of `test_car_session_fits_the_writer_budget` does not move). Flash: the recovery process saves the boot choice, and helper processes save the pending launch and ready checkpoints while the coordinator can service a dial. During an open comparison a valid link minute requests a durable checkpoint using the existing worker. It can add one checkpoint per wireless minute. The worker also saves adverse gap, stall and identity changes between minute flushes. A decided winner and permanent OLD skip totals checkpoints. After selection, each newly counted guard minute can rewrite `radio-arm` with the guard counters and producer cursor. Guard transitions remain durable. At the end the daemon consumes the stream’s final gap records before checkpointing.

## Measurement completeness (phase 8): rows, scope and power-cut loss

All rows below are written by the daemon into `daemon.log`. A row is *durable* only after
the next `log_sync()`: the minute's single fsync is now **after** all its rows (H1), and
the early sample adds one extra sync (counted in `resources logw=`). A power cut can lose
the unsynced tail. `gen` is the `aap_service` pid, `sess` its session count; `sample=` is
`early` (20 s after activation/wired detection), `minute` or `end` (end rows are absent
after a power cut). Every value is under 24 characters; every row fits the 383-byte cut.

| row | keys | scope | written | a power cut loses |
|---|---|---|---|---|
| `stream-aac`, `stream-aac2` | the two path-evidence rows below; `sample=early\|minute` added; the minute form carries `gen sess`, the fields that changed since the session's previous stream-aac/aac2 row (all of them on its first) and `session sample` (the unchanged values are on the row before: a reader carries them forward); a minute where none changed writes none | session | early, each minute, end | the current unsynced minute; an early sample keeps the first 20 s |
| `agap r t ms n l ov lost g h q z ad tail k c d p`, `agap r=<rseq>.<i> d p` | audio arrival gaps per minute (`waa/aacfix/README.md` “Every arrival gap”). `r` preload record, `t=<from>/<to>` CLOCK_MONOTONIC ms, `ms` playing time, `n=<100>/<200>/<1000 ms and more>` closed gaps, `l` list threshold, `ov` events lost at the writer of the preload file, `lost` records missed by the daemon, `g` reference generation, `h` five closed-gap counts for 100–199 ms in 20 ms classes and their combined duration in ms. `k` rows of the record, `c` CRC-32 of the list, `d` the list of exact intervals from 200 ms up (up to 240 characters on the first row, 330 on later rows). Own AAC adds `q` (end lead upstream of ALSA/cap drops/prefills), `z` (count of completed device zero runs ≥50 ms and the longest as end offset/length), `p` (opening/closing upstream lead for each listed interval), optional `ad` (last stock media delay sample, offset ms/frames, unknown when absent) and, on Stop, `tail` (last nonzero write in ms after Stop). The part limits apply to the combined list and lead characters. `waa/tests/daemon/agap.py` reads both generations of rows and prints the paired lead bins in ms. | minute (the preload's) | each minute sample, a session's end, the 2.5 s re-read (the deinit's record) | the records after the last synced sample (the file keeps 8 and the reader drops repeats) |
| `stream-aac3 gen sess starts stops rx aac_bytes pcm_bytes audio_ms gap200 gap1000 gap_max gap_at act_ms act_max own_fail own_nz0 pi pcm_vote sample session` | arrival bytes, gaps, activation delay, PI, phone-pcm vote shadow | session | early, end; each minute too, with every changing field except the arrival gaps (`audio_ms gap200 gap1000 gap_max gap_at`: the minute's `agap` row carries the counts, histogram and longer intervals) and `gen sess pi` | nothing after the last synced sample; before phase 8 all of it was end-only |
| `stream-repair ... [sample=early]` | slot repair, ASC, armed/offer/first, idle stock errors | session | early and end | the end copy only |
| `stream_late_gap gen sess gap_max gap_at after_ms session` | the ended session's longest audio gap when it ended after the end read (`after_ms` after it; the first drive's fatal 4062 ms gap ended 207 ms after it), found by one re-read of the preload's state 2.5 s after the end; its `gap_at` is then the base, so the next session's rows do not show it (`gap_max=0 gap_at=0` on `stream-aac3`, `-` on `stream`) | session end | once, 2.5 s after an end, only for such a gap of the same `gen`/`sess` | a power cut inside the 2.5 s |
| `stream-cush gen sess ag zr sample session` | Session histograms of media arrival gaps and device zero runs. SAVE LOGS recognizes the historical row name. | session | early and end | events after the last sample |
| `stream_stop gen sess n dur act_ms stop_ms units own_nz0 own_nz dev_nz resc_wait ag zr session` | A finished Start. A jump in `n` folds several Starts into one row. The session's `ag` and `zr` buckets begin at 200, 300, 500, 700, 1000 and 2000 ms. A missing counter reads as −1. | Start | 1 s poll when `ls_n` grows, ≤6/minute (a row the writer refused is tried again at the next poll and spends none of the six) | a Start unfinished at the cut, and finished Starts after the last early/minute sync: an ordinary row, on flash only with the next early/minute sync |
| `stream_verdict ... dev_nz act_ms commit=<ok\|fail>` | verdict evidence and strike/mode write result | process/session | 1 s poll, end | none once the row was synced; `commit` tells whether strike 2's mode write landed |
| `stream selftest ... / stream_selftest ...` | boot's saved mode and why, strike+PCM state, `strike_boot=same\|other` | boot | daemon start | nothing (durable files); the boot of the mode write is not known (no boot stamp in `stream-mode`) |
| `video_first transport sid first_ms vdrop` | the first picture of a preload record, with the record's decoder display drop (`vdrop=`, as on `video_session`), at the 20 s early sample when it is there already (G10: a 20–60 s session ended by a power cut keeps it); never for a record already ended when the session started (H6: a restarted daemon finds the previous session's on disk; also not as `first=`) | session | early | nothing after the early sync |
| `video ... g=<over100>/<250>/<500> keys=<n> [first=<ms>]` | `first=`: the first picture of a preload record, once, on the first admitted row that has it (C12/G10: the early `video_first`, else the first minute row; a row the writer refused does not count; also on `video_session` at the end); arrival-gap deltas and key frames since the previous minute of the same preload record (a new sid or pid counts from zero) | session | each minute | the current minute |
| `video_worst sid at in out kib <context>` | one sub-10-fps non-idle second (arrival, or display when the probe measures it), context capped at 80 B at a field boundary, its `idle=` kept | minute | at most one per minute | the current minute's stutter second |
| `projection_activated connected_ms vwin=<n|state> ping=<ms|state>/<ms|state>` | video window in force (`<n>` from the preload's `window=<n>`; else its state word, `-` none); ping timeout and receive timeout in force (`<ms>` from the preload's `timeout=<ms>`, then after `/` its `recv=` value: `10000/14000` both patched, `mismatch`, `error` or `error-<why>` one not; `waa/aacfix/README.md` "Ping timeout"; `-` none: the stock 3000 ms and 5000 ms) | session | activation | nothing (the row is event-durable) |
| `ap arp_first seen=1 flags=<hex>` | a neighbour was seen — never its address | AP start | event | nothing |
| `waa_selftest_attempts=<n>`, `waa_selftest_first=<line>` in `installed.txt`; five state files in the SAVE LOGS archive | INSTALL attempts/first result; `stream-mode`, `video-window`, `aac-selftest`, `aac-strike`, `payload.sha256` | install/export | INSTALL / SAVE LOGS | nothing once written (files are durable) |

Corrections to older readings: a verdict from an earlier session prints `verdict=prev`; on
`path=own` the stock player's `aac_starts`, `playing`, `push_wait` and `wait_run` print `-`;
a measured 0 ms `own_first_ms`/`first_write_ms` is `0`, not `-1`; the phone-pcm run is
written at the first minute sample (once per session), not only at the end.

The snapshot's OEM section keeps the newest complete filtered lines within 16 KiB.
Up to two BLM_TIME clock rows and a count summary follow that tail. Kept classes
include stock network-manager rows under Generic, projection receiver modules under
Std, AUDIO_MGR state changes and VBS_BUS_AM mute transitions. The real-corpus test
checks privacy, shared-tag row shapes and connection-stage coverage. It reports
tag counts for diagnosis. The dense snapshot test checks the byte cap. The stock
archive keeper copies compressed segments raw under its separate 32 MiB budget.
The phase 8 report measured about 1,493 B/min for the added audio diagnostics and
describes how the filter narrows those rows.

Gate: `make -C waa test` (stream, storage, video, daemon, guard).
