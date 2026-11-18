# Wireless AA session daemon

`waa-daemon` is the root, foreground session coordinator for NA 74.00.324A. It runs one poll loop with no threads. Launch it as an independent background job. Stock boot, BDS, NMS and jciAAPA must have no dependency on its readiness or exit status. Use a single launcher with no automatic respawn on exit.

The service declaration belongs in the private XML supplied to BDS with `-configFilePath`. The installer can obtain the ID, name and UUID from [service.h](service.h). The daemon only observes BDS. Service 15 remains available for the IMU collector. Installer and service advertisement are separate deliverables.

## State machine

| State | Action and exit condition |
| --- | --- |
| Startup | Lock the private state directory. Load the boot-scoped breaker. On same-boot restart, fence an outstanding wireless arm with FIFO `end` and wait for the acknowledgement when shim state is available. Run AP `down` to release an earlier worker or recover its journal. A tripped breaker exits after cleanup. |
| Waiting for BDS | Look for the oldest `bds` whose argument following `-configFilePath` matches the configured private XML. Wait at most 60 s. Persist its PID and proc stat field 22 before launching AP `up` asynchronously. From then on, loss of that identity, including PID reuse, quiesces for the boot. An unreadable tracked identity fails closed. |
| Idle | Subscribe on the HMI bus. Authenticate the signal sender against the unique owner of `com.jci.bca`, track ownership changes, and query service 16 at registration and every 5 s while idle to recover a missed signal. A connected status (3) opens only a numeric Unix98 slave under `/dev/pts`, owned by the daemon UID. Set raw, nonblocking mode. Repeated snapshots of the same connection do not re-arm it. |
| Waiting for AP | Hold the PTY silent until the readiness marker exists. Run live AP `status` to verify the pinned BSSID, IP, channel, DHCP, firewall and idle NMS ownership. A short connect and hangup without phone data is logged as a probe. |
| Waiting for receiver | Read the shim state. A previous teardown can finish within the current first-frame budget. Refuse a wired session, failed/pending pin, absent shim or otherwise busy receiver. Write one atomic `arm bca:<btDeviceId> 192.168.53.1 5288` command. Allow up to 5 s for its acknowledgement. |
| Offering WPP | Require the next command sequence, `arm-ok`, `state=armed`, the expected serial, and the same end counter. Recheck live AP facts, shim ownership and BDS identity before queuing the legacy StartRequest. The nonblocking WPP pump owns framing and backpressure. Log the time to first drained output and the phone's WPP status messages. |
| Receiver session | `starting` is evidence of TCP accept. `active` confirms receiver CONNECTED and clears the consecutive failure count. Keep the PTY available for WPP. jciAAPA and aap_service handle projection traffic. Limit the pre-active wait to 60 s from observing RFCOMM. |
| Release | A receiver end records reason and detail and closes the PTY. A PTY loss, AP loss, HMI owner change or SIGTERM ends an owned or pending wireless arm. After an ordinary session the AP stays available and the next phone dial starts a fresh handshake. Shutdown, AP loss and a boot breaker release the AP. |

The first-frame deadline uses monotonic time. A signal gives the daemon 11 s from observing the connect, leaving 1 s of the phone's 12 s for delivery. A query snapshot reserves the additional 5 s polling interval. When time expires the daemon closes the link without sending an endpoint or credentials. BCA supplies no RFCOMM timestamp. A connection that predates daemon startup can already be out of budget. Only a timed phone-side trial can measure the complete interval.

HMI socket failures have twelve attempts, initially 1 s apart and then 5 s apart. SASL gets 2 s, Hello and synchronous D-Bus methods get 500 ms each. Between events the daemon sleeps on D-Bus, the PTY and the AP diagnostic pipe. It checks the tracked BDS identity every 2 s. While negotiating or projecting it samples the shim state at 180 ms intervals. A negative phone status, silence following StartRequest, bad framing, or a receiver refusal ends that attempt. Three consecutive failed attempts quiesce for the boot, including repeated wired refusals. Probes and an orderly end after ACTIVE do not count as failures.

## AP ownership and process cost

The same executable supplies a long-lived `--ap-guard` mode to the existing AP worker. The AP shell waits for the guard so its cleanup trap and session lock survive guard failure. The radio backend also owns its private hostapd and DHCP processes. The session coordinator never signals a stock PID.

During steady state the guard forks no processes. Each 4 s sample uses the existing service-bus connection for BLM mode and owner, a hostapd control datagram for beacon state, the original DHCP process's proc fd directory and UDP socket inode, interface address/netmask ioctls and a read-only legacy IPv4 filter-table snapshot. The shell checks the exact two rules when entering supervision and on session admission. The guard ignores packet counters and releases the AP on any subsequent filter-table edit. The snapshot cap is 64 KiB. A definite NMS takeover releases immediately. The guard tolerates eight consecutive unknown NMS samples and releases on the ninth, at least 32 s after the first. The standalone supervisor tolerates two. Other missing radio facts or unsupported tables cause release. The standalone shell fallback checks every 12 s. Radio readiness allows 60 attempts with a 1 s sleep between attempts.

The AP startup deadline is 180 s, a live status invocation has 2.5 s, and a down invocation has 24 s. The daemon uses private child process groups for timeout cleanup and a bounded second down attempt after terminating a stuck worker. Radio and firewall commands also run under the stock BusyBox timeout. The AP journal remains available when rollback cannot finish. Keep the runtime journal on volatile storage. [AP helper](../ap/README.md)

## Storage and diagnostics

The daemon expects trusted absolute paths and a private directory owned by its effective UID, mode 0700. The on-car UID is 0. Its umask is 077. Credentials and breaker state are written by fsync, rename and directory fsync under the daemon's exclusive lock.

| File | Contents |
| --- | --- |
| `credentials` | Two lines, SSID and WPA2 key. On first use, 20 bytes from `/dev/urandom` supply the SSID suffix and a separate 128-bit, 32-character hex passphrase. This file survives boot changes. |
| `state` | One line containing boot UUID, consecutive failure count, stopped flag, BDS PID, BDS start ticks and the last recorded reason. A new kernel boot UUID resets the breaker. |
| `daemon.log`, `daemon.log.1` | Current and previous log, 32 KiB each. Each line starts with monotonic milliseconds, then an event and its fields. AP worker diagnostics carry the `ap` prefix. |

Export both daemon logs and `state` for a parked trial. Look for `bca_ready`, `rfcomm source=signal|query`, `ap_ready`, `arm_pending`, `shim=armed`, `first_frame_ms`, and `wpp=PHONE_STATUS type=… value=…`. `tcp_accepted source=starting|active` comes from shim observations. A fast transition may reach active between samples. `shim_ended` includes the receiver detail, and `finish` gives the local reason, breaker count and number of suppressed WPP event rows. WPP logging is bounded to the first 32 events per session plus a terminal negative status. The daemon never logs the passphrase or serializes WPP payloads. The AP child diagnostics are local to the runtime AP directory.

## Integration values and parked-trial assumptions

| Setting | Default | Meaning |
| --- | --- | --- |
| `WAA_STATE` | `/data_persist/waa` | Persistent private directory |
| `WAA_BDS_XML` | `/data_persist/waa/BdsConfiguration.xml` | Exact path passed to BDS by the future launcher |
| `WAA_DIR` | `/tmp/waa` | Shim's private directory containing `ctl` and `state` |
| `WAA_AP` | `/data_persist/waa/ap/ap.sh` | Foreground AP helper, with `lib.sh` alongside |
| `WAA_AP_RUN` | `/var/run/waa-ap` | Shared volatile journal and ready marker |
| `WAA_HMI_BUS` | `unix:path=/tmp/dbus_hmi_socket` | BCA connection |
| `WAA_PROC` | `/proc` | BDS discovery and identity checks |

The adapter implements Track J's FIFO/state contract, including `teardown`, command sequence and end counters. It assumes a single wireless control writer. The reader accepts reordered fields and compares an optional opaque `gen` across arm, state and release. A different generation retires the old offer. An end acknowledgement establishes command processing and idle state. The receiver may retain its TCP listener and still report teardown in progress. Track J has announced an explicit cleanup-confidence indication. Its encoding is provisional until published in the contract. The admission predicate is in `shim_blocked()`. The test stub implements that contract and owns a real loopback listener. The receiver listener itself, service 16 XML installation, the owner's phone, the radio firmware and the CMU's legacy filter-table readback still need an integrated parked trial. The port, channel 6, private subnet, boot paths and breaker threshold are integration choices. The stability of the BCA device ID across pairings/boots, the RFCOMM observation lag, and idle CPU cost on the CMU remain unmeasured. [Shim contract in the integration tree](../shim/CONTROL.md)

## Build and test

From the repository root:

```sh
make -C waa daemon
make -C waa test
waa/ap/tests/run.sh
waa/tests/daemon/run_arm.sh
```

Build outputs are `waa/build/waa-daemon` and `waa/build/arm/waa-daemon`. Host compilation uses libdbus development headers and the system libdbus runtime. The Makefile also recognizes this project's extracted Ubuntu development-header cache. Override `DBUS_CFLAGS` and `DBUS_LIBS` for another layout. The ARM runner uses the m3 sysroot, Cortex-A9 softfp, QEMU and stock rootfs; it checks the glibc symbol floor and returns 77 for missing private inputs. Its executable is the production daemon. The bus, phone, AP commands, privileged kernel calls and receiver control peer stay in the host fixture.
