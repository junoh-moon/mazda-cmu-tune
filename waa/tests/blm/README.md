# jciAAPA wireless shim gate

```
MX5DR_ARM_BUILD=<aa-dr ARM build dir> waa/tests/blm/run.sh [--levels L1,L2,L3,L4,L5] [--output DIR] [--keep DIR]
MX5DR_ARM_BUILD=... waa/tests/blm/run.sh --mutations      # negative controls: every one must be caught
MX5DR_ARM_BUILD=... waa/tests/blm/run.sh --levels L6      # stop-hazard measurements (about 2 min)
```

Exit 0 = every requested level ran and produced evidence; 77 = a private input or tool is missing
(stock rootfs, qemu-arm, PRoot, m3 toolchain, host `dbus-daemon`/`dbus-send`, oem-aa-mod libpatch 0.10.0
via `WAA_LIBPATCH`, an aa-dr ARM build from `aa-dr/tools/build_arm.py`, Python `cryptography`);
anything else = failure. Unknown or empty level lists are rejected. Default levels L1–L5 take about
2–2.5 min. Runs the real `blmjciaapa.so`, `libaap_interface.so` and `aap_service` (fingerprints in
`stock.sha256`) under qemu-arm/PRoot and reuses Codex's receiver gate pieces (`../receiver`).

Assertions read the BLM's own log, the peer libraries and the AAP IPC boundary (every request the BLM
process sends to aap_service passes `msgsnd`; `peer_stubs.c` prints start and device-connection-status
requests with their DeviceInfo transport and serial). The shim's own log is never used as evidence.

| Level | What is asserted |
|---|---|
| L1 | BLM loaded like `sm_svclauncher`; the BLM GOT slots of the hooks bind to the shim; idle pass-through equals direct calls; with the pin OK the peers receive the shim's wrappers, without the shim the caller's own callbacks; aa-dr installs as without the shim (orders shim:aa-dr:libpatch, aa-dr:libpatch:shim, aa-dr:shim); altered `libaap_interface.so` → `pin=failed`, no FIFO, H1/H7 pass the caller's callbacks unchanged; preloaded into `/bin/true` → no files, no thread. |
| L2 | jciAAPA's own ServiceInit/ServiceRun: `aap_create_session`=0, registrations wrapped (seen at the peers), `ready=1`. Separate chain with an altered `libaap_interface.so`: the BLM's own mirror table (0x72334) and CDRP callback (0x721c4) reach the peers, `pin=failed`, no FIFO. |
| L3 | arm → listener → TCP accept → fake attach → BLM StoreDeviceInfo/StartSession → start request at the IPC boundary with transport 2 → VersionRequest; TLS + discovery → 0x302 path with the shim's settings answer (no fake handle at the devmgr peer); SerialID_AA round trip of the ten-record factory format with a previously paired USB phone (8 empty records and the paired one unchanged, one pseudo-serial record added); video setup → video sink → StartBtConnection; BT pairing request → BCA stand-in `BTPairingResult(true)` → ActivateAapSession. |
| L4 | second arm refused while active; BT hand-off failure → CDRP call swallowed → cable-pull end; authenticated socket drop (0x300/0x118) → fake DisabledCap before the 0x300 → stop request with transport 2 → status 0; `bca:3` key + daemon `end` during the start; wall clock +1 day during a start fires no shim timer; two USB MTP attaches + CDRP type 4 held during Wi-Fi and replayed after the old session's ClearDeviceInfo, never cleared afterwards; USB AA attach during Wi-Fi → old ClearDeviceInfo before the USB store, USB record intact until its own terminal status; AA phone attached and removed while held → nothing reaches the BLM; idle USB attach → stock path (IPC transport 1); no pseudo serial at the CDRP peer, no fake handle at the devmgr peer, every wireless stop accepted; the BLM's real shutdown (ServiceRun → ServiceTerm → UnInit → `aap_destroy_session`) with the shim idle, armed and active under a flood of control commands and `MALLOC_CHECK_=3 MALLOC_PERTURB_=165`: no fault in the shim, the shim keeps answering after the session is destroyed. After destroy the stock BLM's own UnInit (AudioManager/VehicleDataManager) intermittently aborts (`free(0xa5a5a5a5)`) or hangs under MALLOC_PERTURB_; the no-shim baseline chain shows the same, so that outcome is reported, not failed. |
| L5 | Ping jobs: post time taken when ServiceRun's `JCIDBUS_conn_poll` returns (ServiceRun's thread only), completion in `SM_SVC_HandlePing`, FIFO-correlated; an independent watchdog reports outstanding pings. Every teardown is followed by an acknowledged ping; ≥ 20 samples; worst completion and worst outstanding age ≤ 2000 ms (SM timeout 30 s). |
| L6 | opt-in measurements of how long a session stop can block the worker (see below). |

L2–L5 run in two preload sets: shim only, and the product order shim : aa-dr : libpatch. The L4
shutdown checks add chains with the shim armed and active, and two no-shim baselines (plain and
aa-dr : libpatch).

## Negative controls (`--mutations`)

| Control | Expected failure |
|---|---|
| L5 checker: no samples / one stale sample / an outstanding ping never completed / one slow completion (and a good transcript accepted) | checker self-test |
| `MUTATION=1` H5 leaves the stop's transport at USB | L4 IPC devconn transport check |
| `MUTATION=2` H2 sends the fake handle to the real devmgr | L3 (fake-handle leak / BLM settings error) |
| `MUTATION=3` BLM worker blocked 5 s in H5 during a wireless stop | L5 |
| `MUTATION=4` H1/H7 substitute callbacks under a failed pin | L2 failed-pin chain (and L1 pin-mismatch identity) |
| `MUTATION=5` held events released with the fake detach (round-0 behaviour) | L4 c/d handoff order |
| `MUTATION=6` shim timers on the wall clock | L4 clock jump |

## Stubs and substitutions (peers of jciAAPA; none replaces the shim, the BLM, libaap_interface or aap_service)

| Stub | Stands in for | Behaviour |
|---|---|---|
| `blm_host.c` | `sm_svclauncher` | dlopen + `GetServiceInterfaces`, ServiceInit, ServiceRun, ServiceTerm |
| `peer_stubs.c` `SM_SVC_*`, `JCIDBUS_conn_poll` tap | service manager | no args (UCP XML), running until `stop`; ping timing (L5) |
| `peer_stubs.c` `COMMON_Log_*` | logging | prints the BLM's own log lines with a monotonic timestamp |
| `peer_stubs.c` `time()` | wall clock | host time plus a test offset (`clock-jump`) |
| `peer_stubs.c` `msgsnd` tap | — | observation of the AAP IPC requests (G3 boundary), then the real `msgsnd` |
| `peer_stubs.c` USBMGR, UPDATEA, BLMSYSTEM, settings, TIME, LDS, AudioManagement | usbmgr, update agent, BLM system, settings, time, LDS, audio manager | answer asynchronously with success (hub scheme 4, empty device lists, version string, factory resets 0, SerialID_AA store seeded with the factory format + one paired phone, host time, no position, audio sessions) |
| `peer_devmgr.c` (bind-mounted as `/usr/lib/libdevmgr_interface.so`) | devicemanager client | registration ok, empty list, settings only for the test's USB handles, reports any fake-handle call (`FAKE-HANDLE-LEAK`), injects USB attach/detach |
| `peer_cdrp.c` (as `/jci/lib/libjcicdrp_client.so`) | jciCDRP client | records SetDeviceSettings / SetConfirmationDialogResult (six-argument asynchronous ABI, completion called), injects ConnectedDevice signals |
| generated `gen_*.c` | other exports of those two libraries | no-op, names only |
| host `dbus-daemon` ×2 (TCP, anonymous) | service and HMI buses | real D-Bus; `dbus-send` acts as BCA (`SetVehicleBtMacAddress`, `BTPairingResult`) |
| `host_stubs.c` (Codex) | SysV queue keys, audio player HW | private queues; empty players |
| `phone.py` + Codex `peer.py` | the phone | AAP version, TLS (fixture CA), discovery, channel open, video setup, BT pairing request, ping replies |
| fixture XML over `/etc/aap_system_attributes_UCP.xml` | Mazda credentials | test CA/identities |

Not covered: real devicemanager/CDRP/BCA/settings services, video/audio rendering, RM/videoctrl focus,
a USB phone that completes AOA (the USB bus is empty, so a USB session ends with 0x126 and never reaches
a settings lookup; the MTP CDRP path looks up settings only on new-HW boards), a real phone or radio,
CMU timing. QEMU success is not vehicle validation.
