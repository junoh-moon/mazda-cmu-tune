/* Fixture-only stand-ins for btsniff.c's external edges in tests that link resources.c/stream.c but
   do not run the BT Sniff control. If btsniff.c starts calling another external symbol, the link fails
   loudly (repo rule 7); if a signature changes, this file fails to compile. */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <string.h>

void calllink_acl(struct acl_now *out)
{
    memset(out, 0, sizeof *out);
    out->slot = -1;
}

int calllink_acl_fresh(struct acl_now *out)
{
    calllink_acl(out);
    return 0;
}

int bds_req_sniff(int on, int (*guard)(void *), void *ctx)
{
    (void)on;
    (void)guard;
    (void)ctx;
    return BDS_SNIFF_NOT_SENT;
}

long long bds_req_sent_at(void)
{
    return 0;
}

int hmi_bus_pending(void)
{
    return 1;
}
