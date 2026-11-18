/*
 * Built with -DWPP_HU_OUT_CAP=100 -DWPP_HU_NO_OUT_CAP_CHECK: a required frame (an InfoResponse with a
 * 32-byte SSID and a 63-byte key, 126 bytes) cannot be encoded even on an empty output queue. That
 * is not backpressure: the session must fail with PROTOCOL_ERROR(ENCODE) instead of stalling.
 */
#include <stdio.h>
#include <string.h>

#include "wpp_hu.h"

int main(void)
{
    static struct wpp_hu h;
    static const uint8_t info_req[] = {0x00, 0x00, 0x00, 0x02};
    const struct wpp_ap ap = {"ssid-of-exactly-32-characters-xx", "key-of-63-characters-key-of-63-characters-key-of-63-characters",
                              "02:00:00:00:00:01", "192.168.53.1", 5288, 2437};
    struct wpp_hu_event e;
    const uint8_t *p;
    int fatal = 0, failures = 0;

    wpp_hu_init(&h, NULL);
    if (wpp_hu_set_ap(&h, &ap, 0) != 0)
        failures++;
    wpp_hu_on_connect(&h, 0);
    wpp_hu_out_consume(&h, wpp_hu_out_peek(&h, &p)); /* the StartRequest fits */
    wpp_hu_on_bytes(&h, info_req, sizeof info_req, 10);
    while (wpp_hu_poll_event(&h, &e))
        if (e.type == WPP_EV_PROTOCOL_ERROR && e.has_value && e.value == WPP_ERR_ENCODE)
            fatal++;
    if (!wpp_hu_failed(&h) || fatal != 1 || wpp_hu_out_peek(&h, &p) != 0)
        failures++;
    printf("test_smallcap: %d failures\n", failures);
    return failures ? 1 : 0;
}
