/* Test only (host, L0). Stands in for oem-aa-mod's libpatch-blmjciaapa.so, which also exports
 * aap_create_session and is preloaded after the shim (the car's sm.conf, jciAAPA's LD_PRELOAD,
 * aa-dr/private-data/vehicle-logs/cmu-20261025/logs/jci/sm/sm.conf line 299). Linked after the
 * unit executable, so the shim's dlsym(RTLD_NEXT) finds it as it finds libpatch on the car.
 * It records every call; the real libpatch is exercised by the L2 product chain.
 * aap_send_key_input: libpatch's key filter is the next definition too (recovery, CONTROL.md v3.7); the
 * stand-in records "<code>:<down> " per call; the real filter runs in the BLM chain `recover`. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
char standin_keys[512];
int aap_send_key_input(void **session, void *event)
{
    const uint32_t *e = event;
    (void)session;
    size_t n = strlen(standin_keys);
    snprintf(standin_keys + n, sizeof standin_keys - n, "%u:%u ", e[1], ((const uint8_t *)event)[8]);
    return 0;
}
int standin_calls, standin_rc;
char standin_path[256];
int aap_create_session(const char *xml, const void *wifi, const void *cbs, void **session)
{
    (void)wifi; (void)cbs; (void)session;
    standin_calls++;
    snprintf(standin_path, sizeof standin_path, "%s", xml ? xml : "(null)");
    return standin_rc;
}
