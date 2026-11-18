# CMU wireless Android Auto AP

Run as root on stock NA 74.00.324A with the normal, non-wireless-CarPlay network stack. Keep `ap.sh` and `lib.sh` together. The input file has two lines, the broadcast SSID and an 8–63 byte printable ASCII passphrase. Give the file mode 0600. The receiver must listen on the requested TCP port at the AP address or the IPv4 wildcard address.

```sh
./ap.sh up 6 5288 < /path/to/private/credentials > /var/run/waa-ap-worker.log 2>&1 &
./ap.sh status
./ap.sh down
```

`up` is the foreground supervisor. Launch it once in the background before Bluetooth negotiation. It waits up to 60 s for stock startup markers, checks that NMS reports wlan0 disabled, and admits only an up, unaddressed, managed interface with a free subnet. It leaves an existing station, hotspot, DHCP daemon or WCP firewall to its owner. A repeat request for the same running configuration reports its current status. A different configuration requires `down` first.

`status` exits zero when ready. Use its `bssid`, `ip` and `frequency_mhz` for the phone, and the same receiver port supplied to `up`. Readiness includes hostapd ENABLED, the requested operating channel, the assigned IPv4 address, an owned DHCP UDP socket and both required firewall accepts. The default private subnet is 192.168.53.0/24. The shell and daemon share `WAA_AP_IP` for the .1 gateway of a /24. The journal records the address used for cleanup, with 192.168.53.1 assumed for older two-field records. The phone gets a lease in .100–.105. The DHCP configuration supplies a netmask and lease time. Channels 1, 6 and 11 are supported.

The worker releases its resources on stop, signal, loss of readiness, or a BLM owner change. `down` also recovers an interrupted worker from its private journal. It preserves pre-existing firewall rules. If cleanup fails, resolve the logged cause and retry `down`. The worker reports child exit codes and the observed beacon, address, channel and DHCP facts on readiness failure. It captures available child output in `/var/run/waa-ap/{hostapd,dhcp}.log`. Stock hostapd can exit on a configuration error with an empty output file. Keep the worker outside the service manager's dependency and watchdog paths.

`tests/run.sh` runs unprivileged lifecycle and rule tests, then repeats shell/configuration tests with the stock ARM BusyBox. Missing private firmware or emulation tools give exit 77. Test overrides are `WAA_STOCK`, `QEMU_ARM` and `WAA_PROOT`. The host tests model NMS, hostapd and the packet filter. A real radio and phone are required for over-the-air validation.

Live status checks the supervisor PID and start time from the atomic readiness record without taking its session lock. A confirmed NMS owner or mode change releases the AP. During steady operation a transient missing reply gets a grace period. Admission still requires a positive idle reply. The standalone supervisor allows 60 readiness attempts and sleeps 12 s between steady-state checks. In daemon mode the same shell keeps its lock and cleanup trap while a persistent native guard performs the steady-state checks. The daemon still requests full live status before advertising an endpoint. [Daemon lifecycle and guard checks](../daemon/README.md)
