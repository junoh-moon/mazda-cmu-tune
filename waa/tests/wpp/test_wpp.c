/*
 * Unit tests for the WPP codec (wpp_proto) and the head-unit state machine (wpp_hu).
 * Golden byte vectors are written out by hand from WPP_SPEC.md §2 / §3.2; fake_phone.py cross-checks
 * the same vectors with an independent encoder (Makefile target "vectors").
 * No sleeping: the state machine gets its time as an argument.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wpp_hu.h"
#include "wpp_proto.h"

static int checks, failures;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        checks++;                                                                     \
        if (!(cond)) {                                                                \
            failures++;                                                               \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                             \
    } while (0)

static int same(const uint8_t *a, int alen, const uint8_t *b, size_t blen)
{
    return alen >= 0 && (size_t)alen == blen && memcmp(a, b, blen) == 0;
}

static int str_is(struct wpp_str s, const char *c)
{
    return s.len == strlen(c) && memcmp(s.p, c, s.len) == 0;
}

/* ---- golden vectors (hand-derived) ---- */

static const uint8_t GV_START_REQ[] = { /* spec §3.2 example: {ip "192.168.53.1", port 5288} */
    0x00, 0x11, 0x00, 0x01, 0x0a, 0x0c, '1', '9', '2', '.', '1', '6', '8', '.', '5', '3', '.', '1',
    0x10, 0xa8, 0x29};
static const uint8_t GV_INFO_RESP[] = { /* {ssid "MZD", key "password1", bssid "02:00:00:00:00:01", 8, 0} */
    0x00, 0x27, 0x00, 0x03, 0x0a, 0x03, 'M', 'Z', 'D', 0x12, 0x09, 'p', 'a', 's', 's', 'w', 'o', 'r', 'd',
    '1', 0x1a, 0x11, '0', '2', ':', '0', '0', ':', '0', '0', ':', '0', '0', ':', '0', '0', ':', '0', '1',
    0x20, 0x08, 0x28, 0x00};
static const uint8_t GV_START_RESP_M6[] = { /* {status -6}: 10-byte varint */
    0x00, 0x0b, 0x00, 0x07, 0x18, 0xfa, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01};
static const uint8_t GV_START_RESP_OK[] = { /* {ip "192.168.53.1", port 5288, status 0} */
    0x00, 0x13, 0x00, 0x07, 0x0a, 0x0c, '1', '9', '2', '.', '1', '6', '8', '.', '5', '3', '.', '1',
    0x10, 0xa8, 0x29, 0x18, 0x00};
static const uint8_t GV_PING_RESP[] = {0x00, 0x03, 0x00, 0x09, 0x08, 0xac, 0x02}; /* ts 300 */
static const uint8_t GV_VERSION_REQ[] = {0x00, 0x07, 0x00, 0x04, 0x08, 0x01, 0x10, 0x07, 0x20, 0x85, 0x13};
static const uint8_t GV_INFO_REQ[] = {0x00, 0x00, 0x00, 0x02};

static void test_golden_encode(void)
{
    uint8_t b[WPP_MAX_FRAME];
    struct wpp_start_request sr = {0};
    struct wpp_info_response ir = {0};
    struct wpp_start_response rs = {0};
    struct wpp_ping pg = {300, 1};
    struct wpp_version_request vr = {0};

    sr.ip = "192.168.53.1";
    sr.port = 5288;
    sr.has_port = 1;
    CHECK(same(b, wpp_encode_start_request(b, sizeof b, &sr), GV_START_REQ, sizeof GV_START_REQ));
    ir.ssid = "MZD";
    ir.key = "password1";
    ir.bssid = "02:00:00:00:00:01";
    ir.security = 8;
    ir.has_security = 1;
    ir.ap_type = 0;
    ir.has_ap_type = 1;
    CHECK(same(b, wpp_encode_info_response(b, sizeof b, &ir), GV_INFO_RESP, sizeof GV_INFO_RESP));
    rs.status = -6;
    rs.has_status = 1;
    CHECK(same(b, wpp_encode_start_response(b, sizeof b, &rs), GV_START_RESP_M6, sizeof GV_START_RESP_M6));
    rs.ip = "192.168.53.1";
    rs.port = 5288;
    rs.has_port = 1;
    rs.status = 0;
    CHECK(same(b, wpp_encode_start_response(b, sizeof b, &rs), GV_START_RESP_OK, sizeof GV_START_RESP_OK));
    CHECK(same(b, wpp_encode_ping(b, sizeof b, WPP_PING_RESPONSE, &pg), GV_PING_RESP, sizeof GV_PING_RESP));
    CHECK(wpp_encode_ping(b, sizeof b, WPP_START_REQUEST, &pg) == -1);
    vr.major = 1;
    vr.minor = 7;
    vr.channels[0] = 2437;
    vr.n_channels = 1;
    CHECK(same(b, wpp_encode_version_request(b, sizeof b, &vr), GV_VERSION_REQ, sizeof GV_VERSION_REQ));
    CHECK(same(b, wpp_encode_info_request(b, sizeof b), GV_INFO_REQ, sizeof GV_INFO_REQ));
    /* too small an output buffer and too large a payload are refused */
    CHECK(wpp_encode_start_request(b, sizeof GV_START_REQ - 1, &sr) == -1);
    CHECK(wpp_encode_info_request(b, 3) == -1);
    {
        static char big[WPP_MAX_PAYLOAD];
        memset(big, 'a', sizeof big - 1);
        ir.ssid = big;
        CHECK(wpp_encode_info_response(b, sizeof b, &ir) == -1);
    }
}

static void test_version_request_hu_info(void)
{
    uint8_t b[WPP_MAX_FRAME];
    struct wpp_version_request vr = {0}, d;
    static const uint8_t want[] = {0x00, 0x10, 0x00, 0x04, 0x08, 0x01, 0x10, 0x07, 0x20, 0x85, 0x13,
                                   0x2a, 0x07, 0x0a, 0x05, 'M', 'a', 'z', 'd', 'a'};
    int n;

    vr.major = 1;
    vr.minor = 7;
    vr.channels[0] = 2437;
    vr.n_channels = 1;
    vr.hu_info[0] = "Mazda";
    n = wpp_encode_version_request(b, sizeof b, &vr);
    CHECK(same(b, n, want, sizeof want));
    CHECK(wpp_decode_version_request(b + 4, (size_t)n - 4, &d) == 0);
    CHECK(d.major == 1 && d.minor == 7 && d.n_channels == 1 && d.channels[0] == 2437 && d.has_hu_info);
    {
        /* packed channel list and more channels than kept */
        uint8_t p[64];
        size_t k = 0;
        unsigned i;
        p[k++] = 0x22;
        p[k++] = 2 * 18;
        for (i = 0; i < 18; i++) {
            p[k++] = 0x85;
            p[k++] = 0x13;
        }
        CHECK(wpp_decode_version_request(p, k, &d) == 0);
        CHECK(d.n_channels == WPP_MAX_CHANNELS && d.channels_truncated && d.channels[15] == 2437);
    }
}

static void test_decode_fields(void)
{
    struct wpp_start_response rs;
    struct wpp_ping pg;
    struct wpp_start_request sq;
    struct wpp_connect_status cs;
    struct wpp_version_response vr;
    struct wpp_info_response ir;

    CHECK(wpp_decode_start_response(GV_START_RESP_M6 + 4, sizeof GV_START_RESP_M6 - 4, &rs) == 0);
    CHECK(rs.has_status && rs.status == -6 && !rs.has_ip && !rs.has_port);
    CHECK(wpp_decode_start_response(GV_START_RESP_OK + 4, sizeof GV_START_RESP_OK - 4, &rs) == 0);
    CHECK(str_is(rs.ip_in, "192.168.53.1") && rs.port == 5288 && rs.status == 0);
    CHECK(wpp_decode_start_request(GV_START_REQ + 4, sizeof GV_START_REQ - 4, &sq) == 0);
    CHECK(sq.has_ip && str_is(sq.ip_in, "192.168.53.1") && sq.port == 5288 && !sq.has_reason);
    CHECK(wpp_decode_info_response(GV_INFO_RESP + 4, sizeof GV_INFO_RESP - 4, &ir) == 0);
    CHECK(str_is(ir.ssid_in, "MZD") && str_is(ir.key_in, "password1") && str_is(ir.bssid_in, "02:00:00:00:00:01"));
    CHECK(ir.security == 8 && ir.has_ap_type && ir.ap_type == 0);
    {
        /* a 5-byte int32 -1 (low 32 bits) also decodes to -1 */
        static const uint8_t p[] = {0x08, 0xff, 0xff, 0xff, 0xff, 0x0f, 0x12, 0x02, 'h', 'i'};
        CHECK(wpp_decode_connect_status(p, sizeof p, &cs) == 0 && cs.status == -1 && str_is(cs.hint, "hi"));
    }
    {
        /* every unknown wire type is skipped: fixed32, fixed64, bytes, group (nested), varint;
           field 1 with the wrong wire type is unknown too */
        static const uint8_t p[] = {
            0x7d, 1, 2, 3, 4,                  /* field 15 fixed32 */
            0x11, 1, 2, 3, 4, 5, 6, 7, 8,      /* field 2 fixed64 */
            0x1a, 0x02, 0xaa, 0xbb,            /* field 3 bytes */
            0x23, 0x08, 0x05, 0x2b, 0x2c, 0x24, /* field 4 group { 1: 5, group 5 {} } */
            0x0a, 0x01, 0x00,                  /* field 1 as bytes: wrong type, skipped */
            0xf8, 0xff, 0xff, 0xff, 0x0f, 0x01, /* field 2^29-1 varint */
            0x08, 0xac, 0x02};                 /* field 1 = 300 */
        CHECK(wpp_decode_ping(p, sizeof p, &pg) == 0 && pg.has_timestamp && pg.timestamp_ms == 300);
    }
    {
        /* VersionResponse with the phone's extra fields 6 (message) and 7 (bytes) */
        static const uint8_t p[] = {0x08, 0x01, 0x10, 0x07, 0x1a, 0x03, 'a', 'b', 'c', 0x20, 0x00,
                                    0x32, 0x04, 0x0a, 0x02, 'i', 'd', 0x3a, 0x01, 0x55};
        CHECK(wpp_decode_version_response(p, sizeof p, &vr) == 0);
        CHECK(vr.major == 1 && vr.minor == 7 && vr.has_status && vr.status == 0 && str_is(vr.serial, "abc"));
    }
    {
        static const uint8_t p[] = {0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01}; /* -1 */
        CHECK(wpp_decode_ping(p, sizeof p, &pg) == 0 && pg.timestamp_ms == -1);
    }
}

static void test_decode_malformed(void)
{
    static const struct {
        const char *name;
        uint8_t b[16];
        size_t n;
    } bad[] = {
        {"truncated varint", {0x08, 0x80}, 2},
        {"truncated key", {0x80}, 1},
        {"length past end", {0x0a, 0x05, 'a'}, 3},
        {"huge length", {0x0a, 0xff, 0xff, 0xff, 0xff, 0x0f}, 6},
        {"11-byte varint", {0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01}, 12},
        {"varint over 64 bits", {0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02}, 11},
        {"field 0", {0x00, 0x00}, 2},
        {"wire type 6", {0x0e, 0x00}, 2},
        {"wire type 7", {0x0f, 0x00}, 2},
        {"end group alone", {0x0c}, 1},
        {"unterminated group", {0x0b, 0x08, 0x01}, 3},
        {"mismatched group end", {0x0b, 0x14}, 2},
        {"truncated fixed32", {0x0d, 1, 2, 3}, 4},
        {"truncated fixed64", {0x09, 1, 2, 3, 4, 5, 6, 7}, 8},
        {"key over 32 bits", {0x80, 0x80, 0x80, 0x80, 0x80, 0x01}, 6},
    };
    unsigned i;
    struct wpp_ping pg;
    struct wpp_start_response rs;
    uint8_t deep[40];
    size_t k = 0;

    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int rc = wpp_decode_ping(bad[i].b, bad[i].n, &pg);
        CHECK(rc == -1 && !pg.has_timestamp);
        if (rc != -1)
            fprintf(stderr, "  case: %s\n", bad[i].name);
        CHECK(wpp_pb_validate(bad[i].b, bad[i].n) == -1);
    }
    /* a malformed tail resets the message to its default */
    {
        static const uint8_t p[] = {0x18, 0x00, 0x0a, 0x09, 'x'};
        CHECK(wpp_decode_start_response(p, sizeof p, &rs) == -1 && !rs.has_status);
    }
    /* groups nested deeper than the limit are rejected, not recursed without bound */
    for (i = 0; i < 12; i++)
        deep[k++] = 0x0b; /* start group 1 */
    for (i = 0; i < 12; i++)
        deep[k++] = 0x0c;
    CHECK(wpp_pb_validate(deep, k) == -1);
    k = 0;
    for (i = 0; i < 4; i++)
        deep[k++] = 0x0b;
    for (i = 0; i < 4; i++)
        deep[k++] = 0x0c;
    CHECK(wpp_pb_validate(deep, k) == 0);
    /* payload longer than the frame limit */
    {
        static uint8_t big[WPP_MAX_PAYLOAD + 1];
        CHECK(wpp_pb_validate(big, sizeof big) == -1);
    }
    CHECK(wpp_decode_info_request(NULL, 0) == 0);
}

static void test_framer(void)
{
    struct wpp_framer f;
    struct wpp_frame fr;
    size_t used, i;
    uint8_t two[sizeof GV_START_REQ + sizeof GV_INFO_REQ];
    int frames = 0;

    wpp_framer_reset(&f);
    /* byte by byte */
    for (i = 0; i < sizeof GV_START_REQ; i++) {
        enum wpp_feed_result r = wpp_framer_feed(&f, GV_START_REQ + i, 1, &used, &fr);
        CHECK(used == 1);
        if (i + 1 < sizeof GV_START_REQ)
            CHECK(r == WPP_FEED_NEED_MORE);
        else
            CHECK(r == WPP_FEED_FRAME && fr.type == 1 && fr.len == 17 && memcmp(fr.payload, GV_START_REQ + 4, 17) == 0);
    }
    /* coalesced: two frames in one chunk, the zero-length one second */
    memcpy(two, GV_START_REQ, sizeof GV_START_REQ);
    memcpy(two + sizeof GV_START_REQ, GV_INFO_REQ, sizeof GV_INFO_REQ);
    for (i = 0; i < sizeof two;) {
        if (wpp_framer_feed(&f, two + i, sizeof two - i, &used, &fr) == WPP_FEED_FRAME)
            frames++;
        i += used;
    }
    CHECK(frames == 2 && fr.type == 2 && fr.len == 0);
    /* 1024 is the limit; 1025 is fatal and sticky */
    {
        static uint8_t big[4 + 1024];
        big[0] = 0x04;
        big[1] = 0x00;
        big[3] = 0x05;
        CHECK(wpp_framer_feed(&f, big, sizeof big, &used, &fr) == WPP_FEED_FRAME && used == sizeof big && fr.len == 1024);
        big[1] = 0x01;
        CHECK(wpp_framer_feed(&f, big, sizeof big, &used, &fr) == WPP_FEED_OVERSIZE && used == 4);
        CHECK(wpp_framer_feed(&f, GV_INFO_REQ, 4, &used, &fr) == WPP_FEED_OVERSIZE && used == 0);
        wpp_framer_reset(&f);
        CHECK(wpp_framer_feed(&f, GV_INFO_REQ, 4, &used, &fr) == WPP_FEED_FRAME);
    }
    CHECK(wpp_framer_feed(&f, NULL, 0, &used, &fr) == WPP_FEED_NEED_MORE && used == 0);
}

/* ---- state machine helpers ---- */

#define MAXF 512
struct capture {
    unsigned n;
    uint16_t type[MAXF];
    uint16_t len[MAXF];
    uint8_t payload[MAXF][WPP_MAX_PAYLOAD];
};
static struct capture cap;

/* Drains the whole output into cap (frames parsed with an independent framer). */
static void drain(struct wpp_hu *h)
{
    static struct wpp_framer f;
    static int init;
    const uint8_t *p;
    size_t n, used, i;
    struct wpp_frame fr;

    if (!init) {
        wpp_framer_reset(&f);
        init = 1;
    }
    while ((n = wpp_hu_out_peek(h, &p)) > 0) {
        for (i = 0; i < n; i += used) {
            if (wpp_framer_feed(&f, p + i, n - i, &used, &fr) == WPP_FEED_FRAME && cap.n < MAXF) {
                cap.type[cap.n] = fr.type;
                cap.len[cap.n] = fr.len;
                memcpy(cap.payload[cap.n], fr.payload, fr.len);
                cap.n++;
            }
        }
        wpp_hu_out_consume(h, n);
    }
}

static void cap_reset(void)
{
    cap.n = 0;
}

static unsigned cap_count(uint16_t type)
{
    unsigned i, c = 0;
    for (i = 0; i < cap.n; i++)
        c += cap.type[i] == type;
    return c;
}

/* Collected events since the last call, as a bitmask by type plus the last of each type. */
static struct wpp_hu_event last_ev[16];
static unsigned ev_count[16];
static void events(struct wpp_hu *h)
{
    struct wpp_hu_event e;
    memset(ev_count, 0, sizeof ev_count);
    while (wpp_hu_poll_event(h, &e)) {
        ev_count[e.type]++;
        last_ev[e.type] = e;
    }
}

static const struct wpp_ap AP = {"MZD", "password1", "02:00:00:00:00:01", "192.168.53.1", 5288, 2462};

static void feed(struct wpp_hu *h, const uint8_t *b, size_t n, int64_t now)
{
    wpp_hu_on_bytes(h, b, n, now);
}

static size_t frame(uint8_t *out, uint16_t type, const uint8_t *payload, uint16_t len)
{
    out[0] = (uint8_t)(len >> 8);
    out[1] = (uint8_t)len;
    out[2] = (uint8_t)(type >> 8);
    out[3] = (uint8_t)type;
    if (len)
        memcpy(out + 4, payload, len);
    return (size_t)len + 4;
}

static const uint8_t PING_300[] = {0x00, 0x03, 0x00, 0x08, 0x08, 0xac, 0x02};
static const uint8_t PHONE_START_OK[] = {0x00, 0x02, 0x00, 0x07, 0x18, 0x00};
static const uint8_t PHONE_CONNECT_OK[] = {0x00, 0x02, 0x00, 0x06, 0x08, 0x00};
static const uint8_t PHONE_START_REQ[] = {0x00, 0x00, 0x00, 0x01};

static void check_info_response(unsigned i)
{
    struct wpp_info_response ir;
    CHECK(cap.type[i] == WPP_INFO_RESPONSE);
    CHECK(wpp_decode_info_response(cap.payload[i], cap.len[i], &ir) == 0);
    CHECK(str_is(ir.ssid_in, "MZD") && str_is(ir.key_in, "password1") && str_is(ir.bssid_in, "02:00:00:00:00:01"));
    CHECK(ir.has_security && ir.security == 8 && ir.has_ap_type && ir.ap_type == 0);
}

/* ---- state machine tests ---- */

static void test_set_ap_validation(void)
{
    static struct wpp_hu h;
    struct wpp_ap a;

    wpp_hu_init(&h, NULL);
    CHECK(wpp_hu_set_ap(&h, &AP, 0) == 0);
    a = AP;
    a.bssid = "00:00:00:00:00:00";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.bssid = "FF:ff:ff:ff:ff:ff";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.bssid = "02-00-00-00-00-01";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.bssid = "02:00:00:00:00:0";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.bssid = "02:AB:00:00:00:01"; /* upper case accepted, sent lower case */
    CHECK(wpp_hu_set_ap(&h, &a, 0) == 0 && strcmp(h.bssid, "02:ab:00:00:00:01") == 0);
    a = AP;
    a.key = "short";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.key = "pass\x80word1";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a = AP;
    a.ssid = "";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.ssid = "a\"b";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.ssid = "123456789012345678901234567890123"; /* 33 */
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a = AP;
    a.ip = "192.168.53";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.ip = "192.168.53.256";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.ip = "192.168.053.1x";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a.ip = NULL;
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    a = AP;
    a.port = 0;
    CHECK(wpp_hu_set_ap(&h, &a, 0) == -1);
    CHECK(h.ap_ready && strcmp(h.ssid, "MZD") == 0); /* failed calls left the AP as it was */
}

static void test_legacy_flow(void)
{
    static struct wpp_hu h;
    struct wpp_start_request sr;
    struct wpp_ping pg;
    uint8_t b[16];

    wpp_hu_init(&h, NULL);
    CHECK(wpp_hu_set_ap(&h, &AP, 0) == 0);
    wpp_hu_on_connect(&h, 1000);
    cap_reset();
    drain(&h);
    events(&h);
    CHECK(cap.n == 1 && cap.type[0] == WPP_START_REQUEST); /* no VersionRequest by default */
    CHECK(cap.len[0] == sizeof GV_START_REQ - 4 && memcmp(cap.payload[0], GV_START_REQ + 4, cap.len[0]) == 0);
    CHECK(wpp_decode_start_request(cap.payload[0], cap.len[0], &sr) == 0 && sr.port == 5288);
    CHECK(ev_count[WPP_EV_START_SENT] == 1 && ev_count[WPP_EV_WAITING_FOR_AP] == 0);

    /* phone order seen in the field: StartResponse, then InfoRequest, then a duplicate of both */
    cap_reset();
    feed(&h, PHONE_START_OK, sizeof PHONE_START_OK, 1100);
    feed(&h, GV_INFO_REQ, 4, 1110);
    feed(&h, PHONE_START_OK, sizeof PHONE_START_OK, 1120);
    feed(&h, GV_INFO_REQ, 4, 1130);
    /* repeated InfoRequest after 3 s, and a ping in between */
    feed(&h, PING_300, sizeof PING_300, 2000);
    feed(&h, GV_INFO_REQ, 4, 4130);
    drain(&h);
    events(&h);
    CHECK(cap.n == 4 && cap_count(WPP_INFO_RESPONSE) == 3 && cap_count(WPP_PING_RESPONSE) == 1);
    check_info_response(0);
    check_info_response(1);
    CHECK(cap.type[2] == WPP_PING_RESPONSE && wpp_decode_ping(cap.payload[2], cap.len[2], &pg) == 0 && pg.timestamp_ms == 300);
    check_info_response(3);
    CHECK(ev_count[WPP_EV_PHONE_STATUS] == 2 && last_ev[WPP_EV_PHONE_STATUS].msg_type == 7 &&
          last_ev[WPP_EV_PHONE_STATUS].has_value && last_ev[WPP_EV_PHONE_STATUS].value == 0);
    CHECK(ev_count[WPP_EV_CREDENTIALS_SENT] == 3 && last_ev[WPP_EV_CREDENTIALS_SENT].value == 3);

    feed(&h, PHONE_CONNECT_OK, sizeof PHONE_CONNECT_OK, 5000);
    events(&h);
    CHECK(ev_count[WPP_EV_PHONE_STATUS] == 1 && last_ev[WPP_EV_PHONE_STATUS].msg_type == 6 &&
          last_ev[WPP_EV_PHONE_STATUS].value == 0);

    /* the phone's own StartRequest: answered with ip, port, 0 */
    cap_reset();
    feed(&h, PHONE_START_REQ, sizeof PHONE_START_REQ, 6000);
    drain(&h);
    events(&h);
    CHECK(cap.n == 1 && cap.len[0] == sizeof GV_START_RESP_OK - 4 &&
          memcmp(cap.payload[0], GV_START_RESP_OK + 4, cap.len[0]) == 0);
    CHECK(ev_count[WPP_EV_PHONE_REQUESTED_START] == 1 && last_ev[WPP_EV_PHONE_REQUESTED_START].value == 0);

    /* counters */
    CHECK(h.cnt.rx[WPP_INFO_REQUEST] == 3 && h.cnt.rx[WPP_START_RESPONSE] == 2 && h.cnt.rx[WPP_PING_REQUEST] == 1);
    CHECK(h.cnt.tx[WPP_START_REQUEST] == 1 && h.cnt.tx[WPP_INFO_RESPONSE] == 3 && h.cnt.tx[WPP_START_RESPONSE] == 1);
    CHECK(wpp_hu_counters(&h)->sessions == 1);

    /* no idle report: the phone has spoken */
    wpp_hu_on_tick(&h, 60000);
    events(&h);
    CHECK(ev_count[WPP_EV_IDLE_TIMEOUT] == 0 && ev_count[WPP_EV_FIRST_FRAME_LATE] == 0);
    CHECK(wpp_hu_next_deadline_ms(&h, 60000) == -1);
    (void)b;
}

static void test_info_before_start_response(void)
{
    static struct wpp_hu h;

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    cap_reset();
    drain(&h);
    feed(&h, GV_INFO_REQ, 4, 10);
    feed(&h, PHONE_START_OK, sizeof PHONE_START_OK, 20);
    drain(&h);
    events(&h);
    CHECK(cap.n == 2 && cap.type[0] == WPP_START_REQUEST);
    check_info_response(1);
    CHECK(ev_count[WPP_EV_PHONE_STATUS] == 1);
}

static void test_ap_late_legacy(void)
{
    static struct wpp_hu h;

    wpp_hu_init(&h, NULL);
    wpp_hu_on_connect(&h, 1000);
    cap_reset();
    drain(&h);
    events(&h);
    CHECK(cap.n == 0 && ev_count[WPP_EV_WAITING_FOR_AP] == 1);
    CHECK(wpp_hu_next_deadline_ms(&h, 1000) == WPP_PHONE_FIRST_MSG_TIMEOUT_MS);
    /* phone StartRequest while the AP is down: -6 without ip/port */
    feed(&h, PHONE_START_REQ, sizeof PHONE_START_REQ, 2000);
    drain(&h);
    events(&h);
    CHECK(cap.n == 1 && cap.len[0] == sizeof GV_START_RESP_M6 - 4 && memcmp(cap.payload[0], GV_START_RESP_M6 + 4, cap.len[0]) == 0);
    CHECK(ev_count[WPP_EV_PHONE_REQUESTED_START] == 1 && last_ev[WPP_EV_PHONE_REQUESTED_START].value == -6);
    /* an InfoRequest without AP waits for it */
    cap_reset();
    feed(&h, GV_INFO_REQ, 4, 3000);
    wpp_hu_on_tick(&h, 12999);
    drain(&h);
    events(&h);
    CHECK(cap.n == 0 && ev_count[WPP_EV_FIRST_FRAME_LATE] == 0);
    CHECK(wpp_hu_set_ap(&h, &AP, 13000) == 0);
    drain(&h);
    events(&h);
    CHECK(cap.n == 2 && cap.type[0] == WPP_START_REQUEST);
    check_info_response(1);
    CHECK(ev_count[WPP_EV_START_SENT] == 1 && ev_count[WPP_EV_CREDENTIALS_SENT] == 1);
    /* setting the AP again does not repeat the StartRequest */
    cap_reset();
    wpp_hu_set_ap(&h, &AP, 13100);
    drain(&h);
    CHECK(cap.n == 0);
    /* clearing it: the phone's StartRequest gets -6 again */
    wpp_hu_clear_ap(&h, 13200);
    feed(&h, PHONE_START_REQ, sizeof PHONE_START_REQ, 14000);
    drain(&h);
    CHECK(cap.n == 1 && cap.len[0] == sizeof GV_START_RESP_M6 - 4);
}

static void test_first_frame_late(void)
{
    static struct wpp_hu h;

    wpp_hu_init(&h, NULL);
    wpp_hu_on_connect(&h, 500);
    wpp_hu_on_tick(&h, 500 + WPP_PHONE_FIRST_MSG_TIMEOUT_MS - 1);
    events(&h);
    CHECK(ev_count[WPP_EV_FIRST_FRAME_LATE] == 0);
    wpp_hu_on_tick(&h, 500 + WPP_PHONE_FIRST_MSG_TIMEOUT_MS);
    wpp_hu_on_tick(&h, 500 + WPP_PHONE_FIRST_MSG_TIMEOUT_MS + 5000);
    events(&h);
    CHECK(ev_count[WPP_EV_FIRST_FRAME_LATE] == 1);
    /* AP finally up: the StartRequest still goes out (the phone may be on the same link) */
    cap_reset();
    wpp_hu_set_ap(&h, &AP, 17600);
    drain(&h);
    CHECK(cap.n == 1 && cap.type[0] == WPP_START_REQUEST);
}

static void test_version17(void)
{
    static struct wpp_hu h;
    struct wpp_hu_config cfg;
    struct wpp_version_request vr;
    static const uint8_t vresp_ok[] = {0x00, 0x06, 0x00, 0x05, 0x08, 0x01, 0x10, 0x07, 0x20, 0x00};
    static const uint8_t vresp_bad[] = {0x00, 0x0b, 0x00, 0x05, 0x20, 0xf8, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01};

    memset(&cfg, 0, sizeof cfg);
    cfg.version17 = 1;
    /* AP ready: VersionRequest with the AP frequency, then StartRequest, back to back */
    wpp_hu_init(&h, &cfg);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    cap_reset();
    drain(&h);
    events(&h);
    CHECK(cap.n == 2 && cap.type[0] == WPP_VERSION_REQUEST && cap.type[1] == WPP_START_REQUEST);
    CHECK(wpp_decode_version_request(cap.payload[0], cap.len[0], &vr) == 0);
    CHECK(vr.major == 1 && vr.minor == 7 && vr.n_channels == 1 && vr.channels[0] == 2462 && !vr.has_hu_info);
    CHECK(ev_count[WPP_EV_VERSION_SENT] == 1 && last_ev[WPP_EV_VERSION_SENT].value == 2462);
    feed(&h, vresp_ok, sizeof vresp_ok, 100);
    events(&h);
    CHECK(ev_count[WPP_EV_PHONE_STATUS] == 1 && last_ev[WPP_EV_PHONE_STATUS].msg_type == 5 && last_ev[WPP_EV_PHONE_STATUS].value == 0);
    /* a failing VersionResponse is logged and the session continues */
    feed(&h, vresp_bad, sizeof vresp_bad, 110);
    events(&h);
    CHECK(last_ev[WPP_EV_PHONE_STATUS].value == -8 && !wpp_hu_failed(&h));

    /* AP late: the VersionRequest keeps the phone's 12 s timer satisfied, StartRequest follows the AP */
    wpp_hu_on_disconnect(&h);
    wpp_hu_clear_ap(&h, 200);
    cfg.hu_info[0] = "Mazda";
    wpp_hu_init(&h, &cfg);
    wpp_hu_on_connect(&h, 0);
    cap_reset();
    drain(&h);
    events(&h);
    CHECK(cap.n == 1 && cap.type[0] == WPP_VERSION_REQUEST && ev_count[WPP_EV_WAITING_FOR_AP] == 1);
    CHECK(wpp_decode_version_request(cap.payload[0], cap.len[0], &vr) == 0 && vr.channels[0] == WPP_HU_DEFAULT_CHANNEL_MHZ && vr.has_hu_info);
    wpp_hu_on_tick(&h, 20000);
    events(&h);
    CHECK(ev_count[WPP_EV_FIRST_FRAME_LATE] == 0);
    wpp_hu_set_ap(&h, &AP, 20000);
    drain(&h);
    CHECK(cap.n == 2 && cap.type[1] == WPP_START_REQUEST);
}

static void test_probe_and_reconnect(void)
{
    static struct wpp_hu h;

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    wpp_hu_on_disconnect(&h); /* the phone's probe: connect and close, no data */
    events(&h);
    CHECK(ev_count[WPP_EV_DISCONNECTED] == 1);
    cap_reset();
    drain(&h);
    CHECK(cap.n == 0); /* the unsent StartRequest of the dead link is dropped */
    /* input and ticks while closed are ignored */
    feed(&h, GV_INFO_REQ, 4, 10);
    wpp_hu_on_tick(&h, 50000);
    drain(&h);
    events(&h);
    CHECK(cap.n == 0 && ev_count[WPP_EV_FIRST_FRAME_LATE] == 0 && h.cnt.rx_while_closed == 1);
    wpp_hu_on_disconnect(&h); /* twice is harmless */
    events(&h);
    CHECK(ev_count[WPP_EV_DISCONNECTED] == 0);
    /* re-dial: a fresh handshake */
    wpp_hu_on_connect(&h, 60000);
    drain(&h);
    CHECK(cap.n == 1 && cap.type[0] == WPP_START_REQUEST && h.cnt.sessions == 2);
    /* a half frame left on the old link does not leak into the next one */
    feed(&h, GV_INFO_REQ, 2, 60010);
    wpp_hu_on_disconnect(&h);
    wpp_hu_on_connect(&h, 70000);
    cap_reset();
    drain(&h);
    feed(&h, GV_INFO_REQ, 4, 70010);
    drain(&h);
    CHECK(cap.n == 2 && cap.type[1] == WPP_INFO_RESPONSE);
}

static void test_unknown_and_bad(void)
{
    static struct wpp_hu h;
    uint8_t b[64];
    size_t n;
    static const uint8_t junk[] = {0x08, 0x01, 0x7d, 1, 2, 3, 4};
    static const uint8_t start_resp_unknown[] = {0x2a, 0x01, 0x00, 0x18, 0xfc, 0xff, 0xff, 0xff, 0xff,
                                                 0xff, 0xff, 0xff, 0xff, 0x01, 0x45, 1, 2, 3, 4};
    static const uint8_t truncated[] = {0x18, 0xfa};

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    cap_reset();
    drain(&h);
    n = frame(b, 42, junk, sizeof junk);
    feed(&h, b, n, 10);
    n = frame(b, 11, junk, sizeof junk); /* a type the phone should never send: ignored */
    feed(&h, b, n, 10);
    events(&h);
    CHECK(ev_count[WPP_EV_UNKNOWN_MESSAGE] == 2 && last_ev[WPP_EV_UNKNOWN_MESSAGE].msg_type == 11);
    CHECK(h.cnt.rx[0] == 2);
    /* unknown fields around a known one */
    n = frame(b, WPP_START_RESPONSE, start_resp_unknown, sizeof start_resp_unknown);
    feed(&h, b, n, 20);
    events(&h);
    CHECK(ev_count[WPP_EV_PHONE_STATUS] == 1 && last_ev[WPP_EV_PHONE_STATUS].value == -4);
    /* truncated protobuf: error event, default message, session continues */
    n = frame(b, WPP_START_RESPONSE, truncated, sizeof truncated);
    feed(&h, b, n, 30);
    events(&h);
    CHECK(ev_count[WPP_EV_PROTOCOL_ERROR] == 1 && last_ev[WPP_EV_PROTOCOL_ERROR].value == WPP_ERR_BAD_PAYLOAD);
    CHECK(ev_count[WPP_EV_PHONE_STATUS] == 1 && !last_ev[WPP_EV_PHONE_STATUS].has_value);
    CHECK(!wpp_hu_failed(&h) && h.cnt.rx_bad_payload == 1);
    /* a malformed InfoRequest is still an InfoRequest (the phone uses the default message too) */
    n = frame(b, WPP_INFO_REQUEST, truncated, sizeof truncated);
    feed(&h, b, n, 40);
    /* a malformed ping is answered without a timestamp */
    n = frame(b, WPP_PING_REQUEST, truncated, sizeof truncated);
    feed(&h, b, n, 40);
    drain(&h);
    CHECK(cap.n == 3 && cap.type[1] == WPP_INFO_RESPONSE && cap.type[2] == WPP_PING_RESPONSE && cap.len[2] == 0);
    /* types the phone does not send (3, 4, 9) are counted and ignored */
    n = frame(b, WPP_PING_RESPONSE, NULL, 0);
    feed(&h, b, n, 50);
    drain(&h);
    events(&h);
    CHECK(cap.n == 3 && h.cnt.rx[WPP_PING_RESPONSE] == 1 && ev_count[WPP_EV_UNKNOWN_MESSAGE] == 0);
}

static void test_split_and_coalesced(void)
{
    static struct wpp_hu h;
    uint8_t stream[64];
    size_t n = 0, i;

    memcpy(stream + n, PHONE_START_OK, sizeof PHONE_START_OK);
    n += sizeof PHONE_START_OK;
    memcpy(stream + n, GV_INFO_REQ, 4);
    n += 4;
    memcpy(stream + n, PING_300, sizeof PING_300);
    n += sizeof PING_300;
    memcpy(stream + n, GV_INFO_REQ, 4);
    n += 4;

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    cap_reset();
    drain(&h);
    for (i = 0; i < n; i++)
        feed(&h, stream + i, 1, (int64_t)i);
    drain(&h);
    CHECK(cap.n == 4 && cap.type[1] == WPP_INFO_RESPONSE && cap.type[2] == WPP_PING_RESPONSE && cap.type[3] == WPP_INFO_RESPONSE);
    cap_reset();
    feed(&h, stream, n, 100);
    drain(&h);
    CHECK(cap.n == 3 && cap.type[0] == WPP_INFO_RESPONSE && cap.type[1] == WPP_PING_RESPONSE && cap.type[2] == WPP_INFO_RESPONSE);
}

static void test_oversize(void)
{
    static struct wpp_hu h;
    static const uint8_t over[] = {0x04, 0x01, 0x00, 0x02};

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    drain(&h);
    cap_reset();
    feed(&h, over, sizeof over, 10);
    feed(&h, GV_INFO_REQ, 4, 20); /* ignored after the fatal error */
    drain(&h);
    events(&h);
    CHECK(wpp_hu_failed(&h) && cap.n == 0 && h.cnt.rx_oversize == 1);
    CHECK(ev_count[WPP_EV_PROTOCOL_ERROR] == 1 && last_ev[WPP_EV_PROTOCOL_ERROR].value == WPP_ERR_OVERSIZE);
    wpp_hu_on_disconnect(&h);
    wpp_hu_on_connect(&h, 1000);
    CHECK(!wpp_hu_failed(&h));
}

static void test_output_full(void)
{
    static struct wpp_hu h;
    unsigned i, pings = 300, answered;
    uint8_t b[16];
    size_t n;
    const uint8_t *p;
    struct wpp_ping pg = {0, 1};
    int64_t last_ts = -1;
    int ordered = 1;

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    /* nobody drains: pings until the queue is full, interleaved with 3 InfoRequests and a phone StartRequest */
    for (i = 0; i < pings; i++) {
        pg.timestamp_ms = 1700000000000ll + i;
        n = (size_t)wpp_encode_ping(b, sizeof b, WPP_PING_REQUEST, &pg);
        feed(&h, b, n, 10);
        if (i == 200 || i == 250 || i == 299)
            feed(&h, GV_INFO_REQ, 4, 10);
        if (i == 260)
            feed(&h, PHONE_START_REQ, 4, 10);
    }
    CHECK(wpp_hu_out_peek(&h, &p) <= WPP_HU_OUT_CAP && h.cnt.out_full > 0 && h.cnt.pings_dropped > 0);
    CHECK(h.info_pending == 3 && h.start_resp_pending == 1);
    /* drain a few bytes at a time: the deferred obligations follow */
    cap_reset();
    while ((n = wpp_hu_out_peek(&h, &p)) > 0) {
        const uint8_t *q;
        size_t m = n > 7 ? 7 : n;
        static struct wpp_framer f;
        static int init;
        struct wpp_frame fr;
        size_t used, k;
        if (!init) {
            wpp_framer_reset(&f);
            init = 1;
        }
        q = p;
        for (k = 0; k < m; k += used)
            if (wpp_framer_feed(&f, q + k, m - k, &used, &fr) == WPP_FEED_FRAME && cap.n < MAXF) {
                cap.type[cap.n] = fr.type;
                cap.len[cap.n] = fr.len;
                memcpy(cap.payload[cap.n], fr.payload, fr.len);
                cap.n++;
            }
        wpp_hu_out_consume(&h, m);
    }
    answered = cap_count(WPP_PING_RESPONSE);
    CHECK(cap.type[0] == WPP_START_REQUEST);
    CHECK(cap_count(WPP_INFO_RESPONSE) == 3 && cap_count(WPP_START_RESPONSE) == 1);
    CHECK(answered + h.cnt.pings_dropped == pings && answered >= WPP_HU_MAX_PINGS);
    /* answered pings carry their own timestamps, in order */
    for (i = 0; i < cap.n; i++) {
        if (cap.type[i] != WPP_PING_RESPONSE)
            continue;
        wpp_decode_ping(cap.payload[i], cap.len[i], &pg);
        if (pg.timestamp_ms <= last_ts)
            ordered = 0;
        last_ts = pg.timestamp_ms;
    }
    CHECK(ordered && last_ts == 1700000000000ll + pings - 1);
    CHECK(h.cnt.tx[WPP_PING_RESPONSE] == answered);
}

static void test_idle_timeout(void)
{
    static struct wpp_hu h;

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 1000);
    CHECK(wpp_hu_next_deadline_ms(&h, 1000) == WPP_HU_HANDSHAKE_IDLE_MS);
    wpp_hu_on_tick(&h, 1000 + WPP_HU_HANDSHAKE_IDLE_MS - 1);
    events(&h);
    CHECK(ev_count[WPP_EV_IDLE_TIMEOUT] == 0);
    wpp_hu_on_tick(&h, 1000 + WPP_HU_HANDSHAKE_IDLE_MS);
    wpp_hu_on_tick(&h, 1000 + 2 * WPP_HU_HANDSHAKE_IDLE_MS);
    events(&h);
    CHECK(ev_count[WPP_EV_IDLE_TIMEOUT] == 1 && !wpp_hu_failed(&h));
    CHECK(wpp_hu_next_deadline_ms(&h, 30000) == -1);
}

static void test_event_overflow(void)
{
    static struct wpp_hu h;
    unsigned i;
    uint8_t b[64];
    size_t n;

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    for (i = 0; i < 100; i++) {
        n = frame(b, 99, NULL, 0);
        feed(&h, b, n, 1);
    }
    events(&h);
    CHECK(ev_count[WPP_EV_UNKNOWN_MESSAGE] + ev_count[WPP_EV_START_SENT] == WPP_HU_MAX_EVENTS);
    CHECK(h.cnt.events_dropped == 101 - WPP_HU_MAX_EVENTS);
}

/* ---- review round 1 ---- */

/* A1: AP inputs may point into the object itself (a caller refreshing one field). */
static void test_set_ap_aliasing(void)
{
    static struct wpp_hu h;
    struct wpp_ap a = AP;

    wpp_hu_init(&h, NULL);
    a.ssid = "10.0.0.2";
    CHECK(wpp_hu_set_ap(&h, &a, 0) == 0);
    a.ssid = h.ssid; /* same pointers: overlapping copies */
    a.key = h.key;
    a.bssid = h.bssid;
    a.ip = h.ip;
    CHECK(wpp_hu_set_ap(&h, &a, 0) == 0 && strcmp(h.ssid, "10.0.0.2") == 0 && strcmp(h.ip, "192.168.53.1") == 0);
    /* cross-field: the new ip is the old ssid, which the new ssid overwrites */
    a.ssid = "a-much-longer-ssid-value-xyz";
    a.ip = h.ssid;
    CHECK(wpp_hu_set_ap(&h, &a, 0) == 0);
    CHECK(strcmp(h.ssid, "a-much-longer-ssid-value-xyz") == 0 && strcmp(h.ip, "10.0.0.2") == 0);
    CHECK(strcmp(h.key, "password1") == 0 && strcmp(h.bssid, "02:00:00:00:00:01") == 0);
}

/* A2: a HeadUnitInfo too large for a frame must not stall the handshake. */
static void test_version_hu_info_too_big(void)
{
    static struct wpp_hu h;
    static char big[1100];
    struct wpp_hu_config cfg;
    struct wpp_version_request vr;

    memset(big, 'b', sizeof big - 1);
    memset(&cfg, 0, sizeof cfg);
    cfg.version17 = 1;
    cfg.hu_info[0] = "Mazda";
    cfg.hu_info[6] = big;
    wpp_hu_init(&h, &cfg);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    cap_reset();
    drain(&h);
    events(&h);
    CHECK(!wpp_hu_failed(&h));
    CHECK(cap.n == 2 && cap.type[0] == WPP_VERSION_REQUEST && cap.type[1] == WPP_START_REQUEST);
    CHECK(wpp_decode_version_request(cap.payload[0], cap.len[0], &vr) == 0 && !vr.has_hu_info && vr.channels[0] == 2462);
}

/* A3: a StartRequest queued by a late set_ap starts the idle timer at that time. */
static void test_late_ap_idle_timer(void)
{
    static struct wpp_hu h;

    wpp_hu_init(&h, NULL);
    wpp_hu_on_connect(&h, 0);
    wpp_hu_set_ap(&h, &AP, 10000);
    CHECK(wpp_hu_next_deadline_ms(&h, 10000) == WPP_HU_HANDSHAKE_IDLE_MS);
    wpp_hu_on_tick(&h, 12000);
    events(&h);
    CHECK(ev_count[WPP_EV_START_SENT] == 1 && ev_count[WPP_EV_IDLE_TIMEOUT] == 0);
    wpp_hu_on_tick(&h, 10000 + WPP_HU_HANDSHAKE_IDLE_MS);
    events(&h);
    CHECK(ev_count[WPP_EV_IDLE_TIMEOUT] == 1);
}

/* A4: a new endpoint after StartRequest is advertised again; credentials alone are not. */
static void test_endpoint_change(void)
{
    static struct wpp_hu h;
    struct wpp_ap a = AP;
    struct wpp_start_request sr;

    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &AP, 0);
    wpp_hu_on_connect(&h, 0);
    drain(&h);
    cap_reset();
    a.key = "another-pass";
    wpp_hu_clear_ap(&h, 100);
    wpp_hu_set_ap(&h, &a, 200);
    drain(&h);
    CHECK(cap.n == 0);
    a.ip = "192.168.60.1";
    wpp_hu_set_ap(&h, &a, 300);
    feed(&h, GV_INFO_REQ, 4, 400);
    drain(&h);
    CHECK(cap.n == 2 && cap.type[0] == WPP_START_REQUEST && cap.type[1] == WPP_INFO_RESPONSE);
    CHECK(wpp_decode_start_request(cap.payload[0], cap.len[0], &sr) == 0 && str_is(sr.ip_in, "192.168.60.1") && sr.port == 5288);
    cap_reset();
    a.port = 5289;
    wpp_hu_set_ap(&h, &a, 500);
    drain(&h);
    CHECK(cap.n == 1 && wpp_decode_start_request(cap.payload[0], cap.len[0], &sr) == 0 && sr.port == 5289);
    /* the same endpoint again: nothing is re-sent */
    cap_reset();
    wpp_hu_set_ap(&h, &a, 600);
    drain(&h);
    CHECK(cap.n == 0);
}

/* A6: the PHONE_REQUESTED_START value is the status actually sent. */
static void test_phone_start_event_deferred(void)
{
    static struct wpp_hu h;
    unsigned i;
    uint8_t b[16];
    size_t n;
    struct wpp_ping pg = {1700000000000ll, 1};
    struct wpp_start_response rs;

    wpp_hu_init(&h, NULL);
    wpp_hu_on_connect(&h, 0);
    for (i = 0; i < 300; i++) { /* nobody drains: the queue fills with ping answers */
        n = (size_t)wpp_encode_ping(b, sizeof b, WPP_PING_REQUEST, &pg);
        feed(&h, b, n, 10);
    }
    feed(&h, PHONE_START_REQ, 4, 20); /* AP down when asked */
    events(&h);
    CHECK(h.start_resp_pending == 1 && ev_count[WPP_EV_PHONE_REQUESTED_START] == 0);
    wpp_hu_set_ap(&h, &AP, 30); /* AP up before the answer leaves */
    cap_reset();
    drain(&h);
    events(&h);
    CHECK(ev_count[WPP_EV_PHONE_REQUESTED_START] == 1 && last_ev[WPP_EV_PHONE_REQUESTED_START].value == 0);
    for (i = 0; i < cap.n && cap.type[i] != WPP_START_RESPONSE; i++) {
    }
    CHECK(i < cap.n && wpp_decode_start_response(cap.payload[i], cap.len[i], &rs) == 0 && rs.status == 0 && rs.has_ip);
}

int main(void)
{
    test_golden_encode();
    test_version_request_hu_info();
    test_decode_fields();
    test_decode_malformed();
    test_framer();
    test_set_ap_validation();
    test_legacy_flow();
    test_info_before_start_response();
    test_ap_late_legacy();
    test_first_frame_late();
    test_version17();
    test_probe_and_reconnect();
    test_unknown_and_bad();
    test_split_and_coalesced();
    test_oversize();
    test_output_full();
    test_idle_timeout();
    test_event_overflow();
    test_set_ap_aliasing();
    test_version_hu_info_too_big();
    test_late_ap_idle_timer();
    test_endpoint_change();
    test_phone_start_event_deferred();
    printf("test_wpp: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
