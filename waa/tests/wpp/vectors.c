/* Prints the golden frames from the C encoder in the format of "fake_phone.py vectors" (name hex). */
#include <stdio.h>
#include <string.h>

#include "wpp_proto.h"

static void put(const char *name, const uint8_t *b, int n)
{
    int i;

    printf("%s ", name);
    for (i = 0; i < n; i++)
        printf("%02x", b[i]);
    printf("\n");
}

int main(void)
{
    uint8_t b[WPP_MAX_FRAME];
    struct wpp_start_request sr;
    struct wpp_info_response ir;
    struct wpp_start_response rs;
    struct wpp_ping pg;
    struct wpp_version_request vr;
    struct wpp_connect_status cs;
    struct wpp_version_response vp;

    memset(&sr, 0, sizeof sr);
    sr.ip = "192.168.53.1";
    sr.port = 5288;
    sr.has_port = 1;
    put("start_request", b, wpp_encode_start_request(b, sizeof b, &sr));

    memset(&ir, 0, sizeof ir);
    ir.ssid = "MZD";
    ir.key = "password1";
    ir.bssid = "02:00:00:00:00:01";
    ir.security = 8;
    ir.has_security = 1;
    ir.has_ap_type = 1;
    put("info_response", b, wpp_encode_info_response(b, sizeof b, &ir));

    memset(&rs, 0, sizeof rs);
    rs.status = -6;
    rs.has_status = 1;
    put("start_response_m6", b, wpp_encode_start_response(b, sizeof b, &rs));
    rs.ip = "192.168.53.1";
    rs.port = 5288;
    rs.has_port = 1;
    rs.status = 0;
    put("start_response_ok", b, wpp_encode_start_response(b, sizeof b, &rs));

    pg.has_timestamp = 1;
    pg.timestamp_ms = 300;
    put("ping_response_300", b, wpp_encode_ping(b, sizeof b, WPP_PING_RESPONSE, &pg));
    pg.timestamp_ms = 1700000000123ll;
    put("ping_response_big", b, wpp_encode_ping(b, sizeof b, WPP_PING_RESPONSE, &pg));
    pg.timestamp_ms = -1;
    put("ping_response_neg", b, wpp_encode_ping(b, sizeof b, WPP_PING_RESPONSE, &pg));
    pg.timestamp_ms = 1700000000123ll;
    put("ping_request_big", b, wpp_encode_ping(b, sizeof b, WPP_PING_REQUEST, &pg));

    memset(&vr, 0, sizeof vr);
    vr.major = 1;
    vr.minor = 7;
    vr.channels[0] = 2437;
    vr.n_channels = 1;
    put("version_request_1_7", b, wpp_encode_version_request(b, sizeof b, &vr));
    vr.channel_type = 2;
    vr.has_channel_type = 1;
    vr.channels[0] = 2412;
    vr.channels[1] = 5180;
    vr.n_channels = 2;
    vr.hu_info[0] = "Mazda";
    vr.hu_info[5] = "CMU [AAR]";
    put("version_request_full", b, wpp_encode_version_request(b, sizeof b, &vr));

    put("info_request", b, wpp_encode_info_request(b, sizeof b));

    memset(&cs, 0, sizeof cs);
    cs.status = -11;
    cs.has_status = 1;
    put("connect_status_m11", b, wpp_encode_connect_status(b, sizeof b, &cs));

    memset(&vp, 0, sizeof vp);
    vp.major = 1;
    vp.has_major = 1;
    vp.minor = 7;
    vp.has_minor = 1;
    vp.status = -8;
    vp.has_status = 1;
    vp.has_selected_channel_type = 1;
    put("version_response", b, wpp_encode_version_response(b, sizeof b, &vp));
    return 0;
}
