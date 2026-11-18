/* Test only (ARM). Replacement for /jci/lib/libjcicdrp_client.so (bind-mounted inside PRoot).
 * Stands in for the jciCDRP peer: records every SetDeviceSettings call (the gate fails if the
 * wireless pseudo serial ever arrives here) and lets the gate inject ConnectedDevice signals.
 * Other exports are generated no-ops (gen_cdrp.c). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

typedef void (*device_cb)(void *, uint32_t, const char *, uint32_t, void *);
static device_cb g_cb;
static void *g_user, *g_conn;

int CDRP_SetDeviceSettings(void *conn, uint32_t mode, const char *serial, uint32_t len,
                           void (*cb)(void *, uint32_t, void *), void *user)
{
    printf("PEER cdrp set mode=%u serial=%.*s\n", mode, (int)len, serial ? serial : "");
    if (cb) cb(conn, 0, user);
    return 0;
}
/* Same six-argument asynchronous ABI as CDRP_SetDeviceSettings: the completion callback
 * (conn, status, user) is called later from the D-Bus side; modelled synchronously here. */
int CDRP_SetConfirmationDialogResult(void *conn, uint32_t mode, const char *serial, uint32_t len,
                                     void (*cb)(void *, uint32_t, void *), void *user)
{
    printf("PEER cdrp confirm mode=%u serial=%.*s\n", mode, (int)len, serial ? serial : "");
    if (cb) cb(conn, 0, user);
    return 0;
}
__attribute__((visibility("default"))) void *peer_cdrp_last_cb(void) { return (void *)g_cb; }
int CDRP_ConnectedDeviceSignal_enable(void *conn, uint32_t enable, device_cb cb, void *user)
{
    Dl_info di;
    unsigned long off = 0;
    const char *who = "?";
    if (dladdr((void *)cb, &di) && di.dli_fname) { who = strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname; off = (unsigned long)cb - (unsigned long)di.dli_fbase; }
    printf("PEER cdrp device-signal enable=%u cb=%p owner=%s+%#lx\n", enable, (void *)cb, who, off);
    g_conn = conn;
    g_cb = cb;
    g_user = user;
    return 0;
}
__attribute__((visibility("default"))) int peer_cdrp_inject(uint32_t type, const char *serial)
{
    if (!g_cb) return -1;
    printf("PEER cdrp inject type=%u serial=%s\n", type, serial);
    uint32_t n = 0;
    while (serial[n]) n++;
    g_cb(g_conn, type, serial, n, g_user);
    return 0;
}
