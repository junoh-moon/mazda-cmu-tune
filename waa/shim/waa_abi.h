/* Wireless AA, track J: ABI facts for the stock NA 74.00.324A jciAAPA process that the
 * shim (libwaa-jciaapa.so) relies on. Every value was read from the exact files; evidence
 * addresses are in the private track-J DESIGN.md and are exercised by waa/tests/blm. Do not reuse
 * for any other firmware.
 *
 *   blmjciaapa.so      sha256 10e7235bfce075b44c1a8ffc99bbc9b63af85d9262df868ca1874ec36d8d3b71
 *   libaap_interface.so sha256 e9eb5e0d42719c98efc5ef86a270b4b3c86467aced55d4c8158bd99e06bbd436
 *   libdevmgr_interface.so (dispatcher layout, informational only)
 */
#ifndef WAA_JCIAAPA_ABI_H
#define WAA_JCIAAPA_ABI_H
#include <stdint.h>

/* ---- devmgr mirror-control registration (libdevmgr_interface eDevMgrRegisterProcess) ----
 * jciAAPA AapConnectionManager::RegisterProcess (0x7371c) calls
 *   eDevMgrRegisterProcess(&proc_id, 8 , &reg, this)
 * mask 8 = Mirror Ctrl (1 Device, 2 App, 4 Media, 8 Mirror). reg = four table pointers,
 * jciAAPA fills only mirror_ctl -> BLM .data 0xf5bd0 = {0x72334, 0x7248c, 0x72604}. */
typedef struct sDevMgrDeviceInfo sDevMgrDeviceInfo;
typedef void (*waa_enabled_cb)(void* proc, sDevMgrDeviceInfo* info, void* user);
typedef void (*waa_disabled_cb)(void* proc, sDevMgrDeviceInfo* info, void* cause, void* user);
typedef void (*waa_notify_cb)(void* proc, sDevMgrDeviceInfo* info, uint32_t update, void* user);
typedef struct { waa_enabled_cb enabled; waa_disabled_cb disabled; waa_notify_cb notify; } waa_mirror_cbs;
typedef struct { void* device_ctl; void* app_ctl; void* media_ctl; const waa_mirror_cbs* mirror_ctl; } waa_devmgr_reg;
enum { WAA_DEVMGR_MIRROR_CTL = 8 };

/* sDevMgrDeviceInfo, 0x84c bytes (worker copy size at 0x7f390; field offsets from the
 * devmgr test client test_icr.exe vMirCtlEnabledCaps printers). jciAAPA reads only
 * type, handle, vid, pid, name, usb_serial (ReceiveDevMgrEnabledCap 0x7b29c). */
struct sDevMgrDeviceInfo {
    uint32_t type;          /* +0x000 0xb01f = AA (AOA) device, 0x5019 = Android in MTP mode */
    uint32_t handle;        /* +0x004 devmgr device handle, used for eDevMgrGetDeviceSettings */
    uint32_t transport;     /* +0x008 TransportInfo (ignored by jciAAPA) */
    uint32_t port;          /* +0x00c */
    uint32_t alias;         /* +0x010 */
    uint32_t vendor_id;     /* +0x014 */
    uint32_t product_id;    /* +0x018 */
    char name[0x104];       /* +0x01c Device name -> AAP_DeviceInfo.name  (strncpy n=strlen: keep < 64!) */
    char mount_path[0x104]; /* +0x120 */
    char dev_node[0x104];   /* +0x224 */
    char usb_serial[0x108]; /* +0x328 USB Serial ID -> AAP_DeviceInfo.serial (keep < 64!) */
    uint32_t fs_status;     /* +0x430 */
    char bt_mac[0x104];     /* +0x434 BT MAC ID string (ignored by jciAAPA) */
    uint32_t bt_profile;    /* +0x538 */
    char manufacturer[0x104]; /* +0x53c */
    char model[0x104];      /* +0x640 */
    char version[0x104];    /* +0x744 */
    uint32_t state;         /* +0x848 */
};
enum { WAA_DEVTYPE_AA = 0xb01f, WAA_DEVTYPE_MTP = 0x5019 };

/* eDevMgrGetDeviceSettings(proc_id, handle, out) out buffer 0x118 bytes, caller pre-zeroes
 * and pre-sets transport=1 (SelectConnectMode 0x74778, disasm 0x748c0-0x74c78):
 *   +0 transport (must stay 1, else "Transport is not USB"), +4 devType,
 *   +8 devCaps (1 = unknown device -> first-connect dialog, 0x8000 = known AA device),
 *   +0xc totalDevCaps. Return value 1 = success. */
enum { WAA_SETTINGS_KNOWN_AA = 0x8000, WAA_DEVMGR_OK = 1 };

/* AAP_DeviceInfo, 0x88 bytes (StoreDeviceInfo 0x738fc writes it at AapConnectionManager+0x50):
 *   +0 transport (1 USB, 2 Wi-Fi; jciAAPA hard-codes 1), +4 name[0x40], +0x44 serial[0x40],
 *   +0x84 u16 vid, +0x86 u16 pid.
 * AAP_StartInfo, 0x130 bytes (AapConnectionManager::StartSession 0x742b4): DeviceInfo at +0x14.
 * AAP_DevConnStatus, 0x8c bytes (StopSession 0x7456c): +0 status (0x100 AA, 0x101 MTP), +4 DeviceInfo. */
enum { WAA_STARTINFO_DEVINFO = 0x14, WAA_DEVCONN_DEVINFO = 0x04,
       WAA_DEVINFO_TRANSPORT = 0x00, WAA_DEVINFO_SERIAL = 0x44, WAA_DEVINFO_FIELD = 0x40,
       WAA_TRANSPORT_USB = 1, WAA_TRANSPORT_WIFI = 2 };

/* AAP session status codes (RaceAap::SessionStatusCb 0x8b128 -> AapConnectionManager::
 * ReceiveSessionStatus 0x7bd54). AAP_SessionInfo is 0xa10 bytes: +0 status, +4 reason,
 * +0x910 phone device name. */
enum { WAA_ST_INVALID = 0x000, WAA_ST_DISCONNECTED = 0x300, WAA_ST_CONNECTING = 0x301,
       WAA_ST_CONNECTED = 0x302, WAA_ST_TCP_ACCEPTED = 0x303 };
typedef int (*waa_status_cb)(void* user, void* session_info);
typedef int (*waa_btpair_cb)(void* user, void* pair_request_event);

/* Activation (AapConnectionManager::ActivateAapSession 0x78db4) is the only caller of the BLM's
 * AAPA_NotifyBTConnectionComplete (0x57a78), which builds its signal with
 * JCIDBUS_signal_create("/com/jci/aapa", "com.jci.aapa", "NotifyBTConnectionComplete"). */
#define WAA_ACTIVATION_SIGNAL "NotifyBTConnectionComplete"

/* libaap_interface private session object (malloc 0xe0 in aap_create_session 0x1740c):
 *   g_session pointer at load bias + 0x2e8ec (.bss, local symbol; pinned by the literal words
 *   below), +0x14 u8 "connected to aap_service", +0x20 copy of the 0x4c-byte callbacks table,
 *   so the session-status callback is at +0x24 and its userdata at +0x68. The dispatcher
 *   provide_callback_to_application (0x14470) calls (*(s+0x24))(*(s+0x68), info). */
enum { WAA_IFACE_G_SESSION = 0x2e8ec, WAA_SESS_CONNECTED = 0x14, WAA_SESS_STATUS_CB = 0x24,
       WAA_SESS_USERDATA = 0x68,
       /* callbacks table entry +0x14 (RaceAap::Init 0x8c64c stores RaceAap::BtPairingReqCb 0x8bb60 there):
        * the in-session Bluetooth pairing request, dispatched as event 3 by
        * provide_callback_to_application: (*(s+0x34))(*(s+0x68), event) */
       WAA_SESS_BTPAIR_CB = 0x34,
       /* pins: literal words that encode the g_session address in two independent functions */
       WAA_IFACE_PIN1_AT = 0x1c940, WAA_IFACE_PIN1_VAL = 0x12214,   /* aap_update_info */
       WAA_IFACE_PIN2_AT = 0x17ee8, WAA_IFACE_PIN2_VAL = 0x173e0 }; /* aap_create_session */

/* aap_update_info(void** session_storage, info): checks *storage == g_session and +0x14 != 0.
 * info = { u32 kind (1 = Wi-Fi/TCP), AAP_WifiInfo (0x2b8) } = 700 bytes; a receive window
 * below 0x4000 is raised to 0x4000. AAP_WifiInfo per transport/NOTES.md:
 *   +0 ip[0x80], +0x80 port, +0x84 bssid[0x80], +0x104 ssid[0x80], +0x184 psk[0x100],
 *   +0x284 security mode, +0x288 channel count, +0x28c channels[], +0x2b4 tcp recv window. */
typedef struct {
    uint32_t kind;
    char ip[0x80]; uint32_t port; char bssid[0x80]; char ssid[0x80]; char psk[0x100];
    uint32_t security; uint32_t channel_count; uint32_t channels[10]; uint32_t recv_window;
} waa_update_info;
typedef int (*waa_update_info_fn)(void** storage, waa_update_info* info);

/* jciCDRP client (libjcicdrp_client.so). jciAAPA AapConnectionManager::Init calls
 *   CDRP_ConnectedDeviceSignal_enable(service_conn, 1, cb, this)
 * cb = AapConnectionManager::CdrpConnectedDeviceCb(conn, devType, serial, serial_len, user);
 * devType 4 = MTP device connected, 0 = disconnected. ReceiveCdrpConnectedDevice then memsets the
 * stored AAP_DeviceInfo and overwrites the serial without a session-state check.
 * SwitchConnectMode calls CDRP_SetDeviceSettings(conn, 3=AA | 4=MTP, serial, len, cb, user). */
typedef void (*waa_cdrp_device_cb)(void *conn, uint32_t type, const char *serial, uint32_t len, void *user);

/* AapConnectionManager (the BLM's `this` passed as user to its single CDRP_ConnectedDeviceSignal_enable
 * call at 0x79ad4): byte +4 is its "initialised" flag, set by ACM::Init at 0x79b00 after the four timer
 * initialisers that follow that call, and checked by ACM::UnInit (0x79b38) before it stops the session
 * and unsubscribes from RM (the shim's retirement boundary). */
enum { WAA_ACM_INITIALISED = 4 };

/* Exact pinned files (whole-file SHA-256). */
#define WAA_BLM_PATH "/jci/aapa/blmjciaapa.so"
#define WAA_BLM_SHA256 "10e7235bfce075b44c1a8ffc99bbc9b63af85d9262df868ca1874ec36d8d3b71"
#define WAA_IFACE_PATH "/usr/lib/libaap_interface.so"
#define WAA_IFACE_SHA256 "e9eb5e0d42719c98efc5ef86a270b4b3c86467aced55d4c8158bd99e06bbd436"

#ifdef __cplusplus
#define WAA_STATIC_ASSERT static_assert
#else
#define WAA_STATIC_ASSERT _Static_assert
#endif
WAA_STATIC_ASSERT(sizeof(struct sDevMgrDeviceInfo) == 0x84c, "sDevMgrDeviceInfo size");
WAA_STATIC_ASSERT(sizeof(waa_update_info) == 700, "aap_update_info payload size");
#endif
