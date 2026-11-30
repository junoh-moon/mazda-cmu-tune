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

The stop-start, pause-early, mute-x3, three-then-gap, first-start-5 and
gap-burst cases run twice. The functional drive requires matching nonzero
samples at the routed stereo device for each Start. It waits for the required
samples and the completed Stop before starting the next tone. The five-unit
priming Start may end silently. In mute-x3 the first contribution is proportional
to the units offered in that Start. The next Start of the same tone must supply
the remaining original quota, with at least 1,024 matching frames of its own. The encoded-silence case requires device writes
containing zero samples in both channels.

The physical drive retains the original Stop schedule, including the three
immediate Stops in mute-x3. It checks continuity in 100 ms device windows,
time to first routed sound (under 3 s from the first usable input), and time
to finish Stop (at most 1.5 s before the next Start). In three-then-gap, the
startup clock begins when sending resumes after the six-second gap. A phone
offer late by one AAC unit invalidates the timed drive when the named decoder
queue loses a net 1,024 frames while the phone holds the offer, or a sounding
device drains 1,024 silent frames beyond what its outstanding offers could
supply and the measured interval exceeds its wait and CPU allowance. Measure
from the return of the previous send through the return of the current send.
After a missed offer the phone resumes the original cadence. See the
[WAA test guide](../README.md) for shared and reserved worker verdicts.
With `--output`, each attempt has its own offer and receipt histories, signed
codec-frame events, Stop timing windows and binary device-write trace. A
device row contains monotonic, process CPU and pacer due times in microseconds,
then the accepted frame count and whether the write contains sound.

In mute-x3 the functional drive sends six more units after the tone quota.
It holds one tagged device write until the real stock PCM Stop enters, then
checks the exact queued bytes in the ALSA capture. In the physical drive
each decoded buffer carries a sequence number on the right channel. The
last decoded tag at each rescue Stop must reach the device. Within each
continuous passage the left channel may have at most 4,800 consecutive
silent frames between sounding samples (100 ms at 48 kHz). The scorer splits
the capture at deliberately scheduled phone pauses.
