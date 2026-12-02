# Stock Android Auto receiver TCP gate

Run `waa/tests/receiver/run.sh` on a Linux development host. It starts the pinned NA 74.00.324A service at its own entry point and a separate ARM client linked to the pinned AAP interface. The phone peer connects to loopback. Exit 0 means all six cases, the stream-mode cases and the media cases passed, 77 means a required input or tool is absent, and other nonzero exits are failures.

| Case | Assertion |
|---|---|
| Stock XML and credentials | TCP-ready callback 0x303, type-2 start, VersionRequest 1.5, TLS ClientHello |
| Stock CA, fixture identities | The receiver rejects the test phone chain at AAP authentication |
| Fixture CA, stock subscriptions | Verified TLS, encrypted discovery, Bluetooth on 9, WifiProjection absent. After the peer closes, explicit stop enables a second Wi-Fi start and VersionRequest |
| Fixture CA, navigation subscribed | Discovery adds navigation and WifiProjection on 8 and 14. After stop, a type-1 start reaches stock AOA enumeration on an empty USB bus |
| Expired fixture phone | The receiver rejects the phone certificate at the supplied verification time. The CA and receiver certificates are still current |
| Video startup | A single SPS+PPS configuration reaches the platform player stand-in as one byte-exact push before the phone sends its first IDR. The IDR arrives in a separate byte-exact push. |

The runner locates the private rootfs, qemu-arm, PRoot and ARM toolchain relative to the main Git checkout. Set `WAA_STOCK`, `QEMU_ARM`, `WAA_PROOT` or `CROSS_COMPILE` to override their locations. Python 3 and its `cryptography` package are required. To retain the two raw ServiceDiscoveryResponse protobufs and both process logs per case, pass `--output /path/to/new-directory`. The default uses temporary storage.

The host supplies two private SysV queues, empty audio-player handles, an empty USB bus and the service's `disable_hm` option. The service and library exchange real IPC messages. All TLS cases that present a test phone certificate require the generated receiver identity at the peer. The fixture supplies keys through a temporary XML and runs the OEM verifier. Keys last for one run. A physical phone, CMU media output and a wired projection session remain hardware tests.

[ARM client and ABI](client.c) · [Peer and framing](peer.py) · [Gate assertions](gate.py) · [Firmware fingerprints](stock.sha256)

Stream mode ([stream.py](stream.py)) sends the live and installer-derived XMLs for factory and
oem-aa-mod 0.10.0 UCP through TLS and discovery. Both live files give FPS_60 and both derived files
give FPS_30. Raw services and decoded video fields must match, allowing only the FPS field and the
added AAC-LC media sink at 48 kHz, 16-bit stereo. This checks resolution, margins, density and the
existing audio configurations. Undoing the XML edits must recover the source bytes.

Media cases ([media.py](media.py)) run the same receiver with the real audio adapter and real
media player. The adapter's armed AAC-only offer has FPS_30. A same-process verdict can switch
later audio discovery to PCM-only while video still advertises FPS_30. A missing self-test marker
makes the adapter open the live file, so discovery has PCM and FPS_60. The test also checks the PCM
guidance config, audio rescue, tone output, and oem-aa-mod chaining. `--media-only` selects these
cases for development.

The fake phone paces AAC units on an absolute schedule: within a run of units, unit n is due
n × 21.333 ms after the run's first one, as a phone paced by its audio clock. A fixed wait after each
send ran about 12 % slow on an idle node (the send and the timer wake-up add about 3 ms per unit); the
media device then starved and the capture got 10–15 ms zero runs, so `stop-start` lost its 1.5 kHz
windows.

`three-then-gap` sends three AAC units, waits six seconds, then paces the remaining
units on that schedule. It requires at least 2.0 seconds of 1 kHz in the media-device
capture. Each complete 100 ms window earns 0.1 seconds when its left channel has
180–230 sign changes. Silence inside a window can lower that count.

On failure the gate prints the measured phone intervals. `gap_ms` spans sends three
and four. `post_ms` spans the first to last resumed send. The last two values are
the median and maximum interval between resumed sends. For each non-silent complete
capture window it prints the zero-based window index, number of nonzero samples
(of 4,800), sign changes, and sign changes after omitting zeros. The latter two
counts give the window frequency (`crossings × 5` Hz) and the frequency during
sound (`nonzero_crossings × 24000 / nonzero` Hz). This distinguishes interrupted
tone from a different frequency in windows counted as "other".
