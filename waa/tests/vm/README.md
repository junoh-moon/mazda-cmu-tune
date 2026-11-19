# waa system-VM tests (original CMU kernel + original Service Manager)

Runs the real NA 74.00.324A zImage (3.0.35) and the real stock rootfs on QEMU 7.2.22 `sabrelite`
(image `cmutune-qemu:7.2.22` from `vm/Dockerfile`, no sudo) under the ORIGINAL Service Manager with a
partial graph of the real services Android Auto needs. Private: every run writes OEM logs, keep them
under `private/research/wireless-aa-20261118/vm/runs/`.

```sh
STUBS="--stub jciVBS --stub system_mazda_my14 --stub jciBLMTIME --stub audio_control --stub jciNativegui \
       --stub jciMMUI --stub jciUpdateS --stub jciUpdatea --stub bds"     # why: private vm/REPORT.md, V1
# V1 probe: every service real, reset_board="no" (one run shows every failure without a reboot)
WAA_VM_FLAGS="--tcg multi" WAA_VM_APPEND="waa_end=1500 nohlt" \
  waa/tests/vm/run.sh <name> scenarios:probe 1300 --add jciCDRP --add jciLDS --probe
# V2: shim (+ vm_peers.so) from the sm.conf LD_PRELOAD; overlay = /etc/aap_system_attributes_UCP.xml with
# fixture identities valid since 2016 + /waa/pki/* + /waa/vm_peers.so (m3 gcc -shared -fPIC vm_peers.c)
WAA_VM_SHIM=<libwaa-jciaapa.so> WAA_VM_OVERLAY=<overlay dir> WAA_VM_FLAGS="--tcg multi" \
WAA_VM_APPEND="waa_end=2400 nohlt waa_date=$(date -u +%F_%T)" waa/tests/vm/run.sh <name> live:v2_full_cycles 1740 \
  --add jciCDRP --add jciLDS --probe $STUBS --preload /waa/libwaa-jciaapa.so:/waa/vm_peers.so
# V3 (needs /waa/ap/{ap.sh,lib.sh} and /waa/v3_guest.sh in the overlay):  ... scenarios:v3 1500 --add blm_nms_svc ...
# R2 kernel TCP vs AES-GCM cost: WAA_VM_FLAGS="--smp 1 --icount shift=0,sleep=off" WAA_VM_APPEND="nohlt waa_nosm=1" ... netcost:tcp_rx
```

Exit 77 = private input missing. Runtime: shell ~1 min, AA services RUNNING ~2 min, full session + 20 cycles ~15 min.
`<out>/cmd.txt` is executed in the guest (output `cmd.out`) whenever the driver idles.
One VM at a time: the container is capped at 1.5 CPUs / 2.3 GB, QEMU runs `nice 10`, the container
is `--rm` and named `waa-vm-*`.

| File | Role |
|---|---|
| `mkconf.py` | stock sm.conf → closure of `jciAAPA`+`aap_service` (+`--add`), original attributes; `--stub`, `--probe`, `--preload` |
| `build_initrd.sh` | in the container: stock rootfs (minus GUI/browser/maps/SXM/Gracenote dirs) + overlay → initramfs |
| `guest_init.sh` | diagnostic PID 1 (same preparation as `vm/guest_init.sh`), root shell on UART1, starts the original SM |
| `stub.sh` | stand-in for ONE hardware-bound service: creates its ready flag, stays alive, answers nothing |
| `vmrun.py` | in the container: QEMU + CMU machine id via GDB (imported from aa-dr `oem_system_emulation.py`), guest shell, phone bridge |
| `scenarios.py` / `live.py` | V1 probe / V2 idle, armed session, teardown ×20 |
| `netcost.py`, `v3_guest.sh` | R2 kernel TCP cost; V3 AP-helper firewall/refusal checks inside the VM |

## What is real, what is not

Real: kernel, every service binary/library/XML except the overrides below, SM (`/jci/sm/sm`, its
ping/start timeouts, retry and `reset_board` policy, watchdog feeding), D-Bus daemons, vim_app, the
shim loaded through the sm.conf `environ_var` exactly as the installer adds it.

Not real / substituted (each run lists its overlay with hashes in `overlay.sha256`):
- services named with `--stub` (hardware-bound only; listed in the report per run);
- `nohlt` kernel argument: QEMU 7.2's i.MX GPT model can miss a compare value already in the past and the
  guest then sleeps in WFI until the 32-bit counter wraps (aa-dr/validation/LDS_TIMER_*); `nohlt` keeps
  the idle loop polling. Without it the first run stopped after ~60 s;
- the phone link: the emulated ENET transmits but never receives with this kernel's FEC driver (RX
  counter stays 0, `tap0` sees the guest's ARP requests), so the fake phone in the container reaches the
  receiver through UART4: a guest `nc 10.0.2.15 <port>` bridges `/dev/ttymxc3` (BDS's port; BDS is
  stubbed) to a real TCP connection on the guest's own address. aap_service sees an ordinary TCP peer;
  "phone drops" = that nc is killed. The host end connects first: the receiver drops a socket that is
  silent for 5 s. Do not use `ttymxc4`: the real jciTds reads it;
- `reset_board="no"` on every kept service (`--probe`): with the original policy each stubbed-away
  hardware failure makes SM stop the watchdog and kill every process ~30 s later. The reset path is
  detected from its log lines instead (`guest-*.txt`, `== sm-ping-failures`);
- `vm_peers.so` (preloaded after the shim into jciAAPA only): USBMGR hub scheme 4 (the real jciUSBMGR
  answers scheme 0 without the CMU USB hub), UPDATEA version and BLMSYSTEM factory-reset count (those
  services are stubbed), copied from `../blm/peer_stubs.c`;
- `/etc/aap_system_attributes_UCP.xml` credential paths → per-run fixture CA/identities (the stock Google
  root rejects any test phone, as in `../receiver`), valid since 2016 because jciAAPA's cert time falls
  back to 2017-01-01 when jciTime has no time; guest clock set from `waa_date`;
- BCA's vehicle-BT-MAC call (`SetVehicleBtMacAddress`) is sent by the driver only if jciAAPA still waits
  for it (no Bluetooth chip), and the run log says so.

TCG timing is not i.MX6 timing; nothing here is vehicle validation.

## On/off boots (installer → OFF → arm → WIRELESS → SAVE LOGS → AFTER → uninstall)

One VM boot per command; the persistent state (rootfs changes + `/data_persist` + `/data`) is dumped by
PID 1 at shutdown and carried into the next boot, so the chain is the car's chain of reboots:

```sh
B=<dir with base.zip / wireless.zip from make_usb_zip.py --shell-only --default-mode BETA>
waa/tests/vm/onoff.sh b0-install install  $B/base.zip     factory              # base product: menu 1, menu 5
waa/tests/vm/onoff.sh b1-base    measure  $B/base.zip     b0-install           # reference boot
waa/tests/vm/onoff.sh w0-install install  $B/wireless.zip factory              # wireless bundle: menu 1, menu 5
waa/tests/vm/onoff.sh w1-off     arm      $B/wireless.zip w0-install           # OFF boot, then waa_arm.sh, menu 5
waa/tests/vm/onoff.sh w2-wl      wireless $B/wireless.zip w1-off               # WIRELESS boot, menu 3, menu 5
waa/tests/vm/onoff.sh w3-after   after    $B/wireless.zip w2-wl                # AFTER boot, menu 4, menu 5
waa/tests/vm/onoff.sh w4-final   final    $B/wireless.zip w3-after             # uninstalled boot
```
Outputs: `<WAA_ONOFF_OUT>/<name>/` (`ev-*.txt` evidence snapshots, `menu-*.txt`, `driver.log`,
`console.log`, `persist/`). Private: OEM logs.

| File | Role |
|---|---|
| `onoff_init.sh` | PID 1: restore persisted state, run the INSTALLED `/usr/bin/autostart` (VM edits in `/tmp/waa-vm/autostart.vm.diff`), dump state at reboot/poweroff |
| `vm_reduce.awk`, `vm_reduce.sh` | in the guest, right before the normal SM launch: reduce the selected sm.conf (stock, or the guard's trial IN PLACE) to the `/waa/sm.conf` graph; product edits in kept services pass through byte for byte |
| `mkstick.sh` | stick stand-in: ext2 on loop0 with a `/dev/sda1` node at `/tmp/mnt/sda1` (the form `trial` requires) |
| `evidence.sh` | read-only snapshot: memory, SM states, processes, jciAAPA preload/maps, bds argv, guard/daemon files (never the key) |
| `onoff.py`, `onoff.sh` | driver plans and the one-boot wrapper |

VM-only substitutions in these boots, beyond the list above: rootfs is an initramfs (rw; the car's
root is remounted rw by the installer), persistence is the PID 1 dump (every process KILLed at once, then sync — a
power-cut stand-in; TERM made the stock SM write reset reports into /data, see onoff_init.sh), the stick is ext2 not vfat, `start_normal_mode.sh` and
the JCI logger are not run, and SM gets the reduced graph (stubs and `reset_board="no"` as in V1/V2).
`bds` is real (its WL128x never answers).

Further plans: `armnew` (after a SAVE LOGS stop: plain `waa_arm.sh`, expected refusal, then `--new`) and
`stopsvc` (wireless boot; SM stops jciAAPA with `smctl -s -n jciAAPA` while the daemon runs; then SAVE LOGS).
`WAA_ONOFF_DIAG=1 onoff.sh ...` makes a DIAGNOSTIC boot (never evidence for the product as shipped):
`/waa/diag/vm_peers.so` is appended AFTER the product's jciAAPA preload list (V2's peer stand-ins, so
jciAAPA reaches the init path that activates the shim), and the autostart's launcher line runs a copy of
the installed `start_waa.sh` whose SM test also accepts the stock SM's process name `[SM]MainThread`
(diff in `/tmp/waa-vm/launcher.diag.diff`). Without that copy the installed launcher refuses
`wait_sm_0_bds_1` on every wireless boot (stock SM comm is `[SM]MainThread`; run onoff-20261119/runs/w2-wl).
`onoff_summary.py <run>:<tag> ...` prints the comparable rows (memory, start times, RSS, preload, argv).
