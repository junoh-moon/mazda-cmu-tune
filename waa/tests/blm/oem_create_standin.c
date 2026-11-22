/* Test only (host, L0). Stands in for oem-aa-mod's libpatch-blmjciaapa.so, which also exports
 * aap_create_session and is preloaded after the shim (the car's sm.conf, jciAAPA's LD_PRELOAD,
 * aa-dr/private-data/vehicle-logs/cmu-20261025/logs/jci/sm/sm.conf line 299). Linked after the
 * unit executable, so the shim's dlsym(RTLD_NEXT) finds it as it finds libpatch on the car.
 * It records every call; the real libpatch is exercised by the L2 product chain. */
#include <stdio.h>
int standin_calls, standin_rc;
char standin_path[256];
int aap_create_session(const char *xml, const void *wifi, const void *cbs, void **session)
{
    (void)wifi; (void)cbs; (void)session;
    standin_calls++;
    snprintf(standin_path, sizeof standin_path, "%s", xml ? xml : "(null)");
    return standin_rc;
}
