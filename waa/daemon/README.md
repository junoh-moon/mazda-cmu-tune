# Wireless AA session daemon

`waa-daemon` is the root, foreground session coordinator for NA 74.00.324A. A single poll loop services the phone. A short-lived startup child fences any orphan arm and recovers the AP journal before new admission. Launch it as an independent background job. Stock boot, BDS, NMS and jciAAPA must have no dependency on its readiness or exit status. Use a single launcher with no automatic respawn on exit.

The service declaration belongs in the private XML supplied to BDS with `-configFilePath`. The installer can obtain the ID, name and UUID from [service.h](service.h). The daemon only observes BDS. Service 15 remains available for the IMU collector. Installer and service advertisement are separate deliverables.

## From dial to session end

1. On startup the daemon locks its private directory, loads the breaker, fences a surviving arm on same-boot restart, and runs AP `down` to recover the journal. BCA monitoring can accept and hold a dial during that recovery. It waits up to 60 s for the oldest BDS process running the specified private XML. It records PID and proc stat start ticks before launching AP `up`.
2. On the HMI bus the daemon accepts service 16 signals from BCA's unique owner and queries at registration and every 5 s while idle. A connected status (3) opens the numeric Unix98 slave in raw nonblocking mode. Repeated status reports for the live PTY keep the same attempt. A hangup or matching disconnect (6) retires the link. A later query may report a new link on exactly the same path.
3. A cold phone waits silently. The daemon waits for the AP readiness marker and the shim's `ready=1`, then verifies live AP facts and writes one FIFO command, `arm bca:<btDeviceId> 192.168.53.1 5288`. It allows 8 s for the arm reply. It requires the same process generation, the next command sequence, `arm-ok`, an armed listener for the expected serial and an unchanged end counter. It rechecks the live BSSID, IP, frequency, marker, shim and BDS identity before writing StartRequest.
4. Gearhead 17.9 arms a 12 s timer at RFCOMM connect and cancels it on dispatch of a **complete known frame**. If admission is blocked, the daemon writes one empty WifiPingResponse (`00 00 00 09`) on that dial. It checks at the first event-loop pass for an unavailable AP, a reported admission block, wired ownership or stopped offers. An unresolved arm gets a hold at 1 s from BCA observation, subject to the synchronous live check already in progress (2.5 s command budget). A prompt admission can send StartRequest directly. A query may already have cost 5 s before the daemon saw the dial. The 1 s target leaves roughly 6 s for scheduling and relay on that path, roughly 11 s on the signal path. PTY flow control, BDS observation lag and radio delivery can consume the margin. The phone's dispatch time requires a handset trace.
5. During ordinary readiness waits the daemon services the same PTY. A complete hold disarms the first-frame deadline and starts no handshake or breaker timer. On admission, supplying the verified AP to WPP completes the pending first offer exactly once. A wired session makes this dial ineligible even after the cable session ends. A boot stop releases the AP and leaves BCA monitoring up to hold any further dials. A user-ended wireless session leaves the existing PTY quiet. A fresh RFCOMM dial, including one reusing the same PTY name, gets its own decision.
6. Only a completely written StartRequest reaches OFFERED. Silence after that request, a negative phone status, a PTY drop after phone data or a pre-active receiver failure can count. A peer that merely probes and closes is exempt. Three consecutive offered failures suspend offers for the boot. Local readiness failures never increment that counter. Lapse summaries include suppressed attempts and are limited to one per 30 s. An observed failed pin, including an arm refusal with that reason, latches offers off immediately. Receiver `active` clears the failure count. A pre-active attempt is limited to 60 s from the complete StartRequest write.
7. `starting` means the phone's TCP connection was accepted. `active` means receiver CONNECTED, after TLS and discovery. A receiver end retires the offer. While RFCOMM remains connected the daemon drains the PTY, including during ordinary shim cleanup, and stays silent. A wired exit or cleanup confirmation supplies no new user intent. The daemon leaves `wpp_hu_restart_offer()` unused because it has no CMU user-action input. Each new RFCOMM connection gets a fresh handshake when admission succeeds.

The adapter assumes one FIFO writer, an atomic state-file rename, a per-process opaque `gen`, and a stable `bca:<id>` within the connection. It requires the named fields, accepts extra keys and reordered fields, and retires stale ownership on a generation change. `ready` is the sole admission predicate. Other fields explain waits, including `cleanup=unconfirmed`. An acknowledged `end` may leave both a TCP listener and outstanding receiver cleanup. A later arm still needs `ready=1`. [Shim control contract](../shim/CONTROL.md)

## Guard behavior and timers

The AP shell holds its session lock and waits for the daemon executable in `--ap-guard` mode. The guard keeps its service-bus connection, sends hostapd a STATUS datagram, checks the DHCP socket inode and interface addresses, and compares a 64 KiB-capped filter-table snapshot with counters masked. The shell checks the exact firewall rules at startup and at each live admission check. The guard logs changes in `num_sta[0]` as `ap stations=N`.

- Idle AP samples are 16 s apart. A volatile `session` file exists from first write through receiver or attempt end. An inotify event lets the guard switch immediately to 4 s sampling during this interval, or wake for a stop request. Steady supervision forks no children.
- A definite ownership, mode, radio, address, DHCP or filter mismatch releases immediately. The ninth consecutive unknown NMS sample or third consecutive unknown sample for an individual radio, DHCP, address or filter check releases. A valid sample resets that check's streak. A fresh datagram return address after a missed reply prevents stale answers from satisfying the next sample. Startup also requires positive AP facts.
- If the guard releases during projection, the shell restores the private AP resources. The daemon ends its own wireless arm, records session metrics and continues servicing RFCOMM. A new phone dial can start the AP worker through its normal stock ownership checks. After a recovery launch, further launches require a new dial at least 60 s later. This avoids repeatedly claiming a radio in use by NMS.
- In a quiet daemon the 5 s timer checks BDS identity, worker health and the shim watch. The 5 s idle BCA query recovers missing signals. A verified service-16 signal sets the boot's persistent `signal_seen` bit and logs `bca_signal_seen` once. `finish signals=N` counts signals in this daemon process, and `signal_seen` includes earlier processes this boot. Compare those fields with query-confirmed dials before changing the polling interval.
- Shim renames, BCA traffic, PTY I/O and worker diagnostics wake the coordinator directly. While waiting for admission, or negotiating without a usable directory watch, it polls at 180 ms. The remaining timeouts cover the phone's first frame, WPP silence, arm acknowledgement and pre-active interval. HMI connection retries begin after 1 s then use 5 s, with twelve attempts. The AP startup, live status and down commands have budgets of 180 s, 2.5 s and 24 s respectively. [AP supervisor](../ap/README.md)

If a previously used shim generation disappears or its FIFO loses its reader, the daemon releases the AP and exits. Its five-second health check also covers a regular state file left behind by BLM exit. An ordinary receiver session end leaves the AP available for a new dial.

**First parked trial.** Unplug the USB wireless dongle. Mixed operation with a USB wireless dongle is unsupported for this trial. The phone admits one wireless setup manager at a time. A Mazda hold acquired first can starve the dongle for the rest of that boot when native wireless is unhealthy. At the next boot the launcher must honor `bt-fail` or the disabled configuration and omit the service advertisement.


## Persistent files

The effective daemon UID owns a mode-0700 directory. The umask is 077. Atomic writes fsync the file, rename it and fsync the directory under an exclusive lock.

| File | Interpretation |
| --- | --- |
| `credentials` | SSID and 32-character hexadecimal WPA2 key on two lines, mode 0600. First use generates independent random SSID suffix and key. Invalid or unreadable credentials suspend startup and log `credentials-unavailable`. Preserve the file for recovery. Restore a known-good copy or explicitly reprovision the phone and car together. |
| `state` | Boot UUID, failure count, stopped flag, BDS PID, BDS start ticks, last reason and signal-seen bit. Earlier six-field records remain readable. A new boot starts a new record. An unparsable, oversized or truncated record is renamed to `state.bad`, replacing the previous quarantine, and logged before starting fresh. Other I/O failures stop startup. |
| `bt-fail` | Persistent first-incident latch. One ASCII line, e.g. `reason=bds-restarted boot=550e8400-e29b-41d4-a716-446655440000 count=1`. Count is the first observed configured-BDS identity loss since explicit recovery. Later starts preserve that incident. An unreadable identity, changed arguments, process loss or PID reuse trips the latch. |
| `daemon.log`, `daemon.log.1` | Current and previous logs, 32 KiB each. Both use monotonic millisecond timestamps. Per-attempt WPP events are bounded to 32 plus a terminal negative status. Credentials and WPP payloads are excluded. |

**Launcher/installer handoff.** Before every BDS launch, check for `$WAA_STATE/bt-fail`. Any entry at that name, or inability to inspect the private directory, requires the stock BDS arguments. Omit the private `-configFilePath` even after ignition or a board reset. Preserve the marker across upgrades. Archive it before an explicit operator recovery. The daemon also suspends offers when the marker exists. Only the launcher can suppress the advertised SDP service. This follows the IMU channel's persistent fallback precedent. [Phone IMU validation, section 4](../../aa-dr/validation/PHONE_IMU_CHANNEL_2026-10-14.md)

## Reading a parked trial

Export both daemon logs and `state`. Run comparable wired and wireless intervals in the same parked trial, with the same phone, media, display and duration. Start the daemon before both intervals and complete both before shutdown. The wired baseline uses the shim's `wired_busy` edges and includes wired setup. Wireless starts at observed receiver CONNECTED. The AP may still be beaconing during the wired interval. This comparison measures the incremental session workload with the daemon installed. A stock, AP-off wired baseline requires a separate run.

- On each `rfcomm` row, `source=signal|query` identifies detection and `redial_interval_ms` measures the interval between BCA observations (−1 for the first). `hold_write_ms` timestamps the fourth hold byte at the PTY. `since_seen_ms` measures local delay. At disconnection, `held_link_ms` measures elapsed time since that write, including any ensuing session. `offer_after_hold_ms` measures hold-to-StartRequest. `first_frame_ms` measures observation to the first completed frame, and `pty_write_ms` always timestamps the completed StartRequest. A cold held link can stay open for multiple phone timer windows with zero new dials. Correlate handset dispatch and re-dial logs to distinguish relay delay from local delay.
- Follow `rfcomm`, `ap_ready`, `arm_pending`, `pty_write_ms`, WPP phone status and `ap stations=N`. A station change is sampled association evidence. DHCP server readiness proves the server was available. A successful TCP accept gives stronger evidence about the phone's IP path. A short association can fall between samples.
- `starting_to_active_ms` measures the interval between observing TCP acceptance and CONNECTED. A value of −1 means the intermediate state was missed. `shim_ended` records the receiver's reason and detail. A screen-visible projection requires separate confirmation.
- The `resources` rows at active and end show 1/5/15-minute load averages, `MemFree + Buffers + Cached` in KiB, and clock ticks per second. A question mark or −1 denotes an unavailable reading. Compare memory headroom and the change across matched sessions.
- Each `cpu` row contains deltas in Linux order, user, nice, system, idle, iowait, irq, softirq, steal. Use `cpu=cpu` for all CPUs or the numbered rows for individual cores. Busy share is `100 × (sum − idle − iowait) / sum` for a nonzero sum. Compare softirq and system shares as well as total busy share. The CMU's two cores fit the four-core detailed output cap.
- `task` rows match PID, start time and comm at both boundaries. CPU use in percent of one core is `100 × (utime + stime) / (hz × elapsed_ms / 1000)`. Compare aap_service, hostapd, the daemon and identifiable wl12xx, sdio and ksoftirqd threads. Short-lived tasks and work under anonymous kernel worker names cannot be attributed this way. Up to 32 matching tasks are sampled per boundary, with no child process or periodic sampler.

## Integration values and parked-trial assumptions

| Setting | Default | Meaning |
| --- | --- | --- |
| `WAA_STATE` | `/data_persist/waa` | Persistent private directory |
| `WAA_BDS_XML` | `/data_persist/waa/BdsConfiguration.xml` | Exact path passed to BDS by the future launcher |
| `WAA_DIR` | `/tmp/waa` | Shim's private directory containing `ctl` and `state` |
| `WAA_AP` | `/data_persist/waa/ap/ap.sh` | Foreground AP helper, with `lib.sh` alongside |
| `WAA_AP_IP` | `192.168.53.1` | Expected /24 gateway (host .1). The joined gate selects loopback for its isolated radio commands. |
| `WAA_AP_RUN` | `/var/run/waa-ap` | Shared volatile journal and ready marker |
| `WAA_HMI_BUS` | `unix:path=/tmp/dbus_hmi_socket` | BCA connection |
| `WAA_PROC` | `/proc` | BDS identity and resource samples |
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
