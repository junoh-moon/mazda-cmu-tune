# Stock Android Auto receiver TCP gate

Run `waa/tests/receiver/run.sh` on a Linux development host. It starts the pinned NA 74.00.324A service at its own entry point and a separate ARM client linked to the pinned AAP interface. The phone peer connects to loopback. Exit 0 means all five cases passed, 77 means a required input or tool is absent, and other nonzero exits are failures.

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
