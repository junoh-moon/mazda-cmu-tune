/* Test only (ARM). Replacement for /usr/lib/libdevmgr_interface.so (bind-mounted over the real
 * file inside PRoot). Stands in for the devicemanager *peer*: registration succeeds, the device
 * list is empty, device settings are answered only for the test's USB handles, and the gate can
 * inject mirror-ctl attach/detach events from this library's own thread (as devmgr's event
 * thread does). Every other export of the real library is a generated no-op (gen_devmgr.c). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void (*enabled_cb)(void *, void *, void *);
typedef void (*disabled_cb)(void *, void *, void *, void *);
static enabled_cb g_enabled;
static disabled_cb g_disabled;
static void *g_user;
static unsigned g_regs;
static void *g_last_mirror[3];
__attribute__((visibility("default"))) void **peer_devmgr_last_mirror(void) { return g_last_mirror; }

#define USB_AA_HANDLE 0x1001u
#define USB_MTP_HANDLE 0x1002u

int eDevMgrRegisterProcess(uint32_t *proc, uint32_t mask, void **reg, void *user)
{
    printf("PEER devmgr register mask=%u mirror=%p\n", mask, reg ? reg[3] : 0);
    if (!proc || !reg) return 0x47;
    *proc = 7; g_regs++;
    if ((mask & 8) && reg[3]) {
        void **t = reg[3]; /* copy, as the real library copies the caller's tables */
        memcpy(g_last_mirror, t, sizeof g_last_mirror);
        g_enabled = (enabled_cb)t[0];
        g_disabled = (disabled_cb)t[1];
        g_user = user;
        Dl_info di;
        unsigned long off = 0;
        const char *who = "?";
        if (dladdr(t[0], &di) && di.dli_fname) { who = strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname; off = (unsigned long)t[0] - (unsigned long)di.dli_fbase; }
        printf("PEER devmgr mirror table enabled=%p disabled=%p notify=%p user=%p owner=%s+%#lx\n", t[0], t[1], t[2], user, who, off);
    }
    return 1;
}
int eDevMgrGetNumDevices(uint32_t proc, uint32_t *n) { (void)proc; if (n) *n = 0; return 1; }
int eDevMgrGetDeviceList(uint32_t proc, void *list, uint32_t start, uint32_t *n)
{
    (void)proc; (void)list; (void)start;
    if (n) *n = 0;
    return 1;
}
int eDevMgrGetDeviceSettings(uint32_t proc, uint32_t handle, uint32_t *out)
{
    printf("PEER devmgr settings handle=%#x\n", handle);
    (void)proc;
    if (handle == 0x57414101u) /* the shim's fake handle must never reach the real devicemanager */
        printf("PEER devmgr FAKE-HANDLE-LEAK\n");
    if (!out || (handle != USB_AA_HANDLE && handle != USB_MTP_HANDLE)) return 0x4b; /* unknown handle */
    out[0] = 1;
    out[1] = handle == USB_AA_HANDLE ? 0xb01f : 0x5019;
    out[2] = 0x8000;
    out[3] = 0x8000;
    return 1;
}

/* Record layout: see waa/shim/waa_abi.h (sDevMgrDeviceInfo, 0x84c bytes). */
static void record(uint8_t *d, uint32_t type, uint32_t handle, const char *serial)
{
    memset(d, 0, 0x84c);
    memcpy(d, &type, 4);
    memcpy(d + 4, &handle, 4);
    uint32_t one = 1, vid = 0x18d1, pid = type == 0xb01f ? 0x2d00 : 0x4ee1;
    memcpy(d + 8, &one, 4);
    memcpy(d + 0x14, &vid, 4);
    memcpy(d + 0x18, &pid, 4);
    strcpy((char *)d + 0x1c, "USB phone");
    strcpy((char *)d + 0x328, serial);
}
/* kind: 1 AA attach, 2 AA detach, 3 MTP attach, 4 MTP detach */
__attribute__((visibility("default"))) int peer_devmgr_inject(int kind)
{
    uint8_t d[0x84c];
    uint32_t cause[2] = {0, 0};
    if (!g_enabled) return -1;
    int aa = kind <= 2;
    record(d, aa ? 0xb01f : 0x5019, aa ? USB_AA_HANDLE : USB_MTP_HANDLE, aa ? "USBAOA0001" : "USBMTP0001");
    printf("PEER devmgr inject kind=%d\n", kind);
    if (kind == 1 || kind == 3) g_enabled((void *)7, d, g_user);
    else g_disabled((void *)7, d, cause, g_user);
    return 0;
}
