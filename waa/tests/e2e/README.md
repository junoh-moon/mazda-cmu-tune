# Joined wireless Android Auto gate

A single Python phone dials service 16 and reads WPP on a PTY. It validates the credentials against the hostapd configuration and connects a real TCP socket to the **IP and port decoded from StartRequest**. The run checks both the receiver's own 0x303 and the BLM's Wi-Fi transport at the IPC boundary. It continues past receiver CONNECTED through encrypted video setup, in-session pairing, and the BLM's activation notification.

```sh
export MX5DR_ARM_BUILD=/path/to/aa-dr/arm-build
waa/tests/e2e/run.sh --output /tmp/waa-evidence
waa/tests/e2e/run.sh --negative-controls --output /tmp/waa-controls
waa/tests/e2e/run.sh --scenarios E3 E4
```

Exit 0 means every selected case passed. Exit 77 identifies a missing private input or tool. Fingerprint mismatches and assertion failures return nonzero. The runner uses Track J's four stock fingerprints and a fresh product build directory for every invocation. It locates the stock rootfs, toolchain, qemu-arm, PRoot and libpatch using the main checkout's location. Overrides are `WAA_STOCK`, `CROSS_COMPILE`, `QEMU_ARM`, `WAA_PROOT` and `WAA_LIBPATCH`. The host needs libdbus headers, dbus-daemon, dbus-send, Python cryptography, and system Python with dbus and PyGObject. Each joined run leases a distinct loopback /24 for its lifetime. The kernel allocates both private D-Bus ports. A busy receiver endpoint exits 77 and prints the socket table with its visible process owners.

The joined gate uses the [BLM verifier teardown](../blm/README.md). A passing
run also requires a clean shared stock root after PRoot exits.

Each case has a fresh filesystem view, queues, PKI and buses. E2 deliberately runs two sessions in one view. A 115 s scenario alarm bounds protocol waits. Cleanup stops the daemon while its peers are still available, reaps children, closes PTYs and sockets, joins phone readers and releases queues. `--output` retains the stock BLM and receiver transcripts and the concatenated rotating daemon logs for each case. Fixture identities and radio credentials live in the temporary run directory.

## Components

| Component | What executes |
| --- | --- |
| Session coordinator and AP guard | Product ARM `waa-daemon` under qemu-user with stock libdbus. The daemon chooses its guard through `/proc/self/exe`. The shell invocation adds the QEMU interpreter and the test radio kernel adapter. |
| AP supervision | Product `ap.sh` and `lib.sh` execute under the host shell. Credential generation, preflight, journal, live status, guard, firewall checks and recovery use the normal paths. The gate assigns its own 127.x.y.1 gateway through `WAA_AP_IP`. |
| Mazda receiver | Fingerprinted jciAAPA BLM, libaap_interface and aap_service run under qemu-arm/PRoot. The product shim builds from the tracked Makefile in a fresh output directory and is preloaded in product order with aa-dr and libpatch. The daemon is the sole FIFO command writer while it runs. |
| RFCOMM and BDS | Collector fixture `fake_bca.c` supplies a real PTY path through service 16 on a private HMI D-Bus. A temporary proc tree supplies the configured BDS command line and PID start ticks. Host proc supplies the aggregate resource counters. |
| WLAN, packet filter and DHCP | The AP test command set models wlan0, hostapd, udhcpd and iptables. Hostapd STATUS uses a Unix datagram. The native guard's kernel adapter supplies interface ioctls, a filter table and DHCP socket data. A loopback TCP connection stands in for radio association and the lease. |
| NMS | A Python BLM NMS peer owns its name on a separate private service D-Bus. Both the shell's dbus-send and the native guard call it. |
| Mazda peer services | Track J's blm_host invokes the real BLM service lifecycle. Its service-manager, devmgr, CDRP, settings, time, location, update, USB and audio peers supply the stock service boundaries. The factory-shaped store and empty USB bus come from the same fixture. The BLM's own logs and the forwarded SysV messages supply independent observations. [Peer inventory](../blm/README.md) |
| Receiver environment | The receiver gate provides private SysV queues, the audio hardware stand-in and fixture CA, receiver and phone identities. Actual AAP version exchange, TLS, authentication and discovery cross the TCP connection. |
| Phone and pairing | One actor combines `fake_phone.AppPhone` with the receiver peer codec and Track J's channel/video/BT implementation. Its independent RFCOMM reader closes and re-dials after 12 s without a complete known frame. A BCA stand-in sends `BTPairingResult(true)` after the real BLM asks for it. |

## Assertions

| Case | Evidence |
| --- | --- |
| E1 | Before the first dial the shim has answered `listen-ok` and the BLM tap has counted exactly one receiver update for the advertised endpoint. Matching real `arm-ok` precedes the offer. The wire endpoint and hostapd credentials match. The stock receiver logs 0x303, IPC carries transport 2 and serial WAA-BCA7, TLS authenticates both fixture identities, discovery and video complete, and pairing reaches `ActivateAapSession`. The daemon records `starting_to_active_ms` and a resource sample. |
| E2 | After an authenticated TCP drop, the daemon records `disconnected` and resource end, cleanup is confirmed and the retained PTY stays quiet. A fresh dial reaches a second activation in the same shim generation. The IPC tap sees the only listener update before the first dial, and its count stays at one on both arms. For each connection the receiver logs 0x303 and the phone receives VersionRequest. |
| E2-aac | The real `libwaa-aacfix.so` from `MX5DR_ARM_BUILD/waa` is first in aap_service's `LD_PRELOAD`: the fake phone's discovery lists ONE media sink (AAC-LC) and `/tmp/waa-aac/chswap` says `aac-only`. The marker of this build keeps the daemon's re-run off. A strike from another boot is on disk; the healthy v3 line (`gen=30 sess=1 advert=aac path=own own_units=142 own_pcm=573440 resc_ok=140 own_rebuild=0 stop_ms_max=612 dev_nz=140 own_nz=142 switch=0 switch_why=- verdict=-`) is published after discovery; the daemon's `stream` row says `media=aac aac_frames=142`, clears the strike and writes `stream-aac`/`stream-aac2` with every v3 key in both the minute and end paths (the minute path is covered by the host stream fixture), and mode stays `aac` across two sessions. The fixture publishes the producer pid and injects the same value as `WAA_AAP_PID`. This harness uses the no-media host stub, so it proves the advert patch and the daemon's judgement of the real line, NOT that audio flowed; the receiver gate with the real player proves `path=own` and the decoded tone. |
| E2-aac-noout | The aacfix fault build `OWN_CHAIN="aacparse ! beepdec ! audioresample ! identity drop-probability=1.0"` rebuilds the pipeline once, then fails before any PCM: its state is published as `path=own own_rebuild=1 verdict=aac-dead verdict_why=own-noout win_units=235 win_out=0 switch=0 switch_why=-`. Within 2 s a `stream_verdict why=own-noout strike=1 at=12345 session=wireless` row names the reason, no `shim_ended` follows and mode STAYS `aac`; `stream-aac2` carries `own_rebuild=1`. In the second session a strike file from another boot makes the same verdict strike 2 and the mode `stock why=aac-dead`. This harness has no media player: the fault state comes from the aacfix/receiver gates with the stock library under qemu. |
| E2-aac-pcm | A wireless session with PCM sent into the AAC sink (`path=pcm rescued=71 resc_ok=71 own_units=0`) is published twice, once per session. One session leaves mode `aac`; the second writes `stock why=phone-pcm`. V3 has one playback path; a verdict (and, from the stock log, `no-media-setup`) is the only other way to lower the mode. |
| E2-aac-wired | A wired Android Auto session in a wireless-enabled aac start: the preload's real PCM state line (`gen=30 sess=1 path=pcm rescued=71 resc_ok=71`, no AAC unit) gets a `stream-aac ... session=wired` row, but does NOT lower the mode (a wired session is neither a connection miss nor a `phone-pcm` vote; that rule needs two wireless sessions). The rescue player's audio is proved by the receiver gate, not by this harness. |
| E2-aac-fail | The self-test marker says `fail why=error ms=860 build=<build>`: INSTALL writes `stock` and derives no AAC file, so the receiver parses the live file and the discovery response lists PCM only; and the daemon's start row is `stream_selftest fail why=error ms=860 build=<build>` with the mode file still `stock\nwhy=selftest-error\n`. No AAC sink is offered; this harness does not drive audio. |
| E3 | AP readiness and BLM startup are withheld at dial. Exactly one empty type 9 arrives. The same phone link survives its original 12 s deadline, then receives types 1 and 3 and reaches activation. |
| E4 | The devmgr peer injects USB AA during active wireless. The BLM clears wireless before storing the USB record. IPC carries transport 1, and the receiver enters its AOA device check on the empty USB bus. The daemon records `usb-aa-attach` and stays silent. A post-handoff ping and Track J's full L5 latency check must pass. |
| E5a | A disposable copy of libaap_interface with an appended byte causes a real pin mismatch. The daemon logs one stop decision and a completed hold, with zero StartRequest writes. |
| E5b | The phone receives credentials and keeps RFCOMM open without dialing TCP. The daemon logs the credentials event, no accept, then `tcp-timeout failures=1 stopped=0` after the 32 s socket budget following the phone’s successful ConnectStatus. |
| E5c | After activation, the BDS start ticks change. The daemon logs the BDS restart, persistent marker and quiesce. The gate also checks the marker and AP release directly. |
| E6-armed and E6 | Real ServiceTerm and session destruction while armed and while active. The test verifies the starting phase and the same generation's final `retired=1 ready=0 why=retired state=idle`, one additional end and `last_end=service-stop`. The daemon logs its release decision, ends the attempt with the breaker intact and exits successfully. Independently checked resources include AP children by PID and birth time, the address, firewall, session files, configs and the TCP endpoint. |

The E1 timing line uses a common host monotonic clock. `dial_to_start_write_ms` ends at the daemon's completed PTY write. `dial_to_observed_accept_ms` ends when the daemon observes the shim's `starting` state. `accept_bracket_ms` brackets actual receiver acceptance between the phone's connect invocation and receipt of the stock VersionRequest. These are qemu-on-host measurements. Phone dispatch latency, radio timing, CMU resource headroom and visible projection require a parked trial.

## Negative controls

The controls run the joined gate and require the specific corresponding failure. A crash, missing dependency or unrelated timeout fails the control run.

| Deliberate fault | Required rejection |
| --- | --- |
| The BCA stand-in injects a valid StartRequest on the PTY before announcing the dial, with the AP still gated | The phone sees a StartRequest without a matching armed receiver. |
| A disposable WPP build advertises the next port while the real listener uses 5288 | The phone rejects port 5289 before TCP connect. |
| A disposable daemon accounts the hold write without placing the four bytes on the PTY | The cold phone fails the complete-empty-hold assertion despite a successful-looking daemon log. |

The joined gate uses ordinary allocator settings. E6 reports the BLM's subsequent ServiceTerm outcome on its own line. A clean outcome requires the return marker and the host's exit marker. After HMI shutdown, the fixture records a repeated stock destroy of the same pointer. It reports an allocator abort for that pointer (or, before a repeated destroy returns, or at any later point if it never returns, for the stale object's inner pointer), a matching stock allocator stack, or an outstanding wait separately. The same fault occurred without the shim under emulation. These counts describe the fixture runs. In the timeout case, after the daemon exits, the test saves the BLM thread waits and issues one bounded `status` probe. It requires the same retired shim to advance `cmd_seq`. A pre-destroy stall, fault in the shim, unclassified crash, missed retirement, stuck control thread or residual AP resource fails the gate. Track J's default gate also exercises shutdown under allocator checking with and without the shim.

E10-hf-withdrawn checks the absence of a fallback, the negative Handsfree
reply after withdrawal, and the 15,000–15,600 ms timeout independently.
The offer still uses the shared host clock. Before TCP connect, the fixture
samples monotonic time at each coordinator poll return so the CONNECTED
decision and journal row share a timestamp. After the second positive
Handsfree poll, each expired coordinator wait advances time by its requested
duration. A paused coordinator therefore resumes at the same logical deadline.

E7-no-hf switches to that driven clock before TCP connect. From CONNECTED
to the activation-timeout finish, it requires 15,000–15,600 driven ms, both
Handsfree skip reasons and zero pairing-result calls.

E11-stock-stall (car profile, in the default set) reproduces,
deterministically, the two `STOCK-RACE ... receiver closed the projection
socket` gate failures of 2026-12-06 (E3, E7-late-hf). The test knob
`WAA_BT_STALL_MATCH` (blocktrace.h) holds the BLM worker for 25 s in the
session-start AddMatch for `Veh_V_ActlEng`, the outcome of the stock libdbus
1.6.4 reply race (the same stock code runs on the car). A wired session simply
continues after it. The daemon's activation cutoff, CONNECTED + 15 s, moves
once to CONNECTED + 30 s while the BLM's StartBtConnection has not been seen
(`activation_extend reason=no-btstart`), so the wireless session survives the
stall too; the case requires that: the stall pinned at 25 s (`WAA_BT_STALL_MS`
is overridden), one `activation_extend` row at the 15 s cutoff and the send
after it. E3 and E7-late-hf accept a send after 15 s only under the same rule
(a classified stock-race dump in that attempt, one `activation_extend` row,
the send before CONNECTED + 30 s). Evidence:
`private/research/wireless-aa-20261118/codex-20261126/e2e-dbus-race/REPORT.md`.
