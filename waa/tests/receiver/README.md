# Stock Android Auto receiver TCP gate

Run `waa/tests/receiver/run.sh` on a Linux development host. It starts the pinned NA 74.00.324A service at its own entry point and a separate ARM client linked to the pinned AAP interface. The phone peer connects to loopback. Exit 0 means all five cases, the stream-mode cases and the media cases passed, 77 means a required input or tool is absent, and other nonzero exits are failures.

| Case | Assertion |
|---|---|
| Stock XML and credentials | TCP-ready callback 0x303, type-2 start, VersionRequest 1.5, TLS ClientHello |
| Stock CA, fixture identities | The receiver rejects the test phone chain at AAP authentication |
| Fixture CA, stock subscriptions | Verified TLS, encrypted discovery, Bluetooth on 9, WifiProjection absent. After the peer closes, explicit stop enables a second Wi-Fi start and VersionRequest |
| Fixture CA, navigation subscribed | Discovery adds navigation and WifiProjection on 8 and 14. After stop, a type-1 start reaches stock AOA enumeration on an empty USB bus |
| Expired fixture phone | The receiver rejects the phone certificate at the supplied verification time. The CA and receiver certificates are still current |

The runner locates the private rootfs, qemu-arm, PRoot and ARM toolchain relative to the main Git checkout. Set `WAA_STOCK`, `QEMU_ARM`, `WAA_PROOT` or `CROSS_COMPILE` to override their locations. Python 3 and its `cryptography` package are required. To retain the two raw ServiceDiscoveryResponse protobufs and both process logs per case, pass `--output /path/to/new-directory`. The default uses temporary storage.

The host supplies two private SysV queues, empty audio-player handles, an empty USB bus and the service's `disable_hm` option. The service and library exchange real IPC messages. All TLS cases that present a test phone certificate require the generated receiver identity at the peer. The fixture supplies keys through a temporary XML and runs the OEM verifier. Keys last for one run. A physical phone, CMU media output and a wired projection session remain hardware tests.

[ARM client and ABI](client.c) · [Peer and framing](peer.py) · [Gate assertions](gate.py) · [Firmware fingerprints](stock.sha256)

Stream mode ([stream.py](stream.py)): for the stock UCP attribute file and oem-aa-mod 0.10.0's (`WAA_OEM_XML`), the file as it is (stock) and the installer's derivation (aac, `waa/tests/stream_derive.py` runs `aa-dr/packaging/common.sh waa_derive`) go through TLS and discovery. Asserted: no XML error; video FPS_60 in both; PCM media only (stock) or PCM and AAC_LC 48 kHz/16/2 (aac); every stock service byte-identical in aac (the AAC sink is the only addition); the derived file differs from the live one in its header line and the media type line only.

Media cases ([media.py](media.py), AAC first): the stock `aap_service` with the product AAC adapter (`waa/aacfix`, built by its Makefile) first in its preload and the REAL media player (`host_stubs.c` built with `-DWAA_REAL_PLAYER`: only the player's D-Bus link to the audio manager is replaced; the audio manager's `AudioActive` follows each play request 150 ms later). The client hands over the installer's derived attribute file at its car path (`client.c` mode `derived`, which also answers the receiver's audio setup as jciAAPA's RaceAap::AudioSetup does). GStreamer's plugin registry is built once before (`gst-inspect-0.10`). Asserted for a fake phone that picks the first media sink listed, the PCM sink, or the AAC sink: discovery lists AAC_LC on channel 4 before PCM on 15 (both MEDIA 48 kHz/16/2), guidance PCM 16 kHz mono on 5; the receiver logs the phone's codec (`Setup callback ... CodecType=2|1`); the tone comes out of the real player; the adapter's state says `offer=aac first=aac armed=1` with the AAC player started (`wrapped` all units) or the PCM player started through the slot repair (`slot_moved=1`); chswap's state says `aac-first`. `--media-only` runs these alone (development; the gate is the whole set).
